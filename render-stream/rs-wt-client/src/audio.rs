//! A `render-stream-audio.1` session over WebTransport or a WebSocket (render-stream-audio-1.md,
//! "Carriage per carrier"), apart from any view's connection. Over WebTransport: control texts on
//! the live stream, takes and lane segments on streams the host opens, assets on resource streams.
//! Over a WebSocket (`websocket.rs`): texts and blocks as messages, assets as HTTP GETs.
//!
//! One network thread per [`AudioClient`]. What arrives goes to the owner's [`AudioSink`] on that
//! thread and nothing is queued for the owner: a sink that is slow holds its own connection back
//! through the transport's flow control, and no other.

use std::collections::HashMap;
use std::future::Future;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, MutexGuard, PoisonError};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use tokio::sync::{mpsc, Notify, Semaphore};
use tokio::task::{AbortHandle, JoinSet};
use tokio::time::{sleep_until, timeout};
use wtransport::error::StreamReadError;
use wtransport::{quinn, Connection, RecvStream, VarInt};

use crate::close::truncate_reason;
use crate::frame::Parser;
use crate::media::{application_code, MediaParser, MediaReset, MediaStream};
use crate::net::{self, End};
use crate::queue::SESSION_CLOSED;
use crate::resource::{Part, Parts};
use crate::{resource, Options, ResponseBody};

#[cfg(feature = "websocket")]
mod pin;
#[cfg(feature = "websocket")]
mod server;
#[cfg(feature = "websocket")]
mod websocket;

#[cfg(feature = "websocket")]
pub use websocket::WebSocketOptions;

/// Media streams the host may have open at once, as many as a browser allows; it waits for a free
/// one beyond that.
const MEDIA_STREAMS: u32 = 100;
/// The host's HTTP/3 control stream counts against the same QUIC limit.
const HTTP3_STREAMS: u32 = 1;
/// The connection's receive window: each stream's own window alone would let that many streams
/// hold far more than a slow sink should leave unread.
const RECEIVE_WINDOW: u32 = 8 << 20;
const READ_BYTES: usize = 8 * 1024;
/// The type a WebTransport unidirectional stream begins with, before its session ID.
const WT_UNI_STREAM: u64 = 0x54;
/// The close reason for what breaks the audio protocol; its code is 1002.
const AUDIO_PROTOCOL: &str = "audio-protocol";
/// The reason reported for a session that dropping the client ended.
const DROPPED: &str = "client dropped";

/// When the sink next wants [`AudioSink::wake`], or None. Each call's answer replaces the last.
pub type Wake = Option<Instant>;

/// How a session ended, or why it never began.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum AudioEnd {
    /// The code and reason of the session's close: the host's, this side's, or 1006 for a
    /// connection that was lost or dropped.
    Closed { code: u16, reason: String },
    /// The connect timeout passed with no answer ([`Options::connect_timeout`], or
    /// [`Options::idle_timeout`] where that ends the connect first;
    /// [`WebSocketOptions::connect_timeout`]).
    NoAnswer,
    /// The host refused the session with this HTTP status.
    Refused(u16),
    /// The connect failed any other way.
    Fault(String),
}

/// Where an audio session delivers, all on its network thread. No call may block.
///
/// `opened` is the first call of a session that opens and [`closed`](Self::closed) the last call of
/// every client, made exactly once, unless a call panics: that ends the network thread with no
/// further call, which [`AudioClient::finished`] shows. The calls for one WebTransport stream are in
/// order; there is no order between streams, or between a stream and the texts. A WebSocket's texts
/// and binary messages come in the order sent. So do the parts of one reply. After a close this side asked for, only resource
/// answers and `closed` follow. What a call asks of its [`AudioHandle`] is done after the call
/// returns, in order.
pub trait AudioSink: Send {
    fn opened(&mut self, session: &AudioHandle) -> Wake;
    /// A control text; empty is the host's keepalive.
    fn text(&mut self, session: &AudioHandle, text: &str) -> Wake;
    /// A WebSocket's binary message, whole and unchecked: a take's or a lane's block, by its
    /// header. Never called over WebTransport, whose blocks come by the calls below; a sink that
    /// opens no WebSocket can leave this as it is.
    fn binary(&mut self, session: &AudioHandle, message: Vec<u8>) -> Wake {
        let _ = (session, message);
        None
    }
    /// A take's next block, whole and undecoded.
    fn take_block(&mut self, session: &AudioHandle, key_id: [u8; 16], block: Vec<u8>) -> Wake;
    /// The take's stream ended behind its `last` block.
    fn take_end(&mut self, session: &AudioHandle, key_id: [u8; 16]) -> Wake;
    /// The host abandoned the take: what arrived of it is to be thrown away. A take abandoned
    /// before its stream's header arrived is not reported.
    fn take_abandoned(&mut self, session: &AudioHandle, key_id: [u8; 16]) -> Wake;
    /// A lane's next block, whole and undecoded. A segment the host gave up as stale just stops.
    fn lane_block(&mut self, session: &AudioHandle, lane: u8, block: Vec<u8>) -> Wake;
    /// The answer to [`AudioHandle::get`]. Err: no reply arrived, and why. A sink that makes no
    /// such request can leave this as it is.
    fn resource(&mut self, session: &AudioHandle, id: u64, result: Result<ResponseBody, String>) -> Wake {
        let _ = (session, id, result);
        None
    }
    /// The status of the reply to [`AudioHandle::get_pieces`], before its body. A request that
    /// got no reply has its end alone. A sink that makes no such request can leave this and the
    /// two below as they are.
    fn resource_head(&mut self, session: &AudioHandle, id: u64, status: u16) -> Wake {
        let _ = (session, id, status);
        None
    }
    /// The next bytes of a 200's body, as the connection read them: never empty, in no coding,
    /// and unchecked against the whole.
    fn resource_piece(&mut self, session: &AudioHandle, id: u64, bytes: &[u8]) -> Wake {
        let _ = (session, id, bytes);
        None
    }
    /// The last call of a [`AudioHandle::get_pieces`] request. Err: the reply, or the rest of
    /// it, does not come, and why.
    fn resource_end(&mut self, session: &AudioHandle, id: u64, result: Result<(), String>) -> Wake {
        let _ = (session, id, result);
        None
    }
    /// The time the last answer asked for has come.
    fn wake(&mut self, session: &AudioHandle) -> Wake;
    fn closed(&mut self, session: &AudioHandle, end: AudioEnd);
}

/// The session takes no texts: it has not opened, its live stream has failed, or a close has been
/// asked for or has happened.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NotOpen;

/// A resource request. It holds the token: never print it.
struct Get {
    id: u64,
    path: String,
    token: String,
    /// Its reply is handed on in pieces.
    pieces: bool,
}

enum Command {
    Text(String),
    Get(Get),
    Cancel(u64),
    /// The close is in [`State::close`].
    Close,
    /// The client is being dropped.
    Stop,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Gate {
    Connecting,
    /// `opened` is running: only the sink's calls may send, so that their texts go first.
    Opening,
    Open,
    Closed,
}

struct State {
    gate: Gate,
    /// The first close this side asked for.
    close: Option<(u16, String)>,
    stopped: bool,
    /// The live stream has failed or the session is ending, so a text would go nowhere.
    texts_over: bool,
    /// Requests with no answer, or no end, yet, and whether each is answered in pieces;
    /// cancelling one removes it here, so no more of it is delivered.
    pending: HashMap<u64, bool>,
}

struct Shared {
    state: Mutex<State>,
    next_get: AtomicU64,
}

impl Shared {
    fn new() -> Self {
        Self {
            state: Mutex::new(State {
                gate: Gate::Connecting,
                close: None,
                stopped: false,
                texts_over: false,
                pending: HashMap::new(),
            }),
            next_get: AtomicU64::new(1),
        }
    }

    fn lock(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(PoisonError::into_inner)
    }

    /// Whether this side has asked for the session to end.
    fn ending(&self) -> bool {
        let state = self.lock();
        state.close.is_some() || state.stopped
    }

    fn set_gate(&self, gate: Gate) {
        self.lock().gate = gate;
    }

    /// The end this side asked for: its close, else the drop.
    fn requested_end(&self) -> AudioEnd {
        let (code, reason) = self.lock().close.clone().unwrap_or_else(|| (1006, DROPPED.into()));
        AudioEnd::Closed { code, reason }
    }

    fn end_texts(&self) {
        self.lock().texts_over = true;
    }

    /// Ends the session for every handle and lists the requests still unanswered, in order. They
    /// stay pending, so that one can still be cancelled before its answer.
    fn end(&self) -> Vec<(u64, bool)> {
        let mut state = self.lock();
        state.gate = Gate::Closed;
        let mut unanswered: Vec<(u64, bool)> = state.pending.iter().map(|(&id, &pieces)| (id, pieces)).collect();
        unanswered.sort_unstable();
        unanswered
    }
}

/// An audio session's controls, for the sink's calls and for any thread of the owner's. No method
/// blocks.
#[derive(Clone)]
pub struct AudioHandle {
    shared: Arc<Shared>,
    commands: mpsc::UnboundedSender<Command>,
    in_sink: bool,
}

impl AudioHandle {
    /// Queues a control text. Refused until [`AudioSink::opened`] is called; from any handle but
    /// the one the sink's calls get, until it returns.
    pub fn send_text(&self, text: &str) -> Result<(), NotOpen> {
        // Held over the send, so that no text is queued behind a close.
        let state = self.shared.lock();
        let open = state.gate == Gate::Open || (state.gate == Gate::Opening && self.in_sink);
        if !open || state.texts_over || state.close.is_some() || state.stopped {
            return Err(NotOpen);
        }
        self.commands.send(Command::Text(text.to_string())).map_err(|_| NotOpen)
    }

    /// Requests a resource with `token` as its bearer token (empty when the host wants none), in
    /// no coding, and returns the request's id. [`AudioSink::resource`] answers it, once, before
    /// [`AudioSink::closed`], unless it is cancelled. A request made after the session's end is not
    /// answered, and neither is one that a panic of the sink's leaves unanswered.
    pub fn get(&self, path: &str, token: &str) -> u64 {
        self.request(path, token, false)
    }

    /// As [`get`](Self::get), with the reply handed on as the connection reads it:
    /// [`AudioSink::resource_head`], then [`AudioSink::resource_piece`] for a 200's body, then
    /// [`AudioSink::resource_end`], which is what is made once before
    /// [`AudioSink::closed`]. A reply, or a next piece of one, that takes longer than
    /// [`Options::idle_timeout`] or [`WebSocketOptions::stall_timeout`] ends the request with
    /// Err. The body is not held: while a call of the sink's runs, it waits in the transport.
    /// The call holds the network thread, so a WebTransport connection sends nothing meanwhile,
    /// and one that runs for [`Options::idle_timeout`] ends the session.
    pub fn get_pieces(&self, path: &str, token: &str) -> u64 {
        self.request(path, token, true)
    }

    fn request(&self, path: &str, token: &str, pieces: bool) -> u64 {
        let id = self.shared.next_get.fetch_add(1, Ordering::Relaxed);
        let mut state = self.shared.lock();
        if state.gate != Gate::Closed && !state.stopped {
            state.pending.insert(id, pieces);
            let get = Get { id, path: path.into(), token: token.into(), pieces };
            let _ = self.commands.send(Command::Get(get));
        }
        id
    }

    /// Forgets a request: it is stopped and no more of it is delivered. From a thread other than
    /// the network's, a call already on its way can still arrive.
    pub fn cancel(&self, id: u64) {
        self.shared.lock().pending.remove(&id);
        let _ = self.commands.send(Command::Cancel(id));
    }

    /// Closes after the texts already queued, with CLOSE_WEBTRANSPORT_SESSION(code, reason) or a
    /// WebSocket close frame of the same. The first close counts.
    pub fn close(&self, code: u16, reason: &str) {
        let mut state = self.shared.lock();
        if state.gate == Gate::Closed || state.close.is_some() || state.stopped {
            return;
        }
        state.close = Some((code, truncate_reason(reason).to_string()));
        let _ = self.commands.send(Command::Close);
    }
}

/// An audio session and its network thread. Dropping it joins the thread within 500 ms whatever
/// the network does, [`AudioSink::closed`] included. A WebSocket's name lookup still running then is
/// left on a thread of its own, and the module that holds this code stays loaded for it. Over WebTransport the host can have at most
/// 8 MiB sent and not yet read, over all the connection's streams; over a WebSocket one message is
/// taken at a time and TCP holds the host.
pub struct AudioClient {
    handle: AudioHandle,
    stop: Arc<Notify>,
    thread: Option<JoinHandle<()>>,
}

impl AudioClient {
    /// Starts connecting over WebTransport. Err: the options cannot be used, nothing was started
    /// and the sink gets no call. [`Options::inbound_buffer_bytes`] is not used.
    pub fn open(options: Options, sink: Box<dyn AudioSink>) -> Result<AudioClient, String> {
        let target = crate::target(&options)?;
        Self::start("rs-wt-audio", move |handle, commands, stop| run(target, handle, commands, stop, sink))
    }

    /// The handles and the network thread, which `run` is given the sink's handle on.
    fn start(
        name: &str,
        run: impl FnOnce(AudioHandle, Commands, Arc<Notify>) + Send + 'static,
    ) -> Result<AudioClient, String> {
        let shared = Arc::new(Shared::new());
        let (commands, receiver) = mpsc::unbounded_channel();
        let handle = AudioHandle { shared: shared.clone(), commands: commands.clone(), in_sink: false };
        let for_sink = AudioHandle { shared, commands, in_sink: true };
        let stop = Arc::new(Notify::new());
        let thread = std::thread::Builder::new()
            .name(name.into())
            .spawn({
                let stop = stop.clone();
                move || run(for_sink, receiver, stop)
            })
            .map_err(|e| format!("network thread: {e}"))?;
        Ok(AudioClient { handle, stop, thread: Some(thread) })
    }

    /// The owner's handle.
    pub fn handle(&self) -> AudioHandle {
        self.handle.clone()
    }

    /// Asks the network thread to end, without waiting for it: within 500 ms
    /// [`finished`](Self::finished) is true and dropping the client no longer blocks. No
    /// handle sends anything after this.
    pub fn shutdown(&mut self) {
        self.handle.shared.lock().stopped = true;
        let _ = self.handle.commands.send(Command::Stop);
        self.stop.notify_one();
    }

    /// Whether the network thread has ended; never blocks. True with no [`AudioSink::closed`] call
    /// made means a call of the sink's panicked: the session is over, and no request still
    /// unanswered, or made from then on, is answered.
    pub fn finished(&self) -> bool {
        self.thread.as_ref().is_none_or(JoinHandle::is_finished)
    }
}

impl Drop for AudioClient {
    fn drop(&mut self) {
        self.shutdown();
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

/// Ends the session for the handles should the thread end any other way, a panic of the sink's
/// included.
struct EndOnExit(Arc<Shared>);

impl Drop for EndOnExit {
    fn drop(&mut self) {
        self.0.end();
    }
}

type Commands = mpsc::UnboundedReceiver<Command>;

/// The network thread. `handle` is the one the sink's calls get.
fn run(target: net::Target, handle: AudioHandle, commands: Commands, stop: Arc<Notify>, mut sink: Box<dyn AudioSink>) {
    let shared = handle.shared.clone();
    let _guard = EndOnExit(shared.clone());
    let (end, unanswered) = match tokio::runtime::Builder::new_current_thread().enable_all().build() {
        Err(e) => (AudioEnd::Fault(format!("network runtime: {e}")), shared.end()),
        Ok(runtime) => runtime.block_on(async {
            let inbound = net::Inbound { uni_streams: MEDIA_STREAMS + HTTP3_STREAMS, receive_window: RECEIVE_WINDOW };
            let endpoint = match net::endpoint(&target, Some(inbound)) {
                Ok(e) => e,
                Err(reason) => return (AudioEnd::Fault(reason), shared.end()),
            };
            let mut session = Session { sink: sink.as_mut(), handle: &handle, wake: None };
            let end = {
                let running = session.run(&endpoint, &target, commands);
                tokio::pin!(running);
                tokio::select! {
                    end = &mut running => Some(end),
                    _ = stop.notified() => timeout(net::DROP_WAIT, &mut running).await.ok(),
                }
            };
            let end = end.unwrap_or_else(|| shared.requested_end());
            let unanswered = shared.end();
            endpoint.close(VarInt::from_u32(0), b"");
            let _ = timeout(net::IDLE_WAIT, endpoint.wait_idle()).await;
            (end, unanswered)
        }),
    };
    finish(sink.as_mut(), &handle, end, unanswered);
}

/// The session is over: the requests still unanswered are answered, then the end is reported.
fn finish(sink: &mut dyn AudioSink, handle: &AudioHandle, end: AudioEnd, unanswered: Vec<(u64, bool)>) {
    for (id, pieces) in unanswered {
        // An earlier answer's call may have cancelled it.
        let wanted = handle.shared.lock().pending.remove(&id).is_some();
        if !wanted {
            continue;
        }
        if pieces {
            sink.resource_end(handle, id, Err(SESSION_CLOSED.into()));
        } else {
            sink.resource(handle, id, Err(SESSION_CLOSED.into()));
        }
    }
    sink.closed(handle, end);
}

/// What the reader tasks hand to the session, which makes every call to the sink.
enum Event {
    Text(String),
    /// A WebSocket's binary message.
    #[cfg(feature = "websocket")]
    Binary(Vec<u8>),
    Block(MediaStream, Vec<u8>),
    TakeEnd([u8; 16]),
    Abandoned([u8; 16]),
    /// The host broke a rule: the close code and reason this side ends the session with.
    Broken(u16, &'static str),
}

const MEDIA_BROKEN: Event = Event::Broken(1002, AUDIO_PROTOCOL);

/// Reads the live stream to its end. Err: it failed first.
async fn read_live(mut recv: RecvStream, events: mpsc::Sender<Event>) -> Result<(), String> {
    let mut parser = Parser::default();
    let mut chunk = vec![0u8; READ_BYTES];
    loop {
        let Some(n) = recv.read(&mut chunk).await.map_err(|e| format!("live stream: {e}"))? else {
            if let Err((code, why)) = parser.finish() {
                let _ = events.send(Event::Broken(code, why)).await;
            }
            return Ok(());
        };
        let mut input = &chunk[..n];
        while !input.is_empty() {
            let event = match parser.next(&mut input) {
                Ok(None) => break,
                // Blocks travel on their own streams: a binary message has no meaning here.
                Ok(Some(message)) => match String::from_utf8(message.data) {
                    Ok(text) if message.text => Event::Text(text),
                    _ => Event::Broken(1002, AUDIO_PROTOCOL),
                },
                Err((code, why)) => Event::Broken(code, why),
            };
            let broken = matches!(event, Event::Broken(..));
            if events.send(event).await.is_err() || broken {
                return Ok(());
            }
        }
    }
}

/// A stream of the host's: one the WebTransport driver handed over, or one it had left in QUIC's
/// queue when the session ended.
enum Incoming {
    Handed(RecvStream),
    Left(quinn::RecvStream),
}

impl Incoming {
    /// `Ok(None)` is the FIN. `Err(Some(code))`: the host reset the stream, with this HTTP/3 code.
    /// `Err(None)`: the connection is gone.
    async fn read(&mut self, chunk: &mut [u8]) -> Result<Option<usize>, Option<u64>> {
        match self {
            Self::Handed(recv) => recv.read(chunk).await.map_err(|e| match e {
                StreamReadError::Reset(code) => Some(code.into_inner()),
                _ => None,
            }),
            Self::Left(recv) => recv.read(chunk).await.map_err(|e| match e {
                quinn::ReadError::Reset(code) => Some(code.into_inner()),
                _ => None,
            }),
        }
    }
}

/// A QUIC variable-length integer (RFC 9000, 16), taking no byte past it.
async fn read_varint(recv: &mut quinn::RecvStream) -> Option<u64> {
    let mut bytes = [0u8; 8];
    recv.read_exact(&mut bytes[..1]).await.ok()?;
    let len = 1 << (bytes[0] >> 6);
    recv.read_exact(&mut bytes[1..len]).await.ok()?;
    bytes[0] &= 0x3f;
    Some(bytes[..len].iter().fold(0, |value, &byte| value << 8 | u64::from(byte)))
}

/// Reads a stream QUIC still held, its WebTransport header first, as the driver would have. One of
/// another kind or another session is ignored.
async fn read_left(mut recv: quinn::RecvStream, session: u64, events: mpsc::Sender<Event>) {
    if read_varint(&mut recv).await == Some(WT_UNI_STREAM) && read_varint(&mut recv).await == Some(session) {
        read_media(Incoming::Left(recv), events).await;
    }
}

/// Reads one take or lane segment stream.
async fn read_media(mut recv: Incoming, events: mpsc::Sender<Event>) {
    let mut parser = MediaParser::default();
    let mut chunk = vec![0u8; READ_BYTES];
    let last = 'stream: loop {
        match recv.read(&mut chunk).await {
            Ok(Some(n)) => {
                let mut input = &chunk[..n];
                while !input.is_empty() {
                    match parser.next(&mut input) {
                        Ok(None) => break,
                        Ok(Some(block)) => {
                            let Some(stream) = parser.stream() else {
                                break 'stream Some(MEDIA_BROKEN);
                            };
                            if events.send(Event::Block(stream, block)).await.is_err() {
                                return;
                            }
                        }
                        Err(_) => break 'stream Some(MEDIA_BROKEN),
                    }
                }
            }
            Ok(None) => {
                break match (parser.finish(), parser.stream()) {
                    (Err(_), _) => Some(MEDIA_BROKEN),
                    (Ok(()), Some(MediaStream::Take(key))) => Some(Event::TakeEnd(key)),
                    (Ok(()), _) => None,
                }
            }
            Err(Some(code)) => {
                break match parser.reset(application_code(code)) {
                    MediaReset::Abandoned(key) => key.map(Event::Abandoned),
                    MediaReset::Stale => None,
                    MediaReset::Fatal => Some(MEDIA_BROKEN),
                }
            }
            // The connection is gone: the session's end says why.
            Err(None) => break None,
        }
    };
    if let Some(event) = last {
        let _ = events.send(event).await;
    }
}

/// Accepts the host's streams until the session ends, then waits for their readers.
async fn accept_media(connection: Arc<Connection>, events: mpsc::Sender<Event>) {
    const STOPPED: Event = Event::Broken(1006, "media reader stopped");
    let mut readers = JoinSet::new();
    loop {
        tokio::select! {
            stream = connection.accept_uni() => match stream {
                Ok(recv) => { readers.spawn(read_media(Incoming::Handed(recv), events.clone())); }
                Err(_) => break,
            },
            // A reader that panicked.
            Some(done) = readers.join_next() => if done.is_err() {
                let _ = events.send(STOPPED).await;
            },
        }
    }
    // The driver stops handing streams over as the session ends. QUIC still holds those it had not
    // taken, and gives all of them up before it reports the connection closed.
    let session = connection.session_id().into_u64();
    while let Ok(recv) = connection.quic_connection().accept_uni().await {
        readers.spawn(read_left(recv, session, events.clone()));
    }
    while let Some(done) = readers.join_next().await {
        if done.is_err() {
            let _ = events.send(STOPPED).await;
        }
    }
}

type Answer = (u64, Result<ResponseBody, String>);

/// Parts read and not yet taken by the session; each request's reader holds one more.
const PARTS_WAITING: usize = 1;

/// The open session's resource GETs.
struct Gets {
    slots: Arc<Semaphore>,
    /// A task's answer; None for a reply that went out in parts.
    tasks: JoinSet<Option<Answer>>,
    running: HashMap<u64, AbortHandle>,
    /// How long a reply in pieces, or a next piece of one, may take.
    stall: Duration,
    to_parts: mpsc::Sender<(u64, Part)>,
    parts: mpsc::Receiver<(u64, Part)>,
}

impl Gets {
    fn new(at_once: usize, stall: Duration) -> Self {
        let (to_parts, parts) = mpsc::channel(PARTS_WAITING);
        Self {
            slots: Arc::new(Semaphore::new(at_once)),
            tasks: JoinSet::new(),
            running: HashMap::new(),
            stall,
            to_parts,
            parts,
        }
    }

    fn parts_of(&self, id: u64) -> Parts {
        Parts { id, to: self.to_parts.clone() }
    }

    /// Runs `fetch` once one of the places is free. Dropping the fetch ends its request.
    fn start(&mut self, id: u64, fetch: impl Future<Output = Option<Answer>> + Send + 'static) {
        let slots = self.slots.clone();
        let handle = self.tasks.spawn(async move {
            // The semaphore is never closed, and it serves its waiters in order.
            let _slot = slots.acquire_owned().await.ok()?;
            fetch.await
        });
        self.running.insert(id, handle);
    }

    /// Answers a request that cannot be made, without a place.
    fn refuse(&mut self, get: &Get, reason: &str) {
        let (id, reason) = (get.id, reason.to_string());
        let handle = if get.pieces {
            let parts = self.parts_of(id);
            self.tasks.spawn(async move {
                let _ = parts.send(Part::End(Err(reason))).await;
                None
            })
        } else {
            self.tasks.spawn(async move { Some((id, Err(reason))) })
        };
        self.running.insert(id, handle);
    }

    fn cancel(&mut self, id: u64) {
        if let Some(task) = self.running.remove(&id) {
            task.abort();
        }
    }
}

/// A resource GET on a stream of the WebTransport connection.
fn get_on_stream(gets: &mut Gets, connection: &Arc<Connection>, get: Get) {
    let request = match resource::request(&get.path, &get.token, 0) {
        Ok(request) => request,
        Err(reason) => return gets.refuse(&get, reason),
    };
    let connection = connection.clone();
    // A request lost with the connection says so.
    let lost = {
        let connection = connection.clone();
        move |error: String| {
            if connection.quic_connection().close_reason().is_some() {
                SESSION_CLOSED.into()
            } else {
                error
            }
        }
    };
    let id = get.id;
    if get.pieces {
        let (parts, stall) = (gets.parts_of(id), gets.stall);
        gets.start(id, async move {
            let result = resource::stream(&connection, &request, stall, &parts).await.map_err(lost);
            let _ = parts.send(Part::End(result)).await;
            None
        });
    } else {
        gets.start(id, async move { Some((id, resource::fetch(&connection, &request, None).await.map_err(lost))) });
    }
}

struct Session<'a> {
    sink: &'a mut dyn AudioSink,
    /// The handle the sink's calls get.
    handle: &'a AudioHandle,
    wake: Wake,
}

impl Session<'_> {
    /// Err: the host broke a rule, and this side is to close with that code and reason.
    fn deliver(&mut self, event: Event) -> Result<(), (u16, String)> {
        if let Event::Broken(code, why) = event {
            return Err((code, why.into()));
        }
        if self.handle.shared.ending() {
            return Ok(());
        }
        self.wake = match event {
            Event::Text(text) => self.sink.text(self.handle, &text),
            #[cfg(feature = "websocket")]
            Event::Binary(message) => self.sink.binary(self.handle, message),
            Event::Block(MediaStream::Take(key), block) => self.sink.take_block(self.handle, key, block),
            Event::Block(MediaStream::Lane(lane), block) => self.sink.lane_block(self.handle, lane, block),
            Event::TakeEnd(key) => self.sink.take_end(self.handle, key),
            Event::Abandoned(key) => self.sink.take_abandoned(self.handle, key),
            Event::Broken(..) => return Ok(()),
        };
        Ok(())
    }

    fn answer(&mut self, gets: &mut Gets, (id, result): Answer) {
        gets.running.remove(&id);
        let wanted = self.handle.shared.lock().pending.remove(&id).is_some();
        if wanted {
            self.wake = self.sink.resource(self.handle, id, result);
        }
    }

    /// One part of a reply in pieces. A cancelled request's parts are dropped.
    fn part(&mut self, gets: &mut Gets, (id, part): (u64, Part)) {
        let wanted = if matches!(part, Part::End(_)) {
            gets.running.remove(&id);
            self.handle.shared.lock().pending.remove(&id).is_some()
        } else {
            self.handle.shared.lock().pending.contains_key(&id)
        };
        if !wanted {
            return;
        }
        self.wake = match part {
            Part::Head(status) => self.sink.resource_head(self.handle, id, status),
            Part::Piece(bytes) if !bytes.is_empty() => self.sink.resource_piece(self.handle, id, &bytes),
            Part::Piece(_) => return,
            Part::End(result) => self.sink.resource_end(self.handle, id, result),
        };
        // A wake that is due is served between pieces, so that a body that never lets up holds
        // nothing off.
        if self.wake.is_some_and(|at| at <= Instant::now()) {
            self.woken();
        }
    }

    fn woken(&mut self) {
        self.wake = None;
        if !self.handle.shared.ending() {
            self.wake = self.sink.wake(self.handle);
        }
    }

    /// The live stream takes no more: no text is taken from here on, and the host's close has
    /// `wait` to arrive. The first failure sets both that time and the reason.
    fn live_lost(&self, lost: &mut Option<(Instant, String)>, wait: Duration, error: String) {
        self.handle.shared.end_texts();
        lost.get_or_insert_with(|| (Instant::now() + wait, error));
    }

    /// The close this side asked for.
    fn asked_close(&self) -> End {
        let (code, reason) = self.handle.shared.lock().close.clone().unwrap_or_default();
        End::Close(code, reason)
    }

    /// One of the handles' requests to the open session; Some ends it.
    fn command(
        &self,
        command: Option<Command>,
        texts: &mpsc::UnboundedSender<String>,
        gets: &mut Gets,
        connection: &Arc<Connection>,
    ) -> Option<End> {
        match command {
            Some(Command::Text(text)) => {
                let _ = texts.send(text);
            }
            Some(Command::Get(get)) => get_on_stream(gets, connection, get),
            Some(Command::Cancel(id)) => gets.cancel(id),
            Some(Command::Close) => return Some(self.asked_close()),
            Some(Command::Stop) | None => return Some(End::Dropped),
        }
        None
    }

    async fn run(&mut self, endpoint: &net::Client, target: &net::Target, mut commands: Commands) -> AudioEnd {
        let shared = self.handle.shared.clone();
        let mut waiting = Vec::new();
        let (connection, send, recv) = {
            let connecting = timeout(target.connect_timeout, net::connect(endpoint, &target.url));
            tokio::pin!(connecting);
            loop {
                tokio::select! {
                    connected = &mut connecting => match connected {
                        Ok(Ok(link)) => break link,
                        Ok(Err(e)) if e.unanswered => return AudioEnd::NoAnswer,
                        Ok(Err(e)) => return match e.status {
                            Some(status) => AudioEnd::Refused(status),
                            None => AudioEnd::Fault(e.reason),
                        },
                        Err(_) => return AudioEnd::NoAnswer,
                    },
                    command = commands.recv() => match command {
                        Some(Command::Get(get)) => waiting.push(get),
                        Some(Command::Cancel(id)) => waiting.retain(|get: &Get| get.id != id),
                        // No text is taken before the session opens.
                        Some(Command::Text(_)) => {}
                        Some(Command::Close | Command::Stop) | None => return shared.requested_end(),
                    },
                }
            }
        };

        let connection = Arc::new(connection);
        let (texts, texts_rx) = mpsc::unbounded_channel();
        let mut writer = tokio::spawn(net::write_live(send, texts_rx));
        // One event at a time: a reader waits while the sink is busy, and QUIC holds the host.
        let (events_tx, mut events) = mpsc::channel(1);
        let mut reader = tokio::spawn(read_live(recv, events_tx.clone()));
        tokio::spawn(accept_media(connection.clone(), events_tx));
        let mut gets = Gets::new(resource::MAX_CONCURRENT, target.idle_timeout);
        for get in waiting {
            get_on_stream(&mut gets, &connection, get);
        }
        if !shared.ending() {
            shared.set_gate(Gate::Opening);
            self.wake = self.sink.opened(self.handle);
            shared.set_gate(Gate::Open);
        }

        let ending = net::session_end(connection.clone());
        tokio::pin!(ending);
        let (mut reading, mut writing) = (true, true);
        // Once the live stream has failed: when to stop waiting for the host's close, and why. The
        // session goes on as before until then.
        let mut lost: Option<(Instant, String)> = None;
        // The live reader never waits for the owner.
        let pauses = || 0;
        let end = 'open: loop {
            // What the calls so far asked for comes before anything else.
            for _ in 0..commands.len() {
                let Ok(command) = commands.try_recv() else {
                    break;
                };
                if let Some(end) = self.command(Some(command), &texts, &mut gets, &connection) {
                    break 'open end;
                }
            }
            let wake = self.wake;
            let give_up = lost.as_ref().map(|(at, _)| *at);
            tokio::select! {
                command = commands.recv() => {
                    if let Some(end) = self.command(command, &texts, &mut gets, &connection) {
                        break end;
                    }
                }
                (code, reason) = &mut ending => break End::Peer(code, reason),
                Some(event) = events.recv() => {
                    if let Err((code, reason)) = self.deliver(event) {
                        break End::Fault(code, reason);
                    }
                }
                read = &mut reader, if reading => {
                    reading = false;
                    match read {
                        Ok(Ok(())) => {}
                        // Usually the session ending.
                        Ok(Err(error)) => self.live_lost(&mut lost, net::RESET_WAIT, error),
                        // It panicked.
                        Err(_) => break End::Fault(1006, net::READER_STOPPED.into()),
                    }
                }
                // `texts` is still open, so the writer ends here only by failing.
                written = &mut writer, if writing => {
                    writing = false;
                    match written {
                        Ok(Err(error)) => self.live_lost(&mut lost, net::STOP_WAIT, error),
                        _ => break End::Fault(1006, net::WRITER_STOPPED.into()),
                    }
                }
                () = sleep_until(give_up.unwrap_or_else(Instant::now).into()), if give_up.is_some() => {
                    let error = lost.take().map(|(_, error)| error).unwrap_or_default();
                    break End::Fault(1006, truncate_reason(&error).to_string());
                }
                Some(done) = gets.tasks.join_next() => {
                    if let Ok(Some(answer)) = done {
                        self.answer(&mut gets, answer);
                    }
                }
                Some(part) = gets.parts.recv() => self.part(&mut gets, part),
                () = sleep_until(wake.unwrap_or_else(Instant::now).into()), if wake.is_some() => self.woken(),
            }
        };
        shared.end_texts();
        drop(texts);

        let end = match end {
            // A writer that has ended has no text left to send before the close.
            End::Close(code, reason) if writing => {
                let limit = target.idle_timeout;
                net::close_after_texts(&mut writer, ending.as_mut(), pauses, limit, code, reason).await
            }
            end => end,
        };
        let (mut code, mut reason) = match end {
            End::Peer(code, reason) => (code, reason),
            End::Fault(code, reason) | End::Close(code, reason) => {
                net::close_session(&connection, code, &reason).await;
                return AudioEnd::Closed { code, reason };
            }
            End::Dropped => return shared.requested_end(),
        };

        // The host ended it: what had arrived is delivered before the end is.
        let mut receiving = true;
        while receiving || !gets.tasks.is_empty() {
            tokio::select! {
                event = events.recv(), if receiving => match event {
                    // The host's clean end does not hide that what it sent before was broken.
                    Some(event) => if let Err(broken) = self.deliver(event) {
                        (code, reason) = broken;
                        break;
                    },
                    None => receiving = false,
                },
                Some(done) = gets.tasks.join_next() => {
                    if let Ok(Some(answer)) = done {
                        self.answer(&mut gets, answer);
                    }
                }
                Some(part) = gets.parts.recv() => self.part(&mut gets, part),
                // A request made now stays pending, and is answered as the session ends.
                command = commands.recv() => {
                    if matches!(command, Some(Command::Stop) | None) {
                        break;
                    }
                }
            }
        }
        // The last part of a reply can still wait behind its task's end.
        while let Ok(part) = gets.parts.try_recv() {
            self.part(&mut gets, part);
        }
        AudioEnd::Closed { code, reason }
    }
}

//! The WebSocket carrier (render-stream-audio-1.md, "Carriage per carrier"): control texts as text
//! messages and blocks as binary messages, in the host's order on one connection, and assets as
//! HTTP GETs on the same origin (`server.rs`).
//!
//! Messages are read one at a time and only while the sink is not busy, so TCP holds the host back.
//! No compression is offered and no redirect is followed.

use std::io;
use std::pin::Pin;
use std::sync::{Arc, Mutex, PoisonError};
use std::task::{Context, Poll};
use std::time::{Duration, Instant};

use futures_util::stream::{SplitSink, SplitStream};
use futures_util::{SinkExt, StreamExt};
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt, ReadBuf};
use tokio::sync::{mpsc, Notify};
use tokio::task::JoinHandle;
use tokio::time::{sleep_until, timeout};
use tokio_tungstenite::tungstenite::client::IntoClientRequest;
use tokio_tungstenite::tungstenite::error::{CapacityError, ProtocolError};
use tokio_tungstenite::tungstenite::handshake::client::Request;
use tokio_tungstenite::tungstenite::http::header::{HeaderValue, SEC_WEBSOCKET_EXTENSIONS, SEC_WEBSOCKET_PROTOCOL};
use tokio_tungstenite::tungstenite::protocol::{CloseFrame, WebSocketConfig};
use tokio_tungstenite::tungstenite::{Error, Message};
use tokio_tungstenite::{client_async_with_config, WebSocketStream};

use super::server::{Lookup, Server, Stream, SYSTEM_LOOKUP};
use super::{
    finish, AudioClient, AudioEnd, AudioHandle, AudioSink, Command, Commands, EndOnExit, Event, Gate, Get, Gets,
    Session, AUDIO_PROTOCOL,
};
use crate::close::truncate_reason;
use crate::net::{self, End};
use crate::resource::Part;

/// What the upgrade asks for and its answer must name.
const SUBPROTOCOL: &str = "render-stream-audio.1";
/// The largest message taken; a larger one ends the session with 1009.
const MAX_MESSAGE_BYTES: usize = 128 << 10;
const TOO_LARGE: &str = "message-too-large";
/// The reason of a connection that ended without a close frame.
const LOST: &str = "connection lost without a close frame";
/// Asset GETs open at once; the rest wait.
const MAX_GETS: usize = 6;
/// What the connection is given to end once this side has sent or answered a close.
const CLOSE_WAIT: Duration = Duration::from_secs(1);
/// What is kept of the upgrade's answer: enough for its status line.
const STATUS_LINE_BYTES: usize = 64;

/// Where a WebSocket audio session connects ([`AudioClient::open_websocket`]).
pub struct WebSocketOptions {
    /// `ws://` or `wss://`; the host is a name, an IPv4 or a bracketed IPv6 literal.
    pub url: String,
    /// What asset paths are appended to: `http://` for `ws`, `https://` for `wss`, on the URL's
    /// host and port, with no query.
    pub resource_base: String,
    /// Covers the name lookup, TCP, TLS and the upgrade; and the connect of each asset GET.
    pub connect_timeout: Duration,
    /// For `wss`, the trusted certificate authorities as PEM text; empty means the built-in
    /// Mozilla list.
    pub authorities_pem: String,
    /// How long a reply to [`AudioHandle::get_pieces`], or a next piece of one, may take.
    pub stall_timeout: Duration,
}

impl WebSocketOptions {
    pub fn new(url: impl Into<String>, resource_base: impl Into<String>) -> Self {
        Self {
            url: url.into(),
            resource_base: resource_base.into(),
            connect_timeout: crate::DEFAULT_CONNECT_TIMEOUT,
            authorities_pem: String::new(),
            stall_timeout: crate::DEFAULT_IDLE_TIMEOUT,
        }
    }
}

struct Target {
    request: Request,
    server: Arc<Server>,
    stall_timeout: Duration,
}

fn target(options: &WebSocketOptions, lookup: Lookup) -> Result<Target, String> {
    let (server, url) =
        Server::new(&options.url, &options.resource_base, &options.authorities_pem, options.connect_timeout, lookup)?;
    // The error could quote the URL.
    let mut request = url.as_str().into_client_request().map_err(|_| "unusable WebSocket URL")?;
    request.headers_mut().insert(SEC_WEBSOCKET_PROTOCOL, HeaderValue::from_static(SUBPROTOCOL));
    Ok(Target { request, server: Arc::new(server), stall_timeout: options.stall_timeout })
}

impl AudioClient {
    /// Starts connecting over a WebSocket. Err: the options cannot be used, nothing was started
    /// and the sink gets no call.
    pub fn open_websocket(options: WebSocketOptions, sink: Box<dyn AudioSink>) -> Result<AudioClient, String> {
        Self::open_websocket_resolving(options, sink, SYSTEM_LOOKUP)
    }

    fn open_websocket_resolving(
        options: WebSocketOptions,
        sink: Box<dyn AudioSink>,
        lookup: Lookup,
    ) -> Result<AudioClient, String> {
        let target = target(&options, lookup)?;
        Self::start("rs-ws-audio", move |handle, commands, stop| run(target, handle, commands, stop, sink))
    }
}

/// The network thread. `handle` is the one the sink's calls get.
fn run(target: Target, handle: AudioHandle, commands: Commands, stop: Arc<Notify>, mut sink: Box<dyn AudioSink>) {
    let shared = handle.shared.clone();
    let _guard = EndOnExit(shared.clone());
    let (end, unanswered) = match tokio::runtime::Builder::new_current_thread().enable_all().build() {
        Err(e) => (AudioEnd::Fault(format!("network runtime: {e}")), shared.end()),
        Ok(runtime) => {
            let end = runtime.block_on(async {
                let mut session = Session { sink: sink.as_mut(), handle: &handle, wake: None };
                let running = session.run_websocket(&target, commands);
                tokio::pin!(running);
                tokio::select! {
                    end = &mut running => Some(end),
                    _ = stop.notified() => timeout(net::DROP_WAIT, &mut running).await.ok(),
                }
            });
            let end = end.unwrap_or_else(|| shared.requested_end());
            let unanswered = shared.end();
            // A name lookup still running is left behind rather than waited for; the module was
            // pinned before it began.
            runtime.shutdown_background();
            (end, unanswered)
        }
    };
    finish(sink.as_mut(), &handle, end, unanswered);
}

type Socket = WebSocketStream<Stream>;
/// The writer task: it gives its half back once a close frame has left.
type Writer = JoinHandle<Result<SplitSink<Socket, Message>, String>>;

/// A connection that keeps the start of what it reads: tungstenite drops the status of an answer
/// that is not HTTP/1.1.
struct KeepsStart {
    stream: Stream,
    start: Arc<Mutex<Vec<u8>>>,
    /// What is still to be kept.
    left: usize,
}

impl AsyncRead for KeepsStart {
    fn poll_read(mut self: Pin<&mut Self>, context: &mut Context<'_>, buf: &mut ReadBuf<'_>) -> Poll<io::Result<()>> {
        let before = buf.filled().len();
        let read = Pin::new(&mut self.stream).poll_read(context, buf);
        let new = &buf.filled()[before..];
        let keep = new.len().min(self.left);
        if keep > 0 {
            self.start.lock().unwrap_or_else(PoisonError::into_inner).extend_from_slice(&new[..keep]);
            self.left -= keep;
        }
        read
    }
}

impl AsyncWrite for KeepsStart {
    fn poll_write(mut self: Pin<&mut Self>, context: &mut Context<'_>, buf: &[u8]) -> Poll<io::Result<usize>> {
        Pin::new(&mut self.stream).poll_write(context, buf)
    }

    fn poll_flush(mut self: Pin<&mut Self>, context: &mut Context<'_>) -> Poll<io::Result<()>> {
        Pin::new(&mut self.stream).poll_flush(context)
    }

    fn poll_shutdown(mut self: Pin<&mut Self>, context: &mut Context<'_>) -> Poll<io::Result<()>> {
        Pin::new(&mut self.stream).poll_shutdown(context)
    }
}

/// The status of an HTTP answer that begins with `start`.
fn status_of(start: &[u8]) -> Option<u16> {
    let mut words = start.split(|b| matches!(b, b' ' | b'\r' | b'\n'));
    words.next().filter(|version| version.starts_with(b"HTTP/"))?;
    let code = words.next().filter(|code| code.len() == 3)?;
    std::str::from_utf8(code).ok()?.parse().ok()
}

async fn upgrade(target: &Target) -> Result<Socket, AudioEnd> {
    let stream = target.server.connect().await.map_err(AudioEnd::Fault)?;
    let start = Arc::new(Mutex::new(Vec::new()));
    let stream: Stream = Box::new(KeepsStart { stream, start: start.clone(), left: STATUS_LINE_BYTES });
    let config =
        WebSocketConfig::default().max_message_size(Some(MAX_MESSAGE_BYTES)).max_frame_size(Some(MAX_MESSAGE_BYTES));
    match client_async_with_config(target.request.clone(), stream, Some(config)).await {
        // None was offered, and tungstenite does not look.
        Ok((_, response)) if response.headers().contains_key(SEC_WEBSOCKET_EXTENSIONS) => {
            Err(AudioEnd::Fault("WebSocket upgrade: the host chose an extension that was not offered".into()))
        }
        Ok((socket, _)) => Ok(socket),
        Err(Error::Http(response)) => Err(AudioEnd::Refused(response.status().as_u16())),
        Err(e) => {
            let refused = matches!(e, Error::Protocol(ProtocolError::WrongHttpVersion))
                .then(|| status_of(&start.lock().unwrap_or_else(PoisonError::into_inner)))
                .flatten()
                .filter(|status| *status != 101);
            Err(match refused {
                Some(status) => AudioEnd::Refused(status),
                None => AudioEnd::Fault(format!("WebSocket upgrade: {e}")),
            })
        }
    }
}

async fn write(
    mut sink: SplitSink<Socket, Message>,
    mut messages: mpsc::UnboundedReceiver<Message>,
) -> Result<SplitSink<Socket, Message>, String> {
    while let Some(message) = messages.recv().await {
        let last = message.is_close();
        sink.send(message).await.map_err(|e| format!("send: {e}"))?;
        if last {
            break;
        }
    }
    Ok(sink)
}

/// How a session ends when reading fails.
fn read_failure(error: Error) -> End {
    match error {
        Error::Capacity(CapacityError::MessageTooLong { .. }) => End::Fault(1009, TOO_LARGE.into()),
        Error::Utf8(_) => End::Fault(1007, AUDIO_PROTOCOL.into()),
        Error::Protocol(ProtocolError::ResetWithoutClosingHandshake) => End::Fault(1006, LOST.into()),
        Error::Protocol(_) => End::Fault(1002, AUDIO_PROTOCOL.into()),
        other => End::Fault(1006, truncate_reason(&format!("connection lost: {other}")).to_string()),
    }
}

/// Sends the close behind the texts already queued, then ends the stream both ways.
async fn close(
    messages: mpsc::UnboundedSender<Message>,
    mut writer: Writer,
    mut stream: SplitStream<Socket>,
    code: u16,
    reason: String,
) {
    // A code that no frame may carry is left out.
    let frame = matches!(code, 1000..=1003 | 1007..=1014 | 3000..=4999)
        .then(|| CloseFrame { code: code.into(), reason: reason.into() });
    let _ = messages.send(Message::Close(frame));
    let mut reading = true;
    let written = timeout(crate::DEFAULT_IDLE_TIMEOUT, async {
        loop {
            tokio::select! {
                written = &mut writer => break written,
                // What still comes is read, so that a host blocked on sending can go on to read.
                received = stream.next(), if reading => reading = matches!(received, Some(Ok(_))),
            }
        }
    })
    .await;
    let Ok(Ok(Ok(sink))) = written else { return };
    let Ok(mut socket) = stream.reunite(sink) else {
        return;
    };
    // Closing a socket with unread data resets it, which could take the close frame with it.
    let io = socket.get_mut();
    let _ = timeout(CLOSE_WAIT, async {
        let _ = io.shutdown().await;
        let mut unread = [0; 4096];
        while io.read(&mut unread).await.is_ok_and(|n| n > 0) {}
    })
    .await;
}

fn get_on_connection(gets: &mut Gets, server: &Arc<Server>, get: Get) {
    let server = server.clone();
    let Get { id, path, token, pieces } = get;
    if pieces {
        let (parts, stall) = (gets.parts_of(id), gets.stall);
        gets.start(id, async move {
            let result = server.get_pieces(&path, &token, stall, &parts).await;
            let _ = parts.send(Part::End(result)).await;
            None
        });
    } else {
        gets.start(id, async move { Some((id, server.get(&path, &token).await)) });
    }
}

impl Session<'_> {
    /// One of the handles' requests to the open session; Some ends it.
    fn websocket_command(
        &self,
        command: Option<Command>,
        messages: &mpsc::UnboundedSender<Message>,
        gets: &mut Gets,
        server: &Arc<Server>,
    ) -> Option<End> {
        match command {
            Some(Command::Text(text)) => {
                let _ = messages.send(Message::text(text));
            }
            Some(Command::Get(get)) => get_on_connection(gets, server, get),
            Some(Command::Cancel(id)) => gets.cancel(id),
            Some(Command::Close) => return Some(self.asked_close()),
            Some(Command::Stop) | None => return Some(End::Dropped),
        }
        None
    }

    async fn run_websocket(&mut self, target: &Target, mut commands: Commands) -> AudioEnd {
        let shared = self.handle.shared.clone();
        let mut waiting = Vec::new();
        let socket = {
            let connecting = timeout(target.server.connect_timeout, upgrade(target));
            tokio::pin!(connecting);
            loop {
                tokio::select! {
                    connected = &mut connecting => match connected {
                        Ok(Ok(socket)) => break socket,
                        Ok(Err(end)) => return end,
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

        let (sink, mut stream) = socket.split();
        let (messages, queued) = mpsc::unbounded_channel();
        let mut writer = tokio::spawn(write(sink, queued));
        let mut gets = Gets::new(MAX_GETS, target.stall_timeout);
        for get in waiting {
            get_on_connection(&mut gets, &target.server, get);
        }
        if !shared.ending() {
            shared.set_gate(Gate::Opening);
            self.wake = self.sink.opened(self.handle);
            shared.set_gate(Gate::Open);
        }

        let mut writing = true;
        // Once sending has failed: when to stop waiting for the host's close, and why.
        let mut lost: Option<(Instant, String)> = None;
        let end = 'open: loop {
            // What the calls so far asked for comes before anything else.
            for _ in 0..commands.len() {
                let Ok(command) = commands.try_recv() else {
                    break;
                };
                if let Some(end) = self.websocket_command(Some(command), &messages, &mut gets, &target.server) {
                    break 'open end;
                }
            }
            let wake = self.wake;
            let give_up = lost.as_ref().map(|(at, _)| *at);
            tokio::select! {
                command = commands.recv() => {
                    if let Some(end) = self.websocket_command(command, &messages, &mut gets, &target.server) {
                        break end;
                    }
                }
                received = stream.next() => {
                    let event = match received {
                        Some(Ok(Message::Text(text))) => Event::Text(text.as_str().to_owned()),
                        Some(Ok(Message::Binary(message))) => Event::Binary(message.into()),
                        Some(Ok(Message::Close(frame))) => {
                            break frame.map_or_else(
                                || End::Peer(1005, String::new()),
                                |frame| End::Peer(frame.code.into(), frame.reason.as_str().to_owned()),
                            );
                        }
                        // Pings are answered by the library.
                        Some(Ok(_)) => continue,
                        Some(Err(error)) => break read_failure(error),
                        None => break End::Fault(1006, LOST.into()),
                    };
                    // Only a WebTransport reader's event can fail.
                    let _ = self.deliver(event);
                }
                // `messages` is still open, so the writer ends here only by failing.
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

        let (code, reason) = match end {
            End::Peer(code, reason) => {
                // Reading on sends the answering close and sees the connection end.
                let _ = timeout(CLOSE_WAIT, async { while let Some(Ok(_)) = stream.next().await {} }).await;
                (code, reason)
            }
            // The connection is gone: there is nothing to say to it.
            End::Fault(1006, reason) => (1006, reason),
            End::Fault(code, reason) | End::Close(code, reason) => {
                if writing {
                    close(messages, writer, stream, code, reason.clone()).await;
                }
                (code, reason)
            }
            End::Dropped => return shared.requested_end(),
        };
        // Answers that have arrived are delivered; the other requests end with the session.
        while let Some(done) = gets.tasks.try_join_next() {
            if let Ok(Some(answer)) = done {
                self.answer(&mut gets, answer);
            }
        }
        while let Ok(part) = gets.parts.try_recv() {
            self.part(&mut gets, part);
        }
        AudioEnd::Closed { code, reason }
    }
}

#[cfg(test)]
mod tests {
    use std::io;
    use std::net::SocketAddr;
    use std::sync::{Arc, Mutex};

    use super::*;
    use crate::ResponseBody;

    #[derive(Clone, Default)]
    struct Ends(Arc<Mutex<Vec<AudioEnd>>>);

    impl AudioSink for Ends {
        fn opened(&mut self, _: &AudioHandle) -> super::super::Wake {
            None
        }
        fn text(&mut self, _: &AudioHandle, _: &str) -> super::super::Wake {
            None
        }
        fn take_block(&mut self, _: &AudioHandle, _: [u8; 16], _: Vec<u8>) -> super::super::Wake {
            None
        }
        fn take_end(&mut self, _: &AudioHandle, _: [u8; 16]) -> super::super::Wake {
            None
        }
        fn take_abandoned(&mut self, _: &AudioHandle, _: [u8; 16]) -> super::super::Wake {
            None
        }
        fn lane_block(&mut self, _: &AudioHandle, _: u8, _: Vec<u8>) -> super::super::Wake {
            None
        }
        fn resource(&mut self, _: &AudioHandle, _: u64, _: Result<ResponseBody, String>) -> super::super::Wake {
            None
        }
        fn wake(&mut self, _: &AudioHandle) -> super::super::Wake {
            None
        }
        fn closed(&mut self, _: &AudioHandle, end: AudioEnd) {
            self.0.lock().unwrap().push(end);
        }
    }

    fn stuck(_: &str, _: u16) -> io::Result<Vec<SocketAddr>> {
        std::thread::sleep(Duration::from_secs(5));
        Err(io::Error::other("too late"))
    }

    fn open_stuck(connect_timeout: Duration, ends: &Ends) -> AudioClient {
        let mut options = WebSocketOptions::new("ws://host.example/render-stream", "http://host.example/");
        options.connect_timeout = connect_timeout;
        let lookup = Lookup { resolve: stuck, pin: || {} };
        AudioClient::open_websocket_resolving(options, Box::new(ends.clone()), lookup).unwrap()
    }

    #[test]
    fn the_module_is_pinned_before_a_name_is_looked_up_and_not_for_an_address() {
        static CALLS: Mutex<Vec<&str>> = Mutex::new(Vec::new());
        fn pin() {
            CALLS.lock().unwrap().push("pin");
        }
        fn resolve(_: &str, _: u16) -> io::Result<Vec<SocketAddr>> {
            CALLS.lock().unwrap().push("resolve");
            Err(io::Error::other("no such name"))
        }
        for (host, calls) in [("127.0.0.1", &[][..]), ("[::1]", &[]), ("host.example", &["pin", "resolve"])] {
            let ends = Ends::default();
            // Nothing listens on port 9.
            let options = WebSocketOptions::new(format!("ws://{host}:9/r"), format!("http://{host}:9/"));
            let lookup = Lookup { resolve, pin };
            let client = AudioClient::open_websocket_resolving(options, Box::new(ends.clone()), lookup).unwrap();
            let started = Instant::now();
            while !client.finished() {
                assert!(started.elapsed() < Duration::from_secs(30), "{host} did not end");
                std::thread::sleep(Duration::from_millis(5));
            }
            assert_eq!(std::mem::take(&mut *CALLS.lock().unwrap()), calls, "{host}");
        }
    }

    #[test]
    fn a_name_lookup_holds_up_neither_the_drop_nor_the_timeout() {
        let ends = Ends::default();
        let client = open_stuck(Duration::from_secs(60), &ends);
        std::thread::sleep(Duration::from_millis(50));
        let started = Instant::now();
        drop(client);
        assert!(started.elapsed() < Duration::from_millis(500), "{:?}", started.elapsed());
        let dropped = AudioEnd::Closed { code: 1006, reason: "client dropped".into() };
        assert_eq!(*ends.0.lock().unwrap(), [dropped]);

        let ends = Ends::default();
        let started = Instant::now();
        let client = open_stuck(Duration::from_millis(100), &ends);
        while !client.finished() {
            assert!(started.elapsed() < Duration::from_secs(4), "the connect timeout did not end it");
            std::thread::sleep(Duration::from_millis(5));
        }
        assert_eq!(*ends.0.lock().unwrap(), [AudioEnd::NoAnswer]);
    }

    fn refusal(url: &str, base: &str, pem: &str) -> String {
        let mut options = WebSocketOptions::new(url, base);
        options.authorities_pem = pem.into();
        target(&options, SYSTEM_LOOKUP).err().expect("refused")
    }

    #[test]
    fn open_refuses_what_it_cannot_use() {
        assert!(refusal("nonsense", "http://h/", "").contains("invalid WebSocket URL"));
        assert!(refusal("http://h/x", "http://h/", "").contains("ws or wss"));
        assert!(refusal("ws://h/x", "nonsense", "").contains("invalid resource base"));
        for base in ["https://h/", "http://other/", "http://h:81/", "ws://h/"] {
            assert!(refusal("ws://h/secret-path", base, "").contains("host and port"), "{base}");
        }
        assert!(refusal("wss://h/x", "http://h/", "").contains("https"));
        assert!(refusal("ws://h/x", "http://h/a?b=1", "").contains("no query"));
        for pem in ["   ", "not a certificate", "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n"] {
            assert!(refusal("wss://h/x", "https://h/", pem).contains("no usable certificate"), "{pem:?}");
        }
    }

    #[test]
    fn urls_that_can_be_used() {
        for (url, base) in [
            ("ws://127.0.0.1:81/render-stream", "http://127.0.0.1:81/a/b/"),
            ("ws://[::1]:81/render-stream?x=1", "http://[::1]:81"),
            ("wss://Host.Example/r", "https://host.example:443/assets"),
            ("ws://h:80/r", "http://h/"),
        ] {
            assert!(target(&WebSocketOptions::new(url, base), SYSTEM_LOOKUP).is_ok(), "{url} {base}");
        }
    }
}

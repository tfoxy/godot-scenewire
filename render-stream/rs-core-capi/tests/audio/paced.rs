//! Asset bodies served in the steps a test gives, over both carriers: what of them the carrier
//! hands on before the rest is sent, how a body that does not end well is told, and what the track
//! plays of one that is still arriving.

use super::*;
use render_stream_wt_client::{
    AudioClient, AudioEnd, AudioHandle, AudioSink, Options, ResponseBody, Wake, WebSocketOptions,
};
use std::net::Ipv4Addr;
use wtransport::{Endpoint, ServerConfig, VarInt};

/// The most written at once, so that a body too large for the carrier is seen to wait.
const WRITE_BYTES: usize = 64 << 10;
/// How often a server looks for its next step.
const STEP_WAIT: Duration = Duration::from_millis(2);

enum Step {
    Piece(Vec<u8>),
    /// The stream ends here, whether or not the declared length is reached.
    Finish,
    /// The stream is reset; over HTTP the connection just closes.
    Reset,
}

/// What a server shows of the one request it paces.
#[derive(Default)]
struct Served {
    asked: AtomicUsize,
    /// The bytes of the body handed to the connection.
    written: AtomicUsize,
    /// The client gave the request up.
    given_up: AtomicBool,
}

/// The next request's body: its declared length and the steps that make it.
struct Body {
    declared: usize,
    steps: mpsc::Receiver<Step>,
}

/// One asset that the test serves step by step. The request for it takes what [`Paced::body`]
/// gave; dropping the sender ends the body as [`Step::Finish`] does.
#[derive(Clone, Default)]
pub(super) struct Paced {
    next: Arc<Mutex<Option<Body>>>,
    served: Arc<Served>,
}

impl Paced {
    fn body(&self, declared: usize) -> mpsc::Sender<Step> {
        let (give, steps) = mpsc::channel();
        *self.next.lock().unwrap() = Some(Body { declared, steps });
        give
    }

    fn take(&self) -> Body {
        let body = self.next.lock().unwrap().take().expect("one paced request");
        self.served.asked.fetch_add(1, Ordering::SeqCst);
        body
    }

    fn give_up(&self) {
        self.served.given_up.store(true, Ordering::SeqCst);
    }

    fn wait_given_up(&self) {
        wait("the client to give the request up", || {
            self.served.given_up.load(Ordering::SeqCst)
        });
    }

    pub(super) fn http(&self, mut stream: TcpStream) {
        let body = self.take();
        let head = format!(
            "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
            body.declared
        );
        stream.set_read_timeout(Some(STEP_WAIT)).unwrap();
        if stream.write_all(head.as_bytes()).is_err() {
            return self.give_up();
        }
        loop {
            match body.steps.try_recv() {
                Ok(Step::Piece(bytes)) => {
                    for chunk in bytes.chunks(WRITE_BYTES) {
                        if stream.write_all(chunk).is_err() {
                            return self.give_up();
                        }
                        self.served.written.fetch_add(chunk.len(), Ordering::SeqCst);
                    }
                }
                Ok(Step::Finish | Step::Reset) | Err(mpsc::TryRecvError::Disconnected) => return,
                Err(mpsc::TryRecvError::Empty) => {}
            }
            // With the whole body sent the client closes, as it should, and the next step is
            // still the test's to give.
            if self.served.written.load(Ordering::SeqCst) >= body.declared {
                std::thread::sleep(STEP_WAIT);
                continue;
            }
            // The client sends no more: a read that ends says it has closed.
            match stream.read(&mut [0]) {
                Ok(1..) => {}
                Err(e) if matches!(e.kind(), ErrorKind::WouldBlock | ErrorKind::TimedOut) => {}
                _ => return self.give_up(),
            }
        }
    }

    async fn stream(&self, mut send: wtransport::SendStream) {
        let body = self.take();
        let mut head = 200u16.to_le_bytes().to_vec();
        head.push(0);
        head.extend((body.declared as u32).to_le_bytes());
        if send.write_all(&head).await.is_err() {
            return self.give_up();
        }
        loop {
            match body.steps.try_recv() {
                Ok(Step::Piece(bytes)) => {
                    for chunk in bytes.chunks(WRITE_BYTES) {
                        if send.write_all(chunk).await.is_err() {
                            return self.give_up();
                        }
                        self.served.written.fetch_add(chunk.len(), Ordering::SeqCst);
                    }
                }
                Ok(Step::Finish) | Err(mpsc::TryRecvError::Disconnected) => {
                    let _ = send.finish().await;
                    return;
                }
                Ok(Step::Reset) => {
                    let _ = send.reset(VarInt::from_u32(1));
                    return;
                }
                Err(mpsc::TryRecvError::Empty) => {}
            }
            if tokio::time::timeout(STEP_WAIT, send.stopped())
                .await
                .is_ok()
            {
                return self.give_up();
            }
        }
    }
}

// ------------------------------------------------------------------------------ the hosts

/// A WebTransport host that speaks the live stream and paces its asset.
struct WtHost {
    url: String,
    certificate: String,
    out: tokio::sync::mpsc::UnboundedSender<String>,
    heard: Arc<Mutex<Vec<String>>>,
    sessions: Arc<AtomicUsize>,
    script: Script,
}

impl WtHost {
    /// Serves one session.
    fn start(paced: &Paced) -> Self {
        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        let cert = render_stream_net::cert::self_signed(Ipv4Addr::LOCALHOST.into()).unwrap();
        let config = ServerConfig::builder()
            .with_bind_address("127.0.0.1:0".parse().unwrap())
            .with_identity(cert.identity)
            .keep_alive_interval(Some(Duration::from_millis(200)))
            .build();
        let endpoint = {
            let _entered = runtime.enter();
            Endpoint::server(config).unwrap()
        };
        let port = endpoint.local_addr().unwrap().port();
        let (out, texts) = tokio::sync::mpsc::unbounded_channel();
        let heard = Arc::new(Mutex::new(Vec::new()));
        let sessions = Arc::new(AtomicUsize::new(0));
        let (paced, their_heard, their_sessions) = (paced.clone(), heard.clone(), sessions.clone());
        // Left running: the test's process ends it.
        std::thread::spawn(move || {
            runtime.block_on(async move {
                let request = endpoint.accept().await.await.unwrap();
                let connection = request.accept().await.unwrap();
                their_sessions.store(1, Ordering::SeqCst);
                let mut texts = Some(texts);
                while let Ok((send, mut recv)) = connection.accept_bi().await {
                    let (paced, heard) = (paced.clone(), their_heard.clone());
                    let mut kind = [0u8];
                    recv.read_exact(&mut kind).await.unwrap();
                    match kind[0] {
                        0 => {
                            let texts = texts.take().expect("one live stream");
                            tokio::spawn(live(send, recv, texts, heard));
                        }
                        1 => {
                            tokio::spawn(async move {
                                // The request, up to its end.
                                let mut chunk = [0u8; 512];
                                while let Ok(Some(_)) = recv.read(&mut chunk).await {}
                                paced.stream(send).await;
                            });
                        }
                        other => panic!("a stream of type {other}"),
                    }
                }
                endpoint.wait_idle().await;
            });
        });
        Self {
            url: format!("https://127.0.0.1:{port}/render-stream?protocol={AUDIO_SP}"),
            certificate: cert.sha256,
            out,
            heard,
            sessions,
            script: Script::new(),
        }
    }
}

/// The live stream's messages, each one a kind byte, a length and that many bytes.
async fn live(
    mut send: wtransport::SendStream,
    mut recv: wtransport::RecvStream,
    mut texts: tokio::sync::mpsc::UnboundedReceiver<String>,
    heard: Arc<Mutex<Vec<String>>>,
) {
    tokio::spawn(async move {
        let mut head = [0u8; 5];
        while recv.read_exact(&mut head).await.is_ok() {
            let mut body = vec![0; u32::from_le_bytes(head[1..].try_into().unwrap()) as usize];
            if recv.read_exact(&mut body).await.is_err() {
                break;
            }
            heard.lock().unwrap().push(String::from_utf8(body).unwrap());
        }
    });
    while let Some(text) = texts.recv().await {
        let mut message = vec![1u8];
        message.extend((text.len() as u32).to_le_bytes());
        message.extend(text.as_bytes());
        if send.write_all(&message).await.is_err() {
            break;
        }
    }
}

impl AudioHost for WtHost {
    fn script(&mut self) -> &mut Script {
        &mut self.script
    }

    fn open(&self, track: &Track) {
        assert!(
            track.open_with(&self.url, &self.certificate, 0, "", CREDENTIAL, TOKEN),
            "{}",
            track.reason()
        );
    }

    fn opened(&self) -> usize {
        self.sessions.load(Ordering::SeqCst)
    }

    fn hang_up(&self, _: u16, _: &str) {
        unimplemented!("no test here ends a session from the host")
    }

    fn has(&self) -> String {
        first_have(self.heard.lock().unwrap().clone())
    }

    fn closed(&self) -> (u16, String) {
        unimplemented!("no test here reads the client's close")
    }

    fn accept(&mut self) -> String {
        wait("the hello", || !self.heard.lock().unwrap().is_empty());
        self.heard.lock().unwrap()[0].clone()
    }

    fn say(&self, text: &str) {
        assert!(self.out.send(text.to_string()).is_ok(), "send");
    }

    fn media(&self, class: u8, _: u32, _: u32, bytes: Vec<u8>) {
        assert_eq!(class, MEDIA_CONTROL, "no test here sends blocks");
        self.say(std::str::from_utf8(&bytes).unwrap());
    }
}

fn websocket_host(paced: &Paced) -> WsHost {
    let host = WsHost::start();
    *host.served.paced.lock().unwrap() = Some(paced.clone());
    host
}

// ------------------------------------------------------------------------------ the carrier

#[derive(Debug, PartialEq, Eq)]
enum Got {
    Opened,
    Head(u64, u16),
    Piece(u64, usize),
    End(u64, Result<(), String>),
    Closed,
}

#[derive(Default)]
struct Log {
    got: Mutex<Vec<Got>>,
    /// The bytes of the pieces, in the order they came.
    body: Mutex<Vec<u8>>,
    /// While set, a piece's call does not return.
    hold: AtomicBool,
}

impl Log {
    fn push(&self, got: Got) -> Wake {
        self.got.lock().unwrap().push(got);
        None
    }

    fn has(&self, wanted: impl Fn(&Got) -> bool) -> bool {
        self.got.lock().unwrap().iter().any(wanted)
    }

    fn bytes(&self) -> usize {
        self.body.lock().unwrap().len()
    }

    fn wait_bytes(&self, bytes: usize) {
        wait(&format!("{bytes} bytes"), || self.bytes() >= bytes);
    }

    fn wait_end(&self, id: u64) -> Result<(), String> {
        wait("the request's end", || {
            self.has(|g| matches!(g, Got::End(of, _) if *of == id))
        });
        let got = self.got.lock().unwrap();
        got.iter()
            .find_map(|g| match g {
                Got::End(of, result) if *of == id => Some(result.clone()),
                _ => None,
            })
            .unwrap()
    }
}

struct Sink(Arc<Log>);

impl AudioSink for Sink {
    fn opened(&mut self, _: &AudioHandle) -> Wake {
        self.0.push(Got::Opened)
    }
    fn text(&mut self, _: &AudioHandle, _: &str) -> Wake {
        None
    }
    fn take_block(&mut self, _: &AudioHandle, _: [u8; 16], _: Vec<u8>) -> Wake {
        None
    }
    fn take_end(&mut self, _: &AudioHandle, _: [u8; 16]) -> Wake {
        None
    }
    fn take_abandoned(&mut self, _: &AudioHandle, _: [u8; 16]) -> Wake {
        None
    }
    fn lane_block(&mut self, _: &AudioHandle, _: u8, _: Vec<u8>) -> Wake {
        None
    }
    fn resource(&mut self, _: &AudioHandle, _: u64, _: Result<ResponseBody, String>) -> Wake {
        panic!("a whole answer to a request for pieces")
    }
    fn resource_head(&mut self, _: &AudioHandle, id: u64, status: u16) -> Wake {
        self.0.push(Got::Head(id, status))
    }
    fn resource_piece(&mut self, _: &AudioHandle, id: u64, bytes: &[u8]) -> Wake {
        wait("the sink's release", || !self.0.hold.load(Ordering::SeqCst));
        self.0.body.lock().unwrap().extend_from_slice(bytes);
        self.0.push(Got::Piece(id, bytes.len()))
    }
    fn resource_end(&mut self, _: &AudioHandle, id: u64, result: Result<(), String>) -> Wake {
        self.0.push(Got::End(id, result))
    }
    fn wake(&mut self, _: &AudioHandle) -> Wake {
        None
    }
    fn closed(&mut self, _: &AudioHandle, _: AudioEnd) {
        self.0.push(Got::Closed);
    }
}

#[derive(Clone, Copy, Debug)]
enum Carrier {
    WebTransport,
    WebSocket,
}

const CARRIERS: [Carrier; 2] = [Carrier::WebTransport, Carrier::WebSocket];
/// A body that does not move for this long has stalled.
const STALL: Duration = Duration::from_secs(1);

/// An open session of the carrier's client, asking for one asset in pieces.
struct Asking {
    client: AudioClient,
    log: Arc<Log>,
    paced: Paced,
    steps: mpsc::Sender<Step>,
    id: u64,
    _host: Box<dyn AudioHost>,
}

impl Asking {
    fn start(carrier: Carrier, declared: usize) -> Self {
        Self::start_idle(carrier, declared, STALL)
    }

    /// `idle` is the WebTransport client's idle timeout, which is its stall timeout too.
    fn start_idle(carrier: Carrier, declared: usize, idle: Duration) -> Self {
        let paced = Paced::default();
        let steps = paced.body(declared);
        let log = Arc::new(Log::default());
        let sink = Box::new(Sink(log.clone()));
        let (client, host): (_, Box<dyn AudioHost>) = match carrier {
            Carrier::WebTransport => {
                let host = WtHost::start(&paced);
                let mut options = Options::new(&host.url, vec![host.certificate.clone()], 0);
                options.idle_timeout = idle;
                (AudioClient::open(options, sink).unwrap(), Box::new(host))
            }
            Carrier::WebSocket => {
                let host = websocket_host(&paced);
                let mut options = WebSocketOptions::new(host.url(), host.base());
                options.stall_timeout = STALL;
                (
                    AudioClient::open_websocket(options, sink).unwrap(),
                    Box::new(host),
                )
            }
        };
        wait("the session", || log.has(|g| *g == Got::Opened));
        // The path the WebSocket host paces; the WebTransport host paces whatever is asked for.
        let path = format!("/resources/sha256/{SAMPLE_HASH}");
        let id = client.handle().get_pieces(&path, TOKEN);
        Self {
            client,
            log,
            paced,
            steps,
            id,
            _host: host,
        }
    }

    fn give(&self, step: Step) {
        assert!(self.steps.send(step).is_ok(), "the server is gone");
    }
}

/// Bytes that show their order.
fn counted(len: usize) -> Vec<u8> {
    (0..len).map(|i| (i % 251) as u8).collect()
}

#[test]
fn a_body_is_handed_on_as_it_is_sent() {
    let _turn = serial();
    for carrier in CARRIERS {
        let asked = Asking::start(carrier, 3000);
        let body = counted(3000);
        for end in [100, 1100, 3000] {
            asked.give(Step::Piece(body[asked.log.bytes()..end].to_vec()));
            // Each arrives while the next is not yet sent.
            asked.log.wait_bytes(end);
        }
        asked.give(Step::Finish);
        assert_eq!(asked.log.wait_end(asked.id), Ok(()), "{carrier:?}");
        assert_eq!(*asked.log.body.lock().unwrap(), body, "{carrier:?}");
        assert!(asked.log.has(|g| *g == Got::Head(asked.id, 200)));
    }
}

#[test]
fn a_body_that_stops_short_or_is_reset_ends_with_the_reason() {
    let _turn = serial();
    for carrier in CARRIERS {
        for (last, why) in [
            (None, "resource reply: stalled"),
            (Some(Step::Finish), "resource reply: "),
            (Some(Step::Reset), "resource reply: "),
        ] {
            let stops = last.is_none();
            let asked = Asking::start(carrier, 3000);
            asked.give(Step::Piece(counted(1000)));
            asked.log.wait_bytes(1000);
            let since = Instant::now();
            if let Some(last) = last {
                asked.give(last);
            }
            let ended = asked.log.wait_end(asked.id).expect_err("a short body");
            assert!(ended.starts_with(why), "{carrier:?}: {ended}");
            assert_eq!(asked.log.bytes(), 1000);
            if stops {
                assert!(
                    since.elapsed() >= STALL * 3 / 4,
                    "{carrier:?}: given up early"
                );
                asked.paced.wait_given_up();
            }
        }
    }
}

#[test]
fn a_request_given_up_mid_body_leaves_nothing_behind() {
    let _turn = serial();
    for carrier in CARRIERS {
        // Cancelled: no more of it is delivered, its end included.
        let asked = Asking::start(carrier, 3000);
        asked.give(Step::Piece(counted(1000)));
        asked.log.wait_bytes(1000);
        asked.client.handle().cancel(asked.id);
        asked.paced.wait_given_up();
        assert!(!asked.log.has(|g| matches!(g, Got::End(..))), "{carrier:?}");

        // The session closed: the request ends before the session does.
        let asked = Asking::start(carrier, 3000);
        asked.give(Step::Piece(counted(1000)));
        asked.log.wait_bytes(1000);
        asked.client.handle().close(1000, "");
        asked.paced.wait_given_up();
        wait("closed", || asked.log.has(|g| *g == Got::Closed));
        let got = asked.log.got.lock().unwrap();
        let lost = Got::End(asked.id, Err("session closed".into()));
        assert_eq!(
            got[got.len() - 2..],
            [lost, Got::Closed],
            "{carrier:?}: {got:?}"
        );
    }
}

#[test]
fn a_busy_sink_leaves_the_body_in_the_transport() {
    let _turn = serial();
    const BODY: usize = 64 << 20;
    for carrier in CARRIERS {
        // A sink's call holds the network thread. Over WebTransport the connection sends
        // nothing meanwhile and ends after its idle timeout, which has to outlast the hold
        // here; that such a call is no stall is for resource.rs's own test.
        let asked = Asking::start_idle(carrier, BODY, STALL * 4);
        asked.log.hold.store(true, Ordering::SeqCst);
        asked.give(Step::Piece(vec![7; BODY]));
        let written = || asked.paced.served.written.load(Ordering::SeqCst);
        wait("the body to start", || written() > 0);
        std::thread::sleep(STALL * 3 / 2);
        // What the sockets and the windows hold, and no more: not the body. Over a WebSocket
        // the time passed is past the stall timeout, which does not run while the sink is
        // busy.
        assert!(written() < BODY / 2, "{carrier:?}: {} taken", written());
        asked.log.hold.store(false, Ordering::SeqCst);
        asked.log.wait_bytes(BODY);
        asked.give(Step::Finish);
        assert_eq!(asked.log.wait_end(asked.id), Ok(()), "{carrier:?}");
    }
}

// ------------------------------------------------------------------------------ the track

/// An open track playing a looped voice of `SAMPLE_HASH`, whose asset has not been sent.
struct Playing {
    track: Track,
    playback: Playback,
    paced: Paced,
    steps: mpsc::Sender<Step>,
    host: Box<dyn AudioHost>,
}

const LOOPED: &str = r#""channels":2,"rate":48000,"length_ms":200,"loop":{"mode":"forward","begin":0,"end":9600},"store":true"#;
const START: &str =
    r#""voice":1,"sample":1,"bus":0,"offset_s":0,"pitch":1,"volumes":[1,1,0,0,0,0,0,0]"#;

impl Playing {
    fn start(carrier: Carrier) -> Self {
        let paced = Paced::default();
        let steps = paced.body(wav(9600).len());
        let mut host: Box<dyn AudioHost> = match carrier {
            Carrier::WebTransport => Box::new(WtHost::start(&paced)),
            Carrier::WebSocket => Box::new(websocket_host(&paced)),
        };
        let track = Track::new();
        host.open(&track);
        host.serve();
        track.wait(STATE_PLAYING);
        let playback = track.render().expect("the render side");
        host.event(
            "sample",
            &format!(
                r#""id":1,"variants":[{{"codec":"wav","hash":"{SAMPLE_HASH}","bytes":38444}}],{LOOPED}"#
            ),
        );
        // At a capture time still ahead, so the voice joins at its offset however long its pieces
        // take, not at one that depends on when they came.
        let t = CAPTURE_US + 3_600_000_000;
        host.say(&format!(r#"{{"type":"start","t":{t},"s":20,{START}}}"#));
        Self {
            track,
            playback,
            paced,
            steps,
            host,
        }
    }

    fn give(&self, bytes: &[u8]) {
        assert!(
            self.steps.send(Step::Piece(bytes.to_vec())).is_ok(),
            "the server is gone"
        );
    }
}

#[test]
fn a_voice_is_heard_before_the_last_piece_of_its_sample_is_sent() {
    let _turn = serial();
    for carrier in CARRIERS {
        let playing = Playing::start(carrier);
        let body = wav(9600);
        // Half of it, 100 ms.
        let half = 44 + 19_200;
        playing.give(&body[..half]);
        assert!(
            playing.playback.hears() > HEARD / 4.0,
            "{carrier:?}: not heard"
        );
        assert_eq!(playing.paced.served.written.load(Ordering::SeqCst), half);

        playing.give(&body[half..]);
        assert!(playing.steps.send(Step::Finish).is_ok());
        // The loop goes on, and the sample is kept: the next voice asks for nothing.
        playing.playback.loudest(40);
        assert!(
            playing.playback.loudest(10) > HEARD / 4.0,
            "{carrier:?}: the loop"
        );
        playing.host.event("stop", r#""voice":1,"reason":"stop""#);
        playing.playback.loudest(20);
        playing
            .host
            .event("start", &START.replace(r#""voice":1"#, r#""voice":2"#));
        playing.playback.hears();
        assert_eq!(
            playing.paced.served.asked.load(Ordering::SeqCst),
            1,
            "{carrier:?}"
        );
        let counters = playing.track.counters();
        assert_eq!(counters.samples_unplayable, 0, "{carrier:?}");
        assert!(counters.sample_bytes > 0, "{carrier:?}");
    }
}

#[test]
fn a_body_with_another_digest_ends_its_voice_over_either_carrier() {
    let _turn = serial();
    for carrier in CARRIERS {
        let playing = Playing::start(carrier);
        let mut body = wav(9600);
        *body.last_mut().unwrap() ^= 1;
        let half = 44 + 19_200;
        playing.give(&body[..half]);
        playing.playback.hears();
        playing.give(&body[half..]);
        assert!(playing.steps.send(Step::Finish).is_ok());
        wait("the digest's verdict", || {
            playing.track.counters().samples_unplayable == 1
        });
        playing.playback.loudest(20);
        let after = playing.playback.loudest(10);
        assert!(after < 0.001, "{carrier:?}: the voice plays on, {after}");
        assert_eq!(playing.track.counters().sample_bytes, 0, "{carrier:?}");
    }
}

#[test]
fn a_track_closed_mid_body_leaves_nothing_behind() {
    let _turn = serial();
    for carrier in CARRIERS {
        let playing = Playing::start(carrier);
        playing.give(&wav(9600)[..2000]);
        wait("the piece to be sent", || {
            playing.paced.served.written.load(Ordering::SeqCst) == 2000
        });
        playing.track.close();
        playing.paced.wait_given_up();
        wait("the network thread's end", || {
            playing.track.poll();
            threads_are(0)
        });
    }
}

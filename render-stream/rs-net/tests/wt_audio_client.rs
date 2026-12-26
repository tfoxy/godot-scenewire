//! The WebTransport client's audio session (rs-wt-client) against the `wt` carrier and the fake
//! host of `common`, and against a bare server for what the carrier never sends.

mod common;

use std::future::Future;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant};

use common::*;
use render_stream_net::abi::{MEDIA_CONTROL, MEDIA_END_GROUP, MEDIA_LANE, MEDIA_TAKE, MEDIA_TEXT};
use render_stream_net::wt::wt_error_to_h3;
use render_stream_wt_client::{
    AudioClient, AudioEnd, AudioHandle, AudioSink, Client, MediaParser, MediaStream, NotOpen, Options, ResponseBody,
    State, Wake, MAX_BLOCK_BYTES,
};
use wtransport::endpoint::endpoint_side;
use wtransport::{Connection, Endpoint, RecvStream, SendStream, VarInt};

const SP24: &str = "render-stream.24";
const AUDIO_SP: &str = "render-stream-audio.1";
const KEY_A: [u8; 16] = [0xa1; 16];
const KEY_B: [u8; 16] = [0xb2; 16];
const FIRST: u8 = 1;
const LAST: u8 = 2;
const HELLO: &str = r#"{"type":"track-hello","protocol":"render-stream-audio/1","kind":"audio"}"#;

// ------------------------------------------------------------------------------ the sink

/// Everything a sink was called with, in order.
#[derive(Clone, Debug, PartialEq)]
enum Got {
    Opened,
    Text(String),
    Take([u8; 16], Vec<u8>),
    TakeEnd([u8; 16]),
    Abandoned([u8; 16]),
    Lane(u8, Vec<u8>),
    Resource(u64, Result<(u16, u8, Vec<u8>), String>),
    /// A wake, and whether a text was taken, as a sink with a [`Quirk`] records them.
    Woken,
    Sent(bool),
    Closed(AudioEnd),
}

#[derive(Clone, Default)]
struct Log(Arc<Mutex<Vec<Got>>>);

impl Log {
    fn push(&self, got: Got) {
        self.0.lock().unwrap().push(got);
    }

    fn all(&self) -> Vec<Got> {
        self.0.lock().unwrap().clone()
    }

    fn count(&self, f: impl Fn(&Got) -> bool) -> usize {
        self.0.lock().unwrap().iter().filter(|g| f(g)).count()
    }

    fn wait(&self, what: &str, f: impl Fn(&[Got]) -> bool) {
        let deadline = Instant::now() + Duration::from_secs(30);
        while !f(&self.0.lock().unwrap()) {
            assert!(Instant::now() < deadline, "timed out waiting for {what}: {:?}", brief(&self.all()));
            std::thread::sleep(Duration::from_millis(2));
        }
    }

    fn wait_for(&self, got: Got) {
        self.wait(&format!("{:?}", brief(std::slice::from_ref(&got))), |all| all.contains(&got));
    }

    /// The session's end; it comes once, after everything else.
    fn closed(&self) -> AudioEnd {
        self.wait("closed", |all| all.iter().any(|g| matches!(g, Got::Closed(_))));
        let all = self.all();
        assert_eq!(all.iter().filter(|g| matches!(g, Got::Closed(_))).count(), 1);
        match all.last() {
            Some(Got::Closed(end)) => end.clone(),
            other => panic!("after closed: {other:?}"),
        }
    }

    fn still_open(&self) {
        assert_eq!(self.count(|g| matches!(g, Got::Closed(_))), 0, "{:?}", brief(&self.all()));
    }

    fn take(&self, key: [u8; 16]) -> Vec<Vec<u8>> {
        self.all()
            .into_iter()
            .filter_map(|g| match g {
                Got::Take(k, b) if k == key => Some(b),
                _ => None,
            })
            .collect()
    }

    fn lane(&self, lane: u8) -> Vec<Vec<u8>> {
        self.all()
            .into_iter()
            .filter_map(|g| match g {
                Got::Lane(l, b) if l == lane => Some(b),
                _ => None,
            })
            .collect()
    }
}

/// A log without the bulk of its blocks.
fn brief(all: &[Got]) -> Vec<String> {
    all.iter()
        .map(|g| match g {
            Got::Take(k, b) => format!("Take({:02x}, {} B)", k[0], b.len()),
            Got::Lane(l, b) => format!("Lane({l}, {} B)", b.len()),
            Got::Resource(id, r) => format!("Resource({id}, {:?})", r.as_ref().map(|(s, c, b)| (s, c, b.len()))),
            other => format!("{other:?}"),
        })
        .collect()
}

/// Records every call and asks for no wake.
struct Recorder(Log);

impl AudioSink for Recorder {
    fn opened(&mut self, _: &AudioHandle) -> Wake {
        self.0.push(Got::Opened);
        None
    }
    fn text(&mut self, _: &AudioHandle, text: &str) -> Wake {
        self.0.push(Got::Text(text.to_string()));
        None
    }
    fn take_block(&mut self, _: &AudioHandle, key_id: [u8; 16], block: Vec<u8>) -> Wake {
        self.0.push(Got::Take(key_id, block));
        None
    }
    fn take_end(&mut self, _: &AudioHandle, key_id: [u8; 16]) -> Wake {
        self.0.push(Got::TakeEnd(key_id));
        None
    }
    fn take_abandoned(&mut self, _: &AudioHandle, key_id: [u8; 16]) -> Wake {
        self.0.push(Got::Abandoned(key_id));
        None
    }
    fn lane_block(&mut self, _: &AudioHandle, lane: u8, block: Vec<u8>) -> Wake {
        self.0.push(Got::Lane(lane, block));
        None
    }
    fn resource(&mut self, _: &AudioHandle, id: u64, result: Result<ResponseBody, String>) -> Wake {
        self.0.push(Got::Resource(id, result.map(|r| (r.status, r.coding, r.body))));
        None
    }
    fn wake(&mut self, _: &AudioHandle) -> Wake {
        panic!("a wake nothing asked for")
    }
    fn closed(&mut self, _: &AudioHandle, end: AudioEnd) {
        self.0.push(Got::Closed(end));
    }
}

fn record(options: Options) -> (AudioClient, Log) {
    record_quirky(options, None)
}

/// What a [`Quirky`] sink does beyond recording.
enum Quirk {
    /// Holds the network thread at its first take block until the test sends.
    Holds(std::sync::mpsc::Receiver<()>),
    /// Panics on the first text.
    Panics,
    /// Cancels this request from a resource's answer.
    Cancels(u64),
    /// Takes a while over each take call, then tries a text.
    Probes,
    /// Asks for a wake shortly after a take's end.
    Wakes,
}

/// Records as [`Recorder`] does, with a quirk.
struct Quirky(Recorder, Option<Quirk>);

impl Quirky {
    fn probe(&self, session: &AudioHandle) {
        if matches!(self.1, Some(Quirk::Probes)) {
            std::thread::sleep(Duration::from_millis(10));
            self.0 .0.push(Got::Sent(session.send_text("probe").is_ok()));
        }
    }
}

impl AudioSink for Quirky {
    fn opened(&mut self, session: &AudioHandle) -> Wake {
        self.0.opened(session)
    }
    fn text(&mut self, session: &AudioHandle, text: &str) -> Wake {
        assert!(!matches!(self.1, Some(Quirk::Panics)), "the sink panics, as the test asks");
        self.0.text(session, text)
    }
    fn take_block(&mut self, session: &AudioHandle, key_id: [u8; 16], block: Vec<u8>) -> Wake {
        let wake = self.0.take_block(session, key_id, block);
        if let Some(Quirk::Holds(release)) = &self.1 {
            release.recv_timeout(Duration::from_secs(30)).expect("released");
            self.1 = None;
        }
        self.probe(session);
        wake
    }
    fn take_end(&mut self, session: &AudioHandle, key_id: [u8; 16]) -> Wake {
        let wake = self.0.take_end(session, key_id);
        self.probe(session);
        if matches!(self.1, Some(Quirk::Wakes)) {
            return Some(Instant::now() + Duration::from_millis(100));
        }
        wake
    }
    fn take_abandoned(&mut self, session: &AudioHandle, key_id: [u8; 16]) -> Wake {
        self.0.take_abandoned(session, key_id)
    }
    fn lane_block(&mut self, session: &AudioHandle, lane: u8, block: Vec<u8>) -> Wake {
        self.0.lane_block(session, lane, block)
    }
    fn resource(&mut self, session: &AudioHandle, id: u64, result: Result<ResponseBody, String>) -> Wake {
        let wake = self.0.resource(session, id, result);
        if let Some(Quirk::Cancels(other)) = self.1 {
            session.cancel(other);
        }
        wake
    }
    fn wake(&mut self, session: &AudioHandle) -> Wake {
        if matches!(self.1, Some(Quirk::Wakes)) {
            self.0 .0.push(Got::Woken);
            return None;
        }
        self.0.wake(session)
    }
    fn closed(&mut self, session: &AudioHandle, end: AudioEnd) {
        self.0.closed(session, end)
    }
}

fn record_quirky(options: Options, quirk: Option<Quirk>) -> (AudioClient, Log) {
    let log = Log::default();
    let sink = Quirky(Recorder(log.clone()), quirk);
    let client = AudioClient::open(options, Box::new(sink)).expect("open");
    (client, log)
}

// ------------------------------------------------------------------------------ the carrier

fn harness(adjust: impl FnOnce(&mut Opts)) -> Harness {
    let mut opts = Opts {
        token: TOKEN.into(),
        extra: vec![
            ("subprotocols", SP24.into()),
            ("hello_token_subprotocols", SP24.into()),
            ("track_subprotocols", AUDIO_SP.into()),
        ],
        ..Default::default()
    };
    adjust(&mut opts);
    Harness::start(opts)
}

fn url(port: i32, protocol: &str) -> String {
    format!("https://127.0.0.1:{port}/render-stream?protocol={protocol}")
}

fn options(h: &Harness) -> Options {
    Options::new(url(h.info().port, AUDIO_SP), vec![h.hash.clone()], 0)
}

/// An open session and the host's number for it.
fn open(h: &Harness, options: Options) -> (AudioClient, Log, u32) {
    let opened = h.events().iter().filter(|e| matches!(e, Ev::Opened { .. })).count();
    let (client, log) = record(options);
    log.wait_for(Got::Opened);
    let local = h.wait_opened(opened);
    (client, log, local)
}

fn media(h: &Harness, local: u32, class: u8, group: u32, flags: u32, bytes: Vec<u8>) {
    let buf = h.buf(bytes);
    let send = h.vt.send_media.expect("media ABI tail");
    assert_eq!(unsafe { send(h.vt.self_, local, class, group, flags, 0, buf) }, 1);
}

fn hex(key: [u8; 16]) -> String {
    key.iter().map(|b| format!("{b:02x}")).collect()
}

fn take_start(h: &Harness, local: u32, stream: u32, key: [u8; 16]) -> String {
    let text = format!(r#"{{"type":"take-start","key_id":"{}","stream":{stream},"frames":2}}"#, hex(key));
    media(h, local, MEDIA_CONTROL, 0, MEDIA_TEXT, text.clone().into_bytes());
    text
}

/// A block of `payload` bytes; only its flags and its length mean anything to this client.
fn block(flags: u8, seq: u32, payload: usize) -> Vec<u8> {
    let mut b = body(48 + payload, seq as u8);
    b[4] = flags;
    b[12..16].copy_from_slice(&seq.to_le_bytes());
    b
}

fn takes_blocks(n: u32, payload: impl Fn(u32) -> usize) -> Vec<Vec<u8>> {
    (0..n).map(|i| block(if i == 0 { FIRST } else { 0 } | if i + 1 == n { LAST } else { 0 }, i, payload(i))).collect()
}

#[test]
fn takes_lanes_and_texts_arrive_whole_and_before_the_hosts_close() {
    let h = harness(|_| {});
    let (client, log, local) = open(&h, options(&h));
    assert_eq!(client.handle().send_text(HELLO), Ok(()));
    h.wait("hello", |_| (h.texts(local) == [HELLO]).then_some(()));

    let start_a = take_start(&h, local, 7, KEY_A);
    let start_b = take_start(&h, local, 9, KEY_B);
    // The largest legal block, the header alone, and a spread between.
    let sizes = |i: u32| [MAX_BLOCK_BYTES - 48, 0, 4, 1200, 4096][i as usize % 5];
    let (a, b) = (takes_blocks(12, sizes), takes_blocks(3, sizes));
    for (i, block) in a.iter().enumerate() {
        media(&h, local, MEDIA_TAKE, 7, if i + 1 == a.len() { MEDIA_END_GROUP } else { 0 }, block.clone());
        if let Some(block) = b.get(i) {
            media(&h, local, MEDIA_TAKE, 9, if i + 1 == b.len() { MEDIA_END_GROUP } else { 0 }, block.clone());
        }
    }
    // Twenty lane blocks: two whole segments of eight and part of a third.
    let lane: Vec<Vec<u8>> = (0..20).map(|i| block(0, i, 2048)).collect();
    for block in &lane {
        media(&h, local, MEDIA_LANE, 3, 0, block.clone());
    }
    h.close(local, 1000, "done");

    assert_eq!(log.closed(), AudioEnd::Closed { code: 1000, reason: "done".into() });
    assert!(log.take(KEY_A) == a, "take A, whole and in order");
    assert!(log.take(KEY_B) == b, "take B, whole and in order");
    for key in [KEY_A, KEY_B] {
        assert_eq!(log.count(|g| *g == Got::TakeEnd(key)), 1);
        let all = log.all();
        let end = all.iter().position(|g| *g == Got::TakeEnd(key)).unwrap();
        assert!(all[end..].iter().all(|g| !matches!(g, Got::Take(k, _) if *k == key)), "the end is last");
    }
    // Segments are streams of their own, so only the order within one is promised.
    let mut got = log.lane(3);
    for segment in lane.chunks(8) {
        let seen: Vec<_> = got.iter().filter(|b| segment.contains(b)).cloned().collect();
        assert!(seen == segment, "a lane segment in order");
    }
    got.sort_by_key(|b| u32::from_le_bytes([b[12], b[13], b[14], b[15]]));
    assert!(got == lane);
    for text in [start_a, start_b] {
        assert_eq!(log.count(|g| *g == Got::Text(text.clone())), 1);
    }
    assert_eq!(h.wait_closed(local), (1000, "done".to_string()));
}

#[test]
fn a_view_and_an_audio_session_at_once_with_one_prefix() {
    let h = harness(|_| {});
    let prefix = *b"one view's lease";
    let relay = relay(h.info().port);
    let mut view = Options::new(url(h.info().port, SP24), vec![h.hash.clone()], 1 << 20);
    view.connection_id_prefix = Some(prefix);
    let view = Client::open(view).expect("open");
    let mut audio = Options::new(url(relay.port, AUDIO_SP), vec![h.hash.clone()], 0);
    audio.connection_id_prefix = Some(prefix);
    let (audio, log) = record(audio);
    log.wait_for(Got::Opened);
    log.wait("the view", |_| view.state() == State::Open);
    let (first, second) = (h.wait_opened(0), h.wait_opened(1));
    assert!(view.send_text("view"));
    assert_eq!(audio.handle().send_text("audio"), Ok(()));
    h.wait("both texts", |_| (h.texts(first).len() + h.texts(second).len() == 2).then_some(()));
    assert_eq!(view.state(), State::Open);
    log.still_open();
    // A QUIC long header (RFC 9000, 17.2): the destination connection ID and its length.
    let packet = relay.first.get().expect("a datagram");
    assert_eq!(packet[5], 20);
    assert_eq!(packet[6..22], prefix);
}

/// A UDP relay in front of the carrier for one client, keeping the first datagram it sent.
struct Relay {
    port: i32,
    first: Arc<OnceLock<Vec<u8>>>,
    _runtime: tokio::runtime::Runtime,
}

fn relay(server: i32) -> Relay {
    let runtime = tokio::runtime::Builder::new_multi_thread().worker_threads(1).enable_all().build().unwrap();
    let front = runtime.block_on(tokio::net::UdpSocket::bind("127.0.0.1:0")).unwrap();
    let back = runtime.block_on(tokio::net::UdpSocket::bind("127.0.0.1:0")).unwrap();
    runtime.block_on(back.connect(format!("127.0.0.1:{server}"))).unwrap();
    let port = i32::from(front.local_addr().unwrap().port());
    let first = Arc::new(OnceLock::new());
    let seen = first.clone();
    runtime.spawn(async move {
        let mut client = None;
        let (mut up, mut down) = (vec![0u8; 65536], vec![0u8; 65536]);
        loop {
            tokio::select! {
                Ok((n, from)) = front.recv_from(&mut up) => {
                    client = Some(from);
                    seen.get_or_init(|| up[..n].to_vec());
                    let _ = back.send(&up[..n]).await;
                }
                Ok(n) = back.recv(&mut down) => {
                    if let Some(to) = client {
                        let _ = front.send_to(&down[..n], to).await;
                    }
                }
            }
        }
    });
    Relay { port, first, _runtime: runtime }
}

#[test]
fn resources_carry_their_own_token_and_are_answered_once() {
    let h = harness(|_| {});
    let (client, log, _) = open(&h, options(&h));
    let session = client.handle();
    let path = |hash: &str| format!("/resources/sha256/{hash}");
    let audio_credential = "cd".repeat(32);

    let wav = session.get(&path(HASH_A), TOKEN);
    log.wait_for(Got::Resource(wav, Ok((200, 0, body(300_000, 7)))));
    let refused = session.get(&path(HASH_B), &audio_credential);
    log.wait_for(Got::Resource(refused, Ok((401, 0, Vec::new()))));
    let unusable = session.get(&"a".repeat(70_000), TOKEN);
    log.wait_for(Got::Resource(unusable, Err("resource path too long".into())));

    // The host takes SLOW_MS over this one.
    let cancelled = session.get(&path(HASH_S), TOKEN);
    session.cancel(cancelled);
    std::thread::sleep(Duration::from_millis(SLOW_MS + 300));
    let after = session.get(&path(HASH_B), TOKEN);
    log.wait_for(Got::Resource(after, Ok((200, 0, body(10, 9)))));
    assert_eq!(log.count(|g| matches!(g, Got::Resource(id, _) if *id == cancelled)), 0);

    // A request the session's end finds unanswered fails, before closed.
    let slow = || h.fake.lookups.lock().unwrap().iter().filter(|(hash, ..)| hash == HASH_S).count();
    let before = slow();
    let pending = session.get(&path(HASH_S), TOKEN);
    h.wait("the slow lookup", |_| (slow() > before).then_some(()));
    session.close(1000, "done");
    assert_eq!(log.closed(), AudioEnd::Closed { code: 1000, reason: "done".into() });
    assert_eq!(log.count(|g| *g == Got::Resource(pending, Err("session closed".into()))), 1);
    assert_eq!(session.send_text("after"), Err(NotOpen));
    session.get(&path(HASH_B), TOKEN);
    assert_eq!(log.count(|g| matches!(g, Got::Resource(..))), 5);
    // The host's slow lookup is still under way, and then holds its buffer a moment.
    std::thread::sleep(Duration::from_millis(SLOW_MS + 100));
    let deadline = Instant::now() + Duration::from_secs(10);
    while h.fake.outstanding.load(std::sync::atomic::Ordering::Acquire) != 0 {
        assert!(Instant::now() < deadline, "host buffers held");
        std::thread::sleep(Duration::from_millis(5));
    }
}

/// Asks for one thing after another from inside its own calls.
struct Chain {
    log: Log,
    answers: u32,
}

impl AudioSink for Chain {
    fn opened(&mut self, session: &AudioHandle) -> Wake {
        assert_eq!(session.send_text("opened"), Ok(()));
        session.get(&format!("/resources/sha256/{HASH_B}"), TOKEN);
        None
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
    fn resource(&mut self, session: &AudioHandle, id: u64, result: Result<ResponseBody, String>) -> Wake {
        self.log.push(Got::Resource(id, result.map(|r| (r.status, r.coding, r.body))));
        self.answers += 1;
        if self.answers == 1 {
            assert_eq!(session.send_text("first"), Ok(()));
            let dropped = session.get(&format!("/resources/sha256/{HASH_B}"), TOKEN);
            session.cancel(dropped);
            session.get(&format!("/resources/sha256/{HASH_A}"), TOKEN);
        } else {
            assert_eq!(session.send_text("second"), Ok(()));
            assert_eq!(session.send_text("third"), Ok(()));
            session.close(4000, "enough");
            assert_eq!(session.send_text("late"), Err(NotOpen));
        }
        None
    }
    fn wake(&mut self, _: &AudioHandle) -> Wake {
        None
    }
    fn closed(&mut self, _: &AudioHandle, end: AudioEnd) {
        self.log.push(Got::Closed(end));
    }
}

#[test]
fn what_a_call_asks_for_is_done_after_it_in_order() {
    let h = harness(|_| {});
    let log = Log::default();
    let _client = AudioClient::open(options(&h), Box::new(Chain { log: log.clone(), answers: 0 })).expect("open");
    let local = h.wait_opened(0);
    assert_eq!(log.closed(), AudioEnd::Closed { code: 4000, reason: "enough".into() });
    assert_eq!(h.wait_closed(local), (4000, "enough".to_string()));
    // The host reads the live stream as it comes, so a close may overtake the last texts' report.
    let texts = h.texts(local);
    assert!(["opened", "first", "second", "third"].starts_with(&texts.iter().map(String::as_str).collect::<Vec<_>>()));
    assert!(texts.len() >= 2, "{texts:?}");
    let answers: Vec<_> = log.all().into_iter().filter(|g| matches!(g, Got::Resource(..))).collect();
    assert_eq!(
        answers,
        [Got::Resource(1, Ok((200, 0, body(10, 9)))), Got::Resource(3, Ok((200, 0, body(300_000, 7))))]
    );
}

#[test]
fn a_refusal_is_reported_with_its_status() {
    let full = harness(|o| o.track_cap = 0);
    let (_client, log) = record(options(&full));
    assert_eq!(log.closed(), AudioEnd::Refused(503));
    assert_eq!(log.all().len(), 1, "never opened");

    let h = harness(|_| {});
    let mut o = options(&h);
    o.url = format!("https://127.0.0.1:{}/elsewhere?protocol={AUDIO_SP}", h.info().port);
    let (_client, log) = record(o);
    assert_eq!(log.closed(), AudioEnd::Refused(404));
    assert_eq!(log.all().len(), 1, "never opened");
}

#[test]
fn a_session_that_never_opens_says_why_once() {
    let silent = std::net::UdpSocket::bind("127.0.0.1:0").unwrap();
    let url = format!("https://{}/x", silent.local_addr().unwrap());
    let silent_options = || Options::new(url.clone(), vec!["a".repeat(64)], 0);

    let mut o = silent_options();
    o.connect_timeout = Duration::from_millis(400);
    let (client, log) = record(o);
    assert_eq!(client.handle().send_text("early"), Err(NotOpen), "a text before opened is refused");
    assert_eq!(log.closed(), AudioEnd::NoAnswer);

    let (client, log) = record(silent_options());
    client.handle().close(4001, "never mind");
    assert_eq!(log.closed(), AudioEnd::Closed { code: 4001, reason: "never mind".into() });

    let (client, log) = record(silent_options());
    std::thread::sleep(Duration::from_millis(50));
    let session = client.handle();
    let t = Instant::now();
    drop(client);
    assert!(t.elapsed() < Duration::from_millis(500), "{:?}", t.elapsed());
    assert_eq!(log.closed(), AudioEnd::Closed { code: 1006, reason: "client dropped".into() });
    assert_eq!(session.send_text("late"), Err(NotOpen));

    let h = harness(|_| {});
    let mut o = options(&h);
    o.certificate_sha256 = vec!["0".repeat(64)];
    let (_client, log) = record(o);
    assert!(matches!(log.closed(), AudioEnd::Fault(why) if why.starts_with("connect: ")), "{:?}", log.all());

    // A connect that ends in no network thread is refused outright.
    assert!(AudioClient::open(Options::new("https://host.example/x", vec![], 0), Box::new(Recorder(log))).is_err());
}

/// Sends the hello on `opened`, a keepalive on `wake`, and closes after its own idle limit.
struct Keepalive {
    log: Log,
    heard: Instant,
}

const KEEPALIVE: Duration = Duration::from_millis(50);
const IDLE_LIMIT: Duration = Duration::from_millis(400);

impl Keepalive {
    fn next(&self) -> Wake {
        Some(Instant::now() + KEEPALIVE)
    }
}

impl AudioSink for Keepalive {
    fn opened(&mut self, session: &AudioHandle) -> Wake {
        session.send_text(HELLO).expect("the hello, from opened");
        self.heard = Instant::now();
        self.log.push(Got::Opened);
        self.next()
    }
    fn text(&mut self, _: &AudioHandle, _: &str) -> Wake {
        self.heard = Instant::now();
        self.next()
    }
    fn take_block(&mut self, _: &AudioHandle, _: [u8; 16], _: Vec<u8>) -> Wake {
        self.next()
    }
    fn take_end(&mut self, _: &AudioHandle, _: [u8; 16]) -> Wake {
        self.next()
    }
    fn take_abandoned(&mut self, _: &AudioHandle, _: [u8; 16]) -> Wake {
        self.next()
    }
    fn lane_block(&mut self, _: &AudioHandle, _: u8, _: Vec<u8>) -> Wake {
        self.next()
    }
    fn resource(&mut self, _: &AudioHandle, _: u64, _: Result<ResponseBody, String>) -> Wake {
        self.next()
    }
    fn wake(&mut self, session: &AudioHandle) -> Wake {
        if self.heard.elapsed() >= IDLE_LIMIT {
            session.close(1001, "track-idle");
            return None;
        }
        session.send_text("").expect("open");
        self.next()
    }
    fn closed(&mut self, _: &AudioHandle, end: AudioEnd) {
        self.log.push(Got::Closed(end));
    }
}

#[test]
fn timers_run_with_no_traffic() {
    let h = harness(|_| {});
    let log = Log::default();
    let started = Instant::now();
    let _client =
        AudioClient::open(options(&h), Box::new(Keepalive { log: log.clone(), heard: started })).expect("open");
    let local = h.wait_opened(0);
    assert_eq!(log.closed(), AudioEnd::Closed { code: 1001, reason: "track-idle".into() });
    assert!(started.elapsed() >= IDLE_LIMIT);
    assert_eq!(h.wait_closed(local), (1001, "track-idle".to_string()));
    let texts = h.texts(local);
    assert_eq!(texts[0], HELLO);
    // Every one the client sent before its close, though the host may have dropped its last.
    assert!(texts.len() >= 3, "{texts:?}");
    assert!(texts[1..].iter().all(String::is_empty));
}

/// Sends a numbered text on each wake while the owner's thread sends its own.
struct Talker {
    log: Log,
    owner: Arc<OnceLock<AudioHandle>>,
    sent: u32,
}

const TEXTS: u32 = 200;

impl Talker {
    fn next(&self) -> Wake {
        (self.sent < TEXTS).then(Instant::now)
    }
}

impl AudioSink for Talker {
    fn opened(&mut self, session: &AudioHandle) -> Wake {
        let deadline = Instant::now() + Duration::from_secs(10);
        let owner = loop {
            if let Some(owner) = self.owner.get() {
                break owner;
            }
            assert!(Instant::now() < deadline);
            std::thread::yield_now();
        };
        assert_eq!(owner.send_text("too soon"), Err(NotOpen), "the owner's handle waits for opened to return");
        session.send_text(HELLO).expect("the hello");
        self.log.push(Got::Opened);
        self.next()
    }
    fn text(&mut self, _: &AudioHandle, _: &str) -> Wake {
        self.next()
    }
    fn take_block(&mut self, _: &AudioHandle, _: [u8; 16], _: Vec<u8>) -> Wake {
        self.next()
    }
    fn take_end(&mut self, _: &AudioHandle, _: [u8; 16]) -> Wake {
        self.next()
    }
    fn take_abandoned(&mut self, _: &AudioHandle, _: [u8; 16]) -> Wake {
        self.next()
    }
    fn lane_block(&mut self, _: &AudioHandle, _: u8, _: Vec<u8>) -> Wake {
        self.next()
    }
    fn resource(&mut self, _: &AudioHandle, _: u64, _: Result<ResponseBody, String>) -> Wake {
        self.next()
    }
    fn wake(&mut self, session: &AudioHandle) -> Wake {
        session.send_text(&format!("n{}", self.sent)).expect("open");
        self.sent += 1;
        self.next()
    }
    fn closed(&mut self, _: &AudioHandle, end: AudioEnd) {
        self.log.push(Got::Closed(end));
    }
}

#[test]
fn the_owners_thread_and_the_network_thread_send_together() {
    let h = harness(|_| {});
    let log = Log::default();
    let owner = Arc::new(OnceLock::new());
    let sink = Talker { log: log.clone(), owner: owner.clone(), sent: 0 };
    let client = AudioClient::open(options(&h), Box::new(sink)).expect("open");
    let session = client.handle();
    owner.get_or_init(|| session.clone());
    let local = h.wait_opened(0);
    log.wait_for(Got::Opened);
    // Refused while `opened` still runs.
    let deadline = Instant::now() + Duration::from_secs(10);
    for i in 0..TEXTS {
        while session.send_text(&format!("o{i}")).is_err() {
            assert!(Instant::now() < deadline);
            std::thread::yield_now();
        }
    }
    let want = 1 + 2 * TEXTS as usize;
    h.wait("every text", |_| (h.texts(local).len() == want).then_some(()));
    let texts = h.texts(local);
    assert_eq!(texts[0], HELLO);
    for source in ['n', 'o'] {
        let got: Vec<_> = texts.iter().filter(|t| t.starts_with(source)).cloned().collect();
        assert_eq!(got, (0..TEXTS).map(|i| format!("{source}{i}")).collect::<Vec<_>>());
    }
    log.still_open();
}

#[test]
fn every_take_block_arrives_in_order_through_loss() {
    let h = harness(|_| {});
    let server = format!("127.0.0.1:{}", h.info().port).parse().unwrap();
    let path = tokio::runtime::Builder::new_multi_thread().worker_threads(2).enable_all().build().unwrap();
    let counts = Arc::new(impair::Counts::default());
    let profile = impair::Profile { loss_pm: 20, delay_us: 2000, jitter_us: 0, seed: 0x00a0_d105 };
    let front = path.block_on(impair::start(server, profile, counts.clone()));
    let mut o = options(&h);
    o.url = url(i32::from(front.port()), AUDIO_SP);
    o.connect_timeout = Duration::from_secs(20);
    let (_client, log, local) = open(&h, o);

    let keys: Vec<[u8; 16]> = (1..=4).map(|i| [i; 16]).collect();
    let blocks = takes_blocks(100, |i| 2048 + i as usize % 9);
    for (stream, key) in keys.iter().enumerate() {
        take_start(&h, local, stream as u32 + 1, *key);
    }
    for (i, block) in blocks.iter().enumerate() {
        for stream in 0..keys.len() {
            let flags = if i + 1 == blocks.len() { MEDIA_END_GROUP } else { 0 };
            media(&h, local, MEDIA_TAKE, stream as u32 + 1, flags, block.clone());
        }
    }
    log.wait("every take", |all| all.iter().filter(|g| matches!(g, Got::TakeEnd(_))).count() == keys.len());
    for key in keys {
        assert!(log.take(key) == blocks, "every block, in order");
    }
    log.still_open();
    assert!(counts.dropped.load(std::sync::atomic::Ordering::Relaxed) > 0, "the path lost packets");
}

// ------------------------------------------------------------------------------ the parser alone

fn framed(block: &[u8]) -> Vec<u8> {
    let mut v = (block.len() as u32).to_le_bytes().to_vec();
    v.extend_from_slice(block);
    v
}

fn take_header(key: [u8; 16]) -> Vec<u8> {
    let mut v = vec![0x02];
    v.extend_from_slice(&key);
    v
}

#[test]
fn the_parser_takes_one_block_cut_anywhere() {
    let one = block(FIRST | LAST, 0, 8);
    for (header, stream) in [(take_header(KEY_A), MediaStream::Take(KEY_A)), (vec![0x03, 5], MediaStream::Lane(5))] {
        let all = [header.clone(), framed(&one)].concat();
        // Two cuts, so every byte of the header, the length and the block header ends a chunk and
        // is a chunk of its own.
        for a in 0..=all.len() {
            for b in a..=all.len() {
                let mut parser = MediaParser::default();
                let (mut got, mut seen) = (Vec::new(), 0);
                for chunk in [&all[..a], &all[a..b], &all[b..]] {
                    let mut input = chunk;
                    while !input.is_empty() {
                        match parser.next(&mut input).expect("legal") {
                            Some(block) => got.push(block),
                            None => assert!(input.is_empty()),
                        }
                    }
                    seen += chunk.len();
                    assert_eq!(parser.stream(), (seen >= header.len()).then_some(stream), "cut {a},{b}");
                    assert_eq!(parser.finish().is_ok(), seen == all.len(), "a FIN at {seen}");
                }
                assert!(got == [one.clone()], "cut {a},{b}");
            }
        }
    }
}

/// Every block of one stream fed at once, and what the FIN after it says.
fn parse(bytes: &[u8]) -> Result<(usize, Result<(), &'static str>), &'static str> {
    let mut parser = MediaParser::default();
    let mut input = bytes;
    let mut blocks = 0;
    while !input.is_empty() {
        blocks += usize::from(parser.next(&mut input)?.is_some());
    }
    Ok((blocks, parser.finish()))
}

#[test]
fn the_parser_refuses_what_is_not_a_stream() {
    let take = |rest: &[Vec<u8>]| [vec![take_header(KEY_A)], rest.to_vec()].concat().concat();
    let lane = |rest: &[Vec<u8>]| [vec![vec![0x03, 1]], rest.to_vec()].concat().concat();
    let last = framed(&block(LAST, 1, 4));
    let middle = framed(&block(0, 0, 4));

    assert_eq!(parse(&take(&[middle.clone(), last.clone()])), Ok((2, Ok(()))));
    assert!(parse(&take(std::slice::from_ref(&middle))).unwrap().1.is_err(), "no last block");
    assert!(parse(&take(&[])).unwrap().1.is_err(), "no block");
    assert!(parse(&lane(&[])).unwrap().1.is_err(), "no block");
    assert!(parse(&take(&[last.clone(), middle.clone()])).is_err(), "a block after the last");
    assert_eq!(parse(&lane(&vec![last.clone(); 8])), Ok((8, Ok(()))), "a lane has no last");
    assert!(parse(&lane(&vec![middle.clone(); 9])).is_err(), "a ninth block");
    assert!(parse(&[0x00]).is_err());
    assert!(parse(&[0x07]).is_err());
    assert!(parse(&[0x03, 0]).is_err());
    assert!(parse(&[0x03, 16]).is_err());
    // The length is refused as soon as it is read, before any block byte.
    for length in [0u32, 47, MAX_BLOCK_BYTES as u32 + 1, u32::MAX] {
        assert!(parse(&take(&[length.to_le_bytes().to_vec()])).is_err(), "{length}");
    }
    for length in [48u32, MAX_BLOCK_BYTES as u32] {
        assert!(parse(&take(&[length.to_le_bytes().to_vec()])).is_ok(), "{length}");
    }
    assert_eq!(MAX_BLOCK_BYTES, 48 + 2048 * 4);
}

// ------------------------------------------------------------------------------ a bare server

/// A wtransport server with no carrier behind it, and an audio session open to it. The test
/// thread drives the server step by step.
struct Bare {
    runtime: tokio::runtime::Runtime,
    connection: Connection,
    live: SendStream,
    /// The client's side of the live stream; None once stopped.
    uplink: Option<RecvStream>,
    _endpoint: Endpoint<endpoint_side::Server>,
    client: AudioClient,
    log: Log,
}

fn bare() -> Bare {
    bare_with(None)
}

fn bare_with(quirk: Option<Quirk>) -> Bare {
    let listen: std::net::SocketAddr = "127.0.0.1:0".parse().unwrap();
    let cert = render_stream_net::cert::self_signed(listen.ip()).expect("certificate");
    let runtime = tokio::runtime::Builder::new_multi_thread().worker_threads(1).enable_all().build().unwrap();
    let endpoint = runtime
        .block_on(async {
            let mut config =
                wtransport::ServerConfig::builder().with_bind_address(listen).with_identity(cert.identity).build();
            // Only the client's flow control limits what the server's writes are given.
            let mut transport = wtransport::quinn::TransportConfig::default();
            transport.send_window(64 << 20);
            config.quic_config_mut().transport_config(Arc::new(transport));
            Endpoint::server(config)
        })
        .expect("server");
    let address = endpoint.local_addr().unwrap();
    let options = Options::new(format!("https://{address}/s"), vec![cert.sha256], 0);
    let (client, log) = record_quirky(options, quirk);
    let (connection, live, uplink) = within(&runtime, "the client's session", async {
        let connection = endpoint.accept().await.await.unwrap().accept().await.unwrap();
        let (send, mut recv) = connection.accept_bi().await.unwrap();
        let mut kind = [9u8];
        recv.read_exact(&mut kind).await.unwrap();
        assert_eq!(kind, [0], "the live stream's type");
        (connection, send, recv)
    });
    log.wait_for(Got::Opened);
    Bare { runtime, connection, live, uplink: Some(uplink), _endpoint: endpoint, client, log }
}

/// Drives `work` to its end, or panics: a client that stops taking what the server sends fails the
/// test instead of hanging it.
fn within<T>(runtime: &tokio::runtime::Runtime, what: &str, work: impl Future<Output = T>) -> T {
    let limit = Duration::from_secs(10);
    runtime.block_on(async { tokio::time::timeout(limit, work).await }).unwrap_or_else(|_| panic!("timed out: {what}"))
}

impl Bare {
    fn stream(&self) -> SendStream {
        let open = async { self.connection.open_uni().await.unwrap().await.unwrap() };
        within(&self.runtime, "a stream", open)
    }

    fn write(&self, stream: &mut SendStream, bytes: &[u8]) {
        within(&self.runtime, "a write", stream.write_all(bytes)).unwrap();
    }

    fn finish(&self, stream: &mut SendStream) {
        within(&self.runtime, "a finish", stream.finish()).unwrap();
    }

    fn text(&mut self, text: &str) {
        let mut frame = vec![1];
        frame.extend_from_slice(&framed(text.as_bytes()));
        within(&self.runtime, "a text", self.live.write_all(&frame)).unwrap();
    }

    /// Stops the client's side of the live stream, and returns once the client takes no text.
    fn stop_live(&mut self) {
        let session = self.client.handle();
        self.uplink.take().expect("not yet stopped").stop(VarInt::from_u32(1));
        let deadline = Instant::now() + Duration::from_secs(1);
        while session.send_text("probe").is_ok() {
            assert!(Instant::now() < deadline, "texts still taken");
            std::thread::sleep(Duration::from_millis(5));
        }
        self.log.still_open();
    }

    /// The session is still open a while later, and texts still arrive.
    fn stays_open(&mut self, text: &str) {
        std::thread::sleep(Duration::from_millis(200));
        self.text(text);
        self.log.wait_for(Got::Text(text.to_string()));
        self.log.still_open();
    }

    /// The client ends the session over what it was sent, and tells the host so.
    fn broken(self, code: u16, reason: &str) {
        assert_eq!(self.log.closed(), AudioEnd::Closed { code, reason: reason.into() });
        let capsule = self
            .runtime
            .block_on(async { tokio::time::timeout(Duration::from_secs(5), self.connection.session_closed()).await })
            .expect("a close");
        let (got, why) = capsule.expect("a capsule");
        assert_eq!((got, &why[..]), (u32::from(code), reason.as_bytes()));
    }
}

fn reset(stream: &mut SendStream, code: u64) {
    stream.reset(VarInt::try_from_u64(code).unwrap()).unwrap();
}

#[test]
fn writes_split_across_packets_arrive_whole() {
    let mut s = bare();
    let blocks = takes_blocks(3, |_| 16);
    for header in [take_header(KEY_A), vec![0x03, 6]] {
        let bytes = [header.clone(), blocks.iter().flat_map(|b| framed(b)).collect()].concat();
        let mut stream = s.stream();
        // The header, the first length and the first block's header a byte at a time.
        let (single, rest) = bytes.split_at(header.len() + 4 + 48);
        for chunk in single.chunks(1).chain(rest.chunks(7)) {
            s.write(&mut stream, chunk);
            std::thread::sleep(Duration::from_millis(1));
        }
        s.finish(&mut stream);
    }
    s.log.wait_for(Got::TakeEnd(KEY_A));
    s.log.wait("the lane's blocks", |all| all.iter().filter(|g| matches!(g, Got::Lane(6, _))).count() == blocks.len());
    assert!(s.log.take(KEY_A) == blocks);
    assert!(s.log.lane(6) == blocks);
    s.stays_open("after");
}

#[test]
fn an_abandoned_take_and_a_stale_lane_leave_the_session_open() {
    let mut s = bare();
    let (abandoned, stale) = (wt_error_to_h3(3), wt_error_to_h3(2));

    // Before the stream's own header is complete: nothing to report.
    for (header, code) in [(&take_header(KEY_A)[..5], abandoned), (&[0x03][..], stale), (&[][..], abandoned)] {
        let mut stream = s.stream();
        s.write(&mut stream, header);
        std::thread::sleep(Duration::from_millis(50));
        reset(&mut stream, code);
    }
    s.stays_open("headers");
    assert_eq!(s.log.all().len(), 2, "{:?}", brief(&s.log.all()));

    // After blocks, the reset ahead of the control text.
    let one = block(FIRST, 0, 4);
    let mut stream = s.stream();
    s.write(&mut stream, &[take_header(KEY_A), framed(&one), framed(&one)[..9].to_vec()].concat());
    s.log.wait_for(Got::Take(KEY_A, one.clone()));
    reset(&mut stream, abandoned);
    s.log.wait_for(Got::Abandoned(KEY_A));
    s.stays_open(r#"{"type":"take-unavailable","key_id":"a"}"#);

    // And behind it.
    let mut stream = s.stream();
    s.write(&mut stream, &[take_header(KEY_B), framed(&one)].concat());
    s.log.wait_for(Got::Take(KEY_B, one.clone()));
    s.text(r#"{"type":"take-unavailable","key_id":"b"}"#);
    s.log.wait_for(Got::Text(r#"{"type":"take-unavailable","key_id":"b"}"#.into()));
    reset(&mut stream, abandoned);
    s.log.wait_for(Got::Abandoned(KEY_B));

    // A stale lane has no text and no call.
    let mut stream = s.stream();
    s.write(&mut stream, &[vec![0x03, 4], framed(&one)].concat());
    s.log.wait_for(Got::Lane(4, one.clone()));
    reset(&mut stream, stale);
    s.stays_open("lanes");
    assert_eq!(s.log.count(|g| matches!(g, Got::Abandoned(_) | Got::TakeEnd(_))), 2);
}

#[test]
fn any_other_reset_closes_the_session() {
    // (the stream's header, the reset code)
    let cases = [
        (take_header(KEY_A), wt_error_to_h3(2)),
        // Codes are compared unmapped: the bare number is not the abandon code.
        (take_header(KEY_A), 3),
        (vec![0x03, 1], wt_error_to_h3(3)),
        (vec![0x03, 1], 2),
    ];
    for (header, code) in cases {
        let s = bare();
        let one = block(0, 0, 4);
        let mut stream = s.stream();
        s.write(&mut stream, &[header, framed(&one)].concat());
        s.log.wait("the block", |all| all.iter().any(|g| matches!(g, Got::Take(..) | Got::Lane(..))));
        reset(&mut stream, code);
        s.broken(1002, "audio-protocol");
    }
}

#[test]
fn a_stream_that_breaks_the_protocol_closes_the_session() {
    let unfinished = [take_header(KEY_A), framed(&block(0, 0, 4))].concat();
    let cases: [(&str, Vec<u8>); 4] = [
        ("a take's end without last", unfinished),
        ("an illegal length", [take_header(KEY_A), 100_000u32.to_le_bytes().to_vec()].concat()),
        ("an unknown stream type", vec![0x07, 1, 2, 3]),
        ("an end inside a block", [take_header(KEY_A), framed(&block(LAST, 0, 4))[..20].to_vec()].concat()),
    ];
    for (what, bytes) in cases {
        let s = bare();
        let mut stream = s.stream();
        s.write(&mut stream, &bytes);
        // The client may have stopped the stream over it first.
        within(&s.runtime, "a finish", stream.finish()).ok();
        println!("{what}");
        s.broken(1002, "audio-protocol");
    }
}

#[test]
fn a_binary_or_unknown_live_message_closes_the_session() {
    for (frame, reason) in [(&[0u8, 1, 0, 0, 0, 9][..], "audio-protocol"), (&[2, 0, 0, 0, 0], "unknown message kind")] {
        let mut s = bare();
        s.runtime.block_on(s.live.write_all(frame)).unwrap();
        s.broken(1002, reason);
    }
}

#[test]
fn the_hosts_close_does_not_hide_what_it_broke() {
    let s = bare();
    let mut stream = s.stream();
    s.write(&mut stream, &[take_header(KEY_A), framed(&block(0, 0, 4))].concat());
    s.finish(&mut stream);
    s.connection.close_session(1000, b"bye");
    assert_eq!(s.log.closed(), AudioEnd::Closed { code: 1002, reason: "audio-protocol".into() });
}

#[test]
fn a_hundred_media_streams_are_open_at_once() {
    let s = bare();
    let header = |i: u8| [take_header([i; 16]), framed(&block(FIRST, 0, 4))].concat();
    let mut streams: Vec<SendStream> = (0..100)
        .map(|i| {
            let mut stream = s.stream();
            s.write(&mut stream, &header(i));
            stream
        })
        .collect();
    s.log.wait("a block of each", |all| all.iter().filter(|g| matches!(g, Got::Take(..))).count() == 100);

    let more = s.connection.open_uni();
    let mut more = Box::pin(async { more.await.unwrap().await.unwrap() });
    let waited = s.runtime.block_on(async { tokio::time::timeout(Duration::from_millis(300), &mut more).await });
    assert!(waited.is_err(), "the 101st waits for a free stream");

    // Some end, and the host has streams again. QUIC announces the credit in batches of more than
    // an eighth of the limit, so one is not enough.
    for stream in &mut streams[..13] {
        s.write(stream, &framed(&block(LAST, 1, 4)));
        s.finish(stream);
    }
    let mut more = s
        .runtime
        .block_on(async { tokio::time::timeout(Duration::from_secs(5), more).await })
        .expect("the 101st opens");
    s.write(&mut more, &header(100));
    s.log.wait("its block", |all| all.iter().any(|g| matches!(g, Got::Take(k, _) if *k == [100; 16])));
    s.log.still_open();
}

#[test]
fn drop_with_streams_open_joins_the_thread() {
    let s = bare();
    let one = block(0, 0, 4);
    let mut take = s.stream();
    s.write(&mut take, &[take_header(KEY_A), framed(&one)].concat());
    let mut lane = s.stream();
    s.write(&mut lane, &[vec![0x03, 1], framed(&one)].concat());
    s.log.wait_for(Got::Take(KEY_A, one.clone()));
    s.log.wait_for(Got::Lane(1, one.clone()));
    // A request the server never answers.
    let pending = s.client.handle().get("/resources/sha256/ab", "");
    let Bare { client, log, connection, runtime, .. } = s;
    let t = Instant::now();
    drop(client);
    assert!(t.elapsed() < Duration::from_millis(500), "{:?}", t.elapsed());
    assert_eq!(log.closed(), AudioEnd::Closed { code: 1006, reason: "client dropped".into() });
    assert_eq!(log.count(|g| *g == Got::Resource(pending, Err("session closed".into()))), 1);
    runtime.block_on(async { tokio::time::timeout(Duration::from_secs(5), connection.closed()).await }).expect("told");
}

#[test]
fn unread_bytes_stop_at_the_connections_window() {
    const STREAMS: u8 = 12;
    const WINDOW: usize = 8 << 20;
    let (release, held) = std::sync::mpsc::channel();
    let mut s = bare_with(Some(Quirk::Holds(held)));
    // Declared after the session, so that a failure lets the sink go before the client is dropped.
    let release = release;
    // Each stream stays within its own window, and all together go well past the connection's.
    let blocks = takes_blocks(128, |_| MAX_BLOCK_BYTES - 48);
    let streams: Vec<SendStream> = (0..STREAMS).map(|_| s.stream()).collect();
    let taken = Arc::new(AtomicUsize::new(0));
    let writers: Vec<_> = streams
        .into_iter()
        .zip(0u8..)
        .map(|(mut stream, i)| {
            let bytes = [take_header([i; 16]), blocks.iter().flat_map(|b| framed(b)).collect()].concat();
            let taken = taken.clone();
            s.runtime.spawn(async move {
                let mut rest = &bytes[..];
                while !rest.is_empty() {
                    let n = stream.write(rest).await.expect("write");
                    taken.fetch_add(n, Ordering::Relaxed);
                    rest = &rest[n..];
                }
                stream.finish().await.expect("finish");
            })
        })
        .collect();

    // The sink is held: what the writes are given grows to the window and stops.
    s.log.wait("the first block", |all| all.iter().any(|g| matches!(g, Got::Take(..))));
    let deadline = Instant::now() + Duration::from_secs(10);
    let given = loop {
        let before = taken.load(Ordering::Relaxed);
        std::thread::sleep(Duration::from_millis(300));
        if before > 0 && taken.load(Ordering::Relaxed) == before {
            break before;
        }
        assert!(Instant::now() < deadline, "still being given at {before}");
    };
    // The little over it is what the client had read before its sink held it.
    assert!((WINDOW - (1 << 20)..=WINDOW + (256 << 10)).contains(&given), "{given}");
    assert!(writers.iter().any(|w| !w.is_finished()), "the host has more to send");

    release.send(()).expect("the sink is there");
    s.log.wait("every take", |all| all.iter().filter(|g| matches!(g, Got::TakeEnd(_))).count() == usize::from(STREAMS));
    for i in 0..STREAMS {
        assert!(s.log.take([i; 16]) == blocks, "take {i}: every block, in order");
    }
    within(&s.runtime, "the writers", async {
        for writer in writers {
            writer.await.expect("a writer");
        }
    });
    s.stays_open("after");
}

#[test]
fn a_panicking_sink_is_seen_through_finished() {
    let mut s = bare_with(Some(Quirk::Panics));
    let session = s.client.handle();
    // A request the server never answers.
    session.get("/resources/sha256/ab", "");
    assert!(!s.client.finished());
    s.text("boom");
    let deadline = Instant::now() + Duration::from_secs(10);
    while !s.client.finished() {
        assert!(Instant::now() < deadline, "the thread did not end");
        std::thread::sleep(Duration::from_millis(2));
    }
    assert_eq!(session.send_text("late"), Err(NotOpen));
    session.get("/resources/sha256/cd", "");
    session.close(1000, "late");
    let Bare { client, log, .. } = s;
    let t = Instant::now();
    drop(client);
    assert!(t.elapsed() < Duration::from_millis(500), "{:?}", t.elapsed());
    // No answer to either request, and no closed.
    assert_eq!(log.all(), [Got::Opened]);
}

#[test]
fn a_long_take_ahead_of_the_hosts_close_arrives_whole() {
    let h = harness(|_| {});
    let (client, log, local) = open(&h, options(&h));
    take_start(&h, local, 1, KEY_A);
    let blocks = takes_blocks(1000, |_| MAX_BLOCK_BYTES - 48);
    for (i, block) in blocks.iter().enumerate() {
        let flags = if i + 1 == blocks.len() { MEDIA_END_GROUP } else { 0 };
        media(&h, local, MEDIA_TAKE, 1, flags, block.clone());
    }
    h.close(local, 1000, "done");
    // The host reads no more of the live stream, so a text now stops the client's writer. It is
    // refused should the client know that already.
    let _ = client.handle().send_text("");
    assert_eq!(log.closed(), AudioEnd::Closed { code: 1000, reason: "done".into() });
    assert!(log.take(KEY_A) == blocks, "{} blocks", log.take(KEY_A).len());
    assert_eq!(log.count(|g| *g == Got::TakeEnd(KEY_A)), 1);
}

#[test]
fn takes_sent_just_ahead_of_the_hosts_close_all_arrive() {
    let h = harness(|_| {});
    let one = block(FIRST | LAST, 0, 8);
    for round in 0..10 {
        let (client, log, local) = open(&h, options(&h));
        client.handle().send_text(HELLO).expect("open");
        h.wait("hello", |_| (h.texts(local) == [HELLO]).then_some(()));
        for i in 0..100u8 {
            let stream = u32::from(i) + 1;
            take_start(&h, local, stream, [i; 16]);
            media(&h, local, MEDIA_TAKE, stream, MEDIA_END_GROUP, one.clone());
        }
        h.close(local, 1000, "done");
        assert_eq!(log.closed(), AudioEnd::Closed { code: 1000, reason: "done".into() }, "round {round}");
        assert_eq!(log.count(|g| matches!(g, Got::Take(..))), 100, "blocks, round {round}");
        assert_eq!(log.count(|g| matches!(g, Got::TakeEnd(_))), 100, "ends, round {round}");
    }
}

#[test]
fn a_stopped_live_stream_leaves_the_session_running_until_it_gives_up() {
    let mut s = bare_with(Some(Quirk::Wakes));
    let stopped = Instant::now();
    s.stop_live();
    let unusable = s.client.handle().get(&"a".repeat(70_000), "");
    s.log.wait_for(Got::Resource(unusable, Err("resource path too long".into())));
    let blocks = takes_blocks(8, |_| 16);
    let mut stream = s.stream();
    s.write(&mut stream, &[take_header(KEY_A), blocks.iter().flat_map(|b| framed(b)).collect()].concat());
    s.finish(&mut stream);
    s.log.wait_for(Got::Woken);
    assert!(stopped.elapsed() < Duration::from_secs(2), "{:?}", stopped.elapsed());
    assert!(s.log.take(KEY_A) == blocks);
    assert_eq!(s.log.count(|g| *g == Got::TakeEnd(KEY_A)), 1);
    s.log.still_open();
    let reason = "live stream: stopped by the host".to_string();
    assert_eq!(s.log.closed(), AudioEnd::Closed { code: 1006, reason });
    assert!(stopped.elapsed() >= Duration::from_secs(3), "{:?}", stopped.elapsed());
}

#[test]
fn a_close_while_the_hosts_is_awaited_goes_through() {
    let mut s = bare();
    s.stop_live();
    let asked = Instant::now();
    s.client.handle().close(4002, "enough");
    s.broken(4002, "enough");
    assert!(asked.elapsed() < Duration::from_secs(2), "{:?}", asked.elapsed());
}

#[test]
fn texts_are_refused_while_the_hosts_close_is_drained() {
    let s = bare_with(Some(Quirk::Probes));
    let blocks = takes_blocks(50, |_| 16);
    let mut stream = s.stream();
    s.write(&mut stream, &[take_header(KEY_A), blocks.iter().flat_map(|b| framed(b)).collect()].concat());
    // Acknowledged, so the close cannot take it back.
    s.finish(&mut stream);
    s.connection.close_session(1000, b"bye");
    assert_eq!(s.log.closed(), AudioEnd::Closed { code: 1000, reason: "bye".into() });
    assert!(s.log.take(KEY_A) == blocks);
    // The last probe, at the take's end: long after the client learned of the close.
    let last = s.log.all().into_iter().rfind(|g| matches!(g, Got::Sent(_)));
    assert_eq!(last, Some(Got::Sent(false)));
}

#[test]
fn a_request_cancelled_as_the_session_ends_is_not_answered() {
    let silent = std::net::UdpSocket::bind("127.0.0.1:0").unwrap();
    let url = format!("https://{}/x", silent.local_addr().unwrap());
    let (client, log) = record_quirky(Options::new(url, vec!["a".repeat(64)], 0), Some(Quirk::Cancels(2)));
    let session = client.handle();
    assert_eq!((session.get("/a", ""), session.get("/b", "")), (1, 2));
    session.close(1000, "done");
    let end = AudioEnd::Closed { code: 1000, reason: "done".into() };
    assert_eq!(log.closed(), end);
    assert_eq!(log.all(), [Got::Resource(1, Err("session closed".into())), Got::Closed(end)]);
}

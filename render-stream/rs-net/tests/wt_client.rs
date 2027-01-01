//! The native receiver's WebTransport client (rs-wt-client) against the `wt` carrier and the fake
//! host of `common`.

mod common;

use std::sync::{Arc, OnceLock};
use std::time::{Duration, Instant};

use common::*;
use render_stream_wt_client::{Client, ConnectOutcome, Message, Options, Response, State};

const SP24: &str = "render-stream.24";
/// Every required key (render-stream.md, "Hello").
const HELLO: &str = concat!(
    r#"{"type":"hello","protocol":"render-stream/24","receiver":"wt-client-test","receiver_kind":"native","#,
    r#""credit_stage":"applied","credit_window":2,"inbound_buffer_bytes":16777216,"token":null,"#,
    r#""manifest_sha256":null,"presentation_backing_w":1280,"presentation_backing_h":720,"#,
    r#""presentation_css_w":1280,"presentation_css_h":720,"dpr_milli":1000,"#,
    r#""texture_encodings":"decoded","gpu_formats":"none"}"#
);

/// A carrier that speaks today's subprotocol.
fn harness(token: &str) -> Harness {
    Harness::start(Opts {
        token: token.into(),
        extra: vec![("subprotocols", SP24.into()), ("hello_token_subprotocols", SP24.into())],
        ..Default::default()
    })
}

fn url(port: i32) -> String {
    format!("https://127.0.0.1:{port}/render-stream?protocol={SP24}")
}

fn options(h: &Harness) -> Options {
    Options::new(url(h.info().port), vec![h.hash.clone()], 16 << 20)
}

fn until<T>(what: &str, mut f: impl FnMut() -> Option<T>) -> T {
    let deadline = Instant::now() + Duration::from_secs(30);
    loop {
        if let Some(t) = f() {
            return t;
        }
        assert!(Instant::now() < deadline, "timed out waiting for {what}");
        std::thread::sleep(Duration::from_millis(2));
    }
}

fn wait_open(c: &Client) {
    until("open", || match c.state() {
        State::Open => Some(()),
        State::Closed => panic!("closed while connecting: {:?}", c.close_info()),
        _ => None,
    });
}

/// Opens a session and returns the client and the host's number for it, hello delivered.
fn open(h: &Harness, options: Options) -> (Client, u32) {
    let opened = h.events().iter().filter(|e| matches!(e, Ev::Opened { .. })).count();
    let c = Client::open(options).expect("open");
    wait_open(&c);
    let local = h.wait_opened(opened);
    assert!(c.send_text(HELLO));
    h.wait("hello", |_| (!h.texts(local).is_empty()).then_some(()));
    (c, local)
}

/// What an owner does: sample the state, then drain; Closed sampled means nothing is left.
fn drain_to_close(c: &Client) -> (Vec<Message>, (u16, String)) {
    let mut got = Vec::new();
    until("closed", || {
        let state = c.state();
        while let Some(m) = c.take_message() {
            got.push(m);
        }
        (state == State::Closed).then_some(())
    });
    (got, c.close_info().expect("a closed session has a code"))
}

/// Waits without reading, then drains: what a busy owner does.
fn drain_to_close_after(c: &Client, pause: Duration) -> (Vec<Message>, (u16, String)) {
    std::thread::sleep(pause);
    drain_to_close(c)
}

fn binary(data: Vec<u8>) -> Message {
    Message { text: false, data }
}

#[test]
fn hello_and_messages_both_ways_then_the_hosts_close() {
    let h = harness("");
    let c = Client::open(options(&h)).expect("open");
    wait_open(&c);
    let local = h.wait_opened(0);
    assert!(matches!(&h.events()[0], Ev::Opened { sp, origin, .. } if sp == SP24 && origin.is_empty()));
    let mut texts = vec![HELLO.to_string(), "{\"t\":\"\u{e9}\"}".to_string()];
    texts.extend((0..50).map(|i| format!("{{\"type\":\"ack\",\"seq\":{i}}}")));
    texts.push("x".repeat(4096));
    for t in &texts {
        assert!(c.send_text(t));
    }
    h.wait("texts", |_| (h.texts(local).len() == texts.len()).then_some(()));
    assert_eq!(h.texts(local)[0], HELLO, "the hello is the first text");
    assert_eq!(h.texts(local), texts);

    // Sizes around the frame header and the QUIC chunking, a run of small ones that share
    // chunks, a text, then a large last message with the close right behind it.
    let mut want = Vec::new();
    for (i, n) in [0usize, 1, 4, 5, 1199, 70_000, 1 << 20].iter().enumerate() {
        want.push(binary(body(*n, i as u8)));
        assert!(h.send(local, body(*n, i as u8)));
    }
    for i in 0..200 {
        want.push(binary(body(i % 9, i as u8)));
        assert!(h.send(local, body(i % 9, i as u8)));
    }
    assert!(h.send_text(local, "{\"type\":\"error\"}"));
    want.push(Message { text: true, data: b"{\"type\":\"error\"}".to_vec() });
    want.push(binary(body(4 << 20, 99)));
    assert!(h.send(local, body(4 << 20, 99)));
    h.close(local, 4000, "shutdown");

    let (got, close) = drain_to_close(&c);
    assert_eq!(got.len(), want.len());
    assert!(got == want, "every message, byte for byte, in order");
    assert_eq!(close, (4000, "shutdown".to_string()));
    assert!(!c.send_text("after"), "a send after close is refused");
    assert_eq!(h.wait_closed(local), (4000, "shutdown".to_string()));
}

/// The carrier reports a session closed as soon as the capsule arrives and drops what it has not
/// read by then, so here the texts are only known to be in order;
/// `every_queued_text_is_sent_before_the_close` has a host that reads the stream to its end.
#[test]
fn the_clients_close_code_reaches_the_host() {
    let h = harness("");
    let (c, local) = open(&h, options(&h));
    let sent: Vec<String> = (0..200).map(|i| format!("{i}:{}", "x".repeat(2000))).collect();
    for t in &sent {
        assert!(c.send_text(t));
    }
    c.close(4001, "bye");
    assert!(matches!(c.state(), State::Closing | State::Closed));
    assert!(!c.send_text("after"));
    c.close(4002, "again");
    assert_eq!(h.wait_closed(local), (4001, "bye".to_string()));
    let got = h.texts(local);
    assert_eq!(got[1..], sent[..got.len() - 1]);
    let (_, close) = drain_to_close(&c);
    assert_eq!(close, (4001, "bye".to_string()));
}

#[test]
fn close_then_drop_still_sends_the_close() {
    let h = harness("");
    let (c, local) = open(&h, options(&h));
    c.close(1000, "done");
    drop(c);
    assert_eq!(h.wait_closed(local), (1000, "done".to_string()));
}

#[test]
fn a_dropped_client_tells_the_host_at_once() {
    let h = harness("");
    let (c, local) = open(&h, options(&h));
    let t = Instant::now();
    drop(c);
    assert_eq!(h.wait_closed(local).0, 1006);
    assert!(t.elapsed() < Duration::from_secs(5), "{:?}", t.elapsed());
}

#[test]
fn a_resource_get_on_its_own_stream() {
    let h = harness("");
    let (c, _) = open(&h, options(&h));
    let id = c.get(&format!("/resources/sha256/{HASH_B}"), "", "gzip, zstd", None);
    let Response { id: got, result } = until("response", || c.take_response());
    assert_eq!(got, id);
    let body_ = result.expect("reply");
    assert_eq!((body_.status, body_.coding), (200, 0));
    assert_eq!(body_.body, body(10, 9));
}

// ------------------------------------------------------------------------------ failures

/// A UDP socket that never answers.
fn silent() -> (std::net::UdpSocket, i32) {
    let s = std::net::UdpSocket::bind("127.0.0.1:0").unwrap();
    let port = i32::from(s.local_addr().unwrap().port());
    (s, port)
}

#[test]
fn a_wrong_certificate_hash_is_refused() {
    let h = harness("");
    let c = Client::open(Options::new(url(h.info().port), vec!["0".repeat(64)], 1 << 20)).expect("open");
    let (got, (code, reason)) = drain_to_close(&c);
    assert!(got.is_empty());
    assert_eq!(code, 1006);
    assert!(reason.starts_with("connect: "), "{reason}");
    assert!(!h.events().iter().any(|e| matches!(e, Ev::Opened { .. })));
    assert_eq!(c.connect_outcome(), ConnectOutcome::Failed);
    c.close(1000, "");
    assert_eq!(c.connect_outcome(), ConnectOutcome::Failed);
}

#[test]
fn no_listener_closes_within_the_connect_timeout() {
    let (quiet, quiet_port) = silent();
    let gone_port = silent().1; // closed again at once
    for port in [quiet_port, gone_port] {
        let mut o = Options::new(url(port), vec!["a".repeat(64)], 1 << 20);
        o.connect_timeout = Duration::from_secs(1);
        let t = Instant::now();
        let c = Client::open(o).expect("open");
        assert_eq!(c.state(), State::Connecting);
        assert_eq!(c.connect_outcome(), ConnectOutcome::Pending);
        assert!(!c.send_text("early"));
        let id = c.get("/resources/sha256/x", "", "", None);
        let (_, (code, reason)) = drain_to_close(&c);
        assert_eq!((code, reason.as_str()), (1006, "connect timed out"));
        assert!((Duration::from_millis(900)..Duration::from_secs(5)).contains(&t.elapsed()), "{:?}", t.elapsed());
        let r = c.take_response().expect("a waiting GET is answered");
        assert_eq!((r.id, r.result.unwrap_err().as_str()), (id, "session closed"));
        assert_eq!(c.connect_outcome(), ConnectOutcome::NoAnswer);
        c.close(1000, "");
        assert_eq!(c.connect_outcome(), ConnectOutcome::NoAnswer);
    }
    drop(quiet);
}

#[test]
fn a_silent_connect_the_idle_timeout_ends_reads_no_answer() {
    let (quiet, port) = silent();
    let mut o = Options::new(url(port), vec!["a".repeat(64)], 1 << 20);
    o.idle_timeout = Duration::from_secs(1);
    let c = Client::open(o).expect("open");
    let (_, (code, reason)) = drain_to_close(&c);
    assert_eq!(code, 1006);
    assert!(reason.starts_with("connect: "), "{reason}");
    assert_eq!(c.connect_outcome(), ConnectOutcome::NoAnswer);
    drop(quiet);
}

#[test]
fn a_session_opened_and_closed_before_the_first_look_reads_open() {
    let h = harness("");
    let c = Client::open(options(&h)).expect("open");
    // A send succeeds only once the session is open; neither the state nor the outcome is read.
    until("a sent hello", || c.send_text(HELLO).then_some(()));
    let local = h.wait_opened(0);
    h.wait("hello", |_| (!h.texts(local).is_empty()).then_some(()));
    h.close(local, 4000, "shutdown");
    until("the network thread's end", || c.is_finished().then_some(()));
    assert_eq!(c.state(), State::Closed);
    assert_eq!(c.connect_outcome(), ConnectOutcome::Open);
    c.close(1000, "");
    assert_eq!(c.connect_outcome(), ConnectOutcome::Open);
}

#[test]
fn a_close_while_connecting_reads_failed() {
    let (quiet, port) = silent();
    let c = Client::open(Options::new(url(port), vec!["a".repeat(64)], 1 << 20)).expect("open");
    c.close(1000, "given up");
    let (_, close) = drain_to_close(&c);
    assert_eq!(close, (1000, "given up".to_string()));
    assert_eq!(c.connect_outcome(), ConnectOutcome::Failed);
    drop(quiet);
}

// ------------------------------------------------------------------------------ the connection ID

/// A UDP relay in front of the carrier for one client, keeping the first datagram the client sent.
/// Dropping it ends it.
struct Relay {
    port: i32,
    first: Arc<OnceLock<Vec<u8>>>,
    _runtime: tokio::runtime::Runtime,
}

fn relay(server: i32) -> Relay {
    let runtime = tokio::runtime::Builder::new_multi_thread().worker_threads(1).enable_all().build().unwrap();
    let (front, back) = runtime.block_on(async {
        let front = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let back = tokio::net::UdpSocket::bind("127.0.0.1:0").await.unwrap();
        back.connect(format!("127.0.0.1:{server}")).await.unwrap();
        (front, back)
    });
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

/// Opens a session through its own relay and returns it, still open, with the destination
/// connection ID of the client's first datagram: a QUIC long header (RFC 9000, 17.2).
fn attempt(h: &Harness, prefix: Option<[u8; 16]>) -> (Relay, Client, Vec<u8>) {
    let relay = relay(h.info().port);
    let mut o = Options::new(url(relay.port), vec![h.hash.clone()], 1 << 20);
    o.connection_id_prefix = prefix;
    let (c, _) = open(h, o);
    assert_eq!(c.connect_outcome(), ConnectOutcome::Open);
    let packet = relay.first.get().expect("a datagram");
    assert_eq!(packet[0] & 0x80, 0x80, "a long header");
    let id = packet[6..6 + usize::from(packet[5])].to_vec();
    (relay, c, id)
}

#[test]
fn the_connection_id_starts_with_the_prefix_and_ends_fresh() {
    let h = harness("");
    let prefix: [u8; 16] = std::array::from_fn(|i| 0xa0 + i as u8);
    let (_first_relay, _first, a) = attempt(&h, Some(prefix));
    let (_second_relay, _second, b) = attempt(&h, Some(prefix));
    for id in [&a, &b] {
        assert_eq!(id.len(), 20);
        assert_eq!(id[..16], prefix);
    }
    assert_ne!(a[16..], b[16..]);
}

#[test]
fn without_a_prefix_the_connection_id_is_random() {
    let h = harness("");
    let (_first_relay, _first, a) = attempt(&h, None);
    let (_second_relay, _second, b) = attempt(&h, None);
    assert_eq!((a.len(), b.len()), (20, 20));
    assert_ne!(a[..16], b[..16]);
}

/// The host vanishes without a word: the idle timeout ends the session.
#[test]
fn a_host_gone_mid_stream_is_1006() {
    let h = harness("");
    let server = format!("127.0.0.1:{}", h.info().port).parse().unwrap();
    let path = tokio::runtime::Builder::new_multi_thread().worker_threads(2).enable_all().build().unwrap();
    let counts = std::sync::Arc::new(impair::Counts::default());
    let none = impair::Profile { loss_pm: 0, delay_us: 0, jitter_us: 0, seed: 1 };
    let front = path.block_on(impair::start(server, none, counts));
    let mut o = Options::new(url(i32::from(front.port())), vec![h.hash.clone()], 1 << 20);
    o.idle_timeout = Duration::from_secs(3);
    let (c, local) = open(&h, o);
    for i in 0..10 {
        assert!(h.send(local, body(5000, i)));
    }
    until("ten messages", || (c.available() == 10).then_some(()));
    drop(path); // every packet in both directions is now lost
    let id = c.get(&format!("/resources/sha256/{HASH_B}"), "", "", None);
    let (got, (code, _)) = drain_to_close(&c);
    assert_eq!(code, 1006);
    assert_eq!(got, (0..10).map(|i| binary(body(5000, i))).collect::<Vec<_>>());
    let r = c.take_response().expect("the GET is answered");
    assert_eq!((r.id, r.result.unwrap_err().as_str()), (id, "session closed"));
    h.close(local, 1000, "");
}

// ------------------------------------------------------------------------------ the queue limit

#[test]
fn reading_pauses_at_the_queue_limit_and_loses_nothing() {
    let h = harness("");
    let mut o = options(&h);
    o.inbound_buffer_bytes = 256 * 1024;
    let (c, local) = open(&h, o);
    let want: Vec<Message> = (0..64).map(|i| binary(body(100_000, i))).collect();
    for i in 0..64 {
        assert!(h.send(local, body(100_000, i)));
    }
    until("a full queue", || (c.available() == 2).then_some(()));
    std::thread::sleep(Duration::from_millis(500));
    assert_eq!((c.available(), c.queued_bytes()), (2, 200_000), "nothing past the limit");
    let held = unsafe { (h.vt.queued_bytes)(h.vt.self_, local) };
    assert!(held > 1 << 20, "QUIC flow control holds the host: {held} bytes unsent");
    assert_eq!(c.state(), State::Open);
    let mut got = Vec::new();
    until("every message", || {
        got.extend(c.take_message());
        (got.len() == want.len()).then_some(())
    });
    assert!(got == want);
    // A message above the limit is still admitted.
    assert!(h.send(local, body(1 << 20, 77)));
    let m = until("the large message", || c.take_message());
    assert!(m == binary(body(1 << 20, 77)));
}

/// The next message's length is checked before its body is read, so a large one waits in QUIC's
/// flow control rather than in the client.
#[test]
fn a_second_large_message_waits_for_the_owner_before_it_is_read() {
    let h = harness("");
    let mut o = options(&h);
    o.inbound_buffer_bytes = 64 * 1024;
    let (c, local) = open(&h, o);
    assert!(h.send(local, body(4 << 20, 1)));
    assert!(h.send(local, body(16 << 20, 2)));
    until("the first message", || (c.available() == 1).then_some(()));
    std::thread::sleep(Duration::from_millis(1000));
    assert_eq!((c.available(), c.queued_bytes()), (1, 4 << 20));
    let held = unsafe { (h.vt.queued_bytes)(h.vt.self_, local) };
    assert!(held > 8 << 20, "QUIC flow control holds the second message: {held} bytes unsent");
    assert!(until("the first", || c.take_message()) == binary(body(4 << 20, 1)));
    assert!(until("the second", || c.take_message()) == binary(body(16 << 20, 2)));
}

/// The host closes while the owner is not reading: Closed waits until every message is queued.
#[test]
fn closed_shows_only_after_every_message_is_queued() {
    let h = harness("");
    let mut o = options(&h);
    o.inbound_buffer_bytes = 64 * 1024;
    let (c, local) = open(&h, o);
    for i in 0..20 {
        assert!(h.send(local, body(50_000, i)));
    }
    h.close(local, 4000, "over");
    assert_eq!(h.wait_closed(local), (4000, "over".to_string()));
    std::thread::sleep(Duration::from_millis(1500));
    assert_eq!(c.state(), State::Open, "messages are still on their way to the queue");
    let (got, close) = drain_to_close(&c);
    assert_eq!(got, (0..20).map(|i| binary(body(50_000, i))).collect::<Vec<_>>());
    assert_eq!(close, (4000, "over".to_string()));
}

/// A closing carrier stops the live stream at the next text, and its capsule waits for data the
/// client has not taken: the writer's failure must not outrun the host's code.
#[test]
fn texts_sent_into_the_hosts_close_keep_its_code() {
    let h = harness("");
    let mut o = options(&h);
    o.inbound_buffer_bytes = 64 * 1024;
    let (c, local) = open(&h, o);
    for i in 0..60 {
        assert!(h.send(local, body(50_000, i)));
    }
    until("a queued message", || (c.available() == 1).then_some(()));
    h.close(local, 4000, "over");
    for _ in 0..10 {
        std::thread::sleep(Duration::from_millis(20));
        c.send_text("{}");
    }
    let (_, close) = drain_to_close_after(&c, Duration::from_secs(4));
    assert_eq!(close, (4000, "over".to_string()));
}

/// The owner closes while the reader is paused: the close goes through and what was queued stays.
#[test]
fn a_close_while_paused_goes_through() {
    let h = harness("");
    let mut o = options(&h);
    o.inbound_buffer_bytes = 64 * 1024;
    let (c, local) = open(&h, o);
    for i in 0..40 {
        assert!(h.send(local, body(50_000, i)));
    }
    until("a queued message", || (c.available() == 1).then_some(()));
    std::thread::sleep(Duration::from_millis(100));
    c.close(1000, "enough");
    until("closed", || (c.state() == State::Closed).then_some(()));
    assert_eq!(c.close_info(), Some((1000, "enough".to_string())));
    assert_eq!(h.wait_closed(local), (1000, "enough".to_string()));
    assert_eq!(c.take_message().map(|m| m.data), Some(body(50_000, 0)));
    assert_eq!(c.take_message(), None);
}

// ------------------------------------------------------------------------------ resource GETs

fn responses(c: &Client, n: usize) -> std::collections::HashMap<u64, Response> {
    let mut got = std::collections::HashMap::new();
    until("responses", || {
        while let Some(r) = c.take_response() {
            assert!(got.insert(r.id, r).is_none(), "one response a request");
        }
        (got.len() >= n).then_some(())
    });
    got
}

fn resource_path(hash: &str) -> String {
    format!("/resources/sha256/{hash}")
}

/// (path, token, accept-encoding, status, coding, body)
type GetCase<'a> = (String, &'a str, &'a str, u16, u8, Vec<u8>);

#[test]
fn get_statuses_and_codings() {
    let h = harness(TOKEN);
    let (c, _) = open(&h, options(&h));
    let wrong = "c".repeat(64);
    let unknown = "0".repeat(64);
    let a = body(300_000, 7);
    let cases: Vec<GetCase> = vec![
        (resource_path(HASH_A), TOKEN, "", 200, 0, a.clone()),
        (resource_path(HASH_A), TOKEN, "gzip", 200, 1, gzip(&a)),
        (resource_path(HASH_Z), TOKEN, "zstd, gzip", 200, 2, body(5000, 11)),
        (resource_path(HASH_Z), TOKEN, "gzip", 200, 0, body(200_000, 3)),
        (resource_path(HASH_A), &wrong, "", 401, 0, vec![]),
        (resource_path(HASH_A), "", "", 401, 0, vec![]),
        (resource_path(&unknown), TOKEN, "", 404, 0, vec![]),
        ("/elsewhere".into(), TOKEN, "", 400, 0, vec![]),
    ];
    let ids: Vec<u64> = cases.iter().map(|(p, t, e, ..)| c.get(p, t, e, None)).collect();
    let mut got = responses(&c, cases.len());
    for (id, (path, _, accept, status, coding, want)) in ids.iter().zip(cases) {
        let r = got.remove(id).unwrap().result.expect("a reply");
        assert_eq!((r.status, r.coding), (status, coding), "{path} {accept}");
        assert!(r.body == want, "{path} {accept}: body");
    }
}

#[test]
fn forty_gets_at_once() {
    let h = harness("");
    let (c, local) = open(&h, options(&h));
    let ids: Vec<(u64, Vec<u8>)> = (0..40)
        .map(|i| match i % 2 {
            0 => (c.get(&resource_path(HASH_A), "", "", None), body(300_000, 7)),
            _ => (c.get(&resource_path(HASH_B), "", "", None), body(10, 9)),
        })
        .collect();
    assert!(h.send(local, vec![1, 2, 3]));
    let mut got = responses(&c, 40);
    for (id, want) in ids {
        let r = got.remove(&id).unwrap().result.expect("a reply");
        assert_eq!(r.status, 200);
        assert!(r.body == want);
    }
    assert_eq!(c.take_message().map(|m| m.data), Some(vec![1, 2, 3]));
    assert_eq!(h.info().streams_refused, 0);
}

#[test]
fn a_cancelled_get_is_never_answered_and_frees_its_slot() {
    let h = harness("");
    let (c, _) = open(&h, options(&h));
    // More slow ones than there are slots: some run, the rest wait.
    let slow: Vec<u64> = (0..20).map(|_| c.get(&resource_path(HASH_S), "", "", None)).collect();
    std::thread::sleep(Duration::from_millis(200));
    for id in &slow {
        c.cancel(*id);
    }
    let id = c.get(&resource_path(HASH_B), "", "", None);
    let t = Instant::now();
    let r = until("the next GET", || c.take_response());
    assert_eq!(r.id, id);
    assert_eq!(r.result.expect("a reply").body, body(10, 9));
    assert!(t.elapsed() < Duration::from_millis(SLOW_MS * 2), "{:?}", t.elapsed());
    std::thread::sleep(Duration::from_millis(SLOW_MS + 500));
    assert!(c.take_response().is_none(), "a cancelled request is not answered");
    assert_eq!(c.state(), State::Open);
}

// ------------------------------------------------------------------------------ impaired path

/// Loss and reordering between the two: the profile of the carrier's own credit-loop test.
#[test]
fn messages_and_gets_survive_loss_and_reordering() {
    let h = harness("");
    let server = format!("127.0.0.1:{}", h.info().port).parse().unwrap();
    let path = tokio::runtime::Builder::new_multi_thread().worker_threads(2).enable_all().build().unwrap();
    let counts = std::sync::Arc::new(impair::Counts::default());
    let profile = wifi_profile();
    let front = path.block_on(impair::start(server, profile, counts.clone()));
    let mut o = Options::new(url(i32::from(front.port())), vec![h.hash.clone()], 64 * 1024);
    o.connect_timeout = Duration::from_secs(20);
    let (c, local) = open(&h, o);
    let gets: Vec<u64> = (0..5).map(|_| c.get(&resource_path(HASH_A), "", "gzip", None)).collect();
    for i in 0..300u32 {
        assert!(h.send(local, body(2400 + i as usize % 7, i as u8)));
        assert!(c.send_text(&format!("t{i}")));
    }
    let mut got = Vec::new();
    until("every message", || {
        got.extend(c.take_message());
        (got.len() == 300).then_some(())
    });
    assert!(got == (0..300u32).map(|i| binary(body(2400 + i as usize % 7, i as u8))).collect::<Vec<_>>());
    h.wait("every text", |_| (h.texts(local).len() == 301).then_some(()));
    assert_eq!(h.texts(local)[1..], (0..300).map(|i| format!("t{i}")).collect::<Vec<_>>()[..]);
    let mut answered = responses(&c, gets.len());
    let want = gzip(&body(300_000, 7));
    for id in gets {
        assert!(answered.remove(&id).unwrap().result.expect("a reply").body == want);
    }
    c.close(1000, "done");
    assert_eq!(h.wait_closed(local), (1000, "done".to_string()));
    // An override may ask for less loss than would certainly drop one of these packets.
    if profile.loss_pm >= 30 {
        assert!(counts.dropped.load(std::sync::atomic::Ordering::Relaxed) > 0, "the path lost packets");
    }
}

// ------------------------------------------------------------------------------ a host that misbehaves

/// What a bare wtransport server does with an accepted session.
#[derive(Clone, Copy)]
enum Act {
    /// Sends these bytes on the live stream and waits for the client's close.
    Bytes(&'static [u8]),
    CloseSession(u32),
    /// Sends these bytes, ends the live stream and closes the session with 1000.
    EndWith(&'static [u8]),
    /// Closes the QUIC connection with no capsule.
    CloseQuic,
    ResetLive,
}

/// A frame of kind 0 ("ok") followed by what the case adds.
const OK: &[u8] = &[0, 2, 0, 0, 0, b'o', b'k'];

/// A wtransport server with no carrier behind it, and a client opened to it.
struct Bare {
    runtime: tokio::runtime::Runtime,
    endpoint: std::sync::Arc<wtransport::Endpoint<wtransport::endpoint::endpoint_side::Server>>,
    client: Client,
}

fn bare_server(listen: &str) -> Bare {
    bare_server_with(listen, None, |_| {})
}

/// `window` is the most the server lets the client send on a stream it has not read.
fn bare_server_with(listen: &str, window: Option<u32>, adjust: impl FnOnce(&mut Options)) -> Bare {
    let listen: std::net::SocketAddr = listen.parse().unwrap();
    let cert = render_stream_net::cert::self_signed(listen.ip()).expect("certificate");
    let runtime = tokio::runtime::Builder::new_multi_thread().worker_threads(1).enable_all().build().unwrap();
    let endpoint = runtime
        .block_on(async {
            let mut config =
                wtransport::ServerConfig::builder().with_bind_address(listen).with_identity(cert.identity).build();
            if let Some(window) = window {
                let mut transport = wtransport::quinn::TransportConfig::default();
                transport.stream_receive_window(window.into());
                config.quic_config_mut().transport_config(std::sync::Arc::new(transport));
            }
            wtransport::Endpoint::server(config)
        })
        .expect("server");
    let address = endpoint.local_addr().unwrap();
    let mut options = Options::new(format!("https://{address}/s"), vec![cert.sha256], 1 << 20);
    adjust(&mut options);
    let client = Client::open(options).expect("open");
    Bare { runtime, endpoint: std::sync::Arc::new(endpoint), client }
}

/// Accepts the session and its live stream.
async fn accept_live(
    endpoint: &wtransport::Endpoint<wtransport::endpoint::endpoint_side::Server>,
) -> (wtransport::Connection, wtransport::SendStream, wtransport::RecvStream) {
    let connection = endpoint.accept().await.await.unwrap().accept().await.unwrap();
    let (send, mut recv) = connection.accept_bi().await.unwrap();
    let mut kind = [9u8];
    recv.read_exact(&mut kind).await.unwrap();
    assert_eq!(kind, [0], "the live stream's type");
    (connection, send, recv)
}

async fn capsule_of(connection: &wtransport::Connection) -> Option<(u32, Box<[u8]>)> {
    capsule_of_within(connection, Duration::from_secs(5)).await
}

async fn capsule_of_within(connection: &wtransport::Connection, wait: Duration) -> Option<(u32, Box<[u8]>)> {
    tokio::time::timeout(wait, connection.session_closed()).await.ok().flatten()
}

/// Runs one session against `act`; returns what the client received, its close, and the close
/// capsule the server got from it.
fn bare(listen: &str, act: Act) -> (Vec<Message>, (u16, String), Option<u32>) {
    let server = bare_server(listen);
    let endpoint = server.endpoint.clone();
    let task = server.runtime.spawn(async move {
        let (connection, mut send, _recv) = accept_live(&endpoint).await;
        send.write_all(OK).await.unwrap();
        match act {
            Act::Bytes(b) => send.write_all(b).await.unwrap(),
            Act::CloseSession(code) => {
                send.finish().await.unwrap();
                connection.close_session(code, b"bye");
            }
            Act::EndWith(b) => {
                send.write_all(b).await.unwrap();
                send.finish().await.unwrap();
                connection.close_session(1000, b"bye");
            }
            Act::CloseQuic => {
                send.finish().await.unwrap();
                connection.close(wtransport::VarInt::from_u32(7), b"gone");
            }
            Act::ResetLive => send.reset(wtransport::VarInt::from_u32(1)).unwrap(),
        }
        capsule_of(&connection).await.map(|(code, _)| code)
    });
    let (got, close) = drain_to_close(&server.client);
    (got, close, server.runtime.block_on(task).unwrap())
}

#[test]
fn every_queued_text_is_sent_before_the_close() {
    let server = bare_server("127.0.0.1:0");
    let endpoint = server.endpoint.clone();
    let task = server.runtime.spawn(async move {
        let (connection, _send, mut recv) = accept_live(&endpoint).await;
        let capsule = capsule_of(&connection).await;
        // Read only now: all of it has to have arrived before the capsule did.
        let mut bytes = Vec::new();
        let mut chunk = vec![0u8; 65536];
        while let Ok(Some(n)) = recv.read(&mut chunk).await {
            bytes.extend_from_slice(&chunk[..n]);
        }
        (capsule, bytes)
    });
    let c = &server.client;
    wait_open(c);
    let mut want = Vec::new();
    for i in 0..200 {
        let t = format!("{i}:{}", "x".repeat(2000));
        assert!(c.send_text(&t));
        want.push(1);
        want.extend_from_slice(&(t.len() as u32).to_le_bytes());
        want.extend_from_slice(t.as_bytes());
    }
    c.close(4001, "bye");
    let (capsule, bytes) = server.runtime.block_on(task).unwrap();
    assert_eq!(capsule, Some((4001, Box::from(&b"bye"[..]))));
    assert_eq!(bytes.len(), want.len());
    assert!(bytes == want);
    assert_eq!(drain_to_close(c).1, (4001, "bye".to_string()));
}

/// Two hundred texts of 2 KB, and the live stream's bytes for them.
fn send_texts(c: &Client) -> Vec<u8> {
    let mut want = Vec::new();
    for i in 0..200 {
        let t = format!("{i}:{}", "x".repeat(2000));
        assert!(c.send_text(&t));
        want.push(1);
        want.extend_from_slice(&(t.len() as u32).to_le_bytes());
        want.extend_from_slice(t.as_bytes());
    }
    want
}

async fn read_to_end(recv: &mut wtransport::RecvStream) -> Vec<u8> {
    let mut bytes = Vec::new();
    let mut chunk = vec![0u8; 65536];
    while let Ok(Some(n)) = recv.read(&mut chunk).await {
        bytes.extend_from_slice(&chunk[..n]);
    }
    bytes
}

/// Through a small stream window a host that reads late holds the texts in the client for longer
/// than the capsule's wait: the close still comes after all of them.
#[test]
fn a_close_waits_for_a_host_that_reads_late() {
    let server = bare_server_with("127.0.0.1:0", Some(16 * 1024), |_| {});
    let endpoint = server.endpoint.clone();
    let task = server.runtime.spawn(async move {
        let (connection, _send, mut recv) = accept_live(&endpoint).await;
        tokio::time::sleep(Duration::from_millis(2500)).await;
        let bytes = read_to_end(&mut recv).await;
        (capsule_of(&connection).await, bytes)
    });
    let c = &server.client;
    wait_open(c);
    let want = send_texts(c);
    c.close(4001, "bye");
    let (capsule, bytes) = server.runtime.block_on(task).unwrap();
    assert_eq!(bytes.len(), want.len(), "every queued text");
    assert!(bytes == want);
    assert_eq!(capsule, Some((4001, Box::from(&b"bye"[..]))));
    assert_eq!(drain_to_close(c).1, (4001, "bye".to_string()));
}

/// The texts can never leave: the idle timeout bounds the close, which is then not clean.
#[test]
fn a_close_that_cannot_send_its_texts_is_1006() {
    let server = bare_server_with("127.0.0.1:0", Some(16 * 1024), |o| o.idle_timeout = Duration::from_secs(8));
    let endpoint = server.endpoint.clone();
    let task = server.runtime.spawn(async move {
        let (connection, _send, _recv) = accept_live(&endpoint).await;
        capsule_of_within(&connection, Duration::from_secs(20)).await.map(|(code, _)| code)
    });
    let c = &server.client;
    wait_open(c);
    send_texts(c);
    let t = Instant::now();
    c.close(4001, "bye");
    let (_, (code, reason)) = drain_to_close(c);
    assert_eq!(code, 1006, "{reason}");
    assert!((Duration::from_secs(7)..Duration::from_secs(12)).contains(&t.elapsed()), "{:?}", t.elapsed());
    assert_eq!(server.runtime.block_on(task).unwrap(), Some(1006), "the host is told");
}

#[test]
fn a_drop_during_a_blocked_close_still_joins() {
    let server = bare_server_with("127.0.0.1:0", Some(16 * 1024), |_| {});
    let endpoint = server.endpoint.clone();
    let task = server.runtime.spawn(async move { accept_live(&endpoint).await });
    wait_open(&server.client);
    send_texts(&server.client);
    let _session = server.runtime.block_on(task).unwrap();
    server.client.close(4001, "bye");
    std::thread::sleep(Duration::from_millis(1500));
    assert_eq!(server.client.state(), State::Closing, "still sending");
    let t = Instant::now();
    drop(server.client);
    assert!(t.elapsed() < Duration::from_millis(500), "{:?}", t.elapsed());
}

/// The host stops the client's sending half and keeps the session and its own.
#[test]
fn a_host_that_stops_reading_the_live_stream_is_1006() {
    let server = bare_server("127.0.0.1:0");
    let endpoint = server.endpoint.clone();
    let task = server.runtime.spawn(async move {
        let (connection, send, recv) = accept_live(&endpoint).await;
        recv.stop(wtransport::VarInt::from_u32(1));
        let capsule = capsule_of_within(&connection, Duration::from_secs(20)).await.map(|(code, _)| code);
        drop(send);
        capsule
    });
    wait_open(&server.client);
    let t = Instant::now();
    server.client.send_text(HELLO);
    let (_, (code, reason)) = drain_to_close(&server.client);
    assert!(t.elapsed() < Duration::from_secs(10), "open for {:?}", t.elapsed());
    assert_eq!(code, 1006, "{reason}");
    assert_eq!(server.runtime.block_on(task).unwrap(), Some(1006), "the host is told");
}

/// The same stop just before the host's close: the close's code is the one reported.
#[test]
fn a_stopped_live_stream_keeps_the_hosts_close_code() {
    let server = bare_server("127.0.0.1:0");
    let endpoint = server.endpoint.clone();
    let task = server.runtime.spawn(async move {
        let (connection, _send, recv) = accept_live(&endpoint).await;
        recv.stop(wtransport::VarInt::from_u32(1));
        tokio::time::sleep(Duration::from_millis(200)).await;
        connection.close_session(4000, b"bye");
        connection.closed().await;
    });
    let (_, close) = drain_to_close(&server.client);
    assert_eq!(close, (4000, "bye".to_string()));
    server.runtime.block_on(task).unwrap();
}

/// The host's clean close arrives while the reader waits for room, with a broken frame still
/// unread: the violation is what is reported.
#[test]
fn a_framing_violation_behind_a_paused_reader_outranks_the_hosts_close() {
    for (bytes, code) in [
        (&[9u8, 0, 0, 0, 0][..], 1002u16),
        (&[0, 1, 0, 0, 4][..], 1009),
        (&[1, 1, 0, 0, 0, 0xff][..], 1007),
        // The FIN inside a header, then inside a body.
        (&[0, 2, 0][..], 1002),
        (&[0, 2, 0, 0, 0, b'a'][..], 1002),
    ] {
        let server = bare_server_with("127.0.0.1:0", None, |o| o.inbound_buffer_bytes = 1);
        let endpoint = server.endpoint.clone();
        let task = server.runtime.spawn(async move {
            let (connection, mut send, _recv) = accept_live(&endpoint).await;
            send.write_all(OK).await.unwrap();
            send.write_all(OK).await.unwrap();
            send.write_all(bytes).await.unwrap();
            send.finish().await.unwrap();
            connection.close_session(4000, b"bye");
            let _ = tokio::time::timeout(Duration::from_secs(2), connection.closed()).await;
        });
        server.runtime.block_on(task).unwrap();
        std::thread::sleep(Duration::from_millis(200));
        assert_eq!(server.client.state(), State::Open, "the reader is paused");
        let (got, close) = drain_to_close(&server.client);
        assert_eq!(got, vec![binary(b"ok".to_vec()), binary(b"ok".to_vec())], "{code}");
        assert_eq!(close.0, code, "{}", close.1);
    }
}

#[test]
fn a_framing_violation_closes_with_its_code() {
    for (bytes, code) in [
        (&[9u8, 0, 0, 0, 0][..], 1002u16),
        (&[0, 1, 0, 0, 4][..], 1009), // 64 MiB and one byte
        (&[1, 1, 0, 0, 0, 0xff][..], 1007),
    ] {
        let (got, close, capsule) = bare("127.0.0.1:0", Act::Bytes(bytes));
        assert_eq!(got, vec![binary(b"ok".to_vec())], "{code}");
        assert_eq!(close.0, code, "{}", close.1);
        assert_eq!(capsule, Some(u32::from(code)), "the host is told");
    }
}

/// A live stream that ends inside a message is broken, however cleanly the session closes.
#[test]
fn a_fin_inside_a_message_closes_with_1002() {
    for bytes in [&[0u8, 2, 0][..], &[0, 2, 0, 0, 0, b'a'][..]] {
        let (got, close, _) = bare("127.0.0.1:0", Act::EndWith(bytes));
        assert_eq!(got, vec![binary(b"ok".to_vec())], "{bytes:?}");
        assert_eq!(close.0, 1002, "{}", close.1);
    }
    // Ending between messages is not.
    let (got, close, _) = bare("127.0.0.1:0", Act::EndWith(&[]));
    assert_eq!(got, vec![binary(b"ok".to_vec())]);
    assert_eq!(close, (1000, "bye".to_string()));
}

#[test]
fn the_hosts_end_maps_to_a_close_code() {
    for (act, want) in [(Act::CloseSession(0), 1005u16), (Act::CloseSession(70_000), 1002), (Act::CloseQuic, 1006)] {
        let (got, close, _) = bare("127.0.0.1:0", act);
        assert_eq!(got, vec![binary(b"ok".to_vec())], "{want}");
        assert_eq!(close.0, want, "{}", close.1);
    }
    // A live stream reset under a session that stays up.
    let (_, close, _) = bare("127.0.0.1:0", Act::ResetLive);
    assert_eq!(close.0, 1006, "{}", close.1);
}

#[test]
fn a_bracketed_ipv6_host_connects() {
    if std::net::UdpSocket::bind("[::1]:0").is_err() {
        eprintln!("skip: no IPv6 loopback");
        return;
    }
    let (got, close, _) = bare("[::1]:0", Act::CloseSession(4000));
    assert_eq!(got, vec![binary(b"ok".to_vec())]);
    assert_eq!(close, (4000, "bye".to_string()));
}

/// A view reads no stream the host opens: it neither stops nor resets one, the stream's bytes
/// wait unread, live messages go on, and the host has QUIC's default 100 streams, its HTTP/3
/// control stream among them.
#[test]
fn a_view_leaves_the_hosts_media_streams_unread() {
    let server = bare_server("127.0.0.1:0");
    let endpoint = server.endpoint.clone();
    let c = &server.client;
    let (connection, mut live, _uplink, mut streams) = server.runtime.block_on(async {
        let (connection, send, recv) = accept_live(&endpoint).await;
        let open = async {
            let mut streams = Vec::new();
            for _ in 0..99 {
                let mut stream = connection.open_uni().await.unwrap().await.unwrap();
                stream.write_all(&[0x02; 21]).await.unwrap();
                streams.push(stream);
            }
            streams
        };
        let streams = tokio::time::timeout(Duration::from_secs(10), open).await.expect("99 streams");
        (connection, send, recv, streams)
    });
    wait_open(c);
    server.runtime.block_on(async {
        let waited = tokio::time::timeout(Duration::from_millis(300), async {
            connection.open_uni().await.unwrap().await.unwrap()
        });
        assert!(waited.await.is_err(), "no 100th stream");
        // Far more than a stream's receive window: the write waits for a reader.
        let bytes = vec![7; 4 << 20];
        let written = tokio::time::timeout(Duration::from_millis(500), streams[0].write_all(&bytes));
        assert!(written.await.is_err(), "unread");
        let stopped = tokio::time::timeout(Duration::from_millis(100), streams[1].quic_stream().stopped());
        assert!(stopped.await.is_err(), "neither stopped nor acknowledged as read");
        live.write_all(OK).await.unwrap();
    });
    let message = until("the live message", || c.take_message());
    assert_eq!(message, binary(b"ok".to_vec()));
    assert_eq!((c.state(), c.available()), (State::Open, 0));
}

/// Faults: the timeout covers the whole body, or a silent body holds its request and its stream.
#[test]
fn only_a_silent_body_is_given_up() {
    const STALL: Duration = Duration::from_secs(1);
    let server = bare_server("127.0.0.1:0");
    let endpoint = server.endpoint.clone();
    let task = server.runtime.spawn(async move {
        let (connection, _send, _recv) = accept_live(&endpoint).await;
        let (mut send, mut recv) = connection.accept_bi().await.unwrap();
        read_to_end(&mut recv).await;
        send.write_all(&[200, 0, 0, 5, 0, 0, 0]).await.unwrap();
        for piece in b"slow!" {
            tokio::time::sleep(STALL * 3 / 10).await;
            send.write_all(&[*piece]).await.unwrap();
        }
        send.finish().await.unwrap();

        let (mut send, mut recv) = connection.accept_bi().await.unwrap();
        read_to_end(&mut recv).await; // the client's side of the stream has ended
        send.write_all(&[200, 0, 0, 5, 0, 0, 0, b's']).await.unwrap();
        tokio::time::timeout(STALL * 5, send.quic_stream().stopped()).await.expect("the host's side is stopped").unwrap();
        connection
    });
    let c = &server.client;
    wait_open(c);
    c.get("/resources/sha256/ab", "", "", Some(STALL));
    assert_eq!(until("the slow body", || c.take_response()).result.expect("a reply").body, b"slow!");
    c.get("/resources/sha256/ab", "", "", Some(STALL));
    let given_up = until("the silent body", || c.take_response()).result;
    assert_eq!(given_up.err().as_deref(), Some("resource reply: stalled"));
    assert_eq!(c.state(), State::Open);
    server.runtime.block_on(task).unwrap();
}

#[test]
fn a_reply_that_breaks_its_header_is_an_error() {
    // (reply header and body, the error)
    let cases: [(&[u8], &str); 8] = [
        (&[200, 0, 0, 2, 0, 0, 0, b'a', b'b', b'c'], "longer than declared"),
        (&[200, 0, 0, 4, 0, 0, 0, b'a'], "shorter than declared"),
        (&[200, 0, 3, 0, 0, 0, 0], "unknown coding"),
        (&[200, 0, 0, 1, 0, 0, 0x40], "too large"), // 1 GiB and one byte
        (&[200, 0, 0], "resource reply: "),
        // The request accepts gzip only; an error has coding 0 and no body.
        (&[200, 0, 2, 0, 0, 0, 0], "resource reply: coding not accepted: zstd"),
        (&[247, 1, 1, 1, 0, 0, 0, b'x'], "error status with a body"),
        (&[247, 1, 0, 3, 0, 0, 0, b'a', b'b', b'c'], "error status with a body"),
    ];
    // Still a reply, for the caller to retry.
    const BUSY: &[u8] = &[247, 1, 0, 0, 0, 0, 0];
    let server = bare_server("127.0.0.1:0");
    let endpoint = server.endpoint.clone();
    let task = server.runtime.spawn(async move {
        let (connection, _send, _recv) = accept_live(&endpoint).await;
        let mut requests = Vec::new();
        for reply in cases.iter().map(|(reply, _)| *reply).chain([BUSY]) {
            let (mut send, mut recv) = connection.accept_bi().await.unwrap();
            let mut request = Vec::new();
            let mut chunk = [0u8; 256];
            while let Some(n) = recv.read(&mut chunk).await.unwrap() {
                request.extend_from_slice(&chunk[..n]);
            }
            requests.push(request);
            send.write_all(reply).await.unwrap();
            send.finish().await.ok(); // the client may stop the stream first
        }
        (requests, connection)
    });
    let c = &server.client;
    wait_open(c);
    for (_, error) in cases {
        let id = c.get("/resources/sha256/ab", "cd", "gzip", None);
        let r = until("the reply", || c.take_response());
        assert_eq!(r.id, id);
        let got = r.result.expect_err(error);
        // The receiver reads the coding out of this one, so it is checked whole.
        if error.ends_with(": zstd") {
            assert_eq!(got, error);
        } else {
            assert!(got.contains(error), "{got}");
        }
    }
    c.get("/resources/sha256/ab", "cd", "gzip", None);
    let busy = until("the reply", || c.take_response()).result.expect("a 503");
    assert_eq!((busy.status, busy.coding, busy.body.len()), (503, 0, 0));
    assert_eq!(c.state(), State::Open);
    let (requests, _connection) = server.runtime.block_on(task).unwrap();
    let mut want = vec![0x01, 1, 20, 0];
    want.extend_from_slice(b"/resources/sha256/ab");
    want.extend_from_slice(&[2, b'c', b'd']);
    assert!(requests.iter().all(|r| *r == want), "{requests:?}");
}

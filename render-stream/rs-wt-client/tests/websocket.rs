//! The WebSocket carrier of the audio client against a server in this process, which speaks as
//! much HTTP and WebSocket as a test needs it to, plain or in TLS.

use std::io::{Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use render_stream_wt_client::{
    AudioClient, AudioEnd, AudioHandle, AudioSink, NotOpen, ResponseBody, Wake, WebSocketOptions,
};
use rustls::pki_types::{PrivateKeyDer, PrivatePkcs8KeyDer};
use rustls::{ServerConfig, ServerConnection, StreamOwned};
use tokio_tungstenite::tungstenite::handshake::derive_accept_key;
use tokio_tungstenite::tungstenite::protocol::{CloseFrame, Role};
use tokio_tungstenite::tungstenite::{Message, WebSocket};

const SUBPROTOCOL: &str = "render-stream-audio.1";
const MAX_MESSAGE: usize = 128 << 10;
const LIMIT: Duration = Duration::from_secs(30);

fn wait_until(what: &str, mut done: impl FnMut() -> bool) {
    let deadline = Instant::now() + LIMIT;
    while !done() {
        assert!(Instant::now() < deadline, "timed out waiting for {what}");
        std::thread::sleep(Duration::from_millis(2));
    }
}

// ------------------------------------------------------------------------------ the sink

#[derive(Clone, Debug, PartialEq)]
enum Got {
    Opened,
    Text(String),
    Binary(Vec<u8>),
    Resource(u64, Result<(u16, Vec<u8>), String>),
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

    fn has(&self, f: impl Fn(&Got) -> bool) -> bool {
        self.0.lock().unwrap().iter().any(f)
    }

    fn wait_for(&self, what: &str, f: impl Fn(&Got) -> bool) {
        wait_until(what, || self.has(&f));
    }

    /// The session's end; it comes once, after everything else.
    fn closed(&self) -> AudioEnd {
        self.wait_for("closed", |g| matches!(g, Got::Closed(_)));
        let all = self.all();
        assert_eq!(all.iter().filter(|g| matches!(g, Got::Closed(_))).count(), 1);
        match all.last() {
            Some(Got::Closed(end)) => end.clone(),
            _ => panic!("something followed closed"),
        }
    }

    fn resource(&self, id: u64) -> Result<(u16, Vec<u8>), String> {
        self.wait_for("a resource", |g| matches!(g, Got::Resource(i, _) if *i == id));
        let answers: Vec<_> = self
            .all()
            .into_iter()
            .filter_map(|g| match g {
                Got::Resource(i, result) if i == id => Some(result),
                _ => None,
            })
            .collect();
        assert_eq!(answers.len(), 1);
        answers[0].clone()
    }
}

/// Held shut, it keeps a sink's call from returning.
#[derive(Clone, Default)]
struct Latch(Arc<(Mutex<bool>, Condvar)>);

impl Latch {
    fn open(&self) {
        *self.0 .0.lock().unwrap() = true;
        self.0 .1.notify_all();
    }

    fn wait(&self) {
        let mut open = self.0 .0.lock().unwrap();
        while !*open {
            let (guard, waited) = self.0 .1.wait_timeout(open, LIMIT).unwrap();
            assert!(!waited.timed_out(), "the latch was never opened");
            open = guard;
        }
    }
}

#[derive(Default)]
struct Sink {
    log: Log,
    /// Sent from `opened`.
    hello: Vec<String>,
    /// Asked for after them.
    close: Option<(u16, &'static str)>,
    /// Each binary message waits for it.
    slow: Option<Latch>,
}

impl AudioSink for Sink {
    fn opened(&mut self, session: &AudioHandle) -> Wake {
        for text in &self.hello {
            session.send_text(text).unwrap();
        }
        if let Some((code, reason)) = self.close {
            session.close(code, reason);
        }
        // Last, so that a test that waits for it acts only once the texts are queued.
        self.log.push(Got::Opened);
        None
    }
    fn text(&mut self, _: &AudioHandle, text: &str) -> Wake {
        self.log.push(Got::Text(text.into()));
        None
    }
    fn binary(&mut self, _: &AudioHandle, message: Vec<u8>) -> Wake {
        if let Some(latch) = &self.slow {
            latch.wait();
        }
        self.log.push(Got::Binary(message));
        None
    }
    fn take_block(&mut self, _: &AudioHandle, _: [u8; 16], _: Vec<u8>) -> Wake {
        panic!("a take stream over a WebSocket")
    }
    fn take_end(&mut self, _: &AudioHandle, _: [u8; 16]) -> Wake {
        panic!("a take stream over a WebSocket")
    }
    fn take_abandoned(&mut self, _: &AudioHandle, _: [u8; 16]) -> Wake {
        panic!("a take stream over a WebSocket")
    }
    fn lane_block(&mut self, _: &AudioHandle, _: u8, _: Vec<u8>) -> Wake {
        panic!("a lane stream over a WebSocket")
    }
    fn resource(&mut self, _: &AudioHandle, id: u64, result: Result<ResponseBody, String>) -> Wake {
        let result = result.map(|r| {
            assert_eq!(r.coding, 0);
            (r.status, r.body)
        });
        self.log.push(Got::Resource(id, result));
        None
    }
    fn wake(&mut self, _: &AudioHandle) -> Wake {
        None
    }
    fn closed(&mut self, _: &AudioHandle, end: AudioEnd) {
        self.log.push(Got::Closed(end));
    }
}

// ------------------------------------------------------------------------------ the server

trait Io: Read + Write + Send {}
impl<T: Read + Write + Send> Io for T {}
type Conn = Box<dyn Io>;

/// Serves every connection on a thread of its own. Returns the port and how many it accepted.
fn serve(tls: Option<Arc<ServerConfig>>, handler: impl Fn(Conn) + Send + Sync + 'static) -> (u16, Arc<AtomicUsize>) {
    let listener = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = listener.local_addr().unwrap().port();
    let accepted = Arc::new(AtomicUsize::new(0));
    let handler = Arc::new(handler);
    let count = accepted.clone();
    std::thread::spawn(move || {
        for stream in listener.incoming() {
            let stream: TcpStream = stream.unwrap();
            stream.set_read_timeout(Some(LIMIT)).unwrap();
            stream.set_write_timeout(Some(LIMIT)).unwrap();
            count.fetch_add(1, Ordering::SeqCst);
            let (handler, tls) = (handler.clone(), tls.clone());
            std::thread::spawn(move || match tls {
                Some(config) => {
                    let session = ServerConnection::new(config).unwrap();
                    handler(Box::new(StreamOwned::new(session, stream)))
                }
                None => handler(Box::new(stream)),
            });
        }
    });
    (port, accepted)
}

/// A request's head. None: the peer gave up first.
fn read_head(conn: &mut Conn) -> Option<String> {
    let mut head = Vec::new();
    let mut byte = [0u8];
    while !head.ends_with(b"\r\n\r\n") {
        match conn.read(&mut byte) {
            Ok(1) => head.push(byte[0]),
            _ => return None,
        }
    }
    Some(String::from_utf8(head).unwrap())
}

fn header<'a>(head: &'a str, name: &str) -> Option<&'a str> {
    head.lines().filter_map(|l| l.split_once(':')).find(|(n, _)| n.eq_ignore_ascii_case(name)).map(|(_, v)| v.trim())
}

fn switch(mut conn: Conn, head: &str, subprotocol: Option<&str>) -> WebSocket<Conn> {
    let accept = derive_accept_key(header(head, "sec-websocket-key").unwrap().as_bytes());
    let mut answer = format!(
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {accept}\r\n"
    );
    if let Some(name) = subprotocol {
        answer += &format!("Sec-WebSocket-Protocol: {name}\r\n");
    }
    answer += "\r\n";
    conn.write_all(answer.as_bytes()).unwrap();
    conn.flush().unwrap();
    WebSocket::from_raw_socket(conn, Role::Server, None)
}

fn upgrade(mut conn: Conn) -> WebSocket<Conn> {
    let head = read_head(&mut conn).expect("an upgrade request");
    switch(conn, &head, Some(SUBPROTOCOL))
}

/// What the client sent until its connection ended.
fn drain(ws: &mut WebSocket<Conn>) -> Vec<Message> {
    let mut got = Vec::new();
    while let Ok(message) = ws.read() {
        got.push(message);
    }
    got
}

fn close_of(got: &[Message]) -> Option<(u16, String)> {
    got.iter().find_map(|m| match m {
        Message::Close(Some(f)) => Some((f.code.into(), f.reason.as_str().to_string())),
        _ => None,
    })
}

/// A server of one kind of session: it upgrades, runs `script` and hands over what came after.
fn session(script: impl Fn(&mut WebSocket<Conn>) + Send + Sync + 'static) -> (u16, Arc<Mutex<Option<Vec<Message>>>>) {
    let rest = Arc::new(Mutex::new(None));
    let kept = rest.clone();
    let (port, _) = serve(None, move |conn| {
        let mut ws = upgrade(conn);
        script(&mut ws);
        let _ = ws.flush();
        let got = drain(&mut ws);
        *kept.lock().unwrap() = Some(got);
    });
    (port, rest)
}

fn received(rest: &Arc<Mutex<Option<Vec<Message>>>>) -> Vec<Message> {
    wait_until("the client's connection to end", || rest.lock().unwrap().is_some());
    rest.lock().unwrap().clone().unwrap()
}

fn options(port: u16) -> WebSocketOptions {
    WebSocketOptions::new(format!("ws://127.0.0.1:{port}/render-stream"), format!("http://127.0.0.1:{port}/base/"))
}

fn open(options: WebSocketOptions, sink: Sink) -> (AudioClient, Log) {
    let log = sink.log.clone();
    (AudioClient::open_websocket(options, Box::new(sink)).unwrap(), log)
}

/// The end of a session whose server does nothing but `handler`.
fn end_against(handler: impl Fn(Conn) + Send + Sync + 'static) -> AudioEnd {
    let (port, _) = serve(None, handler);
    let (_client, log) = open(options(port), Sink::default());
    log.closed()
}

fn closed(code: u16, reason: &str) -> AudioEnd {
    AudioEnd::Closed { code, reason: reason.into() }
}

fn fault(end: AudioEnd) -> String {
    match end {
        AudioEnd::Fault(reason) => reason,
        other => panic!("not a fault: {other:?}"),
    }
}

// ------------------------------------------------------------------------------ messages and closes

#[test]
fn texts_blocks_and_closes_go_in_order() {
    let head = Arc::new(Mutex::new(String::new()));
    let seen = head.clone();
    let sent = Arc::new(Mutex::new(Vec::new()));
    let kept = sent.clone();
    let (port, _) = serve(None, move |mut conn| {
        let request = read_head(&mut conn).unwrap();
        *seen.lock().unwrap() = request.clone();
        let mut ws = switch(conn, &request, Some(SUBPROTOCOL));
        assert_eq!(ws.read().unwrap(), Message::text("hello"));
        ws.send(Message::text("a")).unwrap();
        ws.send(Message::binary(vec![1, 2, 3])).unwrap();
        ws.send(Message::text("")).unwrap();
        ws.send(Message::binary(vec![7; MAX_MESSAGE])).unwrap();
        ws.send(Message::Ping(vec![9].into())).unwrap();
        ws.send(Message::text("b")).unwrap();
        let got = drain(&mut ws);
        *kept.lock().unwrap() = got;
    });
    let mut options = options(port);
    options.url += "?x=1";
    let (client, log) = open(options, Sink { hello: vec!["hello".into()], ..Sink::default() });
    let handle = client.handle();
    log.wait_for("the last text", |g| *g == Got::Text("b".into()));
    handle.send_text("one").unwrap();
    handle.send_text("two").unwrap();
    handle.close(4001, "bye");
    assert_eq!(handle.send_text("late"), Err(NotOpen));

    assert_eq!(log.closed(), closed(4001, "bye"));
    assert_eq!(
        log.all()[..6],
        [
            Got::Opened,
            Got::Text("a".into()),
            Got::Binary(vec![1, 2, 3]),
            Got::Text(String::new()),
            Got::Binary(vec![7; MAX_MESSAGE]),
            Got::Text("b".into()),
        ]
    );
    wait_until("the server's read", || !sent.lock().unwrap().is_empty());
    let sent: Vec<Message> = sent.lock().unwrap().clone().into_iter().filter(|m| !m.is_pong()).collect();
    let frame = CloseFrame { code: 4001.into(), reason: "bye".into() };
    assert_eq!(sent, [Message::text("one"), Message::text("two"), Message::Close(Some(frame))]);

    let head = head.lock().unwrap();
    assert!(head.starts_with("GET /render-stream?x=1 HTTP/1.1\r\n"), "{head}");
    assert_eq!(header(&head, "host"), Some(format!("127.0.0.1:{port}").as_str()));
    assert_eq!(header(&head, "sec-websocket-protocol"), Some(SUBPROTOCOL));
    assert_eq!(header(&head, "sec-websocket-extensions"), None);
    assert_eq!(header(&head, "origin"), None);
}

#[test]
fn the_hosts_close_is_reported_after_what_it_sent() {
    for (frame, code, reason) in [
        (Some(CloseFrame { code: 1001.into(), reason: "stream-ended".into() }), 1001, "stream-ended"),
        (None, 1005, ""),
    ] {
        let (port, rest) = session(move |ws| {
            ws.send(Message::text("x")).unwrap();
            ws.send(Message::binary(vec![4])).unwrap();
            ws.close(frame.clone()).unwrap();
        });
        let (client, log) = open(options(port), Sink::default());
        assert_eq!(log.closed(), closed(code, reason));
        assert_eq!(log.all()[..3], [Got::Opened, Got::Text("x".into()), Got::Binary(vec![4])]);
        assert_eq!(client.handle().send_text("late"), Err(NotOpen));
        // The close was answered, and the connection then ended.
        assert!(received(&rest).iter().any(Message::is_close));
    }
}

#[test]
fn texts_queued_before_a_close_all_arrive() {
    const TEXTS: usize = 2000;
    let (port, rest) = session(|_| std::thread::sleep(Duration::from_millis(200)));
    // More than the sockets hold, so that the close frame waits behind texts not yet sent.
    let hello = (0..TEXTS).map(|i| format!("{i:04}{}", "x".repeat(4096))).collect();
    let (_client, log) = open(options(port), Sink { hello, close: Some((1000, "done")), ..Sink::default() });
    assert_eq!(log.closed(), closed(1000, "done"));
    let got = received(&rest);
    assert_eq!(got.len(), TEXTS + 1);
    for (i, message) in got[..TEXTS].iter().enumerate() {
        assert!(message.to_text().unwrap().starts_with(&format!("{i:04}")));
    }
    assert_eq!(close_of(&got), Some((1000, "done".into())));
}

#[test]
fn a_lost_connection_is_1006() {
    let (port, _) = serve(None, |conn| {
        let mut ws = upgrade(conn);
        ws.send(Message::text("x")).unwrap();
    });
    let (_client, log) = open(options(port), Sink::default());
    assert!(matches!(log.closed(), AudioEnd::Closed { code: 1006, .. }), "{:?}", log.all());
    assert!(log.has(|g| *g == Got::Text("x".into())));
}

// ------------------------------------------------------------------------------ refusals and faults

#[test]
fn refusal_statuses_are_reported_and_redirects_are_not_followed() {
    for version in ["1.1", "1.0"] {
        for status in [302u16, 400, 401, 403, 404, 503, 200] {
            let (port, accepted) = serve(None, move |mut conn| {
                read_head(&mut conn).unwrap();
                let answer = format!("HTTP/{version} {status} No\r\nLocation: /elsewhere\r\nContent-Length: 0\r\n\r\n");
                conn.write_all(answer.as_bytes()).unwrap();
            });
            let (_client, log) = open(options(port), Sink::default());
            assert_eq!(log.closed(), AudioEnd::Refused(status), "HTTP/{version}");
            assert_eq!(accepted.load(Ordering::SeqCst), 1);
            assert!(!log.has(|g| *g == Got::Opened));
        }
    }
}

/// The end of a session whose upgrade is answered 101 in `version` with `headers` more, and
/// whether it opened.
fn end_of_switch(version: &'static str, headers: &'static str) -> (AudioEnd, bool) {
    let (port, _) = serve(None, move |mut conn| {
        let head = read_head(&mut conn).unwrap();
        let accept = derive_accept_key(header(&head, "sec-websocket-key").unwrap().as_bytes());
        let answer = format!(
            "HTTP/{version} 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {accept}\r\nSec-WebSocket-Protocol: {SUBPROTOCOL}\r\n{headers}\r\n"
        );
        conn.write_all(answer.as_bytes()).unwrap();
        conn.flush().unwrap();
        while conn.read(&mut [0; 512]).is_ok_and(|n| n > 0) {}
    });
    let (_client, log) = open(options(port), Sink::default());
    let end = log.closed();
    (end, log.has(|g| *g == Got::Opened))
}

#[test]
fn a_switch_in_http_1_0_is_a_fault() {
    let (end, opened) = end_of_switch("1.0", "");
    assert!(fault(end).starts_with("WebSocket upgrade: "));
    assert!(!opened);
}

#[test]
fn an_extension_that_was_not_offered_is_a_fault() {
    let (end, opened) = end_of_switch("1.1", "Sec-WebSocket-Extensions: permessage-deflate\r\n");
    assert_eq!(fault(end), "WebSocket upgrade: the host chose an extension that was not offered");
    assert!(!opened);
}

#[test]
fn no_answer_ends_at_the_connect_timeout() {
    for scheme in ["ws", "wss"] {
        // Accepts, and says nothing: the upgrade of `ws` and the handshake of `wss` wait.
        let (port, _) = serve(None, |mut conn| while conn.read(&mut [0; 512]).is_ok_and(|n| n > 0) {});
        let mut options = WebSocketOptions::new(
            format!("{scheme}://127.0.0.1:{port}/r"),
            format!("{}://127.0.0.1:{port}/", scheme.replace("ws", "http")),
        );
        options.connect_timeout = Duration::from_millis(300);
        let started = Instant::now();
        let (_client, log) = open(options, Sink::default());
        assert_eq!(log.closed(), AudioEnd::NoAnswer);
        assert!(started.elapsed() >= Duration::from_millis(300));
    }
}

#[test]
fn a_connect_that_fails_is_a_fault() {
    // Nothing listens on a port that was just given back.
    let port = TcpListener::bind("127.0.0.1:0").unwrap().local_addr().unwrap().port();
    let (_client, log) = open(options(port), Sink::default());
    assert!(fault(log.closed()).starts_with("connect: "), "{:?}", log.all());

    let reason = fault(end_against(|mut conn| {
        read_head(&mut conn).unwrap();
    }));
    assert!(reason.starts_with("WebSocket upgrade: "), "{reason}");
}

#[test]
fn an_answer_without_the_subprotocol_is_a_fault() {
    for subprotocol in [None, Some("render-stream.24")] {
        let reason = fault(end_against(move |mut conn| {
            let head = read_head(&mut conn).unwrap();
            let mut ws = switch(conn, &head, subprotocol);
            drain(&mut ws);
        }));
        assert!(reason.to_lowercase().contains("subprotocol"), "{reason}");
    }
}

/// The end of a session whose host sends `bytes` as they are, and the close the host then got.
fn end_after(bytes: Vec<u8>) -> (AudioEnd, Option<(u16, String)>) {
    let (port, rest) = session(move |ws| {
        ws.get_mut().write_all(&bytes).unwrap();
        ws.get_mut().flush().unwrap();
    });
    let (_client, log) = open(options(port), Sink::default());
    let end = log.closed();
    assert!(!log.has(|g| matches!(g, Got::Text(_) | Got::Binary(_))));
    (end, close_of(&received(&rest)))
}

/// An unmasked frame, as a server sends it.
fn frame(first: u8, payload: &[u8]) -> Vec<u8> {
    let mut frame = vec![first];
    match payload.len() {
        n @ 0..=125 => frame.push(n as u8),
        n @ 126..=65535 => {
            frame.push(126);
            frame.extend_from_slice(&(n as u16).to_be_bytes());
        }
        n => {
            frame.push(127);
            frame.extend_from_slice(&(n as u64).to_be_bytes());
        }
    }
    frame.extend_from_slice(payload);
    frame
}

#[test]
fn an_oversized_message_ends_with_1009() {
    let whole = frame(0x82, &vec![0; MAX_MESSAGE + 1]);
    let text = frame(0x81, &vec![b'a'; MAX_MESSAGE + 1]);
    let mut parts = frame(0x02, &vec![0; MAX_MESSAGE / 2 + 1]);
    parts.extend(frame(0x80, &vec![0; MAX_MESSAGE / 2 + 1]));
    for bytes in [whole, text, parts] {
        let (end, got) = end_after(bytes);
        assert_eq!(end, closed(1009, "message-too-large"));
        assert_eq!(got, Some((1009, "message-too-large".into())));
    }
}

#[test]
fn texts_and_the_close_reach_a_host_that_reads_late_and_is_still_sending() {
    const TEXTS: usize = 32;
    let (port, rest) = session(|ws| {
        // The start of a message far too large: more than the client reads before it gives it up.
        let mut start = vec![0x82, 127];
        start.extend_from_slice(&(8u64 << 20).to_be_bytes());
        start.resize(start.len() + (512 << 10), 0);
        let _ = ws.get_mut().write_all(&start);
        std::thread::sleep(Duration::from_millis(200));
    });
    let hello = vec!["x".repeat(64 << 10); TEXTS];
    let (_client, log) = open(options(port), Sink { hello, ..Sink::default() });
    assert_eq!(log.closed(), closed(1009, "message-too-large"));
    let got = received(&rest);
    assert_eq!(got.len(), TEXTS + 1, "what was queued did not all arrive");
    assert_eq!(close_of(&got), Some((1009, "message-too-large".into())));
}

#[test]
fn a_message_that_breaks_the_protocol_ends_the_session() {
    // A text that is not UTF-8, and a frame with a reserved bit.
    for (bytes, code) in [(frame(0x81, &[0xff, 0xfe]), 1007), (frame(0xc1, b"x"), 1002)] {
        let (end, got) = end_after(bytes);
        assert_eq!(end, closed(code, "audio-protocol"));
        assert_eq!(got, Some((code, "audio-protocol".into())));
    }
}

// ------------------------------------------------------------------------------ resources

#[derive(Default)]
struct Assets {
    /// The heads of the GETs, in order.
    heads: Mutex<Vec<String>>,
    /// GETs of `/held` being served.
    held: AtomicUsize,
    release: AtomicBool,
    /// GETs of `/hang` whose connection the client has ended.
    ended: AtomicUsize,
}

fn answer(conn: &mut Conn, bytes: &[u8]) {
    let _ = conn.write_all(bytes);
    let _ = conn.flush();
}

fn get(mut conn: Conn, head: String, assets: &Assets) {
    let target = head.split(' ').nth(1).unwrap().to_string();
    assets.heads.lock().unwrap().push(head);
    let ok = "HTTP/1.1 200 OK\r\nConnection: close\r\n";
    match target.strip_prefix("/base/").unwrap_or("not under the base") {
        "length" => answer(&mut conn, format!("{ok}Content-Length: 5\r\n\r\nhello").as_bytes()),
        "chunked" => answer(
            &mut conn,
            format!("{ok}Transfer-Encoding: chunked\r\n\r\n3\r\nhel\r\n2\r\nlo\r\n0\r\n\r\n").as_bytes(),
        ),
        "missing" => answer(&mut conn, b"HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n\r\ngone"),
        "moved" => answer(&mut conn, b"HTTP/1.1 302 Found\r\nLocation: /base/length\r\nContent-Length: 0\r\n\r\n"),
        "short" => answer(&mut conn, format!("{ok}Content-Length: 10\r\n\r\nhello").as_bytes()),
        "cut-chunk" => answer(&mut conn, format!("{ok}Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n").as_bytes()),
        "huge" => answer(&mut conn, format!("{ok}Content-Length: 2147483648\r\n\r\n").as_bytes()),
        "gzip" => answer(&mut conn, format!("{ok}Content-Encoding: gzip\r\nContent-Length: 1\r\n\r\nz").as_bytes()),
        "echo" => {
            answer(&mut conn, format!("{ok}Content-Encoding: secret-token\r\nContent-Length: 1\r\n\r\nz").as_bytes())
        }
        "hang" => {
            while conn.read(&mut [0; 64]).is_ok_and(|n| n > 0) {}
            assets.ended.fetch_add(1, Ordering::SeqCst);
        }
        "held" => {
            assets.held.fetch_add(1, Ordering::SeqCst);
            wait_until("the release", || assets.release.load(Ordering::SeqCst));
            // Before the answer, which frees the client's place for the next.
            assets.held.fetch_sub(1, Ordering::SeqCst);
            answer(&mut conn, format!("{ok}Content-Length: 1\r\n\r\nh").as_bytes());
        }
        other => panic!("asked for {other}"),
    }
}

/// A server of assets under `/base/` and of a session that stays open.
fn asset_server(tls: Option<Arc<ServerConfig>>) -> (u16, Arc<Assets>) {
    let assets = Arc::new(Assets::default());
    let shared = assets.clone();
    let (port, _) = serve(tls, move |mut conn| {
        let Some(head) = read_head(&mut conn) else { return };
        if header(&head, "upgrade").is_some() {
            drain(&mut switch(conn, &head, Some(SUBPROTOCOL)));
        } else {
            get(conn, head, &shared);
        }
    });
    (port, assets)
}

#[test]
fn resources_answer_with_a_length_in_chunks_or_an_error() {
    let (port, assets) = asset_server(None);
    let (client, log) = open(options(port), Sink::default());
    // Asked for before the session opens.
    let handle = client.handle();
    let first = handle.get("/length", "secret-token");
    assert_eq!(log.resource(first), Ok((200, b"hello".to_vec())));
    {
        let heads = assets.heads.lock().unwrap();
        let head = &heads[0];
        assert!(head.starts_with("GET /base/length HTTP/1.1\r\n"), "{head}");
        assert_eq!(header(head, "host"), Some(format!("127.0.0.1:{port}").as_str()));
        assert_eq!(header(head, "authorization"), Some("Bearer secret-token"));
        assert_eq!(header(head, "accept-encoding"), Some("identity"));
    }
    assert_eq!(log.resource(handle.get("/chunked", "")), Ok((200, b"hello".to_vec())));
    assert_eq!(header(assets.heads.lock().unwrap().last().unwrap(), "authorization"), None);
    assert_eq!(log.resource(handle.get("/missing", "")), Ok((404, Vec::new())));
    let asked = assets.heads.lock().unwrap().len();
    assert_eq!(log.resource(handle.get("/moved", "")), Ok((302, Vec::new())));
    assert_eq!(assets.heads.lock().unwrap().len(), asked + 1, "the redirect was followed");

    for (path, why) in [
        ("/short", "resource reply: "),
        ("/cut-chunk", "resource reply: "),
        ("/huge", "resource reply: body too large"),
        ("/gzip", "resource reply: coding not accepted: gzip"),
        ("/echo", "resource reply: coding not accepted: unknown"),
    ] {
        let error = log.resource(handle.get(path, "secret-token")).unwrap_err();
        assert!(error.starts_with(why), "{path}: {error}");
        assert!(!error.contains("secret-token") && !error.contains(path), "{error}");
    }
    for (path, token) in [("/a b", ""), ("/length", "two\nlines")] {
        let error = log.resource(handle.get(path, token)).unwrap_err();
        assert!(error.starts_with("resource request: "), "{error}");
        assert!(!error.contains("lines") && !error.contains("a b"), "{error}");
    }
}

#[test]
fn a_cancelled_resource_ends_its_request_and_is_not_answered() {
    let (port, assets) = asset_server(None);
    let (client, log) = open(options(port), Sink::default());
    let handle = client.handle();
    log.wait_for("opened", |g| *g == Got::Opened);
    let hung = handle.get("/hang", "");
    wait_until("the request", || assets.heads.lock().unwrap().len() == 1);
    handle.cancel(hung);
    wait_until("its connection to end", || assets.ended.load(Ordering::SeqCst) == 1);
    assert_eq!(log.resource(handle.get("/length", "")), Ok((200, b"hello".to_vec())));
    handle.close(1000, "");
    assert_eq!(log.closed(), closed(1000, ""));
    assert!(!log.has(|g| matches!(g, Got::Resource(id, _) if *id == hung)));
}

#[test]
fn six_resources_go_at_once_and_the_rest_wait() {
    let (port, assets) = asset_server(None);
    let (client, log) = open(options(port), Sink::default());
    let handle = client.handle();
    let ids: Vec<u64> = (0..20).map(|_| handle.get("/held", "")).collect();
    wait_until("six requests", || assets.held.load(Ordering::SeqCst) >= 6);
    std::thread::sleep(Duration::from_millis(200));
    assert_eq!(assets.held.load(Ordering::SeqCst), 6);
    assert_eq!(assets.heads.lock().unwrap().len(), 6);
    assets.release.store(true, Ordering::SeqCst);
    for id in ids {
        assert_eq!(log.resource(id), Ok((200, b"h".to_vec())));
    }
}

#[test]
fn requests_unanswered_at_the_end_are_answered_before_closed() {
    let (port, _) = asset_server(None);
    let (client, log) = open(options(port), Sink::default());
    let handle = client.handle();
    log.wait_for("opened", |g| *g == Got::Opened);
    let ids = [handle.get("/hang", ""), handle.get("/hang", "")];
    handle.close(1000, "done");
    assert_eq!(log.closed(), closed(1000, "done"));
    for id in ids {
        assert_eq!(log.resource(id), Err("session closed".into()));
    }
}

// ------------------------------------------------------------------------------ wss

struct Authority {
    pem: String,
    server: Arc<ServerConfig>,
}

/// A certificate authority, and a server with a certificate of its for `names`.
fn authority(names: &[&str]) -> Authority {
    use rcgen::{BasicConstraints, CertificateParams, DnType, IsCa, Issuer, KeyPair};
    let key = KeyPair::generate().unwrap();
    let mut params = CertificateParams::new(Vec::new()).unwrap();
    params.is_ca = IsCa::Ca(BasicConstraints::Unconstrained);
    params.distinguished_name.push(DnType::CommonName, "test authority");
    let pem = params.self_signed(&key).unwrap().pem();
    let issuer = Issuer::new(params, key);
    let leaf_key = KeyPair::generate().unwrap();
    let names: Vec<String> = names.iter().map(|n| n.to_string()).collect();
    let leaf = CertificateParams::new(names).unwrap().signed_by(&leaf_key, &issuer).unwrap();
    let server = ServerConfig::builder_with_provider(Arc::new(rustls::crypto::ring::default_provider()))
        .with_safe_default_protocol_versions()
        .unwrap()
        .with_no_client_auth()
        .with_single_cert(
            vec![leaf.der().clone()],
            PrivateKeyDer::Pkcs8(PrivatePkcs8KeyDer::from(leaf_key.serialize_der())),
        )
        .unwrap();
    Authority { pem, server: Arc::new(server) }
}

fn secure_options(host: &str, port: u16, pem: &str) -> WebSocketOptions {
    let mut options =
        WebSocketOptions::new(format!("wss://{host}:{port}/render-stream"), format!("https://{host}:{port}/base"));
    options.authorities_pem = pem.into();
    options
}

#[test]
fn wss_trusts_the_given_authority_for_the_name_or_address_in_the_url() {
    let trusted = authority(&["localhost", "127.0.0.1"]);
    let (port, assets) = asset_server(Some(trusted.server.clone()));
    for host in ["localhost", "127.0.0.1"] {
        let (client, log) = open(secure_options(host, port, &trusted.pem), Sink::default());
        log.wait_for("opened", |g| *g == Got::Opened);
        assert_eq!(log.resource(client.handle().get("/length", "")), Ok((200, b"hello".to_vec())));
        client.handle().close(1000, "");
        assert_eq!(log.closed(), closed(1000, ""));
    }
    assert_eq!(assets.heads.lock().unwrap().len(), 2);
}

#[test]
fn wss_refuses_an_unknown_authority_or_a_wrong_name() {
    let trusted = authority(&["localhost", "127.0.0.1"]);
    let other = authority(&["localhost", "127.0.0.1"]);
    let elsewhere = authority(&["elsewhere.example"]);
    let cases = [
        // The server's authority is another than the one given.
        (&trusted.server, other.pem.as_str(), "BadSignature"),
        // The certificate is not for the address.
        (&elsewhere.server, elsewhere.pem.as_str(), "not valid for name"),
        // The built-in list does not hold a test's authority.
        (&trusted.server, "", "UnknownIssuer"),
    ];
    for (server, pem, why) in cases {
        let (port, assets) = asset_server(Some(server.clone()));
        let (_client, log) = open(secure_options("127.0.0.1", port, pem), Sink::default());
        let reason = fault(log.closed());
        assert!(reason.starts_with("TLS: ") && reason.contains(why), "{why}: {reason}");
        assert!(assets.heads.lock().unwrap().is_empty());
    }
}

// ------------------------------------------------------------------------------ a slow sink, and drop

#[test]
fn a_slow_sink_holds_back_only_its_own_connection() {
    const BLOCKS: usize = 256;
    let written = Arc::new(AtomicUsize::new(0));
    let count = written.clone();
    let (port, _) = session(move |ws| {
        for i in 0..BLOCKS {
            let mut block = vec![0; MAX_MESSAGE];
            block[..4].copy_from_slice(&(i as u32).to_le_bytes());
            ws.send(Message::binary(block)).unwrap();
            count.fetch_add(1, Ordering::SeqCst);
        }
    });
    let latch = Latch::default();
    let (_slow, slow_log) = open(options(port), Sink { slow: Some(latch.clone()), ..Sink::default() });

    let (other_port, _) = session(|ws| ws.send(Message::text("through")).unwrap());
    let (_other, other_log) = open(options(other_port), Sink::default());
    other_log.wait_for("the other session", |g| *g == Got::Text("through".into()));

    // The host is held: it stops short, and stays there.
    let mut held = 0;
    wait_until("the host to stop", || {
        let now = written.load(Ordering::SeqCst);
        let stopped = now > 0 && now == held;
        held = now;
        std::thread::sleep(Duration::from_millis(200));
        stopped
    });
    assert!(held < BLOCKS, "nothing held the host");

    latch.open();
    wait_until("every block", || {
        slow_log.0.lock().unwrap().iter().filter(|g| matches!(g, Got::Binary(_))).count() == BLOCKS
    });
    let blocks = slow_log.all();
    let order = blocks.iter().filter_map(|g| match g {
        Got::Binary(b) => Some(u32::from_le_bytes(b[..4].try_into().unwrap())),
        _ => None,
    });
    assert!(order.eq(0..BLOCKS as u32));
}

fn drop_in_time(client: AudioClient, log: &Log, phase: &str) {
    let started = Instant::now();
    drop(client);
    let took = started.elapsed();
    assert!(took < Duration::from_millis(500), "{phase}: {took:?}");
    log.closed();
}

#[test]
fn drop_takes_under_500_ms_in_every_phase() {
    let silent = |mut conn: Conn| while conn.read(&mut [0; 512]).is_ok_and(|n| n > 0) {};

    // Waiting for the answer to the upgrade, and for the TLS handshake.
    for scheme in ["ws", "wss"] {
        let (port, accepted) = serve(None, silent);
        let options = WebSocketOptions::new(
            format!("{scheme}://127.0.0.1:{port}/r"),
            format!("{}://127.0.0.1:{port}/", scheme.replace("ws", "http")),
        );
        let (client, log) = open(options, Sink::default());
        wait_until("the connection", || accepted.load(Ordering::SeqCst) == 1);
        std::thread::sleep(Duration::from_millis(50));
        drop_in_time(client, &log, scheme);
        assert_eq!(log.all(), [Got::Closed(closed(1006, "client dropped"))]);
    }

    // Open, with requests under way.
    let (port, assets) = asset_server(None);
    let (client, log) = open(options(port), Sink::default());
    log.wait_for("opened", |g| *g == Got::Opened);
    client.handle().get("/hang", "");
    wait_until("the request", || assets.heads.lock().unwrap().len() == 1);
    drop_in_time(client, &log, "open");

    // A host that reads nothing: texts wait to be sent, and then a close behind them.
    let stuck = Latch::default();
    let held = stuck.clone();
    let (port, _) = session(move |_| held.wait());
    for close in [None, Some((1000, "bye"))] {
        let hello = vec!["x".repeat(64 << 10); 256];
        let (client, log) = open(options(port), Sink { hello, close, ..Sink::default() });
        log.wait_for("opened", |g| *g == Got::Opened);
        std::thread::sleep(Duration::from_millis(100));
        let want = close.map_or(closed(1006, "client dropped"), |(code, reason)| closed(code, reason));
        drop_in_time(client, &log, "stuck");
        assert_eq!(log.closed(), want);
    }
    stuck.open();

    // Closing, with a host that never answers the close.
    let (port, _) = serve(None, |conn| {
        let mut ws = upgrade(conn);
        while ws.get_mut().read(&mut [0; 512]).is_ok_and(|n| n > 0) {}
        std::thread::sleep(LIMIT);
    });
    let (client, log) = open(options(port), Sink::default());
    log.wait_for("opened", |g| *g == Got::Opened);
    client.handle().close(1000, "bye");
    std::thread::sleep(Duration::from_millis(100));
    drop_in_time(client, &log, "closing");
    assert_eq!(log.closed(), closed(1000, "bye"));
}

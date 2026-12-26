//! The `wt` carrier against an in-crate fake host, driven through the module's C ABI exactly as
//! the capture drives it (grc_net_module_v1 -> wt_create -> grc_carrier_v1), with a wtransport
//! client on the other side.

mod common;

use std::collections::{HashMap, HashSet};
use std::ffi::{c_char, c_void, CStr, CString};
use std::sync::atomic::{AtomicI64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use render_stream_net::abi::*;
use render_stream_net::wt::wt_error_to_h3;
use wtransport::config::{states::WantsTransportConfigClient, ClientConfigBuilder, IpBindConfig};
use wtransport::endpoint::ConnectOptions;
use wtransport::error::{ConnectingError, StreamReadError};
use wtransport::tls::Sha256Digest;
use wtransport::{ClientConfig, Connection, Endpoint, RecvStream, SendStream};

use common::*;

#[test]
fn audio_feature_is_advertised() {
    let module = unsafe { &*render_stream_net::grc_net_module_v1() };
    assert_eq!(module.features & GRC_NET_FEATURE_AUDIO, GRC_NET_FEATURE_AUDIO, "WT module must advertise audio carriage");
}

#[test]
fn congestion_setting_is_advertised() {
    let module = unsafe { &*render_stream_net::grc_net_module_v1() };
    assert_eq!(module.features & GRC_NET_FEATURE_CONGESTION, GRC_NET_FEATURE_CONGESTION);
}

// ------------------------------------------------------------------------------ client side

fn rt() -> tokio::runtime::Runtime {
    tokio::runtime::Builder::new_multi_thread().worker_threads(2).enable_all().build().unwrap()
}

fn digest(hex: &str) -> Sha256Digest {
    let mut b = [0u8; 32];
    for i in 0..32 {
        b[i] = u8::from_str_radix(&hex[2 * i..2 * i + 2], 16).unwrap();
    }
    Sha256Digest::new(b)
}

fn test_client_config(hash: &str) -> ClientConfigBuilder<WantsTransportConfigClient> {
    // Test servers use IPv4, including the LAN test. On macOS an unspecified dual-stack
    // socket can get a port held by another process's IPv4 socket, which receives the replies.
    ClientConfig::builder()
        .with_bind_config(IpBindConfig::InAddrAnyV4)
        .with_server_certificate_hashes([digest(hash)])
}

async fn connect_with(url: &str, hash: &str, headers: &[(&str, &str)]) -> Result<Connection, ConnectingError> {
    let config = test_client_config(hash)
        .max_idle_timeout(Some(Duration::from_secs(10)))
        .unwrap()
        .build();
    let ep = Endpoint::client(config).unwrap();
    let mut b = ConnectOptions::builder(url);
    for (k, v) in headers {
        b = b.add_header(*k, *v);
    }
    ep.connect(b.build()).await
}

async fn connect(h: &Harness) -> Connection {
    connect_with(&h.url, &h.hash, &[("origin", "http://127.0.0.1:5173")]).await.expect("connect")
}

fn frame(kind: u8, body: &[u8]) -> Vec<u8> {
    let mut v = vec![kind];
    v.extend_from_slice(&(body.len() as u32).to_le_bytes());
    v.extend_from_slice(body);
    v
}

async fn open_live(c: &Connection) -> (SendStream, RecvStream) {
    let (mut s, r) = c.open_bi().await.unwrap().await.unwrap();
    s.write_all(&[0x00]).await.unwrap();
    (s, r)
}

/// Reads live messages until the stream ends: (messages, framing error).
async fn read_messages(r: &mut RecvStream) -> (Vec<(u8, Vec<u8>)>, Option<String>) {
    match tokio::time::timeout(Duration::from_secs(20), read_messages_inner(r)).await {
        Ok(v) => v,
        Err(_) => panic!("read_messages: no end of the live stream within 20 s"),
    }
}

async fn read_messages_inner(r: &mut RecvStream) -> (Vec<(u8, Vec<u8>)>, Option<String>) {
    let mut buf = Vec::new();
    let mut chunk = vec![0u8; 65536];
    let mut out = Vec::new();
    loop {
        match r.read(&mut chunk).await {
            Ok(Some(n)) => buf.extend_from_slice(&chunk[..n]),
            Ok(None) => break,
            Err(e) => return (out, Some(format!("read: {e}"))),
        }
        let mut at = 0;
        while buf.len() - at >= 5 {
            let kind = buf[at];
            if kind > 1 {
                return (out, Some(format!("unknown kind {kind}")));
            }
            let len = u32::from_le_bytes(buf[at + 1..at + 5].try_into().unwrap()) as usize;
            if buf.len() - at < 5 + len {
                break;
            }
            out.push((kind, buf[at + 5..at + 5 + len].to_vec()));
            at += 5 + len;
        }
        buf.drain(..at);
    }
    if !buf.is_empty() {
        return (out, Some(format!("{} trailing bytes at FIN", buf.len())));
    }
    (out, None)
}

async fn get(c: &Connection, accept: u8, path: &str, token: &str) -> (u16, u8, Vec<u8>) {
    let (mut s, mut r) = c.open_bi().await.unwrap().await.unwrap();
    let mut req = vec![0x01, accept];
    req.extend_from_slice(&(path.len() as u16).to_le_bytes());
    req.extend_from_slice(path.as_bytes());
    req.push(token.len() as u8);
    req.extend_from_slice(token.as_bytes());
    s.write_all(&req).await.unwrap();
    s.finish().await.unwrap();
    let mut res = Vec::new();
    let mut chunk = vec![0u8; 65536];
    while let Some(n) = r.read(&mut chunk).await.unwrap() {
        res.extend_from_slice(&chunk[..n]);
    }
    assert!(res.len() >= 7, "response too short");
    let status = u16::from_le_bytes([res[0], res[1]]);
    let len = u32::from_le_bytes(res[3..7].try_into().unwrap()) as usize;
    assert_eq!(res.len(), 7 + len, "body length is the header's");
    (status, res[2], res[7..].to_vec())
}

fn gunzip(b: &[u8]) -> Vec<u8> {
    use std::io::Read;
    let mut out = Vec::new();
    flate2::read::GzDecoder::new(b).read_to_end(&mut out).unwrap();
    out
}

/// The session's close as the client saw it (CLOSE_WEBTRANSPORT_SESSION), or None.
async fn close_code(c: &Connection) -> Option<(u64, String)> {
    tokio::time::timeout(Duration::from_secs(5), c.session_closed())
        .await
        .ok()
        .flatten()
        .map(|(code, r)| (u64::from(code), String::from_utf8_lossy(&r).into_owned()))
}

// ------------------------------------------------------------------------------ tests

#[test]
fn framing_split_and_coalesced_both_ways_and_drain_before_close() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    let c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    assert!(matches!(&h.events()[0], Ev::Opened { sp, origin, .. } if sp == SP && origin == "http://127.0.0.1:5173"));
    // Hub sends before the live stream exists are queued (counted) and flushed in order.
    assert!(h.send(local, b"magic+session".to_vec()));
    assert!(unsafe { (h.vt.queued_bytes)(h.vt.self_, local) } >= 13);
    let (mut s, mut r) = rt.block_on(open_live(&c));
    // Client to host: one message split over three writes, then two coalesced in one write.
    let hello = frame(1, br#"{"type":"hello","token":"x"}"#);
    rt.block_on(async {
        s.write_all(&hello[..3]).await.unwrap();
        tokio::time::sleep(Duration::from_millis(30)).await;
        s.write_all(&hello[3..9]).await.unwrap();
        tokio::time::sleep(Duration::from_millis(30)).await;
        s.write_all(&hello[9..]).await.unwrap();
        let mut two = frame(1, b"{\"type\":\"ack\",\"seq\":1}");
        two.extend(frame(1, "{\"t\":\"\u{e9}\"}".as_bytes()));
        s.write_all(&two).await.unwrap();
    });
    h.wait("three texts", |_| (h.texts(local).len() == 3).then_some(()));
    assert_eq!(
        h.texts(local),
        vec![r#"{"type":"hello","token":"x"}"#, "{\"type\":\"ack\",\"seq\":1}", "{\"t\":\"\u{e9}\"}"]
    );
    // Host to client: sizes around the frame header and the QUIC chunking, a text, then a large
    // final message and an immediate close: the close must not cut the last message (Q4.5).
    let sizes = [0usize, 1, 4, 5, 1199, 70_000, 1 << 20];
    let mut expect: Vec<(u8, Vec<u8>)> = vec![(0, b"magic+session".to_vec())];
    for (i, n) in sizes.iter().enumerate() {
        let b = body(*n, i as u8);
        assert!(h.send(local, b.clone()));
        expect.push((0, b));
    }
    assert!(h.send_text(local, "{\"type\":\"error\"}"));
    expect.push((1, b"{\"type\":\"error\"}".to_vec()));
    let last = body(4 << 20, 99);
    assert!(h.send(local, last.clone()));
    expect.push((0, last));
    h.close(local, 1000, "shutdown");
    assert!(!h.send(local, vec![1]), "a send after close is refused");
    let (got, err) = rt.block_on(read_messages(&mut r));
    assert_eq!(err, None);
    assert_eq!(got.len(), expect.len());
    assert!(got == expect, "every message, byte for byte, in order");
    assert_eq!(rt.block_on(close_code(&c)), Some((1000, "shutdown".to_string())), "CLOSE_WEBTRANSPORT_SESSION(1000)");
    assert_eq!(h.wait_closed(local), (1000, "shutdown".to_string()));
    assert_eq!(unsafe { (h.vt.queued_bytes)(h.vt.self_, local) }, 0);
}

#[test]
#[cfg(feature = "dev-paths")]  // net_fault is a dev-paths switch
fn sabotage_len_off_by_one_fails_the_framing_check() {
    let h = Harness::start(Opts { extra: vec![("net_fault", "len-off-by-one".into())], ..Default::default() });
    let rt = rt();
    let c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    let (_s, mut r) = rt.block_on(open_live(&c));
    let sent = vec![body(100, 1), body(200, 2), body(300, 3)];
    for b in &sent {
        assert!(h.send(local, b.clone()));
    }
    h.close(local, 1000, "");
    let (got, err) = rt.block_on(read_messages(&mut r));
    assert!(err.is_some() || got != sent.iter().map(|b| (0u8, b.clone())).collect::<Vec<_>>(), "framing broken");
}

#[test]
#[cfg(feature = "dev-paths")]  // net_fault is a dev-paths switch
fn sabotage_no_drain_close_loses_the_last_message() {
    let h = Harness::start(Opts { extra: vec![("net_fault", "no-drain-close".into())], ..Default::default() });
    let rt = rt();
    let c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    let (_s, mut r) = rt.block_on(open_live(&c));
    rt.block_on(async { tokio::time::sleep(Duration::from_millis(100)).await });
    let end = body(8 << 20, 5);
    assert!(h.send(local, end.clone()));
    h.close(local, 1000, "shutdown");
    let (got, _err) = rt.block_on(read_messages(&mut r));
    assert!(!got.iter().any(|(_, b)| *b == end), "the end message is lost without the drain");
    assert_eq!(rt.block_on(close_code(&c)), None, "no session close capsule either");
}

#[test]
fn client_close_maps_to_host_closed() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    // CLOSE_WEBTRANSPORT_SESSION(4001, "bye") from the client.
    let c = rt.block_on(connect(&h));
    let a = h.wait_opened(0);
    let _live = rt.block_on(open_live(&c));
    c.close_session(4001, b"bye");
    assert_eq!(h.wait_closed(a), (4001, "bye".to_string()));
    // Code 0 maps to 1005.
    let c = rt.block_on(connect(&h));
    let b = h.wait_opened(1);
    c.close_session(0, b"");
    assert_eq!(h.wait_closed(b).0, 1005);
    // A QUIC close without the capsule (a transport error) maps to 1006.
    let c = rt.block_on(connect(&h));
    let d = h.wait_opened(2);
    c.close(wtransport::VarInt::from_u32(7), b"gone");
    assert_eq!(h.wait_closed(d).0, 1006);
    // Every slot came back.
    assert!(h.fake.slots.lock().unwrap().is_empty());
}

/// The host asks a quinn client to acknowledge less often (ACK_FREQUENCY), so a client that
/// answers every paced message sends about one datagram per message: the reply carries the
/// acknowledgment. Counts only; the median window absorbs a stall of a loaded machine.
#[test]
fn a_paced_stream_costs_a_quinn_client_about_one_datagram_per_message() {
    const WARMUP: u32 = 40;
    const WINDOW: u32 = 40;
    const WINDOWS: u32 = 5;
    const TOTAL: u32 = WARMUP + WINDOW * WINDOWS;
    let h = Harness::start(Opts::default());
    let rt = rt();
    let c = rt.block_on(connect(&h));
    let (mut s, mut r) = rt.block_on(open_live(&c));
    let local = h.wait_opened(0);
    let client = rt.spawn(async move {
        let mut buf = Vec::new();
        let mut chunk = vec![0u8; 65536];
        let mut got = 0u32;
        // The client's sent-datagram count after the warm-up and after each window.
        let mut marks = Vec::new();
        while got < TOTAL {
            let n = r.read(&mut chunk).await.unwrap().expect("live stream open");
            buf.extend_from_slice(&chunk[..n]);
            let mut at = 0;
            while buf.len() - at >= 5 {
                let len = u32::from_le_bytes(buf[at + 1..at + 5].try_into().unwrap()) as usize;
                if buf.len() - at < 5 + len {
                    break;
                }
                at += 5 + len;
                got += 1;
                s.write_all(&frame(1, b"{\"type\":\"ack\"}")).await.unwrap();
                if got >= WARMUP && (got - WARMUP).is_multiple_of(WINDOW) {
                    marks.push(c.quic_connection().stats().udp_tx.datagrams);
                }
            }
            buf.drain(..at);
        }
        (marks, c, s)
    });
    for i in 0..TOTAL {
        assert!(h.send(local, body(6000, (i % 251) as u8)));
        std::thread::sleep(Duration::from_millis(16));
    }
    // The connection and the send stream stay open until the host has every reply.
    let (marks, _c, _s) =
        rt.block_on(async { tokio::time::timeout(Duration::from_secs(20), client).await }).expect("client done").unwrap();
    h.wait("every reply", |_| (h.texts(local).len() == TOTAL as usize).then_some(()));
    let mut windows: Vec<u64> = marks.windows(2).map(|w| w[1] - w[0]).collect();
    assert_eq!(windows.len(), WINDOWS as usize);
    windows.sort_unstable();
    let median = windows[windows.len() / 2];
    eprintln!("client datagrams per {WINDOW} messages, sorted: {windows:?}");
    assert!(
        median * 10 <= u64::from(WINDOW) * 13,
        "median of {median} datagrams per {WINDOW} messages is more than 1.3 per message: {windows:?}"
    );
}

#[test]
fn inbound_limits_close_like_websocket() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    let cases: [(Vec<u8>, u16); 4] = [
        (frame(1, &vec![b'a'; 4097]), 1009),
        (frame(0, b"binary"), 1003),
        (frame(7, b"?"), 1002),
        (frame(1, &[0xff, 0xfe]), 1007),
    ];
    for (i, (bytes, code)) in cases.iter().enumerate() {
        let c = rt.block_on(connect(&h));
        // Force write_all to yield after the invalid header, exposing a peer close before
        // the rest of the rejected body has entered QUIC's send buffer.
        c.quic_connection().set_send_window(64);
        let local = h.wait_opened(i);
        let (mut s, _r) = rt.block_on(open_live(&c));
        // A rejected header can stop the stream before write_all finishes. The contract is
        // the host/client close code, not successful delivery of the rejected message's body.
        let written = rt.block_on(s.write_all(bytes));
        assert_eq!(h.wait_closed(local).0, *code, "case {i}, write: {written:?}");
        assert_eq!(rt.block_on(close_code(&c)).map(|c| c.0), Some(u64::from(*code)));
    }
}

#[test]
fn resource_streams_statuses_and_codings() {
    let h = Harness::start(Opts { token: TOKEN.into(), ..Default::default() });
    let rt = rt();
    let c = rt.block_on(connect(&h));
    h.wait_opened(0);
    let pa = format!("/resources/sha256/{HASH_A}");
    let pb = format!("/resources/sha256/{HASH_B}");
    let missing = format!("/resources/sha256/{}", "c".repeat(64));
    let a = body(300_000, 7);
    rt.block_on(async {
        // identity (accept 0)
        let (st, co, b) = get(&c, 0, &pa, TOKEN).await;
        assert_eq!((st, co), (200, 0));
        assert!(b == a);
        // gzip accepted and offered
        let (st, co, b) = get(&c, 1, &pa, TOKEN).await;
        assert_eq!((st, co), (200, 1));
        assert!(b.len() < a.len());
        assert!(gunzip(&b) == a);
        // zstd accepted, not offered -> gzip; gzip accepted, not offered -> identity
        let (st, co, _) = get(&c, 3, &pa, TOKEN).await;
        assert_eq!((st, co), (200, 1));
        let (st, co, b) = get(&c, 1, &pb, TOKEN).await;
        assert_eq!((st, co, b.len()), (200, 0, 10));
        // 404, 401 (wrong and missing token), 400 (bad path, bad token)
        assert_eq!(get(&c, 0, &missing, TOKEN).await.0, 404);
        assert_eq!(get(&c, 0, &pa, &"0".repeat(64)).await.0, 401);
        assert_eq!(get(&c, 0, &pa, "").await.0, 401);
        assert_eq!(get(&c, 0, "/resources/sha256/xyz", TOKEN).await.0, 400);
        assert_eq!(get(&c, 0, &pa, "short").await.0, 400);
        assert_eq!(get(&c, 0, &pa.to_uppercase(), TOKEN).await.0, 400);
        // concurrent GETs on one session
        let gets: Vec<_> = (0..20)
            .map(|_| {
                let (c2, p) = (c.clone(), pa.clone());
                async move { get(&c2, 1, &p, TOKEN).await }
            })
            .collect();
        for r in futures_join(gets).await {
            assert_eq!(r.0, 200);
        }
    });
    let served = h.wait("served", |e| {
        let v: Vec<Ev> = e.iter().filter(|e| matches!(e, Ev::Served { .. })).cloned().collect();
        (v.len() >= 7 + 20).then_some(v)
    });
    assert_eq!(
        served[0],
        Ev::Served { hash: HASH_A.into(), status: 200, coding: 0, identity: 300_000, wire: 300_000 }
    );
    assert!(matches!(&served[1], Ev::Served { status: 200, coding: 1, identity: 300_000, wire, .. } if *wire < 300_000));
    assert!(matches!(&served[4], Ev::Served { status: 404, .. }));
    assert!(matches!(&served[5], Ev::Served { status: 401, identity: 0, wire: 0, .. }));
}

async fn futures_join<F: std::future::Future + Send + 'static>(fs: Vec<F>) -> Vec<F::Output>
where
    F::Output: Send + 'static,
{
    let hs: Vec<_> = fs.into_iter().map(tokio::spawn).collect();
    let mut out = Vec::new();
    for h in hs {
        out.push(h.await.unwrap());
    }
    out
}

/// The identity lookups (lookup(IDENTITY)) the fake has seen for `hash`.
fn identity_lookups(h: &Harness, hash: &str) -> usize {
    h.fake.lookups.lock().unwrap().iter().filter(|(k, c, coded)| k == hash && *c == GRC_CODING_IDENTITY && !coded).count()
}

/// A GET that accepts the coding a body is held in is answered from lookup_coded alone: no
/// identity lookup (the capture's inflate of a body held coded), with the identity size
/// reported. Only an identity answer looks the identity up; a miss is still 404.
#[test]
fn coded_get_never_looks_up_the_identity() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    let c = rt.block_on(connect(&h));
    h.wait_opened(0);
    let pz = format!("/resources/sha256/{HASH_Z}");
    let pa = format!("/resources/sha256/{HASH_A}");
    let missing = format!("/resources/sha256/{}", "c".repeat(64));
    rt.block_on(async {
        // zstd accepted and held: the held body.
        let (st, co, b) = get(&c, 2, &pz, "").await;
        assert_eq!((st, co), (200, 2));
        assert!(b == body(5000, 11));
        let (st, co, _) = get(&c, 3, &pz, "").await;
        assert_eq!((st, co), (200, 2));
        // gzip accepted and held (zstd accepted, not held): gzip.
        let (st, co, _) = get(&c, 3, &pa, "").await;
        assert_eq!((st, co), (200, 1));
        assert_eq!(get(&c, 2, &missing, "").await.0, 404);
    });
    assert_eq!(identity_lookups(&h, HASH_Z), 0, "a coded answer never looks up the identity");
    assert_eq!(identity_lookups(&h, HASH_A), 0, "a coded answer never looks up the identity");
    assert_eq!(identity_lookups(&h, &"c".repeat(64)), 0, "a coded miss is 404 from lookup_coded");
    rt.block_on(async {
        // gzip accepted, only zstd held: the identity, looked up once.
        let (st, co, b) = get(&c, 1, &pz, "").await;
        assert_eq!((st, co), (200, 0));
        assert!(b == body(200_000, 3));
        let (st, co, b) = get(&c, 0, &pz, "").await;
        assert_eq!((st, co, b.len()), (200, 0, 200_000));
        assert_eq!(get(&c, 0, &missing, "").await.0, 404);
    });
    assert_eq!(identity_lookups(&h, HASH_Z), 2, "each identity answer looks the identity up once");
    let served = h.wait("served", |e| {
        let v: Vec<Ev> = e.iter().filter(|e| matches!(e, Ev::Served { .. })).cloned().collect();
        (v.len() >= 7).then_some(v)
    });
    assert_eq!(served[0], Ev::Served { hash: HASH_Z.into(), status: 200, coding: 2, identity: 200_000, wire: 5000 });
    assert!(matches!(&served[3], Ev::Served { status: 404, identity: 0, wire: 0, .. }));
    assert_eq!(served[4], Ev::Served { hash: HASH_Z.into(), status: 200, coding: 0, identity: 200_000, wire: 200_000 });
    assert!(matches!(&served[6], Ev::Served { status: 404, coding: 0, identity: 0, wire: 0, .. }));
}

/// A host struct older than lookup_coded (120 bytes) gets the original order -- the identity
/// first, then the codings -- with the same answers.
#[test]
fn a_host_without_lookup_coded_keeps_the_original_order() {
    let h = Harness::start(Opts { host_size: Some(120), ..Default::default() });
    let rt = rt();
    let c = rt.block_on(connect(&h));
    h.wait_opened(0);
    let pz = format!("/resources/sha256/{HASH_Z}");
    rt.block_on(async {
        let (st, co, b) = get(&c, 2, &pz, "").await;
        assert_eq!((st, co), (200, 2));
        assert!(b == body(5000, 11));
        assert_eq!(get(&c, 2, &format!("/resources/sha256/{}", "c".repeat(64)), "").await.0, 404);
    });
    assert!(h.fake.lookups.lock().unwrap().iter().all(|(_, _, coded)| !coded), "lookup_coded is never called");
    assert_eq!(identity_lookups(&h, HASH_Z), 1);
    let served = h.wait("served", |e| {
        let v: Vec<Ev> = e.iter().filter(|e| matches!(e, Ev::Served { .. })).cloned().collect();
        (v.len() >= 2).then_some(v)
    });
    assert_eq!(served[0], Ev::Served { hash: HASH_Z.into(), status: 200, coding: 2, identity: 200_000, wire: 5000 });
    assert!(matches!(&served[1], Ev::Served { status: 404, .. }));
}

/// Identity lookups (an inflate in the capture) run off the runtime's two workers: while two
/// slow ones are in flight, coded GETs on the same session are still answered at once.
#[test]
fn slow_identity_lookups_leave_the_workers_free() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    let c = rt.block_on(connect(&h));
    h.wait_opened(0);
    let ps = format!("/resources/sha256/{HASH_S}");
    let pz = format!("/resources/sha256/{HASH_Z}");
    rt.block_on(async {
        let slow: Vec<_> = (0..2)
            .map(|_| {
                let (c2, p) = (c.clone(), ps.clone());
                tokio::spawn(async move { get(&c2, 0, &p, "").await })
            })
            .collect();
        // Both slow lookups have started before the coded GETs go out.
        let deadline = Instant::now() + Duration::from_secs(5);
        while identity_lookups(&h, HASH_S) < 2 {
            assert!(Instant::now() < deadline, "the slow lookups never started");
            tokio::time::sleep(Duration::from_millis(5)).await;
        }
        let t0 = Instant::now();
        for _ in 0..4 {
            let (st, co, _) = get(&c, 2, &pz, "").await;
            assert_eq!((st, co), (200, 2));
        }
        let fast = t0.elapsed();
        assert!(
            fast < Duration::from_millis(SLOW_MS / 2),
            "coded GETs waited {fast:?} behind identity lookups ({SLOW_MS} ms each)"
        );
        for s in slow {
            let (st, co, b) = s.await.unwrap();
            assert_eq!((st, co, b.len()), (200, 0, 1000));
        }
    });
}

#[test]
fn wrong_certificate_hash_is_refused() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    let wrong = "0".repeat(64);
    let r = rt.block_on(connect_with(&h.url, &wrong, &[]));
    assert!(r.is_err(), "the handshake fails on a hash that is not the certificate's");
    assert!(!h.events().iter().any(|e| matches!(e, Ev::Opened { .. })));
}

#[test]
fn connect_checks_origin_path_subprotocol_negotiation() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    let base = h.url.split("/render-stream").next().unwrap().to_string();
    let status = |r: Result<Connection, ConnectingError>| match r {
        Err(ConnectingError::SessionRejectedStatus(s)) => s,
        Ok(_) => 200,
        Err(e) => panic!("unexpected {e}"),
    };
    rt.block_on(async {
        assert_eq!(status(connect_with(&h.url, &h.hash, &[("origin", "https://evil.example")]).await), 403);
        assert_eq!(status(connect_with(&format!("{base}/other?protocol={SP}"), &h.hash, &[]).await), 404);
        assert_eq!(status(connect_with(&format!("{base}/render-stream"), &h.hash, &[]).await), 400);
        // /6's token is an upgrade header: not offered on wt.
        assert_eq!(
            status(connect_with(&format!("{base}/render-stream?protocol=render-stream.6"), &h.hash, &[]).await),
            400
        );
        assert_eq!(
            status(
                connect_with(&h.url, &h.hash, &[("wt-available-protocols", "\"render-stream.7\"")]).await
            ),
            400,
            "negotiation must agree with the query"
        );
        let ok = connect_with(&h.url, &h.hash, &[("wt-available-protocols", "\"render-stream.7\", \"render-stream.13\"")])
            .await;
        assert_eq!(status(ok), 200);
        // No Origin at all is allowed (a non-browser client).
        assert_eq!(status(connect_with(&h.url, &h.hash, &[]).await), 200);
    });
    let ev = h.events();
    assert!(ev.contains(&Ev::Rejected { local: 1, why: GRC_REJECT_ORIGIN, detail: "https://evil.example".into() }));
    assert_eq!(ev.iter().filter(|e| matches!(e, Ev::Opened { .. })).count(), 2);
    assert_eq!(h.info().sessions_refused, 5);
}

#[test]
fn reserved_stream_types_uni_streams_and_datagrams_are_refused() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    let c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    let (mut live_s, mut live_r) = rt.block_on(open_live(&c));
    rt.block_on(async {
        for t in [0x02u8, 0x0f, 0x10, 0x80, 0xff] {
            let (mut s, mut r) = c.open_bi().await.unwrap().await.unwrap();
            s.write_all(&[t, 1, 2, 3]).await.unwrap();
            let mut b = [0u8; 8];
            match r.read(&mut b).await {
                Err(StreamReadError::Reset(code)) => {
                    assert_eq!(code.into_inner(), wt_error_to_h3(1), "unknown-stream-type")
                }
                other => panic!("stream type {t:#x}: expected a reset, got {other:?}"),
            }
        }
        let mut u = c.open_uni().await.unwrap().await.unwrap();
        let _ = u.write_all(&[0x02, 9, 9]).await;
        let _ = c.send_datagram(b"audio?");
        tokio::time::sleep(Duration::from_millis(200)).await;
        // The session continues: the live stream still carries both ways.
        live_s.write_all(&frame(1, b"{\"still\":1}")).await.unwrap();
    });
    h.wait("text after refusals", |_| (h.texts(local) == vec!["{\"still\":1}"]).then_some(()));
    assert!(h.send(local, b"ok".to_vec()));
    h.close(local, 1000, "");
    let (got, _) = rt.block_on(read_messages(&mut live_r));
    assert_eq!(got, vec![(0u8, b"ok".to_vec())]);
    let info = h.info();
    assert_eq!(info.streams_refused, 6);
    assert!(info.datagrams_dropped <= 1, "a datagram is dropped and counted (if it arrived)");
}

#[test]
fn second_live_stream_closes_1008() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    let c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    let _a = rt.block_on(open_live(&c));
    let _b = rt.block_on(open_live(&c));
    assert_eq!(h.wait_closed(local), (1008, "second-live-stream".to_string()));
}

#[test]
fn admission_cap_is_the_host_total() {
    let h = Harness::start(Opts { cap: 1, ..Default::default() });
    let rt = rt();
    let c = rt.block_on(connect(&h));
    let a = h.wait_opened(0);
    match rt.block_on(connect_with(&h.url, &h.hash, &[])) {
        Err(ConnectingError::SessionRejectedStatus(503)) => {}
        Err(e) => panic!("expected 503, got {e}"),
        Ok(_) => panic!("expected 503, got a session"),
    }
    c.close_session(1000, b"");
    h.wait_closed(a);
    let _again = rt.block_on(connect(&h));
    h.wait_opened(1);
}

#[test]
fn send_queue_cap_closes_1008() {
    let h = Harness::start(Opts { extra: vec![("max_queued_bytes", "1000".into())], ..Default::default() });
    let rt = rt();
    let _c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    assert!(h.send(local, vec![0; 900]));
    assert!(!h.send(local, vec![0; 200]), "over the cap");
    assert_eq!(h.wait_closed(local).0, 1008);
    assert_eq!(unsafe { (h.vt.max_queued_bytes)(h.vt.self_, local) }, 0, "unknown once closed");
}

#[test]
#[cfg(feature = "dev-paths")]  // net_fault is a dev-paths switch
fn panic_in_send_is_contained() {
    let h = Harness::start(Opts { extra: vec![("net_fault", "panic-send".into())], ..Default::default() });
    let rt = rt();
    let _c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    assert!(!h.send(local, vec![1, 2, 3]), "the panic is caught; the send fails");
    assert_eq!(h.wait_closed(local), (1011, "carrier-fault".to_string()));
    assert_eq!(h.info().faulted, 1);
    assert_eq!(h.fake.outstanding.load(Ordering::Acquire), 0, "the message was still released");
    // The carrier refuses new sessions now.
    assert!(rt.block_on(connect_with(&h.url, &h.hash, &[])).is_err());
}

#[test]
#[cfg(feature = "dev-paths")]  // net_fault is a dev-paths switch
fn panic_in_a_session_task_is_contained() {
    let h = Harness::start(Opts { extra: vec![("net_fault", "panic-session".into())], ..Default::default() });
    let rt = rt();
    // The session opens, then its task panics: the connect may or may not see it open.
    let _c = rt.block_on(connect_with(&h.url, &h.hash, &[]));
    let local = h.wait_opened(0);
    assert_eq!(h.wait_closed(local), (1011, "carrier-fault".to_string()));
    assert_eq!(h.info().faulted, 1);
}

#[test]
fn stop_closes_releases_and_goes_quiet() {
    let mut h = Harness::start(Opts::default());
    let rt = rt();
    let c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    // Messages the client never reads a live stream for: still released by stop().
    for _ in 0..10 {
        assert!(h.send(local, vec![7; 1000]));
    }
    h.stop();
    assert_eq!(h.wait_closed(local).0, 1001);
    let n = h.events().len();
    let _ = rt.block_on(async { tokio::time::timeout(Duration::from_secs(2), c.closed()).await });
    std::thread::sleep(Duration::from_millis(100));
    assert_eq!(h.events().len(), n, "no callback after stop()");
}

/// The address a LAN client would use: the interface the default route leaves by. A UDP socket
/// "connected" to a documentation address sends nothing and only picks the source address.
fn lan_ipv4() -> Option<std::net::Ipv4Addr> {
    let s = std::net::UdpSocket::bind("0.0.0.0:0").ok()?;
    s.connect("192.0.2.1:9").ok()?;
    match s.local_addr().ok()?.ip() {
        std::net::IpAddr::V4(a) if !a.is_loopback() && !a.is_unspecified() => Some(a),
        _ => None,
    }
}

#[test]
fn lan_listen_needs_expose_lan_and_serves_through_a_lan_address() {
    // with expose=lan, 0.0.0.0 binds, the session works on the
    // loopback address and, when this machine has one, through its LAN address.
    let h = Harness::start(Opts {
        extra: vec![("wt_listen", "0.0.0.0:0".to_string()), ("expose", "lan".to_string())],
        ..Opts::default()
    });
    let info = h.info();
    assert_eq!(cstr(&info.address), "0.0.0.0");
    assert_eq!(cstr(&info.tls), "self-signed", "wt is always encrypted, on the LAN too");
    let rt = rt();
    let mut urls = vec![h.url.clone()];
    match lan_ipv4() {
        Some(ip) => urls.push(format!("https://{ip}:{}/render-stream?protocol={SP}", info.port)),
        None => eprintln!("no non-loopback IPv4 address: the LAN-address connection is skipped"),
    }
    let mut keep = Vec::new();
    for (i, url) in urls.iter().enumerate() {
        let c = rt.block_on(async {
            let c = connect_with(url, &h.hash, &[("origin", "http://127.0.0.1:5173")]).await.expect(url);
            let _ = open_live(&c).await;
            c
        });
        h.wait_opened(i);
        keep.push(c);
    }
}

#[test]
fn self_signed_certificate_is_pinnable_and_written() {
    let h = Harness::start(Opts::default());
    let info = h.info();
    assert_eq!(cstr(&info.tls), "self-signed");
    assert_eq!(cstr(&info.address), "127.0.0.1");
    assert!(info.port > 0);
    assert_eq!(h.hash.len(), 64);
    assert!(h.fake.logs.lock().unwrap().iter().any(|l| l.contains(&h.hash)));
}

/// A leaf for localhost / 127.0.0.1 (valid 10 days, so a hash pin accepts it) signed by an
/// intermediate signed by a root: (leaf + intermediate PEM, leaf key PEM).
fn pem_chain() -> (String, String) {
    use rcgen::{BasicConstraints, CertificateParams, DnType, IsCa, Issuer, KeyPair, PKCS_ECDSA_P256_SHA256};
    fn pem(label: &str, der: &[u8]) -> String {
        const A: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        let mut b = String::new();
        for c in der.chunks(3) {
            let n = (u32::from(c[0]) << 16) | (u32::from(*c.get(1).unwrap_or(&0)) << 8) | u32::from(*c.get(2).unwrap_or(&0));
            for i in 0..4 {
                b.push(if i <= c.len() { A[((n >> (18 - 6 * i)) & 63) as usize] as char } else { '=' });
            }
        }
        let mut out = format!("-----BEGIN {label}-----\n");
        for line in b.as_bytes().chunks(64) {
            out.push_str(std::str::from_utf8(line).unwrap());
            out.push('\n');
        }
        out + &format!("-----END {label}-----\n")
    }
    let ca = |cn: &str| {
        let mut p = CertificateParams::new(Vec::<String>::new()).unwrap();
        p.distinguished_name.push(DnType::CommonName, cn);
        p.is_ca = IsCa::Ca(BasicConstraints::Unconstrained);
        p
    };
    let root_key = KeyPair::generate_for(&PKCS_ECDSA_P256_SHA256).unwrap();
    let root_params = ca("render-stream test root");
    root_params.self_signed(&root_key).unwrap();
    let root = Issuer::new(root_params, root_key);
    let mid_key = KeyPair::generate_for(&PKCS_ECDSA_P256_SHA256).unwrap();
    let mid_params = ca("render-stream test intermediate");
    let mid = mid_params.signed_by(&mid_key, &root).unwrap();
    let mid_issuer = Issuer::new(mid_params, mid_key);
    let leaf_key = KeyPair::generate_for(&PKCS_ECDSA_P256_SHA256).unwrap();
    let mut leaf_params = CertificateParams::new(vec!["localhost".to_string(), "127.0.0.1".to_string()]).unwrap();
    let now = time::OffsetDateTime::now_utc();
    leaf_params.not_before = now - time::Duration::hours(1);
    leaf_params.not_after = now + time::Duration::days(10);
    let leaf = leaf_params.signed_by(&leaf_key, &mid_issuer).unwrap();
    (pem("CERTIFICATE", leaf.der()) + &pem("CERTIFICATE", mid.der()), pem("PRIVATE KEY", &leaf_key.serialize_der()))
}

#[test]
fn consumer_pem_chain_serves_and_needs_no_config_after_start() {
    let (chain, key) = pem_chain();
    let mut h = Harness::start(Opts {
        extra: vec![("wt_cert", "tls".to_string()), ("tls_cert_pem", chain), ("tls_key_pem", key)],
        ..Opts::default()
    });
    assert_eq!(cstr(&h.info().tls), "consumer");
    // As the capture's CarrierSet does once start() returns: the start-only keys are zeroed in
    // place, so a pointer the carrier kept would read "".
    for k in ["tls_cert_pem", "tls_key_pem"] {
        let v = h.fake.config.get_mut(k).unwrap();
        let p = v.as_ptr() as *mut u8;
        for i in 0..v.as_bytes().len() {
            unsafe { std::ptr::write_volatile(p.add(i), 0) };
        }
    }
    for k in ["tls_cert_pem", "tls_key_pem"] {
        let key = CString::new(k).unwrap();
        let got = unsafe { CStr::from_ptr(h_config(&*h.fake as *const Fake as *mut c_void, key.as_ptr())) };
        assert!(got.to_bytes().is_empty(), "{k} reads empty after start");
    }
    // The session still completes its handshake against the leaf of the PEM chain.
    let rt = rt();
    let c = rt.block_on(async {
        let c = connect(&h).await;
        let _ = open_live(&c).await;
        c
    });
    h.wait_opened(0);
    drop(c);
}

#[test]
fn start_refusals_are_typed() {
    for (extra, want) in [
        (vec![("wt_listen", "nonsense".to_string())], "wt-listen-invalid"),
        (vec![("wt_cert", "tls".to_string())], "tls-config-invalid"),
        // CAR2 (D10): a non-loopback listen needs expose=lan, whatever its spelling.
        (vec![("wt_listen", "0.0.0.0:0".to_string())], "non-loopback"),
        (vec![("wt_listen", "[::]:0".to_string())], "non-loopback"),
        (vec![("wt_listen", "192.168.1.5:9".to_string()), ("expose", "loopback".to_string())], "non-loopback"),
        (vec![("wt_listen", "0.0.0.0:0".to_string()), ("expose", "wan".to_string())], "expose-invalid"),
        (vec![("hello_token_subprotocols", "".to_string())], "carrier-config-invalid"),
        (vec![("wt_congestion", "reno".to_string())], "carrier-config-invalid: GRC_LIVE_WT_CONGESTION=reno"),
        (vec![("wt_congestion", "BBR".to_string())], "carrier-config-invalid: GRC_LIVE_WT_CONGESTION=BBR"),
    ] {
        let fake = Box::new(Fake {
            config: {
                let mut m = HashMap::new();
                m.insert("wt_listen".to_string(), CString::new("127.0.0.1:0").unwrap());
                m.insert("subprotocols".to_string(), CString::new(SP).unwrap());
                m.insert("hello_token_subprotocols".to_string(), CString::new(SP).unwrap());
                for (k, v) in &extra {
                    m.insert(k.to_string(), CString::new(v.as_str()).unwrap());
                }
                m
            },
            token: String::new(),
            origins: vec![],
            cap: 1,
            track_cap: 1,
            track_slots: Mutex::new(HashSet::new()),
            admits: Mutex::new(vec![]),
            resources: HashMap::new(),
            zstd: HashMap::new(),
            lookups: Mutex::new(vec![]),
            events: Mutex::new(vec![]),
            slots: Mutex::new(HashSet::new()),
            outstanding: AtomicI64::new(0),
            logs: Mutex::new(vec![]),
            clock_us: std::sync::atomic::AtomicU64::new(1000),
        });
        let host = GrcCarrierHostV1 {
            abi_version: GRC_CARRIER_ABI_VERSION,
            size: std::mem::size_of::<GrcCarrierHostV1>() as u32,
            host: &*fake as *const Fake as *mut c_void,
            config: h_config,
            admit: h_admit,
            opened: h_opened,
            text: h_text,
            closed: h_closed,
            rejected: h_rejected,
            resource_served: h_served,
            token_ok: h_token_ok,
            origin_ok: h_origin_ok,
            lookup: h_lookup,
            release: h_release,
            log: h_log,
            admit_subprotocol: Some(h_admit_subprotocol),
            lookup_coded: Some(h_lookup_coded),
            now_us: Some(h_now_us),
        };
        let module = unsafe { &*render_stream_net::grc_net_module_v1() };
        let mut vt = std::mem::MaybeUninit::<GrcCarrierV1>::zeroed();
        let mut err = [0 as c_char; 256];
        unsafe { (module.wt_create)(vt.as_mut_ptr(), err.as_mut_ptr(), err.len()) };
        let vt = unsafe { vt.assume_init() };
        assert_eq!(unsafe { (vt.start)(vt.self_, &host, err.as_mut_ptr(), err.len()) }, 0);
        let e = cstr(&err);
        assert!(e.starts_with(want), "{want}: got {e}");
        unsafe { (vt.destroy)(vt.self_) };
    }
}

/// One uplink batch (Q4.3a): a client unidirectional stream `0x10, u32le batch, messages`, FIN.
async fn uplink(c: &Connection, batch: u32, texts: &[&str]) {
    let mut s = c.open_uni().await.unwrap().await.unwrap();
    let mut b = vec![0x10];
    b.extend_from_slice(&batch.to_le_bytes());
    for t in texts {
        b.extend_from_slice(&frame(1, t.as_bytes()));
    }
    s.write_all(&b).await.unwrap();
    s.finish().await.unwrap();
}

struct LoopOpts {
    /// Client-to-host acks on uplink batches (Q4.3a) instead of the live stream.
    uplink: bool,
    /// After this many messages the client's live stream stops sending, its writes still
    /// "succeeding": what Chrome on Android does to a WebTransport stream (CAR10).
    wedge_after: Option<u32>,
    impair: Option<impair::Profile>,
    total: u32,
    /// Messages the host may have unacknowledged.
    window: u32,
    /// The host's `wt_congestion` (None: unset).
    congestion: Option<&'static str>,
}

/// The hub's credit loop: the host sends a ~2.4 KB binary message whenever fewer than `window`
/// (the hub's credit window: 2) are unacknowledged; the client checks it is the next one, whole, and answers each with three ~110-byte text acks
/// (received, applied, submitted), as the browser client does. Returns Ok(seconds) when every
/// message was acknowledged, Err(diagnosis) when no ack arrived for 5 s while one was owed.
fn credit_loop(o: LoopOpts) -> Result<f64, String> {
    let mut extra = Vec::new();
    if let Some(c) = o.congestion {
        extra.push(("wt_congestion", c.to_string()));
        extra.push(("debug_stats_ms", "10".to_string()));
    }
    let h = Harness::start(Opts { extra, ..Opts::default() });
    let rt = rt();
    let counts = Arc::new(impair::Counts::default());
    let damaged = Arc::new(Mutex::new(None::<String>));
    let port = h.info().port as u16;
    let client_sent = Arc::new(std::sync::atomic::AtomicU64::new(0));
    let client_got = Arc::new(std::sync::atomic::AtomicU64::new(0));
    let (cs, cg, hash, c2, prof) = (client_sent.clone(), client_got.clone(), h.hash.clone(), counts.clone(), o.impair);
    let (use_uplink, wedge_after, bad) = (o.uplink, o.wedge_after, damaged.clone());
    let client = rt.spawn(async move {
        let target = match prof {
            Some(p) => impair::start(format!("127.0.0.1:{port}").parse().unwrap(), p, c2).await.port(),
            None => port,
        };
        let url = format!("https://127.0.0.1:{target}/render-stream?protocol={SP}");
        let c = connect_with(&url, &hash, &[("origin", "http://127.0.0.1:5173")]).await.expect("connect");
        let (mut s, mut r) = open_live(&c).await;
        s.write_all(&frame(1, b"{\"type\":\"hello\"}")).await.unwrap();
        cs.fetch_add(1, Ordering::AcqRel);
        let mut buf = Vec::new();
        let mut chunk = vec![0u8; 65536];
        let mut batch = 0u32;
        let mut got = 0u32;
        loop {
            match r.read(&mut chunk).await {
                Ok(Some(n)) => buf.extend_from_slice(&chunk[..n]),
                _ => return c,
            }
            let mut at = 0;
            while buf.len() - at >= 5 {
                let len = u32::from_le_bytes(buf[at + 1..at + 5].try_into().unwrap()) as usize;
                if buf.len() - at < 5 + len {
                    break;
                }
                let seq = u32::from_le_bytes(buf[at + 5..at + 9].try_into().unwrap());
                if seq != got || buf[at + 9..at + 5 + len] != body(2400, (seq % 251) as u8)[4..] {
                    bad.lock().unwrap().get_or_insert(format!("message {got} arrived as seq {seq}, {len} bytes"));
                }
                at += 5 + len;
                got += 1;
                cg.fetch_add(1, Ordering::AcqRel);
                let acks: Vec<String> = ["received", "applied", "submitted"]
                    .iter()
                    .map(|stage| {
                        format!(
                            "{{\"type\":\"ack\",\"stream_id\":\"0123456789abcdef0123456789abcdef\",\"seq\":{seq},\"stage\":\"{stage}\",\"t_us\":{}}}",
                            u64::from(seq) * 16_666 + 1_000_000_000
                        )
                    })
                    .collect();
                if use_uplink {
                    let refs: Vec<&str> = acks.iter().map(String::as_str).collect();
                    uplink(&c, batch, &refs).await;
                    batch += 1;
                } else if wedge_after.is_none_or(|w| got <= w) {
                    for a in &acks {
                        s.write_all(&frame(1, a.as_bytes())).await.unwrap();
                    }
                }
                cs.fetch_add(3, Ordering::AcqRel);
            }
            buf.drain(..at);
        }
    });
    let local = h.wait_opened(0);
    let texts = |h: &Harness| {
        h.fake.events.lock().unwrap().iter().filter(|e| matches!(e, Ev::Text { local: l, .. } if *l == local)).count() as u64
    };
    let total = o.total;
    let mut sent = 0u32;
    let mut last_progress = (Instant::now(), 0u64);
    let started = Instant::now();
    let result = loop {
        let got = texts(&h);
        // hello + 3 per message; credit returns with each message's first ack.
        let credited = if got == 0 { 0 } else { (got - 1).div_ceil(3) } as u32;
        if sent >= total && got == 1 + 3 * u64::from(total) {
            break Ok(started.elapsed().as_secs_f64());
        }
        while sent < total && sent - credited.min(sent) < o.window {
            let mut m = body(2400, (sent % 251) as u8);
            m[..4].copy_from_slice(&sent.to_le_bytes());
            assert!(h.send(local, m));
            sent += 1;
        }
        if got != last_progress.1 {
            last_progress = (Instant::now(), got);
        }
        if last_progress.0.elapsed() >= Duration::from_secs(5) {
            break Err(format!(
                "credit loop stalled: host sent {sent} of {total}, host got {got} texts, client wrote {} texts and \
                 read {} messages; proxy forwarded {} dropped {} ({:?}, {:.1} s in)",
                client_sent.load(Ordering::Acquire),
                client_got.load(Ordering::Acquire),
                counts.forwarded.load(Ordering::Relaxed),
                counts.dropped.load(Ordering::Relaxed),
                o.impair,
                started.elapsed().as_secs_f64()
            ));
        }
        std::thread::sleep(Duration::from_millis(1));
    };
    #[cfg(feature = "dev-paths")]
    if let Some(c) = o.congestion {
        let stats = h.wait_stats();
        assert!(stats.ends_with(&format!(" congestion={c}")), "{stats}");
    }
    h.close(local, 1000, "done");
    h.wait_closed(local);
    client.abort();
    if let Some(e) = damaged.lock().unwrap().take() {
        return Err(e);
    }
    result
}

/// The live stream alone (old clients) and uplink batches both survive loss and reordering.
#[test]
fn credit_loop_survives_loss_and_reordering() {
    let total = env_u64("RS_NET_IMPAIR_MESSAGES", 600) as u32;
    for uplink in [false, true] {
        let impair = Some(wifi_profile());
        let s = credit_loop(LoopOpts { uplink, wedge_after: None, impair, total, window: 2, congestion: None })
            .unwrap_or_else(|e| panic!("uplink={uplink}: {e}"));
        eprintln!("credit loop uplink={uplink}: {total} messages in {s:.1} s over the impaired path");
    }
}

/// CAR10's defect, modelled: once the client's live stream stops sending (Chrome on Android
/// wedges a WebTransport stream; its writes keep resolving), acks on that stream never arrive
/// and the credit loop stalls with the host owed its last acks. This is the sabotage half: it
/// proves the loop detects the stall.
#[test]
fn credit_loop_on_a_wedged_live_stream_stalls() {
    let o = LoopOpts { uplink: false, wedge_after: Some(40), impair: None, total: 200, window: 2, congestion: None };
    let e = credit_loop(o)
        .expect_err("acks on a wedged live stream must stall the credit loop");
    assert!(e.contains("host sent 42 of 200"), "{e}");
}

/// The fix: acks on uplink batches reach the host whatever the live stream's send side does.
#[test]
fn credit_loop_with_uplink_batches_ignores_a_wedged_live_stream() {
    let impair = Some(wifi_profile());
    credit_loop(LoopOpts { uplink: true, wedge_after: Some(40), impair, total: 300, window: 2, congestion: None })
        .unwrap();
}

/// BBR over a path that loses 2 % of datagrams: every message arrives, once and in order. The
/// second window holds more than BBR's initial congestion window (200 datagrams), so the
/// controller and not the credit limits what is in flight.
#[test]
fn bbr_delivers_every_message_in_order_over_a_lossy_path() {
    let lossy = impair::Profile { loss_pm: 20, ..wifi_profile() };
    for window in [2, 256] {
        let o = LoopOpts {
            uplink: false,
            wedge_after: None,
            impair: Some(lossy),
            total: 600,
            window,
            congestion: Some("bbr"),
        };
        let s = credit_loop(o).unwrap_or_else(|e| panic!("window={window}: {e}"));
        eprintln!("credit loop bbr window={window}: 600 messages in {s:.1} s at 2 % loss");
    }
}

/// The controller of an accepted connection, as quinn reports it (the stats line reads
/// Connection::congestion_state): unset, empty and `cubic` run CUBIC, `bbr` runs BBR.
#[cfg(feature = "dev-paths")] // the stats line is a dev-paths diagnostic
#[test]
fn accepted_connections_run_the_chosen_congestion_controller() {
    let rt = rt();
    for (asked, runs) in [(None, "cubic"), (Some(""), "cubic"), (Some("cubic"), "cubic"), (Some("bbr"), "bbr")] {
        let mut extra = vec![("debug_stats_ms", "10".to_string())];
        if let Some(v) = asked {
            extra.push(("wt_congestion", v.to_string()));
        }
        let h = Harness::start(Opts { extra, ..Opts::default() });
        let _c = rt.block_on(connect(&h));
        h.wait_opened(0);
        let stats = h.wait_stats();
        assert!(stats.ends_with(&format!(" congestion={runs}")), "asked {asked:?}: {stats}");
    }
}

/// Q4.3a: uplink batches wait for the live stream's first text (the hello), are delivered in
/// batch order whatever order they arrive in, and a batch sent twice is delivered once. A batch
/// reset before its FIN is dropped; its re-send is delivered.
#[test]
fn uplink_batches_follow_the_hello_in_order_exactly_once() {
    let h = Harness::start(Opts::default());
    let rt = rt();
    let c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    let (mut live, _r) = rt.block_on(open_live(&c));
    rt.block_on(async {
        uplink(&c, 1, &["b1"]).await;
        uplink(&c, 0, &["b0a", "b0b"]).await;
        tokio::time::sleep(Duration::from_millis(150)).await;
    });
    assert!(h.texts(local).is_empty(), "no batch before the hello: {:?}", h.texts(local));
    rt.block_on(async {
        live.write_all(&frame(1, b"hello")).await.unwrap();
        uplink(&c, 0, &["b0a", "b0b"]).await; // a re-send after all
        // A batch reset before its FIN is dropped...
        let mut s = c.open_uni().await.unwrap().await.unwrap();
        let mut b = vec![0x10];
        b.extend_from_slice(&2u32.to_le_bytes());
        b.extend_from_slice(&frame(1, b"b2"));
        s.write_all(&b[..b.len() - 1]).await.unwrap();
        s.reset(wtransport::VarInt::from_u32(0)).unwrap();
        tokio::time::sleep(Duration::from_millis(100)).await;
        // ...and its re-send delivered.
        uplink(&c, 2, &["b2"]).await;
    });
    h.wait("all texts", |_| (h.texts(local).len() >= 5).then_some(()));
    std::thread::sleep(Duration::from_millis(100));
    assert_eq!(h.texts(local), vec!["hello", "b0a", "b0b", "b1", "b2"]);
    assert_eq!(h.info().streams_refused, 0, "uplink streams are not refused");
}

/// Q4.3a's limits are the live stream's: a binary message closes 1003, a FIN inside a message
/// 1002, a batch over 64 KiB 1009.
#[test]
fn uplink_violations_close_like_the_live_stream() {
    for (what, bytes, want) in [
        ("binary", { let mut b = vec![0x10, 0, 0, 0, 0]; b.extend_from_slice(&frame(0, b"x")); b }, 1003u16),
        ("truncated", { let mut b = vec![0x10, 0, 0, 0, 0]; b.extend_from_slice(&frame(1, b"abc")[..6]); b }, 1002),
        ("too large", {
            let mut b = vec![0x10, 0, 0, 0, 0];
            while b.len() < 70 * 1024 {
                b.extend_from_slice(&frame(1, &[b'a'; 4000]));
            }
            b
        }, 1009),
    ] {
        let h = Harness::start(Opts::default());
        let rt = rt();
        let c = rt.block_on(connect(&h));
        let local = h.wait_opened(0);
        let (mut live, _r) = rt.block_on(open_live(&c));
        rt.block_on(async {
            live.write_all(&frame(1, b"hello")).await.unwrap();
            let mut s = c.open_uni().await.unwrap().await.unwrap();
            let _ = s.write_all(&bytes).await;
            let _ = s.finish().await;
        });
        let (code, _) = h.wait_closed(local);
        assert_eq!(code, want, "{what}");
    }
}

// ------------------------------------------------------------------------------ TRK3: tracks

const TRACK_SP: &str = "render-stream-track.1";

fn track_opts() -> Opts {
    Opts { extra: vec![("track_subprotocols", TRACK_SP.into())], ..Default::default() }
}

fn track_url(h: &Harness) -> String {
    h.url.replace(SP, TRACK_SP)
}

async fn connect_track(h: &Harness) -> Result<Connection, ConnectingError> {
    connect_with(&track_url(h), &h.hash, &[("origin", "http://127.0.0.1:5173")]).await
}

fn status_of(r: Result<Connection, ConnectingError>) -> u16 {
    match r {
        Err(ConnectingError::SessionRejectedStatus(s)) => s,
        Ok(_) => 200,
        Err(e) => panic!("unexpected {e}"),
    }
}

/// The module advertises the tracks capability (grc_net_module.h GRC_NET_FEATURE_TRACKS) at
/// offset 40, inside its reported size.
#[test]
fn module_table_advertises_the_tracks_feature() {
    let module = unsafe { &*render_stream_net::grc_net_module_v1() };
    assert_eq!(module.size as usize, std::mem::size_of::<GrcNetModuleV1>());
    assert_eq!(module.size, 48);
    assert_eq!(module.features & GRC_NET_FEATURE_TRACKS, GRC_NET_FEATURE_TRACKS);
}

/// A track CONNECT is admitted from the track pool by admit_subprotocol, opens with the track
/// subprotocol, and carries texts both ways (live stream and uplink batches) exactly as a view
/// session does; a view session beside it still uses admit(); a resource stream is refused on the
/// track and served on the view.
#[test]
fn track_session_is_admitted_by_subprotocol_and_carries_payloads() {
    let h = Harness::start(track_opts());
    let rt = rt();
    let t = rt.block_on(connect_track(&h)).expect("track connect");
    let local = h.wait_opened(0);
    assert!(matches!(&h.events()[0], Ev::Opened { sp, .. } if sp == TRACK_SP));
    assert_eq!(h.fake.admits.lock().unwrap().clone(), vec![(local, Some(TRACK_SP.to_string()))]);
    assert_eq!(h.fake.track_slots.lock().unwrap().len(), 1, "a track slot");
    assert!(h.fake.slots.lock().unwrap().is_empty(), "no view slot");

    let (mut live, mut r) = rt.block_on(open_live(&t));
    rt.block_on(async {
        live.write_all(&frame(1, br#"{"type":"hello"}"#)).await.unwrap();
        uplink(&t, 0, &["p0", "p1"]).await;
        uplink(&t, 1, &["p2"]).await;
        // Resource streams do not exist on a track session.
        let (mut s, mut rr) = t.open_bi().await.unwrap().await.unwrap();
        let path = format!("/resources/sha256/{HASH_B}");
        let mut req = vec![0x01, 0];
        req.extend_from_slice(&(path.len() as u16).to_le_bytes());
        req.extend_from_slice(path.as_bytes());
        req.push(0);
        s.write_all(&req).await.unwrap();
        let mut b = [0u8; 8];
        match rr.read(&mut b).await {
            Err(StreamReadError::Reset(code)) => assert_eq!(code.into_inner(), wt_error_to_h3(1), "unknown-stream-type"),
            other => panic!("expected a reset, got {other:?}"),
        }
    });
    h.wait("track texts", |_| (h.texts(local).len() == 4).then_some(()));
    assert_eq!(h.texts(local), vec![r#"{"type":"hello"}"#, "p0", "p1", "p2"]);
    assert_eq!(h.info().streams_refused, 1);

    // Host to client: texts keep their order and the close does not cut the last one.
    assert!(h.send_text(local, r#"{"type":"track-ready"}"#));
    assert!(h.send_text(local, "payload"));
    h.close(local, 1000, "done");
    let (got, err) = rt.block_on(read_messages(&mut r));
    assert_eq!(err, None);
    assert_eq!(got, vec![(1u8, br#"{"type":"track-ready"}"#.to_vec()), (1u8, b"payload".to_vec())]);
    assert_eq!(rt.block_on(close_code(&t)), Some((1000, "done".to_string())));
    assert_eq!(h.wait_closed(local), (1000, "done".to_string()));
    assert!(h.fake.track_slots.lock().unwrap().is_empty(), "the slot came back");

    // A view session on the same host: admit(), and its resources are served.
    let v = rt.block_on(connect(&h));
    let view = h.wait_opened(1);
    assert_eq!(h.fake.admits.lock().unwrap().last().cloned(), Some((view, None)), "a view uses admit()");
    let (st, _, body_) = rt.block_on(get(&v, 0, &format!("/resources/sha256/{HASH_B}"), ""));
    assert_eq!((st, body_.len()), (200, 10));
    assert_eq!(h.info().streams_refused, 1, "unchanged by the view's GET");
}

/// A track text that is not UTF-8 closes the session 1007 like a view's (parse_client_frames).
#[test]
fn track_inbound_limits_close_like_a_view() {
    let h = Harness::start(track_opts());
    let rt = rt();
    let cases: [(Vec<u8>, u16); 3] = [(frame(1, &[0xff, 0xfe]), 1007), (frame(0, b"bin"), 1003), (frame(1, &vec![b'a'; 4097]), 1009)];
    for (i, (bytes, code)) in cases.iter().enumerate() {
        let c = rt.block_on(connect_track(&h)).unwrap();
        let local = h.wait_opened(i);
        let (mut s, _r) = rt.block_on(open_live(&c));
        rt.block_on(s.write_all(bytes)).unwrap();
        assert_eq!(h.wait_closed(local).0, *code, "case {i}");
    }
}

/// The track pool is separate from the view pool: a full view pool leaves a track admissible and
/// a full track pool answers 503 with a capacity rejection, as a full view pool does.
#[test]
fn track_pool_is_separate_and_full_means_503() {
    let h = Harness::start(Opts { cap: 1, track_cap: 1, ..track_opts() });
    let rt = rt();
    let _v = rt.block_on(connect(&h));
    h.wait_opened(0);
    assert_eq!(status_of(rt.block_on(connect_with(&h.url, &h.hash, &[]))), 503, "the view pool is full");
    let t = rt.block_on(connect_track(&h)).expect("a track fits beside a full view pool");
    let local = h.wait_opened(1);
    let refused = status_of(rt.block_on(connect_track(&h)));
    assert_eq!(refused, 503, "the track pool is full");
    let ev = h.events();
    assert!(
        ev.iter().any(|e| matches!(e, Ev::Rejected { why, .. } if *why == GRC_REJECT_CAPACITY)),
        "a capacity rejection reached the host: {ev:?}"
    );
    t.close_session(1000, b"");
    h.wait_closed(local);
    let _again = rt.block_on(connect_track(&h)).expect("the slot came back");
    h.wait_opened(2);
}

/// Refusal shapes match ws: with tracks off (no `track_subprotocols`) the track name is as
/// unknown as any other (400, no admission call, nothing rejected to the host); with them on, a
/// WT-Available-Protocols list that omits the name is 400, and a name in neither list is 400.
#[test]
fn track_refusals_match_the_view_shapes() {
    let off = Harness::start(Opts::default());
    let rt = rt();
    assert_eq!(status_of(rt.block_on(connect_track(&off))), 400, "tracks off: the unknown-subprotocol shape");
    assert!(off.fake.admits.lock().unwrap().is_empty(), "no admission was asked for");
    assert!(!off.events().iter().any(|e| matches!(e, Ev::Opened { .. } | Ev::Rejected { .. })));
    assert_eq!(off.info().sessions_refused, 1);
    drop(off);

    let on = Harness::start(track_opts());
    let base = on.url.split("/render-stream").next().unwrap().to_string();
    rt.block_on(async {
        assert_eq!(
            status_of(connect_with(&track_url(&on), &on.hash, &[("wt-available-protocols", "\"render-stream.13\"")]).await),
            400,
            "negotiation must agree with the query"
        );
        assert_eq!(
            status_of(
                connect_with(&format!("{base}/render-stream?protocol=render-stream-track.2"), &on.hash, &[]).await
            ),
            400
        );
        assert_eq!(
            status_of(connect_with(&track_url(&on), &on.hash, &[("origin", "https://evil.example")]).await),
            403,
            "the Origin check applies to tracks"
        );
        assert_eq!(status_of(connect_with(&format!("{base}/other?protocol={TRACK_SP}"), &on.hash, &[]).await), 404);
        let ok = connect_with(&track_url(&on), &on.hash, &[("wt-available-protocols", "\"render-stream-track.1\"")]).await;
        assert_eq!(status_of(ok), 200);
    });
    assert!(on.events().iter().filter(|e| matches!(e, Ev::Opened { .. })).count() == 1);
}

/// A track subprotocol that is also a view subprotocol stays a view (the view list wins), so
/// admission is the view pool's admit().
#[test]
fn a_name_in_both_lists_is_a_view() {
    let h = Harness::start(Opts { extra: vec![("track_subprotocols", format!("{SP},{TRACK_SP}"))], ..Default::default() });
    let rt = rt();
    let _c = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    assert_eq!(h.fake.admits.lock().unwrap().clone(), vec![(local, None)]);
    let _t = rt.block_on(connect_track(&h)).unwrap();
    let t = h.wait_opened(1);
    assert_eq!(h.fake.admits.lock().unwrap()[1], (t, Some(TRACK_SP.to_string())));
}

/// A host struct older than TRK1 (size 112, no admit_subprotocol) still starts and serves views
/// byte-for-byte as before; it is never offered a track subprotocol, whatever its config says.
#[test]
fn an_old_layout_host_leaves_tracks_off() {
    let h = Harness::start(Opts { host_size: Some(112), ..track_opts() });
    let rt = rt();
    assert_eq!(status_of(rt.block_on(connect_track(&h))), 400);
    assert!(h.fake.admits.lock().unwrap().is_empty());
    let _v = rt.block_on(connect(&h));
    let local = h.wait_opened(0);
    assert_eq!(h.fake.admits.lock().unwrap().clone(), vec![(local, None)]);
}

/// The host struct's `size` must cover at least the CAR1 base (112 bytes).
#[test]
fn a_host_struct_shorter_than_the_base_is_refused() {
    let mut config: HashMap<String, CString> = HashMap::new();
    for (k, v) in [("wt_listen", "127.0.0.1:0"), ("subprotocols", SP), ("hello_token_subprotocols", SP)] {
        config.insert(k.to_string(), CString::new(v).unwrap());
    }
    let fake = Box::new(Fake {
        config,
        token: String::new(),
        origins: vec![],
        cap: 1,
        track_cap: 1,
        track_slots: Mutex::new(HashSet::new()),
        admits: Mutex::new(vec![]),
        resources: HashMap::new(),
        zstd: HashMap::new(),
        lookups: Mutex::new(vec![]),
        events: Mutex::new(vec![]),
        slots: Mutex::new(HashSet::new()),
        outstanding: AtomicI64::new(0),
        logs: Mutex::new(vec![]),
        clock_us: std::sync::atomic::AtomicU64::new(1000),
    });
    let host = GrcCarrierHostV1 {
        abi_version: GRC_CARRIER_ABI_VERSION,
        size: 111,
        host: &*fake as *const Fake as *mut c_void,
        config: h_config,
        admit: h_admit,
        opened: h_opened,
        text: h_text,
        closed: h_closed,
        rejected: h_rejected,
        resource_served: h_served,
        token_ok: h_token_ok,
        origin_ok: h_origin_ok,
        lookup: h_lookup,
        release: h_release,
        log: h_log,
        admit_subprotocol: None,
        lookup_coded: None,
            now_us: Some(h_now_us),
    };
    let module = unsafe { &*render_stream_net::grc_net_module_v1() };
    let mut vt = std::mem::MaybeUninit::<GrcCarrierV1>::zeroed();
    let mut err = [0 as c_char; 256];
    unsafe { (module.wt_create)(vt.as_mut_ptr(), err.as_mut_ptr(), err.len()) };
    let vt = unsafe { vt.assume_init() };
    assert_eq!(unsafe { (vt.start)(vt.self_, &host, err.as_mut_ptr(), err.len()) }, 0);
    assert!(cstr(&err).starts_with("net-module-abi"), "{}", cstr(&err));
    unsafe { (vt.destroy)(vt.self_) };
}

// ------------------------------------------------------------------------------ audio carriage

const AUDIO_SP: &str = "render-stream-audio.1";
const KEY_A: &str = "0123456789abcdef0123456789abcdef";
const KEY_B: &str = "fedcba9876543210fedcba9876543210";

fn audio_opts() -> Opts {
    Opts { extra: vec![("track_subprotocols", AUDIO_SP.into())], ..Default::default() }
}

async fn connect_audio(h: &Harness) -> Result<Connection, ConnectingError> {
    connect_with(&h.url.replace(SP, AUDIO_SP), &h.hash, &[("origin", "http://127.0.0.1:5173")]).await
}

async fn connect_audio_one_take(h: &Harness) -> Connection {
    let mut config = test_client_config(&h.hash).build();
    let mut transport = wtransport::quinn::TransportConfig::default();
    // One HTTP/3 control stream and one media stream: an abandoned take must return credit.
    transport.max_concurrent_uni_streams(wtransport::quinn::VarInt::from_u32(2));
    config.quic_config_mut().transport_config(Arc::new(transport));
    Endpoint::client(config).unwrap().connect(h.url.replace(SP, AUDIO_SP)).await.unwrap()
}

impl Harness {
    fn media(&self, local: u32, cls: u8, group: u32, flags: u32, bytes: Vec<u8>) -> bool {
        self.media_deadline(local, cls, group, flags, 0, bytes)
    }
    fn media_deadline(&self, local: u32, cls: u8, group: u32, flags: u32, deadline: u64, bytes: Vec<u8>) -> bool {
        let b = self.buf(bytes);
        unsafe { (self.vt.send_media.expect("media ABI tail"))(self.vt.self_, local, cls, group, flags, deadline, b) == 1 }
    }

    fn take_start(&self, local: u32, stream: u32, key: &str) -> String {
        let text = format!(r#"{{"type":"take-start","key_id":"{key}","stream":{stream},"frames":2}}"#);
        assert!(self.media(local, MEDIA_CONTROL, 0, MEDIA_TEXT, text.as_bytes().to_vec()));
        text
    }

    fn take_unavailable(&self, local: u32, key: &str) {
        let text = format!(r#"{{"type":"take-unavailable","key_id":"{key}","reason":"link-down"}}"#);
        assert!(self.media(local, MEDIA_CONTROL, 0, MEDIA_TEXT, text.into_bytes()));
    }

    fn media_on_thread(&self, local: u32, group: u32, bytes: Vec<u8>) -> bool {
        let buf = self.buf(bytes);
        let (data, len, owner) = (buf.data as usize, buf.len, buf.owner as usize);
        let send = self.vt.send_media.unwrap();
        let self_ = self.vt.self_ as usize;
        std::thread::spawn(move || unsafe {
            let buf = GrcBuf { data: data as *const u8, len, owner: owner as *mut c_void };
            send(self_ as *mut c_void, local, MEDIA_TAKE, group, 0, 0, buf) == 1
        }).join().unwrap()
    }
}

fn take_block(stream: u32, block: u32, flags: u8) -> Vec<u8> {
    let mut b = vec![0u8; 52];
    b[..8].copy_from_slice(&[0x47, 0x41, 1, 1, flags, 0, 0, 2]);
    b[8..12].copy_from_slice(&stream.to_le_bytes());
    b[12..16].copy_from_slice(&block.to_le_bytes());
    b[16..20].copy_from_slice(&48000u32.to_le_bytes());
    b[20..22].copy_from_slice(&1u16.to_le_bytes());
    b[48..].copy_from_slice(&block.to_le_bytes());
    b
}

async fn take_header(c: &Connection) -> (String, RecvStream) {
    let mut r = tokio::time::timeout(Duration::from_secs(5), c.accept_uni()).await.expect("take stream").unwrap();
    let mut head = [0u8; 17];
    r.read_exact(&mut head).await.unwrap();
    assert_eq!(head[0], 0x02);
    (head[1..].iter().map(|b| format!("{b:02x}")).collect(), r)
}

async fn read_block(r: &mut RecvStream) -> Vec<u8> {
    tokio::time::timeout(Duration::from_secs(5), async {
        let mut len = [0u8; 4];
        r.read_exact(&mut len).await.unwrap();
        let mut b = vec![0; u32::from_le_bytes(len) as usize];
        r.read_exact(&mut b).await.unwrap();
        b
    }).await.expect("take block")
}

#[test]
fn audio_controls_and_uplink_use_the_live_framing_and_track_pool() {
    let h = Harness::start(audio_opts());
    let rt = rt();
    let c = rt.block_on(connect_audio(&h)).unwrap();
    let local = h.wait_opened(0);
    assert_eq!(*h.fake.admits.lock().unwrap(), vec![(local, Some(AUDIO_SP.into()))]);
    let (mut live, mut r) = rt.block_on(open_live(&c));
    rt.block_on(async {
        uplink(&c, 1, &[r#"{"type":"clock","c":2}"#]).await;
        uplink(&c, 0, &[r#"{"type":"have","key_ids":[]}"#]).await;
        live.write_all(&frame(1, b"audio-hello")).await.unwrap();
    });
    h.wait("hello and audio uplinks", |_| (h.texts(local).len() == 3).then_some(()));
    assert_eq!(h.texts(local), vec!["audio-hello", r#"{"type":"have","key_ids":[]}"#, r#"{"type":"clock","c":2}"#]);
    for text in ["track-ready", "audio-state", "clock"] {
        assert!(h.media(local, MEDIA_CONTROL, 0, MEDIA_TEXT, text.as_bytes().to_vec()));
    }
    h.close(local, 1000, "done");
    let (messages, error) = rt.block_on(read_messages(&mut r));
    assert_eq!(error, None);
    assert_eq!(messages, ["track-ready", "audio-state", "clock"].map(|t| (1, t.as_bytes().to_vec())));
    h.wait_closed(local);
}

#[test]
fn audio_takes_are_keyed_ordered_independent_and_fin_only_after_end_group() {
    let h = Harness::start(audio_opts());
    let rt = rt();
    let c = rt.block_on(connect_audio(&h)).unwrap();
    let local = h.wait_opened(0);
    let (_live, mut controls) = rt.block_on(open_live(&c));
    let start_a = h.take_start(local, 7, KEY_A);
    let start_b = h.take_start(local, 9, KEY_B);
    assert!(h.media(local, MEDIA_TAKE, 7, 0, take_block(7, 0, 1)));
    assert!(h.media(local, MEDIA_TAKE, 9, MEDIA_END_GROUP, take_block(9, 0, 3)));
    let (mut a, mut b) = rt.block_on(async {
        let (key1, r1) = take_header(&c).await;
        let (key2, r2) = take_header(&c).await;
        if key1 == KEY_A { assert_eq!(key2, KEY_B); (r1, r2) }
        else { assert_eq!(key1, KEY_B); assert_eq!(key2, KEY_A); (r2, r1) }
    });
    // Read the media before the controls: no receiver-side dependency on take-start order.
    rt.block_on(async {
        assert_eq!(read_block(&mut a).await, take_block(7, 0, 1));
        assert_eq!(read_block(&mut b).await, take_block(9, 0, 3));
        let mut byte = [0u8; 1];
        assert_eq!(tokio::time::timeout(Duration::from_secs(5), b.read(&mut byte)).await.unwrap().unwrap(), None);
        assert!(tokio::time::timeout(Duration::from_millis(100), a.read(&mut byte)).await.is_err(), "no premature FIN");
    });
    assert!(h.media_on_thread(local, 7, take_block(7, 1, 0)));
    assert!(h.media(local, MEDIA_TAKE, 7, MEDIA_END_GROUP, take_block(7, 2, 2)));
    assert!(!h.media(local, MEDIA_TAKE, 7, MEDIA_END_GROUP, take_block(7, 3, 2)), "no second stream for an ended group");
    h.close(local, 1000, "done");
    rt.block_on(async {
        assert_eq!(read_block(&mut a).await, take_block(7, 1, 0));
        assert_eq!(read_block(&mut a).await, take_block(7, 2, 2));
        assert_eq!(a.read(&mut [0]).await.unwrap(), None);
        let (texts, error) = read_messages(&mut controls).await;
        assert_eq!(error, None);
        assert_eq!(texts, vec![(1, start_a.into_bytes()), (1, start_b.into_bytes())]);
    });
    h.wait_closed(local);
}

#[test]
fn audio_abandoned_take_resets_releases_state_and_returns_stream_credit() {
    let mut h = Harness::start(audio_opts());
    let rt = rt();
    let c = rt.block_on(connect_audio_one_take(&h));
    let local = h.wait_opened(0);
    let (_live, _controls) = rt.block_on(open_live(&c));
    for group in 1..=3 {
        h.take_start(local, group, KEY_A);
        assert!(h.media(local, MEDIA_TAKE, group, 0, take_block(group, 0, 1)));
        rt.block_on(async {
            let (key, mut stream) = take_header(&c).await;
            assert_eq!(key, KEY_A);
            assert_eq!(read_block(&mut stream).await, take_block(group, 0, 1));
            // Another key must not cancel this stream.
            h.take_unavailable(local, KEY_B);
            assert!(tokio::time::timeout(Duration::from_millis(30), stream.read(&mut [0])).await.is_err());
            h.take_unavailable(local, KEY_A);
            let error = tokio::time::timeout(Duration::from_secs(2), stream.read(&mut [0])).await
                .expect("abandoned take must reset and return stream credit").unwrap_err();
            assert!(matches!(error, StreamReadError::Reset(code) if code.into_inner() == wt_error_to_h3(3)), "{error:?}");
        });
        assert!(!h.media(local, MEDIA_TAKE, group, 0, take_block(group, 1, 0)), "abandoned map entry removed");
        wait_for("abandoned take task ended", || h.fake.logs.lock().unwrap().iter()
            .filter(|line| line.contains("audio take abandoned")).count() == group as usize);
    }
    h.take_start(local, 4, KEY_B);
    assert!(h.media(local, MEDIA_TAKE, 4, MEDIA_END_GROUP, take_block(4, 0, 3)));
    rt.block_on(async {
        let (key, mut stream) = take_header(&c).await;
        assert_eq!(key, KEY_B);
        assert_eq!(read_block(&mut stream).await, take_block(4, 0, 3));
        assert_eq!(stream.read(&mut [0]).await.unwrap(), None);
    });
    assert!(!h.events().iter().any(|e| matches!(e, Ev::Closed { .. })));
    h.stop();
    #[cfg(feature = "dev-paths")]
    assert_eq!(lane_evidence(&h)["take_abandoned"], 3);
}

#[test]
#[cfg(feature = "dev-paths")]  // net_fault is a dev-paths switch
fn sabotage_no_take_reset_exhausts_stream_credit() {
    let mut opts = audio_opts();
    opts.extra.push(("net_fault", "no-take-reset".into()));
    let mut h = Harness::start(opts);
    let rt = rt();
    let c = rt.block_on(connect_audio_one_take(&h));
    let local = h.wait_opened(0);
    let (_live, _controls) = rt.block_on(open_live(&c));
    h.take_start(local, 1, KEY_A);
    assert!(h.media(local, MEDIA_TAKE, 1, 0, take_block(1, 0, 1)));
    let mut held = rt.block_on(async {
        let (_, mut stream) = take_header(&c).await;
        assert_eq!(read_block(&mut stream).await, take_block(1, 0, 1));
        stream
    });
    h.take_unavailable(local, KEY_A);
    h.take_start(local, 2, KEY_B);
    assert!(h.media(local, MEDIA_TAKE, 2, MEDIA_END_GROUP, take_block(2, 0, 3)));
    rt.block_on(async {
        assert!(tokio::time::timeout(Duration::from_millis(200), held.read(&mut [0])).await.is_err(), "sabotage retains abandoned stream");
        assert!(tokio::time::timeout(Duration::from_millis(200), c.accept_uni()).await.is_err(), "later take has no stream credit");
    });
    assert!(unsafe { (h.vt.queued_bytes)(h.vt.self_, local) } > 0, "later take remains queued");
    println!("sabotage: abandoned take retained the only media stream credit; later take stalled");
    h.stop();
    #[cfg(feature = "dev-paths")]
    assert_eq!(lane_evidence(&h)["take_abandoned"], 0);
}

#[test]
fn audio_media_rejects_closed_locals_and_ungranted_sessions() {
    let h = Harness::start(audio_opts());
    let rt = rt();
    let c = rt.block_on(connect_audio(&h)).unwrap();
    let old = h.wait_opened(0);
    c.close(wtransport::VarInt::from_u32(0), b"done");
    h.wait_closed(old);
    let _new = rt.block_on(connect_audio(&h)).unwrap();
    let new = h.wait_opened(1);
    assert!(new > old);
    assert!(!h.media(old, MEDIA_CONTROL, 0, MEDIA_TEXT, b"stale".to_vec()));
    let _view = rt.block_on(connect(&h));
    let view = h.wait_opened(2);
    assert!(!h.media(view, MEDIA_CONTROL, 0, MEDIA_TEXT, b"wrong session".to_vec()));
    let no_audio = Harness::start(Opts::default());
    assert_eq!(status_of(rt.block_on(connect_audio(&no_audio))), 400);
}

#[test]
fn audio_blocked_take_does_not_block_controls_or_another_take() {
    let mut h = Harness::start(audio_opts());
    let rt = rt();
    let c = rt.block_on(connect_audio(&h)).unwrap();
    let local = h.wait_opened(0);
    let (_live, mut controls) = rt.block_on(open_live(&c));
    let start_a = h.take_start(local, 1, KEY_A);
    // More than the default QUIC stream window; the receiver never reads this take's body.
    for i in 0..1024 {
        let mut block = take_block(1, i, if i == 0 { 1 } else { 0 });
        block.resize(8240, 0);
        block[20..22].copy_from_slice(&2048u16.to_le_bytes());
        assert!(h.media(local, MEDIA_TAKE, 1, 0, block));
    }
    let (key, _blocked) = rt.block_on(take_header(&c));
    assert_eq!(key, KEY_A);
    let start_b = h.take_start(local, 2, KEY_B);
    assert!(h.media(local, MEDIA_TAKE, 2, MEDIA_END_GROUP, take_block(2, 0, 3)));
    assert!(h.media(local, MEDIA_CONTROL, 0, MEDIA_TEXT, b"control-after-takes".to_vec()));
    rt.block_on(async {
        let (key, mut take) = take_header(&c).await;
        assert_eq!(key, KEY_B);
        assert_eq!(read_block(&mut take).await, take_block(2, 0, 3));
        assert_eq!(take.read(&mut [0]).await.unwrap(), None);
        for text in [start_a, start_b, "control-after-takes".into()] {
            let mut header = [0u8; 5];
            tokio::time::timeout(Duration::from_secs(5), controls.read_exact(&mut header)).await.expect("control bypasses blocked take").unwrap();
            assert_eq!(header[0], 1);
            let mut body = vec![0u8; u32::from_le_bytes(header[1..].try_into().unwrap()) as usize];
            controls.read_exact(&mut body).await.unwrap();
            assert_eq!(body, text.as_bytes());
        }
    });
    assert!(unsafe { (h.vt.queued_bytes)(h.vt.self_, local) } > 0, "the first take is still backpressured");
    c.close(wtransport::VarInt::from_u32(0), b"done");
    h.wait_closed(local);
    h.stop(); // also proves queued buffers are released on disconnect
}

#[test]
fn audio_resources_use_the_existing_authorization_and_codings() {
    let h = Harness::start(Opts { token: TOKEN.into(), ..audio_opts() });
    let rt = rt();
    let c = rt.block_on(connect_audio(&h)).unwrap();
    h.wait_opened(0);
    rt.block_on(async {
        let path = format!("/resources/sha256/{HASH_A}");
        assert_eq!(get(&c, 0, &path, "").await.0, 401, "audio resources still require a token");
        let (status, coding, bytes) = get(&c, 0, &path, TOKEN).await;
        assert_eq!((status, coding), (200, 0));
        assert_eq!(bytes, body(300_000, 7));
        let (status, coding, bytes) = get(&c, 1, &path, TOKEN).await;
        assert_eq!((status, coding), (200, 1));
        assert_eq!(bytes, gzip(&body(300_000, 7)));
    });
    assert_eq!(h.info().streams_refused, 0);
}

fn lane_block(lane: u8, block: u32) -> Vec<u8> {
    let mut b = take_block(0, block, 0);
    b[3] = 2;
    b[5] = lane;
    b
}

async fn lane_header(c: &Connection) -> (u8, RecvStream) {
    let mut r = tokio::time::timeout(Duration::from_secs(5), c.accept_uni()).await.expect("lane stream").unwrap();
    let mut head = [0u8; 2];
    r.read_exact(&mut head).await.unwrap();
    assert_eq!(head[0], 0x03);
    (head[1], r)
}

#[test]
fn audio_lanes_segment_at_eight_blocks_and_finish_partial_on_close() {
    let h = Harness::start(audio_opts());
    let rt = rt();
    let c = rt.block_on(connect_audio(&h)).unwrap();
    let local = h.wait_opened(0);
    let (_live, _controls) = rt.block_on(open_live(&c));
    for i in 0..19 {
        // END_GROUP is ignored for lanes: only the eight-block boundary segments them.
        assert!(h.media(local, MEDIA_LANE, 3, MEDIA_END_GROUP, lane_block(3, i)));
    }
    assert!(h.media(local, MEDIA_LANE, 7, 0, lane_block(7, 0)));
    assert!(!h.media(local, MEDIA_LANE, 0, 0, lane_block(0, 0)));
    assert!(!h.media(local, MEDIA_LANE, 16, 0, lane_block(16, 0)));
    // Start every receive before host close, to hold the connection until they drain.
    rt.block_on(async {
        let mut streams = Vec::new();
        for _ in 0..4 { streams.push(lane_header(&c).await); }
        h.close(local, 1000, "done");
        let mut segments = Vec::new();
        for (lane, mut stream) in streams {
            let mut bytes = Vec::new();
            let mut buf = [0u8; 1024];
            while let Some(n) = tokio::time::timeout(Duration::from_secs(5), stream.read(&mut buf)).await.unwrap().unwrap() {
                bytes.extend_from_slice(&buf[..n]);
            }
            let mut blocks = Vec::new();
            while !bytes.is_empty() {
                let len = u32::from_le_bytes(bytes[..4].try_into().unwrap()) as usize;
                let block = u32::from_le_bytes(bytes[16..20].try_into().unwrap());
                assert_eq!(&bytes[4..4 + len], lane_block(lane, block));
                blocks.push(block);
                bytes.drain(..4 + len);
            }
            segments.push((lane, blocks));
        }
        segments.sort();
        assert_eq!(segments, vec![(3, (0..8).collect()), (3, (8..16).collect()), (3, (16..19).collect()), (7, vec![0])]);
    });
    assert_eq!(h.wait_closed(local), (1000, "done".into()));
}

#[cfg(feature = "dev-paths")]
fn lane_evidence(h: &Harness) -> serde_json::Value {
    serde_json::from_slice(&std::fs::read(h.evidence.0.join("wt-audio.json")).unwrap()).unwrap()
}

#[test]
fn audio_open_lane_expires_and_next_block_opens_a_fresh_segment() {
    let mut h = Harness::start(audio_opts());
    let rt = rt();
    let c = rt.block_on(connect_audio(&h)).unwrap();
    let local = h.wait_opened(0);
    let (_live, _controls) = rt.block_on(open_live(&c));
    assert!(h.media_deadline(local, MEDIA_LANE, 3, 0, 2000, lane_block(3, 0)));
    rt.block_on(async {
        let (_, mut stream) = lane_header(&c).await;
        assert_eq!(read_block(&mut stream).await, lane_block(3, 0));
        h.fake.clock_us.store(3000, Ordering::Release);
        let err = tokio::time::timeout(Duration::from_secs(3), stream.read(&mut [0u8; 1])).await
            .expect("stale open segment must reset instead of retaining backlog").unwrap_err();
        assert!(matches!(err, wtransport::error::StreamReadError::Reset(code) if code.into_inner() == wt_error_to_h3(2)), "{err:?}");
        assert!(h.media_deadline(local, MEDIA_LANE, 3, 0, 0, lane_block(3, 1)));
        let (_, mut fresh) = lane_header(&c).await;
        assert_eq!(read_block(&mut fresh).await, lane_block(3, 1));
    });
    h.stop();
    #[cfg(feature = "dev-paths")]
    {
        let evidence = lane_evidence(&h);
        assert_eq!(evidence["reset_open"], 1);
        assert_eq!(evidence["reset_unacked"], 0);
    }
}

#[test]
fn audio_finished_acked_lane_never_expires() {
    let mut h = Harness::start(audio_opts());
    let rt = rt();
    let c = rt.block_on(connect_audio(&h)).unwrap();
    let local = h.wait_opened(0);
    let (_live, _controls) = rt.block_on(open_live(&c));
    for i in 0..8 { assert!(h.media_deadline(local, MEDIA_LANE, 3, 0, 2000, lane_block(3, i))); }
    rt.block_on(async {
        let (_, mut stream) = lane_header(&c).await;
        for i in 0..8 { assert_eq!(read_block(&mut stream).await, lane_block(3, i)); }
        assert_eq!(stream.read(&mut [0u8; 1]).await.unwrap(), None);
    });
    // Wait for acknowledgement evidence, rather than relying on a guessed loopback RTT.
    wait_for("lane ACK", || h.fake.logs.lock().unwrap().iter().any(|l| l.contains("audio lane acked")));
    h.fake.clock_us.store(3000, Ordering::Release);
    h.stop();
    #[cfg(feature = "dev-paths")]
    {
        let evidence = lane_evidence(&h);
        assert_eq!(evidence["reset_open"], 0);
        assert_eq!(evidence["reset_unacked"], 0);
        assert_eq!(evidence["acked"], 1);
    }
}

#[test]
fn audio_finished_unacked_lane_expires() {
    let mut h = Harness::start(audio_opts());
    let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
    // QUIC packet processing only advances while this current-thread runtime is polled.
    let c = rt.block_on(connect_audio(&h)).unwrap();
    let local = h.wait_opened(0);
    let (_live, _controls) = rt.block_on(open_live(&c));
    for i in 0..8 { assert!(h.media_deadline(local, MEDIA_LANE, 3, 0, 2000, lane_block(3, i))); }
    wait_for("lane FIN without ACK", || h.fake.logs.lock().unwrap().iter().any(|l| l.contains("audio lane fin")));
    h.fake.clock_us.store(3000, Ordering::Release);
    wait_for("unacked reset", || h.fake.logs.lock().unwrap().iter().any(|l| l.contains("stale lane=3 fin=true")));
    h.stop();
    #[cfg(feature = "dev-paths")]
    {
        let evidence = lane_evidence(&h);
        assert_eq!(evidence["reset_open"], 0);
        assert_eq!(evidence["reset_unacked"], 1);
    }
    drop(c);
}

#[test]
fn audio_old_host_does_not_expire_lanes_or_read_clock_tail() {
    let mut h = Harness::start(Opts { host_size: Some(128), ..audio_opts() });
    let rt = rt();
    let c = rt.block_on(connect_audio(&h)).unwrap();
    let local = h.wait_opened(0);
    let (_live, _controls) = rt.block_on(open_live(&c));
    assert!(h.media_deadline(local, MEDIA_LANE, 3, 0, 1, lane_block(3, 0)));
    rt.block_on(async {
        let (_, mut stream) = lane_header(&c).await;
        assert_eq!(read_block(&mut stream).await, lane_block(3, 0));
        assert!(tokio::time::timeout(Duration::from_millis(30), stream.read(&mut [0u8; 1])).await.is_err());
    });
    h.stop();
    #[cfg(feature = "dev-paths")]
    {
        let evidence = lane_evidence(&h);
        assert_eq!(evidence["lane_reset"], "no-clock");
        assert_eq!(evidence["reset_open"], 0);
    }
}

fn wait_for(what: &str, mut predicate: impl FnMut() -> bool) {
    let deadline = Instant::now() + Duration::from_secs(5);
    while !predicate() {
        assert!(Instant::now() < deadline, "timed out waiting for {what}");
        std::thread::sleep(Duration::from_millis(2));
    }
}

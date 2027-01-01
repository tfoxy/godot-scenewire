//! Dropping the client joins its thread within 500 ms whatever the network does. One test in its
//! own binary, so the threads it counts are this client's.

mod common;

use std::time::{Duration, Instant};

use common::*;
use render_stream_wt_client::{Client, Options, State};

const SP24: &str = "render-stream.24";
const JOIN_WITHIN: Duration = Duration::from_millis(500);

/// The client's threads alive (Linux only; 0 elsewhere).
fn client_threads() -> usize {
    let Ok(tasks) = std::fs::read_dir("/proc/self/task") else { return 0 };
    tasks
        .filter_map(|t| std::fs::read_to_string(t.ok()?.path().join("comm")).ok())
        .filter(|name| name.trim() == "rs-wt-client")
        .count()
}

fn until(what: &str, mut f: impl FnMut() -> bool) {
    let deadline = Instant::now() + Duration::from_secs(10);
    while !f() {
        assert!(Instant::now() < deadline, "timed out waiting for {what}");
        std::thread::sleep(Duration::from_millis(2));
    }
}

fn timed_drop(what: &str, c: Client) {
    let t = Instant::now();
    drop(c);
    let took = t.elapsed();
    assert!(took < JOIN_WITHIN, "{what}: {took:?}");
    // The kernel can list a joined thread for a moment longer.
    until("the thread to leave", || client_threads() == 0);
}

#[test]
fn drop_joins_the_thread_whatever_the_network_does() {
    // Connecting to a port that never answers, one with a close asked for.
    let silent = std::net::UdpSocket::bind("127.0.0.1:0").unwrap();
    let url = format!("https://{}/x", silent.local_addr().unwrap());
    for close in [false, true] {
        let c = Client::open(Options::new(url.clone(), vec!["a".repeat(64)], 1024)).expect("open");
        if cfg!(target_os = "linux") {
            until("the thread", || client_threads() == 1);
        }
        std::thread::sleep(Duration::from_millis(50));
        if close {
            c.close(1000, "");
        }
        timed_drop("connecting", c);
    }

    let h = Harness::start(Opts {
        extra: vec![("subprotocols", SP24.into()), ("hello_token_subprotocols", SP24.into())],
        ..Default::default()
    });
    let server: std::net::SocketAddr = format!("127.0.0.1:{}", h.info().port).parse().unwrap();
    let connect = |port: u16, limit: usize| {
        let url = format!("https://127.0.0.1:{port}/render-stream?protocol={SP24}");
        let c = Client::open(Options::new(url, vec![h.hash.clone()], limit)).expect("open");
        until("open", || c.state() == State::Open);
        c
    };

    // Streaming, the reader paused at the limit.
    let c = connect(server.port(), 1024);
    let local = h.wait_opened(0);
    for i in 0..100 {
        h.send(local, body(100_000, i));
    }
    until("a queued message", || c.available() == 1);
    timed_drop("streaming", c);

    // Downloading, every slot busy and more waiting.
    let c = connect(server.port(), 1 << 20);
    for _ in 0..20 {
        c.get(&format!("/resources/sha256/{HASH_A}"), "", "", None);
        c.get(&format!("/resources/sha256/{HASH_S}"), "", "", None);
    }
    std::thread::sleep(Duration::from_millis(100));
    timed_drop("downloading", c);

    // A network that has stopped carrying anything, with a close under way and texts unsent.
    let path = tokio::runtime::Builder::new_multi_thread().worker_threads(2).enable_all().build().unwrap();
    let counts = std::sync::Arc::new(impair::Counts::default());
    let none = impair::Profile { loss_pm: 0, delay_us: 0, jitter_us: 0, seed: 1 };
    let front = path.block_on(impair::start(server, none, counts));
    let c = connect(front.port(), 1 << 20);
    drop(path);
    for _ in 0..2000 {
        assert!(c.send_text(&"x".repeat(4000)));
    }
    c.close(1000, "lost");
    std::thread::sleep(Duration::from_millis(50));
    timed_drop("closing on a dead network", c);
}

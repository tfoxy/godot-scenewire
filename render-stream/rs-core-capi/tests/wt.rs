//! The WebTransport C ABI without a host: request ids across connections, and no network thread
//! left after `rsc_wt_free` and `rsc_wt_shutdown`. One test function, because the shutdown and the
//! thread count are process-wide.

use rs_core_capi::wt::*;
use std::net::UdpSocket;
use std::time::{Duration, Instant};

const CONNECTING: i32 = 0;
const CLOSED: i32 = 3;
const PENDING: i32 = 0;
const NO_ANSWER: i32 = 2;
const FAILED: i32 = 3;

fn open(h: *mut RscWt, url: &str, timeout_ms: u32) -> i32 {
    open_with_prefix(h, url, timeout_ms, "")
}

fn open_with_prefix(h: *mut RscWt, url: &str, timeout_ms: u32, prefix: &str) -> i32 {
    let hashes = "ab".repeat(32);
    unsafe {
        rsc_wt_open(
            h,
            url.as_ptr(),
            url.len(),
            hashes.as_ptr(),
            hashes.len(),
            1024,
            timeout_ms,
            prefix.as_ptr(),
            prefix.len(),
        )
    }
}

fn data(h: *mut RscWt) -> String {
    let mut len = 0;
    let p = unsafe { rsc_wt_data(h, &mut len) };
    String::from_utf8(unsafe { std::slice::from_raw_parts(p, len) }.to_vec()).unwrap()
}

fn get(h: *mut RscWt) -> u64 {
    let path = "/resource/x";
    unsafe {
        rsc_wt_get(
            h,
            path.as_ptr(),
            path.len(),
            b"".as_ptr(),
            0,
            b"".as_ptr(),
            0,
            0,
        )
    }
}

/// (kind, id, reason) of the next answer.
fn answer(h: *mut RscWt) -> (i32, u64, String) {
    let (mut id, mut status, mut coding) = (0, 0, 0);
    let kind = unsafe { rsc_wt_take_response(h, &mut id, &mut status, &mut coding) };
    (kind, id, data(h))
}

fn state(h: *mut RscWt) -> i32 {
    unsafe { rsc_wt_state(h) }
}

fn outcome(h: *mut RscWt) -> i32 {
    unsafe { rsc_wt_connect_outcome(h) }
}

fn wait(what: &str, mut ready: impl FnMut() -> bool) {
    let deadline = Instant::now() + Duration::from_secs(5);
    while !ready() {
        assert!(Instant::now() < deadline, "timed out: {what}");
        std::thread::sleep(Duration::from_millis(2));
    }
}

/// The client's network threads in this process (Linux only; 0 elsewhere).
fn threads() -> usize {
    let Ok(tasks) = std::fs::read_dir("/proc/self/task") else {
        return 0;
    };
    tasks
        .filter_map(Result::ok)
        .filter_map(|t| std::fs::read_to_string(t.path().join("comm")).ok())
        .filter(|name| name.trim() == "rs-wt-client")
        .count()
}

/// The kernel may list a joined thread for a moment more.
fn settles_at(n: usize, what: &str) {
    if cfg!(target_os = "linux") {
        wait(what, || threads() == n);
    }
}

#[test]
fn ids_answers_and_threads() {
    // Takes datagrams and never answers, so a connection to it stays connecting.
    let silent = UdpSocket::bind("127.0.0.1:0").unwrap();
    let url = format!(
        "https://127.0.0.1:{}/render-stream",
        silent.local_addr().unwrap().port()
    );

    let a = rsc_wt_new();
    assert_eq!(state(a), CLOSED);
    assert_eq!(unsafe { rsc_wt_close_info(a) }, -1);

    // A refused open starts nothing and leaves requests answerable.
    assert_eq!(open(a, "https://localhost:1/x", 0), 0);
    assert!(data(a).contains("not a name"), "{}", data(a));
    assert_eq!((state(a), threads()), (CLOSED, 0));
    let unconnected = get(a);
    assert_eq!(answer(a), (2, unconnected, "session closed".to_string()));
    assert_eq!(answer(a).0, 0);

    // A prefix is 32 hex digits or nothing.
    for wrong in [
        "0".repeat(31),
        "0".repeat(33),
        format!("g{}", "0".repeat(31)),
        format!("+{}", "0".repeat(31)),
    ] {
        assert_eq!(open_with_prefix(a, &url, 0, &wrong), 0, "{wrong}");
        assert_eq!(data(a), "the connection ID prefix is not 32 hex digits");
        assert_eq!((state(a), outcome(a), threads()), (CLOSED, PENDING, 0));
    }
    assert_eq!(open_with_prefix(a, &url, 0, &"aB09".repeat(8)), 1);
    assert_eq!(state(a), CONNECTING);

    assert_eq!(open(a, &url, 0), 1);
    assert_eq!(state(a), CONNECTING);
    assert_eq!(outcome(a), PENDING);
    settles_at(1, "one thread per connection");
    assert_eq!(
        unsafe { rsc_wt_send_text(a, b"x".as_ptr(), 1) },
        0,
        "not open"
    );
    assert_eq!(unsafe { rsc_wt_take_message(a) }, 0);
    let first = get(a);
    let cancelled = get(a);
    assert!(unconnected < first && first < cancelled);
    unsafe { rsc_wt_cancel(a, cancelled) };
    assert_eq!(answer(a).0, 0, "still connecting");

    // A new connection answers what the old one never will, and uses no id again.
    assert_eq!(open(a, &url, 0), 1);
    assert_eq!(answer(a), (2, first, "session closed".to_string()));
    assert_eq!(answer(a).0, 0, "a cancelled request is never answered");
    let second = get(a);
    assert!(second > cancelled);
    settles_at(1, "the replaced connection's thread ends");

    unsafe { rsc_wt_close(a, 4321, b"done".as_ptr(), 4) };
    wait("closed", || state(a) == CLOSED);
    assert_eq!(outcome(a), FAILED, "closed by its owner while connecting");
    assert_eq!(unsafe { rsc_wt_close_info(a) }, 4321);
    assert_eq!(data(a), "done");
    assert_eq!(answer(a), (2, second, "session closed".to_string()));

    // The caller's connect timeout.
    assert_eq!(open(a, &url, 100), 1);
    wait("connect timeout", || state(a) == CLOSED);
    assert_eq!(unsafe { rsc_wt_close_info(a) }, 1006);
    assert_eq!(data(a), "connect timed out");
    assert_eq!(outcome(a), NO_ANSWER);

    // Freeing joins the handle's thread; shutdown joins those of handles never freed.
    let (b, c) = (rsc_wt_new(), rsc_wt_new());
    assert_eq!(
        (open(a, &url, 0), open(b, &url, 0), open(c, &url, 0)),
        (1, 1, 1)
    );
    settles_at(3, "three connections");
    let pending = get(c);
    let t0 = Instant::now();
    unsafe { rsc_wt_free(b) };
    settles_at(2, "freed");
    rsc_wt_shutdown();
    assert!(
        t0.elapsed() < Duration::from_millis(1500),
        "joins are bounded: {:?}",
        t0.elapsed()
    );
    settles_at(0, "shut down");
    assert_eq!((state(a), state(c)), (CLOSED, CLOSED));
    assert_eq!(answer(c), (2, pending, "session closed".to_string()));
    unsafe {
        rsc_wt_free(a);
        rsc_wt_free(c);
    }
}

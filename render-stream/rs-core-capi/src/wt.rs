//! The C ABI over `render-stream-wt-client`: one handle per GDScript `RsWebTransport` object,
//! holding at most one connection. The declarations are mirrored by hand in
//! `receiver/ext/rs_core_capi.h`.
//!
//! Only [`rsc_wt_free`] and [`rsc_wt_shutdown`] wait for a network thread; together they leave no
//! thread of the client running, which the adapter needs before it can be unloaded. Every other
//! call only touches queues: a replaced connection is told to end and dropped once it has.
//!
//! Every request id is answered once, by [`rsc_wt_take_response`], unless it is cancelled.

use render_stream_wt_client::{Client, ConnectOutcome, Options, State};
use std::collections::{BTreeSet, VecDeque};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::{Arc, Mutex, MutexGuard, PoisonError, Weak};
use std::time::Duration;

/// What a request of a connection that was replaced, or never made, is answered with.
const SESSION_CLOSED: &str = "session closed";

#[derive(Default)]
struct Conn {
    current: Option<Client>,
    /// Told to end; each is dropped once its thread has finished.
    retired: Vec<Client>,
    /// Added to the current client's request ids, so that no id is used twice on a handle.
    id_base: u64,
    last_id: u64,
    /// Ids with no answer handed out yet.
    outstanding: BTreeSet<u64>,
    /// Ids no connection will answer.
    orphans: VecDeque<u64>,
}

impl Conn {
    /// Ends the current connection without waiting for it.
    fn retire(&mut self) {
        if let Some(mut client) = self.current.take() {
            client.shutdown();
            self.retired.push(client);
        }
        self.orphans.extend(std::mem::take(&mut self.outstanding));
        self.id_base = self.last_id;
    }

    /// Dropping a finished client does not block.
    fn reap(&mut self) {
        self.retired.retain(|client| !client.is_finished());
    }
}

/// Every handle's connection, so that [`rsc_wt_shutdown`] reaches the ones never freed.
static LIVE: Mutex<Vec<Weak<Mutex<Conn>>>> = Mutex::new(Vec::new());

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(PoisonError::into_inner)
}

/// The C handle.
pub struct RscWt {
    conn: Arc<Mutex<Conn>>,
    /// The last answer's bytes, valid until the next call on the handle.
    data: Vec<u8>,
}

unsafe fn text<'a>(ptr: *const u8, len: usize) -> Option<&'a str> {
    if len == 0 || ptr.is_null() {
        return Some("");
    }
    std::str::from_utf8(std::slice::from_raw_parts(ptr, len)).ok()
}

/// 32 hex digits, or empty for none.
fn connection_id_prefix(hex: &str) -> Result<Option<[u8; 16]>, String> {
    if hex.is_empty() {
        return Ok(None);
    }
    // from_str_radix alone would take a sign.
    if hex.len() == 32 && hex.bytes().all(|c| c.is_ascii_hexdigit()) {
        if let Ok(value) = u128::from_str_radix(hex, 16) {
            return Ok(Some(value.to_be_bytes()));
        }
    }
    Err("the connection ID prefix is not 32 hex digits".to_string())
}

/// A panic stops at the C boundary (where the build unwinds) and reads as `fallback`.
fn guard<T>(fallback: T, f: impl FnOnce() -> T) -> T {
    catch_unwind(AssertUnwindSafe(f)).unwrap_or(fallback)
}

#[no_mangle]
pub extern "C" fn rsc_wt_new() -> *mut RscWt {
    let conn = Arc::new(Mutex::new(Conn::default()));
    let mut live = lock(&LIVE);
    live.retain(|c| c.strong_count() > 0);
    live.push(Arc::downgrade(&conn));
    Box::into_raw(Box::new(RscWt {
        conn,
        data: Vec::new(),
    }))
}

/// Joins the handle's network threads.
///
/// # Safety
/// `h` came from `rsc_wt_new()` and is not used afterwards.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_free(h: *mut RscWt) {
    if !h.is_null() {
        let h = Box::from_raw(h);
        // Dropped outside the lock.
        guard((), || drop(end(&h.conn)));
    }
}

/// Tells the handle's connections to end and hands them over: dropping one joins its thread.
fn end(conn: &Mutex<Conn>) -> Vec<Client> {
    let mut conn = lock(conn);
    conn.retire();
    std::mem::take(&mut conn.retired)
}

/// Joins every network thread of every handle still alive, before the library is unloaded. The
/// handles stay usable and have no connection.
#[no_mangle]
pub extern "C" fn rsc_wt_shutdown() {
    guard((), || {
        let live: Vec<_> = lock(&LIVE).iter().filter_map(Weak::upgrade).collect();
        // Every thread is told to end before the first join, so the joins run out together.
        let clients: Vec<Client> = live.iter().flat_map(|conn| end(conn)).collect();
        drop(clients);
    });
}

/// Replaces the connection, starting to connect. `hashes` is the accepted certificate SHA-256
/// hashes, comma-separated; `connect_timeout_ms` 0 takes the default; `prefix` is
/// [`Options::connection_id_prefix`] as 32 hex digits, empty for none. 1, or 0 with the reason in
/// the data buffer and no connection.
///
/// # Safety
/// `h` is a live handle; `url`, `hashes` and `prefix` point to their lengths in bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_open(
    h: *mut RscWt,
    url: *const u8,
    url_len: usize,
    hashes: *const u8,
    hashes_len: usize,
    inbound_buffer_bytes: u64,
    connect_timeout_ms: u32,
    prefix: *const u8,
    prefix_len: usize,
) -> i32 {
    let h = &mut *h;
    let (url, hashes) = (text(url, url_len), text(hashes, hashes_len));
    let prefix = text(prefix, prefix_len);
    let opened = guard(Err("internal: the client panicked".to_string()), || {
        let mut conn = lock(&h.conn);
        conn.retire();
        conn.reap();
        let (Some(url), Some(hashes), Some(prefix)) = (url, hashes, prefix) else {
            return Err("the URL, a hash or the prefix is not UTF-8".to_string());
        };
        let hashes = if hashes.is_empty() {
            Vec::new()
        } else {
            hashes.split(',').map(str::to_string).collect()
        };
        let limit = usize::try_from(inbound_buffer_bytes).unwrap_or(usize::MAX);
        let mut options = Options::new(url, hashes, limit);
        if connect_timeout_ms > 0 {
            options.connect_timeout = Duration::from_millis(u64::from(connect_timeout_ms));
        }
        options.connection_id_prefix = connection_id_prefix(prefix)?;
        conn.current = Some(Client::open(options)?);
        Ok(())
    });
    match opened {
        Ok(()) => {
            h.data.clear();
            1
        }
        Err(reason) => {
            h.data = reason.into_bytes();
            0
        }
    }
}

/// A `WebSocketPeer.State` value; closed (3) without a connection.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_state(h: *mut RscWt) -> i32 {
    let h = &*h;
    guard(State::Closed as i32, || {
        let mut conn = lock(&h.conn);
        conn.reap();
        conn.current.as_ref().map_or(State::Closed, Client::state) as i32
    })
}

/// A `ConnectOutcome` value: how the current connection's connect ended. 0 (pending) without a
/// connection.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_connect_outcome(h: *mut RscWt) -> i32 {
    let h = &*h;
    guard(0, || {
        lock(&h.conn)
            .current
            .as_ref()
            .map_or(ConnectOutcome::Pending, Client::connect_outcome) as i32
    })
}

/// The close code once closed, with the reason in the data buffer; -1 otherwise.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_close_info(h: *mut RscWt) -> i32 {
    let h = &mut *h;
    let info = guard(None, || {
        lock(&h.conn).current.as_ref().and_then(Client::close_info)
    });
    match info {
        Some((code, reason)) => {
            h.data = reason.into_bytes();
            i32::from(code)
        }
        None => {
            h.data.clear();
            -1
        }
    }
}

/// Messages waiting.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_available(h: *mut RscWt) -> u64 {
    let h = &*h;
    guard(0, || {
        lock(&h.conn)
            .current
            .as_ref()
            .map_or(0, |c| c.available() as u64)
    })
}

/// The next message into the data buffer: 1 binary, 2 text, 0 none.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_take_message(h: *mut RscWt) -> i32 {
    let h = &mut *h;
    let message = guard(None, || {
        lock(&h.conn)
            .current
            .as_ref()
            .and_then(Client::take_message)
    });
    match message {
        Some(m) => {
            h.data = m.data;
            if m.text {
                2
            } else {
                1
            }
        }
        None => {
            h.data = Vec::new();
            0
        }
    }
}

/// Queues a live text: 1, or 0 unless the session is open.
///
/// # Safety
/// `h` is a live handle; `data` points to `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_send_text(h: *mut RscWt, data: *const u8, len: usize) -> i32 {
    let h = &*h;
    let Some(text) = text(data, len) else {
        return 0;
    };
    guard(0, || {
        i32::from(
            lock(&h.conn)
                .current
                .as_ref()
                .is_some_and(|c| c.send_text(text)),
        )
    })
}

/// Closes after the texts already queued. Messages that arrived stay available.
///
/// # Safety
/// `h` is a live handle; `reason` points to `len` bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_close(h: *mut RscWt, code: u16, reason: *const u8, len: usize) {
    let h = &*h;
    let reason = text(reason, len).unwrap_or("");
    guard((), || {
        if let Some(client) = &lock(&h.conn).current {
            client.close(code, reason);
        }
    });
}

/// Requests a resource and returns its id, never 0 unless an argument is not UTF-8. Without a
/// connection the answer is "session closed". The request fails once nothing has arrived for
/// `stall_ms`; 0 sets no limit.
///
/// # Safety
/// `h` is a live handle; each pointer addresses its length in bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_get(
    h: *mut RscWt,
    path: *const u8,
    path_len: usize,
    token: *const u8,
    token_len: usize,
    accept: *const u8,
    accept_len: usize,
    stall_ms: u32,
) -> u64 {
    let h = &*h;
    let (Some(path), Some(token), Some(accept)) = (
        text(path, path_len),
        text(token, token_len),
        text(accept, accept_len),
    ) else {
        return 0;
    };
    let stall = (stall_ms > 0).then(|| Duration::from_millis(u64::from(stall_ms)));
    guard(0, || {
        let mut conn = lock(&h.conn);
        match conn
            .current
            .as_ref()
            .map(|c| c.get(path, token, accept, stall))
        {
            Some(id) => {
                let id = conn.id_base + id;
                conn.last_id = id;
                conn.outstanding.insert(id);
                id
            }
            None => {
                conn.last_id += 1;
                conn.id_base = conn.last_id;
                let id = conn.last_id;
                conn.orphans.push_back(id);
                id
            }
        }
    })
}

/// Forgets a request: it is never answered.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_cancel(h: *mut RscWt, id: u64) {
    let h = &*h;
    guard((), || {
        let mut conn = lock(&h.conn);
        conn.orphans.retain(|&o| o != id);
        if conn.outstanding.remove(&id) {
            let base = conn.id_base;
            if let Some(client) = &conn.current {
                client.cancel(id - base);
            }
        }
    });
}

/// The next answered request: 1 a reply (`status`, `coding` and the body in the data buffer), 2 no
/// reply arrived (the reason in the data buffer), 0 none.
///
/// # Safety
/// `h` is a live handle; the out pointers are writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_take_response(
    h: *mut RscWt,
    id: *mut u64,
    status: *mut u16,
    coding: *mut u8,
) -> i32 {
    let h = &mut *h;
    (*id, *status, *coding) = (0, 0, 0);
    let answer = guard(None, || {
        let mut conn = lock(&h.conn);
        if let Some(orphan) = conn.orphans.pop_front() {
            return Some((orphan, Err(SESSION_CLOSED.to_string())));
        }
        let response = conn.current.as_ref().and_then(Client::take_response)?;
        let id = conn.id_base + response.id;
        conn.outstanding.remove(&id);
        Some((id, response.result))
    });
    match answer {
        Some((answered, Ok(reply))) => {
            (*id, *status, *coding) = (answered, reply.status, reply.coding);
            h.data = reply.body;
            1
        }
        Some((answered, Err(reason))) => {
            *id = answered;
            h.data = reason.into_bytes();
            2
        }
        None => {
            h.data = Vec::new();
            0
        }
    }
}

/// The last answer's bytes.
///
/// # Safety
/// `h` is a live handle and `len` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_wt_data(h: *mut RscWt, len: *mut usize) -> *const u8 {
    let h = &*h;
    *len = h.data.len();
    h.data.as_ptr()
}

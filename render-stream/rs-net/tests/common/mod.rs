//! The fake host and carrier harness, shared by the `wt` carrier's tests and the WebTransport
//! client's (`wt_client.rs`).
#![allow(dead_code)] // each test binary uses its own part

use std::collections::{HashMap, HashSet};
use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::sync::atomic::{AtomicI64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use render_stream_net::abi::*;

pub const TOKEN: &str = "abababababababababababababababababababababababababababababababab";
pub const HASH_A: &str = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
pub const HASH_B: &str = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
/// Held zstd at rest (the fake's `zstd` map): its identity lookup stands for an inflate.
pub const HASH_Z: &str = "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
/// Identity only, and its identity lookup sleeps SLOW_MS (a large inflate).
pub const HASH_S: &str = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
pub const SLOW_MS: u64 = 1500;
pub const SP: &str = "render-stream.13";

// ------------------------------------------------------------------------------ fake host

#[derive(Clone, Debug, PartialEq)]
pub enum Ev {
    Opened { local: u32, sp: String, origin: String },
    Text { local: u32, text: String },
    Closed { local: u32, code: u16, reason: String },
    Rejected { local: u32, why: c_int, detail: String },
    Served { hash: String, status: u16, coding: c_int, identity: u64, wire: u64 },
}

pub struct Fake {
    pub config: HashMap<String, CString>,
    pub token: String,
    pub origins: Vec<String>,
    pub cap: usize,
    /// TRK3: the track pool's cap (admit_subprotocol on a track subprotocol).
    pub track_cap: usize,
    pub track_slots: Mutex<HashSet<u32>>,
    /// Every admission the carrier asked for: (local, None) is admit(), (local, Some(sp)) is
    /// admit_subprotocol().
    pub admits: Mutex<Vec<(u32, Option<String>)>>,
    pub resources: HashMap<String, Resource>,
    /// Bodies held zstd at rest, by hash (beside their identity in `resources`).
    pub zstd: HashMap<String, Arc<Vec<u8>>>,
    /// Every lookup()/lookup_coded() call: (hash, coding, by lookup_coded).
    pub lookups: Mutex<Vec<(String, c_int, bool)>>,
    pub events: Mutex<Vec<Ev>>,
    pub slots: Mutex<HashSet<u32>>,
    pub outstanding: AtomicI64,
    pub logs: Mutex<Vec<String>>,
    pub clock_us: std::sync::atomic::AtomicU64,
}

/// A body by hash: the identity bytes and, when the resource is held coded, its coded sibling.
pub type Resource = (Arc<Vec<u8>>, Option<Arc<Vec<u8>>>);

/// Keeps a buffer's bytes alive while the carrier reads them through `GrcBuf.data`; the payload is
/// never read back from Rust, so the field lint is silenced.
pub enum Owner {
    Msg(#[allow(dead_code)] Vec<u8>),
    Body(#[allow(dead_code)] Arc<Vec<u8>>),
}

pub fn fake(h: *mut c_void) -> &'static Fake {
    unsafe { &*(h as *const Fake) }
}
pub fn s(p: *const c_char, n: usize) -> String {
    if p.is_null() || n == 0 {
        String::new()
    } else {
        String::from_utf8_lossy(unsafe { std::slice::from_raw_parts(p as *const u8, n) }).into_owned()
    }
}

pub unsafe extern "C" fn h_config(h: *mut c_void, key: *const c_char) -> *const c_char {
    let k = CStr::from_ptr(key).to_string_lossy();
    fake(h).config.get(k.as_ref()).map(|v| v.as_ptr()).unwrap_or(std::ptr::null())
}
pub unsafe extern "C" fn h_admit(h: *mut c_void, local: u32) -> c_int {
    let f = fake(h);
    f.admits.lock().unwrap().push((local, None));
    let mut slots = f.slots.lock().unwrap();
    if slots.len() >= f.cap {
        return 0;
    }
    slots.insert(local);
    1
}
pub unsafe extern "C" fn h_admit_subprotocol(h: *mut c_void, local: u32, sp: *const c_char, n: usize) -> c_int {
    let f = fake(h);
    let sp = s(sp, n);
    f.admits.lock().unwrap().push((local, Some(sp.clone())));
    let track = f.config.get("track_subprotocols").is_some_and(|l| l.to_str().unwrap().split(',').any(|x| x == sp));
    let (pool, cap) = if track { (&f.track_slots, f.track_cap) } else { (&f.slots, f.cap) };
    let mut pool = pool.lock().unwrap();
    if pool.len() >= cap {
        return 0;
    }
    pool.insert(local);
    1
}
pub unsafe extern "C" fn h_opened(h: *mut c_void, local: u32, sp: *const c_char, spn: usize, o: *const c_char, on: usize) {
    fake(h).events.lock().unwrap().push(Ev::Opened { local, sp: s(sp, spn), origin: s(o, on) });
}
pub unsafe extern "C" fn h_text(h: *mut c_void, local: u32, d: *const c_char, n: usize) {
    fake(h).events.lock().unwrap().push(Ev::Text { local, text: s(d, n) });
}
pub unsafe extern "C" fn h_closed(h: *mut c_void, local: u32, code: u16, r: *const c_char, n: usize) {
    let f = fake(h);
    f.slots.lock().unwrap().remove(&local);
    f.track_slots.lock().unwrap().remove(&local);
    f.events.lock().unwrap().push(Ev::Closed { local, code, reason: s(r, n) });
}
pub unsafe extern "C" fn h_rejected(h: *mut c_void, local: u32, why: c_int, d: *const c_char, n: usize) {
    let f = fake(h);
    f.slots.lock().unwrap().remove(&local);
    f.track_slots.lock().unwrap().remove(&local);
    f.events.lock().unwrap().push(Ev::Rejected { local, why, detail: s(d, n) });
}
pub unsafe extern "C" fn h_served(h: *mut c_void, _local: u32, hash: *const c_char, status: u16, coding: c_int, id: u64, wire: u64) {
    fake(h).events.lock().unwrap().push(Ev::Served { hash: s(hash, 64), status, coding, identity: id, wire });
}
pub unsafe extern "C" fn h_token_ok(h: *mut c_void, t: *const c_char, n: usize) -> c_int {
    let f = fake(h);
    c_int::from(f.token.is_empty() || s(t, n) == f.token)
}
pub unsafe extern "C" fn h_origin_ok(h: *mut c_void, o: *const c_char, n: usize) -> c_int {
    let o = s(o, n);
    c_int::from(o.is_empty() || fake(h).origins.contains(&o))
}
pub fn held(f: &Fake, hash: &str, coding: c_int) -> Option<Arc<Vec<u8>>> {
    let (id, gz) = f.resources.get(hash)?;
    match coding {
        GRC_CODING_IDENTITY => Some(id.clone()),
        GRC_CODING_GZIP => gz.clone(),
        GRC_CODING_ZSTD => f.zstd.get(hash).cloned(),
        _ => None,
    }
}
unsafe fn hand_out(f: &Fake, body: Arc<Vec<u8>>, out: *mut GrcBuf) {
    f.outstanding.fetch_add(1, Ordering::AcqRel);
    *out = GrcBuf { data: body.as_ptr(), len: body.len(), owner: Box::into_raw(Box::new(Owner::Body(body))) as *mut c_void };
}
pub unsafe extern "C" fn h_lookup(h: *mut c_void, hash: *const c_char, coding: c_int, out: *mut GrcBuf) -> c_int {
    let f = fake(h);
    let hash = s(hash, 64);
    f.lookups.lock().unwrap().push((hash.clone(), coding, false));
    if hash == HASH_S && coding == GRC_CODING_IDENTITY {
        std::thread::sleep(Duration::from_millis(SLOW_MS));
    }
    let Some(body) = held(f, &hash, coding) else { return 0 };
    hand_out(f, body, out);
    1
}
pub unsafe extern "C" fn h_lookup_coded(h: *mut c_void, hash: *const c_char, coding: c_int, out: *mut GrcBuf, id: *mut u64) -> c_int {
    let f = fake(h);
    let hash = s(hash, 64);
    f.lookups.lock().unwrap().push((hash.clone(), coding, true));
    let Some((identity, _)) = f.resources.get(&hash) else { return 0 };
    *id = identity.len() as u64;
    match held(f, &hash, coding) {
        Some(body) if coding != GRC_CODING_IDENTITY => {
            hand_out(f, body, out);
            1
        }
        _ => 2,
    }
}
pub unsafe extern "C" fn h_release(h: *mut c_void, owner: *mut c_void) {
    fake(h).outstanding.fetch_sub(1, Ordering::AcqRel);
    drop(Box::from_raw(owner as *mut Owner));
}
pub unsafe extern "C" fn h_now_us(h: *mut c_void) -> u64 {
    fake(h).clock_us.load(Ordering::Acquire)
}
pub unsafe extern "C" fn h_log(h: *mut c_void, _level: c_int, m: *const c_char, n: usize) {
    fake(h).logs.lock().unwrap().push(s(m, n));
}

pub struct Opts {
    pub token: String,
    pub origins: Vec<String>,
    pub cap: usize,
    pub track_cap: usize,
    /// The `size` the host reports for its struct (None: the real 128 bytes). 112 is a host
    /// older than TRK1, 120 one older than lookup_coded.
    pub host_size: Option<u32>,
    pub extra: Vec<(&'static str, String)>,
}
impl Default for Opts {
    fn default() -> Self {
        Self { token: String::new(), origins: vec!["http://127.0.0.1:5173".into()],
            cap: 4,
            track_cap: 4,
            host_size: None,
            extra: vec![],
        }
    }
}

pub struct Harness {
    pub fake: Box<Fake>,
    pub host: Box<GrcCarrierHostV1>,
    pub vt: GrcCarrierV1,
    pub url: String,
    pub hash: String,
    pub evidence: tempdir::Dir,
    pub stopped: bool,
}

pub mod tempdir {
    pub struct Dir(pub std::path::PathBuf);
    impl Dir {
        pub fn new() -> Self {
            static N: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
            let p = std::env::temp_dir().join(format!(
                "rs-net-test-{}-{}",
                std::process::id(),
                N.fetch_add(1, std::sync::atomic::Ordering::Relaxed)
            ));
            std::fs::create_dir_all(&p).unwrap();
            Dir(p)
        }
    }
    impl Drop for Dir {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.0);
        }
    }
}

pub fn gzip(b: &[u8]) -> Vec<u8> {
    use std::io::Write;
    let mut e = flate2::write::GzEncoder::new(Vec::new(), flate2::Compression::default());
    e.write_all(b).unwrap();
    e.finish().unwrap()
}

pub fn body(n: usize, seed: u8) -> Vec<u8> {
    (0..n).map(|i| (i as u8).wrapping_mul(31).wrapping_add(seed)).collect()
}

impl Harness {
    pub fn start(o: Opts) -> Harness {
        let evidence = tempdir::Dir::new();
        let mut config: HashMap<String, CString> = HashMap::new();
        let mut set = |k: &str, v: &str| {
            config.insert(k.to_string(), CString::new(v).unwrap());
        };
        set("wt_listen", "127.0.0.1:0");
        set("path", "/render-stream");
        set("subprotocols", "render-stream.13,render-stream.7,render-stream.6");
        set("hello_token_subprotocols", "render-stream.7,render-stream.13");
        set("max_inbound_text", "4096");
        set("evidence_dir", evidence.0.to_str().unwrap());
        for (k, v) in &o.extra {
            set(k, v);
        }
        let mut resources = HashMap::new();
        let a = Arc::new(body(300_000, 7));
        resources.insert(HASH_A.to_string(), (a.clone(), Some(Arc::new(gzip(&a)))));
        resources.insert(HASH_B.to_string(), (Arc::new(body(10, 9)), None));
        resources.insert(HASH_Z.to_string(), (Arc::new(body(200_000, 3)), None));
        resources.insert(HASH_S.to_string(), (Arc::new(body(1000, 5)), None));
        let zstd = HashMap::from([(HASH_Z.to_string(), Arc::new(body(5000, 11)))]);
        let fake = Box::new(Fake {
            config,
            token: o.token,
            origins: o.origins,
            cap: o.cap,
            track_cap: o.track_cap,
            track_slots: Mutex::new(HashSet::new()),
            admits: Mutex::new(vec![]),
            resources,
            zstd,
            lookups: Mutex::new(vec![]),
            events: Mutex::new(vec![]),
            slots: Mutex::new(HashSet::new()),
            outstanding: AtomicI64::new(0),
            logs: Mutex::new(vec![]),
            clock_us: std::sync::atomic::AtomicU64::new(1000),
        });
        let host = Box::new(GrcCarrierHostV1 {
            abi_version: GRC_CARRIER_ABI_VERSION,
            size: o.host_size.unwrap_or(std::mem::size_of::<GrcCarrierHostV1>() as u32),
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
        });
        let module = unsafe { &*render_stream_net::grc_net_module_v1() };
        assert_eq!(module.abi_version, GRC_NET_MODULE_ABI_VERSION);
        assert_eq!(module.carrier_abi_version, GRC_CARRIER_ABI_VERSION);
        let mut vt = std::mem::MaybeUninit::<GrcCarrierV1>::zeroed();
        let mut err = [0 as c_char; 256];
        assert_eq!(unsafe { (module.wt_create)(vt.as_mut_ptr(), err.as_mut_ptr(), err.len()) }, 1);
        let vt = unsafe { vt.assume_init() };
        assert_eq!(unsafe { CStr::from_ptr(vt.name) }.to_str().unwrap(), "wt");
        let ok = unsafe { (vt.start)(vt.self_, &*host, err.as_mut_ptr(), err.len()) };
        assert_eq!(ok, 1, "start: {}", unsafe { CStr::from_ptr(err.as_ptr()) }.to_string_lossy());
        let info = info_of(module, &vt);
        let hash = std::fs::read_to_string(evidence.0.join("live-cert-sha256")).unwrap();
        assert_eq!(hash, format!("{}\n", cstr(&info.cert_sha256)), "live-cert-sha256 is wt_info's hash");
        let url = format!("https://127.0.0.1:{}/render-stream?protocol={SP}", info.port);
        Harness { fake, host, vt, url, hash: hash.trim().to_string(), evidence, stopped: false }
    }

    pub fn info(&self) -> GrcNetWtInfoV1 {
        info_of(unsafe { &*render_stream_net::grc_net_module_v1() }, &self.vt)
    }

    pub fn events(&self) -> Vec<Ev> {
        self.fake.events.lock().unwrap().clone()
    }

    pub fn wait<T>(&self, what: &str, mut f: impl FnMut(&[Ev]) -> Option<T>) -> T {
        let deadline = Instant::now() + Duration::from_secs(10);
        loop {
            if let Some(t) = f(&self.events()) {
                return t;
            }
            assert!(Instant::now() < deadline, "timed out waiting for {what}; events: {:?}", self.events());
            std::thread::sleep(Duration::from_millis(5));
        }
    }

    pub fn wait_opened(&self, n: usize) -> u32 {
        self.wait("opened", |e| {
            e.iter()
                .filter_map(|e| match e {
                    Ev::Opened { local, .. } => Some(*local),
                    _ => None,
                })
                .nth(n)
        })
    }

    pub fn wait_closed(&self, local: u32) -> (u16, String) {
        self.wait("closed", |e| {
            e.iter().find_map(|e| match e {
                Ev::Closed { local: l, code, reason } if *l == local => Some((*code, reason.clone())),
                _ => None,
            })
        })
    }

    /// The first per-session statistics line (`debug_stats_ms` must be set).
    pub fn wait_stats(&self) -> String {
        let mut found = None;
        self.wait("a stats line", |_| {
            found = self.fake.logs.lock().unwrap().iter().find(|l| l.starts_with("wt: stats ")).cloned();
            found.clone()
        });
        found.unwrap()
    }

    pub fn texts(&self, local: u32) -> Vec<String> {
        self.events()
            .into_iter()
            .filter_map(|e| match e {
                Ev::Text { local: l, text } if l == local => Some(text),
                _ => None,
            })
            .collect()
    }

    pub fn buf(&self, bytes: Vec<u8>) -> GrcBuf {
        self.fake.outstanding.fetch_add(1, Ordering::AcqRel);
        let (data, len) = (bytes.as_ptr(), bytes.len());
        GrcBuf { data, len, owner: Box::into_raw(Box::new(Owner::Msg(bytes))) as *mut c_void }
    }

    pub fn send(&self, local: u32, bytes: Vec<u8>) -> bool {
        let b = self.buf(bytes);
        unsafe { (self.vt.send_binary)(self.vt.self_, local, b) == 1 }
    }

    pub fn send_text(&self, local: u32, text: &str) -> bool {
        let b = self.buf(text.as_bytes().to_vec());
        unsafe { (self.vt.send_text)(self.vt.self_, local, b) == 1 }
    }

    pub fn close(&self, local: u32, code: u16, reason: &str) {
        unsafe { (self.vt.close)(self.vt.self_, local, code, reason.as_ptr() as *const c_char, reason.len()) }
    }

    pub fn stop(&mut self) {
        if !self.stopped {
            self.stopped = true;
            unsafe { (self.vt.stop)(self.vt.self_) };
            assert_eq!(self.fake.outstanding.load(Ordering::Acquire), 0, "every host buffer released by stop()");
        }
    }
}

impl Drop for Harness {
    fn drop(&mut self) {
        if !std::thread::panicking() {
            self.stop();
        } else if !self.stopped {
            unsafe { (self.vt.stop)(self.vt.self_) };
        }
        unsafe { (self.vt.destroy)(self.vt.self_) };
        let _ = (&self.host, &self.evidence);
    }
}

pub fn cstr(a: &[c_char]) -> String {
    unsafe { CStr::from_ptr(a.as_ptr()) }.to_string_lossy().into_owned()
}

pub fn info_of(module: &GrcNetModuleV1, vt: &GrcCarrierV1) -> GrcNetWtInfoV1 {
    let mut info = GrcNetWtInfoV1::default();
    assert_eq!(unsafe { (module.wt_info)(vt.self_, &mut info) }, 1);
    info
}

// ------------------------------------------------------------------------------ impaired path (CAR10)

/// A UDP forwarder between a QUIC client and the carrier that drops, delays and (through the
/// delay jitter) reorders datagrams in both directions, seeded so a run is repeatable. QUIC does
/// not mind a forwarder: the client connects to the proxy's port and pins the certificate hash.
pub mod impair {
    use std::net::SocketAddr;
    use std::sync::atomic::{AtomicU64, Ordering};
    use std::sync::Arc;
    use std::time::Duration;
    use tokio::net::UdpSocket;

    #[derive(Clone, Copy, Debug)]
    pub struct Profile {
        /// Per-datagram drop probability, per mille.
        pub loss_pm: u32,
        /// Base one-way delay and uniform jitter on top of it, microseconds.
        pub delay_us: u64,
        pub jitter_us: u64,
        pub seed: u64,
    }

    #[derive(Default)]
    pub struct Counts {
        pub forwarded: AtomicU64,
        pub dropped: AtomicU64,
    }

    struct Rng(u64);
    impl Rng {
        fn next(&mut self) -> u64 {
            // xorshift64*
            self.0 ^= self.0 >> 12;
            self.0 ^= self.0 << 25;
            self.0 ^= self.0 >> 27;
            self.0.wrapping_mul(0x2545_f491_4f6c_dd1d)
        }
    }

    /// Starts the forwarder to `server`; returns its client-facing address.
    pub async fn start(server: SocketAddr, p: Profile, counts: Arc<Counts>) -> SocketAddr {
        let front = Arc::new(UdpSocket::bind("127.0.0.1:0").await.unwrap());
        let back = Arc::new(UdpSocket::bind("127.0.0.1:0").await.unwrap());
        let addr = front.local_addr().unwrap();
        let client: Arc<std::sync::Mutex<Option<SocketAddr>>> = Arc::new(std::sync::Mutex::new(None));
        let pump = |from: Arc<UdpSocket>, to: Arc<UdpSocket>, upstream: bool, seed: u64| {
            let client = client.clone();
            let counts = counts.clone();
            async move {
                let mut rng = Rng(seed | 1);
                let mut buf = vec![0u8; 65536];
                loop {
                    let Ok((n, peer)) = from.recv_from(&mut buf).await else { return };
                    let dest = if upstream {
                        *client.lock().unwrap() = Some(peer);
                        server
                    } else {
                        match *client.lock().unwrap() {
                            Some(c) => c,
                            None => continue,
                        }
                    };
                    if (rng.next() % 1000) < u64::from(p.loss_pm) {
                        counts.dropped.fetch_add(1, Ordering::Relaxed);
                        continue;
                    }
                    counts.forwarded.fetch_add(1, Ordering::Relaxed);
                    let d = p.delay_us + if p.jitter_us > 0 { rng.next() % p.jitter_us } else { 0 };
                    let data = buf[..n].to_vec();
                    let to = to.clone();
                    tokio::spawn(async move {
                        tokio::time::sleep(Duration::from_micros(d)).await;
                        let _ = to.send_to(&data, dest).await;
                    });
                }
            }
        };
        tokio::spawn(pump(front.clone(), back.clone(), true, p.seed));
        tokio::spawn(pump(back, front, false, p.seed.rotate_left(17) ^ 0x9e37_79b9));
        addr
    }
}

pub fn env_u64(k: &str, d: u64) -> u64 {
    std::env::var(k).ok().and_then(|v| v.parse().ok()).unwrap_or(d)
}

pub fn wifi_profile() -> impair::Profile {
    impair::Profile {
        loss_pm: env_u64("RS_NET_IMPAIR_LOSS_PM", 30) as u32,
        delay_us: env_u64("RS_NET_IMPAIR_DELAY_US", 2000),
        jitter_us: env_u64("RS_NET_IMPAIR_JITTER_US", 6000),
        seed: env_u64("RS_NET_IMPAIR_SEED", 0x00c0_ffee),
    }
}

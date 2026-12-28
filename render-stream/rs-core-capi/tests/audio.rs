//! The audio track's C ABI, over WebTransport against the real `wt` carrier and the fake host of
//! rs-net's tests, and over a WebSocket against a server in this process. Both hosts speak
//! `render-stream-audio/1` here. The tests take turns: the shutdown and the thread count are
//! process-wide.

#[path = "../../rs-net/tests/common/mod.rs"]
mod common;
#[path = "audio/paced.rs"]
mod paced;

use common::{Ev, Harness, Opts, TOKEN};
use render_stream_audio::{
    encode_block, key_id, BlockContext, BlockHeader, BlockKind, KeyId, FLAG_FIRST, FLAG_LAST,
};
use render_stream_net::abi::{MEDIA_CONTROL, MEDIA_END_GROUP, MEDIA_LANE, MEDIA_TAKE, MEDIA_TEXT};
use rs_core_capi::audio::*;
use std::alloc::{GlobalAlloc, Layout, System};
use std::cell::Cell;
use std::io::{ErrorKind, Read, Write};
use std::net::{TcpListener, TcpStream, UdpSocket};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{mpsc, Arc, Mutex, MutexGuard, PoisonError};
use std::time::{Duration, Instant};
use tokio_tungstenite::tungstenite::handshake::derive_accept_key;
use tokio_tungstenite::tungstenite::protocol::{CloseFrame, Role};
use tokio_tungstenite::tungstenite::{Error as WsError, Message, WebSocket};

const AUDIO_SP: &str = "render-stream-audio.1";
const SP24: &str = "render-stream.24";
const CREDENTIAL: &str = "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd";
const BANK: &str = "000102030405060708090a0b0c0d0e0f";
const TAKE_HASH: &str = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
/// The digest of `wav(9600)`, which the client checks the body against.
const SAMPLE_HASH: &str = "ea1e4f9be998c1a4724448a0de0c5b859b6031d1bda9cba0e23c6a7de90500cc";
const KEY: &str = "event:/test/ui/click";
const RATE: u32 = 48_000;
/// The amplitude of the PCM the host sends, and what a mix of it reaches.
const LEVEL: i16 = 8000;
const HEARD: f32 = 0.2;
/// The host's capture clock when it says `track-ready`.
const CAPTURE_US: u64 = 5_000_000;

// ------------------------------------------------------------------------------ allocations

/// Counts what the thread that asked for it allocates.
struct Counting;

static ALLOCATIONS: AtomicUsize = AtomicUsize::new(0);
thread_local!(static COUNT: Cell<bool> = const { Cell::new(false) });

fn note() {
    if COUNT.try_with(Cell::get).unwrap_or(false) {
        ALLOCATIONS.fetch_add(1, Ordering::Relaxed);
    }
}

unsafe impl GlobalAlloc for Counting {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        note();
        System.alloc(layout)
    }
    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        note();
        System.dealloc(ptr, layout)
    }
    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, size: usize) -> *mut u8 {
        note();
        System.realloc(ptr, layout, size)
    }
}

#[global_allocator]
static ALLOCATOR: Counting = Counting;

// ------------------------------------------------------------------------------ the C ABI

fn serial() -> MutexGuard<'static, ()> {
    static SERIAL: Mutex<()> = Mutex::new(());
    SERIAL.lock().unwrap_or_else(PoisonError::into_inner)
}

/// A handle, freed at the end of its scope.
struct Track(*mut RscAudio);

impl Track {
    fn new() -> Self {
        Self(rsc_audio_new())
    }

    fn open_with(
        &self,
        url: &str,
        hashes: &str,
        timeout_ms: u32,
        prefix: &str,
        credential: &str,
        view_token: &str,
    ) -> bool {
        unsafe {
            rsc_audio_open(
                self.0,
                url.as_ptr(),
                url.len(),
                hashes.as_ptr(),
                hashes.len(),
                timeout_ms,
                prefix.as_ptr(),
                prefix.len(),
                credential.as_ptr(),
                credential.len(),
                view_token.as_ptr(),
                view_token.len(),
                RATE,
            ) == 1
        }
    }

    fn open(&self, host: &Host) {
        assert!(
            self.open_with(&host.url(), &host.h.hash, 0, "", CREDENTIAL, TOKEN),
            "{}",
            self.reason()
        );
    }

    fn open_websocket_with(
        &self,
        url: &str,
        resource_base: &str,
        timeout_ms: u32,
        authorities_pem: &str,
        credential: &str,
        view_token: &str,
    ) -> bool {
        unsafe {
            rsc_audio_open_websocket(
                self.0,
                url.as_ptr(),
                url.len(),
                resource_base.as_ptr(),
                resource_base.len(),
                timeout_ms,
                authorities_pem.as_ptr(),
                authorities_pem.len(),
                credential.as_ptr(),
                credential.len(),
                view_token.as_ptr(),
                view_token.len(),
                RATE,
            ) == 1
        }
    }

    fn open_websocket(&self, host: &WsHost) {
        assert!(
            self.open_websocket_with(&host.url(), &host.base(), 0, "", CREDENTIAL, TOKEN),
            "{}",
            self.reason()
        );
    }

    fn poll(&self) {
        unsafe { rsc_audio_poll(self.0) }
    }

    fn state(&self) -> i32 {
        unsafe { rsc_audio_state(self.0) }
    }

    fn reason(&self) -> String {
        let mut len = 0;
        let p = unsafe { rsc_audio_reason(self.0, &mut len) };
        String::from_utf8(unsafe { std::slice::from_raw_parts(p, len) }.to_vec()).unwrap()
    }

    fn counters(&self) -> RscAudioCounters {
        let mut out = RscAudioCounters::default();
        unsafe { rsc_audio_counters(self.0, &mut out) };
        out
    }

    /// (lane, epoch, block, outcome) of each block reported since the last call.
    fn lane_reports(&self) -> Vec<[i64; 4]> {
        let mut len = 0;
        let p = unsafe { rsc_audio_take_lane_reports(self.0, &mut len) };
        let words = unsafe { std::slice::from_raw_parts(p, len) };
        words.chunks(4).map(|w| w.try_into().unwrap()).collect()
    }

    fn volume(&self, volume: f64) {
        unsafe { rsc_audio_set_volume(self.0, volume) }
    }

    fn close(&self) {
        unsafe { rsc_audio_close(self.0) }
    }

    fn render(&self) -> Option<Playback> {
        let r = unsafe { rsc_audio_take_render(self.0) };
        (!r.is_null()).then_some(Playback(r))
    }

    /// Polls until the track is in `state`.
    fn wait(&self, state: i32) {
        wait(&format!("state {state}"), || {
            self.poll();
            self.state() == state
        });
    }
}

impl Drop for Track {
    fn drop(&mut self) {
        unsafe { rsc_audio_free(self.0) }
    }
}

/// A render side, given back at the end of its scope.
struct Playback(*mut RscAudioRender);

// One thread at a time uses a render side: the tests lend it to the one that mixes.
unsafe impl Sync for Playback {}

impl Playback {
    fn mix(&self, out: &mut [f32]) {
        unsafe { rsc_audio_render_mix(self.0, out.as_mut_ptr(), out.len() / 2) }
    }

    /// The loudest of the next 10 ms, mixed at the pace of an output.
    fn peak(&self) -> f32 {
        let mut out = [0.0f32; 2 * 480];
        self.mix(&mut out);
        std::thread::sleep(Duration::from_millis(10));
        out.iter().fold(0.0, |peak, s| peak.max(s.abs()))
    }

    fn hears(&self) -> f32 {
        let mut heard = 0.0;
        wait("sound", || {
            heard = self.peak();
            heard > HEARD / 4.0
        });
        // The rest of what is sounding.
        for _ in 0..5 {
            heard = heard.max(self.peak());
        }
        heard
    }

    fn loudest(&self, mixes: usize) -> f32 {
        (0..mixes).fold(0.0, |loudest, _| self.peak().max(loudest))
    }
}

impl Drop for Playback {
    fn drop(&mut self) {
        unsafe { rsc_audio_render_free(self.0) }
    }
}

/// Stops a test's mixing thread when dropped: a failed assertion inside a thread scope would
/// otherwise leave the scope waiting for it.
struct Stop<'a>(&'a AtomicBool);

impl Drop for Stop<'_> {
    fn drop(&mut self) {
        self.0.store(true, Ordering::Release);
    }
}

fn wait(what: &str, mut ready: impl FnMut() -> bool) {
    let deadline = Instant::now() + Duration::from_secs(20);
    while !ready() {
        assert!(Instant::now() < deadline, "timed out: {what}");
        std::thread::sleep(Duration::from_millis(2));
    }
}

/// The names of the network threads of the audio client, by carrier.
const WT_THREAD: &str = "rs-wt-audio";
const WS_THREAD: &str = "rs-ws-audio";

/// Whether this process has `n` network threads of the audio client. Only Linux can tell;
/// elsewhere it is taken as so.
fn threads_are(n: usize) -> bool {
    named_are(&[WT_THREAD, WS_THREAD], n)
}

/// Whether `n` threads of this process have one of the names; as [`threads_are`].
fn named_are(names: &[&str], n: usize) -> bool {
    let Ok(tasks) = std::fs::read_dir("/proc/self/task") else {
        return true;
    };
    let found = tasks
        .filter_map(Result::ok)
        .filter_map(|t| std::fs::read_to_string(t.path().join("comm")).ok())
        .filter(|name| names.contains(&name.trim()))
        .count();
    found == n
}

/// The kernel marks a thread PF_EXITING before its joiner wakes, but can list it for a little
/// longer. Read both the name and exit state from the same stat record.
fn listed_threads(names: &[&str]) -> Vec<(String, u64)> {
    let mut listed = Vec::new();
    for task in std::fs::read_dir("/proc/self/task").expect("list process threads") {
        let task = task.expect("read process thread directory entry");
        let path = task.path().join("stat");
        let stat = match std::fs::read_to_string(&path) {
            Ok(stat) => stat,
            // ESRCH (3 on Linux) and NotFound mean the task disappeared while we read it.
            Err(err) if err.kind() == ErrorKind::NotFound || err.raw_os_error() == Some(3) => {
                continue;
            }
            Err(err) => panic!("read {path:?}: {err}"),
        };
        let malformed = || -> ! { panic!("malformed {path:?}: {stat:?}") };
        let (name, fields) = stat
            .split_once('(')
            .and_then(|(_, rest)| rest.rsplit_once(')'))
            .unwrap_or_else(|| malformed());
        let mut fields = fields.split_whitespace();
        let state = fields
            .next()
            .filter(|state| state.len() == 1)
            .unwrap_or_else(|| malformed());
        // After the state come ppid, pgrp, session, tty_nr and tpgid, then flags.
        let flags = fields
            .nth(5)
            .and_then(|flags| flags.parse::<u64>().ok())
            .unwrap_or_else(|| malformed());
        if names.contains(&name) {
            let tid = task.file_name();
            listed.push((format!("{name} (tid {tid:?}, state {state})"), flags));
        }
    }
    listed
}

fn assert_no_thread() {
    assert_no_named_threads(&[WT_THREAD, WS_THREAD]);
}

/// Linux and Android can list these tasks; elsewhere the check cannot be made and is taken as
/// successful.
fn assert_no_named_threads(names: &[&str]) {
    if !cfg!(any(target_os = "linux", target_os = "android")) {
        return;
    }
    const PF_EXITING: u64 = 0x4;
    let mut listed = listed_threads(names);
    let running: Vec<_> = listed
        .iter()
        .filter(|(_, flags)| flags & PF_EXITING == 0)
        .collect();
    assert!(running.is_empty(), "thread still running: {running:?}");

    let deadline = Instant::now() + Duration::from_secs(1);
    while !listed.is_empty() {
        assert!(
            Instant::now() < deadline,
            "threads still listed: {listed:?}"
        );
        std::thread::sleep(Duration::from_millis(2));
        listed = listed_threads(names);
    }
}

#[cfg(any(target_os = "linux", target_os = "android"))]
#[test]
fn thread_check_rejects_running_thread_and_accepts_joined_thread() {
    let _turn = serial();
    const NAME: &str = "audio test) x";
    let (ready, started) = mpsc::channel();
    let (stop, stopped) = mpsc::channel::<()>();
    let thread = std::thread::Builder::new()
        .name(NAME.into())
        .spawn(move || {
            ready.send(()).unwrap();
            let _ = stopped.recv();
        })
        .unwrap();
    started.recv().unwrap();
    let running = std::panic::catch_unwind(|| assert_no_named_threads(&[NAME]));
    drop(stop);
    thread.join().unwrap();
    let error = running.expect_err("the running thread should be rejected");
    let message = error.downcast_ref::<String>().unwrap();
    assert!(
        message.contains("thread still running") && message.contains(NAME),
        "{message}"
    );
    assert_no_named_threads(&[NAME]);
}

/// A server that never answers.
fn silent() -> (UdpSocket, String) {
    let socket = UdpSocket::bind("127.0.0.1:0").unwrap();
    let url = format!("https://127.0.0.1:{}/", socket.local_addr().unwrap().port());
    (socket, url)
}

fn any_hash() -> String {
    "ab".repeat(32)
}

// ------------------------------------------------------------------------------ the host

fn pcm(frames: usize) -> Vec<u8> {
    (0..frames * 2).flat_map(|_| LEVEL.to_le_bytes()).collect()
}

fn wav(frames: usize) -> Vec<u8> {
    let data = frames as u32 * 4;
    let mut out = b"RIFF".to_vec();
    out.extend((36 + data).to_le_bytes());
    out.extend(b"WAVEfmt ");
    out.extend(16u32.to_le_bytes());
    out.extend(1u16.to_le_bytes());
    out.extend(2u16.to_le_bytes());
    out.extend(RATE.to_le_bytes());
    out.extend((RATE * 4).to_le_bytes());
    out.extend(4u16.to_le_bytes());
    out.extend(16u16.to_le_bytes());
    out.extend(b"data");
    out.extend(data.to_le_bytes());
    out.extend(pcm(frames));
    out
}

/// Where a host's script stands.
struct Script {
    ready_at: Instant,
    lane_block: u32,
}

impl Script {
    fn new() -> Self {
        Self {
            ready_at: Instant::now(),
            lane_block: 0,
        }
    }
}

/// What a host of either carrier says to its current audio session.
trait AudioHost {
    fn script(&mut self) -> &mut Script;
    /// Opens `track` against this host.
    fn open(&self, track: &Track);
    /// Sessions that have opened.
    fn opened(&self) -> usize;
    /// Ends the current session.
    fn hang_up(&self, code: u16, reason: &str);
    /// The current session's first `have`: all the takes it held as it joined.
    fn has(&self) -> String;
    /// The close the current session's client sent.
    fn closed(&self) -> (u16, String);
    /// Waits for the next session and its hello.
    fn accept(&mut self) -> String;
    fn say(&self, text: &str);
    /// A block, or with [`MEDIA_CONTROL`] a text that goes where the blocks go.
    fn media(&self, class: u8, group: u32, flags: u32, bytes: Vec<u8>);

    fn event(&self, kind: &str, members: &str) {
        self.say(&format!(r#"{{"type":"{kind}","t":10,"s":20,{members}}}"#));
    }

    /// The handshake and an empty snapshot with one lane.
    fn serve(&mut self) -> String {
        let hello = self.accept();
        let lane = r#"{"id":1,"name":"synthetic","group":"SFX"}"#;
        self.script().ready_at = Instant::now();
        self.say(&format!(
            r#"{{"type":"track-ready","protocol":"render-stream-audio/1","source":1,"kind":"audio","format":"gsw-audio/1","down_format":null,"keepalive_ms":5000,"max_message_bytes":65536,"rate":{{"messages_per_second":100,"burst":100}},"audio":{{"clock_us":{CAPTURE_US},"rate":48000,"lane_block_frames":512,"codec":"pcm16","godot":true,"fmod":true,"lanes":[{lane}]}}}}"#
        ));
        self.event(
            "audio-state",
            &format!(
                r#""godot":{{"buses":[],"voices":[]}},"fmod":{{"bankset":"{BANK}","groups":{{}},"lanes":[{lane}]}}"#
            ),
        );
        hello
    }

    fn cue(&self) {
        let id = key_id(KEY).unwrap();
        self.event(
            "cue",
            &format!(
                r#""key_id":"{id}","key":"{KEY}","kind":"oneshot","group":"SFX","pitch":1,"volume":1"#
            ),
        );
    }

    /// A whole take of `KEY`, four blocks long.
    fn take(&self, stream: u32) {
        let id: KeyId = key_id(KEY).unwrap();
        let start = format!(
            r#"{{"type":"take-start","t":10,"s":20,"key_id":"{id}","stream":{stream},"frames":2048,"bankset":"{BANK}"}}"#
        );
        self.media(MEDIA_CONTROL, 0, MEDIA_TEXT, start.into_bytes());
        for block in 0..4 {
            let header = BlockHeader {
                kind: BlockKind::Take,
                flags: match block {
                    0 => FLAG_FIRST,
                    3 => FLAG_LAST,
                    _ => 0,
                },
                lane: 0,
                stream,
                block,
                frames: 512,
                made_us: CAPTURE_US,
                due_us: CAPTURE_US + u64::from(block) * 10_666,
                sent_us: CAPTURE_US,
            };
            let bytes = encode_block(&header, &pcm(512), &BlockContext::default()).unwrap();
            let flags = if block == 3 { MEDIA_END_GROUP } else { 0 };
            self.media(MEDIA_TAKE, stream, flags, bytes);
        }
        self.event(
            "take-ready",
            &format!(r#""key_id":"{id}","stream":{stream},"hash":"{TAKE_HASH}""#),
        );
    }

    /// The lane's next block, due `ahead` from now.
    fn lane(&mut self, ahead: Duration) {
        let since_ready = self.script().ready_at.elapsed();
        self.lane_due(CAPTURE_US + (since_ready + ahead).as_micros() as u64);
    }

    /// The lane's next block, due at `due_us` on the host's clock.
    fn lane_due(&mut self, due_us: u64) {
        let header = BlockHeader {
            kind: BlockKind::Lane,
            flags: 0,
            lane: 1,
            stream: 1,
            block: self.script().lane_block,
            frames: 512,
            made_us: due_us,
            due_us,
            sent_us: due_us,
        };
        self.script().lane_block += 1;
        let bytes = encode_block(&header, &pcm(512), &BlockContext::default()).unwrap();
        self.media(MEDIA_LANE, 1, 0, bytes);
    }
}

/// The fake host and its current audio session.
struct Host {
    h: Harness,
    local: u32,
    sessions: usize,
    script: Script,
}

impl Host {
    fn start() -> Self {
        let mut h = Harness::start(Opts {
            token: TOKEN.into(),
            track_cap: 16,
            extra: vec![
                ("subprotocols", SP24.into()),
                ("hello_token_subprotocols", SP24.into()),
                ("track_subprotocols", AUDIO_SP.into()),
            ],
            ..Default::default()
        });
        // Before the first connection, which is the first reader.
        let sample = std::sync::Arc::new(wav(9600));
        h.fake
            .resources
            .insert(SAMPLE_HASH.to_string(), (sample, None));
        Self {
            h,
            local: 0,
            sessions: 0,
            script: Script::new(),
        }
    }

    fn url(&self) -> String {
        format!(
            "https://127.0.0.1:{}/render-stream?protocol={AUDIO_SP}",
            self.h.info().port
        )
    }
}

impl AudioHost for Host {
    fn script(&mut self) -> &mut Script {
        &mut self.script
    }

    fn open(&self, track: &Track) {
        track.open(self);
    }

    fn opened(&self) -> usize {
        self.h
            .events()
            .iter()
            .filter(|e| matches!(e, Ev::Opened { .. }))
            .count()
    }

    fn hang_up(&self, code: u16, reason: &str) {
        self.h.close(self.local, code, reason);
    }

    fn has(&self) -> String {
        first_have(self.h.texts(self.local))
    }

    fn closed(&self) -> (u16, String) {
        self.h.wait_closed(self.local)
    }

    fn accept(&mut self) -> String {
        self.local = self.h.wait_opened(self.sessions);
        self.sessions += 1;
        let local = self.local;
        self.h
            .wait("the hello", |_| self.h.texts(local).first().cloned())
    }

    fn say(&self, text: &str) {
        assert!(self.h.send_text(self.local, text), "send {text}");
    }

    fn media(&self, class: u8, group: u32, flags: u32, bytes: Vec<u8>) {
        let buf = self.h.buf(bytes);
        let send = self.h.vt.send_media.expect("media ABI tail");
        assert_eq!(
            unsafe { send(self.h.vt.self_, self.local, class, group, flags, 0, buf) },
            1
        );
    }
}

fn first_have(texts: Vec<String>) -> String {
    texts
        .into_iter()
        .find(|t| t.contains(r#""type":"have""#) && t.contains(r#""reset":true"#))
        .unwrap_or_default()
}

// ------------------------------------------------------------------------------ the WebSocket host

/// What the host asks of the thread of one WebSocket session.
enum Out {
    Message(Message),
    Close(u16, String),
}

#[derive(Default)]
struct Heard {
    texts: Vec<String>,
    /// The close frame the client sent.
    close: Option<(u16, String)>,
}

#[derive(Clone)]
struct WsSession {
    out: mpsc::Sender<Out>,
    heard: Arc<Mutex<Heard>>,
}

/// What the server's threads share.
#[derive(Default)]
struct Served {
    sessions: Mutex<Vec<WsSession>>,
    /// The path and the `Authorization` of each asset request.
    requests: Mutex<Vec<(String, String)>>,
    /// When set, the asset is served by the test's steps.
    paced: Mutex<Option<paced::Paced>>,
}

/// A server of the host's WebSocket carriage: sessions on `/render-stream`, assets on the same
/// port under `/base`.
struct WsHost {
    port: u16,
    served: Arc<Served>,
    sessions: usize,
    current: Option<WsSession>,
    script: Script,
}

impl WsHost {
    fn start() -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let served = Arc::new(Served::default());
        let shared = served.clone();
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let (stream, shared) = (stream.unwrap(), shared.clone());
                std::thread::spawn(move || answer(stream, &shared));
            }
        });
        Self {
            port,
            served,
            sessions: 0,
            current: None,
            script: Script::new(),
        }
    }

    fn url(&self) -> String {
        format!("ws://127.0.0.1:{}/render-stream", self.port)
    }

    fn base(&self) -> String {
        format!("http://127.0.0.1:{}/base", self.port)
    }

    fn session(&self) -> &WsSession {
        self.current.as_ref().expect("a session")
    }

    fn texts(&self) -> Vec<String> {
        self.session().heard.lock().unwrap().texts.clone()
    }
}

impl AudioHost for WsHost {
    fn script(&mut self) -> &mut Script {
        &mut self.script
    }

    fn open(&self, track: &Track) {
        track.open_websocket(self);
    }

    fn opened(&self) -> usize {
        self.served.sessions.lock().unwrap().len()
    }

    fn hang_up(&self, code: u16, reason: &str) {
        let close = Out::Close(code, reason.to_string());
        assert!(self.session().out.send(close).is_ok(), "close");
    }

    fn has(&self) -> String {
        first_have(self.texts())
    }

    fn closed(&self) -> (u16, String) {
        let mut close = None;
        wait("the client's close", || {
            close = self.session().heard.lock().unwrap().close.clone();
            close.is_some()
        });
        close.unwrap()
    }

    fn accept(&mut self) -> String {
        wait("a session", || self.opened() > self.sessions);
        self.current = Some(self.served.sessions.lock().unwrap()[self.sessions].clone());
        self.sessions += 1;
        wait("the hello", || !self.texts().is_empty());
        self.texts().remove(0)
    }

    fn say(&self, text: &str) {
        let text = Out::Message(Message::text(text));
        assert!(self.session().out.send(text).is_ok(), "send");
    }

    fn media(&self, class: u8, _: u32, _: u32, bytes: Vec<u8>) {
        if class == MEDIA_CONTROL {
            self.say(std::str::from_utf8(&bytes).unwrap());
        } else {
            let block = Out::Message(Message::binary(bytes));
            assert!(self.session().out.send(block).is_ok(), "send");
        }
    }
}

/// One connection: an upgrade to a session, or an asset GET.
fn answer(mut stream: TcpStream, served: &Served) {
    let mut head = Vec::new();
    let mut byte = [0u8];
    while !head.ends_with(b"\r\n\r\n") {
        if !matches!(stream.read(&mut byte), Ok(1)) {
            return;
        }
        head.push(byte[0]);
    }
    let head = String::from_utf8(head).unwrap();
    let path = head.split(' ').nth(1).unwrap_or_default().to_string();
    let header = |name: &str| {
        head.lines()
            .filter_map(|line| line.split_once(':'))
            .find(|(n, _)| n.eq_ignore_ascii_case(name))
            .map_or("", |(_, value)| value.trim())
    };
    if let Some(key) = Some(header("sec-websocket-key")).filter(|key| !key.is_empty()) {
        if !path
            .split('?')
            .next()
            .unwrap_or_default()
            .ends_with("/render-stream")
        {
            let _ = stream.write_all(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n");
            return;
        }
        assert_eq!(header("sec-websocket-protocol"), AUDIO_SP);
        let accept = derive_accept_key(key.as_bytes());
        let switch = format!(
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: {accept}\r\nSec-WebSocket-Protocol: {AUDIO_SP}\r\n\r\n"
        );
        if stream.write_all(switch.as_bytes()).is_err() {
            return;
        }
        let (out, commands) = mpsc::channel();
        let heard = Arc::new(Mutex::new(Heard::default()));
        served.sessions.lock().unwrap().push(WsSession {
            out,
            heard: heard.clone(),
        });
        speak(stream, &commands, &heard);
        return;
    }
    let wanted = format!("/base/resources/sha256/{SAMPLE_HASH}");
    let authorization = header("authorization").to_string();
    served
        .requests
        .lock()
        .unwrap()
        .push((path.clone(), authorization));
    if path == wanted {
        let paced = served.paced.lock().unwrap().clone();
        if let Some(paced) = paced {
            return paced.http(stream);
        }
    }
    let body = if path == wanted {
        wav(9600)
    } else {
        Vec::new()
    };
    let status = if path == wanted {
        "200 OK"
    } else {
        "404 Not Found"
    };
    let reply = format!(
        "HTTP/1.1 {status}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n",
        body.len()
    );
    let _ = stream.write_all(reply.as_bytes());
    let _ = stream.write_all(&body);
}

/// The session's thread: it sends what the host asks and keeps what the client says, until the
/// connection ends.
fn speak(stream: TcpStream, commands: &mpsc::Receiver<Out>, heard: &Mutex<Heard>) {
    // A read gives up soon, so that what the host asks goes out.
    stream
        .set_read_timeout(Some(Duration::from_millis(2)))
        .unwrap();
    let mut socket = WebSocket::from_raw_socket(stream, Role::Server, None);
    loop {
        while let Ok(command) = commands.try_recv() {
            let sent = match command {
                Out::Message(message) => socket.send(message),
                Out::Close(code, reason) => socket.close(Some(CloseFrame {
                    code: code.into(),
                    reason: reason.into(),
                })),
            };
            if sent.is_err() {
                break;
            }
        }
        match socket.read() {
            Ok(Message::Text(text)) => heard.lock().unwrap().texts.push(text.to_string()),
            Ok(Message::Close(frame)) => {
                let mut heard = heard.lock().unwrap();
                heard.close = frame.map(|f| (f.code.into(), f.reason.as_str().to_string()));
            }
            Ok(_) => {}
            Err(WsError::Io(e))
                if matches!(e.kind(), ErrorKind::WouldBlock | ErrorKind::TimedOut) => {}
            Err(_) => return,
        }
    }
}

// ------------------------------------------------------------------------------ tests

#[test]
fn an_open_track_plays_what_the_host_sends_at_the_volume_set() {
    let _turn = serial();
    let mut host = Host::start();
    let track = Track::new();
    assert_eq!(track.state(), STATE_CLOSED);
    assert!(track.render().is_none(), "no track, no render side");
    track.open(&host);
    assert_eq!(track.state(), STATE_CONNECTING);
    let hello = host.accept();
    assert!(hello.contains(CREDENTIAL), "{hello}");
    assert!(!hello.contains(TOKEN), "the view token stays off the track");
    assert!(!hello.contains("credit_bytes"), "{hello}");
    // The hello is answered below; accept() counted the session.
    host.sessions -= 1;
    host.serve();
    track.wait(STATE_PLAYING);
    assert_eq!(track.reason(), "");
    assert_eq!(track.counters().connections, 1);

    let playback = track.render().expect("the render side");
    assert!(track.render().is_none(), "one playback at a time");

    host.take(1);
    host.cue();
    let level = f32::from(LEVEL) / 32768.0;
    let heard = playback.hears();
    assert!((heard - level).abs() < 0.01, "take at {heard}");

    track.volume(0.0);
    // The gain moves there, and then nothing is left of the next cue.
    playback.loudest(10);
    host.cue();
    let muted = playback.loudest(30);
    assert!(muted < 0.001, "muted at {muted}");
    track.volume(0.5);
    playback.loudest(10);
    host.cue();
    let half = playback.hears();
    assert!((half - level / 2.0).abs() < 0.01, "half at {half}");

    // Given back, the render side goes to the next playback.
    drop(playback);
    let playback = track.render().expect("the render side again");
    track.volume(1.0);
    host.cue();
    playback.hears();

    track.close();
    assert_eq!(track.state(), STATE_CLOSED);
    assert_eq!(playback.loudest(3), 0.0, "silent at once");
    assert_eq!(host.closed(), (1000, "client-close".to_string()));
}

#[test]
fn lane_blocks_play_and_are_reported() {
    let _turn = serial();
    let mut host = Host::start();
    let track = Track::new();
    track.open(&host);
    host.serve();
    track.wait(STATE_PLAYING);
    let playback = track.render().expect("the render side");
    // Counting from before the first block: what a mix is handed, it takes without allocating.
    let stop = AtomicBool::new(false);
    let (heard, reports) = std::thread::scope(|scope| {
        let stopping = Stop(&stop);
        let mixing = scope.spawn(|| {
            let playback = &playback;
            let mut out = [0.0f32; 2 * 480];
            let mut heard = 0.0f32;
            while !stop.load(Ordering::Acquire) {
                COUNT.set(true);
                playback.mix(&mut out);
                COUNT.set(false);
                heard = out.iter().fold(heard, |peak, s| peak.max(s.abs()));
                std::thread::sleep(Duration::from_millis(10));
            }
            heard
        });
        host.take(1);
        host.cue();
        let mut reports = Vec::new();
        for _ in 0..100 {
            host.lane(Duration::from_millis(150));
            track.poll();
            reports.extend(track.lane_reports());
            std::thread::sleep(Duration::from_millis(10));
        }
        wait("the lane reports", || {
            // Reports are read when the session next has something to do.
            host.say("");
            std::thread::sleep(Duration::from_millis(20));
            reports.extend(track.lane_reports());
            reports.len() >= 100
        });
        drop(stopping);
        (mixing.join().unwrap(), reports)
    });
    assert!(heard > HEARD, "heard {heard}");
    assert_eq!(ALLOCATIONS.load(Ordering::Relaxed), 0, "a mix allocated");
    assert_eq!(reports.len(), 100);
    let blocks: Vec<i64> = reports.iter().map(|r| r[2]).collect();
    let mut sorted = blocks.clone();
    sorted.sort_unstable();
    assert_eq!(sorted, (0..100).collect::<Vec<_>>(), "each block once");
    let played = reports.iter().filter(|r| r[0] == 1 && r[3] == 0).count();
    assert!(played >= 90, "{played} of 100 played: {reports:?}");
    assert_eq!(track.counters().overflow_epochs, 0);
}

#[test]
fn the_sample_of_a_voice_is_fetched_with_the_view_token() {
    let _turn = serial();
    let mut host = Host::start();
    let track = Track::new();
    track.open(&host);
    host.serve();
    track.wait(STATE_PLAYING);
    let playback = track.render().expect("the render side");
    host.event(
        "sample",
        &format!(
            r#""id":1,"variants":[{{"codec":"wav","hash":"{SAMPLE_HASH}","bytes":38444}}],"channels":2,"rate":48000,"length_ms":200,"loop":{{"mode":"forward","begin":0,"end":9600}},"store":true"#
        ),
    );
    host.event(
        "start",
        r#""voice":1,"sample":1,"bus":0,"offset_s":0,"pitch":1,"volumes":[1,1,0,0,0,0,0,0]"#,
    );
    playback.hears();
    assert!(track.counters().sample_bytes > 0);
    let looked_up = host.h.fake.lookups.lock().unwrap().clone();
    assert!(looked_up.iter().any(|(hash, ..)| hash == SAMPLE_HASH));
    host.event("stop", r#""voice":1,"reason":"stop""#);
    playback.loudest(20);
    let stopped = playback.loudest(5);
    assert!(stopped < 0.001, "after the stop: {stopped}");
}

#[test]
fn a_lost_connection_is_made_again_by_poll_and_keeps_the_takes() {
    let _turn = serial();
    made_again_keeping_the_takes(Host::start());
}

#[test]
fn over_a_websocket_a_lost_connection_is_made_again_and_keeps_the_takes() {
    let _turn = serial();
    made_again_keeping_the_takes(WsHost::start());
}

fn made_again_keeping_the_takes(mut host: impl AudioHost) {
    let track = Track::new();
    host.open(&track);
    host.serve();
    track.wait(STATE_PLAYING);
    let playback = track.render().expect("the render side");
    host.take(1);
    host.cue();
    playback.hears();
    let id = key_id(KEY).unwrap().to_string();
    assert!(
        !host.has().contains(&id),
        "nothing held at first: {}",
        host.has()
    );

    host.hang_up(1001, "stream-ended");
    wait("waiting", || track.state() == STATE_WAITING);
    assert_eq!(track.reason(), "stream-ended");
    // Nothing but a poll starts the next connection.
    std::thread::sleep(Duration::from_millis(600));
    assert_eq!(host.opened(), 1);
    assert_eq!(track.state(), STATE_WAITING);
    track.poll();
    assert_eq!(track.state(), STATE_CONNECTING);
    host.serve();
    track.wait(STATE_PLAYING);
    assert_eq!(track.reason(), "");
    assert_eq!(track.counters().connections, 2);
    wait("the takes held", || host.has().contains(&id));
    // The take is not sent again, and the render side taken before plays it.
    host.cue();
    playback.hears();
}

#[test]
fn a_refusal_of_the_host_is_not_retried_and_names_no_token() {
    let _turn = serial();
    refused_for_good(Host::start());
}

#[test]
fn over_a_websocket_a_refusal_of_the_host_is_not_retried_and_names_no_token() {
    let _turn = serial();
    refused_for_good(WsHost::start());
}

fn refused_for_good(mut host: impl AudioHost) {
    let track = Track::new();
    host.open(&track);
    host.accept();
    host.say(&format!(
        r#"{{"type":"track-error","reason":"track-unauthorized","detail":"not {CREDENTIAL} nor {TOKEN}"}}"#
    ));
    host.hang_up(1008, "track-unauthorized");
    wait("given up", || track.state() == STATE_GIVEN_UP);
    assert_eq!(
        track.reason(),
        "track-unauthorized: not <token> nor <token>"
    );
    let until = Instant::now() + Duration::from_millis(800);
    while Instant::now() < until {
        track.poll();
        std::thread::sleep(Duration::from_millis(5));
    }
    assert_eq!(track.state(), STATE_GIVEN_UP);
    assert_eq!(host.opened(), 1, "one connection");
    assert_no_thread();
}

#[test]
fn a_connect_the_host_refuses_for_good_and_a_broken_host_give_up() {
    let _turn = serial();
    let mut host = Host::start();
    let track = Track::new();
    // No such path.
    let url = host.url().replace("/render-stream?", "/elsewhere?");
    assert!(track.open_with(&url, &host.h.hash, 0, "", CREDENTIAL, TOKEN));
    track.wait(STATE_GIVEN_UP);
    assert_eq!(track.reason(), "refused 404");

    track.open(&host);
    host.accept();
    host.say("not a track-ready");
    track.wait(STATE_GIVEN_UP);
    assert_eq!(track.reason(), "audio-protocol");
}

#[test]
fn a_connect_with_no_answer_is_tried_again_after_a_delay() {
    let _turn = serial();
    let (server, url) = silent();
    let track = Track::new();
    assert!(track.open_with(&url, &any_hash(), 100, "", CREDENTIAL, TOKEN));
    for _ in 0..2 {
        wait("waiting", || track.state() == STATE_WAITING);
        assert_eq!(track.reason(), "no answer");
        let lost = Instant::now();
        track.wait(STATE_CONNECTING);
        // The first delay is a quarter second, less a fifth.
        assert!(lost.elapsed() >= Duration::from_millis(150));
    }
    drop(server);
}

#[test]
fn an_open_that_cannot_start_is_refused_with_a_reason() {
    let _turn = serial();
    let track = Track::new();
    let hash = any_hash();
    let url = "https://127.0.0.1:9/";
    let refused = |url: &str, hashes: &str, prefix: &str, credential: &str, view: &str| {
        assert!(!track.open_with(url, hashes, 0, prefix, credential, view));
        assert_eq!(track.state(), STATE_CLOSED);
        let reason = track.reason();
        assert!(!reason.is_empty());
        assert!(
            !reason.contains(CREDENTIAL) && !reason.contains(TOKEN),
            "{reason}"
        );
        reason
    };
    refused("http://127.0.0.1:9/", &hash, "", CREDENTIAL, TOKEN);
    refused(url, "", "", CREDENTIAL, TOKEN);
    refused(url, &hash, "12", CREDENTIAL, TOKEN);
    refused(url, &hash, "", "", TOKEN);
    let same = refused(url, &hash, "", TOKEN, TOKEN);
    assert!(same.contains("view token"), "{same}");
    assert_no_thread();
}

#[test]
fn freeing_at_each_state_leaves_no_thread() {
    let _turn = serial();
    let mut host = Host::start();
    let (server, url) = silent();

    drop(Track::new());

    let connecting = Track::new();
    assert!(connecting.open_with(&url, &any_hash(), 0, "", CREDENTIAL, TOKEN));
    wait("the thread", || threads_are(1));
    drop(connecting);
    assert_no_thread();

    let playing = Track::new();
    playing.open(&host);
    host.serve();
    playing.wait(STATE_PLAYING);
    let playback = playing.render().expect("the render side");
    host.take(1);
    host.cue();
    playback.hears();
    let stop = AtomicBool::new(false);
    std::thread::scope(|scope| {
        // Freed while a playback mixes.
        let mixing = scope.spawn(|| {
            let playback = &playback;
            let mut out = [1.0f32; 2 * 480];
            while !stop.load(Ordering::Acquire) {
                playback.mix(&mut out);
            }
            playback.mix(&mut out);
            out.iter().all(|s| *s == 0.0)
        });
        drop(playing);
        stop.store(true, Ordering::Release);
        assert!(mixing.join().unwrap(), "silent without its track");
    });
    drop(playback);
    assert_no_thread();

    let waiting = Track::new();
    assert!(waiting.open_with(&url, &any_hash(), 50, "", CREDENTIAL, TOKEN));
    wait("waiting", || waiting.state() == STATE_WAITING);
    drop(waiting);

    let given_up = Track::new();
    let elsewhere = host.url().replace("/render-stream?", "/elsewhere?");
    assert!(given_up.open_with(&elsewhere, &host.h.hash, 0, "", CREDENTIAL, TOKEN));
    given_up.wait(STATE_GIVEN_UP);
    drop(given_up);

    let closed = Track::new();
    closed.open(&host);
    host.serve();
    closed.wait(STATE_PLAYING);
    let old = closed.render().expect("the render side");
    closed.close();
    closed.open(&host);
    host.serve();
    closed.wait(STATE_PLAYING);
    // The new track has its own render side; the old one is silent and goes nowhere.
    let new = closed.render().expect("the new track's render side");
    host.take(1);
    host.cue();
    new.hears();
    assert_eq!(old.loudest(3), 0.0);
    drop(old);
    drop(closed);
    drop(new);
    assert_no_thread();
    drop(server);
}

#[test]
fn shutdown_joins_every_thread_of_the_handles_still_alive() {
    let _turn = serial();
    let mut host = Host::start();
    let (server, url) = silent();
    let live = Track::new();
    live.open(&host);
    host.serve();
    live.wait(STATE_PLAYING);
    let playback = live.render().expect("the render side");
    let connecting = Track::new();
    assert!(connecting.open_with(&url, &any_hash(), 0, "", CREDENTIAL, TOKEN));
    wait("two threads", || threads_are(2));

    rsc_audio_shutdown();
    assert_no_thread();
    assert_eq!(live.state(), STATE_CLOSED);
    assert_eq!(connecting.state(), STATE_CLOSED);
    assert_eq!(playback.loudest(2), 0.0);
    assert_eq!(host.closed(), (1000, "client-close".to_string()));
    live.poll();
    assert_no_thread();
    drop(server);
}

/// Without a playback the render side is still mixed, so that commands do not back up into the
/// session's limit, at which it would reconnect.
#[test]
fn commands_do_not_back_up_while_no_playback_holds_the_render_side() {
    let _turn = serial();
    let mut host = Host::start();
    let track = Track::new();
    track.open(&host);
    host.serve();
    track.wait(STATE_PLAYING);
    // More than the render side's queue holds.
    for _ in 0..2000 {
        host.lane(Duration::from_millis(150));
    }
    wait("the backlog gone", || {
        track.poll();
        host.lane(Duration::from_millis(150));
        std::thread::sleep(Duration::from_millis(10));
        let counters = track.counters();
        counters.commands_pending == 0 && !track.lane_reports().is_empty()
    });
    assert_eq!(track.counters().overflow_epochs, 0);
    assert_eq!(track.counters().connections, 1);
}

#[test]
fn the_network_thread_delivers_while_the_owner_reads_and_sets() {
    let _turn = serial();
    let mut host = Host::start();
    let track = Track::new();
    track.open(&host);
    host.serve();
    track.wait(STATE_PLAYING);
    let playback = track.render().expect("the render side");
    let stop = AtomicBool::new(false);
    let delivered = std::thread::scope(|scope| {
        let stopping = Stop(&stop);
        let mixing = scope.spawn(|| {
            let playback = &playback;
            let mut out = [0.0f32; 2 * 128];
            while !stop.load(Ordering::Acquire) {
                playback.mix(&mut out);
                std::thread::sleep(Duration::from_millis(2));
            }
        });
        let mut delivered = 0;
        for read in 0..500u32 {
            host.lane(Duration::from_millis(100));
            if read % 50 == 0 {
                host.take(read / 50 + 1);
                host.cue();
            }
            track.poll();
            assert_eq!(track.state(), STATE_PLAYING, "{}", track.reason());
            assert_eq!(track.reason(), "");
            assert_eq!(track.counters().connections, 1);
            track.volume(if read % 2 == 0 { 0.5 } else { 1.0 });
            unsafe { rsc_audio_set_output_latency(track.0, 0.015) };
            delivered += track.lane_reports().len();
            std::thread::sleep(Duration::from_millis(2));
        }
        wait("the rest of the reports", || {
            host.say("");
            std::thread::sleep(Duration::from_millis(5));
            delivered += track.lane_reports().len();
            // The newest blocks are still waiting to be due.
            delivered >= 500 - 24
        });
        drop(stopping);
        mixing.join().unwrap();
        delivered
    });
    assert!(delivered <= 500, "{delivered}");
}

#[test]
fn lane_reports_the_owner_did_not_take_are_counted_as_lost() {
    // The reports the adapter keeps for the owner.
    const KEPT: usize = 4096;
    const SENT: usize = KEPT + 224;
    let _turn = serial();
    let mut host = Host::start();
    let track = Track::new();
    track.open(&host);
    host.serve();
    track.wait(STATE_PLAYING);
    // Every block is due as the track became ready: once the parked render side has caught up with
    // the clock, each one is late, and reported as it is mixed.
    std::thread::sleep(Duration::from_millis(500));
    track.poll();
    let mut sent = 0;
    while sent < SENT {
        for _ in 0..32.min(SENT - sent) {
            host.lane_due(CAPTURE_US);
            sent += 1;
        }
        wait("the batch", || {
            track.poll();
            host.say("");
            std::thread::sleep(Duration::from_millis(2));
            track.counters().lane_blocks_late as usize >= sent
        });
    }
    let publish = || {
        track.poll();
        host.say("");
        std::thread::sleep(Duration::from_millis(20));
    };
    wait("the lost reports", || {
        publish();
        track.counters().lane_reports_lost as usize >= SENT - KEPT
    });
    let reports = track.lane_reports().len();
    let lost = track.counters().lane_reports_lost as usize;
    assert_eq!((reports, reports + lost), (KEPT, SENT));
    publish();
    assert!(track.lane_reports().is_empty());
    assert_eq!(track.counters().lane_reports_lost as usize, lost);
    // A new track counts from the start.
    track.open(&host);
    assert_eq!(track.counters().lane_reports_lost, 0);
}

#[test]
fn the_blocks_a_lost_track_drops_are_still_reported() {
    let _turn = serial();
    let mut host = Host::start();
    let track = Track::new();
    track.open(&host);
    host.serve();
    track.wait(STATE_PLAYING);
    let playback = track.render().expect("the render side");
    host.lane(Duration::from_secs(1));
    wait("the block", || {
        host.say("");
        std::thread::sleep(Duration::from_millis(5));
        track.counters().slots_in_use > 0
    });
    playback.peak();
    let before = track.counters().slots_in_use;
    host.h.close(host.local, 1008, "track-unauthorized");
    track.wait(STATE_GIVEN_UP);
    let mut reports = Vec::new();
    wait("the dropped block", || {
        playback.peak();
        track.poll();
        reports.extend(track.lane_reports());
        !reports.is_empty() && track.counters().slots_in_use < before
    });
    assert_eq!(reports, [[1, 1, 0, 2]]);
}

// ------------------------------------------------------------------------------ over a WebSocket

#[test]
fn over_a_websocket_a_track_plays_takes_and_lanes_and_fetches_with_the_view_token() {
    let _turn = serial();
    let mut host = WsHost::start();
    let track = Track::new();
    track.open_websocket(&host);
    assert_eq!(track.state(), STATE_CONNECTING);
    let hello = host.serve();
    assert!(hello.contains(CREDENTIAL), "{hello}");
    assert!(!hello.contains(TOKEN), "the view token stays off the track");
    assert!(hello.contains(r#""credit_bytes""#), "{hello}");
    track.wait(STATE_PLAYING);
    assert!(named_are(&[WS_THREAD], 1) && named_are(&[WT_THREAD], 0));
    let playback = track.render().expect("the render side");

    host.take(1);
    host.cue();
    let level = f32::from(LEVEL) / 32768.0;
    let heard = playback.hears();
    assert!((heard - level).abs() < 0.01, "take at {heard}");
    // Two takes are past the step at which the session acknowledges.
    host.take(2);
    wait("the acknowledgement", || {
        host.texts().iter().any(|t| t.contains(r#""type":"ack""#))
    });

    for _ in 0..20 {
        host.lane(Duration::from_millis(150));
    }
    let mut reports = Vec::new();
    wait("the lane reports", || {
        playback.peak();
        // Reports are read when the session next has something to do.
        host.say("");
        reports.extend(track.lane_reports());
        reports.len() >= 20
    });
    assert!(
        reports.iter().any(|r| r[0] == 1 && r[3] == 0),
        "{reports:?}"
    );
    playback.loudest(30);

    host.event(
        "sample",
        &format!(
            r#""id":1,"variants":[{{"codec":"wav","hash":"{SAMPLE_HASH}","bytes":38444}}],"channels":2,"rate":48000,"length_ms":200,"loop":{{"mode":"forward","begin":0,"end":9600}},"store":true"#
        ),
    );
    host.event(
        "start",
        r#""voice":1,"sample":1,"bus":0,"offset_s":0,"pitch":1,"volumes":[1,1,0,0,0,0,0,0]"#,
    );
    playback.hears();
    assert!(track.counters().sample_bytes > 0);
    let requests = host.served.requests.lock().unwrap().clone();
    assert_eq!(
        requests,
        [(
            format!("/base/resources/sha256/{SAMPLE_HASH}"),
            format!("Bearer {TOKEN}")
        )]
    );
    assert_eq!(track.counters().overflow_epochs, 0);

    track.close();
    assert_eq!(track.state(), STATE_CLOSED);
    assert_eq!(playback.loudest(3), 0.0, "silent at once");
    assert_eq!(host.closed(), (1000, "client-close".to_string()));
    wait("the thread's end", || {
        track.poll();
        threads_are(0)
    });
}

/// A URL path no reason may show.
const PATH: &str = "secret-path";

#[test]
fn over_a_websocket_a_refused_upgrade_and_a_broken_host_give_up() {
    let _turn = serial();
    let mut host = WsHost::start();
    let track = Track::new();
    let url = host.url().replace("render-stream", PATH);
    assert!(track.open_websocket_with(&url, &host.base(), 0, "", CREDENTIAL, TOKEN));
    track.wait(STATE_GIVEN_UP);
    assert_eq!(track.reason(), "refused 404");

    host.open(&track);
    host.accept();
    host.say("not a track-ready");
    track.wait(STATE_GIVEN_UP);
    assert_eq!(track.reason(), "audio-protocol");
}

#[test]
fn over_a_websocket_a_connect_with_no_answer_is_tried_again_after_a_delay() {
    let _turn = serial();
    // Never accepts, so the upgrade is never answered.
    let server = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = server.local_addr().unwrap().port();
    let url = format!("ws://127.0.0.1:{port}/{PATH}");
    let base = format!("http://127.0.0.1:{port}");
    let track = Track::new();
    assert!(track.open_websocket_with(&url, &base, 100, "", CREDENTIAL, TOKEN));
    for _ in 0..2 {
        wait("waiting", || track.state() == STATE_WAITING);
        assert_eq!(track.reason(), "no answer");
        track.wait(STATE_CONNECTING);
    }
}

#[test]
fn over_a_websocket_an_open_that_cannot_start_is_refused_with_a_reason() {
    let _turn = serial();
    let track = Track::new();
    let ws = format!("ws://127.0.0.1:9/{PATH}");
    let wss = format!("wss://127.0.0.1:9/{PATH}");
    let base = "http://127.0.0.1:9";
    let refused = |url: &str, base: &str, pem: &str, credential: &str, view: &str| {
        assert!(!track.open_websocket_with(url, base, 0, pem, credential, view));
        assert_eq!(track.state(), STATE_CLOSED);
        let reason = track.reason();
        assert!(!reason.is_empty());
        assert!(
            !reason.contains(CREDENTIAL) && !reason.contains(TOKEN) && !reason.contains(PATH),
            "{reason}"
        );
        reason
    };
    refused("https://127.0.0.1:9/", base, "", CREDENTIAL, TOKEN);
    refused(&ws, "http://127.0.0.1:10", "", CREDENTIAL, TOKEN);
    refused(&ws, base, "", "", TOKEN);
    let same = refused(&ws, base, "", TOKEN, TOKEN);
    assert!(same.contains("view token"), "{same}");
    let unusable = refused(
        &wss,
        "https://127.0.0.1:9",
        "not a certificate",
        CREDENTIAL,
        TOKEN,
    );
    assert!(unusable.contains("certificate"), "{unusable}");
    assert_no_thread();
}

#[test]
fn over_a_websocket_shutdown_and_free_leave_no_thread() {
    let _turn = serial();
    let mut host = WsHost::start();
    let server = TcpListener::bind("127.0.0.1:0").unwrap();
    let port = server.local_addr().unwrap().port();
    let url = format!("ws://127.0.0.1:{port}/");
    let base = format!("http://127.0.0.1:{port}");

    let freed = Track::new();
    assert!(freed.open_websocket_with(&url, &base, 0, "", CREDENTIAL, TOKEN));
    wait("the thread", || named_are(&[WS_THREAD], 1));
    drop(freed);
    assert_no_thread();

    let live = Track::new();
    live.open_websocket(&host);
    host.serve();
    live.wait(STATE_PLAYING);
    let playback = live.render().expect("the render side");
    let connecting = Track::new();
    assert!(connecting.open_websocket_with(&url, &base, 0, "", CREDENTIAL, TOKEN));
    wait("two threads", || named_are(&[WS_THREAD], 2));

    rsc_audio_shutdown();
    assert_no_thread();
    assert_eq!(live.state(), STATE_CLOSED);
    assert_eq!(connecting.state(), STATE_CLOSED);
    assert_eq!(playback.loudest(2), 0.0);
    assert_eq!(host.closed(), (1000, "client-close".to_string()));
    live.poll();
    assert_no_thread();
}

/// The state and reason of a track on `url` whose host says `detail` as its refusal, if any, and
/// then closes with `reason`.
fn ended_by_the_host(
    host: &mut WsHost,
    url: &str,
    detail: Option<&str>,
    reason: &str,
) -> (i32, String) {
    let track = Track::new();
    assert!(track.open_websocket_with(url, &host.base(), 0, "", CREDENTIAL, TOKEN));
    host.accept();
    if let Some(detail) = detail {
        host.say(&format!(
            r#"{{"type":"track-error","reason":"track-unauthorized","detail":"{detail}"}}"#
        ));
    }
    host.hang_up(1008, reason);
    wait("the end", || {
        matches!(track.state(), STATE_WAITING | STATE_GIVEN_UP)
    });
    (track.state(), track.reason())
}

#[test]
fn over_a_websocket_a_path_the_host_echoes_stays_out_of_the_reason() {
    let _turn = serial();
    let mut host = WsHost::start();
    // As written, and as the request sends it.
    for (path, sent) in [
        (
            "/seat-42/render-stream".to_string(),
            "/seat-42/render-stream",
        ),
        (
            "/seat 42/render-stream".to_string(),
            "/seat%2042/render-stream",
        ),
        (format!("/seat/{TOKEN}/render-stream"), ""),
    ] {
        let url = format!("ws://127.0.0.1:{}{path}?q=1", host.port);
        for echo in [path.as_str(), sent].into_iter().filter(|e| !e.is_empty()) {
            let without = ended_by_the_host(&mut host, &url, None, "denied elsewhere");
            let with = ended_by_the_host(&mut host, &url, None, &format!("denied {echo}"));
            assert_eq!(with, (without.0, "denied <path>".to_string()), "{echo}");

            let (state, reason) = ended_by_the_host(
                &mut host,
                &url,
                Some(&format!("no {echo}")),
                "track-unauthorized",
            );
            assert_eq!(state, STATE_GIVEN_UP);
            assert_eq!(reason, "track-unauthorized: no <path>", "{echo}");
        }
    }
}

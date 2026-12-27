//! A session driven by a fake connection and a simulated clock, for the session tests.
//! Each test binary uses its own part.
#![allow(dead_code)]

use render_stream_audio::{
    encode_block, key_id, BlockContext, BlockHeader, BlockKind, CloseInfo, End, KeyId, Link,
    Render, Response, Session, SessionConfig, FLAG_FIRST, FLAG_LAST,
};
use serde_json::{json, Value};

pub const RATE: u32 = 48_000;
pub const CREDENTIAL: &str = "c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0c0";
pub const VIEW_TOKEN: &str = "view-token";
pub const BANK: &str = "000102030405060708090a0b0c0d0e0f";
pub const OTHER_BANK: &str = "f00102030405060708090a0b0c0d0e0f";
pub const HASH: &str = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
pub const KEY: &str = "event:/test/ui/click";
/// The capture clock in ms is the client's plus this.
pub const CAPTURE_AHEAD_MS: f64 = 1000.0;
const VALUE: i16 = 8000;

/// What the session asked of its connections.
#[derive(Default)]
pub struct Wire {
    pub sent: Vec<String>,
    /// Each request's id, path and token.
    pub gets: Vec<(u64, String, String)>,
    pub cancelled: Vec<u64>,
    pub closes: Vec<(u16, String)>,
    next: u64,
}

impl Link for Wire {
    fn send_text(&mut self, text: &str) -> bool {
        self.sent.push(text.to_owned());
        true
    }

    fn get(&mut self, path: &str, token: &str) -> u64 {
        self.next += 1;
        self.gets
            .push((self.next, path.to_owned(), token.to_owned()));
        self.next
    }

    fn cancel(&mut self, id: u64) {
        self.cancelled.push(id);
    }

    fn close(&mut self, code: u16, reason: &str) {
        self.closes.push((code, reason.to_owned()));
    }
}

pub struct Client {
    pub session: Session,
    pub render: Render,
    pub wire: Wire,
    pub now: f64,
    /// The wake the session last asked for.
    pub wake: Option<f64>,
    /// `keepalive_ms` of the next ready.
    pub keepalive_ms: u64,
    /// Its rate limit: messages a second and burst.
    pub rate: (f64, f64),
}

pub fn config() -> SessionConfig {
    SessionConfig {
        credential: CREDENTIAL.into(),
        view_token: VIEW_TOKEN.into(),
        client: Some("test".into()),
        jitter_seed: 7,
        websocket: false,
    }
}

impl Client {
    pub fn new() -> Self {
        Self::with(config())
    }

    pub fn with(config: SessionConfig) -> Self {
        let (session, render) = Session::new(RATE, config).expect("session");
        Self {
            session,
            render,
            wire: Wire::default(),
            now: 0.0,
            wake: None,
            keepalive_ms: 5000,
            rate: (1000.0, 1000.0),
        }
    }

    /// Open, ready and a snapshot with lane 1 "Music" and the bank set [`BANK`].
    pub fn started() -> Self {
        let mut client = Self::new();
        client.start();
        client
    }

    pub fn start(&mut self) {
        self.open();
        self.ready();
        self.snapshot(Value::Null, fmod(BANK));
        self.assert_open();
    }

    pub fn open(&mut self) {
        self.wake = self.session.opened(&mut self.wire, self.now);
    }

    pub fn raw(&mut self, text: &str) {
        self.wake = self.session.text(&mut self.wire, self.now, text);
    }

    pub fn text(&mut self, text: &Value) {
        self.raw(&text.to_string());
    }

    pub fn ready_text(&self) -> Value {
        let capture_us = ((self.now + CAPTURE_AHEAD_MS) * 1000.0) as u64;
        json!({"type": "track-ready", "protocol": "render-stream-audio/1", "source": 1,
            "kind": "audio", "format": "gsw-audio/1", "down_format": null,
            "keepalive_ms": self.keepalive_ms, "max_message_bytes": 4096,
            "rate": {"messages_per_second": self.rate.0, "burst": self.rate.1},
            "audio": {"clock_us": capture_us, "rate": 48000, "lane_block_frames": 512,
                "codec": "pcm16", "godot": true, "fmod": true,
                "lanes": [{"id": 1, "name": "music", "group": "Music"},
                    {"id": 2, "name": "sfx", "group": "SFX"}]}})
    }

    pub fn ready(&mut self) {
        let text = self.ready_text();
        self.text(&text);
    }

    /// A host event of `kind`, sent now.
    pub fn event(&mut self, kind: &str, members: Value) {
        let t = ((self.now + CAPTURE_AHEAD_MS) * 1000.0) as u64;
        let mut text = json!({"type": kind, "t": t, "s": t});
        let Value::Object(members) = members else {
            panic!("members are an object");
        };
        text.as_object_mut().expect("object").extend(members);
        self.text(&text);
    }

    pub fn snapshot(&mut self, godot: Value, fmod: Value) {
        self.event("audio-state", json!({"godot": godot, "fmod": fmod}));
    }

    pub fn cue(&mut self, key: &str, kind: &str) {
        let id = key_id(key).expect("key").to_string();
        self.event(
            "cue",
            json!({"key_id": id, "key": key, "kind": kind, "group": "SFX",
                "pitch": 1, "volume": 1}),
        );
    }

    pub fn take_start(&mut self, key: &str, stream: u32, frames: u32) {
        let id = key_id(key).expect("key").to_string();
        self.event(
            "take-start",
            json!({"key_id": id, "stream": stream, "frames": frames, "bankset": BANK}),
        );
    }

    pub fn take_ready(&mut self, key: &str, stream: u32) {
        let id = key_id(key).expect("key").to_string();
        self.event(
            "take-ready",
            json!({"key_id": id, "stream": stream, "hash": HASH}),
        );
    }

    pub fn take_unavailable(&mut self, key: &str) {
        let id = key_id(key).expect("key").to_string();
        self.event(
            "take-unavailable",
            json!({"key_id": id, "reason": "fmod-off"}),
        );
    }

    pub fn take_block(&mut self, key: &str, stream: u32, index: u32, frames: u16, last: bool) {
        let block = take_block(stream, index, frames, last);
        let id = id_of(key);
        self.wake = self
            .session
            .take_block(&mut self.wire, self.now, id.0, &block);
    }

    /// A take of one block.
    pub fn take(&mut self, key: &str, stream: u32, frames: u16) {
        self.take_start(key, stream, u32::from(frames));
        self.take_block(key, stream, 0, frames, true);
        self.take_ready(key, stream);
    }

    pub fn abandon(&mut self, key: &str) {
        let id = id_of(key);
        self.wake = self.session.take_abandoned(&mut self.wire, self.now, id.0);
    }

    /// A block of lane `lane` due now.
    pub fn lane_block(&mut self, lane: u8, epoch: u32, index: u32) {
        let block = lane_block(lane, epoch, index, self.now);
        self.wake = self
            .session
            .lane_block(&mut self.wire, self.now, lane, &block);
    }

    /// A WebSocket's binary message.
    pub fn binary(&mut self, message: &[u8]) {
        self.wake = self.session.binary(&mut self.wire, self.now, message);
    }

    /// Answers the request `at` in [`Wire::gets`], and serves the wakes that are due at once,
    /// which convert what arrived.
    pub fn answer(&mut self, at: usize, status: u16, body: &[u8]) {
        self.reply(at, status, 0, body);
        self.advance(self.now);
    }

    /// The reply alone, in content coding `coding`.
    pub fn reply(&mut self, at: usize, status: u16, coding: u8, body: &[u8]) {
        let id = self.wire.gets[at].0;
        let response = Response {
            status,
            coding,
            body,
        };
        self.wake = self
            .session
            .resource(&mut self.wire, self.now, id, Ok(response));
    }

    pub fn no_reply(&mut self, at: usize) {
        let id = self.wire.gets[at].0;
        self.wake = self
            .session
            .resource(&mut self.wire, self.now, id, Err("stream reset"));
    }

    /// Plays `ms` of audio, the client's clock moving with it. True if anything was heard.
    pub fn play(&mut self, ms: u32) -> bool {
        let mut heard = false;
        for _ in 0..ms {
            let mut out = [0.0f32; 96];
            self.render.render(&mut out);
            heard |= out.iter().any(|sample| sample.abs() > 0.01);
            self.now += 1.0;
        }
        heard
    }

    /// The clock moves to `to_ms`, and every wake asked for on the way happens.
    pub fn advance(&mut self, to_ms: f64) {
        let mut wakes = 0;
        while let Some(at) = self.wake.filter(|at| *at <= to_ms) {
            self.now = self.now.max(at);
            self.wake = self.session.wake(&mut self.wire, self.now);
            wakes += 1;
            assert!(
                wakes < 100_000,
                "the session keeps asking for the same wake"
            );
        }
        self.now = to_ms;
    }

    pub fn wake_now(&mut self) {
        self.wake = self.session.wake(&mut self.wire, self.now);
    }

    pub fn closed(&mut self, end: End) -> CloseInfo {
        self.wake = None;
        self.session.closed(self.now, end)
    }

    /// The texts sent since the last call, parsed; keepalives as null.
    pub fn sent(&mut self) -> Vec<Value> {
        std::mem::take(&mut self.wire.sent)
            .iter()
            .map(|text| serde_json::from_str(text).unwrap_or(Value::Null))
            .collect()
    }

    /// The texts of `kind` sent since the last call to this or [`Client::sent`].
    pub fn sent_of(&mut self, kind: &str) -> Vec<Value> {
        self.sent()
            .into_iter()
            .filter(|text| text["type"] == kind)
            .collect()
    }

    pub fn assert_open(&self) {
        assert_eq!(self.wire.closes, [], "the session closed");
    }

    /// The session asked for exactly one close, for `reason`.
    pub fn assert_closing(&self, reason: &str) {
        assert_eq!(self.wire.closes, [(1000, reason.to_owned())]);
        assert_eq!(self.wake, None, "a closing session wants no wake");
    }
}

pub fn fmod(bankset: &str) -> Value {
    json!({"bankset": bankset, "groups": {}, "lanes": []})
}

pub fn id_of(key: &str) -> KeyId {
    key_id(key).expect("key")
}

pub fn take_block(stream: u32, index: u32, frames: u16, last: bool) -> Vec<u8> {
    let mut flags = 0;
    if index == 0 {
        flags |= FLAG_FIRST;
    }
    if last {
        flags |= FLAG_LAST;
    }
    block(BlockKind::Take, flags, 0, stream, index, frames, 0)
}

pub fn lane_block(lane: u8, epoch: u32, index: u32, due_ms: f64) -> Vec<u8> {
    let due_us = ((due_ms + CAPTURE_AHEAD_MS) * 1000.0) as u64;
    block(BlockKind::Lane, 0, lane, epoch, index, 512, due_us)
}

fn block(
    kind: BlockKind,
    flags: u8,
    lane: u8,
    stream: u32,
    index: u32,
    frames: u16,
    due_us: u64,
) -> Vec<u8> {
    let header = BlockHeader {
        kind,
        flags,
        lane,
        stream,
        block: index,
        frames,
        made_us: 0,
        due_us,
        sent_us: 0,
    };
    let payload = VALUE.to_le_bytes().repeat(usize::from(frames) * 2);
    encode_block(&header, &payload, &BlockContext::default()).expect("block")
}

/// The hash a `sample` message names the asset `bytes` by.
pub fn digest(bytes: &[u8]) -> String {
    use sha2::Digest;
    render_stream_audio::Hex(<[u8; 32]>::from(sha2::Sha256::digest(bytes))).to_string()
}

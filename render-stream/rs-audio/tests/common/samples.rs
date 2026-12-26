//! Builds WAV assets and the Godot side's messages, for the sample voice tests.
//! Each test binary uses its own part.
#![allow(dead_code)]

use render_stream_audio::{decode_host_text, Control, HostEvent, HostText, Sha256Hex};
use serde_json::{json, Value};

/// A canonical PCM16 WAV.
pub fn wav(rate: u32, channels: u16, pcm: &[i16]) -> Vec<u8> {
    let data = (pcm.len() * 2) as u32;
    let mut out = Vec::with_capacity(44 + pcm.len() * 2);
    out.extend_from_slice(b"RIFF");
    out.extend_from_slice(&(36 + data).to_le_bytes());
    out.extend_from_slice(b"WAVEfmt ");
    out.extend_from_slice(&16u32.to_le_bytes());
    out.extend_from_slice(&1u16.to_le_bytes());
    out.extend_from_slice(&channels.to_le_bytes());
    out.extend_from_slice(&rate.to_le_bytes());
    out.extend_from_slice(&(rate * u32::from(channels) * 2).to_le_bytes());
    out.extend_from_slice(&(channels * 2).to_le_bytes());
    out.extend_from_slice(&16u16.to_le_bytes());
    out.extend_from_slice(b"data");
    out.extend_from_slice(&data.to_le_bytes());
    for sample in pcm {
        out.extend_from_slice(&sample.to_le_bytes());
    }
    out
}

/// The hash that stands for sample `id`'s asset.
pub fn hash(id: u32) -> Sha256Hex {
    Sha256Hex::parse(&format!("{id:064x}")).expect("hash")
}

pub struct SampleDef {
    pub id: u32,
    pub mode: &'static str,
    pub begin: u32,
    pub end: u32,
    pub store: bool,
    /// The registration's own rate, in which the loop points are.
    pub rate: u32,
}

impl SampleDef {
    pub fn new(id: u32) -> Self {
        Self {
            id,
            mode: "disabled",
            begin: 0,
            end: 0,
            store: true,
            rate: 48_000,
        }
    }

    pub fn looping(mut self, mode: &'static str, begin: u32, end: u32) -> Self {
        (self.mode, self.begin, self.end) = (mode, begin, end);
        self
    }
}

/// Hands the Godot side one event of capture time `t_us`, at `t_us` on the caller's clock too.
pub fn send(control: &mut Control, kind: &str, t_us: u64, members: Value) {
    send_at(control, kind, t_us, t_us as f64 / 1000.0, members);
}

/// [`send`], handled at `now_ms` on the caller's clock.
pub fn send_at(control: &mut Control, kind: &str, t_us: u64, now_ms: f64, members: Value) {
    let mut text = json!({"type": kind, "t": t_us, "s": 0});
    let Value::Object(members) = members else {
        panic!("members are an object");
    };
    text.as_object_mut().unwrap().extend(members);
    let text = text.to_string();
    let HostText::Event { at, event } = decode_host_text(&text).expect("host text") else {
        panic!("not an event: {text}");
    };
    match &event {
        HostEvent::AudioState { godot, .. } => {
            control.godot_snapshot(godot.as_ref().expect("godot"), at.t, now_ms)
        }
        event => control.godot_event(event, at.t, now_ms),
    }
    .unwrap_or_else(|e| panic!("{e}: {text}"));
}

pub fn register(control: &mut Control, def: &SampleDef) {
    send(
        control,
        "sample",
        0,
        json!({"id": def.id,
            "variants": [{"codec": "wav", "hash": hash(def.id).to_string(), "bytes": 1}],
            "channels": 1, "rate": def.rate, "length_ms": 1,
            "loop": {"mode": def.mode, "begin": def.begin, "end": def.end},
            "store": def.store}),
    );
}

/// Registers the sample and answers its fetch with `pcm` at `rate`.
pub fn load(control: &mut Control, def: &SampleDef, rate: u32, channels: u16, pcm: &[i16]) {
    register(control, def);
    deliver(control, hash(def.id), &wav(rate, channels, pcm));
}

/// Answers a fetch and converts what arrived, as the wakes of a session do.
pub fn deliver(control: &mut Control, hash: Sha256Hex, bytes: &[u8]) {
    control.sample_data(hash, bytes).expect("sample data");
    while control.convert_sample(0.0) {}
}

/// Volumes of one bus, the front pair `left` and `right`.
pub fn volumes(left: f64, right: f64) -> Value {
    json!([left, right, 0, 0, 0, 0, 0, 0])
}

pub struct Voice {
    pub voice: u32,
    pub sample: u32,
    pub bus: i64,
    pub offset_s: f64,
    pub pitch: f64,
    pub volume: f64,
}

impl Voice {
    pub fn new(voice: u32, sample: u32) -> Self {
        Self {
            voice,
            sample,
            bus: 0,
            offset_s: 0.0,
            pitch: 1.0,
            volume: 1.0,
        }
    }

    pub fn start(&self, control: &mut Control, t_us: u64) {
        self.start_at(control, t_us, t_us as f64 / 1000.0);
    }

    /// [`Voice::start`], handled at `now_ms` on the caller's clock.
    pub fn start_at(&self, control: &mut Control, t_us: u64, now_ms: f64) {
        send_at(
            control,
            "start",
            t_us,
            now_ms,
            json!({"voice": self.voice, "sample": self.sample, "bus": self.bus,
                "offset_s": self.offset_s, "pitch": self.pitch,
                "volumes": volumes(self.volume, self.volume)}),
        );
    }
}

pub fn stop(control: &mut Control, t_us: u64, voice: u32) {
    send(
        control,
        "stop",
        t_us,
        json!({"voice": voice, "reason": "stop"}),
    );
}

pub fn pause(control: &mut Control, t_us: u64, voice: u32, paused: bool) {
    send(
        control,
        "pause",
        t_us,
        json!({"voice": voice, "paused": paused}),
    );
}

pub fn pitch(control: &mut Control, t_us: u64, voice: u32, pitch: f64) {
    send(
        control,
        "pitch",
        t_us,
        json!({"voice": voice, "pitch": pitch}),
    );
}

pub fn voice_volumes(control: &mut Control, t_us: u64, voice: u32, buses: &[(i64, f64)]) {
    let buses: Vec<Value> = buses
        .iter()
        .map(|(bus, volume)| json!({"bus": bus, "v": volumes(*volume, *volume)}))
        .collect();
    send(
        control,
        "voice-volumes",
        t_us,
        json!({"voice": voice, "buses": buses}),
    );
}

pub fn bus(control: &mut Control, op: &str, index: i64, value: Option<Value>) {
    let mut members = json!({"op": op, "bus": index});
    if let Some(value) = value {
        members["value"] = value;
    }
    send(control, "bus", 0, members);
}

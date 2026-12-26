//! Host texts: one JSON object of at most [`HOST_TEXT_MAX_BYTES`].

use std::collections::BTreeMap;

use serde_json::Value;

use crate::json::{self, number, object, Members};
use crate::{key_id, require, Bankset, KeyId, ProtocolError, Sha256Hex};

pub const HOST_TEXT_MAX_BYTES: usize = 65_536;
const MAX_LANES: usize = 15;

/// When the capture saw the event (`t`) and when it handed the text to the carrier (`s`),
/// in µs on its steady clock.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Stamp {
    pub t: u64,
    pub s: u64,
}

#[derive(Debug, Clone, PartialEq)]
pub enum HostText {
    /// The reply to a client `clock`: `h` is the capture clock when the host replied.
    Clock { c: f64, h: u64 },
    /// Every other text.
    Event { at: Stamp, event: HostEvent },
}

#[derive(Debug, Clone, PartialEq)]
pub enum HostEvent {
    /// The snapshot that follows every `track-ready`.
    AudioState {
        godot: Option<GodotState>,
        fmod: Option<FmodState>,
    },
    Groups {
        gains: Gains,
        snapshot: bool,
    },
    Cue(Cue),
    TakeStart {
        key_id: KeyId,
        stream: u32,
        frames: u32,
        bankset: Bankset,
    },
    TakeReady {
        key_id: KeyId,
        stream: u32,
        hash: Sha256Hex,
    },
    TakeUnavailable {
        key_id: KeyId,
        reason: String,
    },
    Lanes {
        lanes: Vec<LaneStatus>,
    },
    Sample(Sample),
    SampleVariant {
        id: u32,
        variant: SampleVariant,
    },
    SampleDrop {
        id: u32,
    },
    Start(Start),
    Stop {
        voice: u32,
        reason: StopReason,
    },
    Pause {
        voice: u32,
        paused: bool,
    },
    Pitch {
        voice: u32,
        pitch: f64,
    },
    VoiceVolumes {
        voice: u32,
        buses: Vec<BusVolumes>,
    },
    Bus {
        bus: i64,
        op: BusOp,
    },
}

/// Linear gain by FMOD group name.
pub type Gains = BTreeMap<String, f64>;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Lane {
    pub id: u8,
    pub name: String,
    pub group: String,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LaneState {
    On,
    Off,
    Unavailable,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LaneStatus {
    pub lane: Lane,
    pub state: LaneState,
}

#[derive(Debug, Clone, PartialEq)]
pub struct GodotState {
    /// In bus-index order.
    pub buses: Vec<BusState>,
    pub voices: Vec<SnapshotVoice>,
}

#[derive(Debug, Clone, PartialEq)]
pub struct FmodState {
    pub bankset: Bankset,
    pub groups: Gains,
    pub lanes: Vec<Lane>,
}

#[derive(Debug, Clone, PartialEq)]
pub struct BusState {
    pub name: String,
    pub volume_db: f64,
    /// The destination's index, or -1 for none.
    pub send: i64,
    pub solo: bool,
    pub mute: bool,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Start {
    pub voice: u32,
    pub sample: u32,
    pub bus: i64,
    pub offset_s: f64,
    pub pitch: f64,
    /// Four linear stereo pairs.
    pub volumes: [f64; 8],
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct SnapshotVoice {
    pub start: Start,
    pub position_s: f64,
    pub paused: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CueKind {
    Oneshot,
    LoopStart,
    LoopStop,
    LoopStopAll,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Cue {
    pub key_id: KeyId,
    /// The canonical key, which `key_id` is the hash of; empty only for `loop-stop-all`.
    pub key: String,
    pub kind: CueKind,
    pub group: String,
    pub pitch: f64,
    pub volume: f64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize)]
pub enum SampleCodec {
    #[serde(rename = "wav")]
    Wav,
    #[serde(rename = "mp3")]
    Mp3,
    #[serde(rename = "ogg-vorbis")]
    OggVorbis,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SampleVariant {
    pub codec: SampleCodec,
    pub hash: Sha256Hex,
    pub bytes: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LoopMode {
    Disabled,
    Forward,
    Backward,
    Pingpong,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct SampleLoop {
    pub mode: LoopMode,
    /// Frames for `wav`, seconds for the other codecs, like `end`.
    pub begin: f64,
    pub end: f64,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Sample {
    pub id: u32,
    /// The first is the original codec.
    pub variants: Vec<SampleVariant>,
    pub channels: u8,
    pub rate: f64,
    pub length_ms: f64,
    pub looping: SampleLoop,
    pub store: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StopReason {
    Stop,
    End,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct BusVolumes {
    pub bus: i64,
    pub v: [f64; 8],
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum BusOp {
    /// The new bus count.
    Count(u64),
    Add,
    Remove,
    /// The destination position.
    Move(i64),
    /// The destination bus.
    Send(i64),
    VolumeDb(f64),
    Solo(bool),
    Mute(bool),
}

pub fn decode_host_text(text: &str) -> Result<HostText, ProtocolError> {
    let root = json::parse(text, HOST_TEXT_MAX_BYTES)?;
    let m = Members(&root);
    let kind = m.str("type")?;
    if kind == "clock" {
        return Ok(HostText::Clock {
            c: m.non_negative("c")?,
            h: m.time("h")?,
        });
    }
    let at = Stamp {
        t: m.time("t")?,
        s: m.time("s")?,
    };
    let event = match kind {
        "audio-state" => audio_state(m)?,
        "groups" => HostEvent::Groups {
            gains: gains(m, "gains")?,
            snapshot: m.bool("snapshot")?,
        },
        "cue" => HostEvent::Cue(cue(m)?),
        "take-start" => HostEvent::TakeStart {
            key_id: m.hex("key_id")?,
            bankset: m.hex("bankset")?,
            stream: m.id("stream")?,
            frames: m.id("frames")?,
        },
        "take-ready" => HostEvent::TakeReady {
            key_id: m.hex("key_id")?,
            stream: m.id("stream")?,
            hash: m.hex("hash")?,
        },
        "take-unavailable" => HostEvent::TakeUnavailable {
            key_id: m.hex("key_id")?,
            reason: m.string("reason")?,
        },
        "lanes" => lane_statuses(m)?,
        "sample" => HostEvent::Sample(sample(m)?),
        "sample-variant" => HostEvent::SampleVariant {
            id: m.id("id")?,
            variant: variant(m)?,
        },
        "sample-drop" => HostEvent::SampleDrop { id: m.id("id")? },
        "start" => HostEvent::Start(start(m)?),
        "stop" => HostEvent::Stop {
            voice: m.id("voice")?,
            reason: match m.str("reason")? {
                "stop" => StopReason::Stop,
                "end" => StopReason::End,
                _ => return Err(ProtocolError("reason")),
            },
        },
        "pause" => HostEvent::Pause {
            voice: m.id("voice")?,
            paused: m.bool("paused")?,
        },
        "pitch" => HostEvent::Pitch {
            voice: m.id("voice")?,
            pitch: m.positive("pitch")?,
        },
        "voice-volumes" => HostEvent::VoiceVolumes {
            voice: m.id("voice")?,
            buses: m.list("buses", |bus| {
                let bus = object(bus, "buses")?;
                Ok(BusVolumes {
                    bus: bus.index("bus")?,
                    v: volumes(bus, "v")?,
                })
            })?,
        },
        "bus" => bus_command(m)?,
        _ => return Err(ProtocolError("type")),
    };
    Ok(HostText::Event { at, event })
}

fn audio_state(m: Members) -> Result<HostEvent, ProtocolError> {
    let godot = match m.value("godot")? {
        Value::Null => None,
        value => {
            let godot = object(value, "godot")?;
            Some(GodotState {
                buses: godot.list("buses", |bus| {
                    let bus = object(bus, "buses")?;
                    Ok(BusState {
                        name: bus.string("name")?,
                        volume_db: bus.number("volume_db")?,
                        send: bus.index("send")?,
                        solo: bus.bool("solo")?,
                        mute: bus.bool("mute")?,
                    })
                })?,
                voices: godot.list("voices", |voice| {
                    let voice = object(voice, "voices")?;
                    Ok(SnapshotVoice {
                        start: start(voice)?,
                        position_s: voice.non_negative("position_s")?,
                        paused: voice.bool("paused")?,
                    })
                })?,
            })
        }
    };
    let fmod = match m.value("fmod")? {
        Value::Null => None,
        value => {
            let fmod = object(value, "fmod")?;
            Some(FmodState {
                bankset: fmod.hex("bankset")?,
                groups: gains(fmod, "groups")?,
                lanes: lanes(fmod, "lanes")?.into_iter().map(|l| l.0).collect(),
            })
        }
    };
    Ok(HostEvent::AudioState { godot, fmod })
}

fn gains(m: Members, name: &'static str) -> Result<Gains, ProtocolError> {
    m.object(name)?
        .0
        .iter()
        .map(|(group, gain)| {
            let gain = number(gain, name)?;
            require(gain >= 0.0, name)?;
            Ok((group.clone(), gain))
        })
        .collect()
}

/// At most 15 lanes with distinct ids, each with its object for a caller that reads more.
pub(crate) fn lanes<'a>(
    m: Members<'a>,
    name: &'static str,
) -> Result<Vec<(Lane, Members<'a>)>, ProtocolError> {
    require(m.array(name)?.len() <= MAX_LANES, name)?;
    let mut seen = 0u16;
    m.list(name, |lane| {
        let lane = object(lane, name)?;
        let id = lane.integer("id")?;
        require((1.0..=15.0).contains(&id), "id")?;
        let id = id as u8;
        require(seen & 1 << id == 0, "id")?;
        seen |= 1 << id;
        let entry = Lane {
            id,
            name: lane.string("name")?,
            group: lane.string("group")?,
        };
        Ok((entry, lane))
    })
}

fn lane_statuses(m: Members) -> Result<HostEvent, ProtocolError> {
    let lanes = lanes(m, "lanes")?
        .into_iter()
        .map(|(lane, object)| {
            let state = match object.str("state")? {
                "on" => LaneState::On,
                "off" => LaneState::Off,
                "unavailable" => LaneState::Unavailable,
                _ => return Err(ProtocolError("state")),
            };
            Ok(LaneStatus { lane, state })
        })
        .collect::<Result<_, _>>()?;
    Ok(HostEvent::Lanes { lanes })
}

fn cue(m: Members) -> Result<Cue, ProtocolError> {
    let id: KeyId = m.hex("key_id")?;
    let key = m.str("key")?;
    let kind = match m.str("kind")? {
        "oneshot" => CueKind::Oneshot,
        "loop-start" => CueKind::LoopStart,
        "loop-stop" => CueKind::LoopStop,
        "loop-stop-all" => CueKind::LoopStopAll,
        _ => return Err(ProtocolError("kind")),
    };
    if !(kind == CueKind::LoopStopAll && key.is_empty()) {
        require(key_id(key)? == id, "key_id")?;
    }
    Ok(Cue {
        key_id: id,
        key: key.to_owned(),
        kind,
        group: m.string("group")?,
        pitch: m.positive("pitch")?,
        volume: m.non_negative("volume")?,
    })
}

fn variant(m: Members) -> Result<SampleVariant, ProtocolError> {
    let codec = match m.str("codec")? {
        "wav" => SampleCodec::Wav,
        "mp3" => SampleCodec::Mp3,
        "ogg-vorbis" => SampleCodec::OggVorbis,
        _ => return Err(ProtocolError("codec")),
    };
    let hash = m.hex("hash")?;
    let bytes = m.time("bytes")?;
    require(bytes > 0, "bytes")?;
    Ok(SampleVariant { codec, hash, bytes })
}

fn sample(m: Members) -> Result<Sample, ProtocolError> {
    let id = m.id("id")?;
    let variants = m.list("variants", |v| variant(object(v, "variants")?))?;
    let channels = m.integer("channels")?;
    require((1.0..=8.0).contains(&channels), "channels")?;
    let looping = m.object("loop")?;
    let mode = match looping.str("mode")? {
        "disabled" => LoopMode::Disabled,
        "forward" => LoopMode::Forward,
        "backward" => LoopMode::Backward,
        "pingpong" => LoopMode::Pingpong,
        _ => return Err(ProtocolError("mode")),
    };
    Ok(Sample {
        id,
        variants,
        channels: channels as u8,
        rate: m.positive("rate")?,
        length_ms: m.non_negative("length_ms")?,
        looping: SampleLoop {
            mode,
            begin: looping.non_negative("begin")?,
            end: looping.non_negative("end")?,
        },
        store: m.bool("store")?,
    })
}

fn volumes(m: Members, name: &'static str) -> Result<[f64; 8], ProtocolError> {
    let values = m.list(name, |v| number(v, name))?;
    values.try_into().map_err(|_| ProtocolError(name))
}

fn start(m: Members) -> Result<Start, ProtocolError> {
    Ok(Start {
        voice: m.id("voice")?,
        sample: m.id("sample")?,
        bus: m.index("bus")?,
        offset_s: m.non_negative("offset_s")?,
        pitch: m.positive("pitch")?,
        volumes: volumes(m, "volumes")?,
    })
}

fn bus_command(m: Members) -> Result<HostEvent, ProtocolError> {
    let bus = m.index("bus")?;
    let op = match m.str("op")? {
        "count" => {
            require(bus == 0, "bus")?;
            let count = m.time("value")?;
            require(count >= 1, "value")?;
            BusOp::Count(count)
        }
        "add" => BusOp::Add,
        "remove" => BusOp::Remove,
        "move" => BusOp::Move(m.index("value")?),
        "send" => BusOp::Send(m.index("value")?),
        "volume_db" => BusOp::VolumeDb(m.number("value")?),
        "solo" => BusOp::Solo(m.bool("value")?),
        "mute" => BusOp::Mute(m.bool("value")?),
        _ => return Err(ProtocolError("op")),
    };
    Ok(HostEvent::Bus { bus, op })
}

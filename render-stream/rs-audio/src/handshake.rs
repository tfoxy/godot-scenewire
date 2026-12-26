//! `track-ready` and `track-error`, the host's side of the handshake.

use serde_json::Value;

use crate::json::{self, Members};
use crate::{host_text, require, Lane, ProtocolError, HOST_TEXT_MAX_BYTES};

pub const PROTOCOL: &str = "render-stream-audio/1";
pub const SUBPROTOCOL: &str = "render-stream-audio.1";
/// The one payload format.
pub const FORMAT: &str = "gsw-audio/1";
pub const KIND: &str = "audio";

const RATE: f64 = 48_000.0;
const LANE_BLOCK_FRAMES: f64 = crate::LANE_BLOCK_FRAMES as f64;

/// The `audio` member of `track-ready`. Its rate (48000), `lane_block_frames` (512) and codec
/// (`pcm16`) are fixed, and any other value is refused.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AudioReady {
    /// The capture clock when the host sent the ready.
    pub clock_us: u64,
    pub godot: bool,
    pub fmod: bool,
    pub lanes: Vec<Lane>,
}

/// The token bucket for client texts.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Rate {
    pub messages_per_second: f64,
    pub burst: f64,
}

#[derive(Debug, Clone, PartialEq)]
pub struct TrackReady {
    pub source: u64,
    pub keepalive_ms: u64,
    pub max_message_bytes: u64,
    pub rate: Rate,
    pub audio: AudioReady,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TrackError {
    pub reason: String,
    pub detail: Option<String>,
}

/// The host's answer to the hello.
#[derive(Debug, Clone, PartialEq)]
pub enum Handshake {
    Ready(TrackReady),
    Error(TrackError),
}

/// The first text of a connection.
pub fn decode_handshake(text: &str) -> Result<Handshake, ProtocolError> {
    let root = json::parse(text, HOST_TEXT_MAX_BYTES)?;
    let m = Members(&root);
    match m.str("type")? {
        "track-ready" => Ok(Handshake::Ready(ready(m)?)),
        // A detail that is not a non-empty string is left out here, and only refused in a
        // `track-error` that follows the ready.
        "track-error" => Ok(Handshake::Error(TrackError {
            reason: m.string("reason")?,
            detail: detail(m.0.get("detail")),
        })),
        _ => Err(ProtocolError("type")),
    }
}

/// A `track-error` of an open connection, which precedes a host close.
pub fn decode_error(text: &str) -> Result<TrackError, ProtocolError> {
    let root = json::parse(text, HOST_TEXT_MAX_BYTES)?;
    let m = Members(&root);
    require(m.str("type")? == "track-error", "type")?;
    let value = m.0.get("detail");
    require(value.is_none_or(Value::is_string), "detail")?;
    Ok(TrackError {
        reason: m.string("reason")?,
        detail: detail(value),
    })
}

fn detail(value: Option<&Value>) -> Option<String> {
    value
        .and_then(Value::as_str)
        .filter(|detail| !detail.is_empty())
        .map(str::to_owned)
}

fn positive_integer(m: Members, name: &'static str) -> Result<u64, ProtocolError> {
    let n = m.integer(name)?;
    require(n > 0.0, name)?;
    Ok(n as u64)
}

fn ready(m: Members) -> Result<TrackReady, ProtocolError> {
    require(m.str("protocol")? == PROTOCOL, "protocol")?;
    require(m.str("kind")? == KIND, "kind")?;
    require(m.str("format")? == FORMAT, "format")?;
    // The hello offers no down format.
    require(m.value("down_format")?.is_null(), "down_format")?;
    let rate = m.object("rate")?;
    let audio = m.object("audio")?;
    require(audio.number("rate")? == RATE, "rate")?;
    require(
        audio.number("lane_block_frames")? == LANE_BLOCK_FRAMES,
        "lane_block_frames",
    )?;
    require(audio.str("codec")? == "pcm16", "codec")?;
    Ok(TrackReady {
        source: positive_integer(m, "source")?,
        keepalive_ms: positive_integer(m, "keepalive_ms")?,
        max_message_bytes: positive_integer(m, "max_message_bytes")?,
        rate: Rate {
            messages_per_second: rate.positive("messages_per_second")?,
            burst: rate.positive("burst")?,
        },
        audio: AudioReady {
            clock_us: audio.time("clock_us")?,
            godot: audio.bool("godot")?,
            fmod: audio.bool("fmod")?,
            lanes: host_text::lanes(audio, "lanes")?
                .into_iter()
                .map(|l| l.0)
                .collect(),
        },
    })
}

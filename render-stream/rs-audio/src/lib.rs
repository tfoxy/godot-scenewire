//! `render-stream-audio/1`, the client side (render-stream/protocol/render-stream-audio-1.md).
//!
//! The crate has no I/O, no threads and no clock of its own. Where the spec is stricter than
//! the web client's wire module (packages/render-stream-client/src/audio/wire.ts), it follows
//! the web client: JSON members come in any order, unknown members are ignored, and a
//! `take-unavailable` reason is any string.
//! Host-to-seat link messages (`grc-audio-link/1`) are not part of it.
//!
//! [`mixer()`] makes the two sides that play a stream: [`Control`] and [`Render`]. A
//! [`Session`] runs a track over the connections its owner makes and drives the control side.

mod arriving;
mod block;
mod buses;
mod client_text;
mod clock;
mod convert;
mod decode;
mod handshake;
mod hex;
mod host_text;
mod jitter;
mod json;
mod key;
mod mixer;
mod prefix;
mod resample;
mod sample_cache;
mod session;
mod spsc;
mod takes;
mod wav;

pub use block::{
    decode_block, encode_block, Block, BlockContext, BlockHeader, BlockKind, BLOCK_HEADER_BYTES,
    BLOCK_RATE, FLAG_FIRST, FLAG_GAP, FLAG_LAST, FLAG_SILENT, LANE_BLOCK_FRAMES, TAKE_MAX_FRAMES,
};
pub use buses::BUSES_MAX;
pub use client_text::{
    ClientText, Hello, View, CLIENT_TEXT_MAX_BYTES, CREDIT_BYTES, HAVE_MAX_IDS, KEEPALIVE_TEXT,
};
pub use clock::{ClockEstimator, OutputStamp};
pub use convert::SAMPLE_SLICE_FRAMES;
pub use handshake::{
    decode_error, decode_handshake, AudioReady, Handshake, Rate, TrackError, TrackReady, FORMAT,
    KIND, PROTOCOL, SUBPROTOCOL,
};
pub use hex::{Bankset, Hex, KeyId, Sha256Hex};
pub use host_text::{
    decode_host_text, BusOp, BusState, BusVolumes, Cue, CueKind, FmodState, Gains, GodotState,
    HostEvent, HostText, Lane, LaneState, LaneStatus, LoopMode, Sample, SampleCodec, SampleLoop,
    SampleVariant, SnapshotVoice, Stamp, Start, StopReason, HOST_TEXT_MAX_BYTES,
};
pub use key::{canonical_key, float_r, key_id, KEY_MAX_BYTES};
pub use mixer::{
    mixer, Control, Counters, FetchFailure, LaneOutcome, LaneReport, Render, SampleFetch, Volume,
    COMMAND_QUEUE_MAX, LANE_BLOCKS_MAX, LANE_REPORTS_MAX, LATE_ONE_SHOT_MS, NEW_SAMPLE_HOLD_MS,
    PENDING_MAX, RETURN_SLOTS_MAX, SAMPLE_EVENTS_MAX, SAMPLE_RETRY_MS, SAMPLE_VOICES_MAX,
    SNAPSHOT_HOLD_MS, VOICES_MAX,
};
pub use prefix::{decode_prefix, encode_prefix, MediaPrefix};
pub use sample_cache::SAMPLE_CACHE_MAX_BYTES;
pub use session::{
    CloseInfo, ConfigError, End, Link, Response, Session, SessionConfig, EARLY_MEDIA_MAX_BYTES,
};
pub use takes::{Finished, Take, TakeStore, TAKES_MAX, TAKES_MAX_BYTES, TAKES_RECEIVING_MAX_BYTES};
pub use wav::{decode_wav, Wav};

/// Input that breaks the protocol. The connection that carried it closes `audio-protocol`;
/// the value names the broken rule, for diagnostics.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ProtocolError(pub &'static str);

impl std::fmt::Display for ProtocolError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "audio-protocol: {}", self.0)
    }
}

impl std::error::Error for ProtocolError {}

fn require(ok: bool, rule: &'static str) -> Result<(), ProtocolError> {
    if ok {
        Ok(())
    } else {
        Err(ProtocolError(rule))
    }
}

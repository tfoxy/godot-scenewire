//! The two-sided mixer, which schedules as the web client's mixer core does
//! (packages/render-stream-client/src/audio/mixerCore.ts).
//!
//! [`Control`] may allocate: it decodes, keeps takes and makes commands. [`Render`] belongs to
//! a real-time thread: it takes commands from a bounded queue and mixes, and never allocates,
//! frees, locks or blocks. Memory it is done with goes back through a second queue, to be
//! freed by the control side.

mod control;
mod render;

use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;

pub use control::{
    Control, FetchFailure, SampleFetch, LATE_ONE_SHOT_MS, NEW_SAMPLE_HOLD_MS, SAMPLE_RETRY_MS,
    SNAPSHOT_HOLD_MS,
};
pub use render::Render;

use crate::arriving::Arriving;
use crate::buses::BusGain;
use crate::spsc::queue;
use crate::LoopMode;

/// Commands the queue to the render side holds.
pub const COMMAND_QUEUE_MAX: usize = 1024;
/// Pieces of memory the render side holds at once. The control side reserves a place on the
/// way back before it hands one over, so a return never fails.
pub const RETURN_SLOTS_MAX: usize = 1024;
/// Scheduled sample voice commands the render side holds, a pool apart from the return slots,
/// reserved the same way. A voice's applied `voice-volumes` keeps its place. A voice whose
/// command finds the pool full is stopped.
pub const SAMPLE_EVENTS_MAX: usize = 1024;
/// Commands the control side keeps, in order, while the queue or the return slots are full.
/// One more starts a new playback epoch.
pub const PENDING_MAX: usize = 4096;
/// Cue and take voices.
pub const VOICES_MAX: usize = 64;
/// Blocks one lane holds, playing and waiting.
pub const LANE_BLOCKS_MAX: usize = 24;
/// Godot sample voices, apart from the cue and take voices.
pub const SAMPLE_VOICES_MAX: usize = 64;
const LANE_IDS: usize = 16;
/// Lane reports each side keeps until [`Control::lane_reports`] reads them.
pub const LANE_REPORTS_MAX: usize = 4096;

/// What became of a lane block.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LaneOutcome {
    /// It played on time: from `due_us` plus the lead.
    Played,
    /// It could not start by `due_us` plus the lead, and was not played.
    Late,
    /// It was not played for another reason: the lane was full or not wanted, the block was a
    /// repeat or of an old epoch, or what it belonged to stopped or was discarded before it
    /// started.
    Dropped,
}

/// One lane block, reported once.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct LaneReport {
    pub lane: u8,
    pub epoch: u32,
    pub block: u32,
    pub outcome: LaneOutcome,
}

/// The app's one output gain, which any thread may set while the mixer runs. The mixer moves to
/// it as it moves to a group gain. 0 mutes; muting stops nothing, so what plays goes on unheard.
/// A sample voice asks for nothing while it is 0.
#[derive(Clone)]
pub struct Volume(Arc<Shared>);

impl Volume {
    /// Values outside 0 to 1 are clamped, and one that is not a number is ignored.
    pub fn set(&self, volume: f64) {
        if !volume.is_nan() {
            let bits = volume.clamp(0.0, 1.0).to_bits();
            self.0.volume.store(bits, Ordering::Relaxed);
        }
    }

    pub fn get(&self) -> f64 {
        f64::from_bits(self.0.volume.load(Ordering::Relaxed))
    }
}

/// What the mixer refused or dropped, and where it stands. Counts never reset.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct Counters {
    /// Cue and take voices not started because [`VOICES_MAX`] were playing.
    pub voices_refused: u64,
    /// Sample voices not started because [`SAMPLE_VOICES_MAX`] were playing or paused.
    pub sample_voices_refused: u64,
    /// Lane blocks dropped for being late, repeated or of an old epoch.
    pub lane_blocks_late: u64,
    /// Lane blocks dropped because the lane held [`LANE_BLOCKS_MAX`].
    pub lane_blocks_over_limit: u64,
    /// Sample voices stopped because a command for them found [`SAMPLE_EVENTS_MAX`] taken.
    pub sample_voices_stopped: u64,
    /// Samples given up until the next reset: not served, or a file that cannot be decoded.
    pub samples_unplayable: u64,
    /// Requests for a sample that brought none and may be made again.
    pub sample_fetches_failed: u64,
    /// Sample voices that stay silent because their sample could not be loaded, or cannot
    /// hold the loop it was registered with.
    pub sample_voices_silent: u64,
    /// The gaps of sample voices that played a file as far as it had arrived and waited for
    /// more of it.
    pub sample_underruns: u64,
    /// Playback epochs started because the command backlog passed [`PENDING_MAX`].
    pub overflow_epochs: u64,
    /// Lane reports that found no room because nothing read them.
    pub lane_reports_lost: u64,
    /// Finished takes the store had no room for.
    pub takes_not_kept: u64,
    /// Commands the control side still keeps.
    pub commands_pending: usize,
    /// Return slots reserved.
    pub slots_in_use: usize,
    /// Places of the sample command pool reserved.
    pub sample_events_in_use: usize,
    /// The lane lead in use.
    pub lane_lead_us: u64,
}

/// What both sides read without the queues.
#[derive(Default)]
struct Shared {
    /// The playback epoch. The render side drops everything older.
    epoch: AtomicU64,
    /// Frames rendered.
    frame: AtomicU64,
    voices_refused: AtomicU64,
    sample_voices_refused: AtomicU64,
    sample_underruns: AtomicU64,
    lane_blocks_late: AtomicU64,
    lane_blocks_over_limit: AtomicU64,
    lane_lead_us: AtomicU64,
    lane_reports_lost: AtomicU64,
    /// The bits of the app's output gain.
    volume: AtomicU64,
}

#[derive(Debug, Clone, Copy)]
struct GroupState {
    gain: f64,
    /// The group's loop gate is shut: it silences the group's lanes.
    shut: bool,
}

impl Default for GroupState {
    fn default() -> Self {
        Self {
            gain: 1.0,
            shut: false,
        }
    }
}

/// What a slot holds, handed over by the control side and given back so that the last
/// reference is dropped there.
enum Memory {
    Pcm(Arc<[i16]>),
    /// A sample voice's PCM, which the sample cache or a conversion shares.
    Sample(SamplePcm),
    Groups(#[allow(dead_code)] Arc<[GroupState]>),
    Buses(#[allow(dead_code)] Arc<[BusGain]>),
    Routes(Arc<[Route]>),
    /// The slot holds a sample voice's waiting command, which has no memory of its own.
    Nothing,
}

/// What a sample voice plays.
enum SamplePcm {
    Whole(Arc<Vec<i16>>),
    /// A sample that was not whole when the voice started.
    Arriving(Arc<Arriving>),
}

struct Returned {
    slot: u16,
    /// Only dropped, on the control side.
    #[allow(dead_code)]
    memory: Memory,
}

#[derive(Debug, Clone, Copy)]
struct VoiceSpec {
    group: u32,
    volume: f64,
    pitch: f64,
}

#[derive(Debug, Clone, Copy)]
struct LaneHead {
    lane: u8,
    group: u32,
    stream: u32,
    block: u32,
    gap: bool,
    due_s: f64,
}

/// A sample voice's way into one bus: the gain into each output channel. Of the host's four
/// stereo pairs, only the front one reaches a stereo output.
#[derive(Debug, Clone, Copy)]
struct Route {
    bus: u32,
    left: f64,
    right: f64,
}

/// A sample voice's timeline, in frames at the output rate. The loop points are also in
/// seconds, as the web client states them. From `mirror_from` on, the timeline reads the
/// sample backwards, from `fold`.
///
/// Times stay in seconds wherever the web client keeps them so, because a frame count taken
/// through seconds and back is not always the same number, and it decides which frame a loop
/// or a command lands on.
#[derive(Debug, Clone, Copy)]
struct Geometry {
    looping: bool,
    loop_start_s: f64,
    loop_end_s: f64,
    loop_start: f64,
    loop_end: f64,
    length: f64,
    mirror_from: f64,
    fold: f64,
}

/// A sample's loop, in output frames: its timeline follows from these and from how much of the
/// sample there is.
#[derive(Debug, Clone, Copy)]
struct LoopPoints {
    mode: LoopMode,
    begin: f64,
    /// None: the sample's end.
    end: Option<f64>,
    output_rate: f64,
}

impl LoopPoints {
    /// The timeline over `length` frames, which is infinite while the sample's end is not
    /// known. None for a loop the sample cannot hold.
    fn geometry(&self, length: f64) -> Option<Geometry> {
        if self.mode == LoopMode::Disabled {
            return Some(Geometry {
                looping: false,
                loop_start_s: 0.0,
                loop_end_s: 0.0,
                loop_start: 0.0,
                loop_end: 0.0,
                length,
                mirror_from: f64::INFINITY,
                fold: 0.0,
            });
        }
        let begin = self.begin.min(length - 1.0);
        let end = self.end.map_or(length, |end| end.min(length));
        if end <= begin {
            return None;
        }
        // Backward and ping-pong loops play as the web client builds them: a second timeline
        // that reads the sample from its far end.
        let (start, stop, length, mirror_from, fold) = match self.mode {
            LoopMode::Backward => (0.0, end - begin, end, 0.0, end - 1.0),
            LoopMode::Pingpong => {
                let stop = 2.0 * end - begin;
                (begin, stop, stop, end, 2.0 * end - 1.0)
            }
            _ => (begin, end, length, f64::INFINITY, 0.0),
        };
        let rate = self.output_rate;
        let (loop_start_s, loop_end_s) = (start / rate, stop / rate);
        Some(Geometry {
            looping: true,
            loop_start_s,
            loop_end_s,
            loop_start: loop_start_s * rate,
            // Seconds and back can land a hair past the buffer, where WebAudio stops the loop.
            loop_end: (loop_end_s * rate).min(length),
            length,
            mirror_from,
            fold,
        })
    }

    /// The timeline while `arrived` frames are here, of all there are when `whole`. A loop
    /// wraps at the end of the file once that is known, or at its own end once that is here.
    fn geometry_of(&self, arrived: usize, whole: bool) -> Option<Geometry> {
        if whole {
            return self.geometry(arrived as f64);
        }
        let end = self.end.filter(|end| *end <= arrived as f64);
        Self { end, ..*self }.geometry(f64::INFINITY)
    }
}

#[derive(Debug, Clone, Copy)]
struct SampleSpec {
    serial: u64,
    channels: u8,
    geometry: Geometry,
    /// The loop's points, for the timeline of a sample that is arriving.
    points: LoopPoints,
    position_s: f64,
    /// When a playing loop was due to start, from which its lateness is counted.
    due_s: Option<f64>,
    pitch: f64,
    paused: bool,
    route: Route,
}

enum VoiceOp {
    Pitch(f64),
    Pause(bool),
    Stop,
    Volumes(Arc<[Route]>),
}

/// `slot` is set when the command enters the queue.
enum Command {
    /// A whole take, from its first frame.
    Play {
        slot: u16,
        pcm: Arc<[i16]>,
        voice: VoiceSpec,
    },
    /// A voice that plays a take stream's blocks as they arrive.
    Voice {
        stream: u32,
        voice: VoiceSpec,
    },
    TakeBlock {
        slot: u16,
        pcm: Arc<[i16]>,
        stream: u32,
        last: bool,
    },
    TakeAbort {
        stream: u32,
    },
    LaneBlock {
        slot: u16,
        pcm: Arc<[i16]>,
        head: LaneHead,
    },
    LaneStop {
        lane: u8,
    },
    Groups {
        slot: u16,
        table: Arc<[GroupState]>,
    },
    Buses {
        slot: u16,
        table: Arc<[BusGain]>,
    },
    SampleStart {
        slot: u16,
        pcm: SamplePcm,
        spec: SampleSpec,
    },
    /// Stops a sample voice now.
    SampleKill {
        serial: u64,
    },
    /// Takes effect `after_s` into its voice.
    SampleOp {
        slot: u16,
        serial: u64,
        after_s: f64,
        op: VoiceOp,
    },
}

impl Command {
    fn slot_mut(&mut self) -> Option<&mut u16> {
        match self {
            Self::Play { slot, .. }
            | Self::TakeBlock { slot, .. }
            | Self::LaneBlock { slot, .. }
            | Self::Groups { slot, .. }
            | Self::Buses { slot, .. }
            | Self::SampleStart { slot, .. }
            | Self::SampleOp { slot, .. } => Some(slot),
            Self::Voice { .. }
            | Self::TakeAbort { .. }
            | Self::LaneStop { .. }
            | Self::SampleKill { .. } => None,
        }
    }
}

struct Envelope {
    epoch: u64,
    command: Command,
}

/// Both sides of a mixer whose output runs at `sample_rate`, which must not be 0.
pub fn mixer(sample_rate: u32) -> (Control, Render) {
    assert!(sample_rate > 0, "a mixer needs an output rate");
    let (commands_in, commands_out) = queue(COMMAND_QUEUE_MAX);
    let (returns_in, returns_out) = queue(RETURN_SLOTS_MAX + SAMPLE_EVENTS_MAX);
    let (reports_in, reports_out) = queue(LANE_REPORTS_MAX);
    let shared = Arc::new(Shared {
        volume: AtomicU64::new(1f64.to_bits()),
        ..Shared::default()
    });
    (
        Control::new(
            sample_rate,
            commands_in,
            returns_out,
            reports_out,
            shared.clone(),
        ),
        Render::new(sample_rate, commands_out, returns_in, reports_in, shared),
    )
}

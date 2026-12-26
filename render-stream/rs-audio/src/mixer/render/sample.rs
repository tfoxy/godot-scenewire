// Adapted from sts2-couch-coop sampleEngine.ts, itself ported from Godot 4.5.1
// platform/web/js/libs/library_godot_audio.js (SampleNode); copyright 2014-present Godot Engine
// contributors, 2007-2014 Juan Linietsky and Ariel Manzur, MIT.
//! A sample voice on the render side. Its PCM is at the output rate, so at pitch 1 it copies
//! frames; at any other pitch it reads with linear interpolation, as a WebAudio buffer source
//! does. It takes its commands at their own frames.
//!
//! A command's time is kept in seconds and becomes a frame as Chromium makes it one, which
//! differs between a gain and a source.

use super::{release, Slot, NO_SLOT, QUANTUM};
use crate::buses::{bus_gain, BusGain};
use crate::mixer::{Memory, Returned, Route, SampleSpec, VoiceOp};
use crate::spsc::Producer;

/// A command that waits in a slot for its frame.
#[derive(Debug, Clone, Copy)]
pub(super) struct Event {
    at_s: f64,
    op: Op,
}

#[derive(Debug, Clone, Copy)]
enum Op {
    Pitch(f64),
    Pause(bool),
    Stop,
    /// The slot holds the routes.
    Volumes,
}

impl Event {
    /// The command for a slot, and the memory the slot then holds.
    pub fn new(at_s: f64, op: VoiceOp) -> (Self, Memory) {
        let (op, memory) = match op {
            VoiceOp::Pitch(pitch) => (Op::Pitch(pitch), Memory::Nothing),
            VoiceOp::Pause(paused) => (Op::Pause(paused), Memory::Nothing),
            VoiceOp::Stop => (Op::Stop, Memory::Nothing),
            VoiceOp::Volumes(routes) => (Op::Volumes, Memory::Routes(routes)),
        };
        (Self { at_s, op }, memory)
    }
}

/// The frame from which a gain set for `at_s` holds, with no tolerance: a time a hair past a
/// frame's waits for the next one.
pub(super) fn gain_frame(at_s: f64, output_rate: f64) -> f64 {
    (at_s * output_rate).ceil()
}

/// The frame at which a source starts or stops at `at_s`: rounding dust does not move it.
fn source_frame(at_s: f64, output_rate: f64) -> f64 {
    ((at_s * output_rate * 1024.0).round() / 1024.0).ceil()
}

/// Where a source starts reading. WebAudio rounds a start offset to a frame of its buffer.
fn start_position(position_s: f64, output_rate: f64) -> f64 {
    ((position_s * output_rate * 1024.0).round() / 1024.0).round()
}

impl Event {
    fn due_frame(&self, output_rate: f64) -> f64 {
        match self.op {
            Op::Pause(_) | Op::Stop => source_frame(self.at_s, output_rate),
            Op::Pitch(_) | Op::Volumes => gain_frame(self.at_s, output_rate),
        }
    }
}

/// The bus gains for a quantum: `before` for its first `swap` frames, then `after`.
#[derive(Clone, Copy)]
pub(super) struct Tables<'a> {
    pub before: &'a [BusGain],
    pub after: &'a [BusGain],
    pub swap: usize,
}

impl<'a> Tables<'a> {
    fn at(&self, frame: usize) -> &'a [BusGain] {
        if frame < self.swap {
            self.before
        } else {
            self.after
        }
    }
}

pub(super) struct SampleVoice {
    pub spec: SampleSpec,
    /// Holds the PCM.
    slot: u16,
    /// When the voice started, from which its commands are timed. It sounds from that
    /// quantum's first frame.
    anchor_s: f64,
    /// Holds the routes, once `voice-volumes` replaced the start's.
    routes: u16,
    /// The voice's gain into each output channel, over its routes and their buses.
    gain: [f64; 2],
    /// In frames, on the voice's timeline.
    pos: f64,
    /// The pitch being played, which changes at a quantum's boundary.
    play_pitch: f64,
    next_pitch: Option<f64>,
    /// The position the commands' own times give, from which a paused voice resumes, in
    /// seconds of the timeline.
    logical_s: f64,
    logical_at_s: f64,
    /// The waiting commands, in the order they arrived.
    head: u16,
    tail: u16,
}

/// `position` brought back into a loop it has run past the end of, in whatever unit the three
/// share.
fn wrap(looping: bool, position: f64, start: f64, end: f64) -> f64 {
    if !looping || position < end {
        return position;
    }
    // One step of the loop, as WebAudio takes it, unless the pitch carried it further.
    let back = position - (end - start);
    if back < end {
        back
    } else {
        start + (position - start) % (end - start)
    }
}

/// Both channels of the PCM at `x` frames.
fn read(pcm: &[i16], channels: usize, x: f64) -> [f64; 2] {
    let last = (pcm.len() / channels).saturating_sub(1);
    let x = x.max(0.0).min(last as f64);
    let i = x as usize;
    let frac = x - i as f64;
    let j = (i + 1).min(last);
    [0, 1].map(|channel| {
        let channel = channel.min(channels - 1);
        let a = f64::from(pcm[i * channels + channel]) / 32768.0;
        let b = f64::from(pcm[j * channels + channel]) / 32768.0;
        a + (b - a) * frac
    })
}

/// Both channels at `position` on the voice's timeline: between two of its frames.
fn sample_at(spec: &SampleSpec, pcm: &[i16], position: f64) -> [f64; 2] {
    let shape = spec.geometry;
    let channels = usize::from(spec.channels);
    let at = |frame: f64| {
        let source = if frame >= shape.mirror_from {
            shape.fold - frame
        } else {
            frame
        };
        read(pcm, channels, source)
    };
    let i = position.floor();
    let frac = position - i;
    let mut next = i + 1.0;
    if next >= shape.length {
        next = if shape.looping {
            next - (shape.loop_end - shape.loop_start)
        } else {
            i
        };
    }
    let (a, b) = (at(i), at(next));
    [a[0] + (b[0] - a[0]) * frac, a[1] + (b[1] - a[1]) * frac]
}

impl SampleVoice {
    /// A voice that starts at `now_s`. None when a one-shot has nothing left to play.
    pub fn start(mut spec: SampleSpec, slot: u16, now_s: f64, output_rate: f64) -> Option<Self> {
        let shape = spec.geometry;
        // A loop that starts late starts further on.
        if let Some(due_s) = spec.due_s {
            spec.position_s += (now_s - due_s).max(0.0) * spec.pitch;
        }
        let position_s = wrap(
            shape.looping,
            spec.position_s,
            shape.loop_start_s,
            shape.loop_end_s,
        );
        let pos = start_position(position_s, output_rate);
        if !shape.looping && pos >= shape.length {
            return None;
        }
        Some(Self {
            spec,
            slot,
            anchor_s: now_s,
            routes: NO_SLOT,
            gain: [0.0; 2],
            pos,
            play_pitch: spec.pitch,
            next_pitch: None,
            logical_s: position_s,
            logical_at_s: now_s,
            head: NO_SLOT,
            tail: NO_SLOT,
        })
    }

    pub fn anchor_s(&self) -> f64 {
        self.anchor_s
    }

    pub fn playing(&self) -> bool {
        !self.spec.paused
    }

    /// Adds `slot`, which holds an event, to the waiting commands.
    pub fn queue(&mut self, slots: &mut [Slot], slot: u16) {
        if self.head == NO_SLOT {
            self.head = slot;
        } else {
            slots[usize::from(self.tail)].next = slot;
        }
        self.tail = slot;
    }

    fn mix_routes(&mut self, slots: &[Slot], buses: &[BusGain]) {
        let routes: &[Route] = match slots.get(usize::from(self.routes)) {
            Some(Slot {
                memory: Some(Memory::Routes(routes)),
                ..
            }) => routes,
            _ => std::slice::from_ref(&self.spec.route),
        };
        self.gain = routes.iter().fold([0.0; 2], |gain, route| {
            let bus = bus_gain(buses, route.bus);
            [gain[0] + route.left * bus, gain[1] + route.right * bus]
        });
    }

    /// Applies the oldest command. True when it stops the voice.
    fn apply(
        &mut self,
        slots: &mut [Slot],
        returns: &mut Producer<Returned>,
        buses: &[BusGain],
        quantum_start: bool,
        output_rate: f64,
    ) -> bool {
        let slot = self.head;
        let held = &slots[usize::from(slot)];
        self.head = held.next;
        let Some(Event { at_s, op }) = held.event else {
            release(slots, returns, slot);
            return false;
        };
        if !self.spec.paused {
            let shape = self.spec.geometry;
            let elapsed_s = (at_s - self.logical_at_s).max(0.0);
            self.logical_s = wrap(
                shape.looping,
                self.logical_s + elapsed_s * self.spec.pitch,
                shape.loop_start_s,
                shape.loop_end_s,
            );
        }
        self.logical_at_s = at_s;
        match op {
            Op::Pitch(pitch) => {
                self.spec.pitch = pitch;
                if quantum_start {
                    self.play_pitch = pitch;
                    self.next_pitch = None;
                } else {
                    self.next_pitch = Some(pitch);
                }
            }
            Op::Pause(paused) => {
                if !paused && self.spec.paused {
                    self.pos = start_position(self.logical_s, output_rate);
                    self.play_pitch = self.spec.pitch;
                    self.next_pitch = None;
                }
                self.spec.paused = paused;
            }
            Op::Stop => {
                release(slots, returns, slot);
                return true;
            }
            Op::Volumes => {
                if self.routes != NO_SLOT {
                    release(slots, returns, self.routes);
                }
                self.routes = slot;
                self.mix_routes(slots, buses);
                return false;
            }
        }
        release(slots, returns, slot);
        false
    }

    /// Adds the voice's part of the frames from `q0`, within one quantum, to `out`, which is
    /// interleaved stereo. True once the voice has ended.
    pub fn mix(
        &mut self,
        slots: &mut [Slot],
        returns: &mut Producer<Returned>,
        tables: Tables,
        out: &mut [f32],
        q0: f64,
        output_rate: f64,
    ) -> bool {
        let count = out.len() / 2;
        let at_boundary = (q0 as u64).is_multiple_of(QUANTUM as u64);
        if at_boundary {
            if let Some(pitch) = self.next_pitch.take() {
                self.play_pitch = pitch;
            }
        }
        let shape = self.spec.geometry;
        let mut j = 0;
        while j < count {
            let mut until = count;
            if j < tables.swap {
                until = tables.swap.min(count);
            }
            self.mix_routes(slots, tables.at(j));
            while self.head != NO_SLOT {
                let Some(event) = slots[usize::from(self.head)].event else {
                    break;
                };
                let due = event.due_frame(output_rate) - q0;
                if due > j as f64 {
                    until = due.min(until as f64) as usize;
                    break;
                }
                let quantum_start = at_boundary && j == 0;
                if self.apply(slots, returns, tables.at(j), quantum_start, output_rate) {
                    return true;
                }
            }
            if !self.spec.paused {
                let pcm = slots[usize::from(self.slot)].pcm();
                for frame in out[2 * j..2 * until].chunks_exact_mut(2) {
                    if !shape.looping && self.pos >= shape.length {
                        return true;
                    }
                    let sample = sample_at(&self.spec, pcm, self.pos);
                    for channel in 0..2 {
                        frame[channel] = (f64::from(frame[channel])
                            + sample[channel] * self.gain[channel])
                            as f32;
                    }
                    self.pos = wrap(
                        shape.looping,
                        self.pos + self.play_pitch,
                        shape.loop_start,
                        shape.loop_end,
                    );
                }
            }
            j = until;
        }
        !self.spec.paused && !shape.looping && self.pos >= shape.length
    }

    /// Gives back every slot the voice holds.
    pub fn release(mut self, slots: &mut [Slot], returns: &mut Producer<Returned>) {
        release(slots, returns, self.slot);
        if self.routes != NO_SLOT {
            release(slots, returns, self.routes);
        }
        while self.head != NO_SLOT {
            let slot = self.head;
            self.head = slots[usize::from(slot)].next;
            release(slots, returns, slot);
        }
    }
}

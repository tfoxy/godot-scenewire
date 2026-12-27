// Adapted from sts2-couch-coop mixerCore.ts; copyright 2026 Tomás Fox, Apache-2.0.
//! The render side. Everything it holds is made in [`Render::new`]; nothing on the way through
//! [`Render::render`] allocates, frees, locks or blocks.
//!
//! The arithmetic is the web mixer's, in f64 with f32 gains and output, so that both produce
//! the same samples.

mod sample;

use std::sync::atomic::Ordering;
use std::sync::Arc;

use sample::{gain_frame, Event, SampleVoice, Tables};

use super::{
    Command, Envelope, GroupState, LaneHead, LaneOutcome, LaneReport, Memory, Returned, SamplePcm,
    SampleSpec, Shared, VoiceOp, VoiceSpec, COMMAND_QUEUE_MAX, LANE_BLOCKS_MAX, LANE_IDS,
    RETURN_SLOTS_MAX, SAMPLE_EVENTS_MAX, SAMPLE_VOICES_MAX, VOICES_MAX,
};
use crate::buses::BusGain;
use crate::jitter::{Jitter, LANE_LEAD_MARGIN_S, LANE_LEAD_MAX_S, LANE_LEAD_MIN_S};
use crate::spsc::{Consumer, Producer};
use crate::BLOCK_RATE;

/// Frames between two looks at the gains.
const QUANTUM: usize = 128;
/// How far ahead a take block is scheduled when it cannot follow the one before it.
const VOICE_LEAD_S: f64 = 0.005;
/// A take voice with less than this left to play has run dry, and its next block fades in.
const UNDERRUN_S: f64 = 0.001;
const FADE_S: f64 = 0.005;
/// The time constant of a gain change.
const GAIN_SMOOTHING_S: f64 = 0.015;
/// Added while nothing plays, so that an output does not take the stream for ended.
const IDLE_LEVEL: f32 = 1e-5;
const NO_SLOT: u16 = u16::MAX;

type Gains = [f32; QUANTUM];

/// One reserved place: a piece of PCM or a table, and from [`RETURN_SLOTS_MAX`] on, a sample
/// voice's command or the routes one brought.
#[derive(Default)]
struct Slot {
    memory: Option<Memory>,
    /// Voices and lanes that have yet to finish it.
    users: u16,
    /// The take stream's following block, or the voice's following command.
    next: u16,
    /// When the block arrived.
    arrival_s: f64,
    event: Option<Event>,
    /// The lane block held: its lane, epoch and number.
    lane_block: (u8, u32, u32),
}

impl Slot {
    fn pcm(&self) -> &[i16] {
        match &self.memory {
            Some(Memory::Pcm(pcm)) => pcm,
            Some(Memory::Sample(SamplePcm::Whole(pcm))) => pcm,
            _ => &[],
        }
    }
}

#[derive(Debug, Clone, Copy)]
struct Segment {
    slot: u16,
    start_frame: f64,
    /// Where the fade-in begins.
    fade_from: f64,
    fade_frames: f64,
    /// The position in the PCM, in its frames.
    pos: f64,
    started: bool,
}

impl Segment {
    fn new(slot: u16, at_s: f64, fade: bool, rate: f64) -> Self {
        Self {
            slot,
            start_frame: at_s * rate,
            fade_from: 0.0,
            fade_frames: if fade { FADE_S * rate } else { 0.0 },
            pos: 0.0,
            started: false,
        }
    }

    /// Adds this segment's part of the quantum that starts at frame `q0` to `out`, which is
    /// interleaved stereo. True once the PCM is used up.
    fn mix(&mut self, pcm: &[i16], gains: &Gains, out: &mut [f32], q0: f64, step: f64) -> bool {
        let count = out.len() / 2;
        let mut j = 0;
        if !self.started {
            let first = (self.start_frame - 1e-6).ceil();
            if first >= q0 + count as f64 {
                return false;
            }
            // A segment that is already late plays from its first frame.
            if first < q0 {
                self.fade_from = q0;
                self.pos = 0.0;
            } else {
                j = (first - q0) as usize;
                self.fade_from = self.start_frame;
                // `first` may sit a hair before the start frame, which must not read before
                // the PCM.
                self.pos = ((first - self.start_frame) * step).max(0.0);
            }
            self.started = true;
        }
        let frames = pcm.len() / 2;
        let end = frames as f64;
        let mut pos = self.pos;
        while j < count && pos < end {
            let i = pos.floor();
            let frac = pos - i;
            let i = i as usize;
            let i1 = if i + 1 < frames { i + 1 } else { i };
            let mut gain = f64::from(gains[j]);
            if self.fade_frames > 0.0 {
                let x = (q0 + j as f64 - self.fade_from) / self.fade_frames;
                if x < 1.0 {
                    gain *= x.max(0.0);
                }
            }
            for channel in 0..2 {
                let a = f64::from(pcm[2 * i + channel]) / 32768.0;
                let b = f64::from(pcm[2 * i1 + channel]) / 32768.0;
                let sample = &mut out[2 * j + channel];
                *sample = (f64::from(*sample) + (a + (b - a) * frac) * gain) as f32;
            }
            pos += step;
            j += 1;
        }
        self.pos = pos;
        // A position that is not a number would never reach the end by itself.
        pos.is_nan() || pos >= end
    }
}

#[derive(Clone, Copy)]
struct Voice {
    group: u32,
    volume: f64,
    pitch: f64,
    /// The smoothed gain.
    gain: f64,
    /// When the take block after the last one loaded would start.
    next_s: f64,
    /// No further block will come.
    done: bool,
    /// The take stream whose blocks it plays.
    stream: Option<u32>,
    segment: Option<Segment>,
    /// The newest block this voice has to play.
    last: u16,
}

struct LaneVoice {
    group: u32,
    gain: f64,
    jitter: Jitter,
    /// The newest lane epoch seen.
    epoch: Option<u32>,
    segments: [Option<Segment>; LANE_BLOCKS_MAX],
}

fn give_back(returns: &mut Producer<Returned>, slot: u16, memory: Memory) {
    if let Err(returned) = returns.push(Returned { slot, memory }) {
        // The reservation rules this out; freeing here would break the real-time contract.
        debug_assert!(false, "no room for a return");
        std::mem::forget(returned);
    }
}

/// One user of the slot is done with it.
fn release(slots: &mut [Slot], returns: &mut Producer<Returned>, slot: u16) {
    let held = &mut slots[usize::from(slot)];
    held.users -= 1;
    if held.users == 0 {
        held.event = None;
        if let Some(memory) = held.memory.take() {
            give_back(returns, slot, memory);
        }
    }
}

fn report(reports: &mut Producer<LaneReport>, shared: &Shared, report: LaneReport) {
    if reports.push(report).is_err() {
        shared.lane_reports_lost.fetch_add(1, Ordering::Relaxed);
    }
}

fn outcome_of(held: &Slot, outcome: LaneOutcome) -> LaneReport {
    let (lane, epoch, block) = held.lane_block;
    LaneReport {
        lane,
        epoch,
        block,
        outcome,
    }
}

fn head_outcome(head: &LaneHead, outcome: LaneOutcome) -> LaneReport {
    LaneReport {
        lane: head.lane,
        epoch: head.stream,
        block: head.block,
        outcome,
    }
}

/// Puts the take block in `slot` on the voice's timeline: right after the block before it, or
/// shortly from its arrival when the voice had run dry.
fn load(voice: &mut Voice, slot: u16, held: &Slot, rate: f64) {
    let frames = held.pcm().len() / 2;
    let at_s = (held.arrival_s + VOICE_LEAD_S).max(voice.next_s);
    let fade = voice.next_s < held.arrival_s + UNDERRUN_S;
    voice.next_s = at_s + frames as f64 / (f64::from(BLOCK_RATE) * voice.pitch);
    voice.segment = Some(Segment::new(slot, at_s, fade, rate));
}

fn target_gain(
    groups: Option<&(u16, Arc<[GroupState]>)>,
    group: u32,
    volume: f64,
    lane: bool,
) -> f64 {
    let state = groups
        .and_then(|(_, table)| table.get(group as usize))
        .copied()
        .unwrap_or_default();
    volume * state.gain * if lane && state.shut { 0.0 } else { 1.0 }
}

/// Takes the gain one step towards `target` for each frame of `gains`.
fn smooth(gain: &mut f64, target: f64, alpha: f64, gains: &mut [f32]) {
    for value in gains {
        *gain += (target - *gain) * alpha;
        *value = *gain as f32;
    }
}

pub struct Render {
    rate: f64,
    commands: Consumer<Envelope>,
    returns: Producer<Returned>,
    reports: Producer<LaneReport>,
    shared: Arc<Shared>,
    epoch: u64,
    frame: u64,
    /// The app's gain as it stands, on its way to the one set.
    volume: f64,
    slots: Box<[Slot]>,
    voices: Box<[Option<Voice>]>,
    voice_gains: Box<[Gains]>,
    /// By lane id; 0 names no lane.
    lanes: Box<[Option<LaneVoice>]>,
    lane_gains: Box<[Gains]>,
    lane_lead_s: f64,
    groups: Option<(u16, Arc<[GroupState]>)>,
    samples: Box<[Option<SampleVoice>]>,
    buses: Option<(u16, Arc<[BusGain]>)>,
    /// A newer bus table, and the frame it holds from.
    next_buses: Option<(u16, Arc<[BusGain]>, f64)>,
}

impl Render {
    pub(super) fn new(
        sample_rate: u32,
        commands: Consumer<Envelope>,
        returns: Producer<Returned>,
        reports: Producer<LaneReport>,
        shared: Arc<Shared>,
    ) -> Self {
        let mut render = Self {
            rate: f64::from(sample_rate),
            commands,
            returns,
            reports,
            shared,
            epoch: 0,
            frame: 0,
            volume: 1.0,
            slots: (0..RETURN_SLOTS_MAX + SAMPLE_EVENTS_MAX)
                .map(|_| Slot::default())
                .collect(),
            voices: (0..VOICES_MAX).map(|_| None).collect(),
            voice_gains: vec![[0.0; QUANTUM]; VOICES_MAX].into(),
            lanes: (0..LANE_IDS).map(|_| None).collect(),
            lane_gains: vec![[0.0; QUANTUM]; LANE_IDS].into(),
            lane_lead_s: 0.0,
            groups: None,
            samples: (0..SAMPLE_VOICES_MAX).map(|_| None).collect(),
            buses: None,
            next_buses: None,
        };
        render.set_lane_lead(LANE_LEAD_MIN_S);
        render
    }

    /// Fills `out` with the next `out.len() / 2` frames of interleaved stereo. A call may ask
    /// for any number: the work is cut at the output's quanta, not at the call's ends.
    pub fn render(&mut self, out: &mut [f32]) {
        self.take_commands();
        let whole = out.len() / 2 * 2;
        let (mut frames, odd) = out.split_at_mut(whole);
        while !frames.is_empty() {
            let to_boundary = QUANTUM - (self.frame % QUANTUM as u64) as usize;
            let at = frames.len().min(2 * to_boundary);
            let (part, rest) = frames.split_at_mut(at);
            self.mix(part);
            frames = rest;
        }
        odd.fill(0.0);
        self.shared.frame.store(self.frame, Ordering::Release);
    }

    fn take_commands(&mut self) {
        self.enter(self.shared.epoch.load(Ordering::Acquire));
        // Bounded, so that a producer that keeps pushing cannot hold the callback.
        for _ in 0..COMMAND_QUEUE_MAX {
            let Some(Envelope { epoch, command }) = self.commands.pop() else {
                break;
            };
            if epoch < self.epoch {
                self.discard(command);
                continue;
            }
            self.enter(epoch);
            self.apply(command);
        }
    }

    fn enter(&mut self, epoch: u64) {
        if epoch > self.epoch {
            self.reset();
            self.epoch = epoch;
        }
    }

    fn discard(&mut self, command: Command) {
        match command {
            Command::Play { slot, pcm, .. } | Command::TakeBlock { slot, pcm, .. } => {
                give_back(&mut self.returns, slot, Memory::Pcm(pcm));
            }
            Command::LaneBlock { slot, pcm, head } => {
                let dropped = head_outcome(&head, LaneOutcome::Dropped);
                report(&mut self.reports, &self.shared, dropped);
                give_back(&mut self.returns, slot, Memory::Pcm(pcm));
            }
            Command::Groups { slot, table } => {
                give_back(&mut self.returns, slot, Memory::Groups(table));
            }
            Command::Buses { slot, table } => {
                give_back(&mut self.returns, slot, Memory::Buses(table));
            }
            Command::SampleStart { slot, pcm, .. } => {
                give_back(&mut self.returns, slot, Memory::Sample(pcm));
            }
            Command::SampleOp { slot, op, .. } => {
                let (_, memory) = Event::new(0.0, op);
                give_back(&mut self.returns, slot, memory);
            }
            Command::Voice { .. }
            | Command::TakeAbort { .. }
            | Command::LaneStop { .. }
            | Command::SampleKill { .. } => {}
        }
    }

    fn reset(&mut self) {
        self.voices.iter_mut().for_each(|voice| *voice = None);
        for index in 0..LANE_IDS {
            if let Some(mut lane) = self.lanes[index].take() {
                self.drop_segments(&mut lane);
            }
        }
        self.samples.iter_mut().for_each(|voice| *voice = None);
        for (slot, held) in self.slots.iter_mut().enumerate() {
            held.users = 0;
            held.event = None;
            if let Some(memory) = held.memory.take() {
                give_back(&mut self.returns, slot as u16, memory);
            }
        }
        if let Some((slot, table)) = self.groups.take() {
            give_back(&mut self.returns, slot, Memory::Groups(table));
        }
        if let Some((slot, table)) = self.buses.take() {
            give_back(&mut self.returns, slot, Memory::Buses(table));
        }
        if let Some((slot, table, _)) = self.next_buses.take() {
            give_back(&mut self.returns, slot, Memory::Buses(table));
        }
        self.set_lane_lead(LANE_LEAD_MIN_S);
    }

    fn set_lane_lead(&mut self, lead_s: f64) {
        self.lane_lead_s = lead_s;
        let us = (lead_s * 1e6).round() as u64;
        self.shared.lane_lead_us.store(us, Ordering::Relaxed);
    }

    fn now_s(&self) -> f64 {
        self.frame as f64 / self.rate
    }

    /// The index of a free voice, counting a refusal when there is none.
    fn free_voice(&mut self) -> Option<usize> {
        let free = self.voices.iter().position(Option::is_none);
        if free.is_none() {
            self.shared.voices_refused.fetch_add(1, Ordering::Relaxed);
        }
        free
    }

    fn new_voice(&self, spec: VoiceSpec) -> Voice {
        Voice {
            group: spec.group,
            volume: spec.volume,
            pitch: spec.pitch,
            gain: target_gain(self.groups.as_ref(), spec.group, spec.volume, false),
            next_s: self.now_s() + VOICE_LEAD_S,
            done: false,
            stream: None,
            segment: None,
            last: NO_SLOT,
        }
    }

    fn hold(&mut self, slot: u16, pcm: Arc<[i16]>, users: u16) {
        self.occupy(slot, Memory::Pcm(pcm), users, None);
    }

    fn occupy(&mut self, slot: u16, memory: Memory, users: u16, event: Option<Event>) {
        self.slots[usize::from(slot)] = Slot {
            memory: Some(memory),
            users,
            next: NO_SLOT,
            arrival_s: self.now_s(),
            event,
            lane_block: (0, 0, 0),
        };
    }

    fn apply(&mut self, command: Command) {
        match command {
            Command::Play { slot, pcm, voice } => self.play(slot, pcm, voice),
            Command::Voice { stream, voice } => {
                if let Some(index) = self.free_voice() {
                    let mut voice = self.new_voice(voice);
                    voice.stream = Some(stream);
                    self.voices[index] = Some(voice);
                }
            }
            Command::TakeBlock {
                slot,
                pcm,
                stream,
                last,
            } => self.take_block(slot, pcm, stream, last),
            Command::TakeAbort { stream } => {
                for place in self.voices.iter_mut() {
                    let Some(voice) = place else { continue };
                    if voice.stream != Some(stream) {
                        continue;
                    }
                    voice.stream = None;
                    voice.done = true;
                    if voice.segment.is_none() {
                        *place = None;
                    }
                }
            }
            Command::LaneBlock { slot, pcm, head } => self.lane_block(slot, pcm, head),
            Command::LaneStop { lane } => {
                if let Some(mut state) = self.lanes[usize::from(lane) % LANE_IDS].take() {
                    self.drop_segments(&mut state);
                }
            }
            Command::Groups { slot, table } => {
                if let Some((slot, table)) = self.groups.replace((slot, table)) {
                    give_back(&mut self.returns, slot, Memory::Groups(table));
                }
            }
            Command::Buses { slot, table } => {
                // It holds from now, as the web client's `gain.value` does.
                let from = gain_frame(self.now_s(), self.rate);
                if let Some((slot, table, _)) = self.next_buses.replace((slot, table, from)) {
                    give_back(&mut self.returns, slot, Memory::Buses(table));
                }
            }
            Command::SampleStart { slot, pcm, spec } => self.sample_start(slot, pcm, spec),
            Command::SampleKill { serial } => self.sample_kill(serial),
            Command::SampleOp {
                slot,
                serial,
                after_s,
                op,
            } => self.sample_op(slot, serial, after_s, op),
        }
    }

    fn sample_start(&mut self, slot: u16, pcm: SamplePcm, spec: SampleSpec) {
        let Some(index) = self.samples.iter().position(Option::is_none) else {
            self.shared
                .sample_voices_refused
                .fetch_add(1, Ordering::Relaxed);
            give_back(&mut self.returns, slot, Memory::Sample(pcm));
            return;
        };
        match SampleVoice::start(spec, slot, self.now_s(), self.rate) {
            Some(voice) => {
                self.occupy(slot, Memory::Sample(pcm), 1, None);
                self.samples[index] = Some(voice);
            }
            None => give_back(&mut self.returns, slot, Memory::Sample(pcm)),
        }
    }

    fn find_sample(&self, serial: u64) -> Option<usize> {
        self.samples.iter().position(|voice| {
            voice
                .as_ref()
                .is_some_and(|voice| voice.spec.serial == serial)
        })
    }

    fn sample_kill(&mut self, serial: u64) {
        let voice = self
            .find_sample(serial)
            .and_then(|index| self.samples[index].take());
        if let Some(voice) = voice {
            voice.release(&mut self.slots, &mut self.returns);
        }
    }

    /// Keeps a command in its slot until its frame. One for a voice that is gone is returned.
    fn sample_op(&mut self, slot: u16, serial: u64, after_s: f64, op: VoiceOp) {
        let Some(index) = self.find_sample(serial) else {
            let (_, memory) = Event::new(0.0, op);
            give_back(&mut self.returns, slot, memory);
            return;
        };
        let anchor_s = self.samples[index]
            .as_ref()
            .map_or(0.0, SampleVoice::anchor_s);
        // Never before now.
        let at_s = (anchor_s + after_s).max(self.now_s());
        let (event, memory) = Event::new(at_s, op);
        self.occupy(slot, memory, 1, Some(event));
        if let Some(voice) = &mut self.samples[index] {
            voice.queue(&mut self.slots, slot);
        }
    }

    /// Makes the newer bus table the current one.
    fn swap_buses(&mut self) {
        if let Some((slot, table, _)) = self.next_buses.take() {
            if let Some((slot, table)) = self.buses.replace((slot, table)) {
                give_back(&mut self.returns, slot, Memory::Buses(table));
            }
        }
    }

    fn mix_samples(&mut self, out: &mut [f32], q0: f64) {
        if self.next_buses.as_ref().is_some_and(|next| next.2 <= q0) {
            self.swap_buses();
        }
        let before = self.buses.as_ref().map_or(&[][..], |(_, table)| table);
        let tables = match &self.next_buses {
            Some((_, after, from)) => Tables {
                before,
                after,
                swap: (from - q0) as usize,
            },
            None => Tables {
                before,
                after: before,
                swap: 0,
            },
        };
        let mut gaps = 0;
        for place in self.samples.iter_mut() {
            let Some(voice) = place else { continue };
            if voice.mix(
                &mut self.slots,
                &mut self.returns,
                tables,
                out,
                q0,
                self.rate,
                &mut gaps,
            ) {
                if let Some(voice) = place.take() {
                    voice.release(&mut self.slots, &mut self.returns);
                }
            }
        }
        if gaps > 0 {
            self.shared
                .sample_underruns
                .fetch_add(gaps, Ordering::Relaxed);
        }
        let end = q0 + (out.len() / 2) as f64;
        if self.next_buses.as_ref().is_some_and(|next| next.2 < end) {
            self.swap_buses();
        }
    }

    /// A muted one-shot takes no voice.
    fn play(&mut self, slot: u16, pcm: Arc<[i16]>, spec: VoiceSpec) {
        let audible = target_gain(self.groups.as_ref(), spec.group, spec.volume, false) > 0.0;
        let free = if audible { self.free_voice() } else { None };
        let Some(index) = free else {
            give_back(&mut self.returns, slot, Memory::Pcm(pcm));
            return;
        };
        self.hold(slot, pcm, 1);
        let mut voice = self.new_voice(spec);
        voice.done = true;
        voice.segment = Some(Segment::new(slot, self.now_s(), false, self.rate));
        self.voices[index] = Some(voice);
    }

    fn take_block(&mut self, slot: u16, pcm: Arc<[i16]>, stream: u32, last: bool) {
        let users = self
            .voices
            .iter()
            .flatten()
            .filter(|voice| voice.stream == Some(stream))
            .count() as u16;
        if users == 0 {
            give_back(&mut self.returns, slot, Memory::Pcm(pcm));
            return;
        }
        self.hold(slot, pcm, users);
        for voice in self.voices.iter_mut().flatten() {
            if voice.stream != Some(stream) {
                continue;
            }
            if voice.segment.is_none() {
                load(voice, slot, &self.slots[usize::from(slot)], self.rate);
            } else {
                // Voices still behind share this link: they play the same blocks in order.
                self.slots[usize::from(voice.last)].next = slot;
            }
            voice.last = slot;
            if last {
                voice.done = true;
                voice.stream = None;
            }
        }
    }

    fn drop_segments(&mut self, lane: &mut LaneVoice) {
        for segment in lane.segments.iter_mut().filter_map(Option::take) {
            let outcome = if segment.started {
                LaneOutcome::Played
            } else {
                LaneOutcome::Dropped
            };
            let held = &self.slots[usize::from(segment.slot)];
            report(&mut self.reports, &self.shared, outcome_of(held, outcome));
            release(&mut self.slots, &mut self.returns, segment.slot);
        }
    }

    fn lane_block(&mut self, slot: u16, pcm: Arc<[i16]>, head: LaneHead) {
        let index = usize::from(head.lane) % LANE_IDS;
        let now_s = self.now_s();
        let idle = self
            .lanes
            .iter()
            .flatten()
            .all(|lane| lane.segments.iter().all(Option::is_none));
        let mut lane = self.lanes[index].take().unwrap_or_else(|| LaneVoice {
            group: head.group,
            gain: target_gain(self.groups.as_ref(), head.group, 1.0, true),
            jitter: Jitter::default(),
            epoch: None,
            segments: [None; LANE_BLOCKS_MAX],
        });
        // The lead comes back down only with a new epoch and nothing left to play.
        if lane.epoch.is_none_or(|epoch| head.stream > epoch) && idle {
            self.set_lane_lead(LANE_LEAD_MIN_S);
        }
        lane.epoch = lane.epoch.max(Some(head.stream));

        let full = lane.segments.iter().all(Option::is_some);
        if full && lane.jitter.extends(head.stream, head.block) {
            self.shared
                .lane_blocks_over_limit
                .fetch_add(1, Ordering::Relaxed);
            let dropped = head_outcome(&head, LaneOutcome::Dropped);
            report(&mut self.reports, &self.shared, dropped);
            give_back(&mut self.returns, slot, Memory::Pcm(pcm));
            self.lanes[index] = Some(lane);
            return;
        }
        // One lead for every lane. Only a block that it can save raises it.
        let need = now_s - head.due_s + LANE_LEAD_MARGIN_S;
        let target = if need > self.lane_lead_s && need <= LANE_LEAD_MAX_S {
            need
        } else {
            self.lane_lead_s
        };
        let raised = target > self.lane_lead_s;
        let stale = lane.jitter.stale(head.stream, head.block);
        let accepted =
            lane.jitter
                .accept(head.stream, head.block, head.due_s, now_s, head.gap, target);
        if let Some(accepted) = accepted {
            if raised {
                self.set_lane_lead(target);
            }
            if accepted.new_epoch {
                self.drop_segments(&mut lane);
            }
            let fade = accepted.fade || raised;
            if let Some(free) = lane.segments.iter_mut().find(|segment| segment.is_none()) {
                *free = Some(Segment::new(slot, accepted.at_s, fade, self.rate));
                self.hold(slot, pcm, 1);
                self.slots[usize::from(slot)].lane_block = (head.lane, head.stream, head.block);
            } else {
                // Unreachable: a full lane either extends, or clears itself with a new epoch.
                let dropped = head_outcome(&head, LaneOutcome::Dropped);
                report(&mut self.reports, &self.shared, dropped);
                give_back(&mut self.returns, slot, Memory::Pcm(pcm));
            }
        } else {
            self.shared.lane_blocks_late.fetch_add(1, Ordering::Relaxed);
            let outcome = if stale {
                LaneOutcome::Dropped
            } else {
                LaneOutcome::Late
            };
            report(
                &mut self.reports,
                &self.shared,
                head_outcome(&head, outcome),
            );
            give_back(&mut self.returns, slot, Memory::Pcm(pcm));
        }
        self.lanes[index] = Some(lane);
    }

    /// Mixes frames of interleaved stereo that lie within one quantum.
    fn mix(&mut self, out: &mut [f32]) {
        let q0 = self.frame as f64;
        let playing = self
            .voices
            .iter()
            .flatten()
            .any(|voice| voice.segment.is_some())
            || self
                .lanes
                .iter()
                .flatten()
                .any(|lane| lane.segments.iter().any(Option::is_some))
            || self.samples.iter().flatten().any(SampleVoice::playing);
        out.fill(if playing { 0.0 } else { IDLE_LEVEL });
        let alpha = 1.0 - (-1.0 / (GAIN_SMOOTHING_S * self.rate)).exp();
        let base_step = f64::from(BLOCK_RATE) / self.rate;
        let count = out.len() / 2;

        for (place, gains) in self.voices.iter_mut().zip(self.voice_gains.iter_mut()) {
            let Some(voice) = place else { continue };
            let target = target_gain(self.groups.as_ref(), voice.group, voice.volume, false);
            smooth(&mut voice.gain, target, alpha, &mut gains[..count]);
            // A block that ends inside the quantum is followed by the next one.
            while let Some(segment) = voice.segment.as_mut() {
                let slot = segment.slot;
                let held = &self.slots[usize::from(slot)];
                if !segment.mix(held.pcm(), gains, out, q0, base_step * voice.pitch) {
                    break;
                }
                let next = held.next;
                release(&mut self.slots, &mut self.returns, slot);
                voice.segment = None;
                if next != NO_SLOT {
                    load(voice, next, &self.slots[usize::from(next)], self.rate);
                }
            }
            if voice.done && voice.segment.is_none() {
                *place = None;
            }
        }

        for (place, gains) in self.lanes.iter_mut().zip(self.lane_gains.iter_mut()) {
            let Some(lane) = place else { continue };
            let target = target_gain(self.groups.as_ref(), lane.group, 1.0, true);
            smooth(&mut lane.gain, target, alpha, &mut gains[..count]);
            for place in lane.segments.iter_mut() {
                let Some(segment) = place else { continue };
                let slot = segment.slot;
                let pcm = self.slots[usize::from(slot)].pcm();
                if segment.mix(pcm, gains, out, q0, base_step) {
                    let held = &self.slots[usize::from(slot)];
                    let played = outcome_of(held, LaneOutcome::Played);
                    report(&mut self.reports, &self.shared, played);
                    release(&mut self.slots, &mut self.returns, slot);
                    *place = None;
                }
            }
        }
        self.mix_samples(out, q0);
        self.apply_volume(out, playing, alpha);
        self.frame += (out.len() / 2) as u64;
    }

    /// The app's gain over the mix. The idle level is not sound, so it stays as it is.
    fn apply_volume(&mut self, out: &mut [f32], playing: bool, alpha: f64) {
        let target = f64::from_bits(self.shared.volume.load(Ordering::Relaxed));
        // Nothing has been heard yet, so the first block takes the gain as it stands.
        if self.frame == 0 {
            self.volume = target;
        }
        if target == 1.0 && self.volume == 1.0 {
            return;
        }
        let floor = if playing { 0.0 } else { IDLE_LEVEL };
        for frame in out.chunks_exact_mut(2) {
            self.volume += (target - self.volume) * alpha;
            let gain = self.volume as f32;
            for sample in frame {
                *sample = (*sample - floor) * gain + floor;
            }
        }
    }
}

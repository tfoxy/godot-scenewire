//! The control side: takes, groups and gates, the media clock, and the commands.

mod godot;

use std::collections::{HashMap, HashSet, VecDeque};
use std::sync::atomic::Ordering;
use std::sync::Arc;

pub use godot::{
    FetchFailure, SampleFetch, LATE_ONE_SHOT_MS, NEW_SAMPLE_HOLD_MS, SAMPLE_RETRY_MS,
    SNAPSHOT_HOLD_MS,
};

use godot::Godot;

use super::{
    Command, Counters, Envelope, GroupState, LaneHead, LaneOutcome, LaneReport, Returned, Shared,
    VoiceSpec, Volume, LANE_REPORTS_MAX, PENDING_MAX, RETURN_SLOTS_MAX, SAMPLE_EVENTS_MAX,
};
use crate::spsc::{Consumer, Producer};
use crate::takes::block_pcm;
use crate::{
    require, Bankset, Block, BlockKind, ClockEstimator, Cue, CueKind, Finished, Gains, KeyId, Lane,
    OutputStamp, ProtocolError, Sha256Hex, Take, TakeStore, FLAG_GAP, FLAG_LAST,
};

pub struct Control {
    rate: f64,
    /// The same rate, as the mixer was made with it.
    output_rate: u32,
    commands: Producer<Envelope>,
    returns: Consumer<Returned>,
    reports: Consumer<LaneReport>,
    /// Reports of blocks that never reached the render side, and how many found no room.
    unsent: Vec<LaneReport>,
    unsent_lost: u64,
    shared: Arc<Shared>,
    epoch: u64,
    free_slots: Vec<u16>,
    free_events: Vec<u16>,
    pending: VecDeque<Command>,
    takes: TakeStore,
    /// Take streams that have voices on the render side, so their blocks are wanted there.
    voiced: HashSet<u32>,
    group_ids: HashMap<String, u32>,
    groups: Vec<GroupState>,
    /// The loops running in each group that has had a loop cue.
    loops: HashMap<u32, HashSet<KeyId>>,
    clock: ClockEstimator,
    stamp: Option<OutputStamp>,
    godot: Godot,
    needs_snapshot: bool,
    overflow_epochs: u64,
    takes_not_kept: u64,
    sample_voices_stopped: u64,
    samples_unplayable: u64,
    sample_fetches_failed: u64,
    sample_voices_silent: u64,
}

impl Control {
    pub(super) fn new(
        sample_rate: u32,
        commands: Producer<Envelope>,
        returns: Consumer<Returned>,
        reports: Consumer<LaneReport>,
        shared: Arc<Shared>,
    ) -> Self {
        Self {
            rate: f64::from(sample_rate),
            output_rate: sample_rate,
            commands,
            returns,
            reports,
            unsent: Vec::new(),
            unsent_lost: 0,
            shared,
            epoch: 0,
            free_slots: (0..RETURN_SLOTS_MAX as u16).rev().collect(),
            free_events: (RETURN_SLOTS_MAX as u16..(RETURN_SLOTS_MAX + SAMPLE_EVENTS_MAX) as u16)
                .rev()
                .collect(),
            pending: VecDeque::new(),
            takes: TakeStore::default(),
            voiced: HashSet::new(),
            group_ids: HashMap::new(),
            groups: Vec::new(),
            loops: HashMap::new(),
            clock: ClockEstimator::default(),
            stamp: None,
            godot: Godot::default(),
            needs_snapshot: false,
            overflow_epochs: 0,
            takes_not_kept: 0,
            sample_voices_stopped: 0,
            samples_unplayable: 0,
            sample_fetches_failed: 0,
            sample_voices_silent: 0,
        }
    }

    /// The caller feeds the estimate: `reset` on `track-ready`, then each `clock` exchange.
    pub fn clock(&mut self) -> &mut ClockEstimator {
        &mut self.clock
    }

    /// The device's latest output position. Without one, a capture time is placed by the
    /// frames rendered so far.
    pub fn set_output_stamp(&mut self, stamp: Option<OutputStamp>) {
        self.stamp = stamp;
    }

    pub fn takes(&self) -> &TakeStore {
        &self.takes
    }

    /// The bank set of the snapshot; see [`TakeStore::use_bankset`].
    pub fn use_bankset(&mut self, bankset: Bankset) {
        self.takes.use_bankset(bankset);
    }

    /// Commands were dropped, so what plays no longer follows the host: only a new session's
    /// snapshot puts it right. [`Control::reset`] clears it.
    pub fn needs_snapshot(&self) -> bool {
        self.needs_snapshot
    }

    pub fn counters(&self) -> Counters {
        let load = |count: &std::sync::atomic::AtomicU64| count.load(Ordering::Relaxed);
        Counters {
            voices_refused: load(&self.shared.voices_refused),
            sample_voices_refused: load(&self.shared.sample_voices_refused),
            lane_blocks_late: load(&self.shared.lane_blocks_late),
            lane_blocks_over_limit: load(&self.shared.lane_blocks_over_limit),
            sample_voices_stopped: self.sample_voices_stopped,
            samples_unplayable: self.samples_unplayable,
            sample_fetches_failed: self.sample_fetches_failed,
            sample_voices_silent: self.sample_voices_silent,
            sample_underruns: load(&self.shared.sample_underruns),
            overflow_epochs: self.overflow_epochs,
            takes_not_kept: self.takes_not_kept,
            commands_pending: self.pending.len(),
            slots_in_use: RETURN_SLOTS_MAX - self.free_slots.len(),
            sample_events_in_use: SAMPLE_EVENTS_MAX - self.free_events.len(),
            lane_lead_us: load(&self.shared.lane_lead_us),
            lane_reports_lost: load(&self.shared.lane_reports_lost) + self.unsent_lost,
        }
    }

    /// The app's output gain, for whichever thread sets it.
    pub fn volume(&self) -> Volume {
        Volume(self.shared.clone())
    }

    /// Appends what became of the lane blocks since the last call, in no particular order.
    /// Reading takes nothing from the render side but its queue's entries.
    pub fn lane_reports(&mut self, out: &mut Vec<LaneReport>) {
        // Bounded, so that a render side that keeps reporting cannot hold the caller.
        for _ in 0..LANE_REPORTS_MAX {
            let Some(report) = self.reports.pop() else {
                break;
            };
            out.push(report);
        }
        out.append(&mut self.unsent);
    }

    /// Reports a lane block that is not handed to the render side.
    pub(crate) fn lane_dropped(&mut self, lane: u8, epoch: u32, block: u32) {
        if self.unsent.len() < LANE_REPORTS_MAX {
            self.unsent.push(LaneReport {
                lane,
                epoch,
                block,
                outcome: LaneOutcome::Dropped,
            });
        } else {
            self.unsent_lost += 1;
        }
    }

    /// Frees what the render side returned and hands it what is waiting. Every command does
    /// this; the caller also does it on each wake, so that a backlog drains without new input.
    pub fn pump(&mut self) {
        self.hand_over();
        self.trim_samples();
    }

    fn hand_over(&mut self) {
        while let Some(returned) = self.returns.pop() {
            if usize::from(returned.slot) < RETURN_SLOTS_MAX {
                self.free_slots.push(returned.slot);
            } else {
                self.free_events.push(returned.slot);
            }
        }
        while let Some(next) = self.pending.front_mut() {
            if self.commands.is_full() {
                break;
            }
            let event = match *next {
                Command::SampleOp { serial, .. } if self.free_events.is_empty() => {
                    self.stop_sample_voice(serial);
                    continue;
                }
                Command::SampleOp { .. } => true,
                _ => false,
            };
            if !event && next.slot_mut().is_some() && self.free_slots.is_empty() {
                break;
            }
            let Some(mut command) = self.pending.pop_front() else {
                break;
            };
            if let Some(slot) = command.slot_mut() {
                let free = if event {
                    &mut self.free_events
                } else {
                    &mut self.free_slots
                };
                // Checked above: a command with memory waits for a free place.
                *slot = free.pop().unwrap_or_default();
            }
            let envelope = Envelope {
                epoch: self.epoch,
                command,
            };
            if self.commands.push(envelope).is_err() {
                unreachable!("only this side fills the queue, and it was not full");
            }
        }
    }

    /// The command pool is full: the voice stops where the command for it stood, and what else
    /// waits for it is dropped.
    fn stop_sample_voice(&mut self, serial: u64) {
        self.sample_voices_stopped += 1;
        self.forget_voice(serial);
        self.pending.pop_front();
        self.pending.retain(|command| {
            !matches!(command, Command::SampleOp { serial: other, .. } if *other == serial)
        });
        self.pending.push_front(Command::SampleKill { serial });
    }

    fn send(&mut self, command: Command) {
        self.pending.push_back(command);
        self.hand_over();
        if self.pending.len() > PENDING_MAX {
            self.overflow();
        }
    }

    /// The render side fell too far behind: drop the backlog and the playback it belongs to.
    /// Gains, gates and buses are settings rather than playback, so they are sent again.
    fn overflow(&mut self) {
        self.overflow_epochs += 1;
        self.needs_snapshot = true;
        self.new_epoch();
        self.send_groups();
        self.send_buses();
    }

    fn new_epoch(&mut self) {
        for command in std::mem::take(&mut self.pending) {
            if let Command::LaneBlock { head, .. } = command {
                self.lane_dropped(head.lane, head.stream, head.block);
            }
        }
        self.voiced.clear();
        self.epoch += 1;
        self.shared.epoch.store(self.epoch, Ordering::Release);
    }

    /// A session ends: playback, streams, gains, gates, buses and sample registrations go;
    /// finished takes and decoded samples stay.
    pub fn reset(&mut self) {
        self.new_epoch();
        self.needs_snapshot = false;
        self.takes.reset_streams();
        self.group_ids.clear();
        self.groups.clear();
        self.loops.clear();
        self.reset_godot();
        self.pump();
    }

    fn group(&mut self, name: &str) -> u32 {
        if let Some(id) = self.group_ids.get(name) {
            return *id;
        }
        let id = self.groups.len() as u32;
        self.group_ids.insert(name.to_owned(), id);
        self.groups.push(GroupState::default());
        id
    }

    fn voice(&mut self, cue: &Cue) -> VoiceSpec {
        VoiceSpec {
            group: self.group(&cue.group),
            volume: cue.volume,
            pitch: cue.pitch,
        }
    }

    fn send_groups(&mut self) {
        let table: Arc<[GroupState]> = self.groups.as_slice().into();
        self.send(Command::Groups { slot: 0, table });
    }

    /// FMOD group gains; a snapshot replaces them all.
    pub fn groups(&mut self, gains: &Gains, snapshot: bool) {
        if snapshot {
            self.groups.iter_mut().for_each(|group| group.gain = 1.0);
        }
        for (name, gain) in gains {
            let id = self.group(name);
            self.groups[id as usize].gain = *gain;
        }
        self.send_groups();
    }

    /// A loop cue: a group whose loops have all stopped silences its lanes.
    pub fn gate(&mut self, cue: &Cue) {
        let id = self.group(&cue.group);
        let running = self.loops.entry(id).or_default();
        match cue.kind {
            CueKind::LoopStart => {
                running.insert(cue.key_id);
            }
            CueKind::LoopStop => {
                running.remove(&cue.key_id);
            }
            _ => running.clear(),
        }
        self.groups[id as usize].shut = running.is_empty();
        self.send_groups();
    }

    /// Plays a whole take for a one-shot cue, from its start, now.
    pub fn play(&mut self, take: &Take, cue: &Cue) {
        let voice = self.voice(cue);
        self.send(Command::Play {
            slot: 0,
            pcm: take.pcm.clone(),
            voice,
        });
    }

    /// Plays the cue's take if it is held. False means it has to come from the seat.
    pub fn play_held(&mut self, cue: &Cue) -> bool {
        let Some(take) = self.takes.peek(cue.key_id).cloned() else {
            return false;
        };
        self.play(&take, cue);
        true
    }

    /// `take-start`: the cues waiting for this take each get a voice that plays its blocks.
    pub fn take_start(
        &mut self,
        stream: u32,
        key_id: KeyId,
        frames: u32,
        cues: &[Cue],
    ) -> Result<(), ProtocolError> {
        self.takes.begin(stream, key_id, frames)?;
        if !cues.is_empty() {
            self.voiced.insert(stream);
        }
        let epoch = self.epoch;
        for cue in cues {
            let voice = self.voice(cue);
            self.send(Command::Voice { stream, voice });
            // An overflow drops the stream's playback: its other voices must not follow.
            if self.epoch != epoch {
                break;
            }
        }
        Ok(())
    }

    pub fn take_block(&mut self, block: &Block) -> Result<(), ProtocolError> {
        let pcm = self.takes.append(block)?;
        let stream = block.header.stream;
        if self.voiced.contains(&stream) {
            let last = block.header.flags & FLAG_LAST != 0;
            if last {
                self.voiced.remove(&stream);
            }
            self.send(Command::TakeBlock {
                slot: 0,
                pcm,
                stream,
                last,
            });
        }
        Ok(())
    }

    /// `take-ready`. Cues that came after `take-start` are still waiting: [`Control::play`]
    /// them with the result, whether or not it was kept.
    pub fn take_ready(
        &mut self,
        stream: u32,
        key_id: KeyId,
        hash: Sha256Hex,
    ) -> Result<Finished, ProtocolError> {
        let finished = self.takes.finish(stream, key_id, hash)?;
        self.voiced.remove(&stream);
        if !finished.kept {
            self.takes_not_kept += 1;
        }
        Ok(finished)
    }

    /// Gives a take stream up. What has arrived of it still plays.
    pub fn take_abort(&mut self, stream: u32) {
        self.takes.abort(stream);
        if self.voiced.remove(&stream) {
            self.send(Command::TakeAbort { stream });
        }
    }

    /// A lane block, received at `now_ms` on the caller's clock. `lane` is its entry in
    /// `track-ready`.
    pub fn lane_block(
        &mut self,
        block: &Block,
        lane: &Lane,
        now_ms: f64,
    ) -> Result<(), ProtocolError> {
        let header = &block.header;
        require(header.kind == BlockKind::Lane, "lane-kind")?;
        require(
            header.lane == lane.id && (1..=15).contains(&lane.id),
            "lane",
        )?;
        let current_s = self.shared.frame.load(Ordering::Acquire) as f64 / self.rate;
        let head = LaneHead {
            lane: lane.id,
            group: self.group(&lane.group),
            stream: header.stream,
            block: header.block,
            gap: header.flags & FLAG_GAP != 0,
            due_s: self
                .clock
                .output_time(header.due_us, self.stamp, current_s, now_ms),
        };
        self.send(Command::LaneBlock {
            slot: 0,
            pcm: block_pcm(block),
            head,
        });
        Ok(())
    }

    pub fn lane_stop(&mut self, lane: u8) {
        self.send(Command::LaneStop { lane });
    }
}

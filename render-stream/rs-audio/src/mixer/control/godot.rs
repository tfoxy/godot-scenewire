// Adapted from sts2-couch-coop sampleEngine.ts, itself ported from Godot 4.5.1
// platform/web/js/libs/library_godot_audio.js (Sample, SampleNode); copyright 2014-present
// Godot Engine contributors, 2007-2014 Juan Linietsky and Ariel Manzur, MIT.
//! The control side of Godot's sample voices: registrations, decoded samples, the voices
//! that wait for theirs, and the buses.

use std::collections::{HashMap, HashSet, VecDeque};
use std::sync::atomic::Ordering;
use std::sync::Arc;

use super::Control;
use crate::arriving::Arriving;
use crate::buses::{bus_gain, BusGain, Buses};
use crate::convert::{Conversion, Step, SAMPLE_SLICE_FRAMES};
use crate::decode::Bounds;
use crate::mixer::{Command, LoopPoints, Route, SamplePcm, SampleSpec, VoiceOp};
use crate::sample_cache::SampleCache;
use crate::{
    require, BusVolumes, GodotState, HostEvent, LoopMode, ProtocolError, Sample, SampleCodec,
    SampleVariant, Sha256Hex, Start,
};

/// A request that failed for the time being is made again no sooner than this.
pub const SAMPLE_RETRY_MS: f64 = 1000.0;

/// A one-shot that could not be heard is left out if it can be only this long after it began.
pub const LATE_ONE_SHOT_MS: f64 = 250.0;
/// How much of an arriving sample is made before a voice starts on it.
pub const EARLY_LEAD_MS: f64 = 60.0;
/// How long a snapshot's voices wait for the routes that follow it before they ask for samples.
pub const SNAPSHOT_HOLD_MS: f64 = 100.0;
/// How long a voice that starts within this of its sample's registration waits for the route
/// that may follow its start before it asks for the sample.
pub const NEW_SAMPLE_HOLD_MS: f64 = 10.0;
/// How often the voices are looked at again while the app's [`crate::Volume`] of zero keeps one
/// from its sample: any thread may raise it, and no wake tells of that.
const MUTED_LOOK_MS: f64 = 100.0;
/// How long before [`LATE_ONE_SHOT_MS`] is over that volume is looked at for the last time: a
/// wake may be a little late.
const LAST_LOOK_LEAD_MS: f64 = 5.0;

/// A sample asset the mixer is waiting for. Answer with [`Control::sample_data`], or with
/// [`Control::sample_piece`] and [`Control::sample_end`] as it arrives, or with
/// [`Control::sample_failed`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SampleFetch {
    pub hash: Sha256Hex,
    /// The registration's store class: false also forbids keeping the bytes.
    pub store: bool,
}

/// Why a request for a sample asset brought none.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FetchFailure {
    /// The asset is not to be had: the sample stays silent until [`Control::reset`].
    Gone,
    /// It may be had later: the sample's next voice asks again, no sooner than
    /// [`SAMPLE_RETRY_MS`] from now.
    Passing,
}

/// What became of a sample that could not be loaded.
#[derive(Debug, Clone, Copy)]
enum Failed {
    Gone,
    /// The time on the caller's clock from which a voice may ask again.
    RetryAt(f64),
}

/// A voice whose sample has not arrived. What the host says about it once it waits to be heard
/// is kept, and follows its start; before that it changes the voice itself, so that a voice that
/// could not be heard joins as it stands.
struct Waiting {
    serial: u64,
    start: Start,
    /// The capture time of its start, or of the snapshot that named it.
    t_us: u64,
    /// The capture time `position_s` is of.
    at_us: u64,
    /// The capture time the voice began, for [`LATE_ONE_SHOT_MS`].
    began_us: f64,
    position_s: f64,
    /// A snapshot's voice, which joins where it stands rather than at its beginning.
    snapshot: bool,
    paused: bool,
    route: Route,
    /// The routes that replaced the start's before the voice asked for its sample.
    routes: Option<Arc<[Route]>>,
    sample: Option<Arc<Sample>>,
    ops: Vec<(u64, VoiceOp)>,
    /// A snapshot's voice whose route may still be corrected: it asks for nothing yet.
    held: bool,
    /// A new sample's voice, whose route may follow its start: until this time on the caller's
    /// clock it asks for nothing.
    new_until_ms: Option<f64>,
    /// Found unheard before it asked for its sample.
    unheard: bool,
    /// Found to be heard: it waits for its sample, or for the variant of it this client plays.
    asked: bool,
}

impl Waiting {
    /// What the host says about a voice that has asked for nothing.
    fn change(&mut self, t_us: u64, op: VoiceOp) {
        if !self.paused {
            let elapsed_s = t_us.saturating_sub(self.at_us) as f64 / 1e6;
            self.position_s += elapsed_s * self.start.pitch;
        }
        self.at_us = self.at_us.max(t_us);
        match op {
            VoiceOp::Pitch(pitch) => self.start.pitch = pitch,
            VoiceOp::Pause(paused) => self.paused = paused,
            VoiceOp::Volumes(routes) => self.routes = Some(routes),
            VoiceOp::Stop => {}
        }
    }

    /// Whether any gain on its way to the output is not exactly zero.
    fn audible(&self, buses: &[BusGain]) -> bool {
        // Once it has asked for its sample, what the host says of it is queued.
        let queued = self.ops.iter().rev().find_map(|(_, op)| match op {
            VoiceOp::Volumes(routes) => Some(&routes[..]),
            _ => None,
        });
        queued
            .or(self.routes.as_deref())
            .unwrap_or(std::slice::from_ref(&self.route))
            .iter()
            .any(|route| {
                bus_gain(buses, route.bus) != 0.0 && (route.left != 0.0 || route.right != 0.0)
            })
    }

    /// A one-shot that went unheard is too old to be started.
    fn too_late(&self, sample: &Sample, capture_ms: f64) -> bool {
        self.unheard
            && !self.asked
            && sample.looping.mode == LoopMode::Disabled
            && capture_ms - self.began_us / 1000.0 > LATE_ONE_SHOT_MS
    }

    /// The capture time of the last look for an unheard one-shot.
    fn last_look_ms(&self) -> Option<f64> {
        let once = self.sample.as_ref()?.looping.mode == LoopMode::Disabled;
        (once && self.unheard && !self.asked)
            .then(|| self.began_us / 1000.0 + LATE_ONE_SHOT_MS - LAST_LOOK_LEAD_MS)
    }
}

#[derive(Default)]
pub(super) struct Godot {
    samples: HashMap<u32, Arc<Sample>>,
    /// When each sample was registered first, on the caller's clock.
    registered_ms: HashMap<u32, f64>,
    /// The voices not stopped, by the host's id: the serial the render side knows each by,
    /// and its start's `t`.
    voices: HashMap<u32, (u64, u64)>,
    waiting: Vec<Waiting>,
    cache: SampleCache,
    /// The assets asked for and not yet playable: their answer or its conversion is to come.
    requested: HashSet<Sha256Hex>,
    /// The assets that are arriving or are being converted, in the order they began to.
    conversions: Vec<Conversion>,
    /// The voices that started on an asset that is still converted: its hash, their serial
    /// and their sample.
    early: Vec<(Sha256Hex, u64, Arc<Sample>)>,
    failed: HashMap<Sha256Hex, Failed>,
    /// The original files that did not decode: their WAV variant is played, if announced.
    undecodable: HashSet<Sha256Hex>,
    fetches: VecDeque<SampleFetch>,
    buses: Buses,
    serial: u64,
    /// When the voices the snapshot holds back ask for their samples at the latest.
    hold_until_ms: Option<f64>,
    /// While a voice waits on a volume of 0: when to look at the volume again. It stays until
    /// that look, so that what arrives meanwhile does not put it off.
    look_ms: Option<f64>,
}

/// The asset this client plays: the original, or the WAV variant of an original that did not
/// decode.
fn played<'a>(sample: &'a Sample, undecodable: &HashSet<Sha256Hex>) -> Option<&'a SampleVariant> {
    let original = sample.variants.first()?;
    if !undecodable.contains(&original.hash) {
        return Some(original);
    }
    let wav = sample.variants.iter().find(|v| v.codec == SampleCodec::Wav);
    Some(wav.unwrap_or(original))
}

/// The loop of a sample, in output frames.
///
/// The points are rounded to output frames, as the web client's decode to the output rate
/// rounds them, so that a loop lasts the same on both.
fn loop_points(sample: &Sample, output_rate: f64) -> LoopPoints {
    // Loop units are the original variant's: frames of a WAV, else seconds.
    let original_wav = sample
        .variants
        .first()
        .is_some_and(|variant| variant.codec == SampleCodec::Wav);
    let output_frame = |point: f64| {
        if original_wav {
            (point * output_rate / sample.rate).round()
        } else {
            ((point * sample.rate).round() * output_rate / sample.rate).round()
        }
    };
    let looping = sample.looping;
    LoopPoints {
        mode: looping.mode,
        begin: output_frame(looping.begin),
        end: (looping.end != 0.0).then(|| output_frame(looping.end)),
        output_rate,
    }
}

/// Whether enough of an arriving sample is here for the voice to start: [`EARLY_LEAD_MS`] of it
/// from where the voice joins, or all the voice reads there. A backward loop reads the far end
/// first, and waits for the whole file.
fn early_enough(
    waiting: &Waiting,
    points: LoopPoints,
    arriving: &Arriving,
    capture_ms: f64,
) -> bool {
    let (arrived, whole) = arriving.state();
    if whole {
        return true;
    }
    if points.mode == LoopMode::Backward {
        return false;
    }
    let looping = points.mode != LoopMode::Disabled;
    // As `send_start` places it, and as far on as a loop has run since.
    let mut position_s = if waiting.snapshot || looping {
        waiting.position_s
    } else {
        0.0
    };
    if looping && !waiting.paused {
        let elapsed_s = (capture_ms / 1000.0 - waiting.at_us as f64 / 1e6).max(0.0);
        position_s += elapsed_s * waiting.start.pitch;
    }
    let mut position = position_s * points.output_rate;
    let mut reads = f64::INFINITY;
    if let Some(end) = points.end.filter(|_| looping) {
        let begin = points.begin.min(end);
        let stop = match points.mode {
            LoopMode::Pingpong => 2.0 * end - begin,
            _ => end,
        };
        if position >= stop && stop > begin {
            position = begin + (position - begin) % (stop - begin);
        }
        // The frame past the loop's end is what its last is read towards.
        reads = end + 1.0;
    }
    let lead = EARLY_LEAD_MS / 1000.0 * points.output_rate;
    arrived as f64 >= (position + lead).min(reads)
}

impl Control {
    /// `audio-state`'s `godot` member, which follows a [`Control::reset`].
    pub fn godot_snapshot(
        &mut self,
        state: &GodotState,
        t_us: u64,
        now_ms: f64,
    ) -> Result<(), ProtocolError> {
        self.godot.buses.snapshot(&state.buses)?;
        self.send_buses();
        self.godot.hold_until_ms = (!state.voices.is_empty()).then_some(now_ms + SNAPSHOT_HOLD_MS);
        for voice in &state.voices {
            let position_s = Some(voice.position_s);
            self.start_voice(&voice.start, t_us, position_s, voice.paused, now_ms)?;
        }
        self.start_waiting(now_ms);
        Ok(())
    }

    /// One of the Godot side's events, sent at capture time `t_us` and handled at `now_ms` on
    /// the caller's clock. Other events are ignored.
    pub fn godot_event(
        &mut self,
        event: &HostEvent,
        t_us: u64,
        now_ms: f64,
    ) -> Result<(), ProtocolError> {
        match event {
            HostEvent::Sample(sample) => {
                self.godot.registered_ms.entry(sample.id).or_insert(now_ms);
                self.register(Arc::new(sample.clone()));
            }
            HostEvent::SampleVariant { id, variant } => {
                let sample = self.godot.samples.get(id).ok_or(ProtocolError("sample"))?;
                let mut sample = Sample::clone(sample);
                sample.variants.push(*variant);
                self.register(Arc::new(sample));
            }
            HostEvent::SampleDrop { id } => {
                self.godot.samples.remove(id);
                self.godot.registered_ms.remove(id);
                self.trim_samples();
            }
            HostEvent::Start(start) => self.start_voice(start, t_us, None, false, now_ms)?,
            HostEvent::Stop { voice, .. } => self.voice_op(*voice, t_us, VoiceOp::Stop),
            HostEvent::Pause { voice, paused } => {
                self.voice_op(*voice, t_us, VoiceOp::Pause(*paused));
            }
            HostEvent::Pitch { voice, pitch } => {
                self.voice_op(*voice, t_us, VoiceOp::Pitch(*pitch));
            }
            HostEvent::VoiceVolumes { voice, buses } if self.godot.voices.contains_key(voice) => {
                let routes = self.routes(buses)?;
                self.voice_op(*voice, t_us, VoiceOp::Volumes(routes));
            }
            HostEvent::Bus { bus, op } => {
                self.godot.buses.command(*bus, op)?;
                self.send_buses();
            }
            _ => {}
        }
        // The snapshot goes on with its samples and routes; anything else ends it.
        if !matches!(event, HostEvent::Sample(_) | HostEvent::VoiceVolumes { .. }) {
            self.release_snapshot();
        }
        // A new sample's voice may yet be told its route by these.
        if !matches!(
            event,
            HostEvent::Sample(_)
                | HostEvent::Start(_)
                | HostEvent::Pause { .. }
                | HostEvent::Pitch { .. }
                | HostEvent::VoiceVolumes { .. }
        ) {
            self.release_new_samples();
        }
        self.start_waiting(now_ms);
        Ok(())
    }

    /// A message about sound that is not the Godot side's came: the voices of the snapshot and
    /// of new samples wait no longer for their routes.
    pub fn end_snapshot(&mut self, now_ms: f64) {
        let new = self.godot.waiting.iter().any(|w| w.new_until_ms.is_some());
        if new || self.godot.hold_until_ms.is_some() {
            self.release_snapshot();
            self.release_new_samples();
            self.start_waiting(now_ms);
        }
    }

    fn release_new_samples(&mut self) {
        for waiting in &mut self.godot.waiting {
            waiting.new_until_ms = None;
        }
    }

    fn release_snapshot(&mut self) {
        if self.godot.hold_until_ms.take().is_some() {
            for waiting in &mut self.godot.waiting {
                waiting.held = false;
            }
        }
    }

    /// When the voices that wait are to be looked at again, if nothing arrives before.
    pub fn voices_due_ms(&self) -> Option<f64> {
        let due = [self.godot.hold_until_ms, self.godot.look_ms];
        let new = self.godot.waiting.iter().filter_map(|w| w.new_until_ms);
        due.into_iter().flatten().chain(new).reduce(f64::min)
    }

    fn muted(&self) -> bool {
        f64::from_bits(self.shared.volume.load(Ordering::Relaxed)) == 0.0
    }

    /// Looks again at the voices that wait, at `now_ms`. The owner does this on each wake.
    pub fn wake_voices(&mut self, now_ms: f64) {
        if self.godot.hold_until_ms.is_some_and(|at| now_ms >= at) {
            self.release_snapshot();
        }
        self.start_waiting(now_ms);
    }

    /// The next asset to fetch, each once until it is answered or the session ends.
    pub fn take_fetch(&mut self) -> Option<SampleFetch> {
        self.godot.fetches.pop_front()
    }

    /// A fetched asset, whole, which [`Control::convert_sample`] then decodes and brings to
    /// the output rate. Only a WAV's header is read here: `Err` says why one cannot be played,
    /// and the sample is given up like one [`FetchFailure::Gone`]. An asset that nothing asked
    /// for since the last reset is ignored.
    pub fn sample_data(&mut self, hash: Sha256Hex, bytes: &[u8]) -> Result<(), ProtocolError> {
        self.sample_piece(hash, bytes);
        self.sample_end(hash)
    }

    /// The next bytes of a fetched asset. Voices start on it while the rest arrives, as
    /// [`Control::convert_sample`] makes enough of it. [`Control::sample_end`] or
    /// [`Control::sample_failed`] follows.
    pub fn sample_piece(&mut self, hash: Sha256Hex, bytes: &[u8]) {
        if let Some(conversion) = self.arriving_conversion(hash) {
            conversion.push(bytes);
        }
    }

    /// The asset is all here, and is the one `hash` names: the caller has checked. `Err` is as
    /// for [`Control::sample_data`].
    pub fn sample_end(&mut self, hash: Sha256Hex) -> Result<(), ProtocolError> {
        let Some(conversion) = self.arriving_conversion(hash) else {
            return Ok(());
        };
        if let Err(error) = conversion.end() {
            self.drop_conversion(hash);
            // A sample given up has no time to wait for.
            self.sample_failed(hash, FetchFailure::Gone, 0.0);
            return Err(error);
        }
        Ok(())
    }

    /// The conversion that takes the bytes of `hash`, made at the first of them.
    fn arriving_conversion(&mut self, hash: Sha256Hex) -> Option<&mut Conversion> {
        if !self.awaits_answer(hash) {
            return None;
        }
        let at = self.godot.conversions.iter().position(|c| c.hash == hash);
        let at = match at {
            Some(at) => at,
            None => {
                let Some((sample, variant)) = self.plays(hash) else {
                    // Dropped with no voice left: nothing says what its file is.
                    self.godot.requested.remove(&hash);
                    return None;
                };
                let bounds = Bounds {
                    rate: sample.rate,
                    channels: sample.channels,
                    length_ms: sample.length_ms,
                };
                let (codec, announced) = (variant.codec, variant.bytes);
                let rate = self.output_rate;
                let conversion = Conversion::new(hash, codec, bounds, announced, rate);
                self.godot.conversions.push(conversion);
                self.godot.conversions.len() - 1
            }
        };
        self.godot.conversions.get_mut(at)
    }

    fn drop_conversion(&mut self, hash: Sha256Hex) {
        self.godot.conversions.retain(|c| c.hash != hash);
    }

    /// Ends the voices that started on the asset `hash` and pass `ends`: they stay silent.
    fn end_early(&mut self, hash: Sha256Hex, ends: impl Fn(&Sample) -> bool) {
        let mut ended = Vec::new();
        self.godot.early.retain(|(of, serial, sample)| {
            let end = *of == hash && ends(sample);
            if end {
                ended.push(*serial);
            }
            !end
        });
        for serial in ended {
            // A stop the host has sent may still be ahead of the voice: it ends now.
            self.send(Command::SampleKill { serial });
            // One the host has stopped is nothing to count.
            if self.godot.voices.values().any(|voice| voice.0 == serial) {
                self.sample_voices_silent += 1;
                self.forget_voice(serial);
            }
        }
    }

    /// The sample, registered or waited for by a voice, that plays the asset `hash`.
    fn plays(&self, hash: Sha256Hex) -> Option<(&Sample, &SampleVariant)> {
        let waited = self
            .godot
            .waiting
            .iter()
            .filter_map(|waiting| waiting.sample.as_ref());
        self.godot
            .samples
            .values()
            .chain(waited)
            .find_map(|sample| {
                let variant = played(sample, &self.godot.undecodable)?;
                (variant.hash == hash).then_some((&**sample, variant))
            })
    }

    /// The asset `hash` arrived and does not decode. An original whose WAV variant the host has
    /// announced falls back to it, once; any other is given up.
    fn undecoded(&mut self, hash: Sha256Hex, now_ms: f64) {
        let falls_back = self.plays(hash).is_some_and(|(sample, variant)| {
            variant.codec != SampleCodec::Wav
                && sample.variants.iter().any(|v| v.codec == SampleCodec::Wav)
        });
        if falls_back {
            self.judge_anew(hash);
        }
        self.godot.undecodable.insert(hash);
        if falls_back {
            self.godot.requested.remove(&hash);
            self.start_waiting(now_ms);
        } else {
            self.sample_failed(hash, FetchFailure::Gone, now_ms);
        }
    }

    /// The voices that wait for the asset `hash` are to ask for another in its place: one that
    /// cannot be heard any more asks for nothing, as if it never had, and a stopped one of those
    /// is dropped.
    fn judge_anew(&mut self, hash: Sha256Hex) {
        let buses = self.godot.buses.gains();
        let muted = self.muted();
        let undecodable = &self.godot.undecodable;
        self.godot.waiting.retain_mut(|waiting| {
            let of = waiting.sample.as_deref();
            let of = of.and_then(|sample| played(sample, undecodable));
            if !waiting.asked || of.is_none_or(|variant| variant.hash != hash) {
                return true;
            }
            if !muted && waiting.audible(&buses) {
                return true;
            }
            if waiting
                .ops
                .iter()
                .any(|(_, op)| matches!(op, VoiceOp::Stop))
            {
                return false;
            }
            waiting.asked = false;
            for (t_us, op) in std::mem::take(&mut waiting.ops) {
                waiting.change(t_us, op);
            }
            true
        });
    }

    /// The body arriving for the asset `hash` will not be whole, and why is yet to be told by
    /// [`Control::sample_failed`]: the voices that play it end now and what came is dropped.
    pub(crate) fn sample_cut_off(&mut self, hash: Sha256Hex) {
        if self.awaits_answer(hash) {
            self.drop_conversion(hash);
            self.end_early(hash, |_| true);
        }
    }

    /// The request for an asset brought none, or not all of it, at `now_ms`. The voices that
    /// waited for it stay silent, those that play what had arrived end, and nothing is kept.
    pub fn sample_failed(&mut self, hash: Sha256Hex, failure: FetchFailure, now_ms: f64) {
        if !self.awaits_answer(hash) {
            return;
        }
        self.drop_conversion(hash);
        self.end_early(hash, |_| true);
        self.godot.requested.remove(&hash);
        let failed = match failure {
            FetchFailure::Gone => {
                self.samples_unplayable += 1;
                Failed::Gone
            }
            FetchFailure::Passing => {
                self.sample_fetches_failed += 1;
                Failed::RetryAt(now_ms + SAMPLE_RETRY_MS)
            }
        };
        self.godot.failed.insert(hash, failed);
        self.start_waiting(now_ms);
    }

    fn awaits_answer(&self, hash: Sha256Hex) -> bool {
        let whole = |c: &Conversion| c.hash == hash && c.whole();
        self.godot.requested.contains(&hash) && !self.godot.conversions.iter().any(whole)
    }

    /// Whether [`Control::convert_sample`] has work to do with what has arrived.
    pub fn converting(&self) -> bool {
        self.godot.conversions.iter().any(Conversion::has_work)
    }

    /// The conversion whose slice comes next: of the sample that a voice has waited for
    /// longest, else of the one that plays with the least made of it, else the first.
    fn next_conversion(&self) -> Option<usize> {
        let godot = &self.godot;
        let works = |hash: Sha256Hex| {
            let works = |c: &Conversion| c.hash == hash && c.has_work();
            godot.conversions.iter().position(works)
        };
        let waited_for = godot.waiting.iter().find_map(|waiting| {
            works(played(waiting.sample.as_deref()?, &godot.undecodable)?.hash)
        });
        let playing = || {
            godot
                .early
                .iter()
                .filter_map(|(hash, ..)| works(*hash))
                .min_by_key(|at| godot.conversions[*at].made())
        };
        waited_for
            .or_else(playing)
            .or_else(|| godot.conversions.iter().position(Conversion::has_work))
    }

    /// Converts one slice, of at most [`SAMPLE_SLICE_FRAMES`] frames, of one sample. The
    /// voices that wait for it start at `now_ms` once enough of it is made. True while work
    /// is left.
    pub fn convert_sample(&mut self, now_ms: f64) -> bool {
        let Some(at) = self.next_conversion() else {
            return false;
        };
        match self.godot.conversions[at].step(SAMPLE_SLICE_FRAMES) {
            Ok(Step::Starved) => {}
            Ok(Step::Working) => self.start_waiting(now_ms),
            Ok(Step::Made) => {
                let conversion = self.godot.conversions.remove(at);
                self.keep(conversion, now_ms);
            }
            Err(_) => {
                let hash = self.godot.conversions.remove(at).hash;
                self.end_early(hash, |_| true);
                self.undecoded(hash, now_ms);
            }
        }
        self.converting()
    }

    /// Keeps a sample that has become whole.
    fn keep(&mut self, conversion: Conversion, now_ms: f64) {
        let hash = conversion.hash;
        let early = conversion.arriving().cloned();
        let sample = conversion.finish();
        // The voices whose loop the sample turns out not to hold.
        let frames = sample.pcm.len() / usize::from(sample.channels);
        let rate = self.rate;
        let cannot_hold =
            |sample: &Sample| loop_points(sample, rate).geometry(frames as f64).is_none();
        self.end_early(hash, cannot_hold);
        let began_early = self.godot.early.iter().any(|(of, ..)| *of == hash);
        self.godot.early.retain(|(of, ..)| *of != hash);
        let godot = &mut self.godot;
        godot.requested.remove(&hash);
        let plays = |sample: &Arc<Sample>| {
            played(sample, &godot.undecodable).is_some_and(|v| v.hash == hash)
        };
        let store = godot.samples.values().any(|s| s.store && plays(s));
        godot.cache.insert(hash, sample, store);
        if let Some(early) = early.filter(|_| began_early) {
            godot.cache.hold_early(hash, early);
        }
        self.start_waiting(now_ms);
        self.trim_samples();
    }

    /// The bytes of the decoded samples held. The buffer of a file that is still arriving, which its
    /// early voices play from, is not in it.
    pub fn sample_bytes(&self) -> usize {
        self.godot.cache.bytes()
    }

    pub(super) fn trim_samples(&mut self) {
        let (samples, undecodable) = (&self.godot.samples, &self.godot.undecodable);
        self.godot.cache.trim(|| {
            samples
                .values()
                .filter(|sample| sample.store)
                .filter_map(|sample| Some(played(sample, undecodable)?.hash))
                .collect()
        });
    }

    /// Everything but the decoded samples belongs to the session.
    pub(super) fn reset_godot(&mut self) {
        self.godot = Godot {
            cache: std::mem::take(&mut self.godot.cache),
            serial: self.godot.serial,
            ..Godot::default()
        };
        self.trim_samples();
    }

    /// Drops a voice from the events the host may still send for it.
    pub(super) fn forget_voice(&mut self, serial: u64) {
        self.godot.voices.retain(|_, voice| voice.0 != serial);
    }

    pub(super) fn send_buses(&mut self) {
        let table = self.godot.buses.gains();
        self.send(Command::Buses { slot: 0, table });
    }

    fn request(&mut self, hash: Sha256Hex, store: bool) {
        if !self.godot.cache.contains(hash) && self.godot.requested.insert(hash) {
            self.godot.fetches.push_back(SampleFetch { hash, store });
        }
    }

    fn register(&mut self, sample: Arc<Sample>) {
        self.godot.samples.insert(sample.id, sample.clone());
        for waiting in &mut self.godot.waiting {
            if waiting.start.sample == sample.id {
                waiting.sample = Some(sample.clone());
            }
        }
        if let Some(variant) = played(&sample, &self.godot.undecodable) {
            self.godot.cache.set_store(variant.hash, sample.store);
        }
        self.trim_samples();
    }

    /// One route per bus; the last entry for a bus counts.
    fn routes(&self, buses: &[BusVolumes]) -> Result<Arc<[Route]>, ProtocolError> {
        let mut routes: Vec<Route> = Vec::with_capacity(buses.len());
        let mut at = HashMap::new();
        for entry in buses {
            let route = Route {
                bus: self.godot.buses.id(entry.bus)?,
                left: entry.v[0],
                right: entry.v[1],
            };
            match at.get(&route.bus) {
                Some(&at) => routes[at] = route,
                None => {
                    at.insert(route.bus, routes.len());
                    routes.push(route);
                }
            }
        }
        Ok(routes.into())
    }

    fn start_voice(
        &mut self,
        start: &Start,
        t_us: u64,
        position_s: Option<f64>,
        paused: bool,
        now_ms: f64,
    ) -> Result<(), ProtocolError> {
        require(!self.godot.voices.contains_key(&start.voice), "voice")?;
        let route = Route {
            bus: self.godot.buses.id(start.bus)?,
            left: start.volumes[0],
            right: start.volumes[1],
        };
        self.godot.serial += 1;
        let serial = self.godot.serial;
        self.godot.voices.insert(start.voice, (serial, t_us));
        // How long a snapshot's voice has played at its pitch, from where it started in its
        // file; a new one has not.
        let played_us = position_s
            .filter(|_| start.pitch > 0.0)
            .map_or(0.0, |at_s| {
                (at_s - start.offset_s).max(0.0) / start.pitch * 1e6
            });
        self.godot.waiting.push(Waiting {
            serial,
            start: *start,
            t_us,
            at_us: t_us,
            began_us: t_us as f64 - played_us,
            position_s: position_s.unwrap_or(start.offset_s),
            snapshot: position_s.is_some(),
            paused,
            route,
            routes: None,
            held: position_s.is_some(),
            new_until_ms: self
                .godot
                .registered_ms
                .get(&start.sample)
                .map(|at_ms| at_ms + NEW_SAMPLE_HOLD_MS)
                .filter(|until_ms| now_ms < *until_ms),
            unheard: false,
            asked: false,
            // A snapshot names samples before registering them.
            sample: self.godot.samples.get(&start.sample).cloned(),
            ops: Vec::new(),
        });
        Ok(())
    }

    /// Starts every waiting voice whose sample is here, asks for the samples of those that can
    /// be heard, and lets go of the voices whose sample is not to be had.
    fn start_waiting(&mut self, now_ms: f64) {
        if self.godot.waiting.is_empty() {
            self.godot.look_ms = None;
            return;
        }
        let buses = self.godot.buses.gains();
        let muted = self.muted();
        let capture_ms = now_ms + self.clock.offset_ms();
        let mut at = 0;
        while at < self.godot.waiting.len() {
            let new_until_ms = &mut self.godot.waiting[at].new_until_ms;
            if new_until_ms.is_some_and(|until_ms| now_ms >= until_ms) {
                *new_until_ms = None;
            }
            let Some(sample) = self.godot.waiting[at].sample.clone() else {
                at += 1;
                continue;
            };
            // A registration names at least one variant.
            let Some(hash) = played(&sample, &self.godot.undecodable).map(|v| v.hash) else {
                at += 1;
                continue;
            };
            // A snapshot's voice has yet to be given its route: it neither sounds nor asks.
            if self.godot.waiting[at].held {
                at += 1;
                continue;
            }
            if let Some(decoded) = self.godot.cache.get(hash) {
                let waiting = self.godot.waiting.remove(at);
                if waiting.too_late(&sample, capture_ms) {
                    self.forget_voice(waiting.serial);
                } else {
                    let pcm = SamplePcm::Whole(decoded.pcm);
                    self.send_start(waiting, &sample, pcm, decoded.channels, now_ms);
                }
                continue;
            }
            if let Some(arriving) = self.arrived_enough(at, &sample, hash, capture_ms) {
                let waiting = self.godot.waiting.remove(at);
                if waiting.too_late(&sample, capture_ms) {
                    self.forget_voice(waiting.serial);
                } else {
                    let early = (hash, waiting.serial, sample.clone());
                    self.godot.early.push(early);
                    let channels = arriving.channels() as u8;
                    let pcm = SamplePcm::Arriving(arriving);
                    self.send_start(waiting, &sample, pcm, channels, now_ms);
                }
                continue;
            }
            // A new sample's voice has yet to be given its route: it does not ask.
            if !self.godot.waiting[at].asked && self.godot.waiting[at].new_until_ms.is_some() {
                at += 1;
                continue;
            }
            let failed = self.godot.failed.get(&hash).copied();
            let gone = matches!(failed, Some(Failed::Gone));
            let waiting = &mut self.godot.waiting[at];
            if !waiting.asked && !gone {
                if muted || !waiting.audible(&buses) {
                    waiting.unheard = true;
                    at += 1;
                    continue;
                }
                if waiting.too_late(&sample, capture_ms) {
                    let waiting = self.godot.waiting.remove(at);
                    self.forget_voice(waiting.serial);
                    continue;
                }
            }
            if !self.godot.requested.contains(&hash) {
                let silent = match failed {
                    Some(Failed::Gone) => true,
                    Some(Failed::RetryAt(from_ms)) => now_ms < from_ms,
                    None => false,
                };
                if silent {
                    let waiting = self.godot.waiting.remove(at);
                    self.silence(&waiting);
                    continue;
                }
                self.godot.failed.remove(&hash);
                self.request(hash, sample.store);
            }
            self.godot.waiting[at].asked = true;
            at += 1;
        }
        let waits = muted && self.godot.waiting.iter().any(|w| w.unheard && !w.asked);
        let look_ms = match self.godot.look_ms {
            Some(at_ms) if at_ms > now_ms => at_ms,
            _ => now_ms + MUTED_LOOK_MS,
        };
        // And in time for each one-shot that is about to be too old.
        let offset_ms = self.clock.offset_ms();
        let look_ms = self
            .godot
            .waiting
            .iter()
            .filter_map(Waiting::last_look_ms)
            .map(|capture_ms| capture_ms - offset_ms)
            .filter(|at_ms| *at_ms > now_ms)
            .fold(look_ms, f64::min);
        self.godot.look_ms = waits.then_some(look_ms);
    }

    /// What has arrived of the asset `hash`, if it is enough for the voice that waits at `at`.
    fn arrived_enough(
        &self,
        at: usize,
        sample: &Sample,
        hash: Sha256Hex,
        capture_ms: f64,
    ) -> Option<Arc<Arriving>> {
        let conversion = self.godot.conversions.iter().find(|c| c.hash == hash)?;
        let arriving = conversion.arriving()?;
        let points = loop_points(sample, self.rate);
        early_enough(&self.godot.waiting[at], points, arriving, capture_ms)
            .then(|| arriving.clone())
    }

    /// A voice that will not be heard: what the host still says about it is ignored.
    fn silence(&mut self, waiting: &Waiting) {
        self.sample_voices_silent += 1;
        self.forget_voice(waiting.serial);
    }

    fn send_start(
        &mut self,
        waiting: Waiting,
        sample: &Sample,
        pcm: SamplePcm,
        channels: u8,
        now_ms: f64,
    ) {
        let (arrived, whole) = match &pcm {
            SamplePcm::Whole(pcm) => (pcm.len() / usize::from(channels), true),
            SamplePcm::Arriving(arriving) => arriving.state(),
        };
        let points = loop_points(sample, self.rate);
        // A loop the sample cannot hold.
        let Some(geometry) = points.geometry_of(arrived, whole) else {
            self.godot
                .early
                .retain(|(_, serial, _)| *serial != waiting.serial);
            self.silence(&waiting);
            return;
        };
        let start = waiting.start;
        // A loop and a snapshot's voice join where they stand, and their commands are timed from
        // there. A one-shot plays from its beginning, however late, and keeps its start's time.
        let (position_s, from_us) = if waiting.snapshot || geometry.looping {
            (waiting.position_s, waiting.at_us)
        } else {
            (0.0, waiting.t_us)
        };
        if let Some(voice) = self.godot.voices.get_mut(&start.voice) {
            voice.1 = from_us;
        }
        let due_s = (geometry.looping && !waiting.paused).then(|| {
            let current_s = self.shared.frame.load(Ordering::Acquire) as f64 / self.rate;
            self.clock
                .output_time(from_us, self.stamp, current_s, now_ms)
        });
        // Several routes follow the start as a command: until it, the voice is silent.
        let (route, routes) = match waiting.routes {
            Some(routes) if routes.len() == 1 => (routes[0], None),
            Some(routes) => {
                let silent = Route {
                    left: 0.0,
                    right: 0.0,
                    ..waiting.route
                };
                (silent, Some(routes))
            }
            None => (waiting.route, None),
        };
        let spec = SampleSpec {
            serial: waiting.serial,
            channels,
            geometry,
            points,
            position_s,
            due_s,
            pitch: start.pitch,
            paused: waiting.paused,
            route,
        };
        self.send(Command::SampleStart { slot: 0, pcm, spec });
        if let Some(routes) = routes {
            self.send_op(spec.serial, from_us, from_us, VoiceOp::Volumes(routes));
        }
        for (t_us, op) in waiting.ops {
            self.send_op(spec.serial, from_us, t_us, op);
        }
    }

    fn voice_op(&mut self, voice: u32, t_us: u64, op: VoiceOp) {
        let Some(&(serial, start_us)) = self.godot.voices.get(&voice) else {
            return;
        };
        // Nothing follows a stop.
        if matches!(op, VoiceOp::Stop) {
            self.godot.voices.remove(&voice);
        }
        let Some(at) = self.godot.waiting.iter().position(|w| w.serial == serial) else {
            self.send_op(serial, start_us, t_us, op);
            return;
        };
        let waiting = &mut self.godot.waiting[at];
        if waiting.asked {
            waiting.ops.push((t_us, op));
        } else if matches!(op, VoiceOp::Stop) {
            // It asked for nothing, and now never will.
            self.godot.waiting.remove(at);
        } else {
            waiting.change(t_us, op);
        }
    }

    /// The command takes effect `t_us - start_us` after its voice started.
    fn send_op(&mut self, serial: u64, start_us: u64, t_us: u64, op: VoiceOp) {
        let after_s = (t_us as f64 - start_us as f64) / 1e6;
        self.send(Command::SampleOp {
            slot: 0,
            serial,
            after_s,
            op,
        });
    }
}

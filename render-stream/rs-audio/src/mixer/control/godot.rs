// Adapted from sts2-couch-coop sampleEngine.ts, itself ported from Godot 4.5.1
// platform/web/js/libs/library_godot_audio.js (Sample, SampleNode); copyright 2014-present
// Godot Engine contributors, 2007-2014 Juan Linietsky and Ariel Manzur, MIT.
//! The control side of Godot's sample voices: registrations, decoded samples, the voices
//! that wait for theirs, and the buses.

use std::collections::{HashMap, HashSet, VecDeque};
use std::sync::atomic::Ordering;
use std::sync::Arc;

use super::Control;
use crate::buses::Buses;
use crate::convert::{Conversion, SAMPLE_SLICE_FRAMES};
use crate::mixer::{Command, Geometry, Route, SampleSpec, VoiceOp};
use crate::sample_cache::{Decoded, SampleCache};
use crate::{
    require, BusVolumes, GodotState, HostEvent, LoopMode, ProtocolError, Sample, SampleCodec,
    Sha256Hex, Start,
};

/// A request that failed for the time being is made again no sooner than this.
pub const SAMPLE_RETRY_MS: f64 = 1000.0;

/// A sample asset the mixer is waiting for. Answer with [`Control::sample_data`] or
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

/// A voice whose sample has not arrived. What the host says about it meanwhile is kept, and
/// follows its start.
struct Waiting {
    serial: u64,
    start: Start,
    t_us: u64,
    /// Where a snapshot's voice stands.
    position_s: Option<f64>,
    paused: bool,
    route: Route,
    sample: Option<Arc<Sample>>,
    ops: Vec<(u64, VoiceOp)>,
}

#[derive(Default)]
pub(super) struct Godot {
    samples: HashMap<u32, Arc<Sample>>,
    /// The voices not stopped, by the host's id: the serial the render side knows each by,
    /// and its start's `t`.
    voices: HashMap<u32, (u64, u64)>,
    waiting: Vec<Waiting>,
    cache: SampleCache,
    /// The assets asked for and not yet playable: their answer or its conversion is to come.
    requested: HashSet<Sha256Hex>,
    /// The assets that arrived and are being converted, in the order they arrived.
    conversions: Vec<Conversion>,
    failed: HashMap<Sha256Hex, Failed>,
    fetches: VecDeque<SampleFetch>,
    buses: Buses,
    serial: u64,
}

/// The asset this client plays: the WAV one.
fn wav_hash(sample: &Sample) -> Option<Sha256Hex> {
    sample
        .variants
        .iter()
        .find(|variant| variant.codec == SampleCodec::Wav)
        .map(|variant| variant.hash)
}

/// The loop of a sample that holds `frames` frames at the output rate.
///
/// The points are rounded to output frames, as the web client's decode to the output rate
/// rounds them, so that a loop lasts the same on both.
fn geometry(sample: &Sample, frames: usize, output_rate: f64) -> Result<Geometry, ProtocolError> {
    let length = frames as f64;
    let looping = sample.looping;
    if looping.mode == LoopMode::Disabled {
        return Ok(Geometry {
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
    let begin = output_frame(looping.begin).min(length - 1.0);
    let end = if looping.end == 0.0 {
        length
    } else {
        output_frame(looping.end).min(length)
    };
    require(end > begin, "loop")?;
    // Backward and ping-pong loops play as the web client builds them: a second timeline that
    // reads the sample from its far end.
    let (start, stop, length, mirror_from, fold) = match looping.mode {
        LoopMode::Backward => (0.0, end - begin, end, 0.0, end - 1.0),
        LoopMode::Pingpong => {
            let stop = 2.0 * end - begin;
            (begin, stop, stop, end, 2.0 * end - 1.0)
        }
        _ => (begin, end, length, f64::INFINITY, 0.0),
    };
    let (loop_start_s, loop_end_s) = (start / output_rate, stop / output_rate);
    Ok(Geometry {
        looping: true,
        loop_start_s,
        loop_end_s,
        loop_start: loop_start_s * output_rate,
        // Seconds and back can land a hair past the buffer, where WebAudio stops the loop.
        loop_end: (loop_end_s * output_rate).min(length),
        length,
        mirror_from,
        fold,
    })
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
        for voice in &state.voices {
            self.start_voice(&voice.start, t_us, Some(voice.position_s), voice.paused)?;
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
            HostEvent::Sample(sample) => self.register(Arc::new(sample.clone())),
            HostEvent::SampleVariant { id, variant } => {
                let sample = self.godot.samples.get(id).ok_or(ProtocolError("sample"))?;
                let mut sample = Sample::clone(sample);
                sample.variants.push(*variant);
                self.register(Arc::new(sample));
            }
            HostEvent::SampleDrop { id } => {
                self.godot.samples.remove(id);
                self.silence_without_wav(*id);
                self.trim_samples();
            }
            HostEvent::Start(start) => self.start_voice(start, t_us, None, false)?,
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
        self.start_waiting(now_ms);
        Ok(())
    }

    /// The next asset to fetch, each once until it is answered or the session ends.
    pub fn take_fetch(&mut self) -> Option<SampleFetch> {
        self.godot.fetches.pop_front()
    }

    /// A fetched asset, which [`Control::convert_sample`] then brings to the output rate. Only
    /// its header is read here. `Err` says why it cannot be played: the sample is given up
    /// like one [`FetchFailure::Gone`]. An asset that nothing asked for since the last reset
    /// is ignored.
    pub fn sample_data(&mut self, hash: Sha256Hex, bytes: &[u8]) -> Result<(), ProtocolError> {
        if !self.awaits_answer(hash) {
            return Ok(());
        }
        match Conversion::new(hash, bytes, self.output_rate) {
            Ok(conversion) => {
                self.godot.conversions.push(conversion);
                Ok(())
            }
            Err(error) => {
                // A sample given up has no time to wait for.
                self.sample_failed(hash, FetchFailure::Gone, 0.0);
                Err(error)
            }
        }
    }

    /// The request for an asset brought none at `now_ms`. The voices that waited for it stay
    /// silent.
    pub fn sample_failed(&mut self, hash: Sha256Hex, failure: FetchFailure, now_ms: f64) {
        if !self.awaits_answer(hash) {
            return;
        }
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
        let converting = self.godot.conversions.iter().any(|c| c.hash == hash);
        self.godot.requested.contains(&hash) && !converting
    }

    /// Whether [`Control::convert_sample`] has work to do.
    pub fn converting(&self) -> bool {
        !self.godot.conversions.is_empty()
    }

    /// Converts one slice, of at most [`SAMPLE_SLICE_FRAMES`] frames, of the sample that a
    /// voice has waited for longest, or else of the one that arrived first. The voices of a
    /// sample that becomes whole start at `now_ms`. True while work is left.
    pub fn convert_sample(&mut self, now_ms: f64) -> bool {
        let godot = &mut self.godot;
        let waited_for = godot.waiting.iter().find_map(|waiting| {
            let hash = wav_hash(waiting.sample.as_deref()?)?;
            godot.conversions.iter().position(|c| c.hash == hash)
        });
        let at = waited_for.unwrap_or(0);
        let Some(conversion) = godot.conversions.get_mut(at) else {
            return false;
        };
        if conversion.step(SAMPLE_SLICE_FRAMES) {
            let conversion = godot.conversions.remove(at);
            let hash = conversion.hash;
            godot.requested.remove(&hash);
            let store = godot
                .samples
                .values()
                .any(|sample| sample.store && wav_hash(sample) == Some(hash));
            godot.cache.insert(hash, conversion.finish(), store);
            self.start_waiting(now_ms);
            self.trim_samples();
        }
        self.converting()
    }

    /// The bytes of the decoded samples held.
    pub fn sample_bytes(&self) -> usize {
        self.godot.cache.bytes()
    }

    pub(super) fn trim_samples(&mut self) {
        let samples = &self.godot.samples;
        self.godot.cache.trim(|| {
            samples
                .values()
                .filter(|sample| sample.store)
                .filter_map(|sample| wav_hash(sample))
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
        if let Some(hash) = wav_hash(&sample) {
            self.godot.cache.set_store(hash, sample.store);
            // A stored sample is fetched ahead of its first voice. After a failure only a
            // voice asks again.
            if sample.store && !self.godot.failed.contains_key(&hash) {
                self.request(hash, true);
            }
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
        self.godot.waiting.push(Waiting {
            serial,
            start: *start,
            t_us,
            position_s,
            paused,
            route,
            // A snapshot names samples before registering them.
            sample: self.godot.samples.get(&start.sample).cloned(),
            ops: Vec::new(),
        });
        Ok(())
    }

    /// Starts every waiting voice whose sample is here, asks for the others' samples, and
    /// lets go of the voices whose sample is not to be had.
    fn start_waiting(&mut self, now_ms: f64) {
        let mut at = 0;
        while at < self.godot.waiting.len() {
            let Some(sample) = self.godot.waiting[at].sample.clone() else {
                at += 1;
                continue;
            };
            let Some(hash) = wav_hash(&sample) else {
                at += 1;
                continue;
            };
            if let Some(decoded) = self.godot.cache.get(hash) {
                let waiting = self.godot.waiting.remove(at);
                self.send_start(waiting, &sample, decoded, now_ms);
                continue;
            }
            if !self.godot.requested.contains(&hash) {
                let silent = match self.godot.failed.get(&hash) {
                    Some(Failed::Gone) => true,
                    Some(Failed::RetryAt(from_ms)) => now_ms < *from_ms,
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
            at += 1;
        }
    }

    /// The host makes no WAV variant of a sample it has dropped, so the voices of `id` that
    /// wait for one would wait for good.
    fn silence_without_wav(&mut self, id: u32) {
        let mut at = 0;
        while at < self.godot.waiting.len() {
            let waiting = &self.godot.waiting[at];
            let wav = waiting.sample.as_deref().and_then(wav_hash);
            if waiting.start.sample == id && wav.is_none() {
                let waiting = self.godot.waiting.remove(at);
                self.silence(&waiting);
            } else {
                at += 1;
            }
        }
    }

    /// A voice that will not be heard: what the host still says about it is ignored.
    fn silence(&mut self, waiting: &Waiting) {
        self.sample_voices_silent += 1;
        self.forget_voice(waiting.serial);
    }

    fn send_start(&mut self, waiting: Waiting, sample: &Sample, decoded: Decoded, now_ms: f64) {
        let frames = decoded.pcm.len() / usize::from(decoded.channels);
        // A loop the sample cannot hold.
        let Ok(geometry) = geometry(sample, frames, self.rate) else {
            self.silence(&waiting);
            return;
        };
        let start = waiting.start;
        // A one-shot plays from its beginning, however late.
        let position_s = waiting.position_s.unwrap_or(if geometry.looping {
            start.offset_s
        } else {
            0.0
        });
        let due_s = (geometry.looping && !waiting.paused).then(|| {
            let current_s = self.shared.frame.load(Ordering::Acquire) as f64 / self.rate;
            self.clock
                .output_time(waiting.t_us, self.stamp, current_s, now_ms)
        });
        let spec = SampleSpec {
            serial: waiting.serial,
            channels: decoded.channels,
            geometry,
            position_s,
            due_s,
            pitch: start.pitch,
            paused: waiting.paused,
            route: waiting.route,
        };
        self.send(Command::SampleStart {
            slot: 0,
            pcm: decoded.pcm,
            spec,
        });
        for (t_us, op) in waiting.ops {
            self.send_op(spec.serial, waiting.t_us, t_us, op);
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
        match self.godot.waiting.iter_mut().find(|w| w.serial == serial) {
            Some(waiting) => waiting.ops.push((t_us, op)),
            None => self.send_op(serial, start_us, t_us, op),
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

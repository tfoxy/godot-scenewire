//! The C ABI over one `render-stream-audio/1` track over WebTransport or a WebSocket: one handle
//! per GDScript `RsAudioTrack` object, and one render object per playback of its stream. The
//! declarations are mirrored by hand in `receiver/ext/rs_core_capi.h`.
//!
//! A handle owns the `rs-audio` session, which outlives its connections and keeps the takes, and
//! at most one [`AudioClient`]. While a connection lives, only its network thread touches the
//! session; the owner reads copies the thread publishes, sets the volume and the output latency
//! through atomics, and never waits for it. [`rsc_audio_poll`] makes the next connection once the
//! delay the session asked for is over.
//!
//! [`rsc_audio_take_render`] hands the track's render side to one playback at a time, and
//! [`rsc_audio_render_free`] gives it back. [`rsc_audio_render_mix`] is for a real-time thread:
//! it never allocates, locks or blocks. While no playback holds the render side,
//! [`rsc_audio_poll`] mixes it at wall-clock pace into nothing, so that commands do not back up.
//!
//! Only [`rsc_audio_free`] and [`rsc_audio_shutdown`] wait for a network thread; together they
//! leave no thread of an audio client running, save a WebSocket's name lookup that was still in the
//! resolver: it is not waited for, and the library stays loaded for it. A reason holds neither token
//! nor the URL's path, whatever the host puts in its own.

use render_stream_audio::{
    decode_handshake, End, Handshake, LaneOutcome, LaneReport, Link, OutputStamp, Render, Session,
    SessionConfig, Volume,
};
use render_stream_wt_client::{
    AudioClient, AudioEnd, AudioHandle, AudioSink, Options, Wake, WebSocketOptions,
};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::sync::atomic::{fence, AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, MutexGuard, OnceLock, PoisonError, Weak};
use std::time::{Duration, Instant};
use url::Url;

/// [`rsc_audio_state`] values.
pub const STATE_CLOSED: i32 = 0;
pub const STATE_CONNECTING: i32 = 1;
pub const STATE_PLAYING: i32 = 2;
pub const STATE_WAITING: i32 = 3;
pub const STATE_GIVEN_UP: i32 = 4;

/// Lane reports kept until [`rsc_audio_take_lane_reports`] takes them; the oldest go first, and are
/// counted as lost.
const LANE_REPORTS_MAX: usize = 4096;
/// Frames per step when the parked render side is mixed into nothing.
const PARKED_STEP: usize = 512;
/// The time in which the stamp the session reads closes most of its distance to the latest mix's.
const PACE_FOLLOW_MS: f64 = 500.0;
/// The most it moves, as a share of the time that passes.
const PACE_SLEW: f64 = 0.01;
/// A latest mix this far from the reading is not jitter: the output stopped, or is another one.
const PACE_SNAP_MS: f64 = 250.0;
/// After the render side changes hands the reading is the latest mix's for this long.
const PACE_SETTLE_MS: f64 = 200.0;
/// The close code and reason of the owner's close, as the session writes its own.
const CLIENT_CLOSE: (u16, &str) = (1000, "client-close");
const PANICKED: &str = "internal: the audio session panicked";
const NOT_UTF8: &str = "an argument is not UTF-8";

/// What [`rsc_audio_counters`] writes: the mixer's counts over the handle's current session, then
/// the client's own. All zero without a session.
#[repr(C)]
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct RscAudioCounters {
    pub voices_refused: u64,
    pub sample_voices_refused: u64,
    pub lane_blocks_late: u64,
    pub lane_blocks_over_limit: u64,
    pub sample_voices_stopped: u64,
    pub samples_unplayable: u64,
    pub sample_fetches_failed: u64,
    pub sample_voices_silent: u64,
    pub overflow_epochs: u64,
    pub lane_reports_lost: u64,
    pub takes_not_kept: u64,
    pub commands_pending: u64,
    pub slots_in_use: u64,
    pub sample_events_in_use: u64,
    pub lane_lead_us: u64,
    /// The bytes of the decoded samples held.
    pub sample_bytes: u64,
    /// Connections whose `track-ready` arrived.
    pub connections: u64,
}

/// The monotonic clock of the session and of the output stamp. Set by the first open, before any
/// network thread or render side exists, so that reading it never waits.
static EPOCH: OnceLock<Instant> = OnceLock::new();

fn now_ms() -> f64 {
    EPOCH
        .get()
        .map_or(0.0, |epoch| epoch.elapsed().as_secs_f64() * 1000.0)
}

fn instant_at(ms: f64) -> Instant {
    let epoch = *EPOCH.get_or_init(Instant::now);
    epoch + Duration::from_secs_f64(ms.max(0.0) / 1000.0)
}

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(PoisonError::into_inner)
}

/// A panic stops at the C boundary (where the build unwinds) and reads as `fallback`.
fn guard<T>(fallback: T, f: impl FnOnce() -> T) -> T {
    catch_unwind(AssertUnwindSafe(f)).unwrap_or(fallback)
}

/// What the owner reads: the network thread publishes it, and [`Track::poll`] between connections.
struct Published {
    state: i32,
    reason: String,
    /// When the next connection is due, on [`now_ms`]'s clock.
    retry_at_ms: f64,
    counters: RscAudioCounters,
    lane_reports: Vec<LaneReport>,
    /// Lane reports dropped from the list above over the track, for want of a taker.
    reports_dropped: u64,
}

/// What one session, its network threads and its render side share.
struct Shared {
    /// The owner closed, replaced or freed the track: the render side mixes silence.
    ended: AtomicBool,
    published: Mutex<Published>,
    /// The session, between the connection that had it and the next.
    returned: Mutex<Option<Box<Session>>>,
    /// The output's sample rate.
    rate: u32,
    /// Odd while the render side writes the three below.
    stamp_seq: AtomicU64,
    /// Frames mixed before the latest mix.
    stamp_frame: AtomicU64,
    /// When that mix ran, as the bits of [`now_ms`].
    stamp_time: AtomicU64,
    /// Who mixed it.
    stamp_holder: AtomicU64,
    /// Playbacks that have held the render side.
    holders: AtomicU64,
    /// The bits of the output latency in milliseconds.
    latency_ms: AtomicU64,
}

impl Shared {
    fn new(rate: u32) -> Self {
        Self {
            ended: AtomicBool::new(false),
            published: Mutex::new(Published {
                state: STATE_CONNECTING,
                reason: String::new(),
                retry_at_ms: 0.0,
                counters: RscAudioCounters::default(),
                lane_reports: Vec::new(),
                reports_dropped: 0,
            }),
            returned: Mutex::new(None),
            rate,
            stamp_seq: AtomicU64::new(0),
            stamp_frame: AtomicU64::new(0),
            stamp_time: AtomicU64::new(0),
            stamp_holder: AtomicU64::new(0),
            holders: AtomicU64::new(0),
            latency_ms: AtomicU64::new(0),
        }
    }

    /// From the one thread that mixes.
    fn set_stamp(&self, frame: u64, time_ms: f64, holder: u64) {
        let seq = self.stamp_seq.load(Ordering::Relaxed);
        self.stamp_seq.store(seq.wrapping_add(1), Ordering::Relaxed);
        fence(Ordering::Release);
        self.stamp_frame.store(frame, Ordering::Relaxed);
        self.stamp_time.store(time_ms.to_bits(), Ordering::Relaxed);
        self.stamp_holder.store(holder, Ordering::Relaxed);
        self.stamp_seq.store(seq.wrapping_add(2), Ordering::Release);
    }

    /// The output position: the latest mix's first frame is heard one output latency after it.
    /// None before the first mix, and when the mixing thread keeps writing. With it, who mixed: 0
    /// while no playback holds the render side, else that playback's number.
    fn stamp(&self) -> Option<(OutputStamp, u64)> {
        for _ in 0..4 {
            let before = self.stamp_seq.load(Ordering::Acquire);
            if before == 0 {
                return None;
            }
            let frame = self.stamp_frame.load(Ordering::Relaxed);
            let time_ms = f64::from_bits(self.stamp_time.load(Ordering::Relaxed));
            let holder = self.stamp_holder.load(Ordering::Relaxed);
            fence(Ordering::Acquire);
            if before.is_multiple_of(2) && self.stamp_seq.load(Ordering::Relaxed) == before {
                let latency_ms = f64::from_bits(self.latency_ms.load(Ordering::Relaxed));
                let stamp = OutputStamp {
                    output_s: frame as f64 / f64::from(self.rate),
                    time_ms: time_ms + latency_ms,
                };
                return Some((stamp, holder));
            }
        }
        None
    }
}

/// The render side and where it stands.
struct Mixer {
    render: Render,
    frames: u64,
    /// As [`Shared::stamp`] says it.
    holder: u64,
    /// A mix panicked: the render side is not to be run again.
    broken: bool,
}

impl Mixer {
    /// Fills `out`, interleaved stereo, and records when.
    fn mix(&mut self, shared: &Shared, out: &mut [f32]) {
        if self.broken || shared.ended.load(Ordering::Acquire) {
            out.fill(0.0);
            return;
        }
        shared.set_stamp(self.frames, now_ms(), self.holder);
        let render = &mut self.render;
        if catch_unwind(AssertUnwindSafe(|| render.render(out))).is_err() {
            self.broken = true;
            out.fill(0.0);
        }
        self.frames += (out.len() / 2) as u64;
    }
}

/// The render side while no playback holds it.
struct Parked {
    mixer: Option<Box<Mixer>>,
    /// The time up to which it has been mixed.
    mixed_to: Instant,
}

impl Parked {
    /// Mixes into nothing as many frames as have passed, at most one second of them.
    fn catch_up(&mut self, shared: &Shared) {
        let Some(mixer) = &mut self.mixer else {
            return;
        };
        let rate = f64::from(shared.rate);
        let due = self.mixed_to.elapsed().as_secs_f64() * rate;
        let frames = if due > rate {
            self.mixed_to = Instant::now();
            u64::from(shared.rate)
        } else {
            let frames = due as u64;
            self.mixed_to += Duration::from_secs_f64(frames as f64 / rate);
            frames
        };
        let mut scratch = [0.0f32; 2 * PARKED_STEP];
        let mut left = frames as usize;
        while left > 0 {
            let step = left.min(PARKED_STEP);
            mixer.mix(shared, &mut scratch[..2 * step]);
            left -= step;
        }
    }
}

/// The network thread's reading of the output stamp. A driver asks for several quanta at once, a
/// little early or late and not quite at its rate, so the latest mix's stamp steps at every callback;
/// and the session places each block by the stamp it reads, so a step leaves a hole or an overlap
/// between two blocks. The reading moves towards the latest mix's over [`PACE_FOLLOW_MS`], by no
/// more than [`PACE_SLEW`], but follows it at once while a new holder of the render side settles.
#[derive(Default)]
struct Pace {
    reading: Option<Reading>,
}

#[derive(Clone, Copy)]
struct Reading {
    /// Who mixed, and since when this reader has seen them.
    holder: u64,
    since_ms: f64,
    /// When output second 0 fell, as last read, and when that was.
    origin_ms: f64,
    at_ms: f64,
}

impl Pace {
    fn follow(&mut self, latest: OutputStamp, holder: u64, now_ms: f64) -> OutputStamp {
        let mixed_ms = latest.output_s * 1000.0;
        let mut origin_ms = latest.time_ms - mixed_ms;
        let mut since_ms = now_ms;
        if let Some(read) = self.reading.filter(|read| read.holder == holder) {
            since_ms = read.since_ms;
            let off = origin_ms - read.origin_ms;
            if now_ms - read.since_ms >= PACE_SETTLE_MS && off.abs() <= PACE_SNAP_MS {
                let passed = (now_ms - read.at_ms).max(0.0);
                let most = passed * PACE_SLEW;
                let step = off * (passed / PACE_FOLLOW_MS).min(1.0);
                origin_ms = read.origin_ms + step.clamp(-most, most);
            }
        }
        self.reading = Some(Reading {
            holder,
            since_ms,
            origin_ms,
            at_ms: now_ms,
        });
        OutputStamp {
            output_s: latest.output_s,
            time_ms: origin_ms + mixed_ms,
        }
    }
}

/// The session on its connection: the network thread's side.
struct Sink {
    shared: Arc<Shared>,
    /// Some until the connection ends.
    session: Option<Box<Session>>,
    secrets: Secrets,
    ready: bool,
    reports: Vec<LaneReport>,
    pace: Pace,
}

/// What no reason may show.
#[derive(Clone)]
struct Secrets {
    /// The URL's path, as [`url_paths`] gives it.
    paths: Vec<String>,
    credential: String,
    view_token: String,
}

impl Secrets {
    /// `text` without the URL's path or either token, should a transport or a host put one in it.
    fn scrub(&self, text: &str) -> String {
        let mut out = text.to_string();
        // The paths first: a token inside one would otherwise break the match.
        for path in &self.paths {
            out = out.replace(path.as_str(), "<path>");
        }
        for token in [&self.credential, &self.view_token] {
            if !token.is_empty() {
                out = out.replace(token.as_str(), "<token>");
            }
        }
        out
    }
}

/// The path of `url` as it is written and as a request sends it, the longer first. A path that is
/// empty or `/` says nothing and is left out.
fn url_paths(url: &str) -> Vec<String> {
    let url = url.trim_matches(|c: char| c <= ' ');
    let written = url.split_once("://").and_then(|(_, rest)| {
        let rest = rest.split(['?', '#']).next()?;
        rest.find(['/', '\\']).map(|at| rest[at..].to_string())
    });
    let sent = Url::parse(url).ok().map(|url| url.path().to_string());
    let mut paths: Vec<String> = written
        .into_iter()
        .chain(sent)
        .filter(|path| path.len() > 1)
        .collect();
    paths.sort_by_key(|path| std::cmp::Reverse(path.len()));
    paths.dedup();
    paths
}

struct Outbound<'a>(&'a AudioHandle);

impl Link for Outbound<'_> {
    fn send_text(&mut self, text: &str) -> bool {
        self.0.send_text(text).is_ok()
    }
    fn get(&mut self, path: &str, token: &str) -> u64 {
        // Every asset of the track is a sample, which may play while it arrives.
        self.0.get_pieces(path, token)
    }
    fn cancel(&mut self, id: u64) {
        self.0.cancel(id);
    }
    fn close(&mut self, code: u16, reason: &str) {
        self.0.close(code, reason);
    }
}

impl Sink {
    /// One input to the session, then what it left for the owner.
    fn feed(
        &mut self,
        handle: &AudioHandle,
        input: impl FnOnce(&mut Session, &mut Outbound, f64) -> Option<f64>,
    ) -> Wake {
        let Some(session) = &mut self.session else {
            return None;
        };
        let now = now_ms();
        let stamp = self
            .shared
            .stamp()
            .map(|(latest, holder)| self.pace.follow(latest, holder, now));
        session.set_output_stamp(stamp);
        let wake = input(session, &mut Outbound(handle), now_ms());
        self.publish();
        wake.map(instant_at)
    }

    fn publish(&mut self) {
        if let Some(session) = &mut self.session {
            publish(&self.shared, session, &mut self.reports);
        }
    }
}

/// Copies the session's counts and lane reports to where the owner reads them. `reports` is scratch.
fn publish(shared: &Shared, session: &mut Session, reports: &mut Vec<LaneReport>) {
    session.lane_reports(reports);
    let counters = session.counters();
    let sample_bytes = session.sample_bytes();
    let mut published = lock(&shared.published);
    published.lane_reports.append(reports);
    let over = published
        .lane_reports
        .len()
        .saturating_sub(LANE_REPORTS_MAX);
    published.lane_reports.drain(..over);
    published.reports_dropped += over as u64;
    let connections = published.counters.connections;
    published.counters = RscAudioCounters {
        voices_refused: counters.voices_refused,
        sample_voices_refused: counters.sample_voices_refused,
        lane_blocks_late: counters.lane_blocks_late,
        lane_blocks_over_limit: counters.lane_blocks_over_limit,
        sample_voices_stopped: counters.sample_voices_stopped,
        samples_unplayable: counters.samples_unplayable,
        sample_fetches_failed: counters.sample_fetches_failed,
        sample_voices_silent: counters.sample_voices_silent,
        overflow_epochs: counters.overflow_epochs,
        lane_reports_lost: counters.lane_reports_lost + published.reports_dropped,
        takes_not_kept: counters.takes_not_kept,
        commands_pending: counters.commands_pending as u64,
        slots_in_use: counters.slots_in_use as u64,
        sample_events_in_use: counters.sample_events_in_use as u64,
        lane_lead_us: counters.lane_lead_us,
        sample_bytes: sample_bytes as u64,
        connections,
    };
}

/// The link of a session without a connection: nothing goes out.
struct Unlinked;

impl Link for Unlinked {
    fn send_text(&mut self, _: &str) -> bool {
        false
    }
    fn get(&mut self, _: &str, _: &str) -> u64 {
        0
    }
    fn cancel(&mut self, _: u64) {}
    fn close(&mut self, _: u16, _: &str) {}
}

impl AudioSink for Sink {
    fn opened(&mut self, handle: &AudioHandle) -> Wake {
        self.feed(handle, |session, link, now| session.opened(link, now))
    }

    fn text(&mut self, handle: &AudioHandle, text: &str) -> Wake {
        // The session says nothing about its handshake, and the owner is to see when it played.
        if !self.ready && matches!(decode_handshake(text), Ok(Handshake::Ready(_))) {
            self.ready = true;
            let mut published = lock(&self.shared.published);
            published.state = STATE_PLAYING;
            published.reason.clear();
            published.counters.connections += 1;
        }
        self.feed(handle, |session, link, now| session.text(link, now, text))
    }

    fn binary(&mut self, handle: &AudioHandle, message: Vec<u8>) -> Wake {
        self.feed(handle, |session, link, now| {
            session.binary(link, now, &message)
        })
    }

    fn take_block(&mut self, handle: &AudioHandle, key_id: [u8; 16], block: Vec<u8>) -> Wake {
        self.feed(handle, |session, link, now| {
            session.take_block(link, now, key_id, &block)
        })
    }

    fn take_end(&mut self, handle: &AudioHandle, key_id: [u8; 16]) -> Wake {
        self.feed(handle, |session, link, now| {
            session.take_end(link, now, key_id)
        })
    }

    fn take_abandoned(&mut self, handle: &AudioHandle, key_id: [u8; 16]) -> Wake {
        self.feed(handle, |session, link, now| {
            session.take_abandoned(link, now, key_id)
        })
    }

    fn lane_block(&mut self, handle: &AudioHandle, lane: u8, block: Vec<u8>) -> Wake {
        self.feed(handle, |session, link, now| {
            session.lane_block(link, now, lane, &block)
        })
    }

    fn resource_head(&mut self, handle: &AudioHandle, id: u64, status: u16) -> Wake {
        // The carrier asks for no coding and refuses any.
        self.feed(handle, |session, link, now| {
            session.resource_head(link, now, id, status, 0)
        })
    }

    fn resource_piece(&mut self, handle: &AudioHandle, id: u64, bytes: &[u8]) -> Wake {
        self.feed(handle, |session, link, now| {
            session.resource_piece(link, now, id, bytes)
        })
    }

    fn resource_end(&mut self, handle: &AudioHandle, id: u64, result: Result<(), String>) -> Wake {
        self.feed(handle, |session, link, now| {
            let result = result.as_ref().copied().map_err(String::as_str);
            session.resource_end(link, now, id, result)
        })
    }

    fn wake(&mut self, handle: &AudioHandle) -> Wake {
        self.feed(handle, |session, link, now| session.wake(link, now))
    }

    fn closed(&mut self, _: &AudioHandle, end: AudioEnd) {
        let Some(session) = &mut self.session else {
            return;
        };
        let end = match &end {
            AudioEnd::Closed { code, reason } => End::Closed {
                code: *code,
                reason,
            },
            AudioEnd::NoAnswer => End::NoAnswer,
            AudioEnd::Refused(status) => End::Refused(*status),
            AudioEnd::Fault(why) => End::Fault(why),
        };
        let now = now_ms();
        let info = session.closed(now, end);
        self.publish();
        let mut published = lock(&self.shared.published);
        published.reason = match &info.detail {
            Some(detail) => self.secrets.scrub(&format!("{}: {detail}", info.reason)),
            None => self.secrets.scrub(&info.reason),
        };
        match info.reconnect_ms {
            Some(delay) => {
                published.state = STATE_WAITING;
                published.retry_at_ms = now + delay;
            }
            None => published.state = STATE_GIVEN_UP,
        }
    }
}

impl Drop for Sink {
    /// The session goes back for the next connection, unless it is what panicked.
    fn drop(&mut self) {
        if !std::thread::panicking() {
            *lock(&self.shared.returned) = self.session.take();
        }
    }
}

/// What a connection is made with.
struct Address {
    url: String,
    connect_timeout: Option<Duration>,
    carrier: Carrier,
}

enum Carrier {
    WebTransport {
        hashes: Vec<String>,
        prefix: Option<[u8; 16]>,
    },
    WebSocket {
        resource_base: String,
        authorities_pem: String,
    },
}

impl Address {
    /// Starts a connection to the address that delivers to `sink`.
    fn client(&self, sink: Box<dyn AudioSink>) -> Result<AudioClient, String> {
        match &self.carrier {
            Carrier::WebTransport { hashes, prefix } => {
                let mut options = Options::new(self.url.clone(), hashes.clone(), 0);
                if let Some(timeout) = self.connect_timeout {
                    options.connect_timeout = timeout;
                }
                options.connection_id_prefix = *prefix;
                AudioClient::open(options, sink)
            }
            Carrier::WebSocket {
                resource_base,
                authorities_pem,
            } => {
                let mut options = WebSocketOptions::new(self.url.clone(), resource_base.clone());
                if let Some(timeout) = self.connect_timeout {
                    options.connect_timeout = timeout;
                }
                options.authorities_pem.clone_from(authorities_pem);
                AudioClient::open_websocket(options, sink)
            }
        }
    }
}

/// One open track: its session and what reaches it.
struct Live {
    shared: Arc<Shared>,
    address: Address,
    secrets: Secrets,
    volume: Volume,
    parked: Arc<Mutex<Parked>>,
    client: Option<AudioClient>,
}

impl Live {
    /// Starts a connection that takes `session`. Err: why none was started.
    fn connect(&mut self, session: Box<Session>) -> Result<(), String> {
        {
            let mut published = lock(&self.shared.published);
            published.state = STATE_CONNECTING;
        }
        let sink = Sink {
            shared: self.shared.clone(),
            session: Some(session),
            secrets: self.secrets.clone(),
            ready: false,
            reports: Vec::new(),
            pace: Pace::default(),
        };
        // A refused open drops the sink, which hands the session back.
        match self.address.client(Box::new(sink)) {
            Ok(client) => {
                self.client = Some(client);
                Ok(())
            }
            Err(why) => Err(self.secrets.scrub(&why)),
        }
    }

    /// Stops the sound and tells the connection to end, without waiting for it.
    fn end(mut self) -> Option<AudioClient> {
        self.shared.ended.store(true, Ordering::Release);
        let mut client = self.client.take()?;
        client.handle().close(CLIENT_CLOSE.0, CLIENT_CLOSE.1);
        // The close goes out first; this only bounds how long the thread may take over it.
        client.shutdown();
        Some(client)
    }
}

struct Track {
    live: Option<Live>,
    /// Told to end; each is dropped once its thread has finished.
    retired: Vec<AudioClient>,
    volume: f64,
    latency_ms: f64,
    /// Why the last open was refused.
    refused: String,
}

impl Track {
    fn end(&mut self) {
        if let Some(client) = self.live.take().and_then(Live::end) {
            self.retired.push(client);
        }
    }

    /// Dropping a finished client does not block.
    fn reap(&mut self) {
        self.retired.retain(|client| !client.finished());
    }

    fn poll(&mut self) {
        self.reap();
        let Some(live) = &mut self.live else {
            return;
        };
        lock(&live.parked).catch_up(&live.shared);
        if live
            .client
            .as_ref()
            .is_some_and(|client| !client.finished())
        {
            return;
        }
        // The thread has ended, so dropping the client does not block.
        live.client = None;
        // With no connection the session is here, and the render side still answers for the
        // blocks it had: collect what it gave back and reported.
        if let Some(session) = lock(&live.shared.returned).as_deref_mut() {
            session.wake(&mut Unlinked, now_ms());
            publish(&live.shared, session, &mut Vec::new());
        }
        let (state, retry_at_ms) = {
            let published = lock(&live.shared.published);
            (published.state, published.retry_at_ms)
        };
        if state == STATE_GIVEN_UP {
            return;
        }
        if state == STATE_WAITING && now_ms() < retry_at_ms {
            return;
        }
        let session = lock(&live.shared.returned).take();
        let failed = match session {
            // It did not come back: a call of its own ended the network thread.
            None => Some(PANICKED.to_string()),
            Some(session) if state == STATE_WAITING => live.connect(session).err(),
            // The thread ended without saying how.
            Some(_) => Some(PANICKED.to_string()),
        };
        if let Some(reason) = failed {
            let mut published = lock(&live.shared.published);
            published.state = STATE_GIVEN_UP;
            published.reason = reason;
        }
    }
}

/// Every handle's track, so that [`rsc_audio_shutdown`] reaches the ones never freed.
static LIVE: Mutex<Vec<Weak<Mutex<Track>>>> = Mutex::new(Vec::new());

/// The C handle.
pub struct RscAudio {
    track: Arc<Mutex<Track>>,
    /// The last reason's bytes, valid until the next call on the handle.
    data: Vec<u8>,
    /// The last lane reports taken, four words each.
    reports: Vec<i64>,
}

/// One playback's render side.
pub struct RscAudioRender {
    /// Some until it is given back.
    mixer: Option<Box<Mixer>>,
    shared: Arc<Shared>,
    home: Weak<Mutex<Parked>>,
}

unsafe fn text<'a>(ptr: *const u8, len: usize) -> Option<&'a str> {
    if len == 0 || ptr.is_null() {
        return Some("");
    }
    std::str::from_utf8(std::slice::from_raw_parts(ptr, len)).ok()
}

/// A connect timeout argument: 0 takes the client's default.
fn timeout(ms: u32) -> Option<Duration> {
    (ms > 0).then(|| Duration::from_millis(u64::from(ms)))
}

/// 32 hex digits, or empty for none.
fn connection_id_prefix(hex: &str) -> Result<Option<[u8; 16]>, String> {
    if hex.is_empty() {
        return Ok(None);
    }
    // from_str_radix alone would take a sign.
    if hex.len() == 32 && hex.bytes().all(|c| c.is_ascii_hexdigit()) {
        if let Ok(value) = u128::from_str_radix(hex, 16) {
            return Ok(Some(value.to_be_bytes()));
        }
    }
    Err("the connection ID prefix is not 32 hex digits".to_string())
}

#[no_mangle]
pub extern "C" fn rsc_audio_new() -> *mut RscAudio {
    let track = Arc::new(Mutex::new(Track {
        live: None,
        retired: Vec::new(),
        volume: 1.0,
        latency_ms: 0.0,
        refused: String::new(),
    }));
    let mut live = lock(&LIVE);
    live.retain(|t| t.strong_count() > 0);
    live.push(Arc::downgrade(&track));
    Box::into_raw(Box::new(RscAudio {
        track,
        data: Vec::new(),
        reports: Vec::new(),
    }))
}

/// Ends the track and joins its network threads (the module comment has the one exception). A
/// render side still held mixes silence.
///
/// # Safety
/// `h` came from `rsc_audio_new()` and is not used afterwards.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_free(h: *mut RscAudio) {
    if !h.is_null() {
        let h = Box::from_raw(h);
        guard((), || {
            let clients = {
                let mut track = lock(&h.track);
                track.end();
                std::mem::take(&mut track.retired)
            };
            // Joined outside the lock.
            drop(clients);
        });
    }
}

/// Ends every track still alive and joins its network threads, before the library is unloaded (the
/// module comment has the one exception). The handles stay usable and are closed.
#[no_mangle]
pub extern "C" fn rsc_audio_shutdown() {
    guard((), || {
        let live: Vec<_> = lock(&LIVE).iter().filter_map(Weak::upgrade).collect();
        // Every thread is told to end before the first join, so the joins run out together.
        let clients: Vec<AudioClient> = live
            .iter()
            .flat_map(|track| {
                let mut track = lock(track);
                track.end();
                std::mem::take(&mut track.retired)
            })
            .collect();
        drop(clients);
    });
}

/// What both carriers' opens take, apart from where to connect.
struct Common<'a> {
    credential: Option<&'a str>,
    view_token: Option<&'a str>,
    sample_rate: u32,
}

/// Replaces the handle's track with one that connects to `address`, which is read after the old
/// track has ended. 1, or 0 with the reason kept.
fn replace_track(
    h: &mut RscAudio,
    common: Common,
    address: impl FnOnce() -> Result<Address, String>,
) -> i32 {
    let Common {
        credential,
        view_token,
        sample_rate,
    } = common;
    let opened = guard(Err("internal: the client panicked".to_string()), || {
        let mut track = lock(&h.track);
        track.end();
        track.reap();
        track.refused.clear();
        let (Some(credential), Some(view_token)) = (credential, view_token) else {
            return Err(NOT_UTF8.to_string());
        };
        if sample_rate == 0 {
            return Err("the sample rate is 0".to_string());
        }
        let address = address()?;
        let clock = EPOCH.get_or_init(Instant::now).elapsed();
        let config = SessionConfig {
            credential: credential.to_string(),
            view_token: view_token.to_string(),
            client: None,
            jitter_seed: (clock.as_nanos() as u64) ^ (Arc::as_ptr(&h.track) as u64),
            websocket: matches!(address.carrier, Carrier::WebSocket { .. }),
        };
        let (session, render) =
            Session::new(sample_rate, config).map_err(|error| error.to_string())?;
        let shared = Arc::new(Shared::new(sample_rate));
        shared
            .latency_ms
            .store(track.latency_ms.to_bits(), Ordering::Relaxed);
        let volume = session.volume();
        volume.set(track.volume);
        let secrets = Secrets {
            paths: url_paths(&address.url),
            credential: credential.to_string(),
            view_token: view_token.to_string(),
        };
        let mut live = Live {
            shared,
            address,
            secrets,
            volume,
            parked: Arc::new(Mutex::new(Parked {
                mixer: Some(Box::new(Mixer {
                    render,
                    frames: 0,
                    holder: 0,
                    broken: false,
                })),
                mixed_to: Instant::now(),
            })),
            client: None,
        };
        live.connect(Box::new(session))?;
        track.live = Some(live);
        Ok(())
    });
    match opened {
        Ok(()) => 1,
        Err(reason) => {
            guard((), || lock(&h.track).refused = reason);
            0
        }
    }
}

/// Replaces the track with a new one, starting to connect over WebTransport. `hashes` is the
/// accepted certificate SHA-256 hashes, comma-separated; `connect_timeout_ms` 0 takes the default;
/// `prefix` is [`Options::connection_id_prefix`] as 32 hex digits, empty for none; `credential` is
/// the audio credential and `view_token` the token of the asset requests, empty when the host wants
/// none; `sample_rate` is the output's. 1, or 0 with the reason in [`rsc_audio_reason`] and the
/// track closed.
///
/// The new track has its own takes and its own render side: a render side taken before mixes
/// silence from here on.
///
/// # Safety
/// `h` is a live handle; each pointer addresses its length in bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_open(
    h: *mut RscAudio,
    url: *const u8,
    url_len: usize,
    hashes: *const u8,
    hashes_len: usize,
    connect_timeout_ms: u32,
    prefix: *const u8,
    prefix_len: usize,
    credential: *const u8,
    credential_len: usize,
    view_token: *const u8,
    view_token_len: usize,
    sample_rate: u32,
) -> i32 {
    let (url, hashes) = (text(url, url_len), text(hashes, hashes_len));
    let prefix = text(prefix, prefix_len);
    let common = Common {
        credential: text(credential, credential_len),
        view_token: text(view_token, view_token_len),
        sample_rate,
    };
    replace_track(&mut *h, common, || {
        let (Some(url), Some(hashes), Some(prefix)) = (url, hashes, prefix) else {
            return Err(NOT_UTF8.to_string());
        };
        Ok(Address {
            url: url.to_string(),
            connect_timeout: timeout(connect_timeout_ms),
            carrier: Carrier::WebTransport {
                hashes: hashes
                    .split(',')
                    .filter(|hash| !hash.is_empty())
                    .map(str::to_string)
                    .collect(),
                prefix: connection_id_prefix(prefix)?,
            },
        })
    })
}

/// [`rsc_audio_open`] over a WebSocket. `url` is `ws://` or `wss://` and `resource_base` what the
/// asset paths are appended to, on the same host and port; `authorities_pem` is the certificate
/// authorities trusted for `wss` as PEM text, empty for the built-in Mozilla list
/// ([`WebSocketOptions`]). The other arguments are [`rsc_audio_open`]'s.
///
/// # Safety
/// `h` is a live handle; each pointer addresses its length in bytes.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_open_websocket(
    h: *mut RscAudio,
    url: *const u8,
    url_len: usize,
    resource_base: *const u8,
    resource_base_len: usize,
    connect_timeout_ms: u32,
    authorities_pem: *const u8,
    authorities_pem_len: usize,
    credential: *const u8,
    credential_len: usize,
    view_token: *const u8,
    view_token_len: usize,
    sample_rate: u32,
) -> i32 {
    let url = text(url, url_len);
    let resource_base = text(resource_base, resource_base_len);
    let authorities_pem = text(authorities_pem, authorities_pem_len);
    let common = Common {
        credential: text(credential, credential_len),
        view_token: text(view_token, view_token_len),
        sample_rate,
    };
    replace_track(&mut *h, common, || {
        let (Some(url), Some(resource_base), Some(authorities_pem)) =
            (url, resource_base, authorities_pem)
        else {
            return Err(NOT_UTF8.to_string());
        };
        Ok(Address {
            url: url.to_string(),
            connect_timeout: timeout(connect_timeout_ms),
            carrier: Carrier::WebSocket {
                resource_base: resource_base.to_string(),
                authorities_pem: authorities_pem.to_string(),
            },
        })
    })
}

/// Makes the next connection when it is due, and mixes a render side no playback holds. Never
/// blocks.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_poll(h: *mut RscAudio) {
    let h = &*h;
    guard((), || lock(&h.track).poll());
}

/// One of the `STATE_*` values.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_state(h: *mut RscAudio) -> i32 {
    let h = &*h;
    guard(STATE_CLOSED, || {
        lock(&h.track)
            .live
            .as_ref()
            .map_or(STATE_CLOSED, |live| lock(&live.shared.published).state)
    })
}

/// Why the last connection ended, or why the last open was refused; empty while playing and
/// before either. Valid until the next call on the handle.
///
/// # Safety
/// `h` is a live handle and `len` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_reason(h: *mut RscAudio, len: *mut usize) -> *const u8 {
    let h = &mut *h;
    let reason = guard(String::new(), || {
        let track = lock(&h.track);
        match &track.live {
            Some(live) => lock(&live.shared.published).reason.clone(),
            None => track.refused.clone(),
        }
    });
    h.data = reason.into_bytes();
    *len = h.data.len();
    h.data.as_ptr()
}

/// The app's output gain, 0 to 1. It holds across connections and opens.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_set_volume(h: *mut RscAudio, volume: f64) {
    let h = &*h;
    guard((), || {
        if volume.is_nan() {
            return;
        }
        let mut track = lock(&h.track);
        track.volume = volume.clamp(0.0, 1.0);
        if let Some(live) = &track.live {
            live.volume.set(volume);
        }
    });
}

/// How long after a mix its first frame is heard, in seconds.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_set_output_latency(h: *mut RscAudio, seconds: f64) {
    let h = &*h;
    guard((), || {
        if !seconds.is_finite() || seconds < 0.0 {
            return;
        }
        let mut track = lock(&h.track);
        track.latency_ms = seconds * 1000.0;
        if let Some(live) = &track.live {
            live.shared
                .latency_ms
                .store(track.latency_ms.to_bits(), Ordering::Relaxed);
        }
    });
}

/// The counts as last published; see [`RscAudioCounters`].
///
/// # Safety
/// `h` is a live handle and `out` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_counters(h: *mut RscAudio, out: *mut RscAudioCounters) {
    let h = &*h;
    *out = guard(RscAudioCounters::default(), || {
        lock(&h.track)
            .live
            .as_ref()
            .map_or_else(RscAudioCounters::default, |live| {
                lock(&live.shared.published).counters
            })
    });
}

/// The lane blocks reported since the last call, four words each: lane, epoch, block and outcome
/// (0 played, 1 late, 2 dropped). `len` counts words. Valid until the next call on the handle.
///
/// # Safety
/// `h` is a live handle and `len` is writable.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_take_lane_reports(
    h: *mut RscAudio,
    len: *mut usize,
) -> *const i64 {
    let h = &mut *h;
    let reports = guard(Vec::new(), || {
        lock(&h.track).live.as_ref().map_or_else(Vec::new, |live| {
            std::mem::take(&mut lock(&live.shared.published).lane_reports)
        })
    });
    h.reports.clear();
    for report in reports {
        let outcome = match report.outcome {
            LaneOutcome::Played => 0,
            LaneOutcome::Late => 1,
            LaneOutcome::Dropped => 2,
        };
        h.reports.extend([
            i64::from(report.lane),
            i64::from(report.epoch),
            i64::from(report.block),
            outcome,
        ]);
    }
    *len = h.reports.len();
    h.reports.as_ptr()
}

/// Closes the track: it is silent at once and its connection ends on its own time.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_close(h: *mut RscAudio) {
    let h = &*h;
    guard((), || {
        let mut track = lock(&h.track);
        track.end();
        track.refused.clear();
    });
}

/// The track's render side for one playback, or null without an open track and while another
/// playback holds it.
///
/// # Safety
/// `h` is a live handle.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_take_render(h: *mut RscAudio) -> *mut RscAudioRender {
    let h = &*h;
    guard(std::ptr::null_mut(), || {
        let track = lock(&h.track);
        let Some(live) = &track.live else {
            return std::ptr::null_mut();
        };
        let mixer = {
            let mut parked = lock(&live.parked);
            parked.catch_up(&live.shared);
            parked.mixer.take()
        };
        mixer.map_or(std::ptr::null_mut(), |mut mixer| {
            mixer.holder = live.shared.holders.fetch_add(1, Ordering::Relaxed) + 1;
            Box::into_raw(Box::new(RscAudioRender {
                mixer: Some(mixer),
                shared: live.shared.clone(),
                home: Arc::downgrade(&live.parked),
            }))
        })
    })
}

/// Fills `out` with the next `frames` frames of interleaved stereo, silence once its track is
/// closed, replaced or freed. Real-time safe.
///
/// # Safety
/// `r` is a live render side used by one thread at a time; `out` holds `2 * frames` floats.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_render_mix(
    r: *mut RscAudioRender,
    out: *mut f32,
    frames: usize,
) {
    let out = std::slice::from_raw_parts_mut(out, 2 * frames);
    let r = &mut *r;
    match &mut r.mixer {
        Some(mixer) => mixer.mix(&r.shared, out),
        None => out.fill(0.0),
    }
}

/// Gives the render side back to its track, if that is still the one it came from. Not for the
/// real-time thread: it may free memory.
///
/// # Safety
/// `r` came from `rsc_audio_take_render()`, no mix runs on it and it is not used afterwards.
#[no_mangle]
pub unsafe extern "C" fn rsc_audio_render_free(r: *mut RscAudioRender) {
    if !r.is_null() {
        let mut r = Box::from_raw(r);
        guard((), || {
            if let Some(home) = r.home.upgrade() {
                let mut parked = lock(&home);
                parked.mixer = r.mixer.take().map(|mut mixer| {
                    mixer.holder = 0;
                    mixer
                });
                parked.mixed_to = Instant::now();
            }
        });
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A driver that asks for 4096 frames at once, 0.7 % slower than its 44100 Hz say and a little
    /// early or late, read after every 10.7 ms block.
    #[test]
    fn a_bursty_driver_reads_as_a_steady_stamp() {
        let mut pace = Pace::default();
        let burst_s = 4096.0 / 44_100.0;
        let period_ms = burst_s * 1007.0;
        let stamp_of = |burst: u32| {
            let jitter = f64::from((burst * 7) % 5) - 2.0;
            // The last quantum of a callback: 3584 frames on from its first.
            let output_s = f64::from(burst) * burst_s + 3584.0 / 44_100.0;
            OutputStamp {
                output_s,
                time_ms: 1000.0 + f64::from(burst) * period_ms + jitter,
            }
        };
        let origin = |stamp: OutputStamp| stamp.time_ms - stamp.output_s * 1000.0;
        let mut read: Option<f64> = None;
        let mut now = 1000.0;
        for block in 0..2000u32 {
            now = 1000.0 + f64::from(block) * 10.7;
            let latest = stamp_of(((now - 1000.0) / period_ms) as u32);
            let got = origin(pace.follow(latest, 1, now));
            // After it settled.
            if let Some(before) = read.filter(|_| block > 20) {
                assert!(
                    (got - before).abs() <= 0.108,
                    "block {block}: {}",
                    got - before
                );
            }
            assert!((got - origin(latest)).abs() < 8.0, "block {block}");
            read = Some(got);
        }
        // The output stops for a second: the next stamp is taken as it is.
        let mut later = stamp_of(((now - 1000.0) / period_ms) as u32);
        later.time_ms += 1000.0;
        let got = pace.follow(later, 1, now + 1000.0);
        assert!((origin(got) - origin(later)).abs() < 1e-9);
        // Another holder, 80 ms off: followed at once.
        later.time_ms += 80.0;
        let got = pace.follow(later, 2, now + 1010.0);
        assert!((origin(got) - origin(later)).abs() < 1e-9);
    }
}

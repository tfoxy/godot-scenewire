//! One audio track's session, on the control side and without I/O, as the web client runs it
//! (packages/render-stream-client/src/audio/session.ts over ../track.ts).
//!
//! The owner makes each connection and hands the session what arrives: [`Session::opened`],
//! the host's texts and media ([`Session::binary`] for those of a WebSocket, else the calls for
//! take and lane blocks), the answers to the requests made through [`Link`], the wakes
//! asked for and last [`Session::closed`]. The session answers through [`Link`], commands the
//! mixer's [`Render`] side and says when it next needs a wake. It outlives its connections:
//! after `closed` it says whether to make another and how long to wait, and it keeps the takes.
//!
//! Every `now_ms` is the owner's monotonic clock in milliseconds, never negative.

mod host;
mod reconnect;

use std::collections::{HashMap, HashSet, VecDeque};

use self::reconnect::{after_close, after_refusal, Backoff, Policy};
use crate::{
    mixer, Bankset, BlockContext, ClientText, Control, Counters, Cue, FetchFailure, Gains, Hello,
    KeyId, LaneReport, OutputStamp, Render, SampleCodec, Sha256Hex, TrackError, TrackReady, Volume,
    KEEPALIVE_TEXT,
};

/// Media that arrived before the snapshot or its `take-start` waits, up to this much. On a
/// WebSocket, which orders texts and blocks, none may.
pub const EARLY_MEDIA_MAX_BYTES: usize = 4 << 20;
/// From `opened` to `track-ready`.
const READY_TIMEOUT_MS: f64 = 10_000.0;
/// Nothing received for this many keepalive periods is `track-idle`.
const IDLE_PERIODS: f64 = 3.0;
const CLOCK_PROBES: u32 = 8;
const CLOCK_PROBE_MS: f64 = 50.0;
const CLOCK_EVERY_MS: f64 = 5000.0;
/// How soon commands the mixer has not taken yet are offered again.
const PUMP_MS: f64 = 10.0;
/// How long a request with no reply waits for the connection's own end, which explains it,
/// before it counts as a failure of the sample.
const NO_REPLY_GRACE_MS: f64 = 500.0;
/// The take-block bytes handled past the last `ack` that call for the next one.
const ACK_STEP_BYTES: u64 = 16_384;
/// The close code this side writes, whatever the reason.
const CLOSE_CODE: u16 = 1000;
const PROTOCOL_REASON: &str = "audio-protocol";
const RESYNC_REASON: &str = "audio-resync";
const CLIENT_REASON: &str = "client-close";

/// What the session asks of the connection it was opened on.
pub trait Link {
    /// Queues a control text. False when the connection takes none.
    fn send_text(&mut self, text: &str) -> bool;
    /// Requests a resource with `token` as its bearer token, none when it is empty, in no
    /// coding, and returns the request's id, which [`Session::resource`], or
    /// [`Session::resource_head`] and what follows it, answers.
    fn get(&mut self, path: &str, token: &str) -> u64;
    fn cancel(&mut self, id: u64);
    /// Ends the connection. [`Session::closed`] still follows.
    fn close(&mut self, code: u16, reason: &str);
}

/// How a connection ended, or why it never began.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum End<'a> {
    Closed {
        code: u16,
        reason: &'a str,
    },
    /// The connect timed out.
    NoAnswer,
    /// The host refused the connection with this HTTP status.
    Refused(u16),
    /// The connect failed any other way.
    Fault(&'a str),
}

/// A reply to a resource request.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Response<'a> {
    pub status: u16,
    /// 0 for identity.
    pub coding: u8,
    pub body: &'a [u8],
}

/// Why a connection ended and what to do next.
#[derive(Debug, Clone, PartialEq)]
pub struct CloseInfo {
    /// The close code, 1006 for a connection that was lost or never made.
    pub code: u16,
    pub reason: String,
    /// The `track-error`'s detail.
    pub detail: Option<String>,
    /// The host's `track-ready` had arrived.
    pub opened: bool,
    /// Make a new connection after this long. None: not at all.
    pub reconnect_ms: Option<f64>,
}

#[derive(Debug, Clone, Default)]
pub struct SessionConfig {
    /// The audio credential.
    pub credential: String,
    /// The view's token, which asset requests carry; empty when the host wants none.
    pub view_token: String,
    /// A label for the host's records.
    pub client: Option<String>,
    /// Spreads the reconnect delays of different clients; any number.
    pub jitter_seed: u64,
    /// The connections are WebSockets. The hello then arms take-block credit, which the session
    /// acknowledges, and media may not overtake the texts it follows. A host refuses credit on
    /// WebTransport.
    pub websocket: bool,
}

/// A configuration that cannot open a session.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ConfigError(pub &'static str);

impl std::fmt::Display for ConfigError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "audio session: {}", self.0)
    }
}

impl std::error::Error for ConfigError {}

/// A client text waiting for the host's rate limit.
enum Outgoing {
    /// Its `c` is the time it is sent.
    Clock,
    /// The take-block bytes handled when it was queued.
    Ack(u64),
    Lanes(Vec<u8>),
    Have {
        bankset: Bankset,
        key_ids: Vec<KeyId>,
        reset: bool,
    },
}

/// A take between its `take-start` and its end.
struct TakeStream {
    key_id: KeyId,
    /// Its `last` block has arrived.
    complete: bool,
    /// A `take-ready` that came before the last block.
    ready: Option<Sha256Hex>,
}

/// What `track-ready` brought, and the pacing it sets.
struct Ready {
    track: TrackReady,
    blocks: BlockContext,
    tokens: f64,
    tokens_at_ms: f64,
    last_send_ms: f64,
    /// When the client texts held back, a keepalive among them, are tried again.
    flush_at_ms: Option<f64>,
    probe_at_ms: f64,
    probes: u32,
}

impl Ready {
    /// Sends `text` if the host's rate limit, which counts every client text, has a token for
    /// it. Else sets when to try again.
    fn send(&mut self, link: &mut impl Link, now_ms: f64, text: &str) -> bool {
        let rate = self.track.rate;
        let elapsed_s = (now_ms - self.tokens_at_ms).max(0.0) / 1000.0;
        self.tokens = rate
            .burst
            .min(self.tokens + elapsed_s * rate.messages_per_second);
        self.tokens_at_ms = now_ms;
        let wait_ms = if self.tokens < 1.0 {
            // Whole milliseconds, rounded up, so that rounding leaves no sliver to wait for.
            ((1.0 - self.tokens) * 1000.0 / rate.messages_per_second).ceil()
        } else if !link.send_text(text) {
            (1000.0 / rate.messages_per_second).max(PUMP_MS)
        } else {
            self.tokens -= 1.0;
            self.last_send_ms = now_ms;
            return true;
        };
        self.flush_at_ms = Some(now_ms + wait_ms);
        false
    }
}

struct Closing {
    code: u16,
    reason: String,
    detail: Option<String>,
    policy: Policy,
}

/// A sample asset asked for and not yet answered in full.
struct Fetch {
    hash: Sha256Hex,
    /// Of the body so far, once the head said that one follows.
    digest: Option<sha2::Sha256>,
}

/// Everything that belongs to one connection.
#[derive(Default)]
struct Connection {
    ready_by_ms: f64,
    last_recv_ms: f64,
    ready: Option<Ready>,
    /// The host's `track-error`, which its close follows.
    error: Option<TrackError>,
    /// Set once this side asked for the close; nothing but `closed` matters then.
    closing: Option<Closing>,
    /// `audio-state` has arrived.
    snapshot: bool,
    outbox: VecDeque<Outgoing>,
    bankset: Option<Bankset>,
    groups: Gains,
    lanes: Vec<u8>,
    advertised: HashSet<KeyId>,
    /// One-shot cues whose take has not arrived.
    cues: HashMap<KeyId, Vec<Cue>>,
    streams: HashMap<u32, TakeStream>,
    abandoned: HashSet<u32>,
    early_takes: HashMap<KeyId, Vec<Vec<u8>>>,
    early_lanes: Vec<(u8, Vec<u8>)>,
    early_bytes: usize,
    /// The take-block bytes a WebSocket has handled, and those last acknowledged.
    take_bytes: u64,
    acked_take_bytes: u64,
    fetches: HashMap<u64, Fetch>,
    /// The requests that got no reply, each with the time it counts as failed, soonest first.
    unanswered: VecDeque<(f64, Sha256Hex)>,
}

pub struct Session {
    control: Control,
    hello: String,
    view_token: String,
    websocket: bool,
    connection: Option<Box<Connection>>,
    backoff: Backoff,
    /// The owner closed the session.
    ended: bool,
}

impl Session {
    /// A session and the render side of its mixer, whose output runs at `sample_rate`, which
    /// must not be 0.
    pub fn new(sample_rate: u32, config: SessionConfig) -> Result<(Self, Render), ConfigError> {
        // A view token wired in as the credential would be sent to the audio track.
        if config.credential == config.view_token {
            return Err(ConfigError("the credential is the view token"));
        }
        let hello = Hello {
            credential: &config.credential,
            client: config.client.as_deref(),
            view: None,
            sample_codecs: &[SampleCodec::OggVorbis, SampleCodec::Mp3, SampleCodec::Wav],
            credit: config.websocket,
        }
        .encode()
        .map_err(|error| ConfigError(error.0))?;
        let (control, render) = mixer(sample_rate);
        let session = Self {
            control,
            hello,
            view_token: config.view_token,
            websocket: config.websocket,
            connection: None,
            backoff: Backoff::new(config.jitter_seed),
            ended: false,
        };
        Ok((session, render))
    }

    /// The app's output gain, for whichever thread sets it. It holds across connections.
    pub fn volume(&self) -> Volume {
        self.control.volume()
    }

    /// The device's latest output position; see [`Control::set_output_stamp`].
    pub fn set_output_stamp(&mut self, stamp: Option<OutputStamp>) {
        self.control.set_output_stamp(stamp);
    }

    /// See [`Control::lane_reports`].
    pub fn lane_reports(&mut self, out: &mut Vec<LaneReport>) {
        self.control.lane_reports(out);
    }

    pub fn counters(&self) -> Counters {
        self.control.counters()
    }

    /// The bytes of the decoded samples held.
    pub fn sample_bytes(&self) -> usize {
        self.control.sample_bytes()
    }

    /// A connection opened: the hello goes out. Returns when the next wake is wanted.
    pub fn opened(&mut self, link: &mut impl Link, now_ms: f64) -> Option<f64> {
        if self.ended {
            link.close(CLOSE_CODE, CLIENT_REASON);
            return None;
        }
        self.control.reset();
        self.connection = Some(Box::new(Connection {
            ready_by_ms: now_ms + READY_TIMEOUT_MS,
            last_recv_ms: now_ms,
            ..Connection::default()
        }));
        // A send refused here ends as the ready timeout.
        link.send_text(&self.hello);
        self.settle(link, now_ms)
    }

    /// A time this session asked to be woken at has come. An early wake does no harm.
    ///
    /// Each wake also converts one slice of a fetched sample, and while more is left the next
    /// wake is asked for at `now_ms`. An owner hands over what has arrived before it serves
    /// such a wake, so that nothing waits for more than one slice.
    pub fn wake(&mut self, link: &mut impl Link, now_ms: f64) -> Option<f64> {
        self.control.pump();
        self.run_timers(link, now_ms);
        if self.live().is_some() {
            self.control.wake_voices(now_ms);
            self.control.convert_sample(now_ms);
        }
        self.settle(link, now_ms)
    }

    /// The owner ends the session: playback stops and no reconnect follows.
    pub fn close(&mut self, link: &mut impl Link) {
        self.ended = true;
        match self.connection.as_mut().map(|c| c.closing.as_mut()) {
            Some(Some(closing)) => closing.policy = Policy::Never,
            _ => self.end(link, CLOSE_CODE, CLIENT_REASON, None, Policy::Never),
        }
    }

    /// The connection is over, or was never made. Playback stops; the takes and the stored
    /// samples stay.
    pub fn closed(&mut self, now_ms: f64, end: End) -> CloseInfo {
        let connection = self.connection.take();
        let opened = connection.as_ref().is_some_and(|c| c.ready.is_some());
        let (closing, error) = match connection {
            Some(connection) => (connection.closing, connection.error),
            None => (None, None),
        };
        // The first close counts: this side's, when it asked for one.
        let closing = closing.unwrap_or_else(|| match end {
            End::Closed { code, reason } => {
                let named = match &error {
                    Some(error) if reason.is_empty() => error.reason.as_str(),
                    _ => reason,
                };
                Closing {
                    code,
                    reason: named.to_owned(),
                    detail: error
                        .as_ref()
                        .filter(|error| error.reason == named)
                        .and_then(|error| error.detail.clone()),
                    policy: after_close(code, named),
                }
            }
            End::NoAnswer => lost("no answer".to_owned(), after_close(1006, "")),
            End::Refused(status) => lost(format!("refused {status}"), after_refusal(status)),
            End::Fault(why) => lost(why.to_owned(), after_close(1006, "")),
        });
        let policy = if self.ended {
            Policy::Never
        } else {
            closing.policy
        };
        self.control.reset();
        CloseInfo {
            code: closing.code,
            reason: closing.reason,
            detail: closing.detail,
            opened,
            reconnect_ms: self.backoff.delay_ms(policy, now_ms),
        }
    }

    /// Asks for the close, stops playback and gives the open requests up.
    fn end(
        &mut self,
        link: &mut impl Link,
        code: u16,
        reason: &str,
        detail: Option<String>,
        policy: Policy,
    ) {
        let Some(connection) = self.connection.as_mut() else {
            return;
        };
        if connection.closing.is_some() {
            return;
        }
        connection.closing = Some(Closing {
            code,
            reason: reason.to_owned(),
            detail,
            policy,
        });
        let mut fetches: Vec<u64> = connection.fetches.drain().map(|(id, _)| id).collect();
        fetches.sort_unstable();
        for id in fetches {
            link.cancel(id);
        }
        self.control.reset();
        link.close(CLOSE_CODE, reason);
    }

    /// The host broke the protocol.
    fn fail(&mut self, link: &mut impl Link) {
        self.end(link, 1002, PROTOCOL_REASON, None, Policy::Never);
    }

    /// The connection that still takes input.
    fn live(&mut self) -> Option<&mut Connection> {
        self.connection
            .as_deref_mut()
            .filter(|connection| connection.closing.is_none())
    }

    fn run_timers(&mut self, link: &mut impl Link, now_ms: f64) {
        let Some(connection) = self.live() else {
            return;
        };
        let Some(ready) = &connection.ready else {
            if now_ms >= connection.ready_by_ms {
                match connection.error.take() {
                    Some(error) => {
                        let policy = after_close(1008, &error.reason);
                        self.end(link, 1008, &error.reason, error.detail, policy);
                    }
                    None => {
                        let policy = after_close(1001, "track-ready-timeout");
                        self.end(link, 1001, "track-ready-timeout", None, policy);
                    }
                }
            }
            return;
        };
        let keepalive_ms = ready.track.keepalive_ms as f64;
        if now_ms >= connection.last_recv_ms + keepalive_ms * IDLE_PERIODS {
            let policy = after_close(1001, "track-idle");
            self.end(link, 1001, "track-idle", None, policy);
            return;
        }
        while let Some(&(at_ms, hash)) = self.live().and_then(|c| c.unanswered.front()) {
            if now_ms < at_ms {
                break;
            }
            if let Some(connection) = self.live() {
                connection.unanswered.pop_front();
            }
            self.control
                .sample_failed(hash, FetchFailure::Passing, now_ms);
        }
        let Some(connection) = self.live() else {
            return;
        };
        let Some(ready) = &mut connection.ready else {
            return;
        };
        if now_ms >= ready.probe_at_ms {
            connection.outbox.push_back(Outgoing::Clock);
            ready.probes = ready.probes.saturating_add(1);
            ready.probe_at_ms = now_ms
                + if ready.probes < CLOCK_PROBES {
                    CLOCK_PROBE_MS
                } else {
                    CLOCK_EVERY_MS
                };
        }
    }

    /// Sends the client texts the host's rate limit allows, and a keepalive once nothing has
    /// gone out for its period.
    fn flush(&mut self, link: &mut impl Link, now_ms: f64) {
        let Some(connection) = self.connection.as_deref_mut() else {
            return;
        };
        let Some(ready) = &mut connection.ready else {
            return;
        };
        if connection.closing.is_some() {
            return;
        }
        if ready.flush_at_ms.is_some_and(|at| now_ms < at) {
            return;
        }
        ready.flush_at_ms = None;
        while let Some(next) = connection.outbox.front() {
            let text = match next {
                Outgoing::Clock => ClientText::Clock { c: now_ms }.encode(),
                Outgoing::Ack(bytes) => ClientText::Ack { bytes: *bytes }.encode(),
                Outgoing::Lanes(ids) => ClientText::Lanes { ids }.encode(),
                Outgoing::Have {
                    bankset,
                    key_ids,
                    reset,
                } => ClientText::Have {
                    bankset: *bankset,
                    key_ids,
                    reset: *reset,
                }
                .encode(),
            };
            // Only a clock before zero cannot be written; such a text is left out.
            if let Ok(text) = text {
                if !ready.send(link, now_ms, &text) {
                    return;
                }
                if matches!(next, Outgoing::Clock) {
                    self.control.clock().request(now_ms);
                }
            }
            connection.outbox.pop_front();
        }
        if now_ms >= ready.last_send_ms + ready.track.keepalive_ms as f64 {
            ready.send(link, now_ms, KEEPALIVE_TEXT);
        }
    }

    /// What follows every input: a new snapshot if the mixer lost commands, the requests for
    /// the samples it wants, the texts that are due, and the next wake.
    fn settle(&mut self, link: &mut impl Link, now_ms: f64) -> Option<f64> {
        if self.control.needs_snapshot() {
            self.end(link, CLOSE_CODE, RESYNC_REASON, None, Policy::Resync);
        }
        while let Some(fetch) = self.control.take_fetch() {
            let view_token = &self.view_token;
            let Some(connection) = self.connection.as_deref_mut() else {
                break;
            };
            if connection.closing.is_none() {
                let path = format!("/resources/sha256/{}", fetch.hash);
                let id = link.get(&path, view_token);
                let fetch = Fetch {
                    hash: fetch.hash,
                    digest: None,
                };
                connection.fetches.insert(id, fetch);
            }
        }
        self.flush(link, now_ms);
        self.next_wake(now_ms)
    }

    fn next_wake(&mut self, now_ms: f64) -> Option<f64> {
        let pending = self.control.counters().commands_pending > 0;
        let converting = self.control.converting();
        let voices_due = self.control.voices_due_ms();
        let connection = self.live()?;
        let Some(ready) = &connection.ready else {
            return Some(connection.ready_by_ms);
        };
        let keepalive_ms = ready.track.keepalive_ms as f64;
        [
            Some(connection.last_recv_ms + keepalive_ms * IDLE_PERIODS),
            // A keepalive that is due and was held back goes with the other texts.
            Some((ready.last_send_ms + keepalive_ms).max(ready.flush_at_ms.unwrap_or(0.0))),
            Some(ready.probe_at_ms),
            ready.flush_at_ms,
            connection.unanswered.front().map(|(at_ms, _)| *at_ms),
            voices_due,
            pending.then_some(now_ms + PUMP_MS),
            converting.then_some(now_ms),
        ]
        .into_iter()
        .flatten()
        .reduce(f64::min)
    }
}

/// The end of a connection that was lost or never made.
fn lost(reason: String, policy: Policy) -> Closing {
    Closing {
        code: 1006,
        reason,
        detail: None,
        policy,
    }
}

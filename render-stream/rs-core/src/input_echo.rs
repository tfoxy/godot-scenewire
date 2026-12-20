//! Input echo (render-stream.md "Input echo"): the `input_echo_ready` and associated
//! `input_echo` records, the upstream run control, and the receiver-side [`Matcher`] that turns
//! tagged taps into one tap-to-presentation sample each.
//!
//! The matcher is shared by every receiver adapter (the native GDExtension and the browser
//! wasm), so both report the same samples for the same events. It holds no state and allocates
//! nothing while its run is 0 or the session has no grant.

use crate::{json::Value, meta::Ck, tweens::MAX_INT, wire::Error};

/// The most IDs one echo record carries, and the most taps a receiver keeps outstanding.
pub const MAX_IDS: usize = 64;
/// How long an unmatched tap is kept: the host retains unacknowledged IDs for at most 5 s.
pub const RETAIN_US: i64 = 5_000_000;

/// A one-time `input_echo_ready` record for an activated run.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Ready {
    pub stream_id: [u8; 32],
    pub run: i64,
}

/// An associated `input_echo` record: the tag sequences the host delivered before capturing the
/// transaction `seq_txn`, and those whose visual effect the game marked before capture.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Record {
    pub seq_txn: i64,
    pub frame: i64,
    pub run: i64,
    pub ids: Vec<i64>,
    pub verified_ids: Vec<i64>,
}

fn stream_id(bytes: &[u8]) -> Option<[u8; 32]> {
    let ok = bytes.len() == 32 && bytes.iter().all(|c| matches!(c, b'0'..=b'9' | b'a'..=b'f'));
    ok.then(|| bytes.try_into().unwrap())
}

fn positive(ck: &Ck, v: Value) -> Option<i64> {
    ck.int_ge(v, 1).filter(|&n| n <= MAX_INT)
}

/// Distinct positive tag sequences, at most [`MAX_IDS`].
fn ids(ck: &Ck, v: Value) -> Option<Vec<i64>> {
    let a = ck.arr(v).filter(|a| a.len() <= MAX_IDS)?;
    let mut out = Vec::with_capacity(a.len());
    for &x in a {
        let n = positive(ck, x)?;
        if out.contains(&n) {
            return None;
        }
        out.push(n);
    }
    Some(out)
}

pub(crate) fn check_ready(ck: &mut Ck, meta: Value) -> Result<Ready, Error> {
    let f = ck
        .fields(meta, &["type", "stream_id", "run", "blocks"])
        .ok_or_else(|| ck.schema("input_echo_ready has the wrong keys or order"))?;
    let stream_id = ck
        .string(f.at(1))
        .and_then(stream_id)
        .ok_or_else(|| ck.schema("input_echo_ready stream_id is not 32 lowercase hex digits"))?;
    let run = positive(ck, f.at(2)).ok_or_else(|| ck.schema("invalid input_echo_ready run"))?;
    if ck.arr(f.at(3)) != Some(&[]) {
        return Err(ck.schema("input_echo_ready has no blocks"));
    }
    Ok(Ready { stream_id, run })
}

pub(crate) fn check_record(ck: &mut Ck, meta: Value) -> Result<Record, Error> {
    let f = ck
        .fields(
            meta,
            &["type", "seq_txn", "frame", "run", "ids", "verified_ids", "blocks"],
        )
        .ok_or_else(|| ck.schema("input_echo has the wrong keys or order"))?;
    let seq_txn = positive(ck, f.at(1)).ok_or_else(|| ck.schema("invalid input_echo seq_txn"))?;
    let frame = ck
        .int_ge(f.at(2), 0)
        .filter(|&n| n <= MAX_INT)
        .ok_or_else(|| ck.schema("invalid input_echo frame"))?;
    let run = positive(ck, f.at(3)).ok_or_else(|| ck.schema("invalid input_echo run"))?;
    let ids = ids(ck, f.at(4))
        .filter(|ids| !ids.is_empty())
        .ok_or_else(|| ck.schema("input_echo ids must be 1-64 distinct positive integers"))?;
    let verified_ids = ids_subset(ck, f.at(5), &ids)
        .ok_or_else(|| ck.schema("input_echo verified_ids must be a distinct subset of ids"))?;
    if ck.arr(f.at(6)) != Some(&[]) {
        return Err(ck.schema("input_echo has no blocks"));
    }
    Ok(Record {
        seq_txn,
        frame,
        run,
        ids,
        verified_ids,
    })
}

fn ids_subset(ck: &Ck, v: Value, of: &[i64]) -> Option<Vec<i64>> {
    ids(ck, v).filter(|sub| sub.iter().all(|id| of.contains(id)))
}

/// The upstream run control for `stream_id` (render-stream.md "Input echo", Activation).
pub fn control(stream_id: &[u8; 32], run: i64) -> String {
    format!(
        r#"{{"type":"input_echo","stream_id":"{}","run":{run}}}"#,
        std::str::from_utf8(stream_id).unwrap()
    )
}

/// How a sample's presentation time was established.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Basis {
    /// The game marked the tap's visual effect before capture: the first presented picture of
    /// the associated transaction shows it.
    Presented,
    /// Only delivery is known: the first picture drawn after the host delivered the tap.
    Estimate,
}

impl Basis {
    pub fn as_str(self) -> &'static str {
        match self {
            Basis::Presented => "presented",
            Basis::Estimate => "estimate",
        }
    }
}

/// One tap-to-presentation measurement, on the receiver's monotonic microsecond clock.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Sample {
    pub run: i64,
    pub seq: i64,
    pub tap_us: i64,
    /// When the caller sent the tagged input, for diagnostics; `None` when not supplied.
    pub send_us: Option<i64>,
    pub present_us: i64,
    pub basis: Basis,
}

#[derive(Debug)]
struct Association {
    txn: i64,
    verified: bool,
}

#[derive(Debug)]
struct Tap {
    seq: i64,
    tap_us: i64,
    send_us: Option<i64>,
    /// In accepted transaction order. A later repeat may survive a recovery drop.
    candidates: Vec<Association>,
}

/// One viewer connection's echo state: the run the statistics surface asked for, the ready
/// record, and the taps tagged since, until each is presented, dropped or expires.
#[derive(Debug, Default)]
pub struct Matcher {
    granted: bool,
    stream_id: Option<[u8; 32]>,
    run: i64,
    ready: bool,
    last_seq: i64,
    taps: Vec<Tap>,
    /// The control the last session owes the host while a run is active, until taken.
    owed: Option<String>,
}

impl Matcher {
    /// A new session on this connection (or a reconnect): its stream ID and whether the host
    /// granted input echo. Echo state from the previous stream is dropped. Returns the control
    /// to send when a positive run is already active, since the new stream has no echo state.
    pub fn begin_session(&mut self, stream_id: &str, granted: bool) -> Option<String> {
        self.granted = granted;
        self.stream_id = self::stream_id(stream_id.as_bytes());
        self.reset();
        self.owed = self.control();
        self.owed.clone()
    }

    /// The control the last [`Matcher::begin_session`] returned, once (an adapter sends it after
    /// the session record); `None` after a run change, which answers its own control.
    pub fn take_control(&mut self) -> Option<String> {
        self.owed.take()
    }

    /// The connection closed: nothing can be matched until the next session.
    pub fn end_session(&mut self) {
        self.granted = false;
        self.stream_id = None;
        self.owed = None;
        self.reset();
    }

    fn reset(&mut self) {
        self.ready = false;
        self.last_seq = 0;
        // Frees the storage: run 0 holds no allocation.
        self.taps = Vec::new();
    }

    fn control(&self) -> Option<String> {
        match self.stream_id {
            Some(id) if self.granted && self.run > 0 => Some(control(&id, self.run)),
            _ => None,
        }
    }

    pub fn granted(&self) -> bool {
        self.granted
    }

    pub fn run(&self) -> i64 {
        self.run
    }

    /// Whether the ready record for the current stream and positive run arrived.
    pub fn ready(&self) -> bool {
        self.ready
    }

    pub fn stream_id(&self) -> Option<&str> {
        self.stream_id
            .as_ref()
            .map(|id| std::str::from_utf8(id).unwrap())
    }

    /// The statistics surface opened (a fresh positive run) or closed (0). A change drops every
    /// tap and the ready state and returns the control to send on a granted session; repeating
    /// the current run, or a run outside 0..=2^53-1, changes nothing and sends nothing.
    pub fn set_run(&mut self, run: i64) -> Option<String> {
        if run == self.run || !(0..=MAX_INT).contains(&run) {
            return None;
        }
        self.run = run;
        self.owed = None;
        self.reset();
        match self.stream_id {
            Some(id) if self.granted => Some(control(&id, run)),
            _ => None,
        }
    }

    /// An accepted ready record. Returns whether it matched the current stream and run (a stale
    /// or foreign one is ignored).
    pub fn on_ready(&mut self, ready: &Ready) -> bool {
        let ok = self.granted
            && self.run > 0
            && ready.run == self.run
            && self.stream_id == Some(ready.stream_id);
        if ok {
            self.ready = true;
        }
        ok
    }

    /// Mints the next tag for a tap at `tap_us`, or `None` without a grant, a ready record, or
    /// with run 0.
    pub fn mint(&mut self, tap_us: i64, send_us: Option<i64>) -> Option<i64> {
        let seq = self.last_seq + 1;
        self.register(self.run, seq, tap_us, send_us).then_some(seq)
    }

    /// Records a tag minted elsewhere (a browser main thread minting for its worker). Accepts
    /// only the current ready run and a sequence above every earlier one.
    pub fn register(&mut self, run: i64, seq: i64, tap_us: i64, send_us: Option<i64>) -> bool {
        if !self.ready || run != self.run || seq <= self.last_seq || seq > MAX_INT {
            return false;
        }
        self.expire(tap_us);
        if self.taps.len() >= MAX_IDS {
            self.taps.remove(0);
        }
        self.taps.push(Tap {
            seq,
            tap_us,
            send_us,
            candidates: Vec::new(),
        });
        self.last_seq = seq;
        true
    }

    fn expire(&mut self, now_us: i64) {
        self.taps
            .retain(|t| !t.candidates.is_empty() || now_us.saturating_sub(t.tap_us) <= RETAIN_US);
    }

    /// The host repeats tags until an applied acknowledgement covers them. Keep each
    /// transaction's own basis until the first surviving association is presented.
    pub fn on_transaction(&mut self, record: &Record) {
        if !self.ready || record.run != self.run {
            return;
        }
        for t in &mut self.taps {
            if record.ids.contains(&t.seq) {
                t.candidates.push(Association {
                    txn: record.seq_txn,
                    verified: record.verified_ids.contains(&t.seq),
                });
            }
        }
    }

    /// Transaction `seq_txn` will never be presented (refused for a resync, or skipped while
    /// folded): its associations are dropped. The taps stay, so a repeated ID can associate
    /// with a later transaction.
    pub fn drop_transaction(&mut self, seq_txn: i64) {
        for t in &mut self.taps {
            t.candidates.retain(|c| c.txn != seq_txn);
        }
    }

    /// Taps waiting for a presentation, counted once even when repeated.
    pub fn pending(&self) -> usize {
        self.taps.iter().filter(|t| !t.candidates.is_empty()).count()
    }

    /// The first picture showing the state through transaction `through_txn` was presented at
    /// `present_us`. Every tag associated with that transaction or an earlier one folded into it
    /// yields its sample, once, in tag order.
    pub fn presented(&mut self, through_txn: i64, present_us: i64, out: &mut Vec<Sample>) {
        if self.taps.is_empty() {
            return;
        }
        let run = self.run;
        self.taps.retain(|t| {
            let Some(first) = t.candidates.first().filter(|c| c.txn <= through_txn) else {
                return true;
            };
            out.push(Sample {
                run,
                seq: t.seq,
                tap_us: t.tap_us,
                send_us: t.send_us,
                present_us,
                basis: if first.verified {
                    Basis::Presented
                } else {
                    Basis::Estimate
                },
            });
            false
        });
        self.expire(present_us);
    }

    /// The tap storage's capacity, for the no-allocation-at-run-0 tests.
    pub fn capacity(&self) -> usize {
        self.taps.capacity()
    }
}

fn sample_json(s: &Sample) -> serde_json::Value {
    serde_json::json!({
        "run": s.run, "seq": s.seq, "tap_us": s.tap_us, "send_us": s.send_us,
        "present_us": s.present_us, "basis": s.basis.as_str(),
    })
}

/// The adapters' one entry point: a JSON operation on `m`, answered in JSON, so the native
/// GDExtension and the browser wasm expose the same calls and answers.
///
/// | op | input | answer |
/// | --- | --- | --- |
/// | `run` | `run` | `{"control": <text or null>}` |
/// | `mint` | `tap_us`, `send_us` (int or null) | `{"tag": {"stream_id","run","seq"} or null}` |
/// | `register` | `run`, `seq`, `tap_us`, `send_us` | `{"ok": bool}` |
/// | `drop` | `seq_txn` | `{}` |
/// | `present` | `through`, `present_us` | `{"samples": [{run, seq, tap_us, send_us, present_us, basis}]}` |
/// | `state` | | `{"granted","run","ready","pending","stream_id","capacity"}` |
/// | `take_control` | | `{"control": ...}`: what the last session owes the host, once |
/// | `session` | `stream_id`, `granted` | `{"control": ...}` (adapters call it at each session) |
/// | `end` | | `{}` (connection closed, retain the requested run) |
/// | `ready` | `stream_id`, `run` | `{"ok": bool}` (adapters call it for each ready record) |
/// | `echo` | `seq_txn`, `frame`, `run`, `ids`, `verified_ids` | `{}` (adapters call it per echo) |
///
/// Times are the receiver's monotonic microseconds. A malformed operation answers
/// `{"error": <text>}` and changes nothing.
pub fn call(m: &mut Matcher, input: &[u8]) -> String {
    use serde_json::{json, Value as J};
    let Ok(op) = serde_json::from_slice::<J>(input) else {
        return json!({"error": "input_echo: expected a JSON object"}).to_string();
    };
    // GDScript and JavaScript callers send whole numbers as JSON floats.
    let whole = |v: &J| {
        v.as_i64().or_else(|| {
            v.as_f64()
                .filter(|f| f.fract() == 0.0 && f.abs() <= MAX_INT as f64)
                .map(|f| f as i64)
        })
    };
    let int = |k: &str| op.get(k).and_then(whole);
    let opt = |k: &str| match op.get(k) {
        None | Some(J::Null) => Ok(None),
        Some(v) => whole(v).map(Some).ok_or(()),
    };
    let ids = |k: &str| -> Option<Vec<i64>> { op.get(k)?.as_array()?.iter().map(whole).collect() };
    let bad = || json!({"error": format!("input_echo: malformed {}", op)}).to_string();
    let answer = match op.get("op").and_then(J::as_str) {
        Some("end") => {
            m.end_session();
            json!({})
        }
        Some("run") => {
            let Some(run) = int("run") else { return bad() };
            json!({"control": m.set_run(run)})
        }
        Some("mint") => {
            let (Some(tap_us), Ok(send_us)) = (int("tap_us"), opt("send_us")) else {
                return bad();
            };
            let tag = m.mint(tap_us, send_us).map(|seq| {
                json!({"stream_id": m.stream_id(), "run": m.run, "seq": seq})
            });
            json!({"tag": tag})
        }
        Some("register") => {
            let (Some(run), Some(seq), Some(tap_us), Ok(send_us)) =
                (int("run"), int("seq"), int("tap_us"), opt("send_us"))
            else {
                return bad();
            };
            json!({"ok": m.register(run, seq, tap_us, send_us)})
        }
        Some("drop") => {
            let Some(seq_txn) = int("seq_txn") else { return bad() };
            m.drop_transaction(seq_txn);
            json!({})
        }
        Some("present") => {
            let (Some(through), Some(present_us)) = (int("through"), int("present_us")) else {
                return bad();
            };
            let mut out = Vec::new();
            m.presented(through, present_us, &mut out);
            json!({"samples": out.iter().map(sample_json).collect::<Vec<_>>()})
        }
        Some("take_control") => json!({"control": m.take_control()}),
        Some("state") => json!({
            "granted": m.granted, "run": m.run, "ready": m.ready, "pending": m.pending(),
            "stream_id": m.stream_id(), "capacity": m.capacity(),
        }),
        Some("session") => {
            let (Some(id), Some(granted)) = (
                op.get("stream_id").and_then(J::as_str),
                op.get("granted").and_then(J::as_bool),
            ) else {
                return bad();
            };
            json!({"control": m.begin_session(id, granted)})
        }
        Some("ready") => {
            let (Some(id), Some(run)) = (
                op.get("stream_id").and_then(J::as_str).and_then(|s| stream_id(s.as_bytes())),
                int("run"),
            ) else {
                return bad();
            };
            json!({"ok": m.on_ready(&Ready { stream_id: id, run })})
        }
        Some("echo") => {
            let (Some(seq_txn), Some(frame), Some(run), Some(ids), Some(verified_ids)) = (
                int("seq_txn"),
                int("frame"),
                int("run"),
                ids("ids"),
                ids("verified_ids"),
            ) else {
                return bad();
            };
            m.on_transaction(&Record { seq_txn, frame, run, ids, verified_ids });
            json!({})
        }
        _ => return bad(),
    };
    answer.to_string()
}

#[cfg(test)]
mod tests;

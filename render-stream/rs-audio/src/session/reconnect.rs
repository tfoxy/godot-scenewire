//! Whether a session that ended is opened again, and after how long: the web client's rules
//! (packages/render-stream-client/src/track.ts), for a fixed credential.

use std::collections::VecDeque;

const INITIAL_MS: f64 = 250.0;
const MAX_MS: f64 = 5000.0;
/// `track-rate` and `audio-overflow` are retried no sooner than this.
const RATE_MIN_MS: f64 = 1000.0;
/// Reconnects for a new snapshot that happen at once within [`RESYNC_WINDOW_MS`]; one more
/// waits [`RESYNC_WAIT_MS`].
const RESYNCS_AT_ONCE: usize = 3;
const RESYNC_WINDOW_MS: f64 = 60_000.0;
const RESYNC_WAIT_MS: f64 = 20_000.0;

#[derive(Debug, Clone, Copy, PartialEq)]
pub(super) enum Policy {
    Never,
    /// With backoff, and no sooner than `min_ms`.
    Retry {
        min_ms: f64,
    },
    /// The session closed itself to get a new snapshot.
    Resync,
}

const RETRY: Policy = Policy::Retry { min_ms: 0.0 };

/// What a close with `code` and `reason` means. A reason this client does not know falls back
/// to its code: a client fault is final, anything else is retried.
pub(super) fn after_close(code: u16, reason: &str) -> Policy {
    match reason {
        "audio-overflow" | "track-rate" => Policy::Retry {
            min_ms: RATE_MIN_MS,
        },
        "track-closed" if code == 1000 => RETRY,
        "track-closed" => Policy::Never,
        "track-hello-timeout"
        | "track-no-receiver"
        | "track-idle"
        | "track-receiver-gone"
        | "stream-ended" => RETRY,
        "track-protocol"
        | "track-utf8"
        | "track-kind-refused"
        | "track-unauthorized"
        | "track-format-refused"
        | "message-too-large" => Policy::Never,
        // A WebTransport session whose uplink stalled adds a detail to the reason.
        _ if reason.starts_with("uplink-stalled") => RETRY,
        _ => match code {
            1002 | 1003 | 1007..=1010 | 4000..=4999 => Policy::Never,
            _ => RETRY,
        },
    }
}

/// What a refusal of the connect means: 503 passes, and these three statuses do not.
pub(super) fn after_refusal(status: u16) -> Policy {
    match status {
        400 | 403 | 404 => Policy::Never,
        _ => RETRY,
    }
}

pub(super) struct Backoff {
    /// Retries since the last session that opened.
    failures: u32,
    /// When each recent reconnect for a snapshot was made at once.
    resyncs: VecDeque<f64>,
    random: u64,
}

impl Backoff {
    pub(super) fn new(seed: u64) -> Self {
        Self {
            failures: 0,
            resyncs: VecDeque::new(),
            random: seed,
        }
    }

    /// A session opened: the next retry is a first one.
    pub(super) fn opened(&mut self) {
        self.failures = 0;
    }

    /// The wait before the next connection, or None for no next one.
    pub(super) fn delay_ms(&mut self, policy: Policy, now_ms: f64) -> Option<f64> {
        match policy {
            Policy::Never => None,
            Policy::Retry { min_ms } => {
                let doubled = INITIAL_MS * f64::from(1u32 << self.failures.min(30));
                let jittered = doubled.min(MAX_MS) * (0.8 + 0.4 * self.random());
                self.failures = self.failures.saturating_add(1);
                Some(jittered.max(min_ms).round())
            }
            Policy::Resync => {
                while self
                    .resyncs
                    .front()
                    .is_some_and(|at| now_ms - at >= RESYNC_WINDOW_MS)
                {
                    self.resyncs.pop_front();
                }
                if self.resyncs.len() < RESYNCS_AT_ONCE {
                    self.resyncs.push_back(now_ms);
                    Some(0.0)
                } else {
                    Some(RESYNC_WAIT_MS)
                }
            }
        }
    }

    /// In [0, 1), by splitmix64: the delays of many clients need not be unpredictable, only
    /// different.
    fn random(&mut self) -> f64 {
        self.random = self.random.wrapping_add(0x9e37_79b9_7f4a_7c15);
        let mut z = self.random;
        z = (z ^ (z >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
        ((z ^ (z >> 31)) >> 11) as f64 / (1u64 << 53) as f64
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn delays_double_to_the_cap_within_the_jitter() {
        let mut backoff = Backoff::new(1);
        for expected in [250.0, 500.0, 1000.0, 2000.0, 4000.0, 5000.0, 5000.0] {
            let delay = backoff.delay_ms(RETRY, 0.0).expect("retried");
            assert!(
                (expected * 0.8 - 0.5..=expected * 1.2 + 0.5).contains(&delay),
                "{delay} for {expected}"
            );
        }
        backoff.opened();
        assert!(backoff.delay_ms(RETRY, 0.0).expect("retried") <= 300.5);
        let rate = after_close(1008, "track-rate");
        backoff.opened();
        assert_eq!(backoff.delay_ms(rate, 0.0), Some(RATE_MIN_MS));
    }

    #[test]
    fn three_reconnects_for_a_snapshot_a_minute_happen_at_once() {
        let mut backoff = Backoff::new(1);
        let mut at = |now| backoff.delay_ms(Policy::Resync, now);
        assert_eq!(at(0.0), Some(0.0));
        assert_eq!(at(1.0), Some(0.0));
        assert_eq!(at(2.0), Some(0.0));
        assert_eq!(at(3.0), Some(20_000.0));
        assert_eq!(at(59_999.0), Some(20_000.0));
        // A minute after the first, there is room for one again.
        assert_eq!(at(60_000.0), Some(0.0));
        assert_eq!(at(60_000.5), Some(20_000.0));
    }
}

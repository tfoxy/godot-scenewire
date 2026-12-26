//! BBR for a connection that also carries sound.
//!
//! Every 10 s quinn's BBR cuts its window for 200 ms, to measure the path's shortest round trip: to
//! three quarters of what the path holds, which is four packets, the least, on a short path. With the
//! few acknowledgements this carrier asks for ([`crate::wt`]), four packets a round trip carry less
//! than a music lane needs, so blocks would miss their time.
//!
//! Between those cuts it sizes the window for the path's shortest round trip, in which the peer's wait
//! before it acknowledges is not counted. On a short path that leaves a few packets, too few to make
//! the peer acknowledge before its wait is over, so one small window goes out per wait and BBR, seeing
//! no more than that arrive, can stay there for seconds.

use std::any::Any;
use std::sync::Arc;
use std::time::{Duration, Instant};

use quinn_proto::RttEstimator;
use wtransport::quinn::congestion::{BbrConfig, Controller, ControllerFactory, ControllerMetrics};

use crate::wt::{ACK_ELICITING_THRESHOLD, ACK_MAX_DELAY};

/// The most that stays open while BBR measures.
const HELD_MAX: u64 = 64 * 1024;
/// BBR measures for 200 ms and up to a round trip. A window that stays small for longer is its
/// answer to the path, and is obeyed.
const HELD_FOR: Duration = Duration::from_millis(500);

/// quinn's BBR, with half of the last usual window kept open while it measures, and room for what
/// arrives while the peer waits before it acknowledges.
pub struct SteadyBbr {
    bbr: Box<dyn Controller>,
    mtu: u64,
    /// The window before BBR closed it.
    usual: u64,
    closed_at: Option<Instant>,
    held: u64,
    arrived: Arrived,
}

/// What the peer acknowledged since `since`, and the window that needs.
#[derive(Clone, Copy, Default)]
struct Arrived {
    since: Option<Instant>,
    bytes: u64,
    min_rtt: Duration,
    room: u64,
}

impl Arrived {
    /// Twice what arrives in a round trip with the peer's wait, as BBR has twice what the path holds.
    /// So a window that is the limit doubles each time, and a path that carries no more ends that. It
    /// ends at twice the packets after which the peer acknowledges without waiting.
    fn update(&mut self, now: Instant, mtu: u64) {
        let round = self.min_rtt + ACK_MAX_DELAY;
        let Some(since) = self.since else {
            (self.since, self.bytes) = (Some(now), 0);
            return;
        };
        let took = now.saturating_duration_since(since);
        if took < round {
            return;
        }
        let in_round = self.bytes as f64 * round.as_secs_f64() / took.as_secs_f64();
        self.room = ((2.0 * in_round) as u64).min(2 * u64::from(ACK_ELICITING_THRESHOLD) * mtu);
        self.since = Some(now);
        self.bytes = 0;
    }
}

impl SteadyBbr {
    /// A window at its smallest, or below half of the usual one, is taken for BBR measuring. BBR sets
    /// it anew with every acknowledgement meanwhile, so `usual` stays until the hold is over.
    fn update(&mut self, now: Instant) {
        let window = self.bbr.window();
        let smallest = window <= 4 * self.mtu;
        if smallest || window < self.usual / 2 {
            let since = *self.closed_at.get_or_insert(now);
            if now.saturating_duration_since(since) < HELD_FOR {
                self.held = (self.usual / 2).min(HELD_MAX);
                return;
            }
            if smallest {
                self.held = 0;
                return;
            }
        }
        self.usual = window;
        self.closed_at = None;
        self.held = 0;
    }
}

impl Controller for SteadyBbr {
    fn on_sent(&mut self, now: Instant, bytes: u64, last_packet_number: u64) {
        self.bbr.on_sent(now, bytes, last_packet_number);
    }

    fn on_ack(&mut self, now: Instant, sent: Instant, bytes: u64, app_limited: bool, rtt: &RttEstimator) {
        self.bbr.on_ack(now, sent, bytes, app_limited, rtt);
        self.arrived.bytes += bytes;
        self.arrived.min_rtt = rtt.min();
    }

    fn on_end_acks(&mut self, now: Instant, in_flight: u64, app_limited: bool, largest: Option<u64>) {
        // BBR starts its 200 ms once this little is in flight. What is held open must not keep it waiting.
        let seen = if self.window() > self.bbr.window() { in_flight.min(self.bbr.window()) } else { in_flight };
        self.bbr.on_end_acks(now, seen, app_limited, largest);
        self.update(now);
        self.arrived.update(now, self.mtu);
    }

    fn on_congestion_event(&mut self, now: Instant, sent: Instant, persistent: bool, lost_bytes: u64) {
        self.bbr.on_congestion_event(now, sent, persistent, lost_bytes);
        // Single losses are BBR's to judge. When all was lost for a while, nothing known of the path holds.
        if persistent {
            (self.usual, self.held, self.arrived) = (0, 0, Arrived::default());
        }
    }

    fn on_mtu_update(&mut self, new_mtu: u16) {
        self.mtu = u64::from(new_mtu);
        self.bbr.on_mtu_update(new_mtu);
    }

    fn window(&self) -> u64 {
        self.bbr.window().max(self.held).max(self.arrived.room)
    }

    fn metrics(&self) -> ControllerMetrics {
        let mut metrics = self.bbr.metrics();
        metrics.congestion_window = self.window();
        metrics
    }

    fn clone_box(&self) -> Box<dyn Controller> {
        Box::new(Self { bbr: self.bbr.clone_box(), ..*self })
    }

    fn initial_window(&self) -> u64 {
        self.bbr.initial_window()
    }

    fn into_any(self: Box<Self>) -> Box<dyn Any> {
        self
    }
}

#[derive(Default)]
pub struct SteadyBbrConfig(Arc<BbrConfig>);

impl ControllerFactory for SteadyBbrConfig {
    fn build(self: Arc<Self>, now: Instant, current_mtu: u16) -> Box<dyn Controller> {
        let bbr = self.0.clone().build(now, current_mtu);
        let (usual, mtu) = (bbr.window(), u64::from(current_mtu));
        Box::new(SteadyBbr { bbr, mtu, usual, closed_at: None, held: 0, arrived: Arrived::default() })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicU64, Ordering};

    const MTU: u64 = 1200;

    /// A controller whose window the test sets, and which keeps the last amount in flight it was told.
    #[derive(Clone, Default)]
    struct Fake {
        window: Arc<AtomicU64>,
        in_flight: Arc<AtomicU64>,
    }

    impl Controller for Fake {
        fn on_end_acks(&mut self, _: Instant, in_flight: u64, _: bool, _: Option<u64>) {
            self.in_flight.store(in_flight, Ordering::Relaxed);
        }
        fn on_congestion_event(&mut self, _: Instant, _: Instant, _: bool, _: u64) {}
        fn on_mtu_update(&mut self, _: u16) {}
        fn window(&self) -> u64 {
            self.window.load(Ordering::Relaxed)
        }
        fn clone_box(&self) -> Box<dyn Controller> {
            Box::new(self.clone())
        }
        fn initial_window(&self) -> u64 {
            0
        }
        fn into_any(self: Box<Self>) -> Box<dyn Any> {
            self
        }
    }

    fn steady(window: u64) -> (SteadyBbr, Fake, Instant) {
        let fake = Fake::default();
        fake.window.store(window, Ordering::Relaxed);
        let bbr = Box::new(fake.clone());
        (SteadyBbr { bbr, mtu: MTU, usual: window, closed_at: None, held: 0, arrived: Arrived::default() }, fake, Instant::now())
    }

    fn at(start: Instant, ms: u64) -> Instant {
        start + Duration::from_millis(ms)
    }

    #[test]
    fn half_the_window_stays_open_while_bbr_measures() {
        let (mut c, bbr, t) = steady(60_000);
        c.on_end_acks(at(t, 0), 50_000, false, None);
        assert_eq!((c.window(), c.metrics().congestion_window), (60_000, 60_000));

        bbr.window.store(4 * MTU, Ordering::Relaxed);
        c.on_end_acks(at(t, 10), 50_000, false, None);
        assert_eq!((c.window(), c.metrics().congestion_window), (30_000, 30_000));
        // BBR is told no more than its own window is in flight, or it would wait for that and never measure.
        c.on_end_acks(at(t, 20), 30_000, false, None);
        assert_eq!(bbr.in_flight.load(Ordering::Relaxed), 4 * MTU);

        bbr.window.store(70_000, Ordering::Relaxed);
        c.on_end_acks(at(t, 230), 30_000, false, None);
        assert_eq!(c.window(), 70_000);
        c.on_end_acks(at(t, 240), 65_000, false, None);
        assert_eq!(bbr.in_flight.load(Ordering::Relaxed), 65_000);
    }

    #[test]
    fn a_window_that_moves_while_bbr_measures_stays_held() {
        let (mut c, bbr, t) = steady(60_000);
        for (ms, packets) in [(0, 4), (10, 5), (20, 4), (30, 6)] {
            bbr.window.store(packets * MTU, Ordering::Relaxed);
            c.on_end_acks(at(t, ms), 0, false, None);
            assert_eq!(c.window(), 30_000, "{packets} packets");
        }
        bbr.window.store(5 * MTU, Ordering::Relaxed);
        c.on_end_acks(at(t, 500), 0, false, None);
        assert_eq!(c.window(), 5 * MTU);
    }

    #[test]
    fn a_smaller_window_that_is_not_a_cut_is_obeyed_at_once() {
        let (mut c, bbr, t) = steady(60_000);
        bbr.window.store(40_000, Ordering::Relaxed);
        c.on_end_acks(t, 0, false, None);
        assert_eq!(c.window(), 40_000);
    }

    #[test]
    fn what_stays_open_is_bounded() {
        let (mut c, bbr, t) = steady(10_000_000);
        bbr.window.store(4 * MTU, Ordering::Relaxed);
        c.on_end_acks(t, 0, false, None);
        assert_eq!(c.window(), HELD_MAX);
    }

    #[test]
    fn a_window_that_stays_small_is_obeyed() {
        let (mut c, bbr, t) = steady(60_000);
        bbr.window.store(4 * MTU, Ordering::Relaxed);
        c.on_end_acks(at(t, 0), 0, false, None);
        c.on_end_acks(at(t, 499), 0, false, None);
        assert_eq!(c.window(), 30_000);
        c.on_end_acks(at(t, 500), 30_000, false, None);
        assert_eq!(c.window(), 4 * MTU);
        c.on_end_acks(at(t, 510), 30_000, false, None);
        assert_eq!(bbr.in_flight.load(Ordering::Relaxed), 30_000);
    }

    /// Runs a sender with more to send than the window for `ms` milliseconds, over a path that takes no
    /// time and carries `per_ms` bytes a millisecond, to a peer that acknowledges after more than
    /// ACK_ELICITING_THRESHOLD packets or ACK_MAX_DELAY. Returns the bytes that arrived in the last
    /// 100 ms and the largest window.
    fn saturate(c: &mut SteadyBbr, start: Instant, ms: u64, per_ms: u64) -> (u64, u64) {
        let (mut unacked, mut waiting, mut oldest, mut late, mut widest) = (0, 0, 0, 0, 0);
        for t in 0..ms {
            // QUIC sends no packet that would reach the window.
            unacked = ((c.window() - 1) / MTU * MTU).max(unacked);
            let arrives = per_ms.min(unacked - waiting);
            if waiting == 0 {
                oldest = t;
            }
            waiting += arrives;
            if t + 100 >= ms {
                late += arrives;
            }
            if waiting > u64::from(ACK_ELICITING_THRESHOLD) * MTU || at(start, t) >= at(start, oldest) + ACK_MAX_DELAY {
                c.arrived.bytes += waiting;
                unacked -= waiting;
                waiting = 0;
                c.on_end_acks(at(start, t), unacked, false, None);
            }
            widest = widest.max(c.window());
        }
        (late, widest)
    }

    #[test]
    fn a_small_window_opens_when_the_peer_waits_to_acknowledge() {
        // BBR stays at seven packets, as it did in a game, which needs about 1 MB/s for music and takes.
        let (mut c, _, t) = steady(7 * MTU);
        let (late, widest) = saturate(&mut c, t, 400, 10_000);
        assert!(late > 500_000, "{late} bytes in 100 ms");
        assert_eq!(widest, 2 * u64::from(ACK_ELICITING_THRESHOLD) * MTU);
    }

    #[test]
    fn a_slow_path_gets_no_more_than_two_waits_of_what_it_carries() {
        let (mut c, _, t) = steady(4 * MTU);
        let (_, widest) = saturate(&mut c, t, 2000, 250);
        assert!(widest <= 2 * 250 * 21, "{widest}");
    }

    #[test]
    fn persistent_congestion_takes_the_extra_room_away() {
        let (mut c, bbr, t) = steady(7 * MTU);
        saturate(&mut c, t, 400, 10_000);
        bbr.window.store(4 * MTU, Ordering::Relaxed);
        c.on_congestion_event(at(t, 400), t, false, MTU);
        assert!(c.window() > 100 * MTU, "one loss");
        c.on_congestion_event(at(t, 401), t, true, MTU);
        assert_eq!(c.window(), 4 * MTU);
        c.on_end_acks(at(t, 402), 0, false, None);
        assert_eq!(c.window(), 4 * MTU);
    }

    #[test]
    fn a_copy_goes_on_from_the_same_state() {
        let (mut c, bbr, t) = steady(60_000);
        bbr.window.store(4 * MTU, Ordering::Relaxed);
        c.on_end_acks(t, 0, false, None);
        assert_eq!(c.clone_box().window(), 30_000);
    }
}

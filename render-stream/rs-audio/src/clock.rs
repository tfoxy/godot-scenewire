//! The media clock: capture µs, to the caller's monotonic milliseconds, to output seconds.
//! The crate reads no clock; every time here comes from the caller.

/// The output position the device reported for one instant of the caller's clock.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct OutputStamp {
    /// Output time, in seconds of rendered frames.
    pub output_s: f64,
    /// The caller's clock at that instant.
    pub time_ms: f64,
}

/// The offset between the capture clock and the caller's, from the `clock` exchange with the
/// smallest round trip.
#[derive(Debug, Clone)]
pub struct ClockEstimator {
    offset_ms: f64,
    best_rtt_ms: f64,
    /// Requests sent and not yet answered, by their `c`.
    pending: Vec<f64>,
}

impl Default for ClockEstimator {
    fn default() -> Self {
        Self {
            offset_ms: 0.0,
            best_rtt_ms: f64::INFINITY,
            pending: Vec::new(),
        }
    }
}

impl ClockEstimator {
    /// A first estimate from `track-ready`'s capture time, which arrived at `received_ms`.
    pub fn reset(&mut self, capture_us: u64, received_ms: f64) {
        self.offset_ms = capture_us as f64 / 1000.0 - received_ms;
        self.best_rtt_ms = f64::INFINITY;
        self.pending.clear();
    }

    /// Notes a `clock` text sent with `c`.
    pub fn request(&mut self, c: f64) {
        if !self.pending.contains(&c) {
            self.pending.push(c);
        }
    }

    /// Takes the host's reply. False for a reply that answers no request.
    pub fn reply(&mut self, c: f64, h: u64, received_ms: f64) -> bool {
        let Some(at) = self.pending.iter().position(|sent| *sent == c) else {
            return false;
        };
        self.pending.swap_remove(at);
        if received_ms < c {
            return false;
        }
        let rtt = received_ms - c;
        if rtt < self.best_rtt_ms {
            self.best_rtt_ms = rtt;
            self.offset_ms = h as f64 / 1000.0 - (c + received_ms) / 2.0;
        }
        true
    }

    /// The output second at which `capture_us` falls. Without a stamp, `current_s` is the
    /// output second being rendered at `now_ms`.
    pub fn output_time(
        &self,
        capture_us: u64,
        stamp: Option<OutputStamp>,
        current_s: f64,
        now_ms: f64,
    ) -> f64 {
        let time_ms = capture_us as f64 / 1000.0 - self.offset_ms;
        match stamp {
            // A device that has not started reports zeros.
            Some(stamp) if stamp.output_s != 0.0 || stamp.time_ms != 0.0 => {
                stamp.output_s + (time_ms - stamp.time_ms) / 1000.0
            }
            _ => current_s + (time_ms - now_ms) / 1000.0,
        }
    }

    pub fn offset_ms(&self) -> f64 {
        self.offset_ms
    }

    /// The round trip behind the estimate, once a reply has arrived.
    pub fn rtt_ms(&self) -> Option<f64> {
        self.best_rtt_ms.is_finite().then_some(self.best_rtt_ms)
    }
}

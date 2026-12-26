// Adapted from sts2-couch-coop laneJitterBuffer.ts; copyright 2026 Tomás Fox, Apache-2.0.
//! When a lane block plays: `due + lead`, or never.

/// The lead a session starts with, in seconds.
pub(crate) const LANE_LEAD_MIN_S: f64 = 0.06;
/// Added to a measured lag when the lead is raised to cover it.
pub(crate) const LANE_LEAD_MARGIN_S: f64 = 0.02;
/// The lead is never raised past this.
pub(crate) const LANE_LEAD_MAX_S: f64 = 0.12;

/// One lane's position in its current epoch.
#[derive(Debug, Clone, Copy, Default)]
pub(crate) struct Jitter {
    /// `None` before the first block.
    epoch: Option<u32>,
    next: u64,
}

#[derive(Debug, Clone, Copy)]
pub(crate) struct Accepted {
    pub at_s: f64,
    /// The block does not continue the one before it.
    pub fade: bool,
    pub new_epoch: bool,
}

impl Jitter {
    /// True when the block continues or follows the current epoch, so that accepting it would
    /// add to the blocks already waiting.
    pub fn extends(&self, epoch: u32, index: u32) -> bool {
        self.epoch == Some(epoch) && u64::from(index) >= self.next
    }

    /// True for a block of an older epoch, or of a position already passed.
    pub fn stale(&self, epoch: u32, index: u32) -> bool {
        self.epoch.is_some_and(|current| {
            epoch < current || (epoch == current && u64::from(index) < self.next)
        })
    }

    /// `None` for a block of an older epoch or position, and for one that cannot start by
    /// `due + lead`. A stale backlog is dropped, never re-anchored late.
    pub fn accept(
        &mut self,
        epoch: u32,
        index: u32,
        due_s: f64,
        now_s: f64,
        gap: bool,
        lead_s: f64,
    ) -> Option<Accepted> {
        if self.stale(epoch, index) {
            return None;
        }
        let index = u64::from(index);
        let new_epoch = self.epoch != Some(epoch);
        let fade = gap || new_epoch || index != self.next;
        self.epoch = Some(epoch);
        self.next = index + 1;
        let at_s = due_s + lead_s;
        (at_s >= now_s).then_some(Accepted {
            at_s,
            fade,
            new_epoch,
        })
    }
}

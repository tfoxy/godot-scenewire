//! Shared cached-subtree lifecycle. This module has no draw-list or executor types: adapters
//! supply bake eligibility and target dimensions, then acknowledge a completed bake. Live
//! decisions require the adapter to release its target and reconcile the held members.

use super::IdMap;
use crate::state::{Id, ResolvedState};
use std::collections::VecDeque;

pub const STATIC_DEFER_FRAMES: u64 = 60;
pub const STATIC_THRASH_WINDOW: u64 = 60;
pub const STATIC_MAX_REBAKES: usize = 3;
pub const STATIC_RETRY_FRAMES: u64 = 60;

/// A marked background that writes the back buffer must stay live if a
/// visible item outside it can read that buffer. All attached canvases share
/// the target. No intervening copy is assumed to replace its contents.
pub fn background_has_reader(st: &ResolvedState, root: Id, cull_mask: u32) -> bool {
    let mut stack = Vec::new();
    let mut remaining = st.items.len();
    for canvas in st.canvases.values().filter(|c| c.attached) {
        stack.extend(canvas.items.iter().copied());
        while let Some(id) = stack.pop() {
            if id == root {
                continue;
            }
            let Some(item) = st.items.get(&id) else {
                return true;
            };
            if remaining == 0 {
                return true;
            }
            remaining -= 1;
            if !item.visible || item.visibility_layer & cull_mask == 0 {
                continue;
            }
            // A frozen reader can still draw after its host commands are cleared.
            if item.canvas_group.is_some() || super::occlusion::screen_reader(st, id) {
                return true;
            }
            stack.extend(item.children.iter().copied());
        }
    }
    false
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StaticState {
    Pending,
    Baked,
    Live,
}

impl StaticState {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Pending => "pending",
            Self::Baked => "baked",
            Self::Live => "live",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum StaticReason {
    NotPrefix,
    BackbufferCrossing,
    EnclosingGroup,
    Thrash,
    Budget,
    TooLarge,
}

impl StaticReason {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::NotPrefix => "static-not-prefix",
            Self::BackbufferCrossing => "static-backbuffer-crossing",
            Self::EnclosingGroup => "static-enclosing-group",
            Self::Thrash => "static-thrash",
            Self::Budget => "static-budget",
            Self::TooLarge => "static-too-large",
        }
    }
}

/// Only structural/display-environment edits invalidate a bake. Member property edits are held.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum InvalidationReason {
    Structure,
    AncestorEnvironment,
    Target,
    ContextRestored,
    ExecutorRebuilt,
    Payload,
    Explicit,
    AttachInterleaved,
    IdCollision,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Invalidation {
    /// Applied-frame clock, never wall time or extension redraws.
    pub frame: u64,
    pub reason: InvalidationReason,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct StaticStats {
    pub state: StaticState,
    pub reason: Option<StaticReason>,
    pub bakes: u64,
    pub last_invalidation: Option<Invalidation>,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct StaticTotals {
    pub registrations: u64,
    pub releases: u64,
    pub bakes: u64,
    pub invalidations: u64,
    /// Transitions into a live fallback, rather than frames spent there.
    pub live_fallbacks: u64,
    /// Targets reserved by pending or baked roots. Wide arithmetic keeps the budget exact
    /// even for arbitrary u32 dimensions supplied by an adapter.
    pub target_texels: u128,
}

/// Exact inherited cull inputs at a visible cached root. Float bit patterns preserve signed
/// zero and do not turn repeated NaNs into spurious invalidations. Adapter-local walk stacks
/// are traversal scratch, not inherited rendering inputs.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct InheritedEnvironment {
    pub parent_xform: [u32; 6],
    pub parent_modulate: [u32; 4],
    pub parent_z: i64,
    pub raised: bool,
    pub z_relative: bool,
    pub material_owner: Option<(Id, Option<Id>)>,
    pub clip: Option<[u32; 4]>,
    pub filter: crate::state::Filter,
    pub repeat: crate::state::Repeat,
    pub visibility_layer: u32,
    pub cull_mask: u32,
    pub canvas: Id,
    pub layer: i64,
    pub sublayer: i64,
    pub canvas_xform: [u32; 6],
    pub canvas_modulate: [u32; 4],
    pub overrides: bool,
    pub enclosing_group: bool,
}

/// Inputs checked on every bake. Sizes are backing pixels (logical size times backing scale).
#[derive(Clone, Copy, Debug)]
pub struct BakeInputs {
    pub target_size: [u32; 2],
    pub root_size: [u32; 2],
    /// 0 means unlimited, as in the applier's max_texture_side.
    pub max_texture_side: u32,
    /// The sorted member attaches form the root target's first contiguous entries after clear.
    pub is_prefix: bool,
    /// A suffix reader or mip operation reuses back-buffer state established in the prefix.
    pub backbuffer_crossing: bool,
    /// A non-member ancestor opens a group or back-buffer copy around this root.
    pub enclosing_group: bool,
    /// Deferred/cold payloads expected to arrive. Permanently missing payloads do not set this.
    pub payloads_pending: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BakeDecision {
    /// Walk and draw live while waiting for payloads; do not hold the members yet.
    Defer,
    /// Reconcile from current host state and bake, then call complete_bake on success.
    Bake,
    /// Keep the held members and sample the existing target, with no bake pass.
    Reuse,
    /// Draw live, unfreeze the members and free any previously reserved target.
    Live(StaticReason),
}

struct Entry {
    stats: StaticStats,
    target_texels: u64,
    rebakes: VecDeque<u64>,
    defer_since: Option<u64>,
    retry_at: Option<u64>,
    prepared_at: Option<u64>,
}

/// Session-owned state; default construction allocates nothing. Call begin_frame once per
/// applied host frame, and only drive registered roots. No host-state or geometry copies live here.
#[derive(Default)]
pub struct StaticCache {
    roots: IdMap<Entry>,
    frame: u64,
    totals: StaticTotals,
}

impl StaticCache {
    pub fn is_empty(&self) -> bool {
        self.roots.is_empty()
    }

    /// Idempotent: resending the override table preserves a bake and its diagnostics.
    pub fn register(&mut self, root: Id) -> bool {
        if self.roots.contains_key(&root) {
            return false;
        }
        self.roots.insert(
            root,
            Entry {
                stats: StaticStats {
                    state: StaticState::Pending,
                    reason: None,
                    bakes: 0,
                    last_invalidation: None,
                },
                target_texels: 0,
                rebakes: VecDeque::new(),
                defer_since: None,
                retry_at: None,
                prepared_at: None,
            },
        );
        self.totals.registrations += 1;
        true
    }

    /// Removing the override or the host root releases registration. The adapter frees the
    /// corresponding surface; removing only a member must invalidate instead.
    pub fn release(&mut self, root: Id) -> Option<StaticStats> {
        let entry = self.roots.remove(&root)?;
        self.totals.target_texels -= u128::from(entry.target_texels);
        self.totals.releases += 1;
        Some(entry.stats)
    }

    pub fn roots(&self) -> impl Iterator<Item = Id> + '_ {
        self.roots.keys().copied()
    }

    pub fn stats(&self, root: Id) -> Option<&StaticStats> {
        self.roots.get(&root).map(|e| &e.stats)
    }

    pub fn totals(&self) -> &StaticTotals {
        &self.totals
    }

    pub fn begin_frame(&mut self) {
        self.frame += 1;
    }

    /// Marks the old bake unusable. Adapters reconcile before preparing its replacement.
    /// Repeated edits in one frame count as invalidations, never as additional re-bakes.
    pub fn invalidate(&mut self, root: Id, reason: InvalidationReason) -> bool {
        let Some(entry) = self.roots.get_mut(&root) else {
            return false;
        };
        entry.stats.last_invalidation = Some(Invalidation {
            frame: self.frame,
            reason,
        });
        if entry.retry_at.is_none() {
            entry.stats.state = StaticState::Pending;
            entry.stats.reason = None;
        }
        entry.defer_since = None;
        entry.prepared_at = None;
        self.totals.invalidations += 1;
        true
    }

    /// Check guards only when a bake is needed. A baked root is invalidated by its adapter
    /// before supplying changed target/eligibility facts. A live root retries when eligible.
    pub fn prepare(&mut self, root: Id, inputs: BakeInputs) -> Option<BakeDecision> {
        self.prepare_with_wait(root, inputs, false)
    }

    /// Wait without a deadline for draws that cannot be recovered from a frozen bake,
    /// or while a complete image is still displayed during refresh.
    /// Still check eligibility on every attempt, even when the wait has no deadline.
    pub fn prepare_with_wait(
        &mut self,
        root: Id,
        inputs: BakeInputs,
        wait_for_complete: bool,
    ) -> Option<BakeDecision> {
        let entry = self.roots.get_mut(&root)?;
        if entry.stats.state == StaticState::Baked {
            return Some(BakeDecision::Reuse);
        }
        entry.prepared_at = None;
        if entry.retry_at.is_some_and(|at| self.frame < at) {
            return Some(BakeDecision::Live(StaticReason::Thrash));
        }
        entry.retry_at = None;
        // A 60-frame window at frame F contains F-59 through F, excluding F-60.
        while entry
            .rebakes
            .front()
            .is_some_and(|f| self.frame - f >= STATIC_THRASH_WINDOW)
        {
            entry.rebakes.pop_front();
        }
        let [w, h] = inputs.target_size;
        let texels = u64::from(w) * u64::from(h);
        let total =
            self.totals.target_texels - u128::from(entry.target_texels) + u128::from(texels);
        let root_texels = u128::from(inputs.root_size[0]) * u128::from(inputs.root_size[1]);
        let reason = if entry.rebakes.len() >= STATIC_MAX_REBAKES {
            entry.retry_at = Some(self.frame + STATIC_RETRY_FRAMES);
            Some(StaticReason::Thrash)
        } else if inputs.enclosing_group {
            Some(StaticReason::EnclosingGroup)
        } else if !inputs.is_prefix {
            Some(StaticReason::NotPrefix)
        } else if inputs.backbuffer_crossing {
            Some(StaticReason::BackbufferCrossing)
        } else if inputs.max_texture_side != 0
            && (w > inputs.max_texture_side || h > inputs.max_texture_side)
        {
            Some(StaticReason::TooLarge)
        } else if total > 2 * root_texels {
            Some(StaticReason::Budget)
        } else {
            None
        };
        if let Some(reason) = reason {
            if entry.stats.state != StaticState::Live || entry.stats.reason != Some(reason) {
                self.totals.live_fallbacks += 1;
            }
            entry.stats.state = StaticState::Live;
            entry.stats.reason = Some(reason);
            entry.defer_since = None;
            self.totals.target_texels -= u128::from(entry.target_texels);
            entry.target_texels = 0;
            return Some(BakeDecision::Live(reason));
        }
        entry.stats.state = StaticState::Pending;
        entry.stats.reason = None;
        if inputs.payloads_pending {
            let since = *entry.defer_since.get_or_insert(self.frame);
            if wait_for_complete || self.frame - since < STATIC_DEFER_FRAMES {
                return Some(BakeDecision::Defer);
            }
        }
        entry.defer_since = None;
        self.totals.target_texels = total;
        entry.target_texels = texels;
        entry.prepared_at = Some(self.frame);
        Some(BakeDecision::Bake)
    }

    /// Acknowledge only a bake prepared in this applied frame; failed or duplicate acknowledgments
    /// cannot inflate diagnostics or the thrash window. The first bake is not a re-bake.
    pub fn complete_bake(&mut self, root: Id) -> bool {
        let Some(entry) = self.roots.get_mut(&root) else {
            return false;
        };
        if entry.prepared_at != Some(self.frame) {
            return false;
        }
        entry.prepared_at = None;
        if entry.stats.bakes != 0 {
            entry.rebakes.push_back(self.frame);
        }
        entry.stats.bakes += 1;
        entry.stats.state = StaticState::Baked;
        self.totals.bakes += 1;
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const ROOT: Id = 10;

    fn inputs() -> BakeInputs {
        BakeInputs {
            target_size: [640, 360],
            root_size: [640, 360],
            max_texture_side: 2048,
            is_prefix: true,
            backbuffer_crossing: false,
            enclosing_group: false,
            payloads_pending: false,
        }
    }

    fn cache() -> StaticCache {
        let mut cache = StaticCache::default();
        assert!(cache.is_empty());
        assert!(cache.register(ROOT));
        cache
    }

    fn bake(cache: &mut StaticCache) {
        assert_eq!(cache.prepare(ROOT, inputs()), Some(BakeDecision::Bake));
        assert!(cache.complete_bake(ROOT));
    }

    #[test]
    fn registration_release_and_session_totals() {
        let mut cache = cache();
        assert!(!cache.is_empty());
        assert!(!cache.register(ROOT));
        assert_eq!(cache.stats(ROOT).unwrap().state, StaticState::Pending);
        assert!(!cache.complete_bake(ROOT));
        assert_eq!(cache.prepare(99, inputs()), None);
        assert!(!cache.invalidate(99, InvalidationReason::Explicit));
        cache.begin_frame();
        bake(&mut cache);
        assert!(!cache.complete_bake(ROOT));
        assert!(!cache.register(ROOT));
        cache.begin_frame();
        assert_eq!(cache.prepare(ROOT, inputs()), Some(BakeDecision::Reuse));
        assert_eq!(cache.stats(ROOT).unwrap().bakes, 1);
        assert_eq!(cache.totals().target_texels, 640 * 360);
        assert_eq!(cache.release(ROOT).unwrap().bakes, 1);
        assert_eq!(cache.release(ROOT), None);
        assert!(cache.is_empty());
        assert_eq!(
            *cache.totals(),
            StaticTotals {
                registrations: 1,
                releases: 1,
                bakes: 1,
                ..StaticTotals::default()
            }
        );
        cache.register(ROOT);
        assert_eq!(cache.stats(ROOT).unwrap().bakes, 0);
        assert_eq!(cache.totals().bakes, 1);
    }

    #[test]
    fn invalidation_records_reason_and_requires_new_bake() {
        let mut cache = cache();
        bake(&mut cache);
        for (i, reason) in [
            InvalidationReason::Structure,
            InvalidationReason::AncestorEnvironment,
            InvalidationReason::Target,
            InvalidationReason::ContextRestored,
            InvalidationReason::ExecutorRebuilt,
            InvalidationReason::Payload,
            InvalidationReason::Explicit,
            InvalidationReason::AttachInterleaved,
        ]
        .into_iter()
        .enumerate()
        {
            // Separate the invalidations so this test does not hit the thrash guard.
            for _ in 0..STATIC_THRASH_WINDOW {
                cache.begin_frame();
            }
            assert!(cache.invalidate(ROOT, reason));
            let stats = cache.stats(ROOT).unwrap();
            assert_eq!(stats.state, StaticState::Pending);
            assert_eq!(
                stats.last_invalidation,
                Some(Invalidation {
                    frame: (i as u64 + 1) * STATIC_THRASH_WINDOW,
                    reason,
                })
            );
            bake(&mut cache);
        }
        assert_eq!(cache.totals().invalidations, 8);
        assert_eq!(cache.totals().bakes, 9);
    }

    #[test]
    fn non_prefix_runs_live_then_retries() {
        let mut cache = cache();
        let mut input = inputs();
        input.is_prefix = false;
        for _ in 0..2 {
            assert_eq!(
                cache.prepare(ROOT, input),
                Some(BakeDecision::Live(StaticReason::NotPrefix))
            );
        }
        assert_eq!(cache.stats(ROOT).unwrap().state, StaticState::Live);
        assert_eq!(
            cache.stats(ROOT).unwrap().reason.unwrap().as_str(),
            "static-not-prefix"
        );
        assert_eq!(cache.totals().live_fallbacks, 1);
        assert!(!cache.complete_bake(ROOT));
        bake(&mut cache);
        assert_eq!(cache.stats(ROOT).unwrap().reason, None);
    }

    #[test]
    fn size_guard_checks_both_backing_dimensions_and_allows_limit() {
        let mut cache = cache();
        for size in [[2049, 1], [1, 2049]] {
            let mut input = inputs();
            input.target_size = size;
            assert_eq!(
                cache.prepare(ROOT, input),
                Some(BakeDecision::Live(StaticReason::TooLarge))
            );
            assert_eq!(cache.totals().target_texels, 0);
        }
        let mut input = inputs();
        input.target_size = [2048, 1];
        assert_eq!(cache.prepare(ROOT, input), Some(BakeDecision::Bake));
        assert!(cache.complete_bake(ROOT));
        cache.invalidate(ROOT, InvalidationReason::Target);
        input.target_size = [2049, 1];
        input.max_texture_side = 0;
        assert_eq!(cache.prepare(ROOT, input), Some(BakeDecision::Bake));
    }

    #[test]
    fn budget_is_total_reservations_with_exact_twice_root_boundary() {
        let mut cache = cache();
        bake(&mut cache);
        cache.register(11);
        cache.register(12);
        // Pending bakes reserve too, preventing concurrent roots from overspending.
        assert_eq!(cache.prepare(11, inputs()), Some(BakeDecision::Bake));
        assert_eq!(
            cache.prepare(12, inputs()),
            Some(BakeDecision::Live(StaticReason::Budget))
        );
        assert_eq!(cache.totals().target_texels, 2 * 640 * 360);
        cache.release(ROOT);
        assert_eq!(cache.prepare(12, inputs()), Some(BakeDecision::Bake));
        // Replacing a reservation subtracts the root's own old target, not an extra target.
        cache.invalidate(11, InvalidationReason::Target);
        assert_eq!(cache.prepare(11, inputs()), Some(BakeDecision::Bake));
        let mut input = inputs();
        input.root_size = [1, 1];
        assert_eq!(
            cache.prepare(11, input),
            Some(BakeDecision::Live(StaticReason::Budget))
        );
        assert_eq!(cache.totals().target_texels, 640 * 360);
    }

    #[test]
    fn budget_arithmetic_does_not_overflow_u32_or_u64() {
        let mut cache = cache();
        let input = BakeInputs {
            target_size: [u32::MAX; 2],
            root_size: [u32::MAX; 2],
            max_texture_side: 0,
            ..inputs()
        };
        for root in [ROOT, 11] {
            cache.register(root);
            assert_eq!(cache.prepare(root, input), Some(BakeDecision::Bake));
            assert!(cache.complete_bake(root));
        }
        cache.register(12);
        assert_eq!(
            cache.prepare(12, input),
            Some(BakeDecision::Live(StaticReason::Budget))
        );
        assert_eq!(
            cache.totals().target_texels,
            2 * u128::from(u32::MAX).pow(2)
        );
        cache.release(ROOT);
        cache.release(11);
        assert_eq!(cache.totals().target_texels, 0);
    }

    #[test]
    fn thrash_allows_three_rebakes_then_runs_live_for_sixty_frames() {
        let mut cache = cache();
        cache.begin_frame();
        bake(&mut cache);
        for _ in 0..STATIC_MAX_REBAKES {
            cache.begin_frame();
            cache.invalidate(ROOT, InvalidationReason::Explicit);
            // Multiple invalidations do not consume the re-bake allowance.
            cache.invalidate(ROOT, InvalidationReason::Structure);
            bake(&mut cache);
        }
        cache.begin_frame();
        cache.invalidate(ROOT, InvalidationReason::Explicit);
        for _ in 0..STATIC_RETRY_FRAMES {
            assert_eq!(
                cache.prepare(ROOT, inputs()),
                Some(BakeDecision::Live(StaticReason::Thrash))
            );
            assert_eq!(cache.stats(ROOT).unwrap().state, StaticState::Live);
            assert_eq!(cache.totals().target_texels, 0);
            assert!(!cache.complete_bake(ROOT));
            cache.invalidate(ROOT, InvalidationReason::Payload);
            cache.begin_frame();
        }
        assert_eq!(cache.stats(ROOT).unwrap().bakes, 4);
        assert_eq!(cache.totals().live_fallbacks, 1);
        bake(&mut cache);
        assert_eq!(cache.totals().bakes, 5);
    }

    #[test]
    fn thrash_window_excludes_rebakes_exactly_sixty_frames_old() {
        let mut cache = cache();
        bake(&mut cache);
        for _ in 0..STATIC_MAX_REBAKES {
            cache.begin_frame();
            cache.invalidate(ROOT, InvalidationReason::Explicit);
            bake(&mut cache);
        }
        // The first re-bake was frame 1: it expires at frame 61, not frame 60.
        for _ in 3..61 {
            cache.begin_frame();
        }
        cache.invalidate(ROOT, InvalidationReason::Explicit);
        bake(&mut cache);
        assert_eq!(cache.stats(ROOT).unwrap().bakes, 5);
    }

    #[test]
    fn pending_payloads_defer_sixty_applied_frames_then_bake() {
        let mut cache = cache();
        let input = BakeInputs {
            payloads_pending: true,
            ..inputs()
        };
        for _ in 0..STATIC_DEFER_FRAMES {
            cache.begin_frame();
            // Repeated evaluation within a frame cannot spend its defer budget.
            for _ in 0..2 {
                assert_eq!(cache.prepare(ROOT, input), Some(BakeDecision::Defer));
                assert!(!cache.complete_bake(ROOT));
            }
            assert_eq!(cache.stats(ROOT).unwrap().state, StaticState::Pending);
            assert_eq!(cache.totals().target_texels, 0);
        }
        cache.begin_frame();
        assert_eq!(cache.prepare(ROOT, input), Some(BakeDecision::Bake));
        assert!(cache.complete_bake(ROOT));
        cache.begin_frame();
        // A still-missing payload does not invalidate a completed bake by itself.
        assert_eq!(cache.prepare(ROOT, input), Some(BakeDecision::Reuse));
        cache.invalidate(ROOT, InvalidationReason::Payload);
        bake(&mut cache);
        assert_eq!(cache.stats(ROOT).unwrap().bakes, 2);
    }

    #[test]
    fn payload_arrival_ends_deferral_early_and_invalidation_restarts_it() {
        let mut cache = cache();
        let pending = BakeInputs {
            payloads_pending: true,
            ..inputs()
        };
        cache.begin_frame();
        assert_eq!(cache.prepare(ROOT, pending), Some(BakeDecision::Defer));
        cache.begin_frame();
        bake(&mut cache);
        cache.begin_frame();
        cache.invalidate(ROOT, InvalidationReason::Structure);
        assert_eq!(cache.prepare(ROOT, pending), Some(BakeDecision::Defer));
    }

    #[test]
    fn stale_bake_acknowledgment_cannot_commit() {
        let mut cache = cache();
        assert_eq!(cache.prepare(ROOT, inputs()), Some(BakeDecision::Bake));
        cache.begin_frame();
        assert!(!cache.complete_bake(ROOT));
        bake(&mut cache);
        cache.invalidate(ROOT, InvalidationReason::Explicit);
        assert!(!cache.complete_bake(ROOT));
        assert_eq!(cache.stats(ROOT).unwrap().bakes, 1);
    }

    #[test]
    fn state_and_guard_names_are_stable() {
        assert_eq!(StaticState::Pending.as_str(), "pending");
        assert_eq!(StaticState::Baked.as_str(), "baked");
        assert_eq!(StaticState::Live.as_str(), "live");
        assert_eq!(StaticReason::Thrash.as_str(), "static-thrash");
        assert_eq!(StaticReason::Budget.as_str(), "static-budget");
        assert_eq!(StaticReason::TooLarge.as_str(), "static-too-large");
    }
}

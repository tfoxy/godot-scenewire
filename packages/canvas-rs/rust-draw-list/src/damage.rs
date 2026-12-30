//! Conservative partial-redraw planning for an ordered [`DrawList`].
//!
//! Planning is pure with respect to the executor: only [`Planner::commit`] advances the executed
//! reference. Unmatched old and new draws damage their bounds; matched draws preserve paint order.
//! Regions use device pixels, top-left origin, and `[x, y, width, height]` rectangles.

use crate::cover::{self, CoverFacts, ProgramFacts, PxRect};
use crate::DrawList;

mod back;
mod content;
mod diff;
mod lighting;
mod mask;
mod signature;
use content::ContentCache;
use mask::Mask;
use signature::{snapshot, Snapshot};

/// Executor facts not stored in a draw list. Revisions must change on upload, free and alias.
pub trait DamageFacts {
    fn texture_revision(&self, id: u32) -> u32;
    /// Binding slot, zero-based (draw program minus one).
    fn program(&self, slot: u32) -> ProgramFacts;
    fn reads_time(&self, slot: u32) -> bool;
    fn program_revision(&self, _slot: u32) -> u32 {
        0
    }
    /// Independent lit program identity, including completion and readiness.
    fn lit_program_revision(&self, _id: u32) -> u64 {
        0
    }
    /// The same admission predicates the executor uses, including program readiness.
    fn admitted(&self, list: &DrawList, d: usize) -> bool;
    /// Whether the light texture has a region in this frame's atlas.
    fn light_in_atlas(&self, _texture: u32) -> bool {
        true
    }
}

struct BoundsFacts<'a, F>(&'a F);
impl<F: DamageFacts> CoverFacts for BoundsFacts<'_, F> {
    fn opacity(&self, _: u32) -> Option<&crate::opacity::Opacity> {
        None
    }
    fn program(&self, slot: u32) -> ProgramFacts {
        self.0.program(slot)
    }
}

/// Partial-plan thresholds. A plan over `area_max` or `calls_max` becomes a full redraw, and one with
/// more than `regions_max` regions is merged into fewer; the damage itself is conservative either
/// way, so the thresholds choose a frame's cost, never its pixels.
#[derive(Clone, Debug)]
pub struct PlanOptions {
    /// Damage grid cell size, in device pixels.
    pub cell: u32,
    /// Most regions a partial plan keeps; more are merged into fewer, larger ones.
    pub regions_max: usize,
    /// Largest partial area, as a fraction of the target.
    pub area_max: f32,
    /// Largest per-region replay count, as a fraction of the admitted draws. A non-finite value
    /// turns the limit off.
    pub calls_max: f32,
}
impl Default for PlanOptions {
    /// Four regions and no call limit. Replaying the draws that touch a few small regions is
    /// cheaper than a full-target redraw on tiled GPUs. A call limit rejected small partial plans whose draws span several regions,
    /// and so turned cheap frames into full ones; a finite `calls_max` override still applies it.
    /// Four regions bound the per-region replay overhead; further changes merge into larger
    /// regions, which the area limit still caps.
    fn default() -> Self {
        Self {
            cell: 32,
            regions_max: 4,
            area_max: 0.5,
            calls_max: f32::INFINITY,
        }
    }
}

impl PlanOptions {
    /// Planner thresholds only; the executor still gates planning when damage is Off.
    pub fn preset(preset: crate::policy::DamagePreset) -> Self {
        let mut options = Self::default();
        if preset == crate::policy::DamagePreset::Stepped {
            // Limit partials to 12% of the target: large partial redraws lose on tiled mobile
            // GPUs because retained tiles must be loaded and draws replayed per region. TIME
            // steps damage their readers; unchanged TIME needs no separate step detection.
            options.area_max = 0.12;
        }
        options
    }

    /// These options with `limits`' set fields replacing their thresholds; `None` keeps them.
    pub fn with_limits(mut self, limits: Option<PlanLimits>) -> Self {
        if let Some(limits) = limits {
            if let Some(regions_max) = limits.regions_max {
                self.regions_max = regions_max;
            }
            if let Some(area_max) = limits.area_max {
                self.area_max = area_max;
            }
            if let Some(calls_max) = limits.calls_max {
                self.calls_max = calls_max;
            }
        }
        self
    }
}

/// Largest `regions_max` a [`PlanLimits`] override accepts.
pub const LIMITS_REGIONS_MAX: usize = 64;

/// A QA override of a preset's partial-plan limits, applied by [`PlanOptions::with_limits`] so a
/// tester can compare limits on a device without changing the presets. Each unset field keeps the
/// preset's value; the cell size is not overridable. The limits only choose between a partial
/// plan and a full redraw, and how far the partial's regions merge; the damage itself stays
/// conservative either way, so an override changes the cost of a frame, never its pixels.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct PlanLimits {
    pub regions_max: Option<usize>,
    pub area_max: Option<f32>,
    /// `f32::INFINITY` turns the replay-count limit off.
    pub calls_max: Option<f32>,
}

impl PlanLimits {
    /// Validated limits: `regions_max` in `1..=LIMITS_REGIONS_MAX`, `area_max` finite and
    /// positive, `calls_max` positive (finite, or infinite for off).
    pub fn new(
        regions_max: Option<usize>,
        area_max: Option<f32>,
        calls_max: Option<f32>,
    ) -> Result<Self, String> {
        if regions_max.is_some_and(|n| !(1..=LIMITS_REGIONS_MAX).contains(&n)) {
            return Err(format!(
                "damage limits: regions_max must be an integer in 1..={LIMITS_REGIONS_MAX}"
            ));
        }
        if area_max.is_some_and(|a| !a.is_finite() || a <= 0.0) {
            return Err("damage limits: area_max must be finite and positive".into());
        }
        // +inf is the documented "off".
        if calls_max.is_some_and(|c| c.is_nan() || c <= 0.0) {
            return Err("damage limits: calls_max must be positive or infinite (off)".into());
        }
        Ok(Self {
            regions_max,
            area_max,
            calls_max,
        })
    }

    /// No field set: the preset applies unchanged.
    pub fn is_unset(&self) -> bool {
        *self == Self::default()
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum FullReason {
    First,
    Invalidated,
    DirtyAll,
    ScreenReader,
    HistoryRead,
    Area,
    Calls,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Plan {
    Skip,
    Full(FullReason),
    Partial {
        regions: Vec<[i32; 4]>,
        back_regions: Vec<[i32; 4]>,
    },
}

/// A reader or mipmap operation responsible for a conservative full-redraw fallback.
/// For an operation, `draw` is its `before` position and `op` is its screen-op table index.
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct FullTrigger {
    pub draw: usize,
    pub op: Option<usize>,
    /// Zero-based binding slot; absent for builtin draws and screen operations.
    pub program_slot: Option<u32>,
    pub bounds: [i32; 4],
}

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct PlanStats {
    pub changed_old: usize,
    pub changed_new: usize,
    pub matched: usize,
    pub changed_old_ops: usize,
    pub changed_new_ops: usize,
    pub structural: bool,
    pub area_permille: u32,
    pub region_count: usize,
    /// Sum of admitted draw/region intersections (a draw can replay in several regions).
    pub replayed_draws: usize,
    pub admitted_draws: usize,
    /// Number of entries in the input draw table, including back-buffer producers.
    pub planned_draws: usize,
    /// Readers and mipmap operations whose inputs are not fresh from an earlier Clear/Copy.
    pub history_reads: usize,
    /// Triggers for the returned ScreenReader/HistoryRead reason, empty for other plans.
    pub full_triggers: Vec<FullTrigger>,
    /// For an Area or Calls fallback, the rejected partial plan's damaged area (permille of the
    /// target) and replayed draws, which the full plan's `area_permille` and `replayed_draws`
    /// overwrite; zero for every other plan.
    pub fallback_area_permille: u32,
    pub fallback_replayed_draws: usize,
}

#[derive(Default)]
pub struct Planner {
    previous: Option<Snapshot>,
    pending: Option<Snapshot>,
    invalidated: bool,
    content: ContentCache,
    diff: diff::Scratch,
}

impl Planner {
    pub fn new() -> Self {
        Self::default()
    }

    pub fn plan(
        &mut self,
        list: &DrawList,
        facts: &impl DamageFacts,
        opts: &PlanOptions,
    ) -> (Plan, PlanStats) {
        let next = snapshot(list, facts, Some(&mut self.content));
        self.plan_snapshot(list, opts, next, false)
    }

    /// Reference implementation for diagnostic comparisons; always walks all geometry.
    pub fn plan_naive(
        &mut self,
        list: &DrawList,
        facts: &impl DamageFacts,
        opts: &PlanOptions,
    ) -> (Plan, PlanStats) {
        self.plan_snapshot(list, opts, snapshot(list, facts, None), true)
    }

    fn plan_snapshot(
        &mut self,
        list: &DrawList,
        opts: &PlanOptions,
        next: Snapshot,
        naive: bool,
    ) -> (Plan, PlanStats) {
        let mut stats = PlanStats {
            admitted_draws: next.replay.iter().filter(|(_, admitted)| *admitted).count(),
            history_reads: next.back.history_reads,
            planned_draws: list.draws.len(),
            ..PlanStats::default()
        };
        let mut damage = Mask::new(list.target.width, list.target.height, opts.cell);
        if let Some(old) = &self.previous {
            let reference;
            let (a, b) = if naive {
                reference = diff::unmatched(&old.draws, &next.draws);
                (reference.0.as_slice(), reference.1.as_slice())
            } else {
                self.diff.unmatched(&old.draws, &next.draws)
            };
            if !old.lights.is_empty() || !next.lights.is_empty() {
                let (removed, added) = diff::unmatched(&old.lights, &next.lights);
                for i in removed {
                    damage.add(old.lights[i].bounds);
                }
                for i in added {
                    damage.add(next.lights[i].bounds);
                }
            }
            stats.changed_old_ops = a.iter().filter(|&&i| old.draws[i].is_op).count();
            stats.changed_new_ops = b.iter().filter(|&&i| next.draws[i].is_op).count();
            stats.changed_old = a.len() - stats.changed_old_ops;
            stats.changed_new = b.len() - stats.changed_new_ops;
            stats.matched = next.draw_count - stats.changed_new;
            stats.structural = old.draw_count != next.draw_count || !a.is_empty() || !b.is_empty();
            for &i in a {
                damage.add(old.draws[i].bounds);
            }
            for &i in b {
                damage.add(next.draws[i].bounds);
            }
        } else {
            stats.changed_new = next.draw_count;
            stats.changed_new_ops = next.draws.iter().filter(|d| d.is_op).count();
            stats.structural = !next.draws.is_empty();
        }
        let reason = if self.invalidated {
            Some(FullReason::Invalidated)
        } else if self.previous.is_none() {
            Some(FullReason::First)
        } else if self
            .previous
            .as_ref()
            .is_some_and(|p| p.target != next.target)
        {
            Some(FullReason::Invalidated)
        } else if list.dirty.all {
            Some(FullReason::DirtyAll)
        } else {
            next.back.expand(&mut damage, opts.regions_max)
        };
        let plan = if let Some(reason) = reason {
            stats.full_triggers = match reason {
                FullReason::ScreenReader => next.back.screen_triggers(&damage),
                FullReason::HistoryRead => next.back.history_triggers.clone(),
                _ => Vec::new(),
            };
            Plan::Full(reason)
        } else if damage.is_empty() {
            Plan::Skip
        } else {
            let regions = damage.regions(opts.regions_max);
            stats.replayed_draws = regions
                .iter()
                .map(|r| {
                    let r = PxRect::xywh(*r);
                    next.replay
                        .iter()
                        .filter(|(bounds, admitted)| *admitted && bounds.intersects(&r))
                        .count()
                })
                .sum();
            let area: i64 = regions.iter().map(|r| PxRect::xywh(*r).area()).sum();
            let target_area = u64::from(list.target.width) * u64::from(list.target.height);
            stats.area_permille = (area as u64 * 1000).checked_div(target_area).unwrap_or(0) as u32;
            stats.region_count = regions.len();
            if area as f64 > f64::from(opts.area_max) * target_area as f64 {
                Plan::Full(FullReason::Area)
            } else if opts.calls_max.is_finite()
                && stats.replayed_draws as f64
                    > f64::from(opts.calls_max) * stats.admitted_draws as f64
            {
                Plan::Full(FullReason::Calls)
            } else {
                Plan::Partial {
                    regions,
                    back_regions: if next.back.has_back_draws {
                        damage.dilated().regions(opts.regions_max)
                    } else {
                        Vec::new()
                    },
                }
            }
        };
        if matches!(plan, Plan::Full(FullReason::Area | FullReason::Calls)) {
            stats.fallback_area_permille = stats.area_permille;
            stats.fallback_replayed_draws = stats.replayed_draws;
        }
        if matches!(plan, Plan::Full(_)) {
            stats.area_permille = 1000;
            stats.region_count = 1;
            stats.replayed_draws = stats.admitted_draws;
        }
        self.pending = Some(next);
        (plan, stats)
    }

    /// Bounds from the last planned snapshot, indexed by draw. Valid until the next plan.
    pub fn draw_bounds(&self, d: usize) -> crate::cover::PxRect {
        self.pending
            .as_ref()
            .or(self.previous.as_ref())
            .and_then(|s| s.replay.get(d))
            .map_or(crate::cover::PxRect::EMPTY, |r| r.0)
    }

    /// Forget geometry when an external consumer cleared dirty ranges between plans.
    pub fn clear_content_cache(&mut self) {
        self.content = ContentCache::default();
    }

    /// Call only after the most recently planned frame was successfully executed or skipped.
    pub fn commit(&mut self) {
        if let Some(next) = self.pending.take() {
            self.previous = Some(next);
            self.invalidated = false;
        }
    }

    /// Discard pending and executed references after failed execution or target/context changes.
    pub fn invalidate(&mut self) {
        self.clear_content_cache();
        self.previous = None;
        self.pending = None;
        self.invalidated = true;
    }
}

#[cfg(test)]
mod tests;

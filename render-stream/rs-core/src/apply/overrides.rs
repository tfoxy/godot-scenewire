//! the client's override table in the applier, and the
//! read-only queries extensions make of the resolved state.
//!
//! An override is pre-multiplied in presentation space and inherited by the subtree:
//! `final_xf' = O · (parent_xf' · it.xform)`, composed in `cull` and in the rows-only path's
//! `move_rec`. Because every override is a left factor in presentation space, an item's drawn
//! transform is `E · F`, with `F` the game's transform and `E = O_n · … · O_1` the overrides of
//! the item and its ancestors, nearest first. The queries read the game's state (`F`), never `E`.
//!
//! With an empty table the applier does no per-item work: `walk` and `move_subtree` pick the
//! `OV = false` instance of `cull` / `move_rec`, which is the code before TAG2.

use super::geom::{self, Rect, Xform};
use super::{Applier, IdMap, IntegerIdSet, LoadingPlaceholder, Why};
use crate::apply::payloads::PayloadStore;
use crate::state::{Canvas, Commands, Id, Item, Origin, Parent, ParentKind, ResolvedState, TxDelta};
use std::{collections::HashSet, hash::BuildHasher, ops::ControlFlow};

/// Walk-only views of removed frozen records. Commands remain in their lowered records;
/// the walk needs only the held structure and display, including the original parent edge.
#[derive(Default)]
pub(super) struct FrozenWalk {
    pub items: IdMap<Item>,
    item_children: IdMap<Vec<Id>>,
    canvas_items: IdMap<Vec<Id>>,
}

impl FrozenWalk {
    pub fn children(&self, parent: Parent) -> &[Id] {
        let map = match parent.kind {
            ParentKind::Item => &self.item_children,
            ParentKind::Canvas => &self.canvas_items,
        };
        map.get(&parent.id).map_or(&[], Vec::as_slice)
    }
}

/// Floats per item in [`Applier::set_overrides`]' packed table: 6 affine (Godot's column order:
/// x axis, y axis, origin), 4 modulate, 1 visible (0 hides the subtree), 1 hold and raise,
/// 4 clip outsets (left, top, right, bottom). Hold is 0 live, 1 frozen, or 2 cached.
/// Raised entries set bit 2 in the hold value (4, 5, 6). Other legacy nonzero values freeze.
pub const OVERRIDE_FLOATS: usize = 16;

/// HIT1 [`Applier::set_hit_filters`]: the node takes pointer input (`mouse_filter` STOP or PASS).
pub const HIT_INPUT: u8 = 1;
/// HIT1: Godot's GUI picking never stops at this item (an IGNORE Control, or not a Control).
pub const HIT_IGNORE: u8 = 2;

/// HIT1: a packed filter table is well formed (one filter per id, each [`HIT_INPUT`] or
/// [`HIT_IGNORE`]), or the `hit-filters` error.
pub fn check_hit_filters(ids: &[u32], filters: &[u8]) -> Result<(), String> {
    if ids.len() != filters.len() {
        return Err(format!(
            "hit-filters: {} ids need {} filters, got {}",
            ids.len(),
            ids.len(),
            filters.len()
        ));
    }
    match ids.iter().zip(filters).find(|(_, f)| !matches!(**f, HIT_INPUT | HIT_IGNORE)) {
        Some((id, f)) => Err(format!("hit-filters: item {id} has filter {f}")),
        None => Ok(()),
    }
}

/// The item parent of `id` in the state (None at a canvas or for an unknown id).
pub(super) fn parent_item(state: &ResolvedState, id: Id) -> Option<Id> {
    state.items.get(&id).and_then(item_parent)
}

fn item_parent(item: &Item) -> Option<Id> {
    item.parent
        .filter(|p| p.kind == ParentKind::Item)
        .map(|p| p.id)
}

/// Whether `id` is `root` or inside its subtree.
fn under(state: &ResolvedState, id: Id, root: Id) -> bool {
    let mut cur = Some(id);
    for _ in 0..=state.items.len() {
        match cur {
            Some(c) if c == root => return true,
            Some(c) => cur = parent_item(state, c),
            None => return false,
        }
    }
    false
}

/// ID2: one step of [`Applier::pick_tree`]'s depth-first walk: enter an item under its parent's
/// transform, or (after its children) test it under its own.
enum PickVisit {
    Enter(Id, Xform),
    Leave(Id, Xform),
    EndClip,
}

/// ID2: push `ids` (siblings) so that the highest `draw_index` pops first; ties keep the state's
/// order, the later one first (the one drawn later, as the walk's append order).
fn push_siblings(state: &ResolvedState, ids: &[Id], parent_xf: Xform, stack: &mut Vec<PickVisit>) {
    let from = stack.len();
    stack.extend(ids.iter().map(|&c| PickVisit::Enter(c, parent_xf)));
    insertion_sort_by_key(&mut stack[from..], |v| match v {
        PickVisit::Enter(c, _) | PickVisit::Leave(c, _) => {
            state.items.get(c).map_or(i64::MIN, |it| it.draw_index)
        }
        PickVisit::EndClip => i64::MIN,
    });
}

/// A stable insertion sort: sibling lists arrive in (or near) `draw_index` order, so this is
/// O(n) in practice, and it keeps the default wasm small (the std stable sort is several KB per
/// instance; the 8 KB budget).
fn insertion_sort_by_key<T, K: Ord>(v: &mut [T], key: impl Fn(&T) -> K) {
    for i in 1..v.len() {
        let mut j = i;
        while j > 0 && key(&v[j - 1]) > key(&v[j]) {
            v.swap(j - 1, j);
            j -= 1;
        }
    }
}

/// A transform with determinant 0 (or not finite): Godot prunes the subtree.
fn singular(xf: &Xform) -> bool {
    let det = xf[0] * xf[3] - xf[1] * xf[2];
    det == 0.0 || !det.is_finite()
}

/// A local rectangle and the transform from its space to the pick space.
pub(super) struct PickGeometry {
    pub rect: Rect,
    pub xform: Xform,
}

impl PickGeometry {
    fn contains(&self, p: [f32; 2]) -> bool {
        contains_rect(
            &self.rect,
            geom::xform_point(&geom::affine_inverse(&self.xform), p),
        )
    }
}

/// Rect2::has_point: begin inclusive, end exclusive.
pub(super) fn contains_rect(rect: &Rect, [x, y]: [f32; 2]) -> bool {
    let [rx, ry, rw, rh] = *rect;
    x >= rx && y >= ry && x < rx + rw && y < ry + rh
}

pub(super) fn scissor_misses(scissor: &Rect, [x, y]: [f32; 2]) -> bool {
    let [sx, sy, sw, sh] = *scissor;
    x < sx || y < sy || x >= sx + sw || y >= sy + sh
}

/// A point query can prune a clip or return the first hit. A snapshot sees every candidate
/// and receives the matching end of each clip it enters.
pub(super) trait PickVisitor {
    fn candidate(&mut self, id: Id, geometry: PickGeometry) -> ControlFlow<Id>;
    fn scissor(&mut self, rect: Option<Rect>) -> bool;
    fn clip(&mut self, geometry: PickGeometry) -> bool;
    fn end_clip(&mut self) {}
}

struct PointPick<F> {
    point: [f32; 2],
    hit: F,
}

impl<F: FnMut(Id) -> ControlFlow<Id>> PickVisitor for PointPick<F> {
    fn candidate(&mut self, id: Id, geometry: PickGeometry) -> ControlFlow<Id> {
        if geometry.contains(self.point) {
            return (self.hit)(id);
        }
        ControlFlow::Continue(())
    }

    fn scissor(&mut self, rect: Option<Rect>) -> bool {
        !rect.is_some_and(|r| scissor_misses(&r, self.point))
    }

    fn clip(&mut self, geometry: PickGeometry) -> bool {
        geometry.contains(self.point)
    }
}

/// One item's override.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Override {
    pub xform: Xform,
    pub modulate: [f32; 4],
    pub visible: bool,
    /// Frozen subtree: hold the subtree. `apply` keeps the records of items whose nearest
    /// frozen ancestor has this flag, skipping their upserts and removals.
    pub frozen: bool,
    /// Request a cached static subtree. Cached implies frozen; only hold mode 2 enables it.
    pub cached: bool,
    /// Sort this subtree in the raised band of its canvas.
    pub raise: bool,
    /// Screen-space clip growth [left, top, right, bottom], before ancestor intersection.
    pub clip_outset: [f32; 4],
}

impl Override {
    /// Enlarge an already transformed clip box; zero preserves the original rect exactly.
    pub(super) fn outset_clip(&self, rect: Rect) -> Rect {
        if self.clip_outset == [0.0; 4] {
            return rect;
        }
        let [l, t, r, b] = self.clip_outset;
        [rect[0] - l, rect[1] - t, rect[2] + l + r, rect[3] + t + b]
    }
}

/// TAG2 sabotages (each must fail its check).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct OverrideSabotage {
    /// Forget refresh dirt in deferred mode: the next draw reads a stale cover result.
    pub settle_skips_refresh: bool,
    /// `override-no-inherit`: the override reaches the item's own row only (`write_row`'s
    /// composition): its children, cull and clip stay where the game put them.
    pub no_inherit: bool,
    /// `override-no-damage`: an override applied outside a transaction (the redraw path) rewrites
    /// the rows without marking them dirty, so the executor draws the rows it already holds.
    pub no_damage: bool,
    /// `override-fast-path-miss`: the rows-only path of a transaction (`move_rec`) ignores the
    /// table, so a transform-only frame under an override draws the game's transform.
    pub fast_path_miss: bool,
    /// INP1 `inverse-skip`: [`Applier::to_game`] returns the hit item with the point unmapped
    /// (the inverse of the item's effective override is never applied).
    pub inverse_skip: bool,
    /// FRZ-HOOK `frozen-still-applies`: host upserts and removals still apply to frozen items.
    /// Fails the freeze-then-apply check.
    pub frozen_still_applies: bool,
    /// FRZ-HOOK `frozen-sweeps`: [`Applier::referenced_payload_hashes`] omits the frozen
    /// subtree's payloads, so the retention sweep drops them. Fails the retention check.
    pub frozen_sweeps: bool,
    /// ID2 `pick-draw-order`: under [`PickOrder::Tree`], [`Applier::pick`] still reads HIT1's draw
    /// order. Fails the pick oracle at the `z_index`, `show_behind_parent` and undrawn points.
    pub pick_draw_order: bool,
    /// ID2 `pick-no-rect`: the tree pick tests an item's drawn content rect only, never its custom
    /// rect, so a Control that draws nothing (a `Hitbox`) is never found.
    pub pick_no_rect: bool,
    /// ID2 `pick-no-clip`: the tree pick visits a clipping item's children outside its rect.
    pub pick_no_clip: bool,
}

/// the order [`Applier::pick`]
/// reads. `Drawn` (the default) is HIT1's topmost-drawn reading; `Tree` is Godot's GUI pick order
/// ([`Applier::pick_tree`]). Either reads the mouse filters; with none set, both are
/// [`Applier::hit_test`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum PickOrder {
    #[default]
    Drawn,
    Tree,
}

impl PickOrder {
    /// The wasm and C ABI code: 0 drawn, 1 tree, else the `pick-order` error.
    pub fn from_code(code: u32) -> Result<PickOrder, &'static str> {
        match code {
            0 => Ok(PickOrder::Drawn),
            1 => Ok(PickOrder::Tree),
            _ => Err("pick-order: the order is 0 (drawn) or 1 (tree)"),
        }
    }
}

/// What [`Applier::refresh_overrides`] did.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Refresh {
    /// The table had not changed since it was last composed.
    Clean,
    /// A transaction is accepted and not applied yet: its apply composes the table.
    Deferred,
    /// The changed subtrees' rows were rewritten (`move_subtree`).
    Moved,
    /// A visibility change (or a move the rows cannot follow) re-walked and re-assembled.
    Walked,
}

/// The game's view of one item ([`Applier::query_item`]).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct ItemFacts {
    pub parent: Option<Id>,
    /// Effective visibility: the item and its ancestors visible, in the cull mask, on an
    /// attached canvas.
    pub visible: bool,
    /// The draw transform (`final_xform`, or the canvas's under `use_identity_transform`).
    pub xform: Option<Xform>,
    /// The global AABB of the item's own lowered commands under `xform`, presentation px.
    pub rect: Option<Rect>,
}

impl Applier {
    pub fn display_local(&self, id: Id, item: &crate::state::Item) -> crate::tweens::Display {
        // The sabotage accepts frozen upserts; neither a held pose nor tween playback may
        // hide them from the draw path.
        if self.ov_sabotage.frozen_still_applies && self.frozen.contains_key(&id) {
            return crate::tweens::Display::host(item);
        }
        self.frozen_display
            .get(&id)
            .or_else(|| self.tweens.display.get(&id))
            .copied()
            .unwrap_or_else(|| crate::tweens::Display::host(item))
    }
    /// Sample below extension overrides; refresh uses the existing move/walk, clipping, picking,
    /// cover and damage paths. No table ownership is acquired by playback.
    pub fn tween_tick(
        &mut self,
        state: &ResolvedState,
        payloads: &PayloadStore,
        local_us: f64,
        picture: Option<(i64, &[crate::tweens::Record])>,
    ) -> Refresh {
        if picture.is_none() && !self.tweens.active() {
            return Refresh::Clean;
        }
        // Match extension redraws: never sample against accepted-but-undrawn host fields.
        // The anchor stays unchanged, so the next eligible tick includes the elapsed wait.
        if picture.is_none() && (self.prepared || self.first) {
            return Refresh::Deferred;
        }
        let old = self.tweens.display.clone();
        let old_materials = self.tweens.materials.display.clone();
        if let Some((time, records)) = picture {
            self.tweens.picture(time, local_us, records, state);
        } else {
            self.tweens.sample(local_us, state);
            self.tweens.diagnostics.tween_redraws += 1;
        }
        for id in old.keys().chain(self.tweens.display.keys()) {
            if !self.frozen.contains_key(id) && old.get(id) != self.tweens.display.get(id) {
                self.ov_changed.push(*id);
            }
        }
        let materials: Vec<_> = old_materials
            .keys()
            .chain(self.tweens.materials.display.keys())
            .filter(|id| old_materials.get(id) != self.tweens.materials.display.get(id))
            .copied()
            .collect::<std::collections::BTreeSet<_>>()
            .into_iter()
            .collect();
        self.refresh_tween_materials(state, payloads, &materials);
        let refresh = self.refresh_overrides(state, payloads);
        if refresh != Refresh::Deferred && !self.first {
            self.tick_surfaces(state, payloads);
        }
        refresh
    }

    pub(super) fn refresh_tween_materials(
        &mut self,
        state: &ResolvedState,
        payloads: &PayloadStore,
        materials: &[Id],
    ) {
        if materials.is_empty() {
            return;
        }
        // A restore can evict a cover sampler between transactions. Re-lower before a local assembly.
        if !self.opaque_shader_items.is_empty() && !self.restore_resized.is_empty() && !self.first {
            self.reapply(state, payloads);
            return;
        }
        let pending_changed = self.refresh_bindings(
            state,
            &TxDelta {
                materials_upserted: materials.to_vec(),
                ..TxDelta::default()
            },
            &[],
            payloads,
        );
        let assembled = self.loading_placeholder != LoadingPlaceholder::White && pending_changed;
        if assembled {
            self.assemble(state, payloads);
            // `assemble` rebuilds the multimesh slots unwritten; every assembly is followed by
            // `write_instances` so a shifted instanced draw never reads another mesh's data.
            self.write_instances(state, payloads);
        }
        if self.request_cover(assembled) || (assembled && !self.cover.deferred) {
            self.expected_calls = Some(self.list.merged_draw_count() as u32);
        }
        self.coalesce_dirty();
    }

    /// Replace the override table with `ids` and their [`OVERRIDE_FLOATS`] values each. Ids not
    /// listed have no override. The changed ids are recorded and composed at the next apply or
    /// [`Applier::refresh_overrides`], whichever comes first.
    pub fn set_overrides(&mut self, ids: &[u32], vals: &[f32]) -> Result<(), String> {
        self.set_background_overrides(ids, vals, &[])
    }

    /// Install a composed table. Only the built-in background rows keep a complete
    /// picture on screen while their replacements wait for resources.
    pub fn set_background_overrides(
        &mut self,
        ids: &[u32],
        vals: &[f32],
        backgrounds: &[Id],
    ) -> Result<(), String> {
        if vals.len() != ids.len() * OVERRIDE_FLOATS {
            return Err(format!(
                "override-table: {} ids need {} floats, got {}",
                ids.len(),
                ids.len() * OVERRIDE_FLOATS,
                vals.len()
            ));
        }
        let mut next: IdMap<Override> = IdMap::default();
        next.reserve(ids.len());
        for (k, &id) in ids.iter().enumerate() {
            let v = &vals[k * OVERRIDE_FLOATS..(k + 1) * OVERRIDE_FLOATS];
            if v.iter().any(|f| !f.is_finite()) {
                return Err(format!("override-table: item {id} has a non-finite value"));
            }
            let raise = matches!(v[11], 4.0 | 5.0 | 6.0);
            let hold = if raise { f32::from(v[11] as u8 & 0b11) } else { v[11] };
            let o = Override {
                xform: [v[0], v[1], v[2], v[3], v[4], v[5]],
                modulate: [v[6], v[7], v[8], v[9]],
                visible: v[10] != 0.0,
                frozen: hold != 0.0,
                cached: hold == 2.0,
                raise,
                clip_outset: [v[12], v[13], v[14], v[15]],
            };
            if next.insert(id, o).is_some() {
                return Err(format!("override-table: item {id} is listed twice"));
            }
        }
        let mut raise_changes = Vec::new();
        let has_bakes = !self.static_render.bakes.is_empty();
        for (id, o) in &next {
            let old = self.overrides.get(id);
            if old.is_some_and(|o| o.raise) != o.raise {
                self.ov_walk = true;
                if has_bakes {
                    raise_changes.push(*id);
                }
            }
            match old {
                Some(old) if old == o => {}
                Some(old) => {
                    self.ov_walk |= old.visible != o.visible || old.clip_outset != o.clip_outset;
                    self.ov_changed.push(*id);
                    if old.frozen != o.frozen || old.cached != o.cached {
                        self.frozen_dirty = true;
                        if old.frozen && !o.frozen {
                            self.unfrozen.push(*id);
                        }
                    }
                }
                None => {
                    self.ov_walk |= !o.visible || o.clip_outset != [0.0; 4];
                    self.ov_changed.push(*id);
                    if o.frozen {
                        self.frozen_dirty = true;
                    }
                }
            }
        }
        for (id, old) in &self.overrides {
            if !next.contains_key(id) {
                self.ov_walk |= old.raise || !old.visible || old.clip_outset != [0.0; 4];
                if old.raise && has_bakes {
                    raise_changes.push(*id);
                }
                self.ov_changed.push(*id);
                if old.frozen {
                    self.frozen_dirty = true;
                    self.unfrozen.push(*id);
                }
            }
        }
        // Mutate registration only after validating the entire replacement table.
        let released: Vec<Id> = self
            .overrides
            .iter()
            .filter(|(id, old)| {
                old.cached
                    && (!next.get(id).is_some_and(|o| o.cached)
                        || self.static_render.backgrounds.contains(id) != backgrounds.contains(id))
            })
            .map(|(id, _)| *id)
            .collect();
        for id in released {
            self.static_cache.release(id);
            self.release_static(id);
        }
        self.static_render.backgrounds.clear();
        self.static_render
            .backgrounds
            .extend(backgrounds.iter().copied());
        for (id, o) in &next {
            if o.cached {
                self.static_cache.register(*id);
            }
        }
        if !raise_changes.is_empty() {
            self.invalidate_static_member_raise(&raise_changes, &next);
        }
        // A table going from empty to set (or back) changes which `cull` instance walks; the
        // rows-only path below handles it, since `move_subtree` composes from the parent's record.
        self.overrides = next;
        Ok(())
    }

    /// The table as it was last set.
    pub fn overrides(&self) -> impl Iterator<Item = (Id, &Override)> + '_ {
        self.overrides.iter().map(|(id, o)| (*id, o))
    }

    /// Whether the table changed since it was last composed.
    pub fn overrides_dirty(&self) -> bool {
        !self.ov_changed.is_empty() || self.ov_walk
    }

    /// The redraw path (§3.2 "Redraw"): compose a changed table now, with no transaction. The
    /// changed subtrees' rows are recomputed (`move_subtree`) and marked dirty; a visibility
    /// or raise change, a clip in a moved subtree or a canvas group walks and re-assembles. While a
    /// transaction is accepted and not applied, composition is deferred to that apply; frozen
    /// membership and display are captured from the applied records, before the accepted state
    /// replaces them. Before the first apply there are no records, so capture the supplied state.
    pub fn refresh_overrides(&mut self, state: &ResolvedState, payloads: &PayloadStore) -> Refresh {
        if !self.overrides_dirty() {
            return Refresh::Clean;
        }
        // Capture before deferring composition: the next apply may already carry host changes
        // to the newly frozen subtree. Its membership sync must then keep this display.
        self.sync_frozen(state);
        if self.prepared || self.first {
            return Refresh::Deferred;
        }
        if !self.opaque_shader_items.is_empty() && !self.restore_resized.is_empty() {
            self.reapply(state, payloads);
            return Refresh::Walked;
        }
        let static_active = !self.static_cache.is_empty() || self.static_render.released;
        if static_active {
            self.check_static_environments(state);
        }
        let static_pending = static_active
            && self.static_cache.roots().any(|root| {
                self.static_cache.stats(root).unwrap().state
                    != super::static_cache::StaticState::Baked
            });
        if static_active && (self.force_walk || static_pending || self.static_render.released) {
            // Cached redraws need apply's ancestor/range checks, reconciliation and re-bake.
            // A released bake also reconciles its held commands before the redraw goes live.
            // Reentry keeps the applied-frame cache clock unchanged.
            let reentry = self.static_render.reentry;
            self.static_render.reentry = true;
            self.apply(state, &TxDelta::default(), payloads);
            self.static_render.reentry = reentry;
            return Refresh::Walked;
        }
        let changed = std::mem::take(&mut self.ov_changed);
        // With no cache activity, preserve the original refresh contract: apply consumes
        // viewport invalidation and reconciles plain frozen roots on its next transaction.
        let forced = static_active && std::mem::take(&mut self.force_walk);
        let mut walk = std::mem::take(&mut self.ov_walk) || forced || self.always_walk;
        if !walk && self.has_removed_frozen_members(state) {
            self.stats.why |= Why::MOVE_FALLBACK;
            walk = true;
        }
        // I4: a changed subtree that reaches a canvas group walks (`moves_reach_group`).
        if !walk
            && ((self.back_buffer_always_walks && !self.back_buffer_items.is_empty())
                || super::moves_reach_group(&self.group_owners, state, &changed))
        {
            self.stats.why |= Why::BACK_BUFFER;
            walk = true;
        }
        let saved_dirty = self
            .ov_sabotage
            .no_damage
            .then(|| self.list.dirty.items.clone());
        if !walk {
            self.move_attach = false;
            for id in changed {
                if !self.move_subtree(state, id) {
                    walk = true;
                    break;
                }
            }
        }
        let mut assembled = false;
        let result = if walk {
            self.stats.why |= Why::OVERRIDE;
            self.walk(state);
            if self.loading_placeholder != LoadingPlaceholder::White {
                self.refresh_bindings(state, &TxDelta::default(), &[], payloads);
            }
            self.assemble(state, payloads);
            assembled = true;
            if self.loading_placeholder == LoadingPlaceholder::White {
                self.refresh_bindings(state, &TxDelta::default(), &[], payloads);
            }
            self.write_instances(state, payloads);
            if !self.cover.deferred {
                self.expected_calls = Some(self.list.merged_draw_count() as u32);
            }
            Refresh::Walked
        } else {
            let pending_changed = self.loading_placeholder != LoadingPlaceholder::White
                && self.refresh_bindings(state, &TxDelta::default(), &[], payloads);
            if std::mem::take(&mut self.move_attach) || pending_changed {
                self.assemble(state, payloads);
                assembled = true;
                self.write_instances(state, payloads);
                if !self.cover.deferred {
                    self.expected_calls = Some(self.list.merged_draw_count() as u32);
                }
            }
            Refresh::Moved
        };
        if static_active
            && (std::mem::take(&mut self.static_render.environment_invalidated)
                || self.static_range_invalidated(state))
        {
            let reentry = self.static_render.reentry;
            self.static_render.reentry = true;
            self.apply(state, &TxDelta::default(), payloads);
            self.static_render.reentry = reentry;
            return Refresh::Walked;
        }
        if !assembled && !self.light_index.moved.is_empty() {
            self.write_lighting(state, false, false, payloads);
        }
        // The cover walk reads the rows this refresh moved: what it left out may show now.
        if self.request_cover(assembled) {
            self.expected_calls = Some(self.list.merged_draw_count() as u32);
        }
        if let Some(saved) = saved_dirty {
            self.list.dirty.items = saved;
        }
        if self.cover.deferred {
            if self.ov_sabotage.settle_skips_refresh {
                self.cover.due = false;
            }
        } else {
            self.coalesce_dirty();
        }
        result
    }

    /// The expected executed calls of the list as last assembled (a refresh may re-assemble).
    pub fn expected_calls(&self) -> u32 {
        self.expected_calls.unwrap_or(0)
    }

    /// TAG2 `onItemsRemoved`: the ids every apply removes are logged while this is on.
    pub fn log_removed(&mut self, on: bool) {
        self.removed_log = on.then(Vec::new);
    }

    /// The ids removed since the last call (empty unless [`Applier::log_removed`]).
    pub fn take_removed(&mut self) -> Vec<Id> {
        self.removed_log.as_mut().map(std::mem::take).unwrap_or_default()
    }

    /// A coding resync discards playback and frozen tween poses before its full arrives.
    /// Recompute frozen displays from that full's host state on the next apply.
    pub fn reset_tweens_for_resync(&mut self) {
        self.tweens.clear();
        self.frozen_display.clear();
        self.frozen_dirty = true;
    }

    /// A fresh applier keeps the session's table, log and frozen displays. Coding resyncs
    /// must call `reset_tweens_for_resync` on the old applier before inheriting them.
    pub fn inherit_overrides(&mut self, old: &mut Applier) {
        self.overrides = std::mem::take(&mut old.overrides);
        self.static_cache = std::mem::take(&mut old.static_cache);
        self.static_render.backgrounds = std::mem::take(&mut old.static_render.backgrounds);
        if !self.static_cache.is_empty() {
            self.invalidate_all_static(super::static_cache::InvalidationReason::ExecutorRebuilt);
        }
        self.removed_log = old.removed_log.take();
        self.hit_filters = std::mem::take(&mut old.hit_filters);
        self.pick_order = old.pick_order;
        self.ov_sabotage = old.ov_sabotage;
        // The membership, held display and pending unfreeze follow the table. Supersession
        // preserves playback, so its frozen display must survive a later forced walk too.
        // A coding resync cleared that display and marked membership dirty for host recapture.
        self.frozen = std::mem::take(&mut old.frozen);
        self.frozen_display = std::mem::take(&mut old.frozen_display);
        self.frozen_dirty = old.frozen_dirty;
        self.frozen_res_dirty = true;
        self.unfrozen = std::mem::take(&mut old.unfrozen);
        self.reconcile_frozen = old.reconcile_frozen;
    }

    /// Frozen subtree: recompute the frozen membership (every item under a frozen root)
    /// when the table's `frozen` flags changed, and mark a full item reconcile when a root was
    /// unfrozen. Called by `refresh_overrides` and at the top of `apply`; `set_overrides` (which
    /// has no state) only records the change. Membership persists across applies, so a frozen
    /// subtree whose root has left the state stays held until it is unfrozen. A member whose state
    /// entry is gone but whose record is held stays while its root is still frozen (the state has
    /// no parent chain for it to be found again). Under `frozen-still-applies` the host changes
    /// reach the frozen subtree, so its membership follows the state and re-syncs on every call.
    pub fn sync_frozen(&mut self, state: &ResolvedState) {
        let mut unfreeze = !std::mem::take(&mut self.unfrozen).is_empty();
        // A child the host moves away from a frozen root then leaves the set and follows client
        // tweens, as it would on an unfrozen applier.
        let follow_host = self.ov_sabotage.frozen_still_applies && !self.frozen.is_empty();
        if !self.frozen_dirty && !unfreeze && !follow_host {
            return;
        }
        self.frozen_dirty = false;
        self.frozen_res_dirty = true;
        // A prepared state is accepted but has not been painted. Freeze the applied tree and
        // its local display instead; the accepted state may have removed or reparented members.
        // The sabotage follows the state instead.
        let applied = self.prepared && !self.first && !self.ov_sabotage.frozen_still_applies;
        let old = std::mem::take(&mut self.frozen);
        let roots: Vec<Id> =
            self.overrides
                .iter()
                .filter(|(id, o)| {
                    o.frozen
                        && (!o.cached
                            || self.static_cache.stats(**id).is_some_and(|s| {
                                s.state == super::static_cache::StaticState::Baked
                            }))
                })
                .map(|(id, _)| *id)
                .collect();
        // Pending/live cached roots leave the hold set even though their override still
        // says frozen. Reconcile every released hold before live assembly or a new bake.
        unfreeze |= !self.static_cache.is_empty() && old.values().any(|root| !roots.contains(root));
        for &root in &roots {
            let mut stack = vec![root];
            while let Some(cur) = stack.pop() {
                if self.frozen.contains_key(&cur) {
                    continue;
                }
                self.frozen.insert(cur, root);
                if applied {
                    if let Some(rec) = self.items.get(&cur) {
                        stack.extend(rec.key.children.iter().copied());
                    }
                } else if let Some(it) = state.items.get(&cur) {
                    stack.extend(it.children.iter().copied());
                }
            }
        }
        for (id, root) in old {
            if !state.items.contains_key(&id)
                && self.items.contains_key(&id)
                && roots.contains(&root)
            {
                self.frozen.entry(id).or_insert(root);
            }
        }
        self.frozen_display.retain(|id, _| self.frozen.contains_key(id));
        for id in self.frozen.keys() {
            let display = self.tweens.display.get(id).copied().or_else(|| {
                if applied {
                    self.items.get(id).map(|rec| crate::tweens::Display {
                        xform: rec.xform,
                        modulate: rec.modulate,
                        self_modulate: rec.self_modulate,
                    })
                } else {
                    state.items.get(id).map(crate::tweens::Display::host)
                }
            });
            if let Some(display) = display {
                self.frozen_display.entry(*id).or_insert(display);
            }
        }
        self.reconcile_frozen |= unfreeze;
    }

    /// Incremental moves read only host edges. A walk restores held removed members that
    /// those edges no longer name, including top-level items of a moved canvas.
    pub(super) fn has_removed_frozen_members(&self, state: &ResolvedState) -> bool {
        self.frozen
            .keys()
            .any(|id| !state.items.contains_key(id) && self.items.contains_key(id))
    }

    /// Restore removed frozen members to traversal without copying the host state or payloads.
    /// Live items and their child lists still come from the host; a removed member's retained
    /// structural key supplies its old parent, draw order and children until it is unfrozen.
    pub(super) fn frozen_walk(&self, state: &ResolvedState) -> FrozenWalk {
        let mut held = FrozenWalk::default();
        for id in self
            .frozen
            .keys()
            .filter(|id| !state.items.contains_key(*id))
        {
            let Some(rec) = self.items.get(id) else {
                continue;
            };
            let key = &rec.key;
            if let Some(parent) = key.parent {
                let map = match parent.kind {
                    ParentKind::Item => &mut held.item_children,
                    ParentKind::Canvas => &mut held.canvas_items,
                };
                map.entry(parent.id).or_default().push(*id);
            }
            held.items.insert(
                *id,
                Item {
                    id: *id,
                    origin: Origin::Created,
                    parent: key.parent,
                    children: key.children.clone(),
                    visible: key.visible,
                    draw_index: key.draw_index,
                    z_index: key.z_index,
                    z_relative: key.z_relative,
                    behind: key.behind,
                    clip: key.clip,
                    custom_rect: key.custom_rect,
                    visibility_layer: key.visibility_layer,
                    texture_filter: key.texture_filter,
                    texture_repeat: key.texture_repeat,
                    material: key.material,
                    use_parent_material: key.use_parent_material,
                    instance_params: Vec::new(),
                    canvas_group: key.canvas_group,
                    copy_to_backbuffer: key.copy_to_backbuffer,
                    use_identity_transform: key.use_identity_transform,
                    skeleton: key.skeleton,
                    light_mask: key.light_mask,
                    content_version: rec.content_version,
                    xform: rec.xform,
                    modulate: rec.modulate,
                    self_modulate: rec.self_modulate,
                    custom_rect_rect: key.custom_rect_rect,
                    commands: Commands::default(),
                },
            );
        }
        // Frozen membership is a hash table: equal-index additions must not inherit its order.
        for children in held
            .item_children
            .values_mut()
            .chain(held.canvas_items.values_mut())
        {
            children.sort_unstable();
        }
        held
    }

    /// FRZ-HOOK: the frozen root `id` is held under, if any: `id` itself is a member, or an item
    /// ancestor in the state is. Every item met on the way to a member joins the membership, so
    /// one transaction that adds X under a frozen P and Y under X holds both whatever their id
    /// order. `seen` memoizes the ancestors already found free of any member.
    pub(super) fn held_root(
        &mut self,
        state: &ResolvedState,
        id: Id,
        seen: &mut std::collections::HashSet<Id>,
    ) -> Option<Id> {
        if let Some(r) = self.frozen.get(&id) {
            return Some(*r);
        }
        let mut path: Vec<Id> = vec![id];
        let mut cur = id;
        let root = loop {
            let parent = state
                .items
                .get(&cur)
                .and_then(|it| it.parent)
                .filter(|p| p.kind == ParentKind::Item);
            let Some(p) = parent else { break None };
            if let Some(r) = self.frozen.get(&p.id) {
                break Some(*r);
            }
            if seen.contains(&p.id) || path.len() > state.items.len() {
                break None;
            }
            path.push(p.id);
            cur = p.id;
        };
        match root {
            Some(r) => {
                self.frozen_res_dirty = true;
                for m in path {
                    self.frozen.insert(m, r);
                }
            }
            None => seen.extend(path),
        }
        root
    }

    /// FRZ-HOOK: the texture and mesh ids the held (frozen) records still draw from, so the
    /// retention sweep keeps their payloads (they stay resident). Read over the members' records
    /// only (never every record).
    pub fn compute_frozen_resources(
        &self,
    ) -> (std::collections::HashSet<Id>, std::collections::HashSet<Id>) {
        self.collect_frozen_resources()
    }

    fn collect_frozen_resources<S: BuildHasher + Default>(
        &self,
    ) -> (HashSet<Id, S>, HashSet<Id, S>) {
        let mut tex = HashSet::default();
        let mut mesh = HashSet::default();
        for id in self.frozen.keys() {
            if let Some(rec) = self.items.get(id) {
                tex.extend(rec.tex_draws.iter().map(|(t, _)| *t));
                mesh.extend(rec.mesh_versions.iter().map(|(m, _)| *m));
            }
        }
        if !self.static_cache.is_empty() {
            self.static_textures(&mut tex);
        }
        (tex, mesh)
    }

    /// FRZ-HOOK: [`Applier::compute_frozen_resources`], cached until the membership or a held
    /// record changes.
    pub(super) fn frozen_resources(
        &mut self,
    ) -> &(IntegerIdSet, IntegerIdSet) {
        if std::mem::take(&mut self.frozen_res_dirty) {
            self.frozen_res = self.collect_frozen_resources();
        }
        &self.frozen_res
    }

    // ------------------------------------------------------------------------- queries

    /// The walk from `id` up to its canvas: the effective visibility (every item on the chain
    /// visible and in the cull mask, on an attached canvas) and the canvas, or None when the
    /// state holds no such item or the chain breaks (a missing parent or canvas, or a cycle).
    /// No allocation and no transform: [`Applier::item_visible`] is this walk alone.
    fn chain_walk<'s>(&self, state: &'s ResolvedState, id: Id) -> Option<(bool, &'s Canvas)> {
        let mut cur = id;
        let mut visible = true;
        let mut depth = 0usize;
        let canvas = loop {
            let it = state.items.get(&cur)?;
            visible &= it.visible && it.visibility_layer & self.viewport.cull_mask != 0;
            depth += 1;
            let p = it.parent?;
            match p.kind {
                ParentKind::Item => cur = p.id,
                _ => break state.canvases.get(&p.id)?,
            }
            if depth > state.items.len() {
                return None;
            }
        };
        Some((visible && canvas.attached, canvas))
    }

    /// `base · xform(root) · … · xform(id)`, multiplied root first (the order a chain walk down
    /// the tree multiplies in, so the floats are the same). The caller has walked the chain
    /// ([`Applier::chain_walk`]), so every item exists and the recursion ends at the canvas.
    fn compose_down<const TWEEN: bool>(&self, state: &ResolvedState, id: Id, base: &Xform) -> Xform {
        let it = &state.items[&id];
        let local = if TWEEN { self.display_local(id, it).xform } else { it.xform };
        match it.parent {
            Some(p) if p.kind == ParentKind::Item => {
                geom::mul(&self.compose_down::<TWEEN>(state, p.id, base), &local)
            }
            _ => geom::mul(base, &local),
        }
    }

    /// The game's transform chain of `id`: `(final_xform, draw_xform, visible)` with no override,
    /// from the resolved state (the canvas transform times every ancestor's transform).
    fn game_xforms(&self, state: &ResolvedState, id: Id) -> Option<(Xform, Xform, bool)> {
        let (visible, canvas) = self.chain_walk(state, id)?;
        let canvas_xf = geom::mul(&self.viewport.global_xform, &canvas.xform);
        let xf = self.compose_down::<false>(state, id, &canvas_xf);
        let it = &state.items[&id];
        let draw = if it.use_identity_transform && !self.sabotage.ignore_identity_transform {
            canvas_xf
        } else {
            xf
        };
        Some((xf, draw, visible))
    }

    /// The displayed base before extension overrides. Kept separate from public host queries.
    pub fn query_display_transform(&self, state: &ResolvedState, id: Id) -> Option<Xform> {
        let (_, canvas) = self.chain_walk(state, id)?;
        let base = geom::mul(&self.viewport.global_xform, &canvas.xform);
        let it = state.items.get(&id)?;
        Some(if it.use_identity_transform && !self.sabotage.ignore_identity_transform {
            base
        } else {
            self.compose_down::<true>(state, id, &base)
        })
    }

    /// The effective visibility of item `id` (the game's, no override): what
    /// [`Applier::query_item`] answers in `visible`, from the ancestor walk alone. None when the
    /// state holds no such item.
    pub fn item_visible(&self, state: &ResolvedState, id: Id) -> Option<bool> {
        state.items.get(&id)?;
        Some(self.chain_walk(state, id).is_some_and(|c| c.0))
    }

    /// A counter that moves whenever the applier's part of an item query may have changed: an
    /// item record created or freed, or an item re-lowered (its own rect). The resolved state's
    /// part moves [`crate::validate::Validator::items_epoch`].
    pub fn items_epoch(&self) -> u64 {
        self.items_epoch
    }

    /// The item's parent as reported by [`Applier::query_item`], from a single lookup.
    /// `None` means the item is absent, and `Some(None)` means it has no item parent.
    pub fn query_parent(&self, state: &ResolvedState, id: Id) -> Option<Option<Id>> {
        state.items.get(&id).map(item_parent)
    }

    /// Replace `out` with the parent edges reached from `ids`, in first-visit order.
    /// Include unknown ids with no parent. As in the browser receiver, cap each walk
    /// at 65,536 edges and stop earlier when it reaches a root or a visited id.
    pub fn query_ancestry(
        &self,
        state: &ResolvedState,
        ids: &[Id],
        out: &mut Vec<(Id, Option<Id>)>,
    ) {
        const WALK_LIMIT: usize = 1 << 16;
        let mut seen = self.ancestry_seen.lock().unwrap();
        seen.clear();
        out.clear();
        for &id in ids {
            let mut cur = id;
            for _ in 0..WALK_LIMIT {
                if !seen.insert(cur) {
                    break;
                }
                let parent = self.query_parent(state, cur).flatten();
                out.push((cur, parent));
                let Some(parent) = parent else { break };
                cur = parent;
            }
        }
    }

    /// The game's facts of item `id` (none of the table's overrides), or None when the state
    /// holds no such item.
    pub fn query_item(&self, state: &ResolvedState, id: Id) -> Option<ItemFacts> {
        let parent = item_parent(state.items.get(&id)?);
        let chain = self.game_xforms(state, id);
        let rect = chain.and_then(|(_, draw, _)| self.own_rect(id, &draw));
        Some(ItemFacts {
            parent,
            visible: chain.is_some_and(|c| c.2),
            xform: chain.map(|c| c.1),
            rect,
        })
    }

    fn own_rect(&self, id: Id, draw: &Xform) -> Option<Rect> {
        let rec = self.items.get(&id)?;
        if rec.lowered.draws.is_empty() {
            return None;
        }
        Some(geom::xform_rect(draw, &rec.lowered.rect))
    }

    /// The global presentation-space AABB of the item's Control box, before any override.
    /// A custom rect can be present without its flag (as in `pick_rect`); drawing commands
    /// alone do not supply a Control box.
    pub fn query_control_rect(&self, state: &ResolvedState, id: Id) -> Option<Rect> {
        let it = state.items.get(&id)?;
        if !it.custom_rect && it.custom_rect_rect == [0.0; 4] {
            return None;
        }
        let (_, draw, _) = self.game_xforms(state, id)?;
        Some(geom::xform_rect(&draw, &it.custom_rect_rect))
    }

    /// The union of the game's own-command rects of `id` and its visible descendants.
    pub fn query_subtree_rect(&self, state: &ResolvedState, id: Id) -> Option<Rect> {
        let (final_xf, draw, _) = self.game_xforms(state, id)?;
        let mut out: Option<Rect> = None;
        let mut stack: Vec<(Id, Xform, Xform)> = vec![(id, final_xf, draw)];
        while let Some((cur, fx, dx)) = stack.pop() {
            if let Some(r) = self.own_rect(cur, &dx) {
                out = Some(out.map_or(r, |o| geom::merge(&o, &r)));
            }
            let Some(it) = state.items.get(&cur) else {
                continue;
            };
            for c in &it.children {
                let Some(ci) = state.items.get(c) else {
                    continue;
                };
                if !ci.visible {
                    continue;
                }
                let cf = geom::mul(&fx, &ci.xform);
                let cd = if ci.use_identity_transform && !self.sabotage.ignore_identity_transform {
                    let canvas = self.items.get(c).map(|r| r.canvas);
                    canvas
                        .and_then(|k| state.canvases.get(&k))
                        .map_or(self.viewport.global_xform, |cv| {
                            geom::mul(&self.viewport.global_xform, &cv.xform)
                        })
                } else {
                    cf
                };
                stack.push((*c, cf, cd));
            }
        }
        out
    }

    /// The children of `id` in the state's order.
    pub fn query_children(&self, state: &ResolvedState, id: Id) -> Vec<Id> {
        state
            .items
            .get(&id)
            .map(|it| it.children.clone())
            .unwrap_or_default()
    }

    // ------------------------------------------------------------------------- INP1: pointer

    /// HIT1: replace the client's mouse filters (Godot's `Control.mouse_filter`, as the client's
    /// extensions know them): `ids[k]` takes `filters[k]`, [`HIT_INPUT`] (STOP or PASS: the
    /// node takes pointer input) or [`HIT_IGNORE`] (an IGNORE Control, or a CanvasItem that is
    /// not a Control: Godot's GUI picking never stops at it). An item not listed has no filter
    /// and counts as drawn. Ids not in the state are kept and simply never hit; the client drops
    /// removed ids itself.
    pub fn set_hit_filters(&mut self, ids: &[u32], filters: &[u8]) -> Result<(), String> {
        check_hit_filters(ids, filters)?;
        self.hit_filters.clear();
        self.hit_filters.extend(ids.iter().copied().zip(filters.iter().copied()));
        Ok(())
    }

    /// INP1: the topmost drawn item under the presentation-space point `(x, y)`, in the last
    /// walk's draw order (the attach list, walked backwards). An entry counts when it emits, the
    /// point is inside its scissor, and inside its content rect under its *drawn* transform
    /// (overrides included; a rotated or sheared item is tested in its own space, not by its
    /// AABB). Nothing is computed per frame: this reads the records the walk and the rows-only
    /// path already keep. The mouse filters are not applied: see [`Applier::pick`].
    pub fn hit_test(&self, x: f32, y: f32) -> Option<Id> {
        self.visit_drawn(&mut PointPick {
            point: [x, y],
            hit: ControlFlow::Break,
        })
        .break_value()
    }

    pub(super) fn visit_drawn(&self, visitor: &mut impl PickVisitor) -> ControlFlow<Id> {
        for a in self.attach.iter().rev() {
            if !a.emit || a.parked {
                continue;
            }
            // The draw walk already applied clip outsets and intersected ancestor clips.
            if !visitor.scissor(a.scissor.map(|s| s.map(|v| v as f32))) {
                continue;
            }
            let Some(rec) = self.items.get(&a.item) else {
                continue;
            };
            if rec.lowered.draws.is_empty() || singular(&rec.draw_xform) {
                continue;
            }
            visitor.candidate(
                a.item,
                PickGeometry {
                    rect: rec.lowered.rect,
                    xform: rec.draw_xform,
                },
            )?;
        }
        ControlFlow::Continue(())
    }

    pub(super) fn effective_pick_order(&self) -> PickOrder {
        if self.hit_filters.is_empty() || self.ov_sabotage.pick_draw_order {
            PickOrder::Drawn
        } else {
            self.pick_order
        }
    }

    /// HIT1: the item the pointer is on, as Godot's GUI picking would choose it as far as the
    /// stream can tell (it sees drawn items, not the rect of a Control that draws nothing). With
    /// no mouse filters it is [`Applier::hit_test`]. The drawn items under the point are read
    /// topmost first:
    /// - one with no filter, or [`HIT_INPUT`], is the answer;
    /// - one with [`HIT_IGNORE`] never is. It stands for its nearest [`HIT_INPUT`] ancestor `P`
    ///   (a button's decoration stands for the button): the reading goes on below it, but only
    ///   inside `P`'s subtree, as Godot tries `P`'s other descendants before `P` itself. A drawn
    ///   item outside that subtree makes `P` the answer; an IGNORE item inside it with a nearer
    ///   input ancestor narrows `P` to that one. An IGNORE item with no input ancestor (a
    ///   transparent overlay) just lets the point through.
    /// So a full-screen IGNORE overlay hides nothing, an IGNORE button face reaches its button
    /// (which may draw nothing itself), and a Node2D drawn over the UI hides nothing either.
    ///
    /// ID2: under [`PickOrder::Tree`] (and with filters set) the answer is
    /// [`Applier::pick_tree`]'s instead: Godot's own order, which also finds a Control that draws
    /// nothing.
    pub fn pick(&self, state: &ResolvedState, x: f32, y: f32) -> Option<Id> {
        if self.hit_filters.is_empty() {
            return self.hit_test(x, y);
        }
        if self.effective_pick_order() == PickOrder::Tree {
            return self.pick_tree(state, x, y);
        }
        let mut proxy: Option<Id> = None;
        self.visit_drawn(&mut PointPick {
            point: [x, y],
            hit: |id| {
                if let Some(p) = proxy {
                    if !under(state, id, p) {
                        return ControlFlow::Break(p);
                    }
                }
                if self.hit_filters.get(&id) != Some(&HIT_IGNORE) {
                    return ControlFlow::Break(id);
                }
                if let Some(anc) = self.input_ancestor(state, id) {
                    proxy = match proxy {
                        Some(p) if anc == p || !under(state, anc, p) => Some(p),
                        _ => Some(anc),
                    };
                }
                ControlFlow::Continue(())
            },
        })
        .break_value()
        .or(proxy)
    }

    /// ID2: the order [`Applier::pick`] reads from now on (kept across a coding resync).
    pub fn set_pick_order(&mut self, order: PickOrder) {
        self.pick_order = order;
    }

    pub fn pick_order(&self) -> PickOrder {
        self.pick_order
    }

    /// the item Godot 4.5.1's GUI
    /// picking chooses at the presentation-space point `(x, y)` (`Viewport::gui_find_control`,
    /// viewport.cpp:1793-1865), read from the client's own item tree:
    /// - attached canvases from the top of the stacking down (`(layer, sublayer)`, Godot's
    ///   `CComparator` by canvas layer), a canvas's root items by `draw_index` descending (root
    ///   draw indices are raised in tree order);
    /// - each item depth first: a hidden item (`visible` false, or hidden by an override) or one
    ///   whose transform is singular prunes its subtree; its children go first, `draw_index`
    ///   descending (a child's `draw_index` is its `get_index()`), skipped when the item clips
    ///   and the point is outside its rect (`clip_contents`); then the item answers when its
    ///   filter is [`HIT_INPUT`] and its rect contains the point in its own space.
    ///
    /// The rect is the custom rect (a Control's `Rect2(0, size)`, sent at each of its draws
    /// whether it draws anything or not), or the drawn content rect for an item that never set
    /// one. `z_index`, `show_behind_parent`, modulate (alpha included), materials and visibility
    /// layers are ignored, as Godot's picking ignores them. Transforms are composed from the
    /// state with the overrides (`E · F`, as drawn), not read from the last walk, so an item the
    /// walk culled (alpha under 0.007, off screen) is still found. Items with no filter or
    /// [`HIT_IGNORE`] are passed through, never returned. O(visible items), nothing per frame.
    pub fn pick_tree(&self, state: &ResolvedState, x: f32, y: f32) -> Option<Id> {
        pick_tree(self, state, x, y)
    }

    /// The nearest proper ancestor of `id` with [`HIT_INPUT`], or None.
    fn input_ancestor(&self, state: &ResolvedState, id: Id) -> Option<Id> {
        let mut cur = parent_item(state, id);
        for _ in 0..state.items.len() {
            let c = cur?;
            if self.hit_filters.get(&c) == Some(&HIT_INPUT) {
                return Some(c);
            }
            cur = parent_item(state, c);
        }
        None
    }

    /// INP1: the game-space point for a drawn point. The hit item (see [`Applier::hit_test`])
    /// was drawn at `E · F`, with `F` the game's transform and `E` the composed override of the
    /// item and its ancestors (nearest first, the order `cull` composes); the point the game
    /// sees is `E⁻¹ · p`. Returns the hit item and that point, or `(None, p)` when no item is
    /// drawn there (nothing overrides bare clear colour), or `None` for a singular `E`.
    pub fn to_game(&self, state: &ResolvedState, x: f32, y: f32) -> Option<(Option<Id>, [f32; 2])> {
        map_pick_to_game(self, state, self.pick(state, x, y), x, y)
    }
}

/// Geometry and client state needed for GUI tree picking, independent of draw-list lowering.
/// Native receivers can supply host transforms and no drawn-rect fallback or overrides.
pub trait PickSource {
    fn hit_filter(&self, id: Id) -> Option<u8>;
    fn display_local_xform(&self, id: Id, item: &crate::state::Item) -> Xform;
    fn override_of(&self, id: Id) -> Option<Override>;
    fn drawn_rect(&self, id: Id) -> Option<Rect>;
    fn viewport_xform(&self) -> Xform;
    fn has_overrides(&self) -> bool;
    fn pick_no_clip(&self) -> bool {
        false
    }
    fn pick_no_rect(&self) -> bool {
        false
    }
    fn inverse_skip(&self) -> bool {
        false
    }
}

impl PickSource for Applier {
    fn hit_filter(&self, id: Id) -> Option<u8> {
        self.hit_filters.get(&id).copied()
    }
    fn display_local_xform(&self, id: Id, item: &crate::state::Item) -> Xform {
        self.display_local(id, item).xform
    }
    fn override_of(&self, id: Id) -> Option<Override> {
        self.overrides.get(&id).copied()
    }
    fn drawn_rect(&self, id: Id) -> Option<Rect> {
        let rec = self.items.get(&id)?;
        (!rec.lowered.draws.is_empty()).then_some(rec.lowered.rect)
    }
    fn viewport_xform(&self) -> Xform {
        self.viewport.global_xform
    }
    fn has_overrides(&self) -> bool {
        !self.overrides.is_empty()
    }
    fn pick_no_clip(&self) -> bool {
        self.ov_sabotage.pick_no_clip
    }
    fn pick_no_rect(&self) -> bool {
        self.ov_sabotage.pick_no_rect
    }
    fn inverse_skip(&self) -> bool {
        self.ov_sabotage.inverse_skip
    }
}

/// Godot GUI tree order, with custom rectangles and source-specific display transforms.
pub fn pick_tree(source: &impl PickSource, state: &ResolvedState, x: f32, y: f32) -> Option<Id> {
    visit_tree(
        source,
        state,
        &mut PointPick {
            point: [x, y],
            hit: ControlFlow::Break,
        },
    )
    .break_value()
}

pub(super) fn visit_tree(
    source: &impl PickSource,
    state: &ResolvedState,
    visitor: &mut impl PickVisitor,
) -> ControlFlow<Id> {
    let mut canvases: Vec<&crate::state::Canvas> =
        state.canvases.values().filter(|c| c.attached).collect();
    insertion_sort_by_key(&mut canvases, |c| (c.layer, c.sublayer, c.id));
    let ov = source.has_overrides();
    let mut stack: Vec<PickVisit> = Vec::new();
    for cv in canvases.iter().rev() {
        let canvas_xf = geom::mul(&source.viewport_xform(), &cv.xform);
        stack.clear();
        push_siblings(state, &cv.items, canvas_xf, &mut stack);
        while let Some(v) = stack.pop() {
            match v {
                PickVisit::Enter(id, parent_xf) => {
                    let Some(it) = state.items.get(&id) else {
                        continue;
                    };
                    if !it.visible {
                        continue;
                    }
                    let mut final_xf = geom::mul(&parent_xf, &source.display_local_xform(id, it));
                    if ov {
                        if let Some(o) = source.override_of(id) {
                            if !o.visible {
                                continue;
                            }
                            final_xf = geom::mul(&o.xform, &final_xf);
                        }
                    }
                    if singular(&final_xf) {
                        continue;
                    }
                    // UIT: the item itself is drawn (and tested) in its canvas's space; its
                    // children keep the composed transform.
                    let own_xf = if it.use_identity_transform {
                        canvas_xf
                    } else {
                        final_xf
                    };
                    stack.push(PickVisit::Leave(id, own_xf));
                    if it.clip && !source.pick_no_clip() {
                        let Some(rect) = pick_rect(source, id, it) else {
                            continue;
                        };
                        let clip = match source.override_of(id) {
                            Some(o) if o.clip_outset != [0.0; 4] => PickGeometry {
                                rect: o.outset_clip(geom::xform_rect(&own_xf, &rect)),
                                xform: geom::IDENTITY,
                            },
                            _ => PickGeometry {
                                rect,
                                xform: own_xf,
                            },
                        };
                        if !visitor.clip(clip) {
                            continue;
                        }
                        stack.push(PickVisit::EndClip);
                    }
                    push_siblings(state, &it.children, final_xf, &mut stack);
                }
                PickVisit::Leave(id, own_xf) => {
                    if source.hit_filter(id) != Some(HIT_INPUT) {
                        continue;
                    }
                    let Some(it) = state.items.get(&id) else {
                        continue;
                    };
                    if let Some(rect) = pick_rect(source, id, it) {
                        visitor.candidate(
                            id,
                            PickGeometry {
                                rect,
                                xform: own_xf,
                            },
                        )?;
                    }
                }
                PickVisit::EndClip => visitor.end_clip(),
            }
        }
    }
    ControlFlow::Continue(())
}

/// ID2 (ID-D2): the rect a tree pick tests, in the item's own space: its custom rect, or the
/// drawn content rect when it never set one (no flag and an all-zero rect: a Control sends
/// one at every draw, so only a non-Control stated as input lands here).
fn pick_rect(source: &impl PickSource, id: Id, it: &crate::state::Item) -> Option<Rect> {
    if !source.pick_no_rect() && (it.custom_rect || it.custom_rect_rect != [0.0; 4]) {
        return Some(it.custom_rect_rect);
    }
    source.drawn_rect(id)
}

/// Map a picked presentation point through the inverse of its effective override.
pub fn map_pick_to_game(
    source: &impl PickSource,
    state: &ResolvedState,
    hit: Option<Id>,
    x: f32,
    y: f32,
) -> Option<(Option<Id>, [f32; 2])> {
    let p = [x, y];
    let Some(hit) = hit else {
        return Some((None, p));
    };
    Some((Some(hit), override_inverse(source, state, hit).map(p)?))
}

/// There are three answers: no transform is needed, a transform can be applied, or the
/// hit's override is singular and there is no corresponding game point.
#[derive(Clone, Copy)]
pub(super) enum OverrideInverse {
    None,
    Affine(Xform),
    Singular,
}

impl OverrideInverse {
    pub(super) fn map(self, point: [f32; 2]) -> Option<[f32; 2]> {
        match self {
            Self::None => Some(point),
            Self::Affine(inv) => Some(geom::xform_point(&inv, point)),
            Self::Singular => None,
        }
    }
}

pub(super) fn override_inverse(
    source: &impl PickSource,
    state: &ResolvedState,
    hit: Id,
) -> OverrideInverse {
    if !source.has_overrides() || source.inverse_skip() {
        return OverrideInverse::None;
    }
    // An item drawn under `use_identity_transform` ignores its ancestors' transforms, and so
    // their overrides.
    if state
        .items
        .get(&hit)
        .is_some_and(|it| it.use_identity_transform)
    {
        return OverrideInverse::None;
    }
    let mut e = geom::IDENTITY;
    let mut cur = Some(hit);
    let mut guard = state.items.len() + 1;
    while let Some(id) = cur {
        if let Some(o) = source.override_of(id) {
            e = geom::mul(&e, &o.xform);
        }
        cur = state
            .items
            .get(&id)
            .and_then(|it| it.parent)
            .filter(|p| p.kind == ParentKind::Item)
            .map(|p| p.id);
        guard -= 1;
        if guard == 0 {
            break;
        }
    }
    if singular(&e) {
        return OverrideInverse::Singular;
    }
    OverrideInverse::Affine(geom::affine_inverse(&e))
}

//! render-stream/16 viewport surfaces on the receiver (viewport-surfaces-design.md Q5a-c,
//! D10-D12): each non-root viewport the root's frame reaches is drawn by its own [`Applier`] into
//! its own list ([`gsw_canvas_draw_list::Target::surface`] = the viewport id), which an executor
//! renders into an offscreen target before the root's list; the root's draws (and other surfaces')
//! sample it through the [`gsw_canvas_draw_list::TextureOp::Surface`] alias its `viewport`
//! texture became.
//!
//! - **Rows per pass.** A surface applier holds only the items its `canvases` rows reach within
//!   its cull mask (a canvas shared with the root, or with another surface, has those items once
//!   per pass), walks those rows with the viewport's transforms, cull mask and default filter and
//!   repeat, and so
//!   gets its own walk, assembly and cover walk (a transparent target: the cover walk's
//!   alpha-one rule).
//! - **Closure.** Per apply, the surfaces reachable from the root's final draws (after the cover
//!   walk) through `viewport` textures, recursively through the surfaces rendered this frame. A
//!   surface never in the closure is never built, rendered or allocated.
//! - **Due rule** (Q5a, Godot's `renderer_viewport.cpp:740-830` on the receiver's frames):
//!   `always` and `when_visible` when in the closure; `once` (and a `disabled` viewport whose
//!   `once_seq` advanced: the host's dummy renderer never flips once to disabled, so a game that
//!   set `disabled` again before the snapshot drew is indistinguishable from one that did not)
//!   when `once_seq` advanced; `when_parent_visible` when its parent renders this frame. Not
//!   active, or 1 px or less on a side: not rendered.
//!   A clear-on-render picture missing a payload or program, directly or through a
//!   sampled picture, is due again when that input arrives or an incomplete picture
//!   switches canvas rows to retained inputs. It draws from current state.
//!   Visible items can name inputs even if clipped or off screen. On a host that does
//!   not keep the last drawing's inputs, such a redraw shows the state at arrival,
//!   just as a rebuild does. An accumulating picture cannot be replayed in place.
//! - **Order** (D11): Godot's `_sort_active_viewports` over the active viewports in activation
//!   order (`active_seq`), children first, siblings in activation order; the root last. A surface
//!   sampling one later in the order samples its previous contents, as in Godot; one sampling
//!   itself samples transparent. Both are typed `viewport-feedback`. Neither loops: the closure is
//!   a visited set and the order a sort. A once picture repaired before a picture it samples
//!   in the same frame keeps that source's pre-repair contents until it draws again.
//! - **Skip.** A due surface whose clear mode is `always` (idempotent) is not re-rendered when its
//!   list, size, sampled textures and surfaces, and (for programs reading `TIME`) shader time are
//!   unchanged since its last render. Clear `never` / `next_frame` surfaces render every due frame
//!   and are approximate (Godot accumulates per host frame, a receiver per received frame): typed
//!   `viewport-accumulation`.
//! - **Lifetime.** A target is allocated by its first render, re-allocated by a size change
//!   (contents lost, as Godot's), and freed when its viewport is freed or deactivated, or grows
//!   past the executor's largest texture side (typed `viewport-too-large`; it then samples
//!   transparent, as one never rendered does).
//! - **`viewports: false`** (the core option, D3): the table is applied but no surface is built;
//!   every `viewport` texture samples transparent; `skipped_off` counts what would have run.
//!
//! Static subtree passes share the executor queue, but run only on bake frames, independently
//! of viewport closure, due rules and the presence of wire viewports.

use super::geom::{self, Xform};
use super::payloads::PayloadStore;
use super::{Applier, ApplyShortcut, IdMap, Viewport};
use crate::state::{
    Filter, HeldDelta, Id, ParentKind, Repeat, ResolvedState, TxDelta, ViewportClear,
    ViewportSurface, ViewportUpdate,
};
use gsw_canvas_draw_list::{DrawList, Format, Sampler, Target, DRAW_UNTEXTURED};
use std::collections::{BTreeMap, BTreeSet, HashSet, VecDeque};
use std::hash::BuildHasherDefault;

pub(crate) type IdSet = HashSet<Id, BuildHasherDefault<crate::validate::IdHasher>>;

/// One `canvases` row of a viewport entry, as a surface applier walks it.
#[derive(Clone, Debug, PartialEq)]
pub(crate) struct SurfaceRow {
    pub canvas: Id,
    pub layer: i64,
    pub sublayer: i64,
    /// The canvas's transform on this viewport (before the viewport's global canvas transform).
    pub xform: Xform,
}

/// The items a viewport's canvases reach within its cull mask, with the tree they were reached
/// through, so that a message that only moves items costs no walk of the whole tree.
#[derive(Debug, Default)]
pub(crate) struct Reach {
    /// Each reached item's children, as of the last update (a masked child is not a key).
    pub(super) children: IdMap<Box<[Id]>>,
    /// The items that only the cull mask keeps out: a later layer can let them in, which no
    /// list of children tells.
    pub(super) masked: IdSet,
    /// The items at the top of the rows' canvases.
    roots: Vec<Id>,
    mask: u32,
}

impl Reach {
    pub fn contains(&self, id: Id) -> bool {
        self.children.contains_key(&id)
    }

    /// Reach `id` and what is under it. Godot's `_cull_canvas_item` returns at a masked item: a
    /// viewport draws neither an item whose layer shares no bit with its cull mask nor anything
    /// under it. The walk skips them too, so a record for one would only cost work.
    fn enter(&mut self, state: &ResolvedState, id: Id, added: &mut Vec<Id>) {
        let mut stack = vec![id];
        while let Some(id) = stack.pop() {
            let item = state.items.get(&id);
            if self.contains(id) {
                continue;
            }
            if item.is_some_and(|it| it.visibility_layer & self.mask == 0) {
                self.masked.insert(id);
                continue;
            }
            self.masked.remove(&id);
            let children = item.map_or(&[][..], |it| &it.children);
            stack.extend_from_slice(children);
            self.children.insert(id, children.into());
            added.push(id);
        }
    }

    /// Follow `state`, whose items differ from the last update's only in `upserted` and removed
    /// ones. Returns the items newly reached and those no longer reached.
    pub(super) fn update(
        &mut self,
        state: &ResolvedState,
        rows: &[SurfaceRow],
        mask: u32,
        upserted: &[Id],
    ) -> (Vec<Id>, Vec<Id>) {
        // Leaves first, then arrivals: an item that changes its parent does both.
        let mut leave: Vec<Id> = Vec::new();
        let mut arrive: Vec<(Option<Id>, Id)> = Vec::new();
        let roots: Vec<Id> = rows
            .iter()
            .filter_map(|r| state.canvases.get(&r.canvas))
            .flat_map(|c| c.items.iter().copied())
            .collect();
        if mask != self.mask {
            self.mask = mask;
            leave.append(&mut self.roots);
            arrive.extend(roots.iter().map(|&id| (None, id)));
        } else if roots != self.roots {
            difference(&self.roots, &roots, |id| leave.push(id));
            difference(&roots, &self.roots, |id| arrive.push((None, id)));
        }
        self.roots = roots;
        // Items to look at again once the lists are followed: masked ones, and those that left.
        let mut again: Vec<Id> = Vec::new();
        for &id in upserted {
            // Most items of a message can be another viewport's: this comes first.
            let Some(old) = self.children.get_mut(&id) else {
                if !self.masked.is_empty() && self.masked.contains(&id) {
                    again.push(id);
                }
                continue;
            };
            let Some(item) = state.items.get(&id) else {
                continue;
            };
            if item.visibility_layer & mask == 0 {
                leave.push(id);
            } else if **old != *item.children {
                difference(old, &item.children, |c| leave.push(c));
                difference(&item.children, old, |c| arrive.push((Some(id), c)));
                *old = item.children.as_slice().into();
            }
        }
        let mut left: Vec<Id> = Vec::new();
        while let Some(id) = leave.pop() {
            self.masked.remove(&id);
            if let Some(children) = self.children.remove(&id) {
                left.push(id);
                leave.extend_from_slice(&children);
            }
        }
        let mut added: Vec<Id> = Vec::new();
        for (parent, id) in arrive {
            // A parent that is not reached now either stays out or brings its children itself.
            if parent.is_none_or(|p| self.contains(p)) {
                self.enter(state, id, &mut added);
            }
        }
        again.extend_from_slice(&left);
        for id in again {
            let parent = state.items.get(&id).and_then(|it| it.parent);
            if parent.is_some_and(|p| match p.kind {
                ParentKind::Item => self.contains(p.id),
                ParentKind::Canvas => rows.iter().any(|r| r.canvas == p.id),
            }) {
                self.enter(state, id, &mut added);
            }
        }
        if !left.is_empty() && !added.is_empty() {
            let was: IdSet = left.iter().copied().collect();
            added.retain(|id| !was.contains(id));
            left.retain(|&id| !self.contains(id));
        }
        (added, left)
    }
}

/// Calls `f` with each id of `a` that `b` lacks.
fn difference(a: &[Id], b: &[Id], f: impl FnMut(Id)) {
    let b: IdSet = b.iter().copied().collect();
    a.iter().copied().filter(|id| !b.contains(id)).for_each(f);
}

/// What makes an [`Applier`] a surface applier: the viewport it draws and the rows it walks.
#[derive(Debug)]
pub(crate) struct SurfaceView {
    /// The viewport id (its list's `Target::surface`).
    #[allow(dead_code)]
    pub id: Id,
    pub rows: Vec<SurfaceRow>,
    pub filter: Filter,
    pub repeat: Repeat,
    /// The items `rows`' canvases reach, as of the last apply.
    pub member: Reach,
    /// The rows (or anything else the walk reads of the entry) changed since the last apply:
    /// re-compute the membership and walk.
    pub dirty: bool,
}

/// Per-apply surface counters (one frame), and the totals since the session began.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct SurfaceStats {
    /// Surfaces with an applier.
    pub live: u32,
    /// Surfaces in this frame's closure.
    pub reached: u32,
    /// Surfaces due this frame (rendered, or skipped as unchanged).
    pub due: u32,
    /// Surfaces rendered (executed) this frame.
    pub rendered: u32,
    /// Due surfaces not re-rendered because nothing they draw changed.
    pub unchanged: u32,
    /// `surfacesSkipped`: surfaces the closure reached that the `viewports: false` option did not
    /// build.
    pub skipped_off: u32,
    /// Targets the executor holds after this frame, and their pixels.
    pub allocated: u32,
    pub allocated_pixels: u64,
    /// Targets freed this frame.
    pub freed: u32,
}

/// One surface's pass state.
struct Pass {
    applier: Box<Applier>,
    /// What the transactions since the applier last applied changed (it applies only when due).
    pending: Option<HeldDelta>,
    /// The `once_seq` / `clear_seq` last honoured.
    once_seq: i64,
    clear_seq: i64,
    /// The size of the target the executor holds for it (None: none).
    allocated: Option<[u32; 2]>,
    /// The target holds a render since it was allocated.
    rendered: bool,
    /// The list's shader time at its last render (bits).
    time: u32,
    /// Something it samples (a surface, an image) changed since its last render: the skip rule
    /// may not keep it. Persists across frames it is not reached or not due.
    stale: bool,
    /// Its renders add to the earlier ones (a clear mode other than `Always`).
    accumulates: bool,
    late: super::late_inputs::LateInputs,
    once_lighting: super::lit_programs::OnceLighting,
}

/// Surface identity is independent of the wire viewport id namespace.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum PassKey {
    Viewport(Id),
    Static(Id),
}

/// The root applier's surface passes ([`Applier::surfaces`]).
#[derive(Default)]
pub struct SurfaceSet {
    passes: BTreeMap<Id, Pass>,
    /// Cache the host's pending-variant flag across pictures with unchanged textures.
    pending_variants: Option<bool>,
    /// The surface passes to execute at the next draw, in order: (viewport id, clear first).
    /// Several applies before one draw accumulate here (a pass ordered by an earlier apply is
    /// carried until `consumed`, its clear ORed with later ones).
    order: Vec<(PassKey, bool)>,
    static_passes: BTreeMap<Id, (DrawList, super::cover::CoverState)>,
    /// Bake order survives consumption: an enclosing bake can sample earlier static aliases.
    static_order: Vec<Id>,
    /// Godot's order over every active viewport at the last apply (a restored context re-renders
    /// the live surfaces in it).
    last_order: Vec<Id>,
    /// Surfaces whose target the executor frees this frame.
    freed: Vec<u32>,
    pub stats: SurfaceStats,
}

fn too_large([w, h]: [u32; 2], limit: u32) -> bool {
    limit != 0 && (w > limit || h > limit)
}

impl SurfaceSet {
    #[cfg(test)]
    pub(super) fn once_state(&self, id: Id) -> (i64, Option<Vec<Id>>) {
        let pass = &self.passes[&id];
        (
            pass.once_seq,
            pass.pending.as_ref().map(HeldDelta::items_upserted),
        )
    }

    /// Cached targets clone the root's clear/blend contract. A receiver may temporarily
    /// override those fields for execution, restoring them before the next apply.
    pub fn static_targets_mut(&mut self) -> impl Iterator<Item = &mut Target> + '_ {
        self.static_passes.values_mut().map(|(list, _)| &mut list.target)
    }

    /// This frame's passes, in execution order, with whether each clears first.
    pub fn passes(&self) -> impl Iterator<Item = (&DrawList, bool)> + '_ {
        self.order.iter().filter_map(|(key, clear)| {
            match key {
                PassKey::Viewport(id) => self.passes.get(id).map(|p| &p.applier.list),
                PassKey::Static(id) => self.static_passes.get(id).map(|(list, _)| list),
            }
            .map(|list| (list, *clear))
        })
    }

    /// `canvas2d`: the lower levels of `textures` were queued after the apply that ordered this
    /// draw's passes. Every surface that samples them there renders with this draw, from the list
    /// it holds, as does every surface that samples such a surface; an accumulating one waits
    /// until it is next due, or it would draw over itself, and so does a stale one, or it would
    /// show what changed before it is due. `aliases` are the root's.
    pub(super) fn render_again(&mut self, textures: &IdSet, aliases: &IdMap<Id>) {
        fn minified(list: &DrawList, textures: &IdSet) -> bool {
            list.draws.iter().any(|d| {
                d.sampler & Sampler::MIPMAP != 0
                    && d.flags & DRAW_UNTEXTURED == 0
                    && textures.contains(&(d.texture as Id))
            }) || list.bindings.iter().flat_map(|b| &b.samplers).any(|s| {
                s.sampler & Sampler::MIPMAP != 0 && textures.contains(&(s.texture as Id))
            })
        }
        // The order the apply writes: the viewports in Godot's order, then the static bakes. A
        // restored context also orders the live viewports Godot's order does not place, between
        // the two.
        let unplaced = self.order.iter().filter_map(|&(key, _)| match key {
            PassKey::Viewport(id) if !self.last_order.contains(&id) => Some(key),
            _ => None,
        });
        let keys: Vec<PassKey> = (self.last_order.iter().map(|&id| PassKey::Viewport(id)))
            .chain(unplaced)
            .chain(self.static_order.iter().map(|&id| PassKey::Static(id)))
            .collect();
        let mut ordered: BTreeMap<PassKey, bool> = self.order.iter().copied().collect();
        let (mut done, mut changed) = (BTreeSet::new(), IdSet::default());
        let mut scratch = Vec::new();
        // A surface may sample one that comes later in the order: repeat until none is added.
        let mut more = true;
        while more {
            more = false;
            for &key in &keys {
                let (list, aliases, surface) = match key {
                    PassKey::Viewport(id) => match self.passes.get(&id) {
                        Some(p) if p.rendered && p.allocated.is_some() => {
                            (&p.applier.list, &p.applier.surface_aliases, id)
                        }
                        _ => continue,
                    },
                    PassKey::Static(id) => match self.static_passes.get(&id) {
                        Some((list, _)) => (list, aliases, list.target.surface as Id),
                        None => continue,
                    },
                };
                if done.contains(&key) {
                    continue;
                }
                sampled(list, aliases, &mut scratch);
                if !minified(list, textures) && !scratch.iter().any(|s| changed.contains(s)) {
                    continue;
                }
                done.insert(key);
                if let (PassKey::Viewport(id), false) = (key, ordered.contains_key(&key)) {
                    let pass = self.passes.get_mut(&id).unwrap();
                    if pass.accumulates || pass.stale {
                        pass.stale = true;
                        continue;
                    }
                }
                ordered.entry(key).or_insert(true);
                changed.insert(surface);
                more = true;
            }
        }
        let order: Vec<(PassKey, bool)> = keys
            .iter()
            .filter_map(|key| ordered.get(key).map(|&clear| (*key, clear)))
            .collect();
        debug_assert!(
            {
                let mut new = order.iter();
                self.order.iter().all(|old| new.any(|entry| entry == old))
            },
            "the surfaces already ordered all stay, in their order"
        );
        self.order = order;
        // As after an apply: a surface that reads one drawn after it, or one drawn while it is
        // not, holds the older picture and renders again when next due.
        let position: BTreeMap<Id, usize> = self
            .order
            .iter()
            .enumerate()
            .filter_map(|(k, (key, _))| match key {
                PassKey::Viewport(id) => Some((*id, k)),
                _ => None,
            })
            .collect();
        for (id, p) in self.passes.iter_mut() {
            sampled(&p.applier.list, &p.applier.surface_aliases, &mut scratch);
            let mine = position.get(id);
            if scratch
                .iter()
                .any(|s| position.get(s).is_some_and(|k| mine.is_none_or(|m| k > m)))
            {
                p.stale = true;
            }
        }
    }

    /// Move the lower levels the passes' draws want to the root, which owns their textures.
    pub(super) fn drain_level_wants(&mut self, into: &mut super::IntegerIdSet) {
        for pass in self.passes.values_mut() {
            into.extend(pass.applier.levels.wanted.drain());
        }
    }

    /// All surface-pass residents, including passes not scheduled for this draw.
    pub fn resident_texture_hashes(&self) -> impl Iterator<Item = crate::state::Hash> + '_ {
        self.passes.values().flat_map(|pass| pass.applier.resident_texture_hashes())
    }

    /// The surfaces whose GL objects the executor frees this frame.
    pub fn freed(&self) -> &[u32] {
        &self.freed
    }

    /// The merged draw calls an executor issues for this frame's surface passes.
    pub fn expected_calls(&self) -> u32 {
        self.passes()
            .map(|(list, _)| list.merged_draw_count() as u32)
            .sum()
    }

    /// The surface lists this frame executed were consumed (dirty ranges and texture operations
    /// forgotten); the frees reached the executor.
    pub fn consumed(&mut self) {
        for (key, _) in &self.order {
            match key {
                PassKey::Viewport(id) => {
                    if let Some(p) = self.passes.get_mut(id) {
                        p.applier.list.consumed();
                        p.applier.uploaded_hashes.clear();
                    }
                }
                PassKey::Static(id) => {
                    if let Some((list, _)) = self.static_passes.get_mut(id) {
                        list.consumed();
                    }
                }
            }
        }
        self.order.clear();
        self.freed.clear();
    }

    /// A restored context: every surface's objects are gone. Their lists go again with
    /// `dirty.all`, and nothing is allocated or rendered until it renders again.
    /// Every surface that held a render is rendered again by the redraw, cleared, in the last
    /// Godot order (a static scene's surfaces and a `once` snapshot, from its current list, come
    /// back without a new transaction).
    pub fn context_restored(&mut self) {
        self.restore_with_limit(None);
    }

    pub(super) fn restore_with_limit(&mut self, mut root: Option<&mut Applier>) -> u64 {
        let limit = root.as_ref().map_or(0, |a| a.max_texture_side);
        let mut refused = 0;
        let mut live: Vec<Id> = Vec::new();
        for (id, p) in self.passes.iter_mut() {
            p.applier.list.dirty.all = true;
            p.applier.list.dirty.draws = true;
            p.stale = false;
            // The old target is already gone. As on first allocation, its alias samples
            // transparent and no pass (including its back buffer) reaches the executor.
            if p.allocated.is_some_and(|size| too_large(size, limit)) {
                p.allocated = None;
                refused += 1;
            }
            if p.allocated.is_some() {
                // A once snapshot can predate the current state. Revisit its retained
                // draw table without advancing its sequence or applying a pending delta.
                let child = &mut p.applier;
                if super::restore::smaller(limit, child.max_texture_side) {
                    child.max_texture_side = limit;
                    child.opacity_changed();
                    child.request_cover(false);
                }
                p.rendered = true;
                live.push(*id);
            } else {
                p.rendered = false;
            }
        }
        let mut order: Vec<(Id, bool)> = self
            .last_order
            .iter()
            .filter(|id| live.contains(id))
            .map(|id| (*id, true))
            .collect();
        // Live passes the last order does not name (none, normally) go last.
        for id in live {
            if !order.iter().any(|(o, _)| *o == id) {
                order.push((id, true));
            }
        }
        // A live pass sampling one later in the restore order holds a transparent copy of it
        // after this redraw (Godot's holds its previous contents): it renders again when next due.
        let position: BTreeMap<Id, usize> =
            order.iter().enumerate().map(|(k, (id, _))| (*id, k)).collect();
        let mut scratch = Vec::new();
        for (id, p) in self.passes.iter_mut() {
            let Some(&m) = position.get(id) else {
                continue;
            };
            sampled(&p.applier.list, &p.applier.surface_aliases, &mut scratch);
            if scratch.iter().any(|s| position.get(s).is_some_and(|k| *k > m)) {
                p.stale = true;
            }
        }
        self.order = order
            .into_iter()
            .map(|(id, clear)| (PassKey::Viewport(id), clear))
            .collect();
        for &id in &self.static_order {
            if let Some(pass) = self.static_passes.get_mut(&id) {
                if let Some(a) = root.as_deref_mut() {
                    let size = [a.list.target.width, a.list.target.height];
                    if super::restore::smaller(limit, pass.1.texture_limit)
                        || [pass.0.target.width, pass.0.target.height] != size
                    {
                        a.refresh_static_cover(pass, Some(size));
                    }
                }
                let list = &mut pass.0;
                list.dirty.all = true;
                list.dirty.draws = true;
                if !too_large([list.target.width, list.target.height], limit) {
                    self.order.push((PassKey::Static(id), true));
                }
            }
        }
        self.freed.clear();
        refused
    }

    pub(super) fn has_surface(&self, id: u32) -> bool {
        self.passes.contains_key(&id)
            || self
                .static_passes
                .values()
                .any(|(list, _)| list.target.surface == id)
            || self.freed.contains(&id)
    }

    pub(super) fn queue_static(&mut self, root: Id, list: (DrawList, super::cover::CoverState)) {
        self.static_passes.insert(root, list);
        self.static_order.retain(|id| *id != root);
        self.static_order.push(root);
        self.order.retain(|(key, _)| *key != PassKey::Static(root));
        self.order.push((PassKey::Static(root), true));
    }

    pub(super) fn release_static(&mut self, root: Id) {
        self.static_order.retain(|id| *id != root);
        if let Some((list, _)) = self.static_passes.remove(&root) {
            self.freed.push(list.target.surface);
        }
        self.order.retain(|(key, _)| *key != PassKey::Static(root));
    }

    /// The surface's applier (diagnostics and tests).
    pub fn applier(&self, id: Id) -> Option<&Applier> {
        self.passes.get(&id).map(|p| &*p.applier)
    }

    #[cfg(test)]
    pub(super) fn applier_mut(&mut self, id: Id) -> Option<&mut Applier> {
        self.passes.get_mut(&id).map(|p| &mut *p.applier)
    }

    /// The viewports with a pass.
    pub fn ids(&self) -> Vec<Id> {
        self.passes.keys().copied().collect()
    }

    /// Free the surface's target and GL objects; the pass stays, so its next render starts from
    /// a full list (the executor's objects are new) and is never skipped.
    fn free(&mut self, id: Id) {
        if let Some(p) = self.passes.get_mut(&id) {
            if p.allocated.take().is_some() {
                self.freed.push(id as u32);
                self.stats.freed += 1;
            }
            p.rendered = false;
            p.late = Default::default();
            p.applier.list.dirty.all = true;
            p.applier.list.dirty.draws = true;
        }
        self.order.retain(|(o, _)| *o != PassKey::Viewport(id));
    }
}

/// Only actual lighting reads make a surface reachable. A candidate which
/// misses every draw must not make its source viewport execute.
fn light_textures(list: &DrawList) -> impl Iterator<Item = Id> + '_ {
    list.draw_lighting
        .iter()
        .enumerate()
        .filter_map(|(i, facts)| {
            let facts = (*facts)?;
            let draw = &list.draws[i];
            let vertex = *list.indices.get(draw.first_index as usize)?;
            let row = &list.item_lighting[list.vertices[vertex as usize].item as usize];
            Some(
                [facts.normal_map, facts.specular_map]
                    .into_iter()
                    .filter(|&id| id != 0)
                    .chain(row.lights.iter().map(|&k| list.lights[k as usize].texture)),
            )
        })
        .flatten()
}

/// The viewport ids `list`'s draws and bindings sample, through `aliases` (texture id to viewport
/// id), ascending and unique.
pub(crate) fn sampled(list: &DrawList, aliases: &IdMap<Id>, out: &mut Vec<Id>) {
    out.clear();
    if aliases.is_empty() {
        return;
    }
    for d in &list.draws {
        if d.flags & DRAW_UNTEXTURED == 0 && d.index_count > 0 {
            if let Some(v) = aliases.get(&(d.texture as Id)) {
                out.push(*v);
            }
        }
    }
    for b in &list.bindings {
        if b.program == 0 {
            continue;
        }
        for s in &b.samplers {
            if let Some(v) = aliases.get(&(s.texture as Id)) {
                out.push(*v);
            }
        }
    }
    out.extend(light_textures(list).filter_map(|id| aliases.get(&id).copied()));
    out.sort_unstable();
    out.dedup();
}

/// Godot's `RendererViewport::_sort_active_viewports` (renderer_viewport.cpp), statement for
/// statement, over `active`: the active non-root viewports in activation order with their wire
/// `parent` (`Some(0)` the root, `None` out of the tree). The root viewport is the first active
/// viewport (activated at startup) and parentless. Viewports without a parent are the walk's
/// starting nodes; each node's children are prepended, scanning from the last activated, so
/// children come before parents and siblings keep activation order. A viewport the walk never
/// reaches (an inactive parent, or a parent chain that does not end, which the validator refuses
/// as `viewport-parent-cycle`) is not drawn, as in Godot. The root (0) is not in the result.
pub(crate) fn godot_order(active: &[(Id, Option<Id>)]) -> Vec<Id> {
    // Godot's active_viewports: the root first, then the rest in activation order. The root's
    // own parent is `None`.
    let all: Vec<(Id, Option<Id>)> = std::iter::once((0, None))
        .chain(active.iter().copied())
        .collect();
    let mut result: VecDeque<Id> = VecDeque::new();
    let mut nodes: VecDeque<Id> = VecDeque::new();
    for (id, parent) in all.iter().rev() {
        if parent.is_some() {
            continue;
        }
        nodes.push_back(*id);
        result.push_front(*id);
    }
    while let Some(node) = nodes.pop_front() {
        for (id, parent) in all.iter().rev() {
            if *parent != Some(node) {
                continue;
            }
            if !nodes.contains(id) && !result.contains(id) {
                nodes.push_back(*id);
                result.push_front(*id);
            }
        }
    }
    result.into_iter().filter(|id| *id != 0).collect()
}

/// The surface applier's viewport for entry `e`: its size, its clear (transparent: (0,0,0,0);
/// else the session's clear colour, `root_clear`), its global canvas transform and cull mask, and
/// Godot's format for it (transparent RGBA8, else RGB10_A2; HDR is typed `viewport-hdr-2d` by the
/// host and drawn as RGBA8).
fn surface_viewport(e: &ViewportSurface, root_clear: [f32; 4]) -> Viewport {
    Viewport {
        width: e.size[0].max(1) as u32,
        height: e.size[1].max(1) as u32,
        clear: if e.transparent { [0.0; 4] } else { root_clear },
        global_xform: e.global_xform,
        cull_mask: e.canvas_cull_mask,
        format: if e.transparent {
            Format::Rgba8
        } else {
            Format::Rgb10A2
        },
    }
}

fn rows_of(e: &ViewportSurface) -> Vec<SurfaceRow> {
    if e.disable_2d {
        // Godot draws no canvas of a viewport with 2D disabled (it still clears).
        return Vec::new();
    }
    e.canvases
        .iter()
        .zip(&e.canvas_xforms)
        .map(|(c, xf)| SurfaceRow {
            canvas: c.canvas,
            layer: c.layer,
            sublayer: c.sublayer,
            xform: *xf,
        })
        .collect()
}

impl Applier {
    /// A surface applier for viewport `e` under root `root` (its options and programs).
    fn new_surface(root: &Applier, e: &ViewportSurface) -> Applier {
        let vp = surface_viewport(e, root.viewport.clear);
        let mut a = Applier::new(vp);
        a.list.target.opaque = !e.transparent;
        a.list.target.surface = e.id as u32;
        a.surface = Some(Box::new(SurfaceView {
            id: e.id,
            rows: rows_of(e),
            filter: e.default_texture_filter,
            repeat: e.default_texture_repeat,
            member: Reach::default(),
            dirty: true,
        }));
        a.inherit_options(root);
        // Image GPU objects belong to the root and are shared by every pass. A fresh
        // pass needs their residency even when the store has released the CPU pixels;
        // seeding only the root's residents cannot claim an image the GPU lacks.
        a.resident.extend(
            root.resident.iter()
                .filter(|(_, r)| r.kind == crate::state::TextureKind::Image)
                .map(|(&id, r)| (id, r.clone())),
        );
        a
    }

    /// Existing passes can lag the root while their viewport is not due. Image GPU
    /// objects are shared, so refresh their facts before lowering even if the CPU
    /// body has since been released. Drop images freed by the root as well.
    fn inherit_image_residency(&mut self, root: &Applier) {
        let mut changed = false;
        if self.loading_placeholder == super::LoadingPlaceholder::Preview {
            let hashes: std::collections::HashSet<_> = self.preview_gpu.iter()
                .filter(|(key, p)| root.preview_gpu.get(key).is_none_or(|r| r.id != p.id || !std::sync::Arc::ptr_eq(&r.preview, &p.preview)))
                .map(|(key, _)| key.0)
                .chain(root.preview_gpu.iter()
                    .filter(|(key, p)| self.preview_gpu.get(key).is_none_or(|r| r.id != p.id || !std::sync::Arc::ptr_eq(&r.preview, &p.preview)))
                    .map(|(key, _)| key.0)).collect();
            for (&id, r) in &root.resident {
                if r.hash.is_some_and(|h| hashes.contains(&h)) { self.restore_resized.push(id); }
            }
            // Pending images have no resident record; the dependency index still names them.
            if !hashes.is_empty() {
                self.restore_resized.extend(self.deps.tex.keys().copied());
                self.restore_resized.extend(self.binding_inputs.iter().flatten()
                    .flat_map(|(_, textures)| textures.iter().copied()));
            }
            changed |= !hashes.is_empty();
            self.preview_gpu.clone_from(&root.preview_gpu);
            for p in self.preview_gpu.values() {
                self.list.set_texture_size(p.id, p.logical_size[0], p.logical_size[1]);
            }
        }
        self.resident.retain(|&id, r| {
            if r.kind == crate::state::TextureKind::Image && !root.resident.contains_key(&id) {
                // The root already freed the shared GPU object. Invalidate this
                // pass's bindings without issuing a duplicate free.
                self.restore_resized.push(id);
                changed = true;
                false
            } else {
                true
            }
        });
        for (&id, r) in &root.resident {
            if r.kind != crate::state::TextureKind::Image
                || self.resident.get(&id).is_some_and(|old| {
                    old.kind == r.kind && old.hash == r.hash
                })
            {
                continue;
            }
            self.resident.insert(id, r.clone());
            if let Some(&[w, h]) = root.list.texture_sizes.get(&id) {
                self.list.set_texture_size(id, w, h);
            }
            // Feed the pass's dependency and binding refresh just as a changed
            // resident in sync_textures would, including same-size hash changes.
            self.restore_resized.push(id);
            changed = true;
        }
        // Passes share the root's image bindings, including the current payload it
        // keeps resident while an equal-version UASTC upgrade is deferred.
        self.kept.clone_from(&root.kept);
        if changed {
            self.opacity_changed();
        }
    }

    /// The options a surface applier takes from the root, and its programs.
    fn inherit_options(&mut self, root: &Applier) {
        // Surfaces use the root's evaluated local values; they own no playback clock.
        for id in self.tweens.display.keys().chain(root.tweens.display.keys()) {
            if self.tweens.display.get(id) != root.tweens.display.get(id)
                && self.is_member(*id) && !self.frozen.contains_key(id)
            {
                self.ov_changed.push(*id);
            }
        }
        self.tweens.display.clone_from(&root.tweens.display);
        self.tween_material_dirty.extend(
            self.tweens
                .materials
                .display
                .keys()
                .chain(root.tweens.materials.display.keys())
                .filter(|id| {
                    self.tweens.materials.display.get(id) != root.tweens.materials.display.get(id)
                })
                .copied(),
        );
        self.tween_material_dirty.sort_unstable();
        self.tween_material_dirty.dedup();
        self.tweens
            .materials
            .display
            .clone_from(&root.tweens.materials.display);
        self.sabotage = root.sabotage;
        self.mips = root.mips;
        self.lighting_enabled = root.lighting_enabled;
        self.pinned_shader_time = root.pinned_shader_time;
        self.policy = root.policy;
        self.delivery = root.delivery.clone();
        self.stream_version = root.stream_version;
        self.half_instances = root.half_instances;
        self.cover_walk = root.cover_walk;
        if self.opaque_shader_items != root.opaque_shader_items {
            self.set_opaque_shader_items(root.opaque_shader_items.clone());
        }
        self.loading_placeholder = root.loading_placeholder;
        if self.loading_placeholder == super::LoadingPlaceholder::Preview {
            self.loading_previews.clone_from(&root.loading_previews);
            self.loading_preview_revision = root.loading_preview_revision;
        }
        self.cover.groups_off = root.cover.groups_off;
        self.cover.group_merge_off = root.cover.group_merge_off;
        self.cover.group_sink_off = root.cover.group_sink_off;
        self.cover.group_merge_check = root.cover.group_merge_check;
        self.cover.groups.cells_off = root.cover.groups.cells_off;
        // Diagnostics (`rs-core-check walk-diff`): an oracle root's surfaces walk every apply too.
        self.always_walk = root.always_walk;
        self.max_texture_side = root.max_texture_side;
        if self.programs_epoch != root.programs_epoch {
            self.programs = root.programs.clone();
            if root.lighting_enabled {
                self.lit_registry = root.lit_registry.clone();
            }
            self.programs_epoch = root.programs_epoch;
            self.programs_dirty = true;
        }
        // J1: a program still linking omits its materials' draws in a surface as in the root
        // (`set_program` ends a link and moves the epoch, so the settle re-inherits both).
        if self.linking != root.linking {
            self.linking = root.linking.clone();
            self.programs_dirty = true;
        }
    }

    /// Bring a surface applier in line with entry `e`; a change of anything its walk reads
    /// re-walks at the next apply.
    fn configure_surface(&mut self, e: &ViewportSurface, root_clear: [f32; 4]) {
        let vp = surface_viewport(e, root_clear);
        let rows = rows_of(e);
        let Some(sv) = self.surface.as_mut() else {
            return;
        };
        let walk_changed = sv.rows != rows
            || sv.filter != e.default_texture_filter
            || sv.repeat != e.default_texture_repeat
            || self.viewport.width != vp.width
            || self.viewport.height != vp.height
            || self.viewport.cull_mask != vp.cull_mask
            || self.viewport.global_xform != vp.global_xform;
        if walk_changed {
            sv.rows = rows;
            sv.filter = e.default_texture_filter;
            sv.repeat = e.default_texture_repeat;
            sv.dirty = true;
        }
        self.viewport = vp;
        let t = &mut self.list.target;
        let before = *t;
        t.width = vp.width;
        t.height = vp.height;
        t.clear = vp.clear;
        t.format = vp.format;
        t.opaque = !e.transparent;
        if *t != before {
            // A new clear colour, format or blend contract redraws the pass.
            self.list.dirty.draws = true;
        }
    }

    /// render-stream/16: a surface applier's items for this apply (ascending): the upserted ones
    /// it holds or newly reaches, and the ones it held and no longer reaches. The membership is
    /// updated only when something it depends on changed (items, canvases, rows); `first`: every
    /// member is upserted.
    pub(super) fn surface_membership(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
    ) -> (Vec<Id>, Vec<Id>) {
        let first = self.first;
        let Some(sv) = self.surface.as_mut() else {
            return (Vec::new(), Vec::new());
        };
        let recompute = first
            || sv.dirty
            || !delta.items_upserted.is_empty()
            || !delta.items_removed.is_empty()
            || !delta.canvases_upserted.is_empty()
            || !delta.canvases_removed.is_empty();
        if !recompute {
            return (Vec::new(), Vec::new());
        }
        if first {
            sv.member = Reach::default();
        }
        // An item removed and made again since the last apply is in both lists.
        let removed = delta.items_removed.iter().copied();
        let mut rems: Vec<Id> = removed.filter(|&id| sv.member.contains(id)).collect();
        let (added, left) = sv.member.update(
            state,
            &sv.rows,
            self.viewport.cull_mask,
            &delta.items_upserted,
        );
        let upserted = delta.items_upserted.iter().copied();
        let mut ups: Vec<Id> = if first {
            sv.member.children.keys().copied().collect()
        } else {
            upserted
                .filter(|&id| sv.member.contains(id))
                .chain(added)
                .collect()
        };
        ups.sort_unstable();
        ups.dedup();
        rems.extend(left);
        rems.sort_unstable();
        rems.dedup();
        if std::mem::take(&mut sv.dirty) && !first {
            self.force_walk = true;
        }
        (ups, rems)
    }

    /// Whether this applier holds item `id`: always on the root; on a surface applier, when its
    /// rows reach it within the viewport's cull mask.
    pub(super) fn is_member(&self, id: Id) -> bool {
        self.surface.as_ref().is_none_or(|sv| sv.member.contains(id))
    }

    /// The transform canvas `canvas` draws with on this applier's viewport (the viewport's global
    /// canvas transform times the canvas's own: on the root, its attachment's; on a surface, its
    /// row's), None when the viewport does not draw it.
    pub(super) fn canvas_xform(&self, state: &ResolvedState, canvas: Id) -> Option<Xform> {
        match &self.surface {
            None => state
                .canvases
                .get(&canvas)
                .map(|c| geom::mul(&self.viewport.global_xform, &c.xform)),
            Some(sv) => sv
                .rows
                .iter()
                .find(|r| r.canvas == canvas)
                .map(|r| geom::mul(&self.viewport.global_xform, &r.xform)),
        }
    }

    /// The texture filter an item's `default` takes: the session's, or the surface viewport's.
    pub(super) fn default_filter(&self, state: &ResolvedState) -> Filter {
        self.surface
            .as_ref()
            .map_or(state.default_texture_filter, |sv| sv.filter)
    }

    pub(super) fn default_repeat(&self, state: &ResolvedState) -> Repeat {
        self.surface
            .as_ref()
            .map_or(state.default_texture_repeat, |sv| sv.repeat)
    }

    /// Whether this applier draws canvas `canvas` (on a surface: one of its rows).
    pub(super) fn draws_canvas(&self, canvas: Id) -> bool {
        self.surface
            .as_ref()
            .is_none_or(|sv| sv.rows.iter().any(|r| r.canvas == canvas))
    }

    /// Whether any of the list's live bindings runs a program whose code reads `TIME`.
    fn reads_time(&self) -> bool {
        self.list.bindings.iter().enumerate().any(|(slot, b)| {
            b.program != 0
                && self.binding_key(slot as u32).is_some_and(|k| {
                    matches!(
                        self.programs.get(&k.hash),
                        Some(super::programs::ProgramEntry::Ready(info)) if info.time
                    ) || self
                        .lit_info(slot as u32, &k.hash)
                        .is_some_and(|info| info.time)
                })
        })
    }

    /// The root's surface passes for this apply (see the module note). Runs after the root's own
    /// apply and cover walk; nothing when the state holds no viewport and none is live.
    pub(super) fn apply_surfaces(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
    ) {
        if self.surface.is_some() || (state.viewports.is_empty() && self.surfaces.is_none()) {
            return;
        }
        let mut set = self.surfaces.take().unwrap_or_default();
        set.run(self, state, delta, payloads, false);
        if !(set.passes.is_empty()
            && set.static_passes.is_empty()
            && set.freed.is_empty()
            && state.viewports.is_empty())
        {
            self.surfaces = Some(set);
        }
        self.reconcile_surface_lights(state, payloads);
    }

    fn reconcile_surface_lights(&mut self, state: &ResolvedState, payloads: &PayloadStore) {
        if self.lighting_enabled && std::mem::take(&mut self.static_render.environment_invalidated)
        {
            let old = std::mem::replace(&mut self.static_render.reentry, true);
            self.apply(state, &TxDelta::default(), payloads);
            self.static_render.reentry = old;
        }
    }
}

impl Applier {
    /// Before the surfaces run: what the root samples decides which of them are reached, so a
    /// due cover is answered first. The assembled table is a superset of the covered table, so
    /// only a non-empty sampled set needs that early settle.
    pub(super) fn settle_cover_for_surfaces(&mut self) {
        if !self.cover_due() {
            return;
        }
        self.cover_unswap();
        let mut ids = Vec::new();
        sampled(&self.list, &self.surface_aliases, &mut ids);
        if !ids.is_empty() {
            self.settle_cover();
        }
    }

    /// Refresh existing due surfaces for a display tick, which brings no host state of its own.
    /// A surface that no apply has reached since the state changed applies what it holds here.
    pub(super) fn tick_surfaces(&mut self, state: &ResolvedState, payloads: &PayloadStore) {
        if self.surface.is_some() || self.surfaces.is_none() {
            return;
        }
        // A tween that walked the root again left its table uncovered.
        self.settle_cover_for_surfaces();
        let Some(mut set) = self.surfaces.take() else { return; };
        set.run(self, state, &TxDelta::default(), payloads, true);
        self.surfaces = Some(set);
        self.reconcile_surface_lights(state, payloads);
    }
}

impl SurfaceSet {
    /// Record what pass `v` lacks now. `sampled` holds the pictures its list reads.
    fn record_late(
        &mut self,
        v: Id,
        root: &Applier,
        state: &ResolvedState,
        sampled: &mut Vec<Id>,
        waiting: bool,
        store: &PayloadStore,
    ) {
        let a = &self.passes[&v].applier;
        let late =
            super::late_inputs::LateInputs::capture(a, root, state, sampled, waiting);
        sampled.sort_unstable();
        sampled.dedup();
        self.inherit_late(v, late, sampled, root, state, store);
    }

    fn inherit_late(
        &mut self,
        v: Id,
        mut late: super::late_inputs::LateInputs,
        sampled: &[Id],
        root: &Applier,
        state: &ResolvedState,
        store: &PayloadStore,
    ) {
        for child in sampled.iter().filter(|&&id| id != v) {
            if let Some(source) = self.passes.get(child).filter(|s| s.rendered) {
                late.sample(&source.late, root, state, store);
            }
        }
        late.finish(&state.viewports[&v]);
        self.passes.get_mut(&v).unwrap().late = late;
    }

    fn run(
        &mut self,
        root: &mut Applier,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        tween_tick: bool,
    ) {
        self.stats = SurfaceStats::default();
        // Passes an earlier apply ordered that no draw has run yet: carried (must render).
        let mut static_order = Vec::new();
        let mut carried: BTreeMap<Id, bool> = std::mem::take(&mut self.order)
            .into_iter()
            .filter_map(|(key, clear)| match key {
                PassKey::Viewport(id) => Some((id, clear)),
                PassKey::Static(id) => {
                    static_order.push((PassKey::Static(id), clear));
                    None
                }
            })
            .collect();
        let max_side = root.max_texture_side;
        let rebuild = std::mem::take(&mut root.surfaces_rebuild);
        // Passes whose viewport is gone or inactive free their target and applier.
        let gone: Vec<Id> = self
            .passes
            .keys()
            .copied()
            .filter(|id| rebuild || state.viewports.get(id).is_none_or(|e| !e.active))
            .collect();
        for id in gone {
            self.free(id);
            self.passes.remove(&id);
            carried.remove(&id);
        }
        for p in self.passes.values_mut().filter(|_| !tween_tick) {
            match &mut p.pending {
                Some(d) => d.merge(delta),
                None => p.pending = Some(HeldDelta::new(delta.clone())),
            }
        }

        // The closure, and the due surfaces' lists.
        let mut queue: VecDeque<Id> = VecDeque::new();
        let mut scratch: Vec<Id> = Vec::new();
        sampled(&root.list, &root.surface_aliases, &mut scratch);
        queue.extend(scratch.iter().copied());
        // A cached draw freezes the item's geometry, but its light can still
        // sample a live viewport between bakes.
        if root.lighting_enabled && !root.surface_aliases.is_empty() {
            for (list, _) in self.static_passes.values() {
                queue.extend(
                    light_textures(list).filter_map(|id| root.surface_aliases.get(&id).copied()),
                );
            }
        }
        for (key, _) in &static_order {
            if let PassKey::Static(id) = key {
                if let Some((list, _)) = self.static_passes.get(id) {
                    sampled(list, &root.surface_aliases, &mut scratch);
                    queue.extend(scratch.iter().copied());
                }
            }
        }
        let mut visited: HashSet<Id> = HashSet::new();
        let mut deferred: HashSet<Id> = HashSet::new();
        let mut due: Vec<Id> = Vec::new();
        let mut due_set: HashSet<Id> = HashSet::new();
        // The passes a tick found holding a delta: they run as in a message.
        let mut caught_up = IdSet::default();
        while let Some(v) = queue.pop_front() {
            if visited.contains(&v) {
                continue;
            }
            let Some(e) = state.viewports.get(&v) else {
                visited.insert(v);
                continue;
            };
            // when_parent_visible: the parent's decision first (once deferred; a parent the
            // closure never reaches does not render, so neither does this).
            if e.update == ViewportUpdate::WhenParentVisible {
                if let Some(p) = e.parent.filter(|p| *p != 0) {
                    if !visited.contains(&p) && !deferred.contains(&v) && queue.contains(&p) {
                        deferred.insert(v);
                        queue.push_back(v);
                        continue;
                    }
                }
            }
            visited.insert(v);
            self.stats.reached += 1;
            if !e.active || e.size[0] <= 1 || e.size[1] <= 1 {
                self.free(v);
                carried.remove(&v);
                continue;
            }
            if !root.viewports_enabled {
                self.stats.skipped_off += 1;
                continue;
            }
            let (w, h) = (e.size[0] as u32, e.size[1] as u32);
            if too_large([w, h], max_side) {
                root.note(ApplyShortcut::ViewportTooLarge.as_str(), 1);
                self.free(v);
                carried.remove(&v);
                continue;
            }
            let mut is_due = match e.update {
                ViewportUpdate::Always | ViewportUpdate::WhenVisible => true,
                ViewportUpdate::Once | ViewportUpdate::Disabled => {
                    e.once_seq > self.passes.get(&v).map_or(0, |p| p.once_seq)
                }
                ViewportUpdate::WhenParentVisible => match e.parent {
                    Some(0) => true,
                    Some(p) => due_set.contains(&p),
                    None => false,
                },
            };
            if !is_due && !tween_tick && e.clear == ViewportClear::Always {
                if let Some(pass) = self.passes.get_mut(&v).filter(|p| p.rendered) {
                    let patches_light = pass.once_lighting.held();
                    is_due = pass.late.arrived(v, root, state, payloads, patches_light);
                    pass.stale |= is_due;
                }
            }
            if !is_due {
                // A newly linked light can bind a global viewport for the first time.
                // Otherwise only follow incomplete sources of the held list: the next
                // request may run before its source in Godot's order.
                if let Some(pass) = self.passes.get_mut(&v) {
                    let linked = pass.rendered
                        && !pass.accumulates
                        && e.clear == ViewportClear::Always
                        && pass.allocated == Some([w, h])
                        && pass.once_lighting.settle(&mut pass.applier, root, payloads);
                    if linked {
                        carried.insert(v, true);
                    }
                    if linked || !tween_tick {
                        sampled(&pass.applier.list, &pass.applier.surface_aliases, &mut scratch);
                        queue.extend(scratch.iter().copied().filter(|id| {
                            linked || self.passes.get(id).is_some_and(|p| !p.late.is_empty())
                        }));
                    }
                }
                continue;
            }
            // A tick refreshes only surfaces already built by a host picture.
            if tween_tick && !self.passes.contains_key(&v) { continue; }
            let pass = self.passes.entry(v).or_insert_with(|| Pass {
                applier: Box::new(Applier::new_surface(root, e)),
                pending: None,
                once_seq: 0,
                clear_seq: 0,
                allocated: None,
                rendered: false,
                time: 0,
                stale: false,
                accumulates: false,
                late: Default::default(),
                once_lighting: Default::default(),
            });
            pass.applier.inherit_options(root);
            pass.applier.configure_surface(e, root.viewport.clear);
            // A tick only redraws a pass that is up to date. One that holds a delta applies it
            // as a message would: a redraw alone leaves out what a new mask or layer lets in.
            if tween_tick && pass.pending.is_none() {
                if !pass.applier.tween_material_dirty.is_empty() {
                    let pending_changed = pass
                        .applier
                        .refresh_bindings(state, &TxDelta::default(), &[], payloads);
                    let assembled =
                        pass.applier.loading_placeholder != super::LoadingPlaceholder::White
                            && pending_changed;
                    if assembled {
                        pass.applier.assemble(state, payloads);
                        pass.applier.write_instances(state, payloads);
                    }
                    pass.applier.request_cover(assembled);
                    if assembled && !pass.applier.cover.deferred {
                        pass.applier.expected_calls =
                            Some(pass.applier.list.merged_draw_count() as u32);
                    }
                }
                pass.applier.refresh_overrides(state, payloads);
            } else {
                if tween_tick {
                    caught_up.insert(v);
                }
                pass.applier.inherit_image_residency(root);
                pass.applier.inherit_flipbook_display(root);
                // A surface omits deferred shader draws and superseded mesh
                // geometry just as the root does, even before linking begins.
                // Lend the set for the apply so it isn't copied into every pass.
                pass.applier.deferred = std::mem::take(&mut root.deferred);
                let d = pass
                    .pending
                    .take()
                    .map_or_else(|| delta.clone(), HeldDelta::take);
                pass.applier.apply(state, &d, payloads);
                root.deferred = std::mem::take(&mut pass.applier.deferred);
            }
            if root.lighting_enabled {
                root.lit_usage.merge(&mut pass.applier.lit_usage);
            }
            // Its uploads and frees duplicate the root's (the root names every texture any item
            // draws): only the root's reach the executor.
            let l = &mut pass.applier.list;
            l.texture_ops.clear();
            l.texture_bytes.clear();
            l.texture_shared.clear();
            due.push(v);
            due_set.insert(v);
            sampled(&pass.applier.list, &pass.applier.surface_aliases, &mut scratch);
            queue.extend(scratch.iter().copied());
        }
        self.stats.due = due.len() as u32;

        // Godot's order over the active viewports (activation order: `active_seq`, then id).
        let mut active: Vec<(i64, Id, Option<Id>)> = state
            .viewports
            .values()
            .filter(|e| e.active)
            .map(|e| (e.active_seq, e.id, e.parent))
            .collect();
        active.sort_unstable();
        let pairs: Vec<(Id, Option<Id>)> = active.iter().map(|(_, id, p)| (*id, *p)).collect();
        self.last_order = godot_order(&pairs);
        carried.retain(|id, _| self.passes.get(id).is_some_and(|p| p.allocated.is_some()));
        let order: Vec<Id> = self
            .last_order
            .iter()
            .copied()
            .filter(|id| due_set.contains(id) || carried.contains_key(id))
            .collect();
        let placed = order.iter().filter(|id| due_set.contains(id)).count();
        if placed != due.len() {
            // A due surface the sort cannot place (an endless parent chain): typed, not drawn.
            root.note(ApplyShortcut::ViewportOrder.as_str(), (due.len() - placed) as u64);
        }
        // Texture ids the root's list re-defines this frame (what a surface samples may change).
        let changed_textures: IdSet = root
            .list
            .texture_ops
            .iter()
            .map(|op| op.id() as Id)
            .collect();
        // An in-progress light link or a variant the host is still preparing
        // need not have a queued request or deferred hash.
        if delta.full || !delta.textures_upserted.is_empty() || !delta.textures_removed.is_empty() {
            self.pending_variants = None;
        }
        let waiting = !due.is_empty()
            && (!root.deferred.is_empty()
                || !root.linking.is_empty()
                || self.passes.values().any(|p| !p.late.is_empty())
                || (root.delivery.has_family("astc")
                    && *self.pending_variants.get_or_insert_with(|| {
                        state.textures.values().any(|t| t.pending.any())
                    })));
        let mut executed: IdSet = IdSet::default();
        for (k, &v) in order.iter().enumerate() {
            let e = &state.viewports[&v];
            let Some(pass) = self.passes.get_mut(&v) else {
                continue;
            };
            let carried_clear = carried.get(&v).copied();
            if !due_set.contains(&v) {
                // Carried from an earlier apply and not due now: rendered as that apply ordered.
                executed.insert(v);
                pass.stale = false;
                if !pass.accumulates && !tween_tick {
                    sampled(&pass.applier.list, &pass.applier.surface_aliases, &mut scratch);
                    if !scratch.is_empty() {
                        let late = std::mem::take(&mut pass.late);
                        self.inherit_late(v, late, &scratch, root, state, payloads);
                    }
                }
                self.order
                    .push((PassKey::Viewport(v), carried_clear.unwrap_or(true)));
                continue;
            }
            // What a tick waives below is for a pass it only redraws.
            let redraw = tween_tick && !caught_up.contains(&v);
            let a = &pass.applier;
            sampled(&a.list, &a.surface_aliases, &mut scratch);
            if scratch.iter().any(|s| *s == v || order[k + 1..].contains(s)) {
                root.note(ApplyShortcut::ViewportFeedback.as_str(), 1);
            }
            let size = [a.list.target.width, a.list.target.height];
            let clear = match e.clear {
                ViewportClear::Always => true,
                ViewportClear::Never => false,
                ViewportClear::NextFrame => e.clear_seq > pass.clear_seq,
            };
            if e.clear != ViewportClear::Always {
                root.note(ApplyShortcut::ViewportAccumulation.as_str(), 1);
            }
            let time = a.list.shader_time.to_bits();
            let inputs_changed = scratch.iter().any(|s| executed.contains(s) || self.freed.contains(&(*s as u32)))
                || light_textures(&a.list).any(|id| changed_textures.contains(&id))
                || a.list.draws.iter().any(|d| {
                    d.flags & DRAW_UNTEXTURED == 0 && changed_textures.contains(&(d.texture as Id))
                })
                || a.list
                    .bindings
                    .iter()
                    .any(|b| b.samplers.iter().any(|s| changed_textures.contains(&(s.texture as Id))));
            let unchanged = carried_clear.is_none()
                && !pass.stale
                && (redraw || (!pass.accumulates && e.clear == ViewportClear::Always))
                && pass.rendered
                && pass.allocated == Some(size)
                && a.list.dirty.is_clean()
                && !inputs_changed
                && (redraw || pass.time == time || !a.reads_time());
            let requested = e.once_seq > pass.once_seq;
            pass.once_seq = pass.once_seq.max(e.once_seq);
            pass.clear_seq = pass.clear_seq.max(e.clear_seq);
            pass.accumulates = e.clear != ViewportClear::Always;
            if unchanged {
                // The same list can now stand for other missing inputs.
                if !pass.accumulates && !redraw && (requested || waiting) {
                    self.record_late(v, root, state, &mut scratch, waiting, payloads);
                }
                self.stats.unchanged += 1;
                continue;
            }
            // A re-allocated target starts transparent (WebGL zero-fills a new texture).
            if pass.allocated != Some(size) {
                pass.rendered = false;
            }
            pass.once_lighting = if root.lighting_enabled
                && !pass.accumulates
                && matches!(e.update, ViewportUpdate::Once | ViewportUpdate::Disabled)
            {
                super::lit_programs::OnceLighting::capture(a, state)
            } else {
                Default::default()
            };
            pass.allocated = Some(size);
            pass.rendered = true;
            pass.time = time;
            pass.stale = false;
            if pass.accumulates {
                pass.late = Default::default();
            } else {
                self.record_late(v, root, state, &mut scratch, waiting, payloads);
            }
            executed.insert(v);
            self.order.push((
                PassKey::Viewport(v),
                clear || carried_clear.unwrap_or(false),
            ));
        }
        // A surface not rendered this frame whose size changed lost its contents (Godot
        // re-allocates the render target at once): free it, so it samples transparent.
        let stale: Vec<Id> = self
            .passes
            .iter()
            .filter(|(id, p)| {
                !executed.contains(*id)
                    && p.allocated.is_some_and(|[w, h]| {
                        state
                            .viewports
                            .get(*id)
                            .is_none_or(|e| [e.size[0] as u32, e.size[1] as u32] != [w, h])
                    })
            })
            .map(|(id, _)| *id)
            .collect();
        for id in stale {
            self.free(id);
        }
        // Inputs that changed this run invalidate every pass that samples them, rendered or not:
        // one not rendered now (out of the closure, not due) renders when next due; one rendered
        // before a surface it samples rendered (later in the order: Godot's previous contents)
        // renders again next frame.
        let position: BTreeMap<Id, usize> = self
            .order
            .iter()
            .enumerate()
            .filter_map(|(k, (key, _))| match key {
                PassKey::Viewport(id) => Some((*id, k)),
                _ => None,
            })
            .collect();
        let freed_now: IdSet = self.freed.iter().map(|f| *f as Id).collect();
        for (id, p) in self.passes.iter_mut() {
            let a = &p.applier;
            sampled(&a.list, &a.surface_aliases, &mut scratch);
            let mine = position.get(id).copied();
            let surface_changed = scratch.iter().any(|s| match (mine, position.get(s)) {
                // itself binds transparent (stable); a later surface's new contents are seen
                // only by its next render
                (Some(m), Some(k)) => *k > m,
                (None, Some(_)) => true,
                _ => freed_now.contains(s),
            });
            let texture_changed = mine.is_none()
                && (light_textures(&a.list).any(|id| changed_textures.contains(&id))
                    || a.list.draws.iter().any(|d| {
                        d.flags & DRAW_UNTEXTURED == 0
                            && changed_textures.contains(&(d.texture as Id))
                    })
                    || a.list.bindings.iter().any(|b| {
                        b.samplers
                            .iter()
                            .any(|s| changed_textures.contains(&(s.texture as Id)))
                    }));
            if surface_changed || texture_changed {
                p.stale = true;
            }
        }
        // A pass already queued will sample this frame's updated source.
        // Otherwise release it through the normal rebake and thrash guards.
        if root.lighting_enabled && (!executed.is_empty() || !freed_now.is_empty()) {
            for (&id, (list, _)) in &self.static_passes {
                if static_order
                    .iter()
                    .any(|(key, _)| *key == PassKey::Static(id))
                {
                    continue;
                }
                if light_textures(list).any(|texture| {
                    root.surface_aliases
                        .get(&texture)
                        .is_some_and(|v| executed.contains(v) || freed_now.contains(v))
                }) {
                    root.static_cache
                        .invalidate(id, super::static_cache::InvalidationReason::Payload);
                    root.static_render.environment_invalidated = true;
                }
            }
        }
        self.order.extend(static_order);
        self.stats.rendered = self.order.len() as u32;
        self.stats.live = (self.passes.len() + self.static_passes.len()) as u32;
        for (list, _) in self.static_passes.values() {
            self.stats.allocated += 1;
            self.stats.allocated_pixels +=
                u64::from(list.target.width) * u64::from(list.target.height);
        }
        for p in self.passes.values() {
            if let Some([w, h]) = p.allocated {
                self.stats.allocated += 1;
                self.stats.allocated_pixels += u64::from(w) * u64::from(h);
            }
        }
    }
}

#[cfg(test)]
mod static_shader_tests {
    use super::*;
    use crate::apply::ShaderTime;

    #[test]
    fn surface_inherits_shader_time_pin_on_creation_and_toggle() {
        let viewport = Viewport {
            width: 64,
            height: 32,
            clear: [0.0; 4],
            global_xform: geom::IDENTITY,
            cull_mask: u32::MAX,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        };
        let mut root = Applier::new(viewport);
        let mut surface = Applier::new(viewport);
        let mut state = ResolvedState::empty(16);
        state.shader_time = Some(9.0);
        for pin in [Some(1.25_f32), Some(3.5), None] {
            root.pinned_shader_time = pin;
            surface.inherit_options(&root);
            surface.apply(&state, &TxDelta::default(), &PayloadStore::default());
            assert_eq!(surface.list.shader_time.to_bits(), pin.unwrap_or(9.0).to_bits());
        }
    }

    #[test]
    fn loading_none_surface_tween_refresh_reassembles_pending_sampler() {
        use super::super::tests::loading_placeholder_tests::{
            pixels, sampler_applier, sampler_scene, HASH,
        };
        use crate::state::{Param, ParamValue, VariantType};
        use crate::tweens::material::Held;

        let sampler = sampler_scene(Some(5), false);
        let mut state = super::super::surface_tests::scene();
        for (id, texture) in sampler.textures.iter() {
            state.textures.insert(*id, texture.clone());
        }
        state.materials = sampler.materials;
        state.shaders = sampler.shaders;
        state.materials.get_mut(&40).unwrap().params.push(Param {
            name: "fade".into(),
            ty: VariantType::Float,
            value: ParamValue::Scalar(1.),
        });
        let mut beneath = state.items[&20].clone();
        beneath.id = 21;
        beneath.draw_index = 19;
        state.items.insert(21, beneath);
        state.canvases.get_mut(&2).unwrap().items.push(21);
        state.items.get_mut(&20).unwrap().material = Some(40);
        let mut store = PayloadStore::default();
        pixels(&mut store, 255);
        let mut root = sampler_applier(super::super::LoadingPlaceholder::None);
        root.apply(
            &state,
            &TxDelta {
                full: true,
                ..TxDelta::default()
            },
            &store,
        );
        assert_eq!(
            root.surfaces
                .as_ref()
                .unwrap()
                .applier(5)
                .unwrap()
                .assembled_draws()
                .len(),
            2
        );
        root.list.consumed();
        root.surfaces.as_mut().unwrap().consumed();

        store.textures.remove(&HASH);
        // Lose this existing pass's sampler, then inherit a scalar material display update.
        // No host transaction or item move is needed for the surface refresh path.
        let pass = root.surfaces.as_mut().unwrap().passes.get_mut(&5).unwrap();
        assert_eq!(pass.applier.restore_unavailable(HASH), 1);
        root.tweens.materials.display.insert(
            40,
            [(
                "fade".into(),
                Held {
                    ty: VariantType::Float,
                    components: vec![Some(0.5)],
                },
            )]
            .into(),
        );
        root.tick_surfaces(&state, &store);
        let pass = root.surfaces.as_ref().unwrap().applier(5).unwrap();
        assert_eq!(
            pass.assembled_draws().len(),
            1,
            "surface material refresh must omit pending sampler"
        );
        assert_eq!(pass.list.draws.len(), 1);
        assert_eq!(pass.stats.covered_draws, 0);
        root.surfaces.as_mut().unwrap().consumed();

        pixels(&mut store, 255);
        let pass = root.surfaces.as_mut().unwrap().passes.get_mut(&5).unwrap();
        assert!(pass.applier.revisit(&state, &store));
        assert_eq!(pass.applier.assembled_draws().len(), 2);
        assert_eq!(pass.applier.list.bindings[0].samplers[0].texture, 5);
    }

    #[test]
    fn loading_preview_surface_inherits_replacement_and_drop_without_duplicate_uploads() {
        use super::super::tests::loading_placeholder_tests::{
            page_preview, sampler_applier, sampler_scene, HASH,
        };
        let state = sampler_scene(Some(6), false);
        let store = PayloadStore::default();
        let mode = super::super::LoadingPlaceholder::Preview;
        let mut root = sampler_applier(mode);
        root.defer(HASH);
        page_preview(&mut root, 255);
        root.apply(&state, &TxDelta { full:true, ..TxDelta::default() }, &store);
        let mut pass = sampler_applier(mode);
        pass.inherit_options(&root);
        pass.inherit_image_residency(&root);
        pass.apply(&state, &TxDelta { full:true, ..TxDelta::default() }, &store);
        assert_eq!(pass.assembled_draws().len(), 2);
        assert_eq!(pass.list.bindings[0].samplers[0].texture, root.list.bindings[0].samplers[0].texture);
        assert!(!pass.list.texture_ops.iter().any(|op| matches!(op, gsw_canvas_draw_list::TextureOp::Upload { .. })));
        let old = pass.preview_gpu.values().next().unwrap().preview.clone();
        root.list.consumed(); pass.list.consumed();
        page_preview(&mut root, 0);
        assert!(root.revisit(&state, &store));
        pass.inherit_options(&root);
        pass.inherit_image_residency(&root);
        assert!(!std::sync::Arc::ptr_eq(&old, &pass.preview_gpu.values().next().unwrap().preview));
        assert!(!pass.restore_resized.is_empty());
        pass.refresh_tween_materials(&state, &store, &[40]);
        assert_eq!(pass.assembled_draws().len(), 2);
        root.loading_previews.clear(); root.loading_preview_revision += 1;
        assert!(root.revisit(&state, &store));
        pass.inherit_options(&root);
        pass.inherit_image_residency(&root);
        pass.refresh_tween_materials(&state, &store, &[40]);
        assert_eq!(pass.assembled_draws().len(), 1);
        assert!(pass.preview_gpu.is_empty());
    }

    #[test]
    fn surface_inherits_loading_placeholder() {
        let viewport = Viewport {
            width: 64,
            height: 32,
            clear: [0.; 4],
            global_xform: geom::IDENTITY,
            cull_mask: u32::MAX,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        };
        let mut root = Applier::new(viewport);
        let mut surface = Applier::new(viewport);
        assert_eq!(
            surface.loading_placeholder,
            super::super::LoadingPlaceholder::White,
        );
        root.loading_placeholder = super::super::LoadingPlaceholder::None;
        surface.inherit_options(&root);
        assert_eq!(surface.loading_placeholder, root.loading_placeholder);
    }

    #[test]
    fn surface_inherits_shader_time_policy_on_creation_and_toggle() {
        let viewport = Viewport {
            width: 64,
            height: 32,
            clear: [0.0; 4],
            global_xform: geom::IDENTITY,
            cull_mask: u32::MAX,
            format: gsw_canvas_draw_list::Format::Rgb10A2,
        };
        let mut root = Applier::new(viewport);
        let mut surface = Applier::new(viewport);
        let mut state = ResolvedState::empty(16);
        state.shader_time = Some(1234.049999);
        for (policy, expected) in [
            (ShaderTime::Quantised { hz: 20 }, 1234.0_f32),
            (ShaderTime::Live, 1234.049999_f64 as f32),
            (ShaderTime::Pinned, 1.25),
            (ShaderTime::Quantised { hz: 20 }, 1234.0),
        ] {
            root.policy.shader_time = policy;
            root.pinned_shader_time = Some(1.25);
            if policy == ShaderTime::Live {
                root.pinned_shader_time = None;
            }
            surface.inherit_options(&root);
            surface.apply(&state, &TxDelta::default(), &PayloadStore::default());
            assert_eq!(surface.list.shader_time.to_bits(), expected.to_bits());
        }
    }
}

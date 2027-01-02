//! Draw-list adapter for the shared static-cache lifecycle. Bakes reuse the root's records.
use super::static_cache::{
    background_has_reader, BakeDecision, BakeInputs, InheritedEnvironment, InvalidationReason,
    StaticState,
};
use super::{overrides::Override, *};
use std::collections::HashSet;

#[derive(Default)]
pub(super) struct StaticRender {
    pub backgrounds: IntegerIdSet,
    /// Detached pictures during reconciliation. The live walk must see the new members,
    /// even when the last complete quad will be presented again at the end of the apply.
    pub previous: IdMap<BakedRoot>,
    pub bakes: IdMap<BakedRoot>,
    pub draw_owners: Vec<Id>,
    /// (consumer, source) from assembly's cached-copy and open-group bookkeeping.
    pub uses: Vec<(Id, usize)>,
    /// (source, explicitly covers target) in execution order, excluding group operations.
    pub cached_copies: Vec<(usize, bool)>,
    pub op_before: Vec<Option<usize>>,
    pub op_owners: Vec<Id>,
    pub order_offset: u32,
    pub reentry: bool,
    /// The changes of an apply that started again without a cached range, for the viewports.
    pub reentry_delta: Option<TxDelta>,
    pub environments: IdMap<InheritedEnvironment>,
    pub environment_invalidated: bool,
    pub released: bool,
}

pub(super) struct BakedRoot {
    pub(super) members: IntegerIdSet,
    pub(super) variants: Vec<super::lit_programs::Variant>,
    pub(super) lighting: IdMap<Vec<(Id, gsw_canvas_draw_list::PointLight)>>,
    environment: InheritedEnvironment,
    pub attached: bool,
    target: Target,
    resources: Vec<ResourceWatch>,
    /// The member materials' programs that declare globals: one reading a changed global
    /// re-bakes.
    global_programs: Vec<Hash>,
    first: Attach,
    last: (AttachZ, u32),
    entries: u32,
    first_order: u32,
    last_order: u32,
    canvas: Id,
    pub texture: u32,
    pub surface: u32,
    row: u32,
    pub vstart: u32,
    pub tail_ops: Vec<ScreenOp>,
    writes_backbuffer: bool,
    complete: bool,
}

impl Applier {
    /// A member that changes draw-order band can change the bake's pixels or prefix range.
    pub(super) fn invalidate_static_member_raise(&mut self, ids: &[Id], next: &IdMap<Override>) {
        for (&root, bake) in &self.static_render.bakes {
            if ids.iter().any(|&id| {
                id != root && bake.members.contains(&id) && self.raise_band_changed(id, next)
            }) {
                self.static_cache.invalidate(root, InvalidationReason::Structure);
            }
        }
    }

    fn raise_band_changed(&self, mut id: Id, next: &IdMap<Override>) -> bool {
        let (mut before, mut after) = (false, false);
        // The retained records describe the baked hierarchy. Apply checks incoming structure
        // changes separately, before filtering out held upserts.
        for _ in 0..=self.items.len() {
            before |= self.overrides.get(&id).is_some_and(|o| o.raise);
            after |= next.get(&id).is_some_and(|o| o.raise);
            if before && after {
                return false;
            }
            match self.items.get(&id).and_then(|item| item.key.parent) {
                Some(parent) if parent.kind == crate::state::ParentKind::Item => id = parent.id,
                Some(_) => return before != after,
                None => break,
            }
        }
        // If the retained chain is unavailable, invalidate the bake conservatively.
        true
    }

    /// Aliases used by synthesized full-target COPY draws. Ordinary viewport aliases keep
    /// their material's texture semantics; executors opt in only these cached-target copies.
    pub fn static_copy_textures(&self) -> impl Iterator<Item = u32> + '_ {
        self.static_render.bakes.values().map(|bake| bake.texture)
    }

    /// Re-bake from current host state at the next apply. Until that apply, the old target
    /// remains usable by redraws. Reconciliation detaches it before frozen filtering runs.
    pub fn invalidate_static(&mut self, root: Id) -> bool {
        self.static_cache
            .invalidate(root, InvalidationReason::Explicit)
    }

    pub(super) fn invalidate_all_static(&mut self, reason: InvalidationReason) {
        let roots: Vec<Id> = self.static_cache.roots().collect();
        for root in roots {
            self.static_cache.invalidate(root, reason);
        }
    }

    pub(super) fn begin_static(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        store: &PayloadStore,
    ) {
        // This visits only the cached roots' ancestor chains; equal environments keep the
        // normal incremental apply path and its retained synthetic attach entries.
        self.static_render.environments.clear();
        let roots: Vec<Id> = self.static_cache.roots().collect();
        for root in roots {
            if delta.items_removed.contains(&root)
                || (self.static_render.bakes.contains_key(&root)
                    && !state.items.contains_key(&root))
            {
                self.static_cache.release(root);
                self.release_static(root);
                self.overrides.remove(&root);
                continue;
            }
            let Some(bake) = self.static_render.bakes.get(&root) else {
                continue;
            };
            let collision = [bake.texture, bake.surface].iter().any(|id| {
                state.items.contains_key(id)
                    || state.viewports.contains_key(id)
                    || state.textures.contains_key(id)
            });
            let stats = self.static_cache.stats(root).unwrap();
            if stats.state != StaticState::Baked {
                if !collision
                    && stats.last_invalidation.is_some_and(|i| {
                        matches!(
                            i.reason,
                            InvalidationReason::Structure
                                | InvalidationReason::Payload
                                | InvalidationReason::Explicit
                                | InvalidationReason::AncestorEnvironment
                        )
                    })
                {
                    self.refresh_static(root);
                } else {
                    self.release_static(root);
                }
                continue;
            }
            // Inspect the unfiltered transaction: frozen upserts/removals disappear later.
            let structure = delta
                .items_removed
                .iter()
                .any(|id| bake.members.contains(id))
                || delta.items_upserted.iter().any(|id| {
                    if bake.members.contains(id) {
                        match (self.items.get(id), state.items.get(id)) {
                            (Some(rec), Some(it)) => {
                                rec.key.parent != it.parent
                                    || rec.key.children != it.children
                                    || rec.key.draw_index != it.draw_index
                            }
                            _ => true,
                        }
                    } else {
                        self.static_under(state, *id, root)
                    }
                });
            let reason = if collision {
                Some(InvalidationReason::IdCollision)
            } else if structure {
                Some(InvalidationReason::Structure)
            } else if bake.target != self.list.target {
                Some(InvalidationReason::Target)
            } else if ((!delta.skeletons_upserted.is_empty()
                || !delta.skeletons_removed.is_empty()
                || !delta.items_upserted.is_empty())
                && bake.members.iter().any(|id| {
                    self.items
                        .get(id)
                        .zip(state.items.get(id))
                        .is_some_and(|(rec, it)| {
                            super::skin::changed(state, delta, it, &rec.lowered)
                        })
                }))
                || bake.global_programs.iter().any(|h| {
                    self.global_programs
                        .get(h)
                        .is_some_and(|p| p.reads_global(&self.changed_globals))
                        || (bake.variants.contains(&super::lit_programs::Variant::Custom(*h))
                            && self.lit_registry.globals.get(h)
                                .is_some_and(|p| p.reads_global(&self.changed_globals)))
                })
                || bake
                    .resources
                    .iter()
                    .any(|watch| watch.changed(self, state, store))
            {
                Some(InvalidationReason::Payload)
            } else {
                None
            };
            if let Some(reason) = reason {
                self.static_cache.invalidate(root, reason);
                if collision {
                    self.release_static(root);
                } else {
                    self.refresh_static(root);
                }
            }
        }
        self.check_static_environments(state);
        if self
            .static_cache
            .roots()
            .any(|id| self.static_cache.stats(id).unwrap().state != StaticState::Baked)
        {
            self.force_walk = true;
            self.frozen_dirty = true;
        }
    }

    /// Validate a baked root without visiting its members or any sibling subtree.
    pub(super) fn check_static_environments(&mut self, state: &ResolvedState) {
        let roots: Vec<Id> = self.static_render.bakes.keys().copied().collect();
        for root in roots {
            if self
                .static_cache
                .stats(root)
                .is_none_or(|s| s.state != StaticState::Baked)
            {
                continue;
            }
            let environment = self.static_environment_chain(state, root);
            let Some(bake) = self.static_render.bakes.get(&root) else {
                continue;
            };
            if let Some(environment) = environment {
                if bake.environment != environment {
                    self.static_cache
                        .invalidate(root, InvalidationReason::AncestorEnvironment);
                    self.refresh_static(root);
                } else if !bake.attached {
                    self.force_walk = true;
                }
            } else if bake.attached {
                // Hidden/alpha-cut roots retain the bake, but must detach the COPY quad.
                self.force_walk = true;
            }
        }
    }

    /// Fold exactly cull's pose, clip, z, material and enclosing-pass rules, canvas to root.
    /// Removed plain-frozen ancestors are reconstructed only if the chain needs one.
    pub(super) fn static_environment_chain(
        &self,
        state: &ResolvedState,
        root: Id,
    ) -> Option<InheritedEnvironment> {
        let held = std::cell::OnceCell::new();
        let mut chain = Vec::new();
        let mut id = root;
        let canvas_id = loop {
            if chain.len() > state.items.len() + self.frozen.len() {
                return None;
            }
            let it = state
                .items
                .get(&id)
                .or_else(|| held.get_or_init(|| self.frozen_walk(state)).items.get(&id))?;
            chain.push(it);
            let parent = it.parent?;
            if parent.kind == crate::state::ParentKind::Canvas {
                break parent.id;
            }
            id = parent.id;
        };
        let canvas = state.canvases.get(&canvas_id)?;
        let (layer, sublayer, xform) = if let Some(surface) = &self.surface {
            let row = surface.rows.iter().find(|r| r.canvas == canvas_id)?;
            (row.layer, row.sublayer, row.xform)
        } else {
            if !canvas.attached {
                return None;
            }
            (canvas.layer, canvas.sublayer, canvas.xform)
        };
        let cv = self.walk_canvas(
            canvas,
            layer,
            sublayer,
            geom::mul(&self.viewport.global_xform, &xform),
        );
        let (mut parent_xf, mut parent_modulate) = (cv.xform, WHITE);
        let (mut clip, mut z, mut owner, mut enclosing) = (None, 0, None, false);
        let mut raised = false;
        let ov = !self.overrides.is_empty();
        for it in chain.into_iter().rev() {
            let pose = self.cull_pose(it.id, it, &parent_xf, parent_modulate, &cv, ov)?;
            raised |= pose.raise;
            if it.id == root {
                return Some(self.static_environment(
                    state,
                    it,
                    &parent_xf,
                    clip,
                    parent_modulate,
                    z,
                    owner,
                    &cv,
                    ov,
                    enclosing,
                    raised,
                ));
            }
            let (rect, clip_eff) = self
                .items
                .get(&it.id)
                .map_or(([0.; 4], false), |r| (r.lowered.rect, r.clip_eff));
            clip = self.cull_clip(it.id, it, clip, pose.draw_xf, rect, clip_eff, ov)?;
            z = absolute_z(z, it);
            owner = Some(Self::cull_material_owner(it.id, it, owner));
            let (_, _, group) = self.cull_group(it.id, it, !state.items.contains_key(&it.id));
            enclosing |= group || it.copy_to_backbuffer.is_some();
            parent_xf = pose.final_xf;
            parent_modulate = pose.modulate;
        }
        None
    }

    pub(super) fn static_under(&self, state: &ResolvedState, mut id: Id, root: Id) -> bool {
        for _ in 0..=state.items.len() {
            if id == root {
                return true;
            }
            let Some(parent) = state.items.get(&id).and_then(|it| it.parent) else {
                return false;
            };
            if parent.kind != crate::state::ParentKind::Item {
                return false;
            }
            id = parent.id;
        }
        false
    }

    fn static_resources(
        &self,
        members: &IntegerIdSet,
        state: &ResolvedState,
        store: &PayloadStore,
    ) -> Vec<ResourceWatch> {
        let mut textures = IntegerIdSet::default();
        let mut meshes = IntegerIdSet::default();
        let mut particles = IntegerIdSet::default();
        for id in members {
            if let Some(rec) = self.items.get(id) {
                textures.extend(rec.lowered.texture_deps.iter().copied());
                if let Some(row) = self
                    .list
                    .item_lighting
                    .get(rec.row as usize)
                    .filter(|r| !r.lights.is_empty())
                {
                    textures.extend(
                        row.lights
                            .iter()
                            .map(|&i| self.list.lights[i as usize].texture),
                    );
                    for draw in &rec.lowered.draws {
                        if let Some(m) =
                            maps::canvas_of(state, draw.tex).and_then(|(_, ct)| ct.maps)
                        {
                            textures.extend(
                                [m.normal, m.specular]
                                    .into_iter()
                                    .flatten()
                                    .map(|id| table_view::proxy_hop(state, id)),
                            );
                        }
                    }
                }
                meshes.extend(rec.lowered.mesh_deps.iter().copied());
                particles.extend(rec.lowered.particles_deps.iter().map(|d| d.0));
            }
        }
        let mut out = Vec::new();
        // Bindings record wire sampler dependencies even when a missing payload binds white.
        for (draw, owner) in self.list.draws.iter().zip(&self.static_render.draw_owners) {
            if members.contains(owner) && draw.program != BUILTIN_PROGRAM {
                if let Some(Some((_, texs))) = self.binding_inputs.get((draw.program - 1) as usize)
                {
                    textures.extend(texs.iter().copied());
                }
            }
        }
        for id in textures {
            out.push(ResourceWatch::texture(self, state, store, id));
        }
        for id in meshes {
            out.push(ResourceWatch::mesh(state, store, id));
        }
        for id in particles {
            out.push(ResourceWatch::particles(state, store, id));
        }
        out
    }

    /// Track globals and unsettled code even for inherited materials and omitted draws.
    fn static_programs(&self, members: &IntegerIdSet, state: &ResolvedState) -> (Vec<Hash>, bool) {
        let mut out = Vec::new();
        if self.global_programs.is_empty()
            && self.lit_registry.globals.is_empty()
            && self.linking.is_empty()
            && self.deferred.is_empty()
        {
            return (out, false);
        }
        for &id in members {
            let hash = state
                .items
                .get(&id)
                .map(|it| Self::material_owner(state, it))
                .and_then(|it| state.materials.get(&it.material?))
                .and_then(|m| state.shaders.get(&m.shader?))
                .and_then(|s| s.hash);
            if hash.is_some_and(|h| self.linking.contains(&h) || self.deferred.contains(&h)) {
                return (out, true);
            }
            if let Some(hash) = hash.filter(|h| {
                self.global_programs.contains_key(h) || self.lit_registry.globals.contains_key(h)
            }) {
                if !out.contains(&hash) {
                    out.push(hash);
                }
            }
        }
        (out, false)
    }

    pub(super) fn static_holds(&self, id: Id) -> bool {
        self.static_render
            .bakes
            .values()
            .any(|b| b.members.contains(&id))
    }

    pub(super) fn static_textures<S: std::hash::BuildHasher>(&self, out: &mut HashSet<Id, S>) {
        for bake in self.static_render.bakes.values() {
            for watch in &bake.resources {
                if let ResourceWatch::Texture { id, .. } = watch {
                    out.insert(*id);
                }
            }
        }
    }

    pub(super) fn release_static(&mut self, root: Id) {
        self.detach_static(root, false);
    }

    fn refresh_static(&mut self, root: Id) {
        let keep = self.static_render.backgrounds.contains(&root)
            && self
                .static_render
                .bakes
                .get(&root)
                .is_some_and(|b| b.complete && b.target == self.list.target);
        self.detach_static(root, keep);
    }

    fn detach_static(&mut self, root: Id, keep: bool) {
        if let Some(mut bake) = self.static_render.bakes.remove(&root) {
            // A pending picture already surrendered its members to live reconciliation.
            if keep && bake.members.is_empty() {
                self.static_render.previous.insert(root, bake);
                return;
            }
            if self.lighting_enabled {
                for id in &bake.members {
                    if let Some(rec) = self.items.get_mut(id) {
                        if rec.baked_region.is_some_and(|(_, _, owner)| owner == root) {
                            rec.baked_region = None;
                        }
                    }
                }
            }
            self.static_render.released = true;
            for watch in &bake.resources {
                if let ResourceWatch::Texture { id, .. } = watch {
                    self.pending.insert(*id);
                }
            }
            // Enclosing passes may sample this alias; enclosed roots must also reconcile
            // when their enclosing bake adopts current host state.
            let related: Vec<Id> = self
                .static_render
                .bakes
                .iter()
                .filter(|(id, other)| other.members.contains(&root) || bake.members.contains(id))
                .map(|(id, _)| *id)
                .collect();
            let reason = self
                .static_cache
                .stats(root)
                .and_then(|s| s.last_invalidation)
                .map_or(InvalidationReason::Structure, |i| i.reason);
            for id in related {
                self.static_cache.invalidate(id, reason);
                self.release_static(id);
            }
            if keep {
                bake.members.clear();
                bake.resources.clear();
                bake.lighting.clear();
                bake.variants.clear();
                self.static_render.previous.insert(root, bake);
            } else {
                self.free_static_image(root, bake);
            }
            self.force_walk = true;
            self.frozen_dirty = true;
            self.unfrozen.push(root);
        }
    }

    fn free_static_image(&mut self, root: Id, bake: BakedRoot) {
        self.list.free_texture(bake.texture);
        self.free_rows.push(bake.row);
        self.vertex_holes += 4;
        if let Some(set) = self.surfaces.as_mut() {
            set.release_static(root);
        }
    }

    pub(super) fn attach_static(&mut self, root: Id, environment: InheritedEnvironment) -> bool {
        self.static_render.environments.insert(root, environment);
        if self
            .static_render
            .bakes
            .get(&root)
            .is_some_and(|b| b.environment != environment)
        {
            self.static_cache
                .invalidate(root, InvalidationReason::AncestorEnvironment);
            // Finish this walk without the stale quad, then reconcile through apply reentry.
            // No ancestor group can claim a synthetic entry while that happens.
            self.release_static(root);
            self.static_render.environment_invalidated = true;
            return true;
        }
        let Some(bake) = self.static_render.bakes.get_mut(&root) else {
            return false;
        };
        bake.attached = true;
        let mut a = bake.first;
        let base = self.attach.len() as u32 + self.static_render.order_offset;
        a.order = base + bake.first_order;
        bake.last.1 = base + bake.last_order;
        self.static_render.order_offset += bake.entries - 1;
        self.attach.push(a);
        true
    }

    /// Generic cache requests can remain eligible after a whole copy.
    /// A partial copy preserves earlier pixels, even across canvases. Check every
    /// cached source up to the first whole-target replacement outside the picture.
    fn reads_hidden_copy(
        &self,
        members: &IntegerIdSet,
        draws: usize,
        held: Option<&BakedRoot>,
    ) -> bool {
        let render = &self.static_render;
        let target = self.list.target;
        let whole = [0, 0, target.width as i32, target.height as i32];
        let mut hidden = false;
        if let Some(bake) = held {
            if !bake.writes_backbuffer
                || bake
                    .tail_ops
                    .iter()
                    .any(|o| o.kind == ScreenOpKind::Copy && o.region == whole)
            {
                return false;
            }
            hidden = true;
        }
        let mut replacement = usize::MAX;
        for &(source, explicit_whole) in &render.cached_copies {
            if let Some(bake) = held {
                let owner = render.op_owners[source];
                // In its canvas a hidden copy also suppresses the reader's implicit copy.
                if members.contains(&owner)
                    || (!explicit_whole && self.items[&owner].canvas == bake.canvas)
                {
                    continue;
                }
            } else if render.op_before[source].is_some_and(|before| before < draws) {
                hidden = true;
                continue;
            }
            if self.spare_ops[source].region == whole {
                replacement = source;
                break;
            }
        }
        render.uses.iter().any(|&(id, source)| {
            if members.contains(&id) {
                return false;
            }
            // Direct dependencies include group operations. Only cached copies
            // can also depend on a source preceding the most recent rectangle.
            render.op_before[source].is_some_and(|before| before < draws)
                || (hidden
                    && source < replacement
                    && render
                        .cached_copies
                        .binary_search_by_key(&source, |c| c.0)
                        .is_ok())
        })
    }

    pub(super) fn static_range_invalidated(&mut self, state: &ResolvedState) -> bool {
        let broken: Vec<Id> = self
            .static_render
            .bakes
            .iter()
            .filter_map(|(&root, bake)| {
                let at = self.attach.iter().position(|a| a.item == root && a.synth)?;
                let crossing = if self.static_render.backgrounds.contains(&root) {
                    bake.writes_backbuffer && self.outside_reader(state, root, &bake.members)
                } else {
                    self.reads_hidden_copy(&bake.members, 0, Some(bake))
                };
                if crossing {
                    return Some(root);
                }
                self.attach
                    .iter()
                    .enumerate()
                    .any(|(i, a)| {
                        if a.item == root || bake.members.contains(&a.item) {
                            return false;
                        }
                        i < at
                            || (self
                                .items
                                .get(&a.item)
                                .is_some_and(|r| r.canvas == bake.canvas)
                                && (a.z, a.order) <= bake.last)
                    })
                    .then_some(root)
            })
            .collect();
        for &id in &broken {
            self.static_cache
                .invalidate(id, InvalidationReason::AttachInterleaved);
            self.release_static(id);
        }
        !broken.is_empty()
    }

    fn outside_reader(&self, state: &ResolvedState, root: Id, members: &IntegerIdSet) -> bool {
        background_has_reader(state, root, self.viewport.cull_mask)
            || self.attach.iter().any(|a| {
                a.item != root
                    && !members.contains(&a.item)
                    && (a.canvas_group.is_some()
                        || self.items.get(&a.item).is_some_and(|r| r.screen.is_some()))
            })
    }

    fn previous_is_prefix(&self, previous: &BakedRoot, n: usize) -> bool {
        // The shown picture keeps its last z, but the replacement subtree can
        // have a different number of entries. Break ties in current tree order.
        let last_order = self.attach[..n].iter().map(|a| a.order).max().unwrap();
        self.attach[n..].iter().all(|a| {
            (a.z, a.order) > (previous.last.0, last_order)
                || self.items[&a.item].canvas != self.items[&self.attach[0].item].canvas
        })
    }

    pub(super) fn static_id(&self, state: &ResolvedState, texture: bool) -> u32 {
        (1..=u32::MAX)
            .rev()
            .find(|&id| {
                if state.items.contains_key(&id)
                    || state.viewports.contains_key(&id)
                    || state.textures.contains_key(&id)
                {
                    return false;
                }
                if texture {
                    id != gsw_canvas_draw_list::SCREEN_TEXTURE
                        && gsw_canvas_draw_list::default_texture_texel(id).is_none()
                        && !self.surface_aliases.contains_key(&id)
                        && !state.textures.contains_key(&id)
                        && !self.resident.contains_key(&id)
                        && !self.preview_gpu.values().any(|p| p.id == id)
                        && !self.static_render.bakes.values().any(|b| b.texture == id)
                        && !self
                            .static_render
                            .previous
                            .values()
                            .any(|b| b.texture == id)
                } else {
                    !self
                        .surfaces
                        .as_ref()
                        .is_some_and(|set| set.has_surface(id))
                        && !state.viewports.contains_key(&id)
                        && !self.static_render.bakes.values().any(|b| b.surface == id)
                }
            })
            .expect("synthetic surface/texture id space exhausted")
    }

    /// Called after live rows, bindings and instances are final, before the root cover walk.
    fn present_static(
        &mut self,
        n: usize,
        first: Attach,
        state: &ResolvedState,
        store: &PayloadStore,
    ) {
        self.attach.splice(..n, [first]);
        self.record_attach_positions();
        self.assemble(state, store);
        // Assembly compacts instance slots, including those a later bake will clone.
        self.write_instances(state, store);
    }

    pub(super) fn bake_static(&mut self, state: &ResolvedState, store: &PayloadStore) -> bool {
        let mut roots: Vec<Id> = self
            .static_cache
            .roots()
            .filter(|&id| self.static_cache.stats(id).unwrap().state != StaticState::Baked)
            .collect();
        roots.sort_unstable();
        let mut changed = false;
        for root in roots {
            let mut members = IntegerIdSet::default();
            let mut stack = vec![root];
            while let Some(id) = stack.pop() {
                if members.insert(id) {
                    if let Some(it) = state.items.get(&id) {
                        stack.extend(it.children.iter().copied());
                    }
                }
            }
            let n = self
                .attach
                .iter()
                .take_while(|a| members.contains(&a.item))
                .count();
            let draws = self
                .static_render
                .draw_owners
                .iter()
                .take_while(|id| members.contains(id))
                .count();
            // Assembly can emit a clip-and-draw owner before its ranged children. Attach
            // order alone therefore cannot prove that the members form a complete draw prefix.
            // Both sides must also own whole groups, including drawless range boundaries.
            let is_prefix = n > 0
                && !self.attach[n..].iter().any(|a| members.contains(&a.item))
                && !self.static_render.draw_owners[draws..]
                    .iter()
                    .any(|id| members.contains(id))
                && self.attach.iter().all(|a| {
                    a.group_start
                        .is_none_or(|owner| members.contains(&a.item) == members.contains(&owner))
                })
                && !self
                    .cover
                    .group_ranges
                    .iter()
                    .any(|g| g.first < draws && g.composite.end > draws);
            let background = self.static_render.backgrounds.contains(&root);
            let writes_backbuffer = if background {
                self.attach[..n].iter().any(|a| {
                    a.copy.is_some()
                        || a.canvas_group.is_some()
                        || a.group_start.is_some()
                        || self
                            .items
                            .get(&a.item)
                            .is_some_and(|item| item.screen.is_some())
                })
            } else {
                self.static_render.cached_copies.iter().any(|&(source, _)| {
                    self.static_render.op_before[source].is_some_and(|before| before < draws)
                })
            } || self.attach[..n].iter().any(|a| {
                a.synth
                    && self
                        .static_render
                        .bakes
                        .get(&a.item)
                        .is_some_and(|b| b.writes_backbuffer)
            });
            let resources = self.static_resources(&members, state, store);
            let (global_programs, shader_pending) = self.static_programs(&members, state);
            let previous = self.static_render.previous.get(&root);
            let refreshing = previous.is_some();
            let preview = self.loading_placeholder == super::LoadingPlaceholder::Preview
                && resources.iter().any(|r| {
                    matches!(
                        r,
                        ResourceWatch::Texture {
                            hash: Some(_),
                            pixels: None,
                            ..
                        } | ResourceWatch::Texture { awaiting: true, .. }
                    )
                });
            if preview && !refreshing {
                continue;
            }
            let (mut payloads_pending, mut particles_pending) = (shader_pending || preview, false);
            for r in &resources {
                if r.pending(self) {
                    match r {
                        ResourceWatch::Particles { .. } => particles_pending = true,
                        _ => payloads_pending = true,
                    }
                }
            }
            // A refused program never gives a buffer, so an emitter alone always has a deadline.
            let wait_for_complete = shader_pending || (refreshing && payloads_pending);
            payloads_pending |= particles_pending;
            let inputs = BakeInputs {
                target_size: [self.list.target.width, self.list.target.height],
                root_size: [self.list.target.width, self.list.target.height],
                max_texture_side: self.max_texture_side,
                // An order reservation for an omitted draw only counts while waiting.
                is_prefix: is_prefix
                    && (!payloads_pending
                        || previous.is_none_or(|b| self.previous_is_prefix(b, n)))
                    && (!refreshing
                        || payloads_pending
                        || self.attach[..n].iter().any(|a| !a.parked || a.would_emit)),
                backbuffer_crossing: if background {
                    (writes_backbuffer
                        || (payloads_pending && previous.is_some_and(|b| b.writes_backbuffer)))
                        && self.outside_reader(state, root, &members)
                } else {
                    self.reads_hidden_copy(&members, draws, None)
                },
                enclosing_group: self
                    .static_render
                    .environments
                    .get(&root)
                    .is_some_and(|e| e.enclosing_group),
                payloads_pending,
            };
            let decision =
                self.static_cache
                    .prepare_with_wait(root, inputs, wait_for_complete);
            if decision != Some(BakeDecision::Bake) {
                if let Some(previous) = self.static_render.previous.remove(&root) {
                    if decision == Some(BakeDecision::Defer) {
                        let first = previous.first;
                        self.static_render.bakes.insert(root, previous);
                        self.present_static(n, first, state, store);
                        changed = true;
                    } else {
                        self.free_static_image(root, previous);
                    }
                }
                continue;
            }
            let mut side = self.list.clone();
            side.draws.truncate(draws);
            // The bake and the root have the same target dimensions and origin.
            side.draw_lighting.truncate(draws);
            let mut variants = Vec::new();
            for (draw, lit) in side.draws.iter().zip(&side.draw_lighting) {
                if let Some(variant) = self
                    .variant(draw)
                    .filter(|v| lit.is_some() && !variants.contains(v))
                {
                    variants.push(variant);
                }
            }
            let mut lighting = IdMap::default();
            if self.lighting_enabled {
                for a in &self.attach[..n] {
                    let rec = self.items.get_mut(&a.item).unwrap();
                    if !a.emit || rec.unshaded || self.static_render.bakes.contains_key(&a.item) {
                        continue;
                    }
                    rec.baked_region = Some((a.global_rect, a.z.1, root));
                    if let Some(row) = side
                        .item_lighting
                        .get(rec.row as usize)
                        .filter(|r| !r.lights.is_empty())
                    {
                        let (base, set) = &self.light_index.sets[&rec.canvas];
                        lighting.insert(
                            a.item,
                            row.lights
                                .iter()
                                .map(|&i| (set[(i - base) as usize].id, side.lights[i as usize]))
                                .collect(),
                        );
                    }
                }
            }
            let end = side
                .draws
                .last()
                .map_or(0, |d| d.first_index + d.index_count);
            side.indices.truncate(end as usize);
            // Operations from a drawless final member may execute before the first suffix draw.
            // Keep these after the replacement quad, rather than moving them into the bake.
            let tail_ops: Vec<ScreenOp> = self
                .static_render
                .op_before
                .iter()
                .enumerate()
                .filter(|(i, before)| {
                    members.contains(&self.static_render.op_owners[*i])
                        && before.is_some_and(|before| before >= draws)
                })
                .filter_map(|(i, _)| self.spare_ops.get(i).copied())
                .collect();
            side.screen_ops.retain(|o| (o.before as usize) < draws);
            side.instanced.retain(|i| (i.draw as usize) < draws);
            side.texture_ops.clear();
            side.texture_bytes.clear();
            side.texture_shared.clear();
            side.depth_tiles.clear();
            side.depth_draws.clear();
            side.group_cells.clear();
            let surface = self.static_id(state, false);
            let texture = self.static_id(state, true);
            if let Some(previous) = self.static_render.previous.remove(&root) {
                self.free_static_image(root, previous);
            }
            side.target.surface = surface;
            side.dirty.all = true;
            side.dirty.draws = true;
            let side = self.cover_static(side, draws);
            let entries = n as u32
                + self.attach[..n]
                    .iter()
                    .filter(|a| a.synth)
                    .filter_map(|a| self.static_render.bakes.get(&a.item))
                    .map(|b| b.entries - 1)
                    .sum::<u32>();
            let mut first = self.attach[0];
            let last = self.attach[n - 1];
            let order_base = self.attach[..n]
                .iter()
                .map(|a| {
                    self.static_render
                        .bakes
                        .get(&a.item)
                        .filter(|_| a.synth)
                        .map_or(a.order, |b| a.order - b.first_order)
                })
                .min()
                .unwrap();
            let last_key = self
                .static_render
                .bakes
                .get(&last.item)
                .filter(|_| last.synth)
                .map_or((last.z, last.order), |b| b.last);
            let row = self.alloc_row();
            self.list.items[row as usize] = Row {
                xform: geom::IDENTITY,
                modulate: WHITE,
                ..Row::default()
            };
            self.list.dirty.items.add(row, row + 1);
            let vstart = self.list.vertices.len() as u32;
            let [w, h] = [
                self.list.target.width as f32,
                self.list.target.height as f32,
            ];
            for uv in [[0.0, 0.0], [0.0, 1.0], [1.0, 1.0], [1.0, 0.0]] {
                self.list.vertices.push(Vertex {
                    pos: [w * uv[0], h * uv[1]],
                    uv,
                    color: WHITE,
                    item: row,
                });
            }
            self.list.dirty.vertices.add(vstart, vstart + 4);
            let canvas = self.items[&first.item].canvas;
            first.item = root;
            first.synth = true;
            first.emit = true;
            first.parked = false;
            first.program = BUILTIN_PROGRAM;
            first.blend = Blend::Disabled;
            first.copy = None;
            first.canvas_group = None;
            first.group_start = None;
            first.scissor = None;
            first.has_material = false;
            self.static_render.bakes.insert(
                root,
                BakedRoot {
                    environment: self.static_render.environments[&root],
                    attached: true,
                    target: self.list.target,
                    resources,
                    global_programs,
                    lighting,
                    variants,
                    members,
                    first,
                    last: last_key,
                    entries,
                    first_order: first.order - order_base,
                    last_order: last_key.1 - order_base,
                    canvas,
                    texture,
                    surface,
                    row,
                    vstart,
                    tail_ops,
                    writes_backbuffer,
                    complete: !payloads_pending,
                },
            );
            self.list.alias_surface(texture, surface);
            self.list
                .set_texture_size(texture, self.list.target.width, self.list.target.height);
            self.surfaces
                .get_or_insert_with(Default::default)
                .queue_static(root, side);
            self.static_cache.complete_bake(root);
            self.frozen_dirty = true;
            self.sync_frozen(state);
            self.present_static(n, first, state, store);
            changed = true;
        }
        changed
    }
}

/// Only dependency identities, availability and dimensions are retained, never payload bodies.
#[derive(PartialEq)]
enum ResourceWatch {
    Texture {
        id: Id,
        hash: Option<Hash>,
        /// The host is still preparing the payload this image will draw from.
        awaiting: bool,
        logical: Option<[i64; 2]>,
        pixels: Option<[u32; 2]>,
    },
    Mesh {
        id: Id,
        surfaces: Vec<(Option<Hash>, Option<[usize; 2]>)>,
    },
    /// An emitter is left out until a buffer of its present amount: its program can still link,
    /// or its preprocess can still run. `None` when none is to be expected, or it cannot draw.
    Particles { id: Id, ready: Option<bool> },
}

impl ResourceWatch {
    fn texture(a: &Applier, state: &ResolvedState, store: &PayloadStore, id: Id) -> Self {
        let t = state.textures.get(&id);
        // Old content only stands in: the watch is for what the entry names now.
        let hash = t.and_then(|t| {
            a.kept
                .get(&id)
                .copied()
                .filter(|h| t.hash == Some(*h) || t.variants.iter().any(|v| v.hash == *h))
                .or_else(|| a.delivery.select(t).map(|s| s.hash))
        });
        Self::Texture {
            id,
            hash,
            awaiting: hash.is_none() && t.is_some_and(|t| a.delivery.awaits(t)),
            logical: t.map(|t| t.logical_size()),
            // Released entries retain dimensions, but a bake can sample them only while
            // this id has the hash on the GPU. Otherwise defer and watch for body arrival.
            pixels: hash
                .filter(|h| {
                    store.has_pixels(h) || a.resident.get(&id).is_some_and(|r| r.hash == Some(*h))
                })
                .and_then(|h| store.textures.get(&h))
                .map(|p| [p.width, p.height]),
        }
    }

    fn particles(state: &ResolvedState, store: &PayloadStore, id: Id) -> Self {
        // Waited for only when a buffer is all that is missing, and one of the present `amount`.
        let ready = match state.particles.get(&id) {
            Some(p) if super::table_view::particles_drawable(state, store, p) => Some(true),
            Some(p)
                if p.emitting
                    && p.amount > 0
                    && p.status == crate::state::EntryStatus::Ok
                    && p.mode == crate::state::ParticlesMode::D2
                    && super::table_view::particles_mesh(state, id).is_some() =>
            {
                Some(false)
            }
            _ => None,
        };
        Self::Particles { id, ready }
    }

    fn mesh(state: &ResolvedState, store: &PayloadStore, id: Id) -> Self {
        let surfaces = state
            .meshes
            .get(&id)
            .into_iter()
            .flat_map(|m| m.surfaces.iter().enumerate())
            .map(|(k, s)| {
                let geo = s.hash.and_then(|h| store.meshes.get(&h)).or_else(|| {
                    store
                        .dynamic
                        .get(id)
                        .and_then(|m| m.surfaces.get(k))
                        .and_then(|s| s.as_ref())
                });
                (
                    s.hash,
                    geo.map(|g| [g.positions.len(), g.indices.as_ref().map_or(0, Vec::len)]),
                )
            })
            .collect();
        Self::Mesh { id, surfaces }
    }

    fn pending(&self, a: &Applier) -> bool {
        match self {
            Self::Texture { awaiting: true, .. } => true,
            Self::Texture {
                hash: Some(h),
                pixels: None,
                ..
            } => a.deferred.contains(h),
            Self::Mesh { surfaces, .. } => surfaces
                .iter()
                .any(|(h, geo)| geo.is_none() && h.is_some_and(|h| a.deferred.contains(&h))),
            Self::Particles { ready, .. } => *ready == Some(false),
            _ => false,
        }
    }

    fn changed(&self, a: &Applier, state: &ResolvedState, store: &PayloadStore) -> bool {
        let next = match self {
            Self::Texture { id, .. } => Self::texture(a, state, store, *id),
            Self::Mesh { id, .. } => Self::mesh(state, store, *id),
            Self::Particles { id, .. } => Self::particles(state, store, *id),
        };
        // Disappearance keeps the held resource. Only arrival or a drawable resize re-bakes.
        let ready = match &next {
            Self::Texture { pixels, .. } => pixels.is_some(),
            Self::Mesh { surfaces, .. } => surfaces.iter().any(|(_, geo)| geo.is_some()),
            Self::Particles { ready, .. } => *ready == Some(true),
        };
        ready && *self != next
    }
}

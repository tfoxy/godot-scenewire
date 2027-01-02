//! Transaction application.
use super::*;

impl Applier {
    /// Apply the last accepted transaction (`state`, `delta`) to the packed list. `payloads` must
    /// hold every hash the state needs (the adapter blocks `apply` until `needed` is empty).
    pub fn apply(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
    ) -> &ApplyStats {
        self.stats = ApplyStats::default();
        self.account = Default::default();
        self.serial += 1;
        let static_active = !self.static_cache.is_empty();
        if static_active {
            if !self.static_render.reentry {
                self.static_cache.begin_frame();
            }
        }
        self.shader_refusals.clear();
        self.bindings_changed.clear();
        if !self.prepared {
            self.prepare(state, delta);
        }
        self.prepared = false;
        self.last_delta = None;
        // P3-TM: TIME for every program that reads it (the executor sets it per frame).
        if self.policy.shader_time == ShaderTime::Pinned && self.pinned_shader_time.is_none() {
            self.pinned_shader_time = state.shader_time.map(|t| t as f32);
        }
        self.list.shader_time = time::shader_time_policy(
            state.shader_time,
            self.policy.shader_time,
            self.pinned_shader_time.map(f64::from),
            self.sabotage.shader_time_frozen,
        ) as f32;
        // G7q: every transaction prepared since the last apply, merged (one: the caller's).
        let merged = self.merged.take();
        let delta = merged.as_ref().unwrap_or(delta);
        self.sync_root_view(state);
        self.sync_globals(state);
        if static_active {
            self.absorb_deferred(state, payloads);
        }
        self.refuse_mismatched_bodies(state, payloads);
        if static_active {
            self.begin_static(state, delta, payloads);
        }
        // Frozen subtree: one membership sync per apply. `frozen` (the held items) is
        // tested once below; only when it is non-empty do the upsert/removal paths look it up.
        self.sync_frozen(state);
        // A fresh applier (a coding resync's rebuild) holds no records: a member the state no
        // longer holds was a held record lost with the old applier, so it leaves the membership.
        if self.first && !self.frozen.is_empty() {
            self.frozen.retain(|id, _| state.items.contains_key(id));
            self.frozen_res_dirty = true;
        }
        let frozen = !self.frozen.is_empty();
        let hold_frozen = frozen && !self.ov_sabotage.frozen_still_applies;
        let reconcile = std::mem::take(&mut self.reconcile_frozen);
        self.static_render.released = false;
        // Mesh residency first (the lowering draws the resident surfaces): the native receiver
        // applies meshes before it replays commands (`rs_applier.gd` step 3b).
        let t = prof::start();
        let mut mesh_res = std::mem::take(&mut self.meshes);
        mesh_res.sabotage = self.sabotage.mesh;
        // G7o3: a fresh applier lists every id once; a patch borrows the delta's lists. FRZ-HOOK:
        // an unfreeze re-reads every item from the state.
        let all_items: Vec<Id> = if self.first || reconcile {
            state.items.keys().copied().collect()
        } else {
            Vec::new()
        };
        // render-stream/16: a surface applier's items are its rows' reach (surfaces.rs).
        let (surface_ups, surface_rems) = if self.surface.is_some() {
            self.surface_membership(state, delta)
        } else {
            (Vec::new(), Vec::new())
        };
        let mut upserted: &[Id] = if self.surface.is_some() {
            &surface_ups
        } else if self.first || reconcile {
            &all_items
        } else {
            &delta.items_upserted
        };
        // FRZ-HOOK: the removed ids actually dropped. Held items stay (their records are kept);
        // the upsert filter runs after `renamed`, since a rename can re-list upserted items.
        let removed_vec: Vec<Id>;
        let removed: &[Id] = if self.surface.is_some() {
            &surface_rems
        } else if hold_frozen {
            removed_vec = delta
                .items_removed
                .iter()
                .copied()
                .filter(|id| !self.frozen.contains_key(id))
                .collect();
            &removed_vec
        } else {
            &delta.items_removed
        };
        // PM3: a multimesh whose mesh moved re-names the mesh residency of the items drawing it.
        let mut remeshed: Vec<Id> = Vec::new();
        for id in &delta.multimeshes_removed {
            self.mm_mesh.remove(id);
        }
        let mm_ids: Vec<Id> = if self.first {
            state.multimeshes.keys().copied().collect()
        } else {
            delta.multimeshes_upserted.clone()
        };
        for id in mm_ids {
            let mesh = state.multimeshes.get(&id).and_then(|m| m.mesh);
            if self.mm_mesh.insert(id, mesh) != Some(mesh) {
                remeshed.push(id);
            }
        }
        // PM6b: likewise an emitter whose draw pass mesh moved.
        let mut pt_remeshed: Vec<Id> = Vec::new();
        for id in &delta.particles_removed {
            self.pt_mesh.remove(id);
        }
        let pt_ids: Vec<Id> = if self.first {
            state.particles.keys().copied().collect()
        } else {
            delta.particles_upserted.clone()
        };
        for id in pt_ids {
            let mesh = particles_mesh(state, id);
            if self.pt_mesh.insert(id, mesh) != Some(mesh) {
                pt_remeshed.push(id);
            }
        }
        let renamed: Vec<Id>;
        if !self.first && (!remeshed.is_empty() || !pt_remeshed.is_empty()) {
            renamed = state
                .items
                .iter()
                .filter(|(id, it)| {
                    !upserted.contains(id)
                        && self.is_member(**id)
                        && it.commands.list.iter().any(|c| {
                            matches!(c, crate::state::Command::Multimesh { multimesh, .. }
                                if remeshed.contains(multimesh))
                                || matches!(c, crate::state::Command::Particles { particles, .. }
                                    if pt_remeshed.contains(particles))
                        })
                })
                .map(|(id, _)| *id)
                .chain(upserted.iter().copied())
                .collect();
            upserted = &renamed;
        }
        // FRZ-HOOK: filter the held items out of the classify/mesh lists. A new item under a held
        // ancestor (anywhere up its parent chain) is held from its first frame. A fresh applier's
        // first apply (a coding resync's rebuild) has no held records: it draws the members from
        // the state, so the frozen subtree shows the host's state at the resync, and holds them
        // from the next transaction on. `frozen-still-applies` accepts both upserts and removals
        // so the frozen subtree paints the host changes.
        let up_vec: Vec<Id>;
        if hold_frozen {
            let first = self.first;
            let mut free = std::collections::HashSet::new();
            up_vec = upserted
                .iter()
                .copied()
                .filter(|&id| self.held_root(state, id, &mut free).is_none() || first)
                .collect();
            upserted = &up_vec;
        }
        // FRZ-HOOK: keep the held records' textures and meshes resident, so the retention sweep
        // keeps their payloads (`frozen-sweeps` drops them instead: see referenced_payload_hashes).
        // Cached across applies; taken out of `self` while the residency syncs borrow it.
        self.frozen_resources();
        let frozen_res = std::mem::take(&mut self.frozen_res);
        let (frozen_tex, frozen_mesh) = (&frozen_res.0, &frozen_res.1);
        mesh_res.sync(
            state,
            upserted,
            removed,
            self.first,
            frozen_mesh,
            payloads,
            &self.deferred,
        );
        prof::add(prof::MESH_SYNC, t);
        let t = prof::start();
        let mut why = if self.first { Why::FIRST } else { 0 };
        if delta.defaults_changed {
            why |= Why::DEFAULTS;
        }
        // Materials, shaders and canvas textures decide blends and samplers: a real change re-walks.
        for id in &delta.materials_removed {
            if self.materials.remove(id).is_some() {
                why |= Why::MATERIAL;
            }
        }
        for id in &delta.shaders_removed {
            if self.shaders.remove(id).is_some() {
                why |= Why::MATERIAL;
            }
        }
        for id in &delta.textures_removed {
            if self.canvas_textures.remove(id).is_some() {
                why |= Why::MATERIAL;
            }
        }
        let all_mats: Vec<Id> = if self.first {
            state.materials.keys().copied().collect()
        } else {
            Vec::new()
        };
        let mats: &[Id] = if self.first {
            &all_mats
        } else {
            &delta.materials_upserted
        };
        for &id in mats {
            if let Some(m) = state.materials.get(&id) {
                let key = (m.status, m.shader);
                if self.materials.get(&id) != Some(&key) {
                    self.materials.insert(id, key);
                    why |= Why::MATERIAL;
                }
            }
        }
        let all_shs: Vec<Id> = if self.first {
            state.shaders.keys().copied().collect()
        } else {
            Vec::new()
        };
        let shs: &[Id] = if self.first {
            &all_shs
        } else {
            &delta.shaders_upserted
        };
        for &id in shs {
            if let Some(sh) = state.shaders.get(&id) {
                let key = (sh.status, sh.builtin.clone(), sh.hash);
                if self.shaders.get(&id) != Some(&key) {
                    self.shaders.insert(id, key);
                    why |= Why::MATERIAL;
                }
            }
        }
        let all_texs: Vec<Id> = if self.first {
            state.textures.keys().copied().collect()
        } else {
            Vec::new()
        };
        let texs: &[Id] = if self.first {
            &all_texs
        } else {
            &delta.textures_upserted
        };
        for &id in texs {
            if let Some(t) = state.textures.get(&id) {
                // render-stream/16: a proxy's target is what its draws bind (`proxy_hop`), so a
                // re-pointed proxy re-walks like a changed canvas texture.
                if matches!(t.kind, TextureKind::Canvas | TextureKind::Proxy)
                    && self.canvas_textures.get(&id) != Some(t)
                {
                    self.canvas_textures.insert(id, t.clone());
                    why |= Why::MATERIAL;
                }
            }
        }
        // A later wire entry may claim an id previously used by a substitute. Free that
        // substitute before the wire texture uploads into its id, then allocate another id.
        if self.loading_placeholder == LoadingPlaceholder::Preview {
            self.retire_preview_collisions(state);
        }
        let mut resized = self.sync_textures(state, delta, payloads, frozen_tex);
        if self.loading_placeholder == LoadingPlaceholder::Preview {
            resized.extend(self.sync_previews(state, payloads));
        }
        if !self.restore_resized.is_empty() {
            resized.append(&mut self.restore_resized);
            resized.sort_unstable();
            resized.dedup();
        }
        self.frozen_res = frozen_res;
        // G8kb: the kept map after this transaction's residency (restored below, as mesh_res).
        let kept = std::mem::take(&mut self.kept);
        let delivery = self.delivery.clone();
        let previews = std::mem::take(&mut self.preview_gpu);
        let tables = TableView {
            lighting_enabled: self.lighting_enabled,
            state,
            payloads,
            meshes: &mesh_res,
            delivery: &delivery,
            kept: &kept,
            loading_placeholder: self.loading_placeholder,
            previews: &previews,
        };
        if resized
            .iter()
            .any(|&id| !self.lighting_enabled || !self.names.only_for_shading(id))
        {
            why |= Why::TEXTURE_SIZE;
        }
        // G7s: a program registered or replaced decides blends, light modes and bindings.
        let programs_changed = std::mem::take(&mut self.programs_dirty);
        if programs_changed {
            why |= Why::MATERIAL;
            self.programs_changed = true;
        }
        prof::add(prof::TEXTURE_SYNC, t);
        let t = prof::start();
        self.note_shader_refusals(state);
        {
            let named_materials = self.names.named_materials(state);
            // A parameters-only receiver creates no shader programs. Material parameters
            // and locally implemented builtins still participate in the draw.
            let named_shaders = if payloads.parameters_only {
                Default::default()
            } else {
                self.names.named_shaders(state)
            };
            let programs = &self.programs;
            self.material_counts = self.material_residency.apply(
                state,
                delta,
                self.first,
                &named_materials,
                &named_shaders,
                |_, hash| {
                    matches!(
                        programs.get(&hash),
                        Some(ProgramEntry::Refused {
                            reason: "shader-withheld",
                            ..
                        })
                    )
                },
                self.sabotage.stale_param,
            );
        }
        if self.sabotage.stale_param {
            let named = self.names.named_materials(state);
            self.stale_params.retain(|mid, _| named.contains(mid));
            for mid in named {
                if let Some(m) = state.materials.get(&mid) {
                    self.stale_params
                        .entry(mid)
                        .or_insert_with(|| m.params.clone());
                }
            }
        }

        prof::add(prof::MATERIALS, t);
        let t = prof::start();
        let lower0 = prof::get(prof::LOWER);
        // TAG2: removed items leave the override table, and the log when an extension listens.
        // FRZ-HOOK: a held item's removal was filtered out above, so its entry stays.
        if !self.overrides.is_empty() {
            for id in removed {
                self.overrides.remove(id);
            }
        }
        if let Some(log) = self.removed_log.as_mut() {
            log.extend_from_slice(removed);
        }
        // Removed items.
        for id in removed {
            if let Some(rec) = self.items.remove(id) {
                self.items_epoch += 1;
                self.free_rows.extend(rec.rows());
                self.vertex_holes += rec.vcap;
                self.stats.freed += 1;
                why |= Why::ITEM_REMOVED;
            }
            self.back_buffer_items.remove(id);
            self.group_owners.remove(id);
            if self.group_quads.remove(id).is_some() {
                self.vertex_holes += 4;
            }
        }
        // A fresh applier adopts whatever the state holds; FRZ-HOOK: an unfreeze re-reads every
        // item, so the held records that left the state are dropped here too.
        if self.first || reconcile {
            // FRZ-HOOK: the held records of a root still frozen stay (`sync_frozen` kept them).
            let stale: Vec<Id> = self
                .items
                .keys()
                .filter(|id| {
                    !(state.items.contains_key(id) && self.is_member(**id)
                        || hold_frozen && self.frozen.contains_key(id))
                })
                .copied()
                .collect();
            for id in stale {
                if let Some(log) = self.removed_log.as_mut() {
                    log.push(id);
                }
                self.overrides.remove(&id);
                let rec = self.items.remove(&id).unwrap();
                // Released frozen records may still be attached: rebuild the draw list.
                why |= Why::ITEM_REMOVED;
                self.items_epoch += 1;
                self.free_rows.extend(rec.rows());
                self.back_buffer_items.remove(&id);
                self.group_owners.remove(&id);
                if self.group_quads.remove(&id).is_some() {
                    self.vertex_holes += 4;
                }
            }
        }

        // FRZ-HOOK: a held record is (re)built from the state below on a fresh applier's first
        // apply, an unfreeze's reconcile, or under `frozen-still-applies`.
        if frozen && (self.first || reconcile || self.ov_sabotage.frozen_still_applies) {
            self.frozen_res_dirty = true;
        }
        // Upserted items: classify (the ids listed above, before any removal: a fresh applier's
        // stale ids are not in the state).
        let mut moved: Vec<Id> = Vec::new();
        let mut content_walk = false;
        // I4: a re-lowering of a group owner, or one in a group's subtree that changed its rect.
        let mut group_content = false;
        for &id in upserted {
            let Some(it) = state.items.get(&id) else {
                continue;
            };
            if it.canvas_group.is_some() || it.copy_to_backbuffer.is_some() {
                self.back_buffer_items.insert(id);
            } else {
                self.back_buffer_items.remove(&id);
            }
            if it.canvas_group.is_some() {
                self.group_owners.insert(id);
            } else {
                self.group_owners.remove(&id);
            }
            // G7o3: one record lookup per item (two when its content is re-lowered).
            let Some(rec) = self.items.get_mut(&id) else {
                let (lowered, tex_draws, mesh_versions) = self.lower_item(it, &tables);
                self.stats.relowered += 1;
                let row = self.alloc_row();
                let mut rec = ItemRec {
                    row,
                    extra_rows: Vec::new(),
                    baked_region: None,
                    content_version: it.content_version,
                    skin_stale: false,
                    has_commands: !it.commands.list.is_empty(),
                    lowered,
                    vstart: 0,
                    vcap: 0,
                    key: StructKey::of(it),
                    xform: it.xform,
                    modulate: it.modulate,
                    self_modulate: it.self_modulate,
                    tex_draws,
                    mesh_versions,
                    walked: 0,
                    final_xform: geom::IDENTITY,
                    draw_xform: geom::IDENTITY,
                    child_modulate: WHITE,
                    canvas_modulate: WHITE,
                    canvas: 0,
                    unshaded: false,
                    light_only: false,
                    program_bound: false,
                    screen: None,
                    clip_shadow: it.clip,
                    clip_eff: it.clip,
                    scissor: None,
                    on_screen: false,
                    lowered_at: self.serial,
                    attach_at: (0, 0),
                };
                Self::place_vertices(&mut self.list, &mut self.free_rows, &mut rec, &mut self.vertex_holes);
                self.deps
                    .note(id, None, (&rec.lowered, &rec.tex_draws, &rec.mesh_versions));
                self.items.insert(id, rec);
                self.items_epoch += 1;
                self.stats.created += 1;
                self.count_commands(it);
                why |= Why::ITEM_ADDED;
                continue;
            };
            {
                rec.has_commands = !it.commands.list.is_empty();
                let content_changed = rec.content_version != it.content_version;
                {
                    // clip-before-clear's model (fixtures/gate3/make_expected.py
                    // `receiver_clip`): a wire change sets the clip, a content change clears it.
                    let before = rec.clip_eff;
                    if it.clip != rec.clip_shadow {
                        rec.clip_shadow = it.clip;
                        rec.clip_eff = it.clip;
                    }
                    if content_changed {
                        rec.clip_eff = false;
                    }
                    if self.sabotage.clip_before_clear && rec.clip_eff != before {
                        why |= Why::ORDER_KEY;
                    }
                }
                // The order key and the transform (neither depends on the content).
                if !rec.key.matches(it) {
                    rec.key = StructKey::of(it);
                    why |= Why::ORDER_KEY;
                }
                if rec.xform != it.xform
                    || rec.modulate != it.modulate
                    || rec.self_modulate != it.self_modulate
                {
                    rec.xform = it.xform;
                    rec.modulate = it.modulate;
                    rec.self_modulate = it.self_modulate;
                    moved.push(id);
                }
                if content_changed
                    || rec.skin_stale
                    || (rec.lowered.skinnable
                        && rec.lowered.skin.map(|(id, _)| id) != it.skeleton)
                {
                    self.count_commands(it);
                    let (lowered, tex_draws, mesh_versions) = self.lower_item(it, &tables);
                    self.stats.relowered += 1;
                    let rec = self.items.get_mut(&id).unwrap();
                    if content_needs_walk(&self.viewport, self.walk_serial, it, rec, &lowered) {
                        content_walk = true;
                    }
                    if !group_content
                        && relowering_reaches_group(
                            &self.group_owners,
                            state,
                            it,
                            &rec.lowered,
                            &lowered,
                        )
                    {
                        group_content = true;
                    }
                    // Any other change of shape needs only the index buffer and draw table
                    // re-assembled; the same shape is rewritten in place.
                    let same = lowered.same_shape(&rec.lowered);
                    rec.lowered_at = self.serial;
                    self.deps
                        .note(id, Some(rec), (&lowered, &tex_draws, &mesh_versions));
                    Self::install_lowering(&mut self.spare, rec, lowered, tex_draws, mesh_versions);
                    self.items_epoch += 1;
                    rec.content_version = it.content_version;
                    let moved_range =
                        Self::place_vertices(&mut self.list, &mut self.free_rows, rec, &mut self.vertex_holes);
                    Self::sync_row_flags(&mut self.list, rec, self.walk_serial, &mut self.stats);
                    if same && !moved_range {
                        self.stats.relowered_in_place += 1;
                        if !self.list.item_lighting.is_empty() {
                            self.light_index.moved.insert(id);
                        }
                    } else {
                        why |= Why::CONTENT_SHAPE;
                    }
                }
            }
        }

        prof::add(prof::CLASSIFY, t);
        prof::sub(prof::CLASSIFY, prof::get(prof::LOWER) - lower0);
        let t = prof::start();
        let lower0 = prof::get(prof::LOWER);
        // Dependencies: texture draw states and mesh versions an existing lowering used, and
        // meshes whose resident geometry changed.
        let check_skin = !self.deps.skinned.is_empty()
            && (!delta.skeletons_upserted.is_empty()
                || !delta.skeletons_removed.is_empty()
                || !delta.items_upserted.is_empty());
        let membership_changed = payloads.particles.membership != self.pt_membership;
        let dep_mesh_changed = check_skin
            || !delta.meshes_upserted.is_empty()
            || !delta.meshes_removed.is_empty()
            || !mesh_res.changed.is_empty()
            || !delta.multimeshes_upserted.is_empty()
            || !delta.multimeshes_removed.is_empty()
            || !delta.particles_upserted.is_empty()
            || !delta.particles_removed.is_empty()
            || membership_changed
            || reconcile;
        self.pt_membership = payloads.particles.membership;
        // A texture-table change can turn a skipped draw white without changing residency.
        let dep_texture_changed =
            !delta.textures_upserted.is_empty() || !delta.textures_removed.is_empty();
        // Loading substitutes can also change through diffuse or proxy repoints.
        let refresh_loading_deps =
            dep_texture_changed && self.loading_placeholder != LoadingPlaceholder::White;
        let book_dirty = self
            .flipbooks
            .as_mut()
            .map_or_else(Vec::new, |books| std::mem::take(&mut books.dirty));
        let follow_texture_links = !self.sabotage.canvas_texture_deps_dropped;
        if dep_texture_changed || !resized.is_empty() || dep_mesh_changed || !book_dirty.is_empty()
        {
            let serial = self.serial;
            self.deps.maybe_rebuild(&self.items);
            // PH2: the dependents of what changed (`DepIndex`), else (the oracle) every item; each
            // checked with the same test. A released item was not checked while a picture held it,
            // and what changed since is not known any more.
            let scan_all = self.always_scan_dependencies || reconcile;
            let candidates: Option<Vec<Id>> = (!scan_all).then(|| {
                let d = &mut self.deps;
                let mut c: Vec<Id> = Vec::new();
                if !self.skip_dep_textures {
                    for t in resized
                        .iter()
                        .chain(&delta.textures_upserted)
                        .chain(&delta.textures_removed)
                    {
                        if let Some(users) = d.tex.get(t) {
                            c.extend_from_slice(users);
                        }
                    }
                }
                for m in delta
                    .meshes_upserted
                    .iter()
                    .chain(&delta.meshes_removed)
                    .chain(&mesh_res.changed)
                {
                    if let Some(users) = d.mesh.get(m) {
                        c.extend_from_slice(users);
                    }
                }
                if !delta.meshes_upserted.is_empty()
                    || !delta.meshes_removed.is_empty()
                    || !mesh_res.changed.is_empty()
                    || !delta.multimeshes_upserted.is_empty()
                    || !delta.multimeshes_removed.is_empty()
                    || !delta.particles_upserted.is_empty()
                    || !delta.particles_removed.is_empty()
                    || membership_changed
                {
                    c.extend_from_slice(&d.instanced);
                }
                if check_skin {
                    c.extend_from_slice(&d.skinned);
                }
                c.sort_unstable();
                c.dedup();
                c
            });
            let items = &self.items;
            let listed: Box<dyn Iterator<Item = (&Id, &ItemRec)>> = match &candidates {
                Some(c) => Box::new(c.iter().filter_map(|id| items.get_key_value(id))),
                None => Box::new(items.iter()),
            };
            let listed: Box<dyn Iterator<Item = (&Id, &ItemRec)>> = if static_active {
                Box::new(listed.filter(|(id, _)| !self.static_holds(**id)))
            } else {
                listed
            };
            let mut stale: Vec<Id> = listed
                .filter(|(_, rec)| rec.lowered_at != serial)
                .filter(|(id, rec)| {
                    (check_skin && state.items.get(id).is_some_and(|it| {
                        skin::changed(state, delta, it, &rec.lowered)
                    })) || rec.tex_draws.iter().any(|(t, draw)| {
                        if resized.contains(t) || lower::Tables::texture_draw(&tables, *t) != *draw {
                            return true;
                        }
                        if delta.textures_upserted.binary_search(t).is_ok() {
                            // A repoint can preserve drawability. Install the new dependencies now
                            // so the next change to the sampled texture reaches this item.
                            return refresh_loading_deps
                                || (follow_texture_links
                                    && texture_links(state, *t).into_iter().flatten().any(
                                        |dep| !rec.tex_draws.iter().any(|(id, _)| *id == dep),
                                    ));
                        }
                        refresh_loading_deps && delta.textures_removed.contains(t)
                    }) || rec.mesh_versions.iter().any(|(m, v)| {
                        state.meshes.get(m).map(|e| e.version).unwrap_or(-1) != *v
                            || mesh_res.changed.contains(m)
                    }) || rec
                        .lowered
                        .multimesh_deps
                        .iter()
                        .any(|(m, k)| lower::Tables::multimesh_key(&tables, *m) != Some(*k))
                        || rec
                            .lowered
                            .particles_deps
                            .iter()
                            .any(|(p, k)| lower::Tables::particles_key(&tables, *p) != Some(*k))
                })
                .map(|(id, _)| *id)
                .collect();
            if !book_dirty.is_empty() {
                stale.extend(book_dirty.into_iter().filter(|id| {
                    items.get(id).is_some_and(|rec| rec.lowered_at != serial)
                        && !(hold_frozen && self.frozen.contains_key(id))
                        && !(static_active && self.static_holds(*id))
                }));
                stale.sort_unstable();
                stale.dedup();
            }
            for id in stale {
                let Some(it) = state.items.get(&id) else {
                    continue;
                };
                if frozen && self.frozen.contains_key(&id) {
                    // Refresh resources only while the host still has both the held
                    // commands and the pose. Unfreeze reconciles even on an empty delta.
                    if hold_frozen {
                        let rec = self.items.get_mut(&id).unwrap();
                        if check_skin && skin::changed(state, delta, it, &rec.lowered) {
                            rec.skin_stale = true;
                        }
                        if rec.skin_stale || it.content_version != rec.content_version {
                            continue;
                        }
                    }
                    self.frozen_res_dirty = true;
                }
                let (lowered, tex_draws, mesh_versions) = self.lower_item(it, &tables);
                self.stats.relowered += 1;
                // G7o2: a dependency's new geometry or texel size re-lowers like a content change
                // (in place when the shape holds, else re-assembled); only what the walk reads
                // of the content re-walks (`content_needs_walk`).
                let rec = self.items.get_mut(&id).unwrap();
                if content_needs_walk(&self.viewport, self.walk_serial, it, rec, &lowered) {
                    content_walk = true;
                    why |= Why::DEPENDENCY;
                }
                if !group_content
                    && relowering_reaches_group(
                        &self.group_owners,
                        state,
                        it,
                        &rec.lowered,
                        &lowered,
                    )
                {
                    group_content = true;
                }
                let same = lowered.same_shape(&rec.lowered);
                rec.lowered_at = self.serial;
                self.deps
                    .note(id, Some(rec), (&lowered, &tex_draws, &mesh_versions));
                Self::install_lowering(&mut self.spare, rec, lowered, tex_draws, mesh_versions);
                self.items_epoch += 1;
                let moved_range = Self::place_vertices(&mut self.list, &mut self.free_rows, rec, &mut self.vertex_holes);
                Self::sync_row_flags(&mut self.list, rec, self.walk_serial, &mut self.stats);
                if same && !moved_range {
                    self.stats.relowered_in_place += 1;
                    if !self.list.item_lighting.is_empty() {
                        self.light_index.moved.insert(id);
                    }
                } else {
                    why |= Why::CONTENT_SHAPE;
                }
            }
        }
        self.preview_gpu = previews;
        prof::add(prof::DEPENDENCY, t);
        prof::sub(prof::DEPENDENCY, prof::get(prof::LOWER) - lower0);
        let t = prof::start();
        // Canvases: order facts re-walk; a transform or modulate change moves the canvas's rows.
        let mut moved_canvases: Vec<Id> = Vec::new();
        for id in &delta.canvases_removed {
            if self.canvases.remove(id).is_some() {
                self.stats.freed += 1;
                why |= Why::CANVAS;
            }
        }
        let all_cans: Vec<Id> = if self.first {
            state.canvases.keys().copied().collect()
        } else {
            Vec::new()
        };
        let cans: &[Id] = if self.first {
            &all_cans
        } else {
            &delta.canvases_upserted
        };
        for &id in cans {
            let Some(c) = state.canvases.get(&id) else {
                continue;
            };
            // A surface applier follows only the canvases its rows name.
            if !self.draws_canvas(id) {
                continue;
            }
            if !c.root {
                // rs_applier.gd `_apply_canvas`: an attach or a remove is one call; an attached
                // canvas whose (layer, sublayer) differs from what was last set (a fresh attach
                // starts at (0, 0), rv.cpp:1264-1266) is one stacking set.
                let old = self.canvases.get(&id);
                let was = old.is_some_and(|o| o.attached);
                if c.attached != was {
                    self.stats.canvas_attach += 1;
                }
                let prior = match old {
                    Some(o) if was => (o.layer, o.sublayer),
                    _ => (0, 0),
                };
                if c.attached
                    && (c.layer, c.sublayer) != prior
                    && !self.sabotage.ignore_canvas_stacking
                {
                    self.stats.canvas_stacking_sets += 1;
                }
            }
            match self.canvases.get(&id) {
                Some(old) if old == c => {}
                Some(old)
                    if old.attached == c.attached
                        && old.layer == c.layer
                        && old.sublayer == c.sublayer
                        && old.items == c.items
                        && old.root == c.root =>
                {
                    moved_canvases.push(id);
                    self.canvases.insert(id, c.clone());
                }
                _ => {
                    if self.canvases.insert(id, c.clone()).is_none() && !c.root {
                        self.stats.created += 1;
                        self.stats.canvases_created += 1;
                    }
                    why |= Why::CANVAS;
                }
            }
        }

        if self.vertex_holes as usize > self.list.vertices.len() / 2 && self.vertex_holes > 4096 {
            self.compact();
            why |= Why::COMPACT;
        }

        // Content changes of shape alone keep the walk's results (attach list, rows): only the
        // index buffer and the draw table are re-assembled (G7a's incremental structural apply).
        // TAG2: a table changed since it was last composed: its subtrees move with this
        // transaction's. Changes to visibility, clip outsets or raise require a walk.
        let ov_changed = std::mem::take(&mut self.ov_changed);
        if std::mem::take(&mut self.ov_walk) {
            why |= Why::OVERRIDE;
        }
        if self.census_text {
            self.force_walk = true;
        }
        // A move or a same-shape content edit normally reuses the attachment list.
        // Rebuild it when a plain fallback starts or stops covering the viewport.
        if payloads.parameters_only && self.surface.is_none() {
            let vp = self.viewport;
            let changed = self.withheld_fills.update(
                state,
                self.first || reconcile || delta.full,
                delta.items_upserted.iter().chain(&delta.items_removed).copied(),
                [vp.width, vp.height],
                vp.global_xform,
            );
            self.force_walk |= !changed.is_empty();
        }
        let sampler_resources_changed = !resized.is_empty()
            || !self.account.uploads.is_empty()
            || dep_texture_changed;
        self.refresh_opaque_shader_rects(state, delta, sampler_resources_changed, programs_changed);
        if std::mem::take(&mut self.force_walk) {
            why |= Why::CANVAS;
        }
        let mut walk = why & !Why::CONTENT_SHAPE != 0 || content_walk || self.always_walk;
        if !walk && self.has_removed_frozen_members(state) {
            why |= Why::MOVE_FALLBACK;
            walk = true;
        }
        if !walk && self.back_buffer_always_walks && !self.back_buffer_items.is_empty() {
            why |= Why::BACK_BUFFER;
            walk = true;
        }
        if !walk {
            // Rows only: a moved canvas moves its top-level items' subtrees.
            let mut roots: Vec<Id> = Vec::new();
            for c in &moved_canvases {
                if let Some(canvas) = state.canvases.get(c) {
                    roots.extend(canvas.items.iter().copied());
                }
            }
            roots.extend(moved);
            roots.extend(ov_changed);
            // I4: what a canvas group's walk results read moved or changed rect.
            if group_content || moves_reach_group(&self.group_owners, state, &roots) {
                why |= Why::BACK_BUFFER;
                walk = true;
                roots.clear();
            }
            self.move_attach = false;
            self.in_apply = true;
            for id in roots {
                if !self.move_subtree(state, id) {
                    // A clip or the alpha cut changed with the move: fall back to the walk.
                    why |= Why::MOVE_FALLBACK;
                    walk = true;
                    break;
                }
            }
            self.in_apply = false;
            if !walk && std::mem::take(&mut self.move_attach) {
                why |= Why::MOVE_ATTACH;
            }
        }
        prof::add(prof::CLASSIFY, t);
        self.stats.why = why;
        self.stats.back_buffer_items = self.back_buffer_items.len() as u32;
        let mut assembled = walk || why != 0;
        if assembled {
            #[cfg(not(target_arch = "wasm32"))]
            let t0 = std::time::Instant::now();
            let t = prof::start();
            if walk {
                self.walk(state);
            } else {
                self.stats.reassembled = true;
            }
            prof::add(prof::WALK, t);
            #[cfg(not(target_arch = "wasm32"))]
            let t1 = std::time::Instant::now();
            let t = prof::start();
            if self.loading_placeholder != LoadingPlaceholder::White {
                self.refresh_bindings(state, delta, &resized, payloads);
            }
            self.assemble(state, payloads);
            prof::add(prof::ASSEMBLE, t);
            #[cfg(not(target_arch = "wasm32"))]
            {
                self.stats.walk_us = (t1 - t0).as_secs_f64() * 1e6;
                self.stats.assemble_us = t1.elapsed().as_secs_f64() * 1e6;
            }
        }
        let t = prof::start();
        if self.loading_placeholder == LoadingPlaceholder::White {
            self.refresh_bindings(state, delta, &resized, payloads);
        } else if !assembled && self.refresh_bindings(state, delta, &resized, payloads) {
            self.assemble(state, payloads);
            assembled = true;
            self.stats.reassembled = true;
        }
        if std::mem::take(&mut self.lower_changed) {
            self.assemble(state, payloads);
            assembled = true;
            self.stats.reassembled = true;
        }
        if !assembled && self.lighting_enabled && (!state.lights.is_empty() || !self.list.lights.is_empty()) {
            let maps = sampler_resources_changed;
            if maps
                || self.light_resized(state)
                || !self.light_index.moved.is_empty()
                || !delta.lights_upserted.is_empty()
                || !delta.lights_removed.is_empty()
                || !delta.canvases_upserted.is_empty()
            {
                self.write_lighting(state, false, maps, payloads);
            }
        }
        prof::add(prof::BINDINGS, t);
        self.write_instances(state, payloads);
        self.first = false;
        self.meshes = mesh_res;
        self.kept = kept;
        if static_active {
            if std::mem::take(&mut self.static_render.environment_invalidated)
                || self.static_range_invalidated(state)
            {
                self.static_render.reentry = true;
                // The root has taken the changes; the viewports, which follow it, have not.
                if !state.viewports.is_empty() && self.static_render.reentry_delta.is_none() {
                    self.static_render.reentry_delta = Some(delta.clone());
                }
                self.apply(state, &TxDelta::default(), payloads);
                self.static_render.reentry = false;
                return &self.stats;
            }
            assembled |= self.bake_static(state, payloads);
        }
        // The frame's rows, vertices and instances are final: the cover walk reads them, and the
        // dirty ranges (before they are merged across gaps) for what it remembers.
        let culled_changed = self.request_cover(assembled);
        if !self.cover.deferred {
            self.coalesce_dirty();
        }
        self.stats.vertex_count = self.list.vertices.len() as u32;
        self.stats.index_count = self.list.indices.len() as u32;
        if !self.cover.deferred {
            self.stats.emitted_draws = self.list.draws.len() as u32;
            // G7o4: only `assemble` and the cover walk write the draws, so the merged count is kept
            // until one of them changes them.
            if assembled || culled_changed || self.expected_calls.is_none() {
                self.expected_calls = Some(self.list.merged_draw_count() as u32);
            }
            self.stats.expected_calls = self.expected_calls.unwrap_or(0);
        }
        // render-stream/16: the surfaces this frame reaches (nothing without a viewport).
        if self.surface.is_none() && (self.surfaces.is_some() || !state.viewports.is_empty()) {
            self.settle_cover_for_surfaces();
            // Each surface applier's apply adds to the same phases as the root's.
            let held = self.static_render.reentry_delta.take();
            self.apply_surfaces(state, held.as_ref().unwrap_or(delta), payloads);
        }
        &self.stats
    }
}

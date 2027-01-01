//! Item application, command replay and disposal.

use super::*;

/// Account for a draw whose texture has no RID. One still being prepared by the host is loading:
/// neither an unsupported command nor a skipped one. Its upload replays the item.
fn skip_textured(
    item: Id,
    name: String,
    reason: &'static str,
    c: &mut Counters,
    unsupported: &mut Vec<UnsupportedCommand>,
) {
    if reason != TEXTURE_AWAITED {
        c.skipped += 1;
        unsupported.push(UnsupportedCommand { item, name, reason });
    }
}

impl Planner {

    // One applier step over the resolved state and the run's sinks: grouping them would only add a
    // per-item struct on the hot path.
    #[allow(clippy::too_many_arguments)]
    pub(super) fn apply_item(
        &mut self,
        st: &ResolvedState,
        id: Id,
        is_new: bool,
        force_content: bool,
        ops: &mut OpBuf,
        c: &mut Counters,
        unsupported: &mut Vec<UnsupportedCommand>,
    ) {
        let wire = &st.items[&id];
        let sab = self.sab;
        let visible = wire.visible && !self.skip_readers.as_ref().is_some_and(|s| s.hidden.contains_key(&id));
        let me = self.items.get_mut(&id).unwrap();
        let rid = RidRef::Item(me.handle);
        if is_new || !feq(&wire.xform, &me.xform) {
            ops.op(Op::ItemSetTransform, 1);
            ops.rid(rid);
            ops.fs(&wire.xform);
            me.xform = wire.xform;
        }
        if is_new || !feq(&wire.modulate, &me.modulate) {
            ops.op(Op::ItemSetModulate, 1);
            ops.rid(rid);
            ops.fs(&wire.modulate);
            me.modulate = wire.modulate;
        }
        if is_new || !feq(&wire.self_modulate, &me.self_modulate) {
            ops.op(Op::ItemSetSelfModulate, 1);
            ops.rid(rid);
            ops.fs(&wire.self_modulate);
            me.self_modulate = wire.self_modulate;
        }
        if is_new || visible != me.visible {
            ops.op(Op::ItemSetVisible, 1);
            ops.rid(rid);
            ops.b(visible);
            me.visible = visible;
        }
        let apply_clip = |me: &mut ItemM, ops: &mut OpBuf| {
            if is_new || wire.clip != me.clip {
                ops.op(Op::ItemSetClip, 1);
                ops.rid(rid);
                ops.b(if sab.ignore_clip { false } else { wire.clip });
                me.clip = wire.clip;
            }
        };
        if sab.clip_before_clear {
            apply_clip(me, ops);
        }
        if is_new
            || wire.custom_rect != me.custom_rect
            || !feq(&wire.custom_rect_rect, &me.custom_rect_floats)
        {
            ops.op(Op::ItemSetCustomRect, 1);
            ops.rid(rid);
            ops.b(wire.custom_rect);
            ops.fs(&wire.custom_rect_rect);
            me.custom_rect = wire.custom_rect;
            me.custom_rect_floats = wire.custom_rect_rect;
        }
        let layer = wire.visibility_layer as i64;
        if is_new || layer != me.visibility_layer {
            ops.op(Op::ItemSetVisibilityLayer, 1);
            ops.rid(rid);
            ops.i64(layer);
            me.visibility_layer = layer;
        }
        if is_new || wire.z_index != me.z_index {
            ops.op(Op::ItemSetZIndex, 1);
            ops.rid(rid);
            ops.i64(wire.z_index);
            me.z_index = wire.z_index;
        }
        if is_new || wire.z_relative != me.z_relative {
            ops.op(Op::ItemSetZRelative, 1);
            ops.rid(rid);
            ops.b(wire.z_relative);
            me.z_relative = wire.z_relative;
        }
        if is_new || wire.behind != me.behind {
            ops.op(Op::ItemSetDrawBehindParent, 1);
            ops.rid(rid);
            ops.b(wire.behind);
            me.behind = wire.behind;
        }
        if is_new || wire.draw_index != me.draw_index {
            ops.op(Op::ItemSetDrawIndex, 1);
            ops.rid(rid);
            ops.i64(wire.draw_index);
            me.draw_index = wire.draw_index;
        }
        if wire.texture_filter != me.texture_filter {
            ops.op(Op::ItemSetDefaultFilter, 1);
            ops.rid(rid);
            ops.u(filter_index(wire.texture_filter));
            me.texture_filter = wire.texture_filter;
        }
        if wire.texture_repeat != me.texture_repeat {
            ops.op(Op::ItemSetDefaultRepeat, 1);
            ops.rid(rid);
            ops.u(repeat_index(wire.texture_repeat));
            me.texture_repeat = wire.texture_repeat;
        }
        // _apply_item_material
        let mut material_rid: Option<u32> = None;
        let mut reason = "";
        if let Some(m) = wire.material {
            if let Some(mm) = self.materials.get(&m) {
                material_rid = Some(mm.handle);
            } else if st.materials.contains_key(&m) {
                reason = "unsupported-material";
            } else {
                reason = "unknown-material";
            }
        }
        let instance: Vec<(Vt, ParamKey)> = wire
            .instance_params
            .iter()
            .map(|p| self.param(st, p))
            .collect();
        let me = self.items.get_mut(&id).unwrap();
        let wire_changed = wire.material != me.material_wire;
        if !reason.is_empty() && wire_changed {
            unsupported.push(UnsupportedCommand {
                item: id,
                name: "canvas_item_set_material".into(),
                reason,
            });
        }
        me.material_wire = wire.material;
        if material_rid != me.material_rid {
            if !sab.ignore_material {
                ops.op(Op::ItemSetMaterial, 1);
                ops.rid(rid);
                ops.rid(material_rid.map(RidRef::Material).unwrap_or(RidRef::None));
                c.material_sets += 1;
            }
            me.material_rid = material_rid;
        }
        if wire.use_parent_material != me.use_parent_material {
            ops.op(Op::ItemSetUseParentMaterial, 1);
            ops.rid(rid);
            ops.b(wire.use_parent_material);
            me.use_parent_material = wire.use_parent_material;
            c.use_parent_material_sets += 1;
        }
        let mut wanted: BTreeSet<&str> = BTreeSet::new();
        for (p, (variant, key)) in wire.instance_params.iter().zip(instance) {
            wanted.insert(&p.name);
            if let Some(entry) = me.instance_params.iter_mut().find(|x| x.0 == p.name) {
                if entry.1 == key {
                    continue;
                }
                entry.1 = key;
            } else {
                me.instance_params.push((p.name.clone(), key));
            }
            ops.op(Op::ItemSetInstanceParam, 1);
            ops.rid(rid);
            ops.bytes(p.name.as_bytes());
            ops.bytes(&variant.out);
            c.instance_param_sets += 1;
        }
        let stale: Vec<Box<str>> = me
            .instance_params
            .iter()
            .filter(|x| !wanted.contains(&*x.0))
            .map(|x| x.0.clone())
            .collect();
        for name in stale {
            ops.op(Op::ItemSetInstanceParam, 1);
            ops.rid(rid);
            ops.bytes(name.as_bytes());
            ops.bytes(&[crate::vt::T_NIL]);
            me.instance_params.retain(|x| x.0 != name);
            c.instance_param_sets += 1;
        }

        // CG1: re-issue the item's back-buffer state whenever it
        // differs from what this receiver last set; its own Godot does the rest.
        let me = self.items.get_mut(&id).unwrap();
        let group = if !sab.drop_canvas_group {
            wire.canvas_group
        } else {
            None
        };
        if !canvas_group_eq(&group, &me.canvas_group) {
            // RS's defaults for a disabled call (the engine frees the state, the rest is unused).
            let (mode, clear_margin, fit_empty, fit_margin, blur_mipmaps) = match &group {
                Some(g) => (
                    g.mode_value(),
                    g.clear_margin,
                    g.fit_empty,
                    g.fit_margin,
                    g.blur_mipmaps,
                ),
                None => (0, 5.0, false, 0.0, false),
            };
            ops.op(Op::ItemSetCanvasGroupMode, 1);
            ops.rid(rid);
            ops.i64(mode);
            ops.f(clear_margin);
            ops.b(fit_empty);
            ops.f(fit_margin);
            ops.b(blur_mipmaps);
            me.canvas_group = group;
            c.canvas_group_sets += 1;
        }
        let mut copy = wire.copy_to_backbuffer.map(|rect| {
            if sab.full_backbuffer_copy {
                [0.0; 4]
            } else {
                rect
            }
        });
        // P3-ST's `screen-copy-per-reader` sabotage: a full-target copy on each item whose own
        // material reads the screen, only where the wire sets no copy of its own.
        if sab.screen_copy_per_reader && copy.is_none() {
            let reads_screen = wire
                .material
                .and_then(|m| st.materials.get(&m))
                .and_then(|m| m.shader)
                .and_then(|s| st.shaders.get(&s))
                .is_some_and(|s| s.uses.contains(&ShaderUse::ScreenTexture));
            if reads_screen {
                copy = Some([0.0; 4]);
            }
        }
        if !rect_bits_eq(&copy, &me.copy_to_backbuffer) {
            ops.op(Op::ItemSetCopyToBackbuffer, 1);
            ops.rid(rid);
            ops.b(copy.is_some());
            ops.fs(&copy.unwrap_or([0.0; 4]));
            me.copy_to_backbuffer = copy;
            c.backbuffer_copy_sets += 1;
        }

        // UIT: re-issue the item's identity flag whenever it
        // differs from what this receiver last set (a fresh RS item starts false); its own Godot
        // then draws the item with the canvas transform alone, as the host's did.
        let identity = wire.use_identity_transform && !sab.ignore_identity_transform;
        if identity != me.use_identity_transform {
            ops.op(Op::ItemSetUseIdentityTransform, 1);
            ops.rid(rid);
            ops.b(identity);
            me.use_identity_transform = identity;
        }

        // P3-ST: a refused screen reader draws nothing (drawn plain it would cover what it reads).
        let screen_skip = self.refused_screen_reader(st, id) || self.withheld_fills.contains(id);
        let skip_changed = screen_skip != self.items[&id].screen_skip;
        self.items.get_mut(&id).unwrap().screen_skip = screen_skip;
        let me_version = self.items[&id].content_version;
        if is_new || force_content || skip_changed || wire.content_version != me_version {
            if !is_new {
                ops.op(Op::ItemClear, 1);
                ops.rid(rid);
                if !sab.clip_before_clear {
                    self.items.get_mut(&id).unwrap().clip = false;
                }
            }
            // G8kf: forget the textures the last replay skipped, replay, remember the new ones.
            for tex in std::mem::take(&mut self.items.get_mut(&id).unwrap().skipped_tex) {
                if let Some(set) = self.skipped_items.get_mut(&tex) {
                    set.remove(&id);
                    if set.is_empty() {
                        self.skipped_items.remove(&tex);
                    }
                }
            }
            self.tex_skips.borrow_mut().clear();
            if !screen_skip {
                let before = ops.rs_calls;
                self.replay(st, id, rid, &wire.commands, ops, c, unsupported);
                // Godot drops the canvas group of an owner without commands and draws its children
                // unmasked. A command that draws nothing keeps them behind an empty mask. Every
                // item gets it: a group may come later, with no replay.
                if self.omit_missing && ops.rs_calls == before && self.omits_a_draw(st, wire) {
                    ops.op(Op::AddSetTransform, 1);
                    ops.rid(rid);
                    ops.fs(&IDENTITY);
                }
            }
            let mut skipped: Vec<Id> = std::mem::take(&mut *self.tex_skips.borrow_mut());
            skipped.sort_unstable();
            skipped.dedup();
            for tex in &skipped {
                self.skipped_items.entry(*tex).or_default().insert(id);
            }
            let me = self.items.get_mut(&id).unwrap();
            me.skipped_tex = skipped;
            me.content_version = wire.content_version;
        }
        if !sab.clip_before_clear {
            let me = self.items.get_mut(&id).unwrap();
            apply_clip(me, ops);
        }
    }

    /// P3-ST: whether `id`'s effective material (its own, or an ancestor's while
    /// `use_parent_material` holds) is one this receiver did not create -- refused on the wire --
    /// and its shader reads the screen texture.
    fn refused_screen_reader(&self, st: &ResolvedState, id: Id) -> bool {
        let mut item = &st.items[&id];
        let mut hops = 0;
        while item.use_parent_material && hops < 4096 {
            match item.parent.as_ref() {
                Some(p) if p.kind == ParentKind::Item => match st.items.get(&p.id) {
                    Some(parent) => item = parent,
                    None => break,
                },
                _ => break,
            }
            hops += 1;
        }
        let Some(mid) = item.material else {
            return false;
        };
        let Some(m) = st.materials.get(&mid) else {
            return false;
        };
        let Some((sid, shader)) = m.shader.and_then(|s| st.shaders.get(&s).map(|e| (s, e))) else {
            return false;
        };
        if !shader.uses.contains(&ShaderUse::ScreenTexture) {
            return false;
        }
        // Refused: the material or its shader is unsupported on the wire, or this receiver made
        // no code for it (a withheld shader without the library).
        m.status != EntryStatus::Ok
            || shader.status != EntryStatus::Ok
            || !self.materials.contains_key(&mid)
            || self.shaders.get(&sid).is_none_or(|x| x.hash.is_none())
    }

    #[allow(clippy::too_many_arguments)]
    fn replay(
        &self,
        st: &ResolvedState,
        id: Id,
        rid: RidRef,
        cmds: &Commands,
        ops: &mut OpBuf,
        c: &mut Counters,
        unsupported: &mut Vec<UnsupportedCommand>,
    ) {
        let sab = self.sab;
        for cmd in &cmds.list {
            let op_name = cmd.op();
            match cmd {
                Command::Rect { aa, rect, color } => {
                    ops.op(Op::AddRect, 1);
                    ops.rid(rid);
                    ops.fs(rect);
                    ops.fs(color);
                    ops.b(*aa);
                    c.replayed += 1;
                }
                Command::TextureRect {
                    tex,
                    tile,
                    transpose,
                    rect,
                    modulate,
                } => {
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        skip_textured(id, format!("canvas_item_{op_name}"), reason, c, unsupported);
                        continue;
                    }
                    ops.op(Op::AddTextureRect, 1);
                    ops.rid(rid);
                    ops.fs(rect);
                    ops.rid(t);
                    ops.b(*tile);
                    ops.fs(modulate);
                    ops.b(*transpose);
                    c.replayed += 1;
                }
                Command::TextureRectRegion {
                    tex,
                    transpose,
                    clip_uv,
                    rect,
                    src,
                    modulate,
                } => {
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        skip_textured(id, format!("canvas_item_{op_name}"), reason, c, unsupported);
                        continue;
                    }
                    ops.op(Op::AddTextureRectRegion, 1);
                    ops.rid(rid);
                    ops.fs(rect);
                    ops.rid(t);
                    ops.fs(src);
                    ops.fs(modulate);
                    ops.b(*transpose);
                    ops.b(*clip_uv);
                    c.replayed += 1;
                }
                Command::MsdfTextureRectRegion {
                    tex,
                    outline,
                    rect,
                    src,
                    modulate,
                    px_range,
                    scale,
                } => {
                    if sab.drop_msdf {
                        continue;
                    }
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        skip_textured(id, format!("canvas_item_{op_name}"), reason, c, unsupported);
                        continue;
                    }
                    ops.op(Op::AddMsdfTextureRectRegion, 1);
                    ops.rid(rid);
                    ops.fs(rect);
                    ops.rid(t);
                    ops.fs(src);
                    ops.fs(modulate);
                    ops.i64(*outline);
                    ops.f(*px_range);
                    ops.f(*scale);
                    c.replayed += 1;
                    c.msdf += 1;
                }
                Command::Line { .. }
                | Command::Polyline { .. }
                | Command::Multiline { .. }
                | Command::Circle { .. }
                | Command::Primitive { .. }
                | Command::Polygon { .. }
                | Command::TriangleArray { .. }
                | Command::NinePatch { .. }
                | Command::SetTransform { .. }
                | Command::ClipIgnore { .. } => {
                    if matches!(cmd, Command::SetTransform { .. }) && sab.ignore_set_transform {
                        continue;
                    }
                    if matches!(cmd, Command::ClipIgnore { .. }) && sab.ignore_clip_ignore {
                        continue;
                    }
                    let mut geometry_tex = RidRef::None;
                    let textured = matches!(
                        cmd,
                        Command::Primitive { .. }
                            | Command::Polygon { .. }
                            | Command::TriangleArray { .. }
                            | Command::NinePatch { .. }
                    );
                    if textured {
                        let (ok, t, reason) = self.texture_for(st, cmd.tex());
                        if !ok {
                            skip_textured(
                                id, format!("canvas_item_{op_name}"), reason, c, unsupported,
                            );
                            continue;
                        }
                        geometry_tex = t;
                    }
                    replay_geometry(ops, rid, cmd, cmds, geometry_tex, sab);
                    c.replayed += 1;
                    c.geometry += 1;
                }
                Command::Mesh {
                    mesh,
                    tex,
                    transform,
                    modulate,
                } => {
                    let reason = match st.meshes.get(mesh) {
                        None => "unknown-mesh",
                        Some(m) if m.status == EntryStatus::Freed => "mesh-freed",
                        Some(m) if m.status != EntryStatus::Ok => "unsupported-mesh",
                        Some(_) if self.mesh_omitted(*mesh) => continue,
                        Some(_) if !self.meshes.contains_key(mesh) => "mesh-not-resident",
                        Some(_) => "",
                    };
                    if !reason.is_empty() {
                        c.skipped_mesh += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_mesh".into(),
                            reason,
                        });
                        continue;
                    }
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        skip_textured(id, "canvas_item_add_mesh".into(), reason, c, unsupported);
                        continue;
                    }
                    ops.op(Op::AddMesh, 1);
                    ops.rid(rid);
                    ops.rid(RidRef::Mesh(self.meshes[mesh].handle));
                    ops.fs(transform);
                    ops.fs(modulate);
                    ops.rid(t);
                    c.replayed += 1;
                    c.mesh_commands += 1;
                }
                Command::Unsupported { name, reason } => {
                    c.skipped += 1;
                    unsupported.push(UnsupportedCommand {
                        item: id,
                        name: name.to_string(),
                        reason: reason.as_str(),
                    });
                }
                // /12: PM6a draws a resident emitter. The `undrawn-particles` sabotage is the
                // pre-PM6 planner (PM5): typed, counted, not drawn.
                Command::Particles { particles, tex } => {
                    if sab.undrawn_particles {
                        c.particles_commands_undrawn += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_particles".into(),
                            reason: "particles-undrawn",
                        });
                        continue;
                    }
                    let reason = match st.particles.get(particles) {
                        None => "unknown-particles",
                        Some(p) if p.status == EntryStatus::Freed => "particles-freed",
                        Some(p) if p.status != EntryStatus::Ok => "unsupported-particles",
                        Some(_) if !self.particles.contains_key(particles) => {
                            "particles-not-resident"
                        }
                        Some(_) => "",
                    };
                    if !reason.is_empty() {
                        c.skipped_particles_commands += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_particles".into(),
                            reason,
                        });
                        continue;
                    }
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        skip_textured(id, "canvas_item_add_particles".into(), reason, c, unsupported);
                        continue;
                    }
                    if sab.undrawn_particle_items || self.particles[particles].playback.expired {
                        continue;
                    }
                    ops.op(Op::AddParticles, 1);
                    ops.rid(rid);
                    ops.rid(RidRef::Particles(self.particles[particles].handle));
                    ops.rid(t);
                    c.replayed += 1;
                    c.particles_commands += 1;
                }
                // /11: PM2 draws a resident multimesh. The `undrawn-multimesh` sabotage is the
                // pre-PM2 planner (PM1): typed, counted, not drawn.
                Command::Multimesh { multimesh, tex } => {
                    if sab.undrawn_multimesh {
                        c.multimesh_commands_undrawn += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_multimesh".into(),
                            reason: "multimesh-undrawn",
                        });
                        continue;
                    }
                    let mesh = st.multimeshes.get(multimesh).and_then(|m| m.mesh);
                    if mesh.is_some_and(|m| self.mesh_omitted(m)) {
                        continue;
                    }
                    let reason = match st.multimeshes.get(multimesh) {
                        None => "unknown-multimesh",
                        Some(m) if m.status == EntryStatus::Freed => "multimesh-freed",
                        Some(m) if m.status != EntryStatus::Ok => "unsupported-multimesh",
                        Some(_) if !self.multimeshes.contains_key(multimesh) => {
                            "multimesh-not-resident"
                        }
                        Some(_) => "",
                    };
                    if !reason.is_empty() {
                        c.skipped_multimesh_commands += 1;
                        unsupported.push(UnsupportedCommand {
                            item: id,
                            name: "canvas_item_add_multimesh".into(),
                            reason,
                        });
                        continue;
                    }
                    let (ok, t, reason) = self.texture_for(st, *tex);
                    if !ok {
                        skip_textured(id, "canvas_item_add_multimesh".into(), reason, c, unsupported);
                        continue;
                    }
                    ops.op(Op::AddMultimesh, 1);
                    ops.rid(rid);
                    ops.rid(RidRef::Multimesh(self.multimeshes[multimesh].handle));
                    ops.rid(t);
                    c.replayed += 1;
                    c.multimesh_commands += 1;
                }
            }
        }
    }

    /// Invalidate CanvasTexture caches while the channel image's RD uniform sets are still valid.
    /// Replacing or freeing the image implicitly frees those sets; a later CanvasTexture cache
    /// invalidation would otherwise try to free the stale IDs again. Visit only actual bindings.
    pub(super) fn clear_channel_caches(&mut self, id: Id, ops: &mut OpBuf) {
        // `canvas2d`: a sampler global drops its reference to the image too.
        if let Some(t) = self.textures.get(&id) {
            self.globals.release_texture(t.serial, ops);
        }
        let Some(users) = self.canvas_channel_users.get(&id) else {
            return;
        };
        let image = &self.textures[&id];
        // Setting one channel to what it holds drops every cached set of the CanvasTexture.
        for canvas in users {
            let canvas = &self.textures[canvas];
            let channel = canvas
                .bound
                .images
                .iter()
                .position(|&x| x == Some(id))
                .expect("a channel user binds the image");
            ops.op(Op::CanvasTextureSetChannel, 1);
            ops.rid(RidRef::Texture(canvas.handle));
            ops.u(channel as u32);
            ops.rid(RidRef::Texture(image.handle));
        }
    }

    pub(super) fn remove_channel_user(&mut self, canvas: Id, image: Option<Id>) {
        if let Some(image) = image {
            if let Some(users) = self.canvas_channel_users.get_mut(&image) {
                users.remove(&canvas);
                if users.is_empty() {
                    self.canvas_channel_users.remove(&image);
                }
            }
        }
    }

    /// `dispose()`: frees every RID this planner created (items, owned canvases, textures, meshes,
    /// materials, shaders), puts canvas 1's modulate back to white, forgets all state.
    pub fn dispose(&mut self, ops: &mut OpBuf) -> i64 {
        let mut n = 0i64;
        let ops_before = ops.rs_calls;
        if self.background.is_some() {
            n += self.dispose_background(ops);
        }
        self.withheld_fills = Default::default();
        let items = std::mem::take(&mut self.items);
        for m in items.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Item(m.handle));
            n += 1;
        }
        let canvases = std::mem::take(&mut self.canvases);
        for m in canvases.values() {
            if m.owned {
                ops.op(Op::FreeRid, 1);
                ops.rid(m.rid);
                n += 1;
            }
        }
        let textures = std::mem::take(&mut self.textures);
        for m in textures.values() {
            self.globals.release_texture(m.serial, ops);
        }
        // RD CanvasTextures own cached uniform sets that reference their channel images.
        // Release those sets before freeing images, whose RD dependencies free the sets too.
        let ordered_textures = textures
            .values()
            .filter(|m| m.kind == TexKind::Canvas)
            .chain(textures.values().filter(|m| m.kind != TexKind::Canvas));
        for m in ordered_textures {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Texture(m.handle));
            n += 1;
        }
        // PM6a: emitters before the materials and meshes they name.
        self.particle_clocks.clear();
        let particles = std::mem::take(&mut self.particles);
        for m in particles.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Particles(m.handle));
            n += 1;
        }
        // PM2: multimeshes before the meshes they draw.
        let multimeshes = std::mem::take(&mut self.multimeshes);
        for m in multimeshes.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Multimesh(m.handle));
            n += 1;
        }
        let meshes = std::mem::take(&mut self.meshes);
        for m in meshes.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Mesh(m.handle));
            n += 1;
        }
        let materials = std::mem::take(&mut self.materials);
        for m in materials.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Material(m.handle));
            n += 1;
        }
        let shaders = std::mem::take(&mut self.shaders);
        for m in std::mem::take(&mut self.process_variants).values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Shader(m.handle));
            n += 1;
        }
        for m in shaders.values() {
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Shader(m.handle));
            n += 1;
        }
        self.globals.remove_all(ops);
        if !feq(&self.root_modulate, &WHITE) && !self.sab.ignore_canvas_modulate {
            ops.op(Op::CanvasSetModulate, 1);
            ops.rid(RidRef::RootCanvas);
            ops.fs(&WHITE);
        }
        self.root_modulate = WHITE;
        self.root_xform = None;
        self.default_filter = None;
        self.default_repeat = None;
        self.named.clear();
        self.tex_count.clear();
        self.mesh_count.clear();
        self.mat_count.clear();
        self.mat_items.clear();
        self.mm_count.clear();
        self.mm_items.clear();
        self.mm_meshes.clear();
        self.pt_count.clear();
        self.pt_items.clear();
        self.rid_param_items.clear();
        self.mattex.clear();
        self.canvas_ids.clear();
        self.canvas_channel_users.clear();
        self.awaited_channels.clear();
        self.failed_uploads.clear();
        self.missing.clear();
        self.omitted_meshes.clear();
        self.omitted_multimeshes.clear();
        self.skipped_items.clear();
        self.tex_skips.borrow_mut().clear();
        self.touched.clear();
        if self.skip_readers.is_some() { self.skip_readers = Some(Box::default()); }
        self.synthetic_shaders.clear();
        self.restore_root_view(ops);
        self.rs_calls += (ops.rs_calls - ops_before) as i64;
        self.disposed_frees = n;
        n
    }
}

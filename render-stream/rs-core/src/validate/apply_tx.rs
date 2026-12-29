//! In-place transaction application, rollback and index maintenance.

use super::*;
use std::slice::from_ref;

impl Validator {
    // --------------------------------------------------------------------------------- apply

    /// `applyTransaction`, in place for both encodings: every replaced or removed entry is logged in
    /// `undo`. A full transaction removes the previous ids it omits; an entry bitwise identical to
    /// the one it replaces (most of a full transaction) is left in place and not marked dirty, so
    /// a full transaction costs what it changes beyond reading it.
    /// `u8_start`: where `mesh_u8` (`bl[7]`) starts in the record, for [`BodyRef`]s; `mm_start`
    /// where `mm_f32` (`bl[8]`) starts, for [`MmBufferRef`]s.
    /// `bl[9]` is /12's optional `pt_f32`, `bl[10]` /16's optional `viewport_f32` (each empty when
    /// absent). `bl[11]` and `bl[12]` are the optional skeleton and light blocks.
    pub(super) fn apply(&mut self, bl: [&[u8]; 13], u8_start: usize, mm_start: usize) {
        // PH2: under `DigestPolicy::Never` the body digests are a cheaper identity.
        let body_digest = if self.opts.digest == DigestPolicy::Never {
            fast_identity
        } else {
            wire::sha256
        };
        let tx = &self.tx;
        let st = &mut self.state;
        self.cv_stable = None;
        self.bodies.clear();
        self.mm_buffers.clear();
        self.pt_emits.clear();
        let mesh_u8 = bl[7];
        self.undo.clear();
        self.dirty.clear();
        self.removed.clear();
        for w in self.was_new.iter_mut() {
            w.clear();
        }
        self.old_defaults = (st.default_texture_filter, st.default_texture_repeat);
        let (item_f32, canvas_f32, cmd_f32, cmd_i32, mesh_f32, param_f64) = (
            F32s(bl[0]),
            F32s(bl[1]),
            F32s(bl[2]),
            I32s(bl[3]),
            F32s(bl[4]),
            F64s(bl[5]),
        );
        let backbuffer_f32 = F32s(bl[6]);
        self.shader_time = tx.shader_time_f.map(|f| param_f64.get(f as usize));
        let stride = 10;

        let r = &mut self.removed;
        if tx.is_full() {
            // The previous ids the full transaction omits (both sides ascending).
            fn omitted(
                prev: impl Iterator<Item = Id>,
                now: impl Iterator<Item = Id>,
                out: &mut Vec<Id>,
            ) {
                let mut now = now.peekable();
                for id in prev {
                    while now.peek().is_some_and(|&n| n < id) {
                        now.next();
                    }
                    if now.peek() != Some(&id) {
                        out.push(id);
                    }
                }
            }
            omitted(
                st.canvases.keys().copied(),
                tx.canvases.iter().map(|c| c.id),
                &mut r.canvases,
            );
            omitted(
                st.items.keys().copied(),
                tx.items.iter().map(|c| c.id),
                &mut r.items,
            );
            omitted(
                st.textures.keys().copied(),
                tx.textures.iter().map(|c| c.id),
                &mut r.textures,
            );
            omitted(
                st.meshes.keys().copied(),
                tx.meshes.iter().map(|c| c.id),
                &mut r.meshes,
            );
            omitted(
                st.shaders.keys().copied(),
                tx.shaders.iter().map(|c| c.id),
                &mut r.shaders,
            );
            omitted(
                st.materials.keys().copied(),
                tx.materials.iter().map(|c| c.id),
                &mut r.materials,
            );
            omitted(
                st.multimeshes.keys().copied(),
                tx.multimeshes.iter().map(|c| c.id),
                &mut r.multimeshes,
            );
            omitted(
                st.particles.keys().copied(),
                tx.particles.iter().map(|c| c.id),
                &mut r.particles,
            );
            omitted(
                st.lights.keys().copied(),
                tx.lights.iter().map(|s| s.id),
                &mut r.lights,
            );
            omitted(
                st.skeletons.keys().copied(),
                tx.skeletons.iter().map(|s| s.id),
                &mut r.skeletons,
            );
            omitted(
                st.viewports.keys().copied(),
                tx.viewports.iter().map(|c| c.id),
                &mut r.viewports,
            );
        } else {
            r.canvases
                .extend(tx.removed_canvases.iter().map(|&i| i as Id));
            r.items.extend(tx.removed_items.iter().map(|&i| i as Id));
            r.textures
                .extend(tx.removed_textures.iter().map(|&i| i as Id));
            r.meshes.extend(tx.removed_meshes.iter().map(|&i| i as Id));
            r.shaders
                .extend(tx.removed_shaders.iter().map(|&i| i as Id));
            r.materials
                .extend(tx.removed_materials.iter().map(|&i| i as Id));
            r.multimeshes
                .extend(tx.removed_multimeshes.iter().map(|&i| i as Id));
            r.particles
                .extend(tx.removed_particles.iter().map(|&i| i as Id));
            r.skeletons.extend(tx.removed_skeletons.iter().map(|&i| i as Id));
            r.lights.extend(tx.removed_lights.iter().map(|&i| i as Id));
            r.viewports
                .extend(tx.removed_viewports.iter().map(|&i| i as Id));
        }
        let d = &mut self.dirty;
        let undo = &mut self.undo;
        for &id in &r.canvases {
            undo.push(Undo::Canvas(id, st.canvases.remove(&id)));
            d.canvases.push(id);
        }
        for &id in &r.items {
            undo.push(Undo::Item(id, st.items.remove(&id), false));
            d.items.push((id, true));
        }
        for &id in &r.textures {
            undo.push(Undo::Texture(id, st.textures.remove(&id)));
            d.textures.push(id);
        }
        for &id in &r.meshes {
            undo.push(Undo::Mesh(id, st.meshes.remove(&id)));
            d.meshes.push(id);
        }
        for &id in &r.shaders {
            undo.push(Undo::Shader(id, st.shaders.remove(&id)));
            d.shaders.push(id);
        }
        for &id in &r.materials {
            undo.push(Undo::Material(id, st.materials.remove(&id)));
            d.materials.push(id);
        }
        for &id in &r.multimeshes {
            undo.push(Undo::Multimesh(id, st.multimeshes.remove(&id)));
            d.multimeshes.push(id);
        }
        for &id in &r.particles {
            undo.push(Undo::Particles(id, st.particles.remove(&id)));
            d.particles.push(id);
        }
        for &id in &r.skeletons {
            undo.push(Undo::Skeleton(id, st.skeletons.remove(&id)));
        }
        for pose in &tx.skeletons {
            let start = pose.f as usize;
            let end = start + pose.count().unwrap() as usize;
            let block = F32s(bl[11]);
            let resolved = Skeleton {
                id: pose.id,
                bones: pose.bones as usize,
                floats: (start..end).map(|i| block.get(i)).collect(),
            };
            undo.push(Undo::Skeleton(pose.id, st.skeletons.insert(pose.id, resolved)));
        }
        for &id in &r.lights {
            undo.push(Undo::Light(id, st.lights.remove(&id)));
        }
        for light in &tx.lights {
            let resolved = Light {
                id: light.id,
                canvas: light.canvas,
                order: light.order,
                blend: light.blend,
                item_mask: light.item_mask,
                z: light.z,
                layers: light.layers,
                texture: light.texture,
                floats: F32s(bl[12]).arr(light.f as usize),
            };
            undo.push(Undo::Light(light.id, st.lights.insert(light.id, resolved)));
        }
        for &id in &r.viewports {
            undo.push(Undo::Viewport(id, st.viewports.remove(&id)));
        }

        for (i, c) in tx.canvases.iter().enumerate() {
            let (layer, sublayer) = c.layer.unwrap_or((0, 0));
            let xform: [f32; 6] = canvas_f32.arr(i * stride);
            let modulate: [f32; 4] = if stride == 10 {
                canvas_f32.arr(i * stride + 6)
            } else {
                [1.0; 4]
            };
            let items = c.items.of(&tx.ids);
            if let Some(old) = st.canvases.get(&c.id) {
                if old.origin == c.origin
                    && old.root == c.root
                    && old.attached == c.attached
                    && old.layer == layer
                    && old.sublayer == sublayer
                    && old.items == items
                    && bits_eq(&old.xform, &xform)
                    && bits_eq(&old.modulate, &modulate)
                {
                    self.was_new[0].push(false);
                    continue;
                }
            }
            let canvas = Canvas {
                id: c.id,
                origin: c.origin,
                root: c.root,
                attached: c.attached,
                layer,
                sublayer,
                items: items.to_vec(),
                xform,
                modulate,
            };
            let prev = st.canvases.insert(c.id, canvas);
            self.was_new[0].push(prev.is_none());
            undo.push(Undo::Canvas(c.id, prev));
            d.canvases.push(c.id);
        }
        for m in &tx.materials {
            // PH2: built into a recycled entry (its parameter names and floats reused).
            let mut mat = self.material_pool.pop().unwrap_or_else(|| Material {
                id: 0,
                origin: Origin::Created,
                status: EntryStatus::Ok,
                reason: None,
                version: 0,
                shader: None,
                params: Vec::new(),
            });
            mat.id = m.id;
            mat.origin = m.origin;
            mat.status = m.status;
            mat.reason = m.reason;
            mat.version = m.version;
            mat.shader = m.shader;
            lift_params_into(&mut mat.params, m.params.of(&tx.params), param_f64);
            if st
                .materials
                .get(&m.id)
                .is_some_and(|old| material_identical(old, &mat))
            {
                self.was_new[5].push(false);
                if self.material_pool.len() < 1024 {
                    self.material_pool.push(mat);
                }
                continue;
            }
            let prev = st.materials.insert(m.id, mat);
            self.was_new[5].push(prev.is_none());
            undo.push(Undo::Material(m.id, prev));
            d.materials.push(m.id);
        }
        for (i, it) in tx.items.iter().enumerate() {
            let base = 18 * i;
            let mut item = self.item_pool.pop().unwrap_or_else(blank_item);
            item.id = it.id;
            item.origin = it.origin;
            item.parent = it.parent;
            item.children.clear();
            item.children.extend_from_slice(it.children.of(&tx.ids));
            item.visible = it.visible;
            item.draw_index = it.draw_index;
            item.z_index = it.z_index;
            item.z_relative = it.z_relative;
            item.behind = it.behind;
            item.clip = it.clip;
            item.custom_rect = it.custom_rect;
            item.visibility_layer = it.visibility_layer;
            item.texture_filter = it.texture_filter;
            item.texture_repeat = it.texture_repeat;
            item.material = it.material;
            item.use_parent_material = it.use_parent_material;
            item.instance_params.clear();
            item.instance_params.extend(
                it.instance_params
                    .of(&tx.params)
                    .iter()
                    .map(|p| lift_param(p, param_f64)),
            );
            item.canvas_group = it.canvas_group.map(|g| {
                let [clear_margin, fit_margin] = backbuffer_f32.arr::<2>(g.f as usize);
                CanvasGroup {
                    mode: g.mode,
                    clear_margin,
                    fit_empty: g.fit_empty,
                    fit_margin,
                    blur_mipmaps: g.blur_mipmaps,
                }
            });
            item.copy_to_backbuffer = it
                .copy_to_backbuffer
                .map(|f| backbuffer_f32.arr::<4>(f as usize));
            item.use_identity_transform = it.use_identity_transform;
            item.skeleton = it.skeleton;
            item.light_mask = it.light_mask;
            item.content_version = it.content_version;
            item.xform = item_f32.arr(base);
            item.modulate = item_f32.arr(base + 6);
            item.self_modulate = item_f32.arr(base + 10);
            item.custom_rect_rect = item_f32.arr(base + 14);
            match it.commands {
                Some(r) => {
                    lift_commands(r.of(&tx.cmds), cmd_f32, cmd_i32, &mut item.commands);
                    // G7o3: one B-tree search (compare, then replace in place).
                    let prev = match st.items.get_mut(&it.id) {
                        Some(old)
                            if item_head_identical(old, &item)
                                && commands_identical(&old.commands, &item.commands) =>
                        {
                            self.item_pool.push(item);
                            self.was_new[1].push(false);
                            continue;
                        }
                        Some(old) => {
                            // WB `content-version-stable` (/11, decision 7): a patch re-sends a
                            // list equal to the base's only under the base's content_version.
                            if !tx.is_full()
                                && self.cv_stable.is_none()
                                && old.content_version != item.content_version
                                && commands_identical(&old.commands, &item.commands)
                            {
                                self.cv_stable = Some(it.id);
                            }
                            Some(std::mem::replace(old, item))
                        }
                        None => {
                            st.items.insert(it.id, item);
                            None
                        }
                    };
                    self.was_new[1].push(prev.is_none());
                    undo.push(Undo::Item(it.id, prev, false));
                    d.items.push((it.id, true));
                }
                None => {
                    // The previous commands carry over (an absent item gets none).
                    item.commands.list.clear();
                    item.commands.f32s.clear();
                    item.commands.i32s.clear();
                    // G7o3: one B-tree search, and replaced in place (a remove and an insert
                    // shift the node's large values twice).
                    let (prev, moved) = match st.items.get_mut(&it.id) {
                        Some(old) if item_head_identical(old, &item) => {
                            self.item_pool.push(item);
                            self.was_new[1].push(false);
                            continue;
                        }
                        Some(slot) => {
                            std::mem::swap(&mut item.commands, &mut slot.commands);
                            (Some(std::mem::replace(slot, item)), true)
                        }
                        None => {
                            st.items.insert(it.id, item);
                            (None, false)
                        }
                    };
                    self.was_new[1].push(prev.is_none());
                    undo.push(Undo::Item(it.id, prev, moved));
                    d.items.push((it.id, false));
                }
            }
        }
        if let Some(view) = tx.root_view {
            let full = tx.is_full();
            let view = RootView {
                canvas_cull_mask: view.canvas_cull_mask,
                snap_2d: view.snap_2d,
                clear_color: view.clear_color,
            };
            let by_name = |a: &str, b: &str| crate::json::js_cmp(a.as_bytes(), b.as_bytes());
            let sent: Vec<Param> = tx
                .globals
                .iter()
                .map(|g| lift_param(g, F64s(bl[5])))
                .collect();
            // Every transaction has a `root_view`, so only a changed value is applied and logged:
            // the log entry is a resource change (`measure_motion`).
            let globals_changed = if full {
                !params_identical(&sent, &st.globals)
            } else {
                !tx.removed_globals.is_empty()
                    || sent.iter().any(|p| {
                        match st.globals.binary_search_by(|x| by_name(&x.name, &p.name)) {
                            Ok(at) => !params_identical(from_ref(p), from_ref(&st.globals[at])),
                            Err(_) => true,
                        }
                    })
            };
            if globals_changed
                || !st
                    .root_view
                    .is_some_and(|old| root_views_identical(&old, &view))
            {
                undo.push(Undo::Canvas2d(
                    st.root_view,
                    globals_changed.then(|| st.globals.clone()),
                ));
                st.root_view = Some(view);
            }
            if globals_changed {
                if full {
                    st.globals.clear();
                } else if !tx.removed_globals.is_empty() {
                    st.globals.retain(|g| {
                        tx.removed_globals
                            .binary_search_by(|name| by_name(name, &g.name))
                            .is_err()
                    });
                }
                for param in sent {
                    match st
                        .globals
                        .binary_search_by(|x| by_name(&x.name, &param.name))
                    {
                        Ok(at) => st.globals[at] = param,
                        Err(at) => st.globals.insert(at, param),
                    }
                }
            }
        }
        for t in &tx.textures {
            if st.textures.get(&t.id) == Some(t) {
                self.was_new[2].push(false);
                continue;
            }
            let prev = st.textures.insert(t.id, t.clone());
            self.was_new[2].push(prev.is_none());
            undo.push(Undo::Texture(t.id, prev));
            d.textures.push(t.id);
        }
        for m in &tx.meshes {
            let custom_aabb = m.f.map(|f| mesh_f32.arr(f as usize)).unwrap_or([0.0; 6]);
            // /11: a dynamic surface carries its body's
            // digest; a non-null `u8` replaces every body, a null one keeps the base's.
            let dynamic =
                m.status == EntryStatus::Ok && m.surfaces.iter().any(|s| s.hash.is_none());
            let mut surfaces_buf;
            let surfaces: &[MeshSurface] = if dynamic {
                surfaces_buf = m.surfaces.clone();
                match m.u8 {
                    Some(at) => {
                        let mut p = at as usize;
                        for (k, s) in surfaces_buf.iter_mut().enumerate() {
                            let n = s.payload_bytes as usize;
                            let body = mesh_u8.get(p..p + n).unwrap_or(&[]);
                            s.body_sha256 = (!self.skip_body_digests).then(|| body_digest(body));
                            self.bodies.push(BodyRef {
                                mesh: m.id,
                                surface: k as u32,
                                start: u8_start + p,
                                len: n,
                            });
                            p += n;
                        }
                    }
                    None => {
                        if let Some(old) = st.meshes.get(&m.id) {
                            for (s, o) in surfaces_buf.iter_mut().zip(&old.surfaces) {
                                s.body_sha256 = o.body_sha256;
                            }
                        }
                    }
                }
                &surfaces_buf
            } else {
                &m.surfaces
            };
            if st.meshes.get(&m.id).is_some_and(|old| {
                old.origin == m.origin
                    && old.adopted_content == m.adopted_content
                    && old.status == m.status
                    && old.reason == m.reason
                    && old.version == m.version
                    && bits_eq(&old.custom_aabb, &custom_aabb)
                    && old.surfaces == surfaces
            }) {
                self.was_new[3].push(false);
                continue;
            }
            let mesh = Mesh {
                id: m.id,
                origin: m.origin,
                adopted_content: m.adopted_content,
                status: m.status,
                reason: m.reason,
                version: m.version,
                custom_aabb,
                surfaces: surfaces.to_vec(),
            };
            let prev = st.meshes.insert(m.id, mesh);
            self.was_new[3].push(prev.is_none());
            undo.push(Undo::Mesh(m.id, prev));
            d.meshes.push(m.id);
        }
        for s in &tx.shaders {
            if st.shaders.get(&s.id) == Some(s) {
                self.was_new[4].push(false);
                continue;
            }
            let prev = st.shaders.insert(s.id, s.clone());
            self.was_new[4].push(prev.is_none());
            undo.push(Undo::Shader(s.id, prev));
            d.shaders.push(s.id);
        }
        // PM1: an `ok` entry's buffer digest comes
        // from `mm_f32` when `buffer_f` is non-null, else from the base entry (rule 3 guarantees
        // it is `ok` with the same shape); `custom_aabb` is null only on `freed`.
        {
            let mm_f32 = F32s(bl[8]);
            for m in &tx.multimeshes {
                let custom_aabb = m.aabb_f.map(|f| mm_f32.arr::<6>(f as usize));
                let buffer_sha256 = if m.status != EntryStatus::Ok {
                    None
                } else if let Some(at) = m.buffer_f {
                    let n = m.buffer_floats() as usize;
                    let at = at as usize;
                    let bytes = bl[8].get(4 * at..4 * (at + n)).unwrap_or(&[]);
                    self.mm_buffers.push(MmBufferRef {
                        multimesh: m.id,
                        start: mm_start + 4 * at,
                        floats: n,
                    });
                    Some(body_digest(bytes))
                } else {
                    st.multimeshes.get(&m.id).and_then(|o| o.buffer_sha256)
                };
                let mm = Multimesh {
                    id: m.id,
                    origin: m.origin,
                    status: m.status,
                    reason: m.reason,
                    version: m.version,
                    mesh: m.mesh,
                    format: m.format,
                    colors: m.colors,
                    custom: m.custom,
                    instances: m.instances,
                    visible: m.visible,
                    custom_aabb,
                    buffer_sha256,
                };
                if st.multimeshes.get(&m.id).is_some_and(|old| {
                    old.version == mm.version
                        && old.buffer_sha256 == mm.buffer_sha256
                        && mm_floats_equal(old, &mm)
                        && mm_fields_equal(old, m)
                }) {
                    continue;
                }
                let prev = st.multimeshes.insert(m.id, mm);
                undo.push(Undo::Multimesh(m.id, prev));
                d.multimeshes.push(m.id);
            }
        }
        // PM5 (render-stream.md "Particles"): every listed `ok` or
        // `unsupported` entry carries its floats at `f` in `pt_f32`; `freed` carries none. The emit
        // list is the transaction's, kept for [`Validator::particle_emits`].
        {
            let pt_f32 = F32s(bl[9]);
            let slice = |at: u64, n: u64| -> Vec<f32> {
                (at..at + n).map(|i| pt_f32.get(i as usize)).collect()
            };
            for p in &tx.particles {
                let floats = p
                    .f
                    .map(|at| ParticleFloats::from_wire(&slice(at, p.float_count())));
                let pt = Particles {
                    id: p.id,
                    origin: p.origin,
                    status: p.status,
                    reason: p.reason,
                    version: p.version,
                    mode: p.mode,
                    emitting: p.emitting,
                    amount: p.amount,
                    one_shot: p.one_shot,
                    fixed_fps: p.fixed_fps,
                    interpolate: p.interpolate,
                    fractional_delta: p.fractional_delta,
                    local: p.local,
                    draw_order: p.draw_order,
                    transform_align: p.transform_align,
                    trails: p.trails,
                    trail_poses: p.trail_poses,
                    seed: p.seed,
                    restarts: p.restarts,
                    emits: p.emits,
                    process_requests: p.process_requests,
                    process_material: p.process_material,
                    draw_passes: p.draw_passes.clone(),
                    subemitter: p.subemitter,
                    floats,
                };
                if st.particles.get(&p.id).is_some_and(|old| *old == pt) {
                    continue;
                }
                let prev = st.particles.insert(p.id, pt);
                undo.push(Undo::Particles(p.id, prev));
                d.particles.push(p.id);
            }
            for e in &tx.particle_emits {
                let f = slice(e.f, PARTICLE_EMIT_FLOATS);
                self.pt_emits
                    .push(ParticleEmit::from_wire(e.particles, e.restarts, e.flags, &f));
            }
        }
        // render-stream.md "Non-root viewports": a carried set (each listed entry replaces or
        // inserts), its floats at `f` in `viewport_f32`. Offsets are judged after resolving
        // (`viewport-offset`), so a float past the block reads 0 here.
        self.viewport_new.clear();
        {
            let vf = bl[10];
            let at = |i: u64| -> f32 {
                usize::try_from(i)
                    .ok()
                    .and_then(|i| i.checked_mul(4))
                    .and_then(|o| vf.get(o..o + 4))
                    .map_or(0.0, |b| f32::from_le_bytes([b[0], b[1], b[2], b[3]]))
            };
            let six = |f: u64| -> [f32; 6] { std::array::from_fn(|k| at(f.saturating_add(k as u64))) };
            for m in &tx.viewports {
                let vs = ViewportSurface {
                    id: m.id,
                    origin: m.origin,
                    parent: m.parent,
                    active: m.active,
                    active_seq: m.active_seq,
                    size: m.size,
                    transparent: m.transparent,
                    update: m.update,
                    once_seq: m.once_seq,
                    clear: m.clear,
                    clear_seq: m.clear_seq,
                    disable_2d: m.disable_2d,
                    renders_3d: m.renders_3d,
                    hdr_2d: m.hdr_2d,
                    msaa_2d: m.msaa_2d,
                    canvas_cull_mask: m.canvas_cull_mask,
                    default_texture_filter: m.default_texture_filter,
                    default_texture_repeat: m.default_texture_repeat,
                    snap_2d: m.snap_2d,
                    canvases: m.canvases.clone(),
                    global_xform: six(m.f),
                    canvas_xforms: (0..m.canvases.len() as u64)
                        .map(|k| six(m.f.saturating_add(6 * (k + 1))))
                        .collect(),
                };
                let old = st.viewports.get(&m.id);
                self.viewport_new.push(old.is_none());
                if old.is_some_and(|o| *o == vs && o.floats_bits_eq(&vs)) {
                    continue;
                }
                let prev = st.viewports.insert(m.id, vs);
                undo.push(Undo::Viewport(m.id, prev));
            }
        }
        st.default_texture_filter = tx.default_texture_filter.unwrap_or(Filter::Nearest);
        st.default_texture_repeat = tx.default_texture_repeat.unwrap_or(Repeat::Disabled);
    }

    pub(super) fn rollback(&mut self) {
        let st = &mut self.state;
        (st.default_texture_filter, st.default_texture_repeat) = self.old_defaults;
        while let Some(u) = self.undo.pop() {
            match u {
                Undo::Canvas(id, prev) => {
                    match prev {
                        Some(p) => st.canvases.insert(id, p),
                        None => st.canvases.remove(&id),
                    };
                }
                Undo::Item(id, prev, moved) => {
                    let cur = st.items.remove(&id);
                    if let Some(mut p) = prev {
                        if moved {
                            if let Some(c) = cur {
                                p.commands = c.commands;
                            }
                        }
                        st.items.insert(id, p);
                    }
                }
                Undo::Canvas2d(view, globals) => {
                    st.root_view = view;
                    if let Some(globals) = globals {
                        st.globals = globals;
                    }
                }
                Undo::Texture(id, prev) => {
                    match prev {
                        Some(p) => st.textures.insert(id, p),
                        None => st.textures.remove(&id),
                    };
                }
                Undo::Mesh(id, prev) => {
                    match prev {
                        Some(p) => st.meshes.insert(id, p),
                        None => st.meshes.remove(&id),
                    };
                }
                Undo::Shader(id, prev) => {
                    match prev {
                        Some(p) => st.shaders.insert(id, p),
                        None => st.shaders.remove(&id),
                    };
                }
                Undo::Material(id, prev) => {
                    match prev {
                        Some(p) => st.materials.insert(id, p),
                        None => st.materials.remove(&id),
                    };
                }
                Undo::Multimesh(id, prev) => {
                    match prev {
                        Some(p) => st.multimeshes.insert(id, p),
                        None => st.multimeshes.remove(&id),
                    };
                }
                Undo::Particles(id, prev) => {
                    match prev {
                        Some(p) => st.particles.insert(id, p),
                        None => st.particles.remove(&id),
                    };
                }
                Undo::Light(id, prev) => {
                    match prev {
                        Some(p) => st.lights.insert(id, p),
                        None => st.lights.remove(&id),
                    };
                }
                Undo::Skeleton(id, prev) => {
                    match prev {
                        Some(p) => st.skeletons.insert(id, p),
                        None => st.skeletons.remove(&id),
                    };
                }
                Undo::Viewport(id, prev) => {
                    match prev {
                        Some(p) => st.viewports.insert(id, p),
                        None => st.viewports.remove(&id),
                    };
                }
            }
        }
        self.reindex(false);
        self.bodies.clear();
        self.mm_buffers.clear();
        self.pt_emits.clear();
    }

    pub(super) fn reindex_dirty(&mut self) {
        self.reindex(false);
    }

    /// Brings the indexes up to date for the dirty ids. `all`: the indexes start empty and every
    /// id is dirty (no propagation needed).
    fn reindex(&mut self, all: bool) {
        let st = &self.state;
        let ix = &mut self.idx;
        let d = &self.dirty;
        ix.touched.clear();

        // Canvases: root count, stacking groups.
        for &id in &d.canvases {
            if let Some((root, attached, layer)) = ix.canvas.remove(&id) {
                if root {
                    ix.root_count -= 1;
                }
                if attached {
                    ix.stack_remove(layer);
                }
            }
            if let Some(c) = st.canvases.get(&id) {
                let layer = (c.layer, c.sublayer);
                if c.root {
                    ix.root_count += 1;
                }
                if c.attached {
                    ix.stack_add(layer);
                }
                ix.canvas.insert(id, (c.root, c.attached, layer));
            }
        }

        // Textures.
        let mut status_changed: Vec<Id> = Vec::new();
        let mut u_check: Vec<Id> = Vec::new();
        let mut u_changed: Vec<Id> = Vec::new();
        for &id in &d.textures {
            let old = ix.tex.remove(&id);
            if let Some(df) = old.as_ref().and_then(|o| o.diffuse) {
                ix.diffuse_users.remove(&(df, id));
            }
            if let Some(tg) = old.as_ref().and_then(|o| o.target) {
                ix.proxy_users.remove(&(tg, id));
            }
            for map in old.iter().flat_map(|o| o.maps).flatten() {
                ix.map_users.remove(&(map, id));
            }
            let old_status = old.as_ref().map(|o| o.status);
            let old_u = old.as_ref().is_some_and(|o| o.u);
            match st.textures.get(&id) {
                Some(t) => {
                    let diffuse = t.canvas.as_ref().and_then(|c| c.diffuse);
                    if let Some(df) = diffuse {
                        ix.diffuse_users.insert((df, id));
                    }
                    let target = t.target.filter(|_| t.kind == TextureKind::Proxy);
                    if let Some(tg) = target {
                        ix.proxy_users.insert((tg, id));
                    }
                    let maps = t
                        .canvas
                        .as_ref()
                        .and_then(|c| c.maps)
                        .map_or([None; 2], |m| [m.normal, m.specular]);
                    for map in maps.into_iter().flatten() {
                        ix.map_users.insert((map, id));
                    }
                    ix.tex.insert(
                        id,
                        TexIdx {
                            status: t.status,
                            diffuse,
                            target,
                            maps,
                            u: old_u,
                        },
                    );
                    if old_status != Some(t.status) {
                        status_changed.push(id);
                    }
                    u_check.push(id);
                }
                None => {
                    if old_status.is_some() {
                        status_changed.push(id);
                    }
                    if old_u {
                        u_changed.push(id);
                    }
                }
            }
        }
        if !all {
            for &t in &status_changed {
                u_check.extend(users(&ix.diffuse_users, t));
            }
            // /16: a texture's derived flag reads up to four entries (itself, its proxy target,
            // the diffuse of that, and the diffuse's proxy target), so every changed entry
            // re-checks the users three proxy/diffuse links away.
            {
                let mut frontier: Vec<Id> = d.textures.clone();
                for _ in 0..3 {
                    let mut next: Vec<Id> = Vec::new();
                    for &t in &frontier {
                        next.extend(users(&ix.proxy_users, t));
                        next.extend(users(&ix.diffuse_users, t));
                    }
                    sorted_dedup(&mut next);
                    u_check.extend_from_slice(&next);
                    frontier = next;
                }
            }
        }
        for &t in &u_check {
            let nu = compute_u(st, t);
            if let Some(e) = ix.tex.get_mut(&t) {
                if e.u != nu {
                    e.u = nu;
                    u_changed.push(t);
                }
            }
        }

        // Meshes.
        let mut mesh_changed: Vec<Id> = Vec::new();
        for &id in &d.meshes {
            let old = ix.mesh.remove(&id);
            let new = st.meshes.get(&id).map(|m| m.status);
            if let Some(s) = new {
                ix.mesh.insert(id, s);
            }
            if old != new {
                mesh_changed.push(id);
            }
        }
        // Multimeshes (/11).
        let mut mm_changed: Vec<Id> = Vec::new();
        for &id in &d.multimeshes {
            let old = ix.mm.remove(&id);
            let new = st.multimeshes.get(&id).map(|m| m.status);
            if let Some(s) = new {
                ix.mm.insert(id, s);
            }
            if old != new {
                mm_changed.push(id);
            }
        }
        // Particles (/12).
        let mut pt_changed: Vec<Id> = Vec::new();
        for &id in &d.particles {
            let old = ix.pt.remove(&id);
            let new = st.particles.get(&id).map(|p| p.status);
            if let Some(s) = new {
                ix.pt.insert(id, s);
            }
            if old != new {
                pt_changed.push(id);
            }
        }

        // Shaders and materials (/5).
        let mut mat_check: Vec<Id> = Vec::new();
        let mut mat_changed: Vec<Id> = Vec::new();
        for &id in &d.shaders {
            if let Some(old) = ix.shader_texs.remove(&id) {
                for t in old {
                    ix.shader_tex_users.remove(&(t, id));
                }
            }
            if let Some(s) = st.shaders.get(&id) {
                let mut texs: Vec<Id> = s.default_textures.iter().map(|d| d.tex).collect();
                sorted_dedup(&mut texs);
                for &t in &texs {
                    ix.shader_tex_users.insert((t, id));
                }
                ix.shader_texs.insert(id, texs);
            }
            if !all {
                mat_check.extend(users(&ix.shader_users, id));
            }
        }
        for &id in &d.materials {
            let old = ix.mat.remove(&id);
            let old_unsup = old.as_ref().is_some_and(|o| o.unsup);
            if let Some(o) = old {
                if let Some(s) = o.shader {
                    ix.shader_users.remove(&(s, id));
                }
                for t in o.texs {
                    ix.mat_tex_users.remove(&(t, id));
                }
            }
            match st.materials.get(&id) {
                Some(m) => {
                    let mut texs: Vec<Id> = m
                        .params
                        .iter()
                        .filter_map(|p| match p.value {
                            ParamValue::Tex(t) if p.ty == VariantType::Rid => Some(t),
                            _ => None,
                        })
                        .collect();
                    sorted_dedup(&mut texs);
                    if let Some(s) = m.shader {
                        ix.shader_users.insert((s, id));
                    }
                    for &t in &texs {
                        ix.mat_tex_users.insert((t, id));
                    }
                    ix.mat.insert(
                        id,
                        MatIdx {
                            shader: m.shader,
                            texs,
                            unsup: old_unsup,
                        },
                    );
                    mat_check.push(id);
                }
                None => {
                    if old_unsup {
                        mat_changed.push(id);
                    }
                }
            }
        }
        if !all {
            for &t in &status_changed {
                mat_check.extend(users(&ix.mat_tex_users, t));
                let shaders: Vec<Id> = users(&ix.shader_tex_users, t).collect();
                for s in shaders {
                    mat_check.extend(users(&ix.shader_users, s));
                }
            }
        }
        for &m in &mat_check {
            let nu = compute_mat_unsup(st, m);
            if let Some(e) = ix.mat.get_mut(&m) {
                if e.unsup != nu {
                    e.unsup = nu;
                    mat_changed.push(m);
                }
            }
        }

        // Items: local parts.
        let mut texu_check: Vec<Id> = Vec::new();
        let mut meshu_check: Vec<Id> = Vec::new();
        let mut eff_work: Vec<Id> = Vec::new();
        let mut matu_check: Vec<Id> = Vec::new();
        for &(id, cmds_changed) in &d.items {
            // G7o3: taken out in place and written back (a remove and an insert leave hash-table
            // tombstones that force rehashes).
            let old = ix.item.get_mut(&id).map(std::mem::take);
            let had_old = old.is_some();
            let new_item = st.items.get(&id);
            let mut carried = ItemIdx::default();
            // G7o3: a claim, draw-index group or material use the item keeps is left in place
            // (removing and re-inserting the same entry is a no-op on the index).
            let new_parent = new_item.and_then(|n| n.parent.as_ref().map(pkey));
            let new_group = new_item.and_then(|n| {
                let drawing = !n.commands.list.is_empty() || !n.children.is_empty();
                new_parent.filter(|_| drawing).map(|p| (p, n.draw_index))
            });
            let new_material = new_item.and_then(|n| n.material);
            let (mut keep_claim, mut keep_group, mut keep_material) = (false, false, false);
            if let Some(o) = old {
                let old_group = o.parent.filter(|_| o.drawing).map(|p| (p, o.draw_index));
                if let Some(p) = o.parent {
                    keep_claim = new_parent == Some(p);
                    if !keep_claim {
                        ix.claims.remove(&(p, id));
                    }
                }
                if let Some((p, di)) = old_group {
                    keep_group = new_group == old_group;
                    if !keep_group {
                        ix.group_remove(p, di, id);
                    }
                }
                if let Some(m) = o.material {
                    keep_material = new_material == Some(m);
                    if !keep_material {
                        ix.mat_users.remove(&(m, id));
                    }
                }
                let same_parent = new_item.is_some_and(|n| n.parent.as_ref().map(pkey) == o.parent);
                if !same_parent {
                    if let Some(p) = o.parent {
                        ix.touched.push(p);
                    }
                }
                if cmds_changed || new_item.is_none() {
                    for &t in &o.tex_ids {
                        ix.tex_users.remove(&(t, id));
                    }
                    for &m in &o.meshes {
                        ix.mesh_users.remove(&(m, id));
                    }
                    for &m in &o.mms {
                        ix.mm_users.remove(&(m, id));
                    }
                    for &p in &o.pts {
                        ix.pt_users.remove(&(p, id));
                    }
                    ix.n_ops -= o.ops.len();
                } else {
                    carried.tex_refs = o.tex_refs;
                    carried.tex_ids = o.tex_ids;
                    carried.meshes = o.meshes;
                    carried.mms = o.mms;
                    carried.pts = o.pts;
                    carried.ops = o.ops;
                }
                if new_item.is_none() {
                    ix.n_tex_unsup -= o.tex_unsup.len();
                    ix.n_mesh_unsup -= o.mesh_unsup as usize;
                    ix.n_mm_unsup -= o.mm_unsup as usize;
                    ix.n_pt_unsup -= o.pt_unsup as usize;
                    ix.n_mat_unsup -= o.mat_unsup as usize;
                    if let Some(e) = o.eff {
                        ix.eff_users.remove(&(e, id));
                    }
                    // Children that inherit through this item see a different chain now.
                    eff_work.extend(users(&ix.claims, item_key(id)));
                } else {
                    carried.tex_unsup = o.tex_unsup;
                    carried.mesh_unsup = o.mesh_unsup;
                    carried.mm_unsup = o.mm_unsup;
                    carried.pt_unsup = o.pt_unsup;
                    carried.eff = o.eff;
                    carried.mat_unsup = o.mat_unsup;
                    if !same_parent {
                        if let Some(p) = new_item.and_then(|n| n.parent.as_ref()) {
                            ix.touched.push(pkey(p));
                        }
                    }
                }
            } else if let Some(p) = new_item.and_then(|n| n.parent.as_ref()) {
                ix.touched.push(pkey(p));
                if !all {
                    // A new item may complete an inheritance chain for existing children.
                    eff_work.extend(users(&ix.claims, item_key(id)));
                }
            }
            let Some(it) = new_item else {
                if had_old {
                    ix.item.remove(&id);
                }
                continue;
            };
            let mut e = carried;
            e.parent = it.parent.as_ref().map(pkey);
            e.draw_index = it.draw_index;
            e.drawing = !it.commands.list.is_empty() || !it.children.is_empty();
            e.material = it.material;
            e.upm = it.use_parent_material;
            if cmds_changed || !had_old {
                e.tex_refs.clear();
                e.tex_ids.clear();
                e.meshes.clear();
                e.mms.clear();
                e.pts.clear();
                e.ops.clear();
                for (k, c) in it.commands.list.iter().enumerate() {
                    if let (Some(t), Some(m)) = (c.tex(), rs_method(c)) {
                        e.tex_refs.push((t, m));
                    }
                    if let Command::Mesh { mesh, .. } = c {
                        e.meshes.push(*mesh);
                    }
                    if let Command::Multimesh { multimesh, .. } = c {
                        e.mms.push(*multimesh);
                    }
                    if let Command::Particles { particles, .. } = c {
                        e.pts.push(*particles);
                    }
                    if let Command::Unsupported { name, reason } = c {
                        let commands = &it.commands.list;
                        if !e.ops.iter().any(|&(j, r)| r == reason.as_str() && matches!(&commands[j as usize], Command::Unsupported { name: n, .. } if n == name)) {
                            e.ops.push((k as u32, reason.as_str()));
                        }
                    }
                }
                sorted_dedup(&mut e.tex_refs);
                e.tex_ids.extend(e.tex_refs.iter().map(|&(t, _)| t));
                e.tex_ids.dedup();
                sorted_dedup(&mut e.meshes);
                sorted_dedup(&mut e.mms);
                sorted_dedup(&mut e.pts);
                for &t in &e.tex_ids {
                    ix.tex_users.insert((t, id));
                }
                for &m in &e.meshes {
                    ix.mesh_users.insert((m, id));
                }
                for &m in &e.mms {
                    ix.mm_users.insert((m, id));
                }
                for &p in &e.pts {
                    ix.pt_users.insert((p, id));
                }
                ix.n_ops += e.ops.len();
            }
            if let Some(p) = e.parent {
                if !keep_claim {
                    ix.claims.insert((p, id));
                }
                if e.drawing && !keep_group {
                    ix.group_add(p, e.draw_index, id);
                }
            }
            if let Some(m) = e.material {
                if !keep_material {
                    ix.mat_users.insert((m, id));
                }
            }
            ix.item.insert(id, e);
            texu_check.push(id);
            meshu_check.push(id);
            eff_work.push(id);
        }

        // Items: derived unsupported-texture.
        if !all {
            for &t in &u_changed {
                texu_check.extend(users(&ix.tex_users, t));
            }
        }
        for &id in &texu_check {
            let Some(e) = ix.item.get(&id) else { continue };
            let mut methods: Vec<u8> = e
                .tex_refs
                .iter()
                .filter(|&&(t, _)| ix.tex.get(&t).is_some_and(|x| x.u))
                .map(|&(_, m)| m)
                .collect();
            sorted_dedup(&mut methods);
            let e = ix.item.get_mut(&id).unwrap();
            if methods != e.tex_unsup {
                ix.n_tex_unsup = ix.n_tex_unsup + methods.len() - e.tex_unsup.len();
                e.tex_unsup = methods;
            }
        }
        // unsupported-mesh.
        if !all {
            for &m in &mesh_changed {
                meshu_check.extend(users(&ix.mesh_users, m));
            }
        }
        for &id in &meshu_check {
            let Some(e) = ix.item.get(&id) else { continue };
            let nu = e
                .meshes
                .iter()
                .any(|m| ix.mesh.get(m) == Some(&EntryStatus::Unsupported));
            let e = ix.item.get_mut(&id).unwrap();
            if nu != e.mesh_unsup {
                if nu {
                    ix.n_mesh_unsup += 1;
                } else {
                    ix.n_mesh_unsup -= 1;
                }
                e.mesh_unsup = nu;
            }
        }
        // unsupported-multimesh (/11): the items meshu_check visits, plus the users of every
        // multimesh whose status changed.
        // unsupported-particles (/12): likewise, with the users of every emitter whose status
        // changed.
        let mut ptu_check = meshu_check.clone();
        {
            let mut mmu_check = meshu_check;
            if !all {
                for &m in &mm_changed {
                    mmu_check.extend(users(&ix.mm_users, m));
                }
            }
            for &id in &mmu_check {
                let Some(e) = ix.item.get(&id) else { continue };
                let nu = e
                    .mms
                    .iter()
                    .any(|m| ix.mm.get(m) == Some(&EntryStatus::Unsupported));
                let e = ix.item.get_mut(&id).unwrap();
                if nu != e.mm_unsup {
                    if nu {
                        ix.n_mm_unsup += 1;
                    } else {
                        ix.n_mm_unsup -= 1;
                    }
                    e.mm_unsup = nu;
                }
            }
        }
        if !all {
            for &p in &pt_changed {
                ptu_check.extend(users(&ix.pt_users, p));
            }
        }
        for &id in &ptu_check {
            let Some(e) = ix.item.get(&id) else { continue };
            let nu = e
                .pts
                .iter()
                .any(|p| ix.pt.get(p) == Some(&EntryStatus::Unsupported));
            let e = ix.item.get_mut(&id).unwrap();
            if nu != e.pt_unsup {
                if nu {
                    ix.n_pt_unsup += 1;
                } else {
                    ix.n_pt_unsup -= 1;
                }
                e.pt_unsup = nu;
            }
        }
        // Effective materials and unsupported-material (/5).
        while let Some(id) = eff_work.pop() {
            let Some(e) = ix.item.get(&id) else { continue };
            let ne = walk_eff(st, id);
            if ne == e.eff {
                if all {
                    matu_check.push(id);
                }
                continue;
            }
            if let Some(o) = e.eff {
                ix.eff_users.remove(&(o, id));
            }
            if let Some(n) = ne {
                ix.eff_users.insert((n, id));
            }
            ix.item.get_mut(&id).unwrap().eff = ne;
            matu_check.push(id);
            if !all {
                for c in users(&ix.claims, item_key(id)) {
                    if ix.item.get(&c).is_some_and(|x| x.upm) {
                        eff_work.push(c);
                    }
                }
            }
        }
        if !all {
            for &m in &mat_changed {
                matu_check.extend(users(&ix.eff_users, m));
            }
        }
        for &id in &matu_check {
            let Some(e) = ix.item.get(&id) else { continue };
            let nu = e.eff.and_then(|m| ix.mat.get(&m)).is_some_and(|m| m.unsup);
            let e = ix.item.get_mut(&id).unwrap();
            if nu != e.mat_unsup {
                if nu {
                    ix.n_mat_unsup += 1;
                } else {
                    ix.n_mat_unsup -= 1;
                }
                e.mat_unsup = nu;
            }
        }
    }
}

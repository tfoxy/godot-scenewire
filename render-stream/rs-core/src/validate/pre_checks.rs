//! Transaction checks before applying state changes.

use super::*;

impl Validator {
    /// Everything `accept` checks before `applyTransaction`, in order.
    pub(super) fn pre_checks(&mut self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        let schema =
            |d: String| Error::new("meta-schema", format!("record at offset {offset}: {d}"));
        if tx.unknown_items.is_some() != self.session.unknown_item_skip {
            return Err(schema(
                "\"unknown_items\" must be present exactly when the session declares unknown_item_policy \"skip\"".into(),
            ));
        }
        // render-stream.md "Canvas 2D": the keys and the `canvas` shape follow the grant.
        let mismatch = if self.session.canvas2d.is_some() {
            if tx.textures.iter().any(|t| t.reason == Some("canvas-texture-channel")) {
                return Err(schema(
                    "texture reason \"canvas-texture-channel\" is not used under the canvas2d grant"
                        .into(),
                ));
            }
            tx.root_view.is_none()
                || tx
                    .textures
                    .iter()
                    .any(|t| t.canvas.as_ref().is_some_and(|c| c.maps.is_none()))
        } else {
            if tx.unsupported.iter().any(|u| u.reason == "canvas-texture-channel") {
                return Err(schema(
                    "a canvas-texture-channel entry needs the canvas2d grant".into(),
                ));
            }
            tx.root_view.is_some()
                || !tx.globals.is_empty()
                || !tx.removed_globals.is_empty()
                || !tx.map_shading.is_empty()
        };
        let version = self.session.canvas2d.map_or(0, |g| g.version);
        let has_ungranted_item = version < 3
            && tx.items.iter().any(|it| {
                it.light_mask != 1 || (version < 2 && it.skeleton.is_some())
            });
        let has_skeleton_data = tx.skeleton_f32.is_some() || !tx.skeletons.is_empty()
            || !tx.removed_skeletons.is_empty();
        let has_light_data = tx.light_f32.is_some() || !tx.lights.is_empty()
            || !tx.removed_lights.is_empty();
        if mismatch
            || has_ungranted_item
            || (version < 2 && has_skeleton_data)
            || (version < 3
                && (has_light_data
                    || tx.unsupported.iter().any(|u| light_unsupported_op(u.reason).is_some())))
        {
            return Err(Error::new(
                "canvas2d-grant",
                format!(
                    "record at offset {offset}: a transaction key or a \"canvas\" shape does not match the session's canvas2d grant"
                ),
            ));
        }
        // PM1 rule 8: an add_multimesh needs a session whose features.ops lists it.
        if !self.mm_op_declared && tx.cmds.iter().any(|c| c.op == Op::Multimesh) {
            return Err(schema(
                "an add_multimesh command in a session whose features.ops lacks \"add_multimesh\"".into(),
            ));
        }
        // render-stream.md "Session record": the particles keys, `particle_emits`, `pt_f32` and
        // add_particles need a session whose features.ops lists add_particles.
        if !self.pt_op_declared {
            let what = if !tx.particles.is_empty() {
                Some("a \"particles\" key")
            } else if !tx.removed_particles.is_empty() {
                Some("a \"removed_particles\" key")
            } else if !tx.particle_emits.is_empty() {
                Some("a \"particle_emits\" key")
            } else if tx.has_pt_f32 {
                Some("a \"pt_f32\" block")
            } else if tx.cmds.iter().any(|c| c.op == Op::Particles) {
                Some("an add_particles command")
            } else {
                None
            };
            if let Some(what) = what {
                return Err(schema(format!(
                    "{what} in a session whose features.ops lacks \"add_particles\""
                )));
            }
        }
        // render-stream.md "Session record": under "off" or "unavailable" every /16
        // addition is unknown.
        if !self.viewports_on {
            let what = if !tx.removed_viewports.is_empty() {
                Some("a \"removed_viewports\" key")
            } else if !tx.viewports.is_empty() {
                Some("a \"viewports\" key")
            } else if tx.has_viewport_f32 {
                Some("a \"viewport_f32\" block")
            } else if tx
                .textures
                .iter()
                .any(|t| matches!(t.kind, TextureKind::Viewport | TextureKind::Proxy))
            {
                Some("a \"viewport\" or \"proxy\" texture")
            } else if tx.textures.iter().any(|t| t.reason == Some("proxy-unresolved")) {
                Some("texture reason \"proxy-unresolved\"")
            } else if tx
                .unsupported
                .iter()
                .any(|u| meta::VIEWPORT_SESSION_REASONS.contains(&u.reason))
            {
                Some("a \"viewport-*\" unsupported reason")
            } else {
                None
            };
            if let Some(what) = what {
                return Err(schema(format!(
                    "{what} in a session whose \"viewports\" is not \"on\""
                )));
            }
        }
        // checkIdOrdering / checkIdListAscendingNoDup, in the TypeScript's concatenation order.
        let ordering = |label: &str, ids: &mut dyn Iterator<Item = i64>| -> Result<(), Error> {
            let mut prev: Option<i64> = None;
            for id in ids {
                if let Some(p) = prev {
                    if id == p {
                        return Err(Error::new(
                            "duplicate-id",
                            format!("record at offset {offset}: {label} id {id} repeats"),
                        ));
                    }
                    if id < p {
                        return Err(schema(format!("{label} are not sorted by id ascending")));
                    }
                }
                prev = Some(id);
            }
            Ok(())
        };
        let ascending = |label: &str, ids: &[i64]| -> Result<(), Error> {
            if ids.windows(2).any(|w| w[1] <= w[0]) {
                return Err(schema(format!("{label} is not strictly ascending")));
            }
            Ok(())
        };
        ordering("canvases", &mut tx.canvases.iter().map(|c| c.id as i64))?;
        ordering("items", &mut tx.items.iter().map(|c| c.id as i64))?;
        ordering("textures", &mut tx.textures.iter().map(|c| c.id as i64))?;
        ascending("removed_canvases", &tx.removed_canvases)?;
        ascending("removed_items", &tx.removed_items)?;
        ascending("removed_textures", &tx.removed_textures)?;
        ordering("meshes", &mut tx.meshes.iter().map(|c| c.id as i64))?;
        ascending("removed_meshes", &tx.removed_meshes)?;
        ordering("shaders", &mut tx.shaders.iter().map(|c| c.id as i64))?;
        ordering("materials", &mut tx.materials.iter().map(|c| c.id as i64))?;
        ascending("removed_shaders", &tx.removed_shaders)?;
        ascending("removed_materials", &tx.removed_materials)?;
        ordering(
            "multimeshes",
            &mut tx.multimeshes.iter().map(|c| c.id as i64),
        )?;
        ascending("removed_multimeshes", &tx.removed_multimeshes)?;
        ordering("particles", &mut tx.particles.iter().map(|c| c.id as i64))?;
        ascending("removed_particles", &tx.removed_particles)?;
        // /16: `removed_viewports` as the other removed lists; the order of `viewports` is
        // `viewport-entry`'s.
        ascending("removed_viewports", &tx.removed_viewports)?;
        ordering("skeletons", &mut tx.skeletons.iter().map(|s| i64::from(s.id)))?;
        ascending("removed_skeletons", &tx.removed_skeletons)?;
        ordering("lights", &mut tx.lights.iter().map(|s| i64::from(s.id)))?;
        ascending("removed_lights", &tx.removed_lights)?;
        // W11d: after a transport skip ([`Validator::transport_skip`]) the next transaction is
        // the full one the resync forces, at any later seq.
        let skipped = self.skipping && tx.is_full() && tx.seq > self.prev_seq;
        if skipped {
            self.skipped_tx += tx.seq - self.prev_seq - 1;
        }
        if tx.seq != self.prev_seq + 1 && !skipped {
            return Err(Error::new(
                "seq-gap",
                format!(
                    "record at offset {offset}: seq {}, expected {}",
                    tx.seq,
                    self.prev_seq + 1
                ),
            ));
        }
        self.check_patch_rules(offset)?;
        let tx = &self.tx;
        if let Some(p) = self.prev_frame {
            if tx.frame <= p {
                return Err(Error::new(
                    "frame-order",
                    format!(
                        "record at offset {offset}: frame {} does not increase from {p}",
                        tx.frame
                    ),
                ));
            }
        }
        // cmd-offset / cmd-int-offset / mesh-offset / param-offset.
        let mut running = 0u64;
        let mut running_int = 0u64;
        for it in &tx.items {
            let Some(r) = it.commands else { continue };
            for c in r.of(&tx.cmds) {
                if matches!(
                    c.op,
                    Op::Unsupported | Op::ClipIgnore | Op::Multimesh | Op::Particles
                ) {
                    continue;
                }
                if c.f != running {
                    return Err(Error::new(
                        "cmd-offset",
                        format!(
                            "record at offset {offset}: {} f={}, expected {running}",
                            c.op.as_str(),
                            c.f
                        ),
                    ));
                }
                running = running.saturating_add(c.float_count());
                if c.op == Op::TriangleArray {
                    if c.i != running_int {
                        return Err(Error::new(
                            "cmd-int-offset",
                            format!(
                                "record at offset {offset}: {} i={}, expected {running_int}",
                                c.op.as_str(),
                                c.i
                            ),
                        ));
                    }
                    running_int = running_int.saturating_add(c.indices);
                }
            }
        }
        let mut mesh_floats = 0u64;
        for m in &tx.meshes {
            let Some(f) = m.f else { continue };
            if f != mesh_floats {
                return Err(Error::new(
                    "mesh-offset",
                    format!(
                        "record at offset {offset}: mesh {} f={f}, expected {mesh_floats}",
                        m.id
                    ),
                ));
            }
            mesh_floats += 6;
        }
        let mut param_floats = 0u64;
        {
            let mut check = |p: &meta::ParamMeta,
                             wherein: &dyn Fn() -> String|
             -> Result<(), Error> {
                if p.f != param_floats {
                    return Err(Error::new(
                        "param-offset",
                        format!("record at offset {offset}: {} param \"{}\" f={}, expected {param_floats}", wherein(), p.name, p.f),
                    ));
                }
                param_floats =
                    param_floats.saturating_add(p.n.saturating_mul(p.ty.components() as u64));
                Ok(())
            };
            for m in &tx.materials {
                for p in m.params.of(&tx.params) {
                    check(p, &|| format!("material {}", m.id))?;
                }
            }
            for it in &tx.items {
                for p in it.instance_params.of(&tx.params) {
                    check(p, &|| format!("item {} instance", it.id))?;
                }
            }
            for p in &tx.globals {
                check(p, &|| "global".into())?;
            }
        }
        // render-stream.md "Canvas 2D": after the globals, the map shading of the listed canvas
        // textures in table order, then the root clear colour.
        let shading = tx.map_shading.iter().map(|&(_, f)| f);
        for f in shading.chain(tx.root_view.map(|v| v.f)) {
            if f != param_floats {
                return Err(Error::new(
                    "param-offset",
                    format!("record at offset {offset}: canvas2d floats f={f}, expected {param_floats}"),
                ));
            }
            param_floats = param_floats.saturating_add(4);
        }
        // P3-TM (render-stream.md "Transaction record"): the host's shader time is param_f64's last
        // float, after the materials' and the items' instance parameters.
        if let Some(f) = tx.shader_time_f {
            if f != param_floats {
                return Err(Error::new(
                    "shader-time",
                    format!("record at offset {offset}: shader_time f={f}, expected {param_floats}"),
                ));
            }
            param_floats += 1;
        }
        // backbuffer-offset (render-stream.md "Transaction blocks").
        let mut backbuffer_floats = 0u64;
        for it in &tx.items {
            let slots = [
                ("canvas_group", it.canvas_group.map(|g| g.f), 2u64),
                ("copy_to_backbuffer", it.copy_to_backbuffer, 4u64),
            ];
            for (key, f, n) in slots {
                let Some(f) = f else { continue };
                if f != backbuffer_floats {
                    return Err(Error::new(
                            "backbuffer-offset",
                            format!(
                                "record at offset {offset}: item {} {key} f={f}, expected {backbuffer_floats}",
                                it.id
                            ),
                        ));
                }
                backbuffer_floats += n;
            }
        }
        let stride: u64 = 10;
        let count = |i: usize| tx.blocks.get(i).map(|b| b.count);
        self.check_dynamic_meshes(offset)?;
        self.check_multimeshes(offset)?;
        self.check_particles(offset)?;
        let expected_canvas = stride * tx.canvases.len() as u64;
        if count(1) != Some(expected_canvas) {
            let code = "canvas-offset";
            return Err(Error::new(
                code,
                format!(
                    "record at offset {offset}: block \"canvas_f32\" declares count {}, expected {expected_canvas}",
                    count(1).unwrap_or(0)
                ),
            ));
        }
        let mut expected: Vec<(usize, u64)> = vec![(0, 18 * tx.items.len() as u64), (2, running)];
        expected.push((3, running_int));
        expected.push((4, mesh_floats));
        expected.push((5, param_floats));
        expected.push((6, backbuffer_floats));
        for (i, n) in expected {
            if count(i) != Some(n) {
                return Err(Error::new(
                    if i == 6 {
                        "backbuffer-offset"
                    } else {
                        "block-count"
                    },
                    format!(
                        "record at offset {offset}: block \"{}\" declares count {}, expected {n}",
                        meta::TRANSACTION_BLOCK_NAMES[i],
                        count(i).unwrap_or(0)
                    ),
                ));
            }
        }
        let expected_status = if tx.failures.is_empty() {
            TxStatus::Ok
        } else {
            TxStatus::CaptureFailure
        };
        if tx.status != Some(expected_status) {
            return Err(schema(format!(
                "status \"{}\" disagrees with failures.length {}",
                tx.status.map(|s| s.as_str()).unwrap_or("?"),
                tx.failures.len()
            )));
        }
        Ok(())
    }

    /// /11 (render-stream.md "Meshes", decision 4): per mesh entry
    /// `mesh-dynamic`, then `mesh-u8-offset` over the entries and `mesh_u8`'s count, then
    /// `payload-size` on each body; then `mm-offset` (decision 3: no multimesh entry claims a
    /// float until PM1). Runs against the base state (before resolving).
    fn check_dynamic_meshes(&self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        let full = tx.is_full();
        let md = |d: String| Error::new("mesh-dynamic", format!("record at offset {offset}: {d}"));
        for m in &tx.meshes {
            let n_dyn = m.surfaces.iter().filter(|s| s.hash.is_none()).count();
            if m.status != EntryStatus::Ok {
                if m.u8.is_some() {
                    return Err(md(format!(
                        "mesh {} is \"{}\" but carries a non-null u8",
                        m.id,
                        m.status.as_str()
                    )));
                }
                if n_dyn > 0 {
                    return Err(md(format!(
                        "mesh {} is \"{}\" but has a dynamic (hash null) surface",
                        m.id,
                        m.status.as_str()
                    )));
                }
                continue;
            }
            if n_dyn > 0 && n_dyn < m.surfaces.len() {
                return Err(md(format!(
                    "mesh {} mixes static and dynamic surfaces",
                    m.id
                )));
            }
            if n_dyn == 0 {
                if m.u8.is_some() {
                    return Err(md(format!(
                        "mesh {} is static (or has no surface) but carries a non-null u8",
                        m.id
                    )));
                }
                continue;
            }
            if m.u8.is_none() {
                // "The bytes you hold": only in a patch whose base entry was already dynamic,
                // with the same surface count and shapes.
                let held = !full
                    && self.state.meshes.get(&m.id).is_some_and(|old| {
                        old.is_dynamic()
                            && old.surfaces.len() == m.surfaces.len()
                            && old
                                .surfaces
                                .iter()
                                .zip(&m.surfaces)
                                .all(|(a, b)| same_shape(a, b))
                    });
                if !held {
                    return Err(md(format!(
                        "dynamic mesh {} has a null u8, but {}",
                        m.id,
                        if full {
                            "the transaction is full"
                        } else {
                            "its base entry is not a dynamic mesh of the same shape"
                        }
                    )));
                }
            }
        }
        let mut running = 0u64;
        for m in &tx.meshes {
            let Some(at) = m.u8 else { continue };
            if at != running {
                return Err(Error::new(
                    "mesh-u8-offset",
                    format!(
                        "record at offset {offset}: mesh {} u8={at}, expected {running}",
                        m.id
                    ),
                ));
            }
            for s in &m.surfaces {
                running = running.saturating_add(s.payload_bytes as u64);
            }
        }
        let u8_count = tx.blocks.get(7).map(|b| b.count).unwrap_or(0);
        if u8_count != running {
            return Err(Error::new(
                "mesh-u8-offset",
                format!(
                    "record at offset {offset}: block \"mesh_u8\" declares count {u8_count}, the meshes' bodies total {running}"
                ),
            ));
        }
        for m in &tx.meshes {
            if m.status != EntryStatus::Ok {
                continue;
            }
            for (k, s) in m.surfaces.iter().enumerate() {
                if s.hash.is_some() {
                    continue;
                }
                let need = payload::mesh_body_bytes(s.format, s.vertex_count, s.index_count);
                if need != s.payload_bytes as u128 {
                    return Err(Error::new(
                        "payload-size",
                        format!(
                            "record at offset {offset}: mesh {} surface {k}'s body is payload_bytes {}, its shape needs {need}",
                            m.id, s.payload_bytes
                        ),
                    ));
                }
            }
        }
        Ok(())
    }

    /// /11: per multimesh entry
    /// `multimesh-entry` (its shape, then the `buffer_f` rule), then `multimesh-version` (the JSON
    /// fields against the entry the last transaction carrying it resolved to), then `mm-offset`
    /// over the entries and `mm_f32`'s count. Runs against the base state (before resolving),
    /// after the mesh rules. `multimesh-ref` runs on the resolved state (`check_invariants`).
    fn check_multimeshes(&self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        let full = tx.is_full();
        let me = |id: Id, d: &str| {
            Error::new(
                "multimesh-entry",
                format!("record at offset {offset}: multimesh {id}: {d}"),
            )
        };
        for m in &tx.multimeshes {
            let shape = match m.status {
                EntryStatus::Ok => {
                    if m.reason.is_some() {
                        Some("an \"ok\" entry has a non-null reason")
                    } else if m.format != MultimeshFormat::D2 {
                        Some("an \"ok\" entry's format is not \"2d\"")
                    } else if m.aabb_f.is_none() {
                        Some("an \"ok\" entry has a null aabb_f")
                    } else if m.visible > m.instances {
                        Some("an \"ok\" entry's visible exceeds its instances")
                    } else {
                        None
                    }
                }
                EntryStatus::Unsupported => {
                    if m.reason.is_none() {
                        Some("an \"unsupported\" entry has a null reason")
                    } else if m.aabb_f.is_none() {
                        Some("an \"unsupported\" entry has a null aabb_f")
                    } else if m.buffer_f.is_some() {
                        Some("an \"unsupported\" entry has a non-null buffer_f")
                    } else {
                        None
                    }
                }
                EntryStatus::Freed => {
                    if m.reason.is_some()
                        || m.mesh.is_some()
                        || m.format != MultimeshFormat::D2
                        || m.colors
                        || m.custom
                        || m.instances != 0
                        || m.visible != -1
                        || m.aabb_f.is_some()
                        || m.buffer_f.is_some()
                    {
                        Some("a \"freed\" entry must be {reason: null, mesh: null, format: \"2d\", colors: false, custom: false, instances: 0, visible: -1, aabb_f: null, buffer_f: null}")
                    } else {
                        None
                    }
                }
            };
            if let Some(d) = shape {
                return Err(me(m.id, d));
            }
            // Rule 3: a null buffer_f on an `ok` entry means "the floats you hold", legal only in a
            // patch whose base entry is `ok` with the same instances, format, colors and custom.
            if m.status == EntryStatus::Ok && m.buffer_f.is_none() {
                let held = !full
                    && self.state.multimeshes.get(&m.id).is_some_and(|b| {
                        b.status == EntryStatus::Ok
                            && b.instances == m.instances
                            && b.format == m.format
                            && b.colors == m.colors
                            && b.custom == m.custom
                    });
                if !held {
                    return Err(me(
                        m.id,
                        &format!(
                            "an \"ok\" entry has a null buffer_f, but {}",
                            if full {
                                "the transaction is full"
                            } else if !self.state.multimeshes.contains_key(&m.id) {
                                "the entry is new to the table"
                            } else {
                                "its base entry is not \"ok\" with the same instances, format, colors and custom"
                            }
                        ),
                    ));
                }
            }
        }
        for m in &tx.multimeshes {
            if let Some(p) = self.last_multimesh.get(&m.id) {
                if m.version < p.version || (m.version == p.version && !mm_fields_equal(p, m)) {
                    return Err(Error::new(
                        "multimesh-version",
                        format!(
                            "record at offset {offset}: multimesh {}'s version {} {} (earlier entry: version {})",
                            m.id,
                            m.version,
                            if m.version < p.version {
                                "decreased"
                            } else {
                                "did not move, but the entry changed"
                            },
                            p.version
                        ),
                    ));
                }
            }
        }
        let mut running = 0u64;
        for m in &tx.multimeshes {
            for (key, at, n) in [
                ("aabb_f", m.aabb_f, 6u64),
                ("buffer_f", m.buffer_f, m.buffer_floats()),
            ] {
                let Some(at) = at else { continue };
                if at != running {
                    return Err(Error::new(
                        "mm-offset",
                        format!(
                            "record at offset {offset}: multimesh {} {key}={at}, expected {running}",
                            m.id
                        ),
                    ));
                }
                running = running.saturating_add(n);
            }
        }
        let mm = tx.blocks.get(8).map(|b| b.count).unwrap_or(0);
        if mm != running {
            return Err(Error::new(
                "mm-offset",
                format!(
                    "record at offset {offset}: block \"mm_f32\" declares count {mm}, the multimesh entries claim {running}"
                ),
            ));
        }
        Ok(())
    }

    /// `checkPatchRules`.
    /// /12: per particles entry
    /// `particles-entry` (shape), then `particles-version` (the JSON fields against the entry the
    /// last transaction carrying it resolved to), then `particle-emits` over the emit list, then
    /// `pt-offset` over the entries, the emits and `pt_f32`'s count. Runs against the base state
    /// (before resolving); the float half of `particles-version` and `particles-ref` run on the
    /// resolved state.
    fn check_particles(&self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        let full = tx.is_full();
        let pe = |id: Id, d: &str| {
            Error::new(
                "particles-entry",
                format!("record at offset {offset}: particles {id}: {d}"),
            )
        };
        for p in &tx.particles {
            let shape = match p.status {
                EntryStatus::Ok => {
                    if p.reason.is_some() {
                        Some("an \"ok\" entry has a non-null reason")
                    } else if p.mode != ParticlesMode::D2 {
                        Some("an \"ok\" entry's mode is not \"2d\"")
                    } else if p.f.is_none() {
                        Some("an \"ok\" entry has a null f")
                    } else {
                        None
                    }
                }
                EntryStatus::Unsupported => {
                    if p.reason.is_none() {
                        Some("an \"unsupported\" entry has a null reason")
                    } else if p.f.is_none() {
                        Some("an \"unsupported\" entry has a null f")
                    } else {
                        None
                    }
                }
                EntryStatus::Freed => {
                    if p.reason.is_some()
                        || p.f.is_some()
                        || p.process_material.is_some()
                        || !p.draw_passes.is_empty()
                        || p.subemitter.is_some()
                    {
                        Some("a \"freed\" entry must be {reason: null, process_material: null, draw_passes: [], subemitter: null, f: null}")
                    } else {
                        None
                    }
                }
            };
            let shape = shape.or_else(|| {
                (p.trail_poses > 0 && !p.trails).then_some("trail_poses > 0 needs trails true")
            });
            if let Some(d) = shape {
                return Err(pe(p.id, d));
            }
        }
        for p in &tx.particles {
            if let Some(q) = self.last_particles.get(&p.id) {
                if p.version < q.version || (p.version == q.version && !pt_fields_equal(q, p)) {
                    return Err(Error::new(
                        "particles-version",
                        format!(
                            "record at offset {offset}: particles {}'s version {} {} (earlier entry: version {})",
                            p.id,
                            p.version,
                            if p.version < q.version {
                                "decreased"
                            } else {
                                "did not move, but the entry changed"
                            },
                            q.version
                        ),
                    ));
                }
            }
        }
        // particle-emits: each element names an `ok` or `unsupported` entry of the resolved table
        // (the transaction's own entry, else the base's kept one), with `restarts` at most the
        // entry's, and per emitter at most `emits` - the base's `emits` elements.
        if !tx.particle_emits.is_empty() {
            let em = |d: String| {
                Error::new(
                    "particle-emits",
                    format!("record at offset {offset}: {d}"),
                )
            };
            let base = &self.state.particles;
            let mut counts: FastMap<Id, i64> = FastMap::default();
            for e in &tx.particle_emits {
                let listed = tx.particles.iter().find(|p| p.id == e.particles);
                let removed = tx
                    .removed_particles
                    .binary_search(&(e.particles as i64))
                    .is_ok();
                let target = match listed {
                    Some(p) => Some((p.status, p.restarts, p.emits)),
                    None if full || removed => None,
                    None => base
                        .get(&e.particles)
                        .map(|b| (b.status, b.restarts, b.emits)),
                };
                let Some((_, restarts, emits)) =
                    target.filter(|t| t.0 != EntryStatus::Freed)
                else {
                    return Err(em(format!(
                        "an emit names particles {}, which is not an \"ok\" or \"unsupported\" entry",
                        e.particles
                    )));
                };
                if e.restarts > restarts {
                    return Err(em(format!(
                        "an emit on particles {} has restarts {}, over the entry's {restarts}",
                        e.particles, e.restarts
                    )));
                }
                let base_emits = if full {
                    0
                } else {
                    base.get(&e.particles).map_or(0, |b| b.emits)
                };
                let n = counts.entry(e.particles).or_insert(0);
                *n += 1;
                if *n > emits - base_emits {
                    return Err(em(format!(
                        "particles {} lists {} emits, over its emits {emits} - the base's {base_emits}",
                        e.particles, *n
                    )));
                }
            }
        }
        // pt-offset.
        let po = |d: String| Error::new("pt-offset", format!("record at offset {offset}: {d}"));
        let mut running = 0u64;
        for p in &tx.particles {
            let Some(f) = p.f else { continue };
            if f != running {
                return Err(po(format!(
                    "particles {} f={f}, expected {running}",
                    p.id
                )));
            }
            running = running.saturating_add(p.float_count());
        }
        for (i, e) in tx.particle_emits.iter().enumerate() {
            if e.f != running {
                return Err(po(format!(
                    "particle_emits[{i}] f={}, expected {running}",
                    e.f
                )));
            }
            running = running.saturating_add(PARTICLE_EMIT_FLOATS);
        }
        match tx.pt_f32() {
            None if running > 0 => Err(po(format!(
                "the particles claim {running} floats, but there is no \"pt_f32\" block"
            ))),
            None => Ok(()),
            Some(b) if b.count == 0 => Err(po(
                "block \"pt_f32\" is empty (an empty block is the absent block)".into(),
            )),
            Some(b) if b.count != running => Err(po(format!(
                "block \"pt_f32\" declares count {}, the particles claim {running}",
                b.count
            ))),
            Some(_) => Ok(()),
        }
    }

    fn check_patch_rules(&self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        let st = &self.state;
        let e = |code: &'static str, d: String| {
            Error::new(code, format!("record at offset {offset}: {d}"))
        };
        if tx.is_full() {
            if tx.base_seq.is_some()
                || !tx.removed_canvases.is_empty()
                || !tx.removed_items.is_empty()
                || !tx.removed_textures.is_empty()
                || (!tx.removed_meshes.is_empty())
                || (!tx.removed_shaders.is_empty() || !tx.removed_materials.is_empty())
                || !tx.removed_multimeshes.is_empty()
                || !tx.removed_particles.is_empty()
                || !tx.removed_viewports.is_empty()
                || !tx.removed_skeletons.is_empty()
                || !tx.removed_lights.is_empty()
                || !tx.removed_globals.is_empty()
            {
                return Err(e(
                    "patch-encoding",
                    "a full transaction carries a non-null base_seq or a non-empty removed list"
                        .into(),
                ));
            }
            return Ok(());
        }
        if self.session.stream.encoding == Encoding::Full {
            return Err(e(
                "patch-encoding",
                "a patch transaction in a stream whose session says encoding \"full\"".into(),
            ));
        }
        if self.tx_count == 0 {
            return Err(e(
                "patch-base",
                "the stream's first transaction is a patch".into(),
            ));
        }
        if tx.base_seq != Some(self.prev_seq) {
            return Err(e(
                "patch-base",
                format!(
                    "base_seq {} is not the previous transaction's seq {}",
                    tx.base_seq.map(|b| b.to_string()).unwrap_or("null".into()),
                    self.prev_seq
                ),
            ));
        }
        // Removed lists are strictly ascending (checked above), so "removed twice" cannot occur.
        fn absent<T>(
            label: &str,
            ids: &[i64],
            map: &crate::state::IdTable<T>,
        ) -> Option<String> {
            ids.iter()
                .find(|&&id| u32::try_from(id).map_or(true, |i| !map.contains_key(&i)))
                .map(|id| format!("removed {label} {id} is absent from the base"))
        }
        fn both(
            label: &str,
            removed: &[i64],
            present: &mut dyn Iterator<Item = Id>,
        ) -> Option<String> {
            if removed.is_empty() {
                return None;
            }
            for id in present {
                if removed.binary_search(&(id as i64)).is_ok() {
                    return Some(format!("{label} {id} is both removed and present"));
                }
            }
            None
        }
        let pr = |d: Option<String>| -> Result<(), Error> {
            d.map_or(Ok(()), |d| Err(e("patch-removed", d)))
        };
        pr(absent("canvas", &tx.removed_canvases, &st.canvases))?;
        pr(absent("item", &tx.removed_items, &st.items))?;
        pr(absent("texture", &tx.removed_textures, &st.textures))?;
        pr(both(
            "canvas",
            &tx.removed_canvases,
            &mut tx.canvases.iter().map(|c| c.id),
        ))?;
        pr(both(
            "item",
            &tx.removed_items,
            &mut tx.items.iter().map(|c| c.id),
        ))?;
        pr(both(
            "texture",
            &tx.removed_textures,
            &mut tx.textures.iter().map(|c| c.id),
        ))?;
        pr(absent("mesh", &tx.removed_meshes, &st.meshes))?;
        pr(both(
            "mesh",
            &tx.removed_meshes,
            &mut tx.meshes.iter().map(|c| c.id),
        ))?;
        pr(absent("shader", &tx.removed_shaders, &st.shaders))?;
        pr(both(
            "shader",
            &tx.removed_shaders,
            &mut tx.shaders.iter().map(|c| c.id),
        ))?;
        pr(absent("material", &tx.removed_materials, &st.materials))?;
        pr(both(
            "material",
            &tx.removed_materials,
            &mut tx.materials.iter().map(|c| c.id),
        ))?;
        pr(absent(
            "multimesh",
            &tx.removed_multimeshes,
            &st.multimeshes,
        ))?;
        pr(both(
            "multimesh",
            &tx.removed_multimeshes,
            &mut tx.multimeshes.iter().map(|c| c.id),
        ))?;
        pr(absent("particles", &tx.removed_particles, &st.particles))?;
        pr(both(
            "particles",
            &tx.removed_particles,
            &mut tx.particles.iter().map(|c| c.id),
        ))?;
        for name in &tx.removed_globals {
            let named = |other: &str| crate::json::js_cmp(other.as_bytes(), name.as_bytes());
            if st.globals.binary_search_by(|g| named(&g.name)).is_err() {
                return Err(e(
                    "patch-removed",
                    format!("removed global \"{name}\" is absent from the base"),
                ));
            }
            if tx.globals.binary_search_by(|g| named(&g.name)).is_ok() {
                return Err(e(
                    "patch-removed",
                    format!("global \"{name}\" is both removed and present"),
                ));
            }
        }
        pr(absent("light", &tx.removed_lights, &st.lights))?;
        pr(both("light", &tx.removed_lights, &mut tx.lights.iter().map(|s| s.id)))?;
        pr(absent("skeleton", &tx.removed_skeletons, &st.skeletons))?;
        pr(both("skeleton", &tx.removed_skeletons, &mut tx.skeletons.iter().map(|s| s.id)))?;
        pr(absent("viewport", &tx.removed_viewports, &st.viewports))?;
        pr(both(
            "viewport",
            &tx.removed_viewports,
            &mut tx.viewports.iter().map(|c| c.id),
        ))?;
        for it in &tx.items {
            if it.commands.is_none() {
                match st.items.get(&it.id) {
                    None => {
                        return Err(e(
                            "patch-commands",
                            format!("item {} is new but carries commands:null", it.id),
                        ))
                    }
                    Some(b) if b.content_version != it.content_version => {
                        return Err(e(
                            "patch-commands",
                            format!(
                                "item {}'s content_version changed but it carries commands:null",
                                it.id
                            ),
                        ))
                    }
                    _ => {}
                }
            }
        }
        Ok(())
    }
}

//! Resource, viewport and id checks, and transaction commit.

use super::*;

impl Validator {
    /// resource-missing / resource-payload: check changed entries and retained textures
    /// referring to a resource that arrived since the previous transaction.
    pub(super) fn check_resources(&self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        let inline_max = self.session.resources.inline_max_bytes;
        let astc_mode = self
            .session
            .resources
            .texture_delivery
            .as_ref()
            .is_some_and(|delivery| delivery.mode == "astc");
        let tail = "is not in the carried set C";
        let missing = |what: String, h: &Hash, pb: i64| {
            Error::new(
                "resource-missing",
                format!(
                    "record at offset {offset}: {what}'s hash {} (payload_bytes {pb} <= inline_max_bytes {inline_max}) {tail}",
                    h.to_hex()
                ),
            )
        };
        let check_texture = |t: &Texture| -> Result<(), Error> {
            if t.kind != TextureKind::Image || t.status != EntryStatus::Ok {
                return Ok(());
            }
            for variant in &t.variants {
                if let Some((hash, bytes)) = variant.opacity {
                    if let Some(carried) = self.carried.get(&hash) {
                        if !matches!(carried, Carried::Opacity { width, height, len }
                            if i64::from(*width) == t.width && i64::from(*height) == t.height
                                && *len as u64 == bytes)
                        {
                            return Err(Error::new("resource-payload",
                                format!("texture {} opacity map has the wrong shape or length", t.id)));
                        }
                    }
                }
            }
            let Some(h) = t.hash else { return Ok(()) };
            let required = t.payload_bytes <= inline_max;
            if required || astc_mode {
                match self.carried.get(&h) {
                    None if required => {
                        return Err(missing(format!("texture {}", t.id), &h, t.payload_bytes));
                    }
                    Some(Carried::Texture {
                        format,
                        width,
                        height,
                        mipmaps,
                        len,
                    }) => {
                        if t.format.as_deref() != Some(format.as_str())
                            || *width != t.width
                            || *height != t.height
                            || *mipmaps != t.mipmaps
                            || *len != t.payload_bytes
                        {
                            return Err(Error::new(
                            "resource-payload",
                            format!(
                                "record at offset {offset}: the resource for hash {} decodes as {format} {width}x{height}, texture {} declares {} {}x{}",
                                h.to_hex(),
                                t.id,
                                t.format.as_deref().unwrap_or("null"),
                                t.width,
                                t.height
                            ),
                        ));
                        }
                    }
                    Some(_) if astc_mode => {
                        return Err(Error::new(
                            "resource-payload",
                            format!("record at offset {offset}: texture {}'s decoded resource is not a GRT1 payload", t.id),
                        ));
                    }
                    _ => {}
                }
            }
            // a variant's payload, when this stream carries it, has the
            // entry's shape. Variants are never required to arrive as resource records.
            for v in &t.variants {
                if !astc_mode && t.payload_bytes > inline_max && !v.encoding.is_astc()
                {
                    continue;
                }
                let Some(carried) = self.carried.get(&v.hash) else {
                    continue;
                };
                let bad = |msg: String| {
                    Error::new(
                        "resource-payload",
                        format!("record at offset {offset}: {msg}"),
                    )
                };
                if v.encoding == VariantEncoding::Block || v.encoding.is_astc() {
                    let Some((want_w, want_h)) = v.encoding.body_size(t.width, t.height) else {
                        continue; // delivery-entry refused it
                    };
                    let ok = matches!(carried, Carried::Texture { format, width, height, mipmaps, len }
                        if v.format.as_deref() == Some(format.as_str())
                            && *width == want_w
                            && *height == want_h
                            && *mipmaps == t.mipmaps
                            && *len == v.payload_bytes);
                    if !ok {
                        return Err(bad(format!(
                            "the resource for {} variant {} of texture {} is not a {} {}x{} GRT1 payload of {} bytes",
                            v.encoding.as_str(),
                            v.hash.to_hex(),
                            t.id,
                            v.format.as_deref().unwrap_or("null"),
                            want_w,
                            want_h,
                            v.payload_bytes
                        )));
                    }
                } else {
                    let Carried::Ktx2 { shape, len } = carried else {
                        return Err(bad(format!(
                            "the resource for {} variant {} of texture {} is not a KTX2 file",
                            v.encoding.as_str(),
                            v.hash.to_hex(),
                            t.id
                        )));
                    };
                    payload::check_ktx2_shape(shape, v.encoding.as_str(), t.width, t.height, t.mipmaps)
                        .map_err(|e| {
                            Error::new(
                                e.code,
                                format!("{} (record at offset {offset}, texture {})", e, t.id),
                            )
                        })?;
                    if *len != v.payload_bytes {
                        return Err(Error::new(
                            "ktx2-shape",
                            format!(
                                "record at offset {offset}: texture {}'s {} variant declares {} bytes, the file has {len}",
                                t.id,
                                v.encoding.as_str(),
                                v.payload_bytes
                            ),
                        ));
                    }
                }
            }
            Ok(())
        };
        if tx.base_seq.is_none() || self.since_tx.is_empty() {
            for t in &tx.textures {
                check_texture(t)?;
            }
        } else {
            let fresh: std::collections::HashSet<_> = self.since_tx.iter().copied().collect();
            let mut ids: Vec<Id> = tx.textures.iter().map(|t| t.id).collect();
            for t in self.state.textures.values() {
                let mut newly_carried = false;
                texture_names(t, inline_max, &mut |hash, _, _| {
                    newly_carried |= fresh.contains(&hash);
                });
                if newly_carried {
                    ids.push(t.id);
                }
            }
            sorted_dedup(&mut ids);
            for id in ids {
                if let Some(t) = self.state.textures.get(&id) {
                    check_texture(t)?;
                }
            }
        }
        for m in &tx.meshes {
            if m.status != EntryStatus::Ok {
                continue;
            }
            for s in &m.surfaces {
                // /11: a dynamic surface has no payload hash (its body is in `mesh_u8`).
                let Some(sh) = s.hash else { continue };
                if s.payload_bytes > inline_max {
                    continue;
                }
                match self.carried.get(&sh) {
                    None => {
                        return Err(missing(
                            format!("mesh {}'s surface", m.id),
                            &sh,
                            s.payload_bytes,
                        ))
                    }
                    Some(Carried::Mesh {
                        primitive,
                        format,
                        vertex_count,
                        index_count,
                        len,
                    }) => {
                        if *primitive != s.primitive
                            || *format != s.format
                            || *vertex_count != s.vertex_count
                            || *index_count != s.index_count
                            || *len != s.payload_bytes
                        {
                            return Err(Error::new(
                                "resource-payload",
                                format!(
                                    "record at offset {offset}: the resource for hash {} decodes as {} vertex_count {vertex_count}, mesh {} declares {} vertex_count {}",
                                    sh.to_hex(),
                                    primitive.as_str(),
                                    m.id,
                                    s.primitive.as_str(),
                                    s.vertex_count
                                ),
                            ));
                        }
                    }
                    Some(_) => {}
                }
            }
        }
        for s in &tx.shaders {
            if s.status != EntryStatus::Ok || s.source != Some(ShaderSource::Payload) {
                continue;
            }
            let Some(h) = s.hash else { continue };
            if s.payload_bytes > inline_max {
                continue;
            }
            match self.carried.get(&h) {
                None => return Err(missing(format!("shader {}", s.id), &h, s.payload_bytes)),
                Some(Carried::Shader { len }) if *len != s.payload_bytes => {
                    return Err(Error::new(
                        "resource-payload",
                        format!(
                            "record at offset {offset}: the resource for hash {} is {len} bytes, shader {} declares payload_bytes {}",
                            h.to_hex(),
                            s.id,
                            s.payload_bytes
                        ),
                    ))
                }
                Some(_) => {}
            }
        }
        Ok(())
    }

    /// /16, after /15's rules: `viewport-offset` over the listed
    /// entries and `viewport_f32`, then on the resolved state `viewport-entry`,
    /// `viewport-parent-cycle`, the viewport half of `texture-ref` and `proxy-target`. The
    /// whole-state rules run when the transaction touched a viewport, a texture or a canvas (an
    /// untouched state passed them at the transaction that made it).
    pub(super) fn check_viewports(&self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        let st = &self.state;
        let r = &self.removed;
        let e = |code: &'static str, d: String| {
            Error::new(code, format!("record at offset {offset}, {}: {d}", where_(tx.seq)))
        };
        // viewport-offset. An entry with a wrong value has no judgeable offset: the check stops
        // there and `viewport-entry` reports the value.
        let first_bad = tx.viewports.iter().position(|v| v.bad.is_some());
        let mut running = 0u64;
        for vp in &tx.viewports[..first_bad.unwrap_or(tx.viewports.len())] {
            if vp.f != running {
                return Err(e(
                    "viewport-offset",
                    format!("viewport {} f={}, expected {running}", vp.id, vp.f),
                ));
            }
            running = running.saturating_add(vp.float_count());
        }
        let block = tx.viewport_f32_index().map(|i| tx.blocks[i].count);
        match (tx.viewports.is_empty(), block) {
            (false, None) => {
                return Err(e(
                    "viewport-offset",
                    "\"viewports\" is present, but there is no \"viewport_f32\" block".into(),
                ))
            }
            (true, Some(_)) => {
                return Err(e(
                    "viewport-offset",
                    "a \"viewport_f32\" block without \"viewports\"".into(),
                ))
            }
            (false, Some(n)) if first_bad.is_none() && n != running => {
                return Err(e(
                    "viewport-offset",
                    format!("block \"viewport_f32\" declares count {n}, the viewports claim {running}"),
                ))
            }
            _ => {}
        }
        let touched = !tx.viewports.is_empty()
            || !r.viewports.is_empty()
            || !tx.textures.is_empty()
            || !r.textures.is_empty()
            || !r.canvases.is_empty();
        if !touched {
            return Ok(());
        }
        // viewport-entry: the listed entries' values, then every resolved viewport's rows and
        // parent (a removed canvas or viewport can leave any of them dangling), then exactly one
        // ok viewport texture per resolved viewport.
        let mut prev: Option<Id> = None;
        for vp in &tx.viewports {
            if let Some(d) = &vp.bad {
                return Err(e("viewport-entry", format!("a viewports[] entry: {d}")));
            }
            if prev.is_some_and(|p| vp.id <= p) {
                return Err(e(
                    "viewport-entry",
                    format!("viewports are not strictly ascending by id at viewport {}", vp.id),
                ));
            }
            prev = Some(vp.id);
        }
        for vp in st.viewports.values() {
            if vp.canvases.windows(2).any(|w| w[1].canvas <= w[0].canvas) {
                return Err(e(
                    "viewport-entry",
                    format!("viewport {}'s canvases are not strictly ascending by canvas id", vp.id),
                ));
            }
            if let Some(c) = vp.canvases.iter().find(|c| !st.canvases.contains_key(&c.canvas)) {
                return Err(e(
                    "viewport-entry",
                    format!("viewport {}'s canvases row names canvas {}, which has no entry", vp.id, c.canvas),
                ));
            }
            if let Some(p) = vp.parent.filter(|&p| p != 0 && !st.viewports.contains_key(&p)) {
                return Err(e(
                    "viewport-entry",
                    format!("viewport {}'s parent {p} is neither null, 0 nor a viewport", vp.id),
                ));
            }
        }
        let mut surfaces: FastMap<Id, u32> = FastMap::default();
        for t in st.textures.values() {
            if t.kind == TextureKind::Viewport && t.status == EntryStatus::Ok {
                if let Some(v) = t.viewport {
                    *surfaces.entry(v).or_insert(0) += 1;
                }
            }
        }
        for vp in st.viewports.values() {
            match surfaces.get(&vp.id).copied().unwrap_or(0) {
                1 => {}
                n => {
                    return Err(e(
                        "viewport-entry",
                        format!("viewport {} has {n} \"ok\" viewport textures, expected exactly one", vp.id),
                    ))
                }
            }
        }
        // viewport-parent-cycle.
        let mut done: FastMap<Id, ()> = FastMap::default();
        let mut path: Vec<Id> = Vec::new();
        for &start in st.viewports.keys() {
            path.clear();
            let mut cur = start;
            loop {
                if done.contains_key(&cur) {
                    break;
                }
                path.push(cur);
                let next = match st.viewports.get(&cur).and_then(|v| v.parent) {
                    Some(p) if p != 0 && st.viewports.contains_key(&p) => p,
                    _ => break,
                };
                if path.contains(&next) {
                    return Err(e(
                        "viewport-parent-cycle",
                        format!("following parent from viewport {start} revisits viewport {next}"),
                    ));
                }
                cur = next;
            }
            for &p in &path {
                done.insert(p, ());
            }
        }
        // texture-ref, the viewport half: an ok viewport texture names a resolved viewport.
        for t in st.textures.values() {
            if t.kind == TextureKind::Viewport && t.status == EntryStatus::Ok {
                let v = t.viewport.unwrap_or(0);
                if !st.viewports.contains_key(&v) {
                    return Err(e(
                        "texture-ref",
                        format!("viewport texture {} names viewport {v}, which has no entry", t.id),
                    ));
                }
            }
        }
        // proxy-target: an ok proxy names (non-null) an entry of the resolved state, freed
        // included, whose kind is not proxy; an unsupported proxy's target is null; a freed
        // proxy's is not checked.
        for t in st.textures.values() {
            if t.kind != TextureKind::Proxy {
                continue;
            }
            match t.status {
                EntryStatus::Ok => {
                    let Some(x) = t.target else {
                        return Err(e(
                            "proxy-target",
                            format!("ok proxy {} has a null target", t.id),
                        ));
                    };
                    match st.textures.get(&x) {
                        None => {
                            return Err(e(
                                "proxy-target",
                                format!("proxy {} targets texture {x}, which has no entry", t.id),
                            ))
                        }
                        Some(y) if y.kind == TextureKind::Proxy => {
                            return Err(e(
                                "proxy-target",
                                format!("proxy {} targets texture {x}, another proxy", t.id),
                            ))
                        }
                        Some(_) => {}
                    }
                }
                EntryStatus::Unsupported => {
                    if let Some(x) = t.target {
                        return Err(e(
                            "proxy-target",
                            format!("unsupported proxy {} has target {x} (must be null)", t.id),
                        ));
                    }
                }
                EntryStatus::Freed => {}
            }
        }
        Ok(())
    }

    /// id-reused, against the previous transaction's ids.
    pub(super) fn check_id_reuse(&self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        fn check(
            validator: &Validator,
            k: usize,
            kind: &str,
            offset: usize,
            ids: impl Iterator<Item = Id>,
        ) -> Result<(), Error> {
            for (j, id) in ids.enumerate() {
                if validator.was_new[k][j] && id as i64 <= validator.max_id[k] {
                    return Err(Error::new(
                        "id-reused",
                        format!("record at offset {offset}: {kind} id {id} reappears after not being in the previous transaction"),
                    ));
                }
            }
            Ok(())
        }
        check(self, 0, "canvas", offset, tx.canvases.iter().map(|c| c.id))?;
        check(self, 1, "item", offset, tx.items.iter().map(|c| c.id))?;
        check(self, 2, "texture", offset, tx.textures.iter().map(|c| c.id))?;
        check(self, 3, "mesh", offset, tx.meshes.iter().map(|c| c.id))?;
        check(self, 4, "shader", offset, tx.shaders.iter().map(|c| c.id))?;
        check(self, 5, "material", offset, tx.materials.iter().map(|c| c.id))?;
        // render-stream.md "Non-root viewports": viewport ids, likewise. An entry with a wrong value
        // (a bad id included) is viewport-entry's, reported later, never id-reused.
        for (j, vp) in tx.viewports.iter().enumerate() {
            if vp.bad.is_none()
                && self.viewport_new.get(j) == Some(&true)
                && vp.id as i64 <= self.max_viewport_id
            {
                return Err(Error::new(
                    "id-reused",
                    format!("record at offset {offset}: viewport id {} reappears after not being in the previous transaction", vp.id),
                ));
            }
        }
        Ok(())
    }

    // --------------------------------------------------------------------------------- commit

    pub(super) fn commit(&mut self) {
        let tx = &mut self.tx;
        let st = &mut self.state;
        let full = tx.is_full();
        st.seq = tx.seq;
        st.frame = tx.frame;
        st.encoding = tx.encoding();
        st.status = tx.status.unwrap_or(TxStatus::Ok);
        st.failures = std::mem::take(&mut tx.failures);
        // WB (/11): a patch's null `unsupported` keeps the base's list.
        if !tx.unsupported_null {
            st.unsupported = tx
                .unsupported
                .drain(..)
                .map(|u| UnsupportedEntry {
                    op: u.op,
                    item: u.item.map(|i| i as Id),
                    reason: u.reason,
                })
                .collect();
        }
        st.unknown_items = tx.unknown_items;
        st.shader_time = self.shader_time;

        for t in &tx.textures {
            self.last_texture.insert(t.id, t.clone());
        }
        // PH2: the earlier entries are overwritten in place (no per-transaction reallocation).
        for m in &tx.meshes {
            let cur = &st.meshes[&m.id];
            match self.last_mesh.get_mut(&m.id) {
                Some(e) => e.assign_from(cur),
                None => {
                    self.last_mesh.insert(m.id, cur.clone());
                }
            }
        }
        for s in &tx.shaders {
            self.last_shader.insert(s.id, s.clone());
        }
        for m in &tx.materials {
            let cur = &st.materials[&m.id];
            match self.last_material.get_mut(&m.id) {
                Some(e) => e.assign_from(cur),
                None => {
                    self.last_material.insert(m.id, cur.clone());
                }
            }
        }
        for m in &tx.multimeshes {
            self.last_multimesh
                .insert(m.id, st.multimeshes[&m.id].clone());
        }
        for p in &tx.particles {
            self.last_particles
                .insert(p.id, st.particles[&p.id].clone());
        }
        let maxes = [
            tx.canvases.iter().map(|c| c.id).max(),
            tx.items.iter().map(|c| c.id).max(),
            tx.textures.iter().map(|c| c.id).max(),
            tx.meshes.iter().map(|c| c.id).max(),
            tx.shaders.iter().map(|c| c.id).max(),
            tx.materials.iter().map(|c| c.id).max(),
        ];
        for (k, m) in maxes.iter().enumerate() {
            if let Some(m) = m {
                self.max_id[k] = self.max_id[k].max(*m as i64);
            }
        }
        if let Some(m) = tx.viewports.iter().map(|c| c.id).max() {
            self.max_viewport_id = self.max_viewport_id.max(m as i64);
        }

        let d = &mut self.delta;
        d.clear();
        d.seq = tx.seq;
        d.full = full;
        d.canvases_upserted.extend(tx.canvases.iter().map(|c| c.id));
        d.items_upserted.extend(tx.items.iter().map(|c| c.id));
        d.items_commands.extend(
            tx.items
                .iter()
                .filter(|i| full || i.commands.is_some())
                .map(|i| i.id),
        );
        d.textures_upserted.extend(tx.textures.iter().map(|c| c.id));
        d.meshes_upserted.extend(tx.meshes.iter().map(|c| c.id));
        d.shaders_upserted.extend(tx.shaders.iter().map(|c| c.id));
        d.materials_upserted
            .extend(tx.materials.iter().map(|c| c.id));
        d.multimeshes_upserted
            .extend(tx.multimeshes.iter().map(|c| c.id));
        d.particles_upserted
            .extend(tx.particles.iter().map(|c| c.id));
        let r = &self.removed;
        d.canvases_removed.extend(&r.canvases);
        d.items_removed.extend(&r.items);
        d.textures_removed.extend(&r.textures);
        d.meshes_removed.extend(&r.meshes);
        d.shaders_removed.extend(&r.shaders);
        d.materials_removed.extend(&r.materials);
        d.multimeshes_removed.extend(&r.multimeshes);
        if !tx.lights.is_empty() {
            d.lights_upserted.extend(tx.lights.iter().map(|s| s.id));
        }
        if !r.lights.is_empty() {
            d.lights_removed.extend(&r.lights);
        }
        if !tx.skeletons.is_empty() {
            d.skeletons_upserted.extend(tx.skeletons.iter().map(|s| s.id));
        }
        if !r.skeletons.is_empty() {
            d.skeletons_removed.extend(&r.skeletons);
        }
        d.particles_removed.extend(&r.particles);
        d.defaults_changed =
            self.old_defaults != (st.default_texture_filter, st.default_texture_repeat);

        self.prev_seq = tx.seq;
        self.prev_frame = Some(tx.frame);
        self.tx_count += 1;
        if full {
            self.full_count += 1;
        } else {
            self.patch_count += 1;
        }
        self.commit_names();
        self.skipping = false;
        if let Some((p, m)) = self.motion.as_mut() {
            let (geometry, frames) = (&mut self.motion_geometry, &mut self.motion_frames);
            measure_motion(m, geometry, frames, p, &self.state, &self.undo, &self.delta, &self.idx);
        }
        // Recycle the replaced items' and materials' buffers. I1: an item or canvas entry in the
        // log (an identical entry is never logged) moves the items epoch.
        let mut items_changed = false;
        for u in self.undo.drain(..) {
            items_changed |= matches!(u, Undo::Item(..) | Undo::Canvas(..));
            match u {
                Undo::Item(_, Some(it), _) if self.item_pool.len() < 4096 => {
                    self.item_pool.push(it);
                }
                Undo::Material(_, Some(m)) if self.material_pool.len() < 1024 => {
                    self.material_pool.push(m);
                }
                _ => {}
            }
        }
        if items_changed {
            self.items_epoch += 1;
        }
    }
}

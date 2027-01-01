//! Planner preparation and apply orchestration.

use super::*;

impl Planner {
    // ------------------------------------------------------------------------- apply

    fn prepare<'a>(
        &self,
        st: &ResolvedState,
        payloads: &'a Payloads,
        textures: &[Id],
        meshes: &[Id],
        shaders: &BTreeSet<Id>,
    ) -> Result<Prepared<'a>, String> {
        let mut out = Prepared::default();
        for id in textures {
            let Some(e) = st.textures.get(id) else {
                continue;
            };
            if e.status != EntryStatus::Ok || e.kind != TextureKind::Image {
                continue;
            }
            let Some(chosen) = self.delivery.select(e) else {
                continue;
            };
            let resident = self.textures.get(id);
            let kept = resident.is_some_and(|t| t.holds(&self.delivery, e, chosen.hash))
                && !self.sab.reupload;
            let stale = self.sab.stale_texture
                && resident.is_some_and(|t| t.kind == TexKind::Image && &*t.format == "RGBA8");
            if kept || stale {
                continue;
            }
            if self.waits_for(&chosen.hash, payloads) {
                continue;
            }
            let decoded = if chosen.encoding == "uastc" {
                payloads.ktx2(&chosen.hash, e)?
            } else {
                payloads.texture(&chosen.hash)?
            };
            out.textures.insert(*id, decoded);
        }
        for id in meshes {
            let Some(e) = st.meshes.get(id) else {
                continue;
            };
            if e.status != EntryStatus::Ok || e.is_dynamic() {
                continue;
            }
            if self
                .missing_surfaces(*id, e)
                .any(|h| self.waits_for(&h, payloads))
            {
                continue;
            }
            for (k, h) in e.surfaces.iter().filter_map(|s| s.hash).enumerate() {
                let kept = self
                    .meshes
                    .get(id)
                    .filter(|m| m.hashes.get(k) == Some(&h))
                    .is_some_and(|m| m.surfaces.get(k).is_some());
                if !kept {
                    out.meshes.insert((*id, k), payloads.mesh(&h)?);
                }
            }
        }
        for id in shaders {
            let e = &st.shaders[id];
            let current = self.shaders.get(id).is_some_and(|s| s.hash == e.hash);
            if !current && e.source == Some(ShaderSource::Payload) {
                let h = e
                    .hash
                    .ok_or_else(|| format!("resource-invalid: shader {id} names no payload"))?;
                out.shaders.insert(*id, payloads.shader(&h)?);
            }
        }
        Ok(out)
    }

    /// Whether an apply with `payloads` leaves out what needs `h`.
    fn waits_for(&self, h: &Hash, payloads: &Payloads) -> bool {
        self.missing.contains(h) && !payloads.provided.contains_key(h)
    }

    /// Whether image `id` selects a missing payload that its resident texture does not hold.
    pub(super) fn image_missing(&self, st: &ResolvedState, id: Id) -> bool {
        if self.missing.is_empty() {
            return false;
        }
        let Some(e) = st.textures.get(&id) else {
            return false;
        };
        self.delivery.select(e).is_some_and(|s| {
            self.missing.contains(&s.hash)
                && !self
                    .textures
                    .get(&id)
                    .is_some_and(|t| t.holds(&self.delivery, e, s.hash))
        })
    }

    /// The missing payloads of mesh `id`'s surfaces, apart from those it is built from.
    fn missing_surfaces<'a>(&'a self, id: Id, e: &'a Mesh) -> impl Iterator<Item = Hash> + 'a {
        let held = self.meshes.get(&id).map_or(&[][..], |m| &m.hashes);
        let ok = e.status == EntryStatus::Ok && !e.is_dynamic();
        let hashes = e.surfaces.iter().filter_map(|s| s.hash).enumerate();
        hashes
            .filter(move |(k, h)| ok && self.missing.contains(h) && held.get(*k) != Some(h))
            .map(|(_, h)| h)
    }

    pub(super) fn mesh_missing(&self, st: &ResolvedState, id: Id) -> bool {
        st.meshes
            .get(&id)
            .is_some_and(|e| self.missing_surfaces(id, e).next().is_some())
    }

    /// Whether resident texture `id` shows content that its entry no longer has, while the new
    /// content is missing. A better encoding of the same content does not supersede it.
    fn superseded_by_missing(&self, st: &ResolvedState, id: Id) -> bool {
        self.image_missing(st, id) && {
            let (e, t) = (&st.textures[&id], &self.textures[&id]);
            !(t.kind == TexKind::Image
                && t.version == e.version
                && t.logical == e.logical_size()
                && t.hash
                    .is_some_and(|h| e.hash == Some(h) || e.variants.iter().any(|v| v.hash == h)))
        }
    }

    /// Whether mesh `id` is left out because a payload of it is missing.
    pub(super) fn mesh_omitted(&self, id: Id) -> bool {
        self.omitted_meshes.contains(&id)
    }

    /// Whether a command of `item` is left out while its image or mesh is on its way.
    pub(super) fn omits_a_draw(&self, st: &ResolvedState, item: &Item) -> bool {
        item.commands.list.iter().any(|cmd| {
            cmd.tex()
                .is_some_and(|t| self.awaited_image(st, t).is_some())
                || match cmd {
                    Command::Mesh { mesh, .. } => self.mesh_omitted(*mesh),
                    Command::Multimesh { multimesh, .. } => st
                        .multimeshes
                        .get(multimesh)
                        .and_then(|m| m.mesh)
                        .is_some_and(|m| self.mesh_omitted(m)),
                    _ => false,
                }
        })
    }

    /// Frees the meshes whose new content is missing and updates `omitted_meshes`. Runs after
    /// `apply_meshes` and returns the meshes whose RID went away or arrived: their draws replay.
    fn omit_meshes(
        &mut self,
        st: &ResolvedState,
        cands: &[Id],
        ops: &mut OpBuf,
        c: &mut Counters,
        uploads: &mut MeshUploadRows,
    ) -> BTreeSet<Id> {
        let meshes = &self.meshes;
        let mut moved: BTreeSet<Id> = self
            .omitted_meshes
            .iter()
            .copied()
            .filter(|id| meshes.contains_key(id))
            .collect();
        self.omitted_meshes.retain(|id| {
            !moved.contains(id)
                && st
                    .meshes
                    .get(id)
                    .is_some_and(|m| m.status != EntryStatus::Freed)
        });
        for &id in cands {
            if !self.mesh_missing(st, id) {
                continue;
            }
            self.omitted_meshes.insert(id);
            let Some(m) = self.meshes.remove(&id) else {
                continue;
            };
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Mesh(m.handle));
            self.freed_by_apply += 1;
            c.meshes_freed += 1;
            uploads.push(|| MeshUpload {
                id,
                op: "free",
                surfaces: vec![],
                buffers: vec![],
                bytes: 0,
            });
            moved.insert(id);
        }
        moved
    }

    pub(super) fn texture_rid(&self, st: &ResolvedState, id: Id) -> (RidRef, u64) {
        match (st.textures.get(&id), self.textures.get(&id)) {
            (Some(e), Some(t)) if e.status == EntryStatus::Ok => {
                (RidRef::Texture(t.handle), t.serial)
            }
            _ => (RidRef::None, 0),
        }
    }

    /// `_texture_for()`: (drawable, RID, reason when not drawable).
    pub(super) fn texture_for(&self, st: &ResolvedState, tex: Option<Id>) -> (bool, RidRef, &'static str) {
        let answer = self.texture_for_inner(st, tex);
        if !answer.0 {
            if let Some(id) = tex {
                // An awaited CanvasTexture channel is what a later upload names.
                self.tex_skips.borrow_mut().push(self.awaited_image(st, id).unwrap_or(id));
            }
        }
        answer
    }

    /// A read-only geometry lookup must not increment the planner's texture skips.
    pub(crate) fn movement_texture_available(&self, st: &ResolvedState, id: Id) -> bool {
        self.texture_for_inner(st, Some(id)).0
    }

    /// The image a draw of `id` still waits for: `id` itself or the first channel of its
    /// CanvasTexture, when the host is preparing the ASTC variant this receiver takes, or Godot
    /// refused the upload and its fallback has not arrived, and nothing is resident. A draw waits
    /// for the maps too: a map bound after the first draw would change what that draw sampled.
    pub(super) fn awaited_image(&self, st: &ResolvedState, id: Id) -> Option<Id> {
        let e = st.textures.get(&id)?;
        match (e.kind, e.status) {
            (TextureKind::Canvas, EntryStatus::Ok) => canvas_channels(e.canvas.as_ref()?)
                .into_iter()
                .flatten()
                .find(|&image| self.image_awaited(st, image)),
            _ => self.image_awaited(st, id).then_some(id),
        }
    }

    fn image_awaited(&self, st: &ResolvedState, image: Id) -> bool {
        let Some(t) = st.textures.get(&image) else {
            return false;
        };
        let failed = self.failed_uploads.contains(&image)
            && t.kind == TextureKind::Image
            && t.status == EntryStatus::Ok;
        !self.textures.contains_key(&image)
            && (failed || self.delivery.awaits(t) || self.image_missing(st, image))
    }

    /// Whether `bytes` can be uploaded as the compressed variant `h` of `st`: a whole body with the
    /// format, encoded size, mipmaps and length of every entry that selects it. One entry it does
    /// not fit refuses it, because the refusal is by hash.
    pub fn variant_fits(&self, st: &ResolvedState, h: Hash, bytes: &[u8]) -> bool {
        let texture = payload::decode_texture(bytes).ok();
        let ktx2 = match &texture {
            Some(_) => None,
            None => payload::decode_ktx2(bytes).ok(),
        };
        let mut selected = false;
        for t in st.textures.values() {
            let Some(x) = t.variants.iter().find(|x| x.hash == h) else {
                continue;
            };
            if self
                .delivery
                .select(t)
                .is_none_or(|s| s.hash != h || !self.delivery.checks_body(s.encoding))
            {
                continue;
            }
            selected = true;
            let fits = match (x.encoding, &texture, &ktx2) {
                (
                    VariantEncoding::Block | VariantEncoding::Astc | VariantEncoding::Astc4096,
                    Some(p),
                    _,
                ) => {
                    x.encoding.body_size(t.width, t.height) == Some((p.width, p.height))
                        && t.mipmaps == p.mipmaps
                        && x.format.as_deref() == Some(p.format.as_str())
                }
                (VariantEncoding::Uastc, _, Some(k)) => {
                    payload::check_ktx2_shape(k, "uastc", t.width, t.height, t.mipmaps).is_ok()
                }
                _ => false,
            };
            if !fits || x.payload_bytes != bytes.len() as i64 {
                return false;
            }
        }
        selected
    }

    /// Stops choosing variant `h`. What was left out for it has no changed entry, so its textures
    /// are looked at again for their next payload.
    pub(crate) fn refuse_variant(&mut self, st: Option<&ResolvedState>, h: Hash) {
        self.delivery.refuse(h);
        if let Some(st) = st.filter(|_| self.missing.contains(&h)) {
            let of_variant = st
                .textures
                .iter()
                .filter(|(_, t)| t.variants.iter().any(|v| v.hash == h));
            self.touched.textures.extend(of_variant.map(|(id, _)| *id));
        }
    }

    /// Godot refused these uploads of the last apply: each texture handle, and whether it was left
    /// with no RID (a creation) or still holds what it held (an update or replacement). A refused
    /// variant is refused for the session, its texture stops counting as resident from it, and what
    /// drew a texture left with nothing is replayed without it. The next apply needs the fallback.
    /// Returns the refused hashes. A `decoded` body has no fallback, so it stays as it is.
    pub fn uploads_failed(
        &mut self,
        st: &ResolvedState,
        failed: &[(u32, bool)],
        ops: &mut OpBuf,
    ) -> Vec<Hash> {
        self.cancel_failed_bake(failed, ops);
        let ops_before = ops.rs_calls;
        let mut refused = Vec::new();
        let mut lost: BTreeSet<Id> = BTreeSet::new();
        for &(handle, gone) in failed {
            let Some((&id, t)) = self.textures.iter_mut().find(|(_, t)| t.handle == handle) else {
                continue;
            };
            let variant = t.hash.filter(|h| {
                st.textures.get(&id).is_some_and(|e| e.variants.iter().any(|v| v.hash == *h))
            });
            let Some(hash) = variant else { continue };
            refused.push(hash);
            self.touched.textures.insert(id);
            if !gone {
                // What it draws is no payload of the entry now, so the fallback replaces it whole.
                t.hash = None;
                t.format = "".into();
                t.version = -1;
                continue;
            }
            self.textures.remove(&id);
            self.freed_by_apply += 1;
            self.failed_uploads.insert(id);
            lost.insert(id);
            for canvas in self.canvas_channel_users.remove(&id).into_iter().flatten() {
                if let Some(c) = self.textures.get_mut(&canvas) {
                    for k in 0..CHANNELS {
                        if c.bound.images[k] == Some(id) {
                            c.bound.images[k] = None;
                            c.bound.serials[k] = 0;
                        }
                    }
                }
            }
        }
        refused.sort_unstable();
        refused.dedup();
        for &hash in &refused {
            self.delivery.refuse(hash);
        }
        if !lost.is_empty() {
            lost.extend(self.changed_awaited_channels(st));
            let items: Vec<Id> = self
                .named
                .iter()
                .filter(|(id, named)| {
                    self.items.contains_key(id)
                        && st.items.contains_key(id)
                        && named.textures.iter().any(|t| lost.contains(t))
                })
                .map(|(id, _)| *id)
                .collect();
            for id in items {
                let (mut c, mut unsupported) = (Counters::default(), Vec::new());
                self.apply_item(st, id, false, true, ops, &mut c, &mut unsupported);
            }
        }
        self.rs_calls += (ops.rs_calls - ops_before) as i64;
        refused
    }

    /// The canvas textures whose draws wait for another channel image, or for none, than at the
    /// last call. Neither their entry's items nor their own RID changed, so the caller replays
    /// them.
    fn changed_awaited_channels(&mut self, st: &ResolvedState) -> Vec<Id> {
        let now: BTreeMap<Id, Id> = self
            .canvas_ids
            .iter()
            .filter_map(|id| Some((*id, self.awaited_image(st, *id)?)))
            .collect();
        let before = std::mem::replace(&mut self.awaited_channels, now);
        let now = &self.awaited_channels;
        before
            .iter()
            .filter(|(id, image)| now.get(id) != Some(image))
            .chain(now.iter().filter(|(id, _)| !before.contains_key(id)))
            .map(|(id, _)| *id)
            .collect()
    }

    fn texture_for_inner(&self, st: &ResolvedState, tex: Option<Id>) -> (bool, RidRef, &'static str) {
        let Some(id) = tex else {
            return (true, RidRef::None, "");
        };
        let Some(e) = st.textures.get(&id) else {
            return (false, RidRef::None, "unsupported-texture");
        };
        if e.status == EntryStatus::Freed {
            return (true, RidRef::None, "");
        }
        if self.awaited_image(st, id).is_some() {
            return (false, RidRef::None, TEXTURE_AWAITED);
        }
        let Some(t) = self.textures.get(&id) else {
            return (false, RidRef::None, "unsupported-texture");
        };
        if e.status != EntryStatus::Ok {
            return (false, RidRef::None, "unsupported-texture");
        }
        if self.sab.refuse_canvas_texture && e.kind == TextureKind::Canvas {
            return (false, RidRef::None, "canvas-texture-headless");
        }
        (true, RidRef::Texture(t.handle), "")
    }

    pub(super) fn container_rid(&self, c: Option<Container>) -> RidRef {
        match c {
            None => RidRef::None,
            Some(Container::Canvas(id)) => self.canvases[&id].rid,
            Some(Container::Item(id)) => RidRef::Item(self.items[&id].handle),
        }
    }

    fn children_of(&mut self, c: Container) -> Option<&mut Vec<Id>> {
        match c {
            Container::Canvas(id) => self.canvases.get_mut(&id).map(|c| &mut c.children),
            Container::Item(id) => self.items.get_mut(&id).map(|i| &mut i.children),
        }
    }

    /// Compare a borrowed parameter without serializing its Variant or allocating a key.
    pub(super) fn param_matches(&self, st: &ResolvedState, p: &Param, key: &ParamKey) -> bool {
        if p.ty == VariantType::Rid {
            let serial = match &p.value {
                ParamValue::Tex(t) => self.texture_rid(st, *t).1,
                _ => 0,
            };
            return *key == ParamKey::Rid(serial);
        }
        let ParamKey::Val(ty, bits) = key else {
            return false;
        };
        if *ty != p.ty {
            return false;
        }
        match (bits, &p.value) {
            (ParamBits::Nil, ParamValue::Nil) => true,
            (ParamBits::Tex(a), ParamValue::Tex(b)) => a == b,
            (ParamBits::Nums(xs, 0), ParamValue::Scalar(x)) => xs.as_slice() == [x.to_bits()],
            (ParamBits::Nums(xs, kind), ParamValue::Flat(ys)) if *kind == 1 => {
                xs.len() == ys.len() && xs.iter().zip(ys).all(|(x, y)| *x == y.to_bits())
            }
            (ParamBits::Nums(xs, kind), ParamValue::Nested { components, values })
                if *kind == 2 + components =>
            {
                xs.len() == values.len() && xs.iter().zip(values).all(|(x, y)| *x == y.to_bits())
            }
            _ => false,
        }
    }

    /// The parameter's Variant (vt) and its comparison key (`_param_variant`, `_param_key`).
    pub(super) fn param(&self, st: &ResolvedState, p: &Param) -> (Vt, ParamKey) {
        let mut v = Vt::new();
        let key = if p.ty == VariantType::Rid {
            let (rid, serial) = match &p.value {
                ParamValue::Tex(t) => self.texture_rid(st, *t),
                _ => (RidRef::None, 0),
            };
            if matches!(p.value, ParamValue::Nil) {
                v.nil();
            } else {
                v.rid(rid);
            }
            ParamKey::Rid(serial)
        } else {
            write_param_variant(&mut v, p);
            ParamKey::Val(p.ty, param_bits(&p.value))
        };
        (v, key)
    }

    /// `apply_state()`: reconciles the RenderingServer with `st`, writing the calls to `ops` and
    /// the statistics Dictionary to `stats`. Every payload needed() named must be in `payloads`.
    pub fn apply(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        ops: &mut OpBuf,
        stats: &mut Vt,
    ) -> Result<(), String> {
        if let Some(error) = &self.ablation_error {
            return Err(error.clone());
        }
        let Some(mut ablation) = self.ablation.take() else {
            return self.apply_inner(st, payloads, ops, stats);
        };
        self.follow_root_view(st, ablation.viewport.as_mut());
        let delta = TxDelta {
            full: self.full_scan,
            canvases_upserted: self.touched.canvases.iter().copied().collect(),
            textures_upserted: self.touched.textures.iter().copied().collect(),
            meshes_upserted: self.touched.meshes.iter().copied().collect(),
            shaders_upserted: self.touched.shaders.iter().copied().collect(),
            materials_upserted: self.touched.materials.iter().copied().collect(),
            multimeshes_upserted: self.touched.multimeshes.iter().copied().collect(),
            particles_upserted: self.touched.particles.iter().copied().collect(),
            items_upserted: self.touched.items.iter().copied()
                .filter(|id| st.items.contains_key(id)).collect(),
            items_removed: self.touched.items.iter().copied()
                .filter(|id| !st.items.contains_key(id)).collect(),
            ..TxDelta::default()
        };
        let result = match ablation.project(st, payloads, &delta) {
            Ok((projected, changed)) => {
                self.touched.items.extend(changed);
                self.apply_inner(projected, payloads, ops, stats)
            }
            Err(error) => Err(error),
        };
        if result.is_ok() {
            let n = u32::from_le_bytes(stats.out[1..5].try_into().unwrap());
            stats.out[1..5].copy_from_slice(&(n + 1).to_le_bytes());
            stats.key("ablation_json");
            stats.str(&ablation.selector.json());
        }
        self.ablation = Some(ablation);
        result
    }

    fn apply_inner(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        ops: &mut OpBuf,
        stats: &mut Vt,
    ) -> Result<(), String> {
        let ops_before = ops.rs_calls;
        let mut c = Counters::default();
        let mut uploads: Vec<Upload> = Vec::new();
        let mut mesh_uploads = MeshUploadRows::new(self.summary_uploads);
        let mut unsupported: Vec<UnsupportedCommand> = Vec::new();
        let mut skipped_shaders: Vec<SkippedShader> = Vec::new();
        let mut default_maps: Vec<DefaultMap> = Vec::new();

        let s = self.sync(st);
        let mats_now = self.named_materials(st, &s);
        let shaders_now = Self::named_shaders(st, &mats_now);
        self.scan_globals(st, payloads, &shaders_now);
        let mattex_now = self.indirect_textures(st, &s, &mats_now, &shaders_now);
        let mm_meshes_now = self.mm_meshes_now(st, &s);
        let (tex_cands, mesh_cands) = self.candidates(st, &s, &mattex_now, &mm_meshes_now);
        // A failed plan is never executed. Leave both RID ownership and dirty tracking intact
        // on error, including frees/creates that would otherwise precede a later payload read.
        let mut prepared = self.prepare(st, payloads, &tex_cands, &mesh_cands, &shaders_now)?;
        // From here `missing` holds what this apply leaves out.
        self.missing.retain(|h| !payloads.provided.contains_key(h));
        self.apply_root_view(st, ops);
        // PM2: every multimesh to look at: touched, newly (un)named, or resident (a handful; a
        // resident one's mesh RID may have changed with no multimesh entry moving).
        let mut mm_cands: BTreeSet<Id> = s.mm.keys().copied().collect();
        let mut touched = std::mem::take(&mut self.touched);
        for &id in &touched.textures {
            if st
                .textures
                .get(&id)
                .is_some_and(|e| e.kind == TextureKind::Canvas)
            {
                self.canvas_ids.insert(id);
            } else {
                self.canvas_ids.remove(&id);
            }
        }
        mm_cands.extend(touched.multimeshes.iter().copied());
        mm_cands.extend(self.multimeshes.keys().copied());
        if self.full_scan {
            mm_cands.extend(st.multimeshes.keys().copied());
        }
        // PM6a: the emitters resident after this apply, and every one to look at (resident now
        // or before: a handful; a resident one's material, mesh or subemitter RID may have
        // changed with no particles entry moving).
        let pt_now = self.pt_now(st, &s);
        let mut pt_cands: BTreeSet<Id> = pt_now.clone();
        pt_cands.extend(self.particles.keys().copied());
        pt_cands.extend(touched.particles.iter().copied());
        let mut extra_items: BTreeSet<Id> = s.items.iter().map(|(id, _)| *id).collect();
        self.commit(s, mattex_now, mm_meshes_now);
        let mut tex_rid_changed = false;
        // Textures whose RID goes away, or whose awaited channel changes, while item commands
        // still name them.
        let mut texture_rid_lost = BTreeSet::new();
        let mut canvas_bind: BTreeSet<Id> = BTreeSet::new();
        let textures_moved =
            self.full_scan || !tex_cands.is_empty() || !touched.textures.is_empty();

        // Textures: free what left the table or became a tombstone, then the named ones.
        let mut free_tex: Vec<Id> = if self.full_scan {
            self.textures.keys().copied().collect()
        } else {
            touched
                .textures
                .iter()
                .copied()
                .filter(|id| self.textures.contains_key(id))
                .collect()
        };
        // An entry that changed while nothing drew it is missed only once something does.
        for &id in &tex_cands {
            if self.textures.contains_key(&id)
                && self.superseded_by_missing(st, id)
                && !free_tex.contains(&id)
            {
                free_tex.push(id);
            }
        }
        for id in free_tex {
            let gone = st
                .textures
                .get(&id)
                .is_none_or(|e| e.status == EntryStatus::Freed);
            // CanvasTextures and 2D textures have different RID owners. texture_replace
            // accepts only 2D RIDs; crossing that boundary needs a free and a fresh RID.
            let cross_kind = st.textures.get(&id).is_some_and(|e| {
                e.status == EntryStatus::Ok
                    && matches!(
                        e.kind,
                        TextureKind::Canvas | TextureKind::Image | TextureKind::Placeholder
                    )
                    && (e.kind == TextureKind::Canvas)
                        != (self.textures[&id].kind == TexKind::Canvas)
            });
            // Under `canvas2d` a resident texture that turns into a viewport's picture or a proxy,
            // which have no RID here, goes too: a map would otherwise keep drawing its old image.
            let lost_picture = self.globals.granted()
                && st.textures.get(&id).is_some_and(|e| {
                    e.status == EntryStatus::Ok
                        && matches!(e.kind, TextureKind::Viewport | TextureKind::Proxy)
                });
            let cross_kind = cross_kind || lost_picture;
            // Content superseded by an image still awaiting its ASTC variant must not keep drawing.
            let superseded = st.textures.get(&id).is_some_and(|e| {
                let t = &self.textures[&id];
                self.delivery.awaits(e)
                    && !(t.kind == TexKind::Image
                        && t.hash.is_some_and(|r| self.delivery.keeps(e, r, t.version)))
            }) || self.superseded_by_missing(st, id);
            if !gone && !cross_kind && !superseded {
                continue;
            }
            if cross_kind || superseded {
                texture_rid_lost.insert(id);
                // Without a channel a CanvasTexture would draw the engine's default for it.
                texture_rid_lost.extend(self.canvas_channel_users.get(&id).into_iter().flatten());
            }
            self.clear_channel_caches(id, ops);
            let t = self.textures.remove(&id).unwrap();
            for image in t.bound.images {
                self.remove_channel_user(id, image);
            }
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Texture(t.handle));
            self.freed_by_apply += 1;
            c.tex_freed += 1;
            tex_rid_changed = true;
        }
        for id in tex_cands {
            let Some(e) = st.textures.get(&id) else {
                continue;
            };
            if e.status != EntryStatus::Ok {
                continue;
            }
            match e.kind {
                // no native viewport surface yet, so a viewport or proxy
                // entry gets no RID and a command naming it is refused as an unsupported texture
                // (`texture_for_inner`).
                TextureKind::Viewport | TextureKind::Proxy => {}
                TextureKind::Placeholder => {
                    if self
                        .textures
                        .get(&id)
                        .is_some_and(|t| t.kind == TexKind::Placeholder)
                    {
                        continue;
                    }
                    self.clear_channel_caches(id, ops);
                    if let Some(t) = self.textures.get_mut(&id) {
                        let h = t.handle;
                        t.kind = TexKind::Placeholder;
                        t.hash = None;
                        ops.op(Op::TextureReplaceWithPlaceholder, 2);
                        ops.rid(RidRef::Texture(h));
                        c.tex_replaced += 1;
                    } else {
                        let h = self.handle(2);
                        let serial = self.serial();
                        ops.op(Op::Texture2dPlaceholderCreate, 1);
                        ops.u(h);
                        self.textures.insert(
                            id,
                            TexM {
                                handle: h,
                                serial,
                                kind: TexKind::Placeholder,
                                hash: None,
                                format: "".into(),
                                width: 0,
                                height: 0,
                                mipmaps: false,
                                canvas_version: -1,
                                bound: CanvasBound::default(),
                                version: -1,
                                logical: [0, 0],
                            },
                        );
                        self.created_rids += 1;
                        c.tex_created += 1;
                        tex_rid_changed = true;
                    }
                    uploads.push(Upload {
                        id,
                        hash: None,
                        op: "placeholder",
                        data_bytes: 0,
                        encoding: None,
                    });
                }
                TextureKind::Canvas => {
                    if !self.textures.contains_key(&id) {
                        let h = self.handle(2);
                        let serial = self.serial();
                        ops.op(Op::CanvasTextureCreate, 1);
                        ops.u(h);
                        self.textures.insert(
                            id,
                            TexM {
                                handle: h,
                                serial,
                                kind: TexKind::Canvas,
                                hash: None,
                                format: "".into(),
                                width: 0,
                                height: 0,
                                mipmaps: false,
                                canvas_version: -1,
                                bound: CanvasBound::default(),
                                version: -1,
                                logical: [0, 0],
                            },
                        );
                        self.created_rids += 1;
                        c.tex_created += 1;
                        tex_rid_changed = true;
                        uploads.push(Upload {
                            id,
                            hash: None,
                            op: "canvas",
                            data_bytes: 0,
                            encoding: None,
                        });
                    }
                    // P3-CT: bound after the loop, once this apply's images exist (a diffuse
                    // can be created in the same apply under a higher id).
                    canvas_bind.insert(id);
                }
                TextureKind::Image => {
                    // G8kp: D3's choice (the base `decoded` hash unless a usable variant wins).
                    let Some(chosen) = self.delivery.select(e) else {
                        // Awaiting its ASTC variant: a payload of this version stays as it is.
                        continue;
                    };
                    let hash = chosen.hash;
                    let encoding = Some(chosen.encoding);
                    let resident = self.textures.get(&id);
                    // D6 (G8ku): `keep` holds any payload of the current version (a variant
                    // appearing at an equal version is not refetched); `upgrade` switches.
                    if resident.is_some_and(|t| t.holds(&self.delivery, e, hash)) && !self.sab.reupload
                    {
                        if let Some(t) = self.textures.get_mut(&id) {
                            t.version = e.version;
                        }
                        continue;
                    }
                    if self.sab.stale_texture
                        && resident
                            .is_some_and(|t| t.kind == TexKind::Image && &*t.format == "RGBA8")
                    {
                        continue;
                    }
                    if self.missing.contains(&hash) {
                        continue;
                    }
                    let mut reduced = Vec::new();
                    let p = image::fit(
                        prepared.textures.remove(&id).expect("prepared texture"),
                        self.delivery.limit(),
                        &mut reduced,
                    );
                    let short =
                        if self.sab.short_astc_image && chosen.encoding.starts_with("astc") { 16 } else { 0 };
                    let image = |ops: &mut OpBuf| image_operands(ops, &p, short);
                    let op_name;
                    match resident {
                        None => {
                            let h = self.handle(2);
                            let serial = self.serial();
                            if let Some(slot) = self.uploaded.remove(&hash) {
                                ops.op(Op::Texture2dAdopt, 1);
                                ops.u(h);
                                ops.u(slot);
                            } else {
                                ops.op(Op::Texture2dCreate, 1);
                                ops.u(h);
                                image(ops);
                            }
                            self.textures.insert(
                                id,
                                TexM {
                                    handle: h,
                                    serial,
                                    kind: TexKind::Image,
                                    hash: None,
                                    format: "".into(),
                                    width: 0,
                                    height: 0,
                                    mipmaps: false,
                                    canvas_version: -1,
                                    bound: CanvasBound::default(),
                                    version: -1,
                                    logical: [0, 0],
                                },
                            );
                            self.created_rids += 1;
                            c.tex_created += 1;
                            tex_rid_changed = true;
                            op_name = "create";
                        }
                        Some(t) => {
                            let h = t.handle;
                            if t.kind == TexKind::Image
                                && *t.format == *p.format
                                && t.width == p.width
                                && t.height == p.height
                                && t.mipmaps == p.mipmaps
                                && t.logical == e.logical_size()
                            {
                                ops.op(Op::Texture2dUpdate, 1);
                                ops.rid(RidRef::Texture(h));
                                image(ops);
                                c.tex_updated += 1;
                                op_name = "update";
                            } else {
                                self.clear_channel_caches(id, ops);
                                ops.op(Op::TextureReplaceWithImage, 2);
                                ops.rid(RidRef::Texture(h));
                                image(ops);
                                c.tex_replaced += 1;
                                op_name = "replace";
                            }
                        }
                    }
                    self.failed_uploads.remove(&id);
                    let t = self.textures.get_mut(&id).unwrap();
                    t.kind = TexKind::Image;
                    t.hash = Some(hash);
                    t.format = p.format.as_str().into();
                    t.width = p.width;
                    t.height = p.height;
                    t.mipmaps = p.mipmaps;
                    t.version = e.version;
                    if op_name != "update" {
                        t.logical = [p.width, p.height];
                    }
                    sync_logical_size(ops, t, e.logical_size());
                    c.upload_bytes += p.data.len() as i64;
                    uploads.push(Upload {
                        id,
                        hash: Some(hash),
                        op: op_name,
                        data_bytes: p.data.len() as i64,
                        encoding,
                    });
                }
            }
        }
        // P3-CT: bind each canvas texture looked at, and (when a texture RID appeared) each one
        // whose diffuse RID differs from the one it bound: a diffuse named only through its
        // canvas texture is created after the canvas texture's own entry was first applied.
        if tex_rid_changed {
            canvas_bind.extend(self.canvas_ids.iter().copied());
        }
        for id in canvas_bind {
            let (Some(e), Some(t)) = (st.textures.get(&id), self.textures.get(&id)) else {
                continue;
            };
            if e.kind != TextureKind::Canvas
                || e.status != EntryStatus::Ok
                || t.kind != TexKind::Canvas
            {
                continue;
            }
            let info = e
                .canvas
                .as_ref()
                .expect("a canvas texture carries `canvas`");
            let wanted = canvas_channels(info);
            let mut rids = [RidRef::None; CHANNELS];
            let mut serials = [0; CHANNELS];
            for k in 0..CHANNELS {
                if let Some(d) = wanted[k].and_then(|d| self.textures.get(&d)) {
                    rids[k] = RidRef::Texture(d.handle);
                    serials[k] = d.serial;
                }
            }
            // A channel whose image was freed must be cleared even without an entry-version change.
            let previous = t.bound;
            if t.canvas_version == e.version && serials == previous.serials {
                continue;
            }
            let h = t.handle;
            for image in previous.images {
                self.remove_channel_user(id, image);
            }
            let images: [Option<Id>; CHANNELS] =
                std::array::from_fn(|k| wanted[k].filter(|_| serials[k] != 0));
            for image in images.into_iter().flatten() {
                self.canvas_channel_users
                    .entry(image)
                    .or_default()
                    .insert(id);
            }
            ops.op(Op::CanvasTextureSetChannel, 1);
            ops.rid(RidRef::Texture(h));
            ops.u(0); // CANVAS_TEXTURE_CHANNEL_DIFFUSE
            ops.rid(rids[0]);
            ops.op(Op::CanvasTextureSetFilter, 1);
            ops.rid(RidRef::Texture(h));
            ops.u(filter_index(info.filter));
            ops.op(Op::CanvasTextureSetRepeat, 1);
            ops.rid(RidRef::Texture(h));
            ops.u(repeat_index(info.repeat));
            // The maps and the shading are sent only when they differ from what is bound.
            for k in 1..CHANNELS {
                if serials[k] != previous.serials[k] {
                    ops.op(Op::CanvasTextureSetChannel, 1);
                    ops.rid(RidRef::Texture(h));
                    ops.u(k as u32);
                    ops.rid(rids[k]);
                }
            }
            let mut shading = previous.shading;
            if let Some(maps) = info.maps {
                shading = maps.specular_shininess.map(f32::to_bits);
                if shading != previous.shading {
                    ops.op(Op::CanvasTextureSetShading, 1);
                    ops.rid(RidRef::Texture(h));
                    ops.fs(&maps.specular_shininess);
                }
            }
            // A viewport's picture or a proxy has no RID here: the engine's default stays.
            for (k, map) in [(1, "normal"), (2, "specular")] {
                let undrawable = wanted[k]
                    .and_then(|d| st.textures.get(&d))
                    .is_some_and(|x| matches!(x.kind, TextureKind::Viewport | TextureKind::Proxy));
                if serials[k] == 0 && undrawable {
                    default_maps.push(DefaultMap { texture: id, map });
                }
            }
            let t = self.textures.get_mut(&id).unwrap();
            t.canvas_version = e.version;
            t.bound = CanvasBound {
                serials,
                images,
                shading,
            };
        }
        if textures_moved
            && (self.delivery.has_family("astc")
                || !self.failed_uploads.is_empty()
                || !self.missing.is_empty()
                || !self.awaited_channels.is_empty())
        {
            texture_rid_lost.extend(self.changed_awaited_channels(st));
        }

        // Meshes.
        self.apply_meshes(
            st,
            payloads,
            &mut prepared,
            ops,
            &mut c,
            &mut mesh_uploads,
            &touched,
            &mesh_cands,
        );
        let meshes_moved = self.omit_meshes(st, &mesh_cands, ops, &mut c, &mut mesh_uploads);
        // PM2: multimeshes, once their meshes are resident.
        let mm_rid_changed = self.apply_multimeshes(st, payloads, ops, &mut c, &mm_cands);
        // PM6a: emitters that stop being resident are freed before their materials may be.
        let mut pt_draw_changed = self.free_particles(ops, &mut c, &pt_cands, &pt_now);

        // Shaders, then materials.
        let mut mat_rid_changed: BTreeSet<Id> = BTreeSet::new();
        // MRA: the shaders whose RID appears, disappears or changes in apply_shaders.
        let handles_before: BTreeMap<Id, u32> =
            self.shaders.iter().map(|(id, s)| (*id, s.handle)).collect();
        self.apply_shaders(
            st,
            payloads,
            &prepared,
            ops,
            &mut c,
            &mut skipped_shaders,
            &touched,
            &shaders_now,
        );
        let mut shaders_moved: BTreeSet<Id> = touched.shaders.clone();
        shaders_moved.extend(self.globals.take_moved());
        for (id, h) in &handles_before {
            if self.shaders.get(id).map(|s| s.handle) != Some(*h) {
                shaders_moved.insert(*id);
            }
        }
        for (id, s) in &self.shaders {
            if handles_before.get(id) != Some(&s.handle) {
                shaders_moved.insert(*id);
            }
        }
        self.apply_materials(
            st,
            ops,
            &mut c,
            &mats_now,
            &mut mat_rid_changed,
            &touched,
            &shaders_moved,
            tex_rid_changed,
        );
        // PM6a: emitters, once their process materials and draw-pass meshes are resident.
        pt_draw_changed.extend(self.apply_particles(st, payloads, ops, &mut c, &pt_now));

        // The root viewport's defaults.
        if self.default_filter != Some(st.default_texture_filter) {
            ops.op(Op::ViewportSetDefaultFilter, 1);
            ops.u(filter_index(st.default_texture_filter));
            self.default_filter = Some(st.default_texture_filter);
        }
        if self.default_repeat != Some(st.default_texture_repeat) {
            ops.op(Op::ViewportSetDefaultRepeat, 1);
            ops.u(repeat_index(st.default_texture_repeat));
            self.default_repeat = Some(st.default_texture_repeat);
        }

        // 2. Free vanished items, then vanished canvases other than 1.
        let mut dirty: BTreeSet<Container> = BTreeSet::new();
        let free_items: Vec<Id> = if self.full_scan {
            self.items.keys().copied().collect()
        } else {
            touched
                .items
                .iter()
                .copied()
                .filter(|id| self.items.contains_key(id))
                .collect()
        };
        for id in free_items {
            if st.items.contains_key(&id) {
                continue;
            }
            let gone = self.items.remove(&id).unwrap();
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Item(gone.handle));
            c.freed += 1;
            self.freed_by_apply += 1;
            if let Some(p) = gone.parent {
                if let Some(list) = self.children_of(p) {
                    if let Some(at) = list.iter().position(|x| *x == id) {
                        list.remove(at);
                    }
                    dirty.insert(p);
                }
            }
            for child in gone.children {
                if let Some(ch) = self.items.get_mut(&child) {
                    ch.parent = None;
                    extra_items.insert(child);
                }
            }
        }
        let free_canvases: Vec<Id> = if self.full_scan {
            self.canvases.keys().copied().collect()
        } else {
            touched
                .canvases
                .iter()
                .copied()
                .filter(|id| self.canvases.contains_key(id))
                .collect()
        };
        for id in free_canvases {
            if id == 1 || st.canvases.contains_key(&id) {
                continue;
            }
            let gone = self.canvases.remove(&id).unwrap();
            ops.op(Op::FreeRid, 1);
            ops.rid(gone.rid);
            c.freed += 1;
            self.freed_by_apply += 1;
            for child in gone.children {
                if let Some(ch) = self.items.get_mut(&child) {
                    ch.parent = None;
                    extra_items.insert(child);
                }
            }
        }

        // 3. Create new canvases; 3b. attach, stack, transform and modulate the non-root ones;
        // then create new items.
        let canvas_ids: Vec<Id> = if self.full_scan {
            st.canvases.keys().copied().collect()
        } else {
            touched
                .canvases
                .iter()
                .copied()
                .filter(|id| st.canvases.contains_key(id))
                .collect()
        };
        for &id in &canvas_ids {
            if self.canvases.contains_key(&id) {
                continue;
            }
            let h = self.handle(1);
            ops.op(Op::CanvasCreate, 1);
            ops.u(h);
            self.canvases.insert(
                id,
                CanvasM {
                    rid: RidRef::Canvas(h),
                    owned: true,
                    children: Vec::new(),
                    attached: false,
                    layer: 0,
                    sublayer: 0,
                    xform: IDENTITY,
                    modulate: WHITE,
                },
            );
            c.created += 1;
            self.created_rids += 1;
            c.canvases_created += 1;
        }
        for &id in &canvas_ids {
            if id == 1 {
                continue;
            }
            self.apply_canvas(id, &st.canvases[&id], ops, &mut c);
        }
        let item_ids: BTreeSet<Id> = if self.full_scan {
            st.items.keys().copied().collect()
        } else {
            touched
                .items
                .iter()
                .chain(extra_items.iter())
                .copied()
                .filter(|id| st.items.contains_key(id))
                .collect()
        };
        let mut fresh: BTreeSet<Id> = BTreeSet::new();
        for &id in &item_ids {
            if self.items.contains_key(&id) {
                continue;
            }
            let h = self.handle(0);
            ops.op(Op::CanvasItemCreate, 1);
            ops.u(h);
            self.items.insert(
                id,
                ItemM {
                    handle: h,
                    parent: None,
                    children: Vec::new(),
                    xform: [0.0; 6],
                    modulate: [0.0; 4],
                    self_modulate: [0.0; 4],
                    custom_rect_floats: [0.0; 4],
                    custom_rect: false,
                    visible: true,
                    clip: false,
                    visibility_layer: 0,
                    z_index: 0,
                    z_relative: true,
                    behind: false,
                    draw_index: 0,
                    texture_filter: Filter::Default,
                    texture_repeat: Repeat::Default,
                    content_version: -1,
                    material_wire: None,
                    material_rid: None,
                    copy_to_backbuffer: None,
                    canvas_group: None,
                    use_identity_transform: false,
                    screen_skip: false,
                    use_parent_material: false,
                    instance_params: Vec::new(),
                    skipped_tex: Vec::new(),
                },
            );
            fresh.insert(id);
            c.created += 1;
            self.created_rids += 1;
        }

        // 4. Parent pass, in id order.
        for &id in &item_ids {
            let wire = container_of(&st.items[&id].parent);
            let current = self.items[&id].parent;
            if wire == current {
                continue;
            }
            if self.private_root() != Some(id) {
                let rid = RidRef::Item(self.items[&id].handle);
                let parent_rid = self.container_rid(wire);
                ops.op(Op::ItemSetParent, 1);
                ops.rid(rid);
                ops.rid(parent_rid);
                c.reparented += 1;
            }
            if let Some(old) = current {
                if let Some(list) = self.children_of(old) {
                    if let Some(at) = list.iter().position(|x| *x == id) {
                        list.remove(at);
                    }
                }
                dirty.insert(old);
            }
            self.items.get_mut(&id).unwrap().parent = wire;
            if let Some(new) = wire {
                if let Some(list) = self.children_of(new) {
                    list.push(id);
                }
                dirty.insert(new);
            }
        }

        // 5. Order pass: canvases then items, ascending.
        let mut containers: BTreeSet<Container> = dirty;
        if self.full_scan {
            containers.extend(st.canvases.keys().map(|id| Container::Canvas(*id)));
            containers.extend(st.items.keys().map(|id| Container::Item(*id)));
        } else {
            containers.extend(canvas_ids.iter().map(|id| Container::Canvas(*id)));
            containers.extend(item_ids.iter().map(|id| Container::Item(*id)));
        }
        for key in containers {
            let wire: &[Id] = match key {
                Container::Canvas(id) => match st.canvases.get(&id) {
                    Some(c) => &c.items,
                    None => continue,
                },
                Container::Item(id) => match st.items.get(&id) {
                    Some(i) => &i.children,
                    None => continue,
                },
            };
            let current = self.children_of(key).unwrap();
            let shared = current.len().min(wire.len());
            let mut first = (0..shared).find(|&i| current[i] != wire[i]);
            if first.is_none() && current.len() != wire.len() {
                first = Some(shared);
            }
            let Some(first) = first else { continue };
            let container_rid = self.container_rid(Some(key));
            for &child in &wire[first..] {
                // The private canvas owns the held root until release restores
                // this logical order, including every sibling following it.
                if self.private_root() != Some(child) {
                    let child_rid = RidRef::Item(self.items[&child].handle);
                    ops.op(Op::ItemSetParent, 1);
                    ops.rid(child_rid);
                    ops.rid(container_rid);
                    c.reparented += 1;
                }
                let current = self.children_of(key).unwrap();
                if let Some(at) = current.iter().position(|x| *x == child) {
                    current.remove(at);
                }
                current.push(child);
            }
        }

        // 6. Setters and 7. content (clip after content), for the items to visit.
        let mut visit: BTreeSet<Id> = item_ids;
        if !self.full_scan {
            for m in &mat_rid_changed {
                if let Some(set) = self.mat_items.get(m) {
                    visit.extend(set.iter().copied().filter(|id| st.items.contains_key(id)));
                }
            }
            if tex_rid_changed {
                visit.extend(
                    self.rid_param_items
                        .iter()
                        .copied()
                        .filter(|id| st.items.contains_key(id)),
                );
            }
        }
        // G8kf: an item that skipped a command for an undrawable texture replays once an apply
        // uploads that texture.
        let mut forced: BTreeSet<Id> = BTreeSet::new();
        if !self.skipped_items.is_empty() {
            for up in &uploads {
                if let Some(items) = self.skipped_items.get(&up.id) {
                    for item in items {
                        if self.items.contains_key(item) && st.items.contains_key(item) {
                            forced.insert(*item);
                        }
                    }
                }
            }
            visit.extend(forced.iter().copied());
        }
        // PM2: an item naming a multimesh made or freed here replays its content (no item entry
        // changed with it).
        // PM6a: likewise an item naming an emitter made or freed here.
        let mut rid_items: BTreeSet<Id> = BTreeSet::new();
        // A cross-kind recreation changes the RID captured by existing draw commands even
        // when their content_version stayed the same. Visit dependents only on this rare path.
        if !texture_rid_lost.is_empty() {
            for (&item, named) in &self.named {
                if named
                    .textures
                    .iter()
                    .any(|id| texture_rid_lost.contains(id))
                {
                    rid_items.insert(item);
                }
            }
        }
        if !meshes_moved.is_empty() {
            for (&item, named) in &self.named {
                if named.meshes.iter().any(|m| meshes_moved.contains(m)) {
                    rid_items.insert(item);
                }
            }
        }
        // A multimesh can also leave or reach a missing mesh by naming another one.
        if !self.omitted_meshes.is_empty() || !self.omitted_multimeshes.is_empty() {
            let now: BTreeSet<Id> = st
                .multimeshes
                .iter()
                .filter(|(_, mm)| mm.mesh.is_some_and(|m| self.mesh_omitted(m)))
                .map(|(id, _)| *id)
                .collect();
            for mm in now.symmetric_difference(&self.omitted_multimeshes) {
                rid_items.extend(self.mm_items.get(mm).into_iter().flatten().copied());
            }
            self.omitted_multimeshes = now;
        }
        for mm in &mm_rid_changed {
            rid_items.extend(self.mm_items.get(mm).into_iter().flatten().copied());
        }
        for p in &pt_draw_changed {
            rid_items.extend(self.pt_items.get(p).into_iter().flatten().copied());
        }
        for item in &rid_items {
            if self.items.contains_key(item) && st.items.contains_key(item) {
                forced.insert(*item);
                visit.insert(*item);
            }
        }
        if let Some(skip) = &mut self.skip_readers {
            // A full-size alpha proof says nothing about filtered texels at the region edge.
            let hashes = |id| {
                let entry = st.textures.get(&id)?;
                if self.delivery.oversize(entry.width, entry.height) {
                    return None;
                }
                self.textures.get(&id)?.hash
            };
            let mesh = |id| {
                use render_stream_core::apply::{geom, payloads::{mesh_geometry, MeshBuffers}};
                let native = self.meshes.get(&id)?;
                let surfaces = if let Some(dynamic) = payloads.dynamic.get(id) {
                    dynamic.surfaces.iter().cloned().collect::<Option<Vec<_>>>()?
                } else {
                    native.surfaces.iter().map(|s| mesh_geometry(s.layout.primitive,
                        s.layout.format, s.aabb, s.layout.vertex_count as usize,
                        s.layout.index_count as usize, MeshBuffers { vertex: &s.bufs[0],
                            attribute: &s.bufs[1], skin: &s.bufs[2], index: &s.bufs[3],
                            uv_scale: s.uv_scale }).ok()).collect::<Option<Vec<_>>>()?
                };
                let rect = |a: [f32; 6]| [a[0], a[1], a[3], a[4]];
                let bounds = if let Some(a) = native.custom_aabb { rect(a) } else {
                    surfaces.iter().map(|s| rect(s.aabb)).reduce(|a, b| geom::merge(&a, &b))?
                };
                Some((surfaces, bounds))
            };
            // Residency changes can select a different payload without a wire texture edit.
            touched.textures.extend(uploads.iter().map(|up| up.id));
            skip.update(st, &touched, self.full_scan, payloads, &hashes, &mesh,
                self.skip_viewport, self.skip_cull_mask);
            visit.extend(skip.changed.iter().copied().filter(|id| st.items.contains_key(id)));
        }
        if self.parameters_only {
            let [_, _, w, h] = self.skip_viewport;
            let changed = self.withheld_fills.update(
                st,
                self.full_scan,
                touched.items.iter().copied(),
                [w.max(0) as u32, h.max(0) as u32],
                render_stream_core::apply::geom::IDENTITY,
            );
            visit.extend(changed.into_iter().filter(|id| st.items.contains_key(id)));
        }
        for id in visit {
            self.apply_item(
                st,
                id,
                fresh.contains(&id),
                forced.contains(&id),
                ops,
                &mut c,
                &mut unsupported,
            );
        }

        // 8. Canvas 1 transform; 9. canvas 1 modulate.
        let root = &st.canvases[&1];
        if self.root_xform.is_none_or(|x| !feq(&x, &root.xform)) {
            ops.op(Op::ViewportSetCanvasTransform, 1);
            ops.rid(RidRef::RootCanvas);
            ops.fs(&root.xform);
            self.root_xform = Some(root.xform);
        }
        if !feq(&root.modulate, &self.root_modulate) {
            if !self.sab.ignore_canvas_modulate {
                ops.op(Op::CanvasSetModulate, 1);
                ops.rid(RidRef::RootCanvas);
                ops.fs(&root.modulate);
                c.modulate_sets += 1;
            }
            self.root_modulate = root.modulate;
        }

        if !self.missing.is_empty() {
            let images = st
                .textures
                .values()
                .filter_map(|e| Some(self.delivery.select(e)?.hash));
            let surfaces = st
                .meshes
                .values()
                .flat_map(|e| &e.surfaces)
                .filter_map(|s| s.hash);
            let named: BTreeSet<Hash> = images.chain(surfaces).collect();
            self.missing.retain(|h| named.contains(h));
        }

        let calls = (ops.rs_calls - ops_before) as i64;
        self.rs_calls += calls;
        write_stats(
            stats,
            &c,
            calls,
            &unsupported,
            &uploads,
            &mesh_uploads,
            &skipped_shaders,
            &default_maps,
            self.summary_uploads,
        );
        if let Some(skip) = &self.skip_readers {
            let n = u32::from_le_bytes(stats.out[1..5].try_into().unwrap());
            stats.out[1..5].copy_from_slice(&(n + 7).to_le_bytes());
            for (key, value) in [("skip_readers_considered", skip.considered()),
                ("skip_readers_evaluated", skip.evaluated),
                ("skip_readers_hidden", skip.hidden.len()), ("skip_occluder_proofs", skip.proofs),
                ("skip_claims_computed", skip.claims_computed),
                ("skip_dirty_seen", skip.dirty_seen),
                ("skip_dirty_local_rejects", skip.dirty_local_rejects)] {
                stats.key(key); stats.int(value as i64);
            }
        }
        Ok(())
    }

    fn apply_canvas(&mut self, id: Id, wire: &Canvas, ops: &mut OpBuf, c: &mut Counters) {
        let sab_stacking = self.sab.ignore_canvas_stacking;
        let st = self.canvases.get_mut(&id).unwrap();
        let rid = st.rid;
        if wire.attached && !st.attached {
            ops.op(Op::ViewportAttachCanvas, 1);
            ops.rid(rid);
            c.canvas_attach += 1;
            st.attached = true;
            st.layer = 0;
            st.sublayer = 0;
            st.xform = IDENTITY;
        } else if !wire.attached && st.attached {
            ops.op(Op::ViewportRemoveCanvas, 1);
            ops.rid(rid);
            c.canvas_attach += 1;
            st.attached = false;
        }
        if st.attached {
            if (wire.layer != st.layer || wire.sublayer != st.sublayer) && !sab_stacking {
                ops.op(Op::ViewportSetCanvasStacking, 1);
                ops.rid(rid);
                ops.i64(wire.layer);
                ops.i64(wire.sublayer);
                c.canvas_stacking_sets += 1;
                st.layer = wire.layer;
                st.sublayer = wire.sublayer;
            }
            if !feq(&wire.xform, &st.xform) {
                ops.op(Op::ViewportSetCanvasTransform, 1);
                ops.rid(rid);
                ops.fs(&wire.xform);
                st.xform = wire.xform;
            }
        }
        if !feq(&wire.modulate, &st.modulate) {
            ops.op(Op::CanvasSetModulate, 1);
            ops.rid(rid);
            ops.fs(&wire.modulate);
            st.modulate = wire.modulate;
        }
    }
}

//! Texture residency, delivery and synchronization.
use super::*;

impl Applier {
    /// GRH: a fresh applier that replaces `old` after a transport skip (a live coding resync)
    /// inherits what the GPU still holds: the resident textures and the kept payloads. Its first
    /// apply is then the native receiver's reconcile: a texture whose chosen payload is the one
    /// already resident is not uploaded again, and what left the table is freed. Without it the
    /// full transaction re-queues every texture's pixels into the draw list's byte arena at once
    /// (+384 MB of wasm heap on STS2 combat) to put back what the GPU holds.
    ///
    /// Pending texture operations travel with that residency: an upload may not have reached
    /// the executor yet. Call before the fresh applier queues any operations of its own.
    pub fn inherit_residency(&mut self, mut old: Applier) {
        self.inherit_pending_texture_ops(&mut old);
        self.list.texture_sizes = old.list.texture_sizes;
        self.list.texture_levels = old.list.texture_levels;
        self.levels.wanted = old.levels.wanted;
        self.resident = old.resident;
        self.uploaded_hashes = old.uploaded_hashes;
        self.kept = old.kept;
        self.preview_applied_revision = old.preview_applied_revision;
        self.preview_gpu = old.preview_gpu;
        // The session's delivery choices (and the payloads it refused) are the viewer's, not the
        // applier's: a default `delivery` would pick other variants than the ones resident.
        self.delivery = old.delivery;
        self.stream_version = old.stream_version;
        self.map_opacity_active = old.map_opacity_active;
    }

    /// Carry GPU residency and advisory previews into a fresh live session. The first
    /// transaction reconciles them with the new names, which the session header cannot supply.
    pub fn inherit_session_residency(&mut self, mut old: Self) {
        self.carry_loading_previews(&mut old);
        old.retire_session_aliases();
        let stream_version = self.stream_version;
        let mut delivery = std::mem::take(&mut self.delivery);
        delivery.refused.append(&mut old.delivery.refused);
        self.inherit_residency(old);
        for r in self.resident.values_mut() {
            r.shape = None;
        }
        self.delivery = delivery;
        self.stream_version = stream_version;
    }

    /// Surface targets belong to the old session and their texture aliases must be recreated.
    fn retire_session_aliases(&mut self) {
        for id in self.surface_aliases.keys().copied().chain(
            self.static_render.bakes.values().map(|bake| bake.texture),
        ) {
            self.resident.remove(&id);
            self.list.free_texture(id);
        }
    }

    /// Ids whose GPU textures or aliases need retirement when residency is discarded. Pending
    /// frees can still name executor textures that already left the applier's size table.
    pub fn into_session_texture_ids(mut self) -> impl Iterator<Item = Id> {
        self.retire_session_aliases();
        self.list.texture_sizes.into_keys().chain(
            self.list.texture_ops.into_iter().map(|op| op.id()),
        )
    }

    /// Carry an old applier's unconsumed texture operations into a fresh applier, even when
    /// residency is deliberately rebuilt. The executor still owns textures named by queued
    /// frees and logical size changes. Move both payload stores with the queue so arena offsets
    /// and shared indices keep addressing the same bytes, ahead of any newly queued operations.
    /// Surface passes clear their duplicate texture queues after applying; only the root's
    /// queue reaches the executor.
    ///
    /// # Panics
    /// If this applier has already queued texture operations or their bytes.
    pub fn inherit_pending_texture_ops(&mut self, old: &mut Applier) {
        assert!(
            self.list.texture_ops.is_empty()
                && self.list.texture_bytes.is_empty()
                && self.list.texture_shared.is_empty(),
            "inherit pending texture operations before queuing new ones"
        );
        self.list.texture_ops = std::mem::take(&mut old.list.texture_ops);
        self.list.texture_bytes = std::mem::take(&mut old.list.texture_bytes);
        self.list.texture_shared = std::mem::take(&mut old.list.texture_shared);
    }

    /// Step 2's half of the applier (Q14c): update the named textures from the accepted
    /// transaction and choose which textures this transaction looks at. Must run once between
    /// `accept` and `apply` (`apply` runs it itself when the adapter did not).
    pub fn prepare(&mut self, state: &ResolvedState, delta: &TxDelta) {
        let t = prof::start();
        self.names.diffuse_proxies = self.loading_placeholder == LoadingPlaceholder::Preview;
        self.names.update(state, delta, self.first);
        let (programs, gated) = (&self.programs, &self.global_programs);
        self.names
            .update_maps(state, self.lighting_enabled, |hash| maps::may_read(programs, gated, hash));
        let candidates = residency::candidates(
            &mut self.names,
            state,
            delta,
            self.first,
            self.sabotage.reupload,
        );
        if self.prepared {
            // G7q: a second transaction before the apply: fold it in.
            let mut merged = self
                .merged
                .take()
                .or_else(|| self.last_delta.take())
                .unwrap_or_default();
            merged.merge(delta);
            self.merged = Some(merged);
            self.pending.extend(candidates);
        } else {
            self.pending = candidates;
            self.last_delta = Some(delta.clone());
        }
        self.prepared = true;
        prof::add(prof::PREPARE, t);
    }

    /// Keep the unquantized payloads for the same samplers that `needed` will fetch.
    pub fn sync_particle_requests(&mut self, store: &mut PayloadStore) {
        if self.names.particle_payloads.is_empty() && store.particles.requested.is_empty() {
            return;
        }
        let requested = self
            .names
            .particle_payloads
            .iter()
            .filter_map(|&(h, precise)| precise.then_some(h))
            .collect();
        store.set_particle_requests(requested, |hash| {
            self.uploaded_hashes.insert(hash);
        });
    }

    /// The canvas upload may already have consumed the release notification.
    pub fn particle_texture_uploaded(&mut self, store: &mut PayloadStore, hash: Hash) {
        store.particles.precise.insert(hash);
        self.uploaded_hashes.insert(hash);
    }

    /// Whether texture `id` is named: drawn by a command of the accepted state, or named by a
    /// material or canvas texture (an entry only listed in the texture table is not).
    pub fn texture_named(&self, id: Id) -> bool {
        self.names.is_named(id)
    }

    /// The texture ids the prepared transaction(s) look at: those that became named (drawn by a
    /// command, or named by a material or canvas texture) and the named entries they upserted.
    /// Call after [`Applier::prepare`]; empty once `apply` ran.
    pub fn prepared_textures(&self) -> impl Iterator<Item = Id> + '_ {
        self.pending.iter().copied()
    }

    pub fn particle_texture_ready(
        &self,
        state: &ResolvedState,
        id: Id,
        store: &PayloadStore,
    ) -> bool {
        let Some(t) = state.textures.get(&id) else {
            return false;
        };
        let Some(sel) = self.delivery.select(t) else {
            return false;
        };
        self.resident
            .get(&id)
            .is_some_and(|r| r.hash == Some(sel.hash) || kept_hash(&self.delivery, r, t).is_some())
            || store.has_pixels(&sel.hash)
    }

    fn texture_upload_hash(&self, state: &ResolvedState, id: &Id) -> Option<Hash> {
        let t = state.textures.get(id)?;
        let sel = self.delivery.select(t)?;
        let resident = self.resident.get(id);
        let same = resident.is_some_and(|r| r.hash == Some(sel.hash));
        // Under keep, a payload of this entry's version can stay resident.
        let kept = !same && resident.is_some_and(|r| kept_hash(&self.delivery, r, t).is_some());
        (!kept && (!same || self.sabotage.reupload)).then_some(sel.hash)
    }

    /// Selected hashes that the prepared transaction would upload if their pixels are available,
    /// including textures named by its flip-book frames.
    pub fn prepared_texture_uploads<'a>(
        &'a self,
        state: &'a ResolvedState,
    ) -> impl Iterator<Item = Hash> + 'a {
        let flipbook_textures = self
            .flipbooks
            .as_ref()
            .filter(|books| self.prepared && books.textures_dirty)
            .into_iter()
            .flat_map(|books| &books.textures);
        self.prepared
            .then_some(&self.pending)
            .into_iter()
            .flatten()
            .chain(flipbook_textures)
            .filter_map(move |id| self.texture_upload_hash(state, id))
    }

    /// The payload hashes this transaction needs that `store` does not hold, in the native
    /// receiver's order (shaders of named materials, meshes, then named textures by id): Q14c's
    /// needed set. Call after [`Applier::prepare`].
    pub fn needed(
        &self,
        state: &ResolvedState,
        delta: &TxDelta,
        store: &PayloadStore,
        out: &mut Vec<crate::state::Hash>,
    ) {
        // G7q: every transaction prepared since the last apply (one: the caller's delta).
        let delta = self.merged.as_ref().unwrap_or(delta);
        out.clear();
        let push = |h: crate::state::Hash, out: &mut Vec<crate::state::Hash>| {
            if !store.has(&h) && !out.contains(&h) {
                out.push(h);
            }
        };
        for sid in self.names.shaders(state).iter() {
            if let Some(h) = state.shaders.get(sid)
                .filter(|s| s.source == Some(ShaderSource::Payload))
                .and_then(|s| s.hash) {
                push(h, out);
            }
        }
        // PSE: a process material that sets a switch uniform
        // keys from its shader's declarations, so that shader's code is fetched too.
        if !state.particles.is_empty() {
            for &(h, precise) in &self.names.particle_payloads {
                if precise {
                    if !store.particles.precise.contains(&h)
                        && !store.textures.get(&h).is_some_and(|px| px.floats.is_some())
                        && !out.contains(&h)
                    {
                        out.push(h);
                    }
                } else {
                    push(h, out);
                }
            }
            for h in particles::switch_candidate_shader_hashes(state) {
                push(h, out);
            }
        }
        let meshes: Vec<Id> = if self.first {
            state.meshes.keys().copied().collect()
        } else {
            delta.meshes_upserted.clone()
        };
        for id in meshes {
            if let Some(m) = state.meshes.get(&id) {
                if m.status == EntryStatus::Ok {
                    // /11: a dynamic surface has no payload to fetch.
                    for h in m.surfaces.iter().filter_map(|s| s.hash) {
                        push(h, out);
                    }
                }
            }
        }
        for hash in self.pending.iter().filter_map(|id| self.texture_upload_hash(state, id)) {
            if !store.has_pixels(&hash) && !out.contains(&hash) {
                out.push(hash);
            }
        }
        if store.opacity_maps_enabled() {
            for id in self.pending.iter().chain(self.resident.keys()) {
                let Some(t) = state.textures.get(id) else { continue; };
                let hash = self.resident.get(id).and_then(|r| kept_hash(&self.delivery, r, t))
                    .or_else(|| self.delivery.select(t).map(|s| s.hash));
                if let Some(v) = t.variants.iter().find(|v| {
                    Some(v.hash) == hash && store.may_use_opacity_map(v, self.delivery.has_family("astc"))
                }) {
                    if let Some((map, _)) = v.opacity { push(map, out); }
                }
            }
        }
    }

    /// A live client stops waiting for `hash`, which is still being fetched: the transaction
    /// applies without it. A texture or mesh entry selecting it stays not resident meanwhile,
    /// except that a texture keeps the resident image of its old content if the size and format
    /// are the same.
    /// Deferred shader code (pending, or unavailable) is a distinct state
    /// from a refused program: a material whose shader has no program and deferred code draws
    /// nothing of its own, never shaderless or as its builtin (`material_unswapped`), until the
    /// code arrives and compiles ([`Applier::pending_shaders_held`]).
    pub fn defer(&mut self, hash: Hash) {
        self.deferred.insert(hash);
        if let Some(books) = &mut self.flipbooks {
            books.deferred.remove(&hash);
        }
    }

    /// The payload is only named by flip-book frames. A later ordinary need may promote it.
    pub fn defer_flipbook(&mut self, hash: Hash) {
        if self.deferred.insert(hash) {
            self.flipbooks.get_or_insert_with(Default::default).deferred.insert(hash);
        }
    }

    /// Refuse a failed transcode and defer its replacements in the current texture state, even
    /// when the transaction that requested it has already applied. Return the replacement hashes
    /// of named textures that still need an upload so the caller can fetch missing bodies.
    pub fn refuse_transcode(&mut self, state: &ResolvedState, hash: Hash) -> Vec<Hash> {
        self.refuse_variants(state, &[hash])
    }

    /// The context takes no side over `max_side`: selection respects it from here on, a smaller
    /// limit already known included. Compressed uploads over it are dropped and what is resident
    /// from one leaves the GPU, so an oversized texture can take its reduced variant. Return the
    /// hashes the caller stops fetching, and the replacements still to upload.
    pub fn refuse_oversized_uploads(
        &mut self,
        state: &ResolvedState,
        max_side: u32,
    ) -> (Vec<Hash>, Vec<Hash>) {
        let oversized = |width, height| width > max_side || height > max_side;
        let in_use = self.textures_in_use(state);
        let levels = &mut self.list.texture_levels;
        self.list.texture_ops.retain(|op| {
            use gsw_canvas_draw_list::TextureOp;
            match op {
                TextureOp::UploadCompressed { width, height, .. } => !oversized(*width, *height),
                TextureOp::UploadLevels { id, width, height, .. } if oversized(*width, *height) => {
                    levels.remove(id);
                    false
                }
                _ => true,
            }
        });
        let dropped: IntegerIdSet = self
            .resident
            .iter()
            .filter(|(_, r)| {
                r.kind == TextureKind::Image
                    && oversized(r.width, r.height)
                    && crate::payload::block_format(&r.format).is_some()
            })
            .map(|(id, _)| *id)
            .collect();
        let failed: std::collections::BTreeSet<Hash> =
            dropped.iter().filter_map(|id| self.resident[id].hash).collect();
        let max = i64::from(max_side);
        let mut refused: Vec<Hash> = failed.iter().copied().collect();
        for t in state.textures.values() {
            let over = |v: &&crate::state::TextureVariant| {
                let size = v.encoding.body_size(t.width, t.height);
                size.is_some_and(|(w, h)| w > max || h > max)
            };
            refused.extend(t.variants.iter().filter(over).map(|v| v.hash));
        }
        for hash in failed {
            self.restore_unavailable(hash);
        }
        let known = self.delivery.max_texture_side.unwrap_or(max);
        self.delivery.max_texture_side = Some(known.min(max));
        let replacements = self.reselect(state, in_use, &dropped, &mut refused);
        for hash in &refused {
            self.deferred.remove(hash);
        }
        (refused, replacements)
    }

    /// The `ok` images an item, a material or a flip-book page uses, with the hash each selects.
    fn textures_in_use(&self, state: &ResolvedState) -> Vec<(Id, Option<Hash>)> {
        state
            .textures
            .values()
            .filter(|t| {
                t.kind == TextureKind::Image
                    && t.status == EntryStatus::Ok
                    && (self.texture_named(t.id)
                        || self.flipbooks.as_ref().is_some_and(|b| b.textures.contains(&t.id)))
            })
            .map(|t| (t.id, self.delivery.select(t).map(|s| s.hash)))
            .collect()
    }

    /// Selection changed since [`Self::textures_in_use`], and `dropped` left residency: defer and
    /// return what the textures in use now need. What they selected before joins `refused`, which
    /// keeps nothing that one of them still selects.
    fn reselect(
        &mut self,
        state: &ResolvedState,
        in_use: Vec<(Id, Option<Hash>)>,
        dropped: &IntegerIdSet,
        refused: &mut Vec<Hash>,
    ) -> Vec<Hash> {
        let mut replacements = Vec::new();
        let mut selected = std::collections::BTreeSet::new();
        for (id, before) in in_use {
            let t = &state.textures[&id];
            let Some(sel) = self.delivery.select(t) else {
                // It waits for a variant now.
                refused.extend(before);
                continue;
            };
            selected.insert(sel.hash);
            if before == Some(sel.hash) && !dropped.contains(&id) {
                continue;
            }
            refused.extend(before.filter(|h| *h != sel.hash));
            let resident = self.resident.get(&id);
            if resident.is_some_and(|r| r.hash == Some(sel.hash)) {
                self.kept.remove(&id);
            } else if resident.is_none_or(|r| kept_hash(&self.delivery, r, t).is_none()) {
                self.deferred.insert(sel.hash);
                replacements.push(sel.hash);
            }
        }
        refused.retain(|h| !selected.contains(h));
        for list in [refused, &mut replacements] {
            list.sort_unstable();
            list.dedup();
        }
        replacements
    }

    /// The context rejected an ASTC upload: use no ASTC for the rest of the session. Every ASTC
    /// body already uploaded, stored or `staged` is refused, whatever variant it came from, and
    /// what is resident from one leaves the GPU. Return the hashes the caller stops fetching, and
    /// the replacements still to upload for the textures in use, those awaiting ASTC included.
    pub fn stop_astc(
        &mut self,
        state: &ResolvedState,
        store: &PayloadStore,
        staged: &[Hash],
    ) -> (Vec<Hash>, Vec<Hash>) {
        let astc = |format: &str| crate::delivery::block_family(format) == Some("astc");
        let in_use = self.textures_in_use(state);
        let dropped: IntegerIdSet = self
            .resident
            .iter()
            .filter(|(_, r)| r.kind == TextureKind::Image && astc(&r.format))
            .map(|(id, _)| *id)
            .collect();
        let uploaded: std::collections::BTreeSet<Hash> =
            dropped.iter().filter_map(|id| self.resident[id].hash).collect();
        let mut refused: Vec<Hash> = uploaded.iter().copied().collect();
        refused.extend(store.textures.iter().filter(|(_, px)| astc(&px.format)).map(|(h, _)| *h));
        refused.extend(staged);

        // An apply whose draw was skipped leaves its uploads queued: none may reach the executor.
        let levels = &mut self.list.texture_levels;
        self.list.texture_ops.retain(|op| {
            use gsw_canvas_draw_list::{CompressedFormat, LevelFormat, TextureOp};
            match op {
                TextureOp::UploadCompressed {
                    format: CompressedFormat::Astc4x4 | CompressedFormat::Astc8x8,
                    ..
                } => false,
                TextureOp::UploadLevels {
                    id,
                    format:
                        LevelFormat::Compressed(CompressedFormat::Astc4x4 | CompressedFormat::Astc8x8),
                    ..
                } => {
                    levels.remove(id);
                    false
                }
                _ => true,
            }
        });
        for hash in uploaded {
            self.restore_unavailable(hash);
        }
        self.delivery.gpu_formats.retain(|f| &**f != "astc");
        for &hash in &refused {
            self.delivery.refuse(hash);
        }
        let replacements = self.reselect(state, in_use, &dropped, &mut refused);
        for hash in &refused {
            self.deferred.remove(hash);
            self.delivery.refuse(*hash);
        }
        (refused, replacements)
    }

    /// Refuse every checked body ([`DeliveryPrefs::checks_body`]) this apply would draw from that is
    /// not what its entry describes ([`TexturePixels::is_variant`]), before anything uploads it or trusts its proof.
    /// Its textures take their next choice now if the store holds it, else when it arrives. The
    /// caller fetches what [`Self::take_refused_bodies`] then names.
    pub(super) fn refuse_mismatched_bodies(&mut self, state: &ResolvedState, store: &PayloadStore) {
        loop {
            let books = self.flipbooks.as_ref().filter(|b| b.textures_dirty);
            let mut hashes = Vec::new();
            let mut stale = Vec::new();
            for id in self.pending.iter().chain(books.into_iter().flat_map(|b| &b.textures)) {
                let Some(t) = state.textures.get(id) else { continue };
                let Some(sel) = self.delivery.select(t).filter(|s| self.delivery.checks_body(s.encoding))
                else {
                    continue;
                };
                let Some(v) = t.variants.iter().find(|v| v.hash == sel.hash) else { continue };
                let resident = self.resident.get(id).filter(|r| r.hash == Some(sel.hash));
                let fits = match store.textures.get(&sel.hash) {
                    Some(px) => px.is_variant(t, v),
                    // A body of another kind: nothing else would ever arrive under this name.
                    None if store.has(&sel.hash) => false,
                    None => resident.is_none_or(|r| {
                        let size = (i64::from(r.width), i64::from(r.height));
                        v.encoding.body_size(t.width, t.height) == Some(size)
                            && r.mipmaps == t.mipmaps
                            && v.format.as_deref().is_none_or(|f| f == r.format)
                    }),
                };
                if fits {
                    continue;
                }
                hashes.push(sel.hash);
                if resident.is_some() {
                    stale.push(*id);
                }
            }
            if hashes.is_empty() {
                return;
            }
            hashes.sort_unstable();
            hashes.dedup();
            self.drop_residents(stale);
            let mut replacements = self.refuse_variants(state, &hashes);
            // A flip-book page is not a named texture.
            let books = self.flipbooks.as_ref().filter(|b| b.textures_dirty);
            for id in books.into_iter().flat_map(|b| &b.textures) {
                let Some(t) = state.textures.get(id) else { continue };
                if !t.variants.iter().any(|v| hashes.contains(&v.hash)) {
                    continue;
                }
                if let Some(sel) = self.delivery.select(t) {
                    if self.resident.get(id).is_none_or(|r| r.hash != Some(sel.hash))
                        && !replacements.contains(&sel.hash)
                    {
                        self.deferred.insert(sel.hash);
                        replacements.push(sel.hash);
                    }
                }
            }
            self.absorb_deferred(state, store);
            replacements.retain(|h| !store.has_pixels(h));
            self.refused_bodies.0.extend(hashes);
            self.refused_bodies.1.extend(replacements);
        }
    }

    /// A context restore put `hash` back in the store. Textures resident from it that it does not
    /// fit leave residency before the redraw uploads it, as [`Self::refuse_mismatched_bodies`].
    pub fn check_restored_body(&mut self, state: &ResolvedState, store: &PayloadStore, hash: Hash) {
        let Some(px) = store.textures.get(&hash) else { return };
        let stale: Vec<Id> = self
            .resident
            .iter()
            .filter(|(id, r)| {
                r.hash == Some(hash)
                    && state.textures.get(id).is_some_and(|t| {
                        t.variants.iter().any(|v| {
                            v.hash == hash
                                && self.delivery.checks_body(v.encoding.as_str())
                                && !px.is_variant(t, v)
                        })
                    })
            })
            .map(|(id, _)| *id)
            .collect();
        if stale.is_empty() {
            return;
        }
        self.drop_residents(stale);
        let mut replacements = self.refuse_variants(state, &[hash]);
        replacements.retain(|h| !store.has_pixels(h));
        self.refused_bodies.0.push(hash);
        self.refused_bodies.1.extend(replacements);
    }

    /// The bodies the applies since the last call refused as not matching their entries, and the
    /// replacements to fetch. None when every body matched.
    pub fn take_refused_bodies(&mut self) -> Option<(Vec<Hash>, Vec<Hash>)> {
        if self.refused_bodies.0.is_empty() {
            return None;
        }
        let (refused, mut replacements) = std::mem::take(&mut self.refused_bodies);
        // A replacement can itself have been refused by a later round.
        replacements.retain(|h| !refused.contains(h));
        replacements.sort_unstable();
        replacements.dedup();
        Some((refused, replacements))
    }

    fn refuse_variants(&mut self, state: &ResolvedState, hashes: &[Hash]) -> Vec<Hash> {
        if hashes.is_empty() {
            return Vec::new();
        }
        let affected: Vec<_> = state
            .textures
            .values()
            .filter(|t| {
                self.texture_named(t.id)
                    && self.delivery.select(t).is_some_and(|sel| {
                        sel.encoding != "decoded" && hashes.contains(&sel.hash)
                    })
            })
            .collect();
        for &hash in hashes {
            self.deferred.remove(&hash);
            self.delivery.refuse(hash);
        }
        let mut replacements = Vec::new();
        for t in affected {
            let Some(sel) = self.delivery.select(t) else {
                continue;
            };
            if self
                .resident
                .get(&t.id)
                .is_some_and(|r| r.hash == Some(sel.hash))
            {
                self.kept.remove(&t.id);
                continue;
            }
            self.deferred.insert(sel.hash);
            replacements.push(sel.hash);
        }
        replacements.sort_unstable_by_key(|h| h.0);
        replacements.dedup();
        replacements
    }

    /// Drops every deferred hash `named` rejects (the newest accepted state names it no longer):
    /// nothing waits for it, so it never holds the set (a live client calls this after each
    /// accepted transaction, only while the set is not empty).
    pub fn prune_deferred(&mut self, named: impl Fn(&Hash) -> bool) -> usize {
        let before = self.deferred.len();
        self.deferred.retain(|h| named(h));
        if let Some(books) = &mut self.flipbooks {
            books.deferred.retain(|h| self.deferred.contains(h));
        }
        before - self.deferred.len()
    }

    /// The deferred hashes (diagnostics and tests).
    pub fn deferred_hashes(&self) -> impl Iterator<Item = &Hash> {
        self.deferred.iter()
    }

    /// A context restore found `hash` (a resident texture payload the store no longer holds)
    /// unavailable: it is deferred, and every texture resident from it leaves residency (its GPU
    /// object freed, never drawn from stale contents) and is re-lowered by the next apply, a
    /// [`Applier::revisit`] when no transaction is prepared, else that transaction's own apply.
    /// Returns how many textures left residency.
    pub fn restore_unavailable(&mut self, hash: Hash) -> usize {
        self.defer(hash);
        let ids: Vec<Id> = self
            .resident
            .iter()
            .filter(|(_, r)| r.hash == Some(hash))
            .map(|(id, _)| *id)
            .collect();
        self.drop_residents(ids)
    }

    /// A context restore must not fetch the decoded body of a texture awaiting its ASTC variant.
    /// Such a texture, resident from decoded pixels the store released, leaves residency and draws
    /// as loading until the variant settles. Returns how many did.
    pub fn restore_awaited(&mut self, state: &ResolvedState, store: &PayloadStore) -> usize {
        let ids: Vec<Id> = self
            .resident
            .iter()
            .filter(|(id, r)| {
                state.textures.get(id).is_some_and(|t| {
                    r.hash.is_some_and(|h| t.hash == Some(h) && !store.has_pixels(&h))
                        && self.delivery.awaits(t)
                })
            })
            .map(|(id, _)| *id)
            .collect();
        self.drop_residents(ids)
    }

    pub(super) fn drop_residents(&mut self, ids: Vec<Id>) -> usize {
        for &id in &ids {
            if let Some(r) = self.resident.remove(&id) {
                if matches!(r.kind, TextureKind::Image | TextureKind::Placeholder) {
                    self.list.free_texture(id);
                    self.stats.texture_frees += 1;
                }
                self.account.freed += 1;
            }
            self.kept.remove(&id);
            self.restore_resized.push(id);
        }
        if !ids.is_empty() {
            self.surfaces_rebuild = true;
        }
        // A cover drawing from a freed texture draws nothing until the next apply: what it hid
        // must be in the list meanwhile.
        if !ids.is_empty() && self.request_cover(false) {
            self.expected_calls = Some(self.list.merged_draw_count() as u32);
        }
        ids.len()
    }

    pub fn is_deferred(&self, hash: &Hash) -> bool {
        self.deferred.contains(hash)
    }

    /// The payloads deferred and not yet in the store.
    pub fn deferred_len(&self) -> usize {
        self.deferred.len()
    }

    /// The deferred payloads that reached `store` stop being deferred, and the texture entries
    /// selecting one re-sync at the next apply (a mesh needs nothing: every named mesh is
    /// compared with the store at each apply). True when one arrived. Between `prepare` and
    /// `apply`.
    pub fn absorb_deferred(&mut self, state: &ResolvedState, store: &PayloadStore) -> bool {
        if self.deferred.is_empty() {
            return false;
        }
        let arrived: Vec<Hash> = self
            .deferred
            .iter()
            .filter(|h| store.has_body(h))
            .copied()
            .collect();
        if arrived.is_empty() {
            return false;
        }
        for h in &arrived {
            self.deferred.remove(h);
        }
        if let Some(books) = &mut self.flipbooks {
            let selected: Vec<_> = books
                .selected_payloads(state, &self.delivery)
                .filter_map(|(id, h)| arrived.contains(&h).then_some(id))
                .collect();
            books.dirty.extend(selected);
            for hash in &arrived {
                books.deferred.remove(hash);
            }
        }
        for (id, t) in &state.textures {
            if self
                .delivery
                .select(t)
                .is_some_and(|sel| arrived.contains(&sel.hash))
            {
                self.pending.insert(*id);
            }
        }
        true
    }

    /// Whether a conditional revisit has pending resource or program work.
    pub fn needs_revisit(&self, state: &ResolvedState, store: &PayloadStore) -> bool {
        (self.loading_placeholder == LoadingPlaceholder::Preview
            && self.preview_applied_revision != self.loading_preview_revision)
            || !self.restore_resized.is_empty()
            || self.programs_dirty
            || self.levels_ready(store)
            || match self.flipbooks.as_ref().filter(|b| !b.deferred.is_empty()) {
                None => self.deferred.iter().any(|h| store.has_body(h)),
                Some(books) => {
                    self.deferred
                        .iter()
                        .any(|h| !books.deferred.contains(h) && store.has_body(h))
                        || books.selected_payloads(state, &self.delivery).any(|(_, h)| {
                            books.deferred.contains(&h) && store.has_body(&h)
                        })
                }
            }
    }

    /// With no transaction waiting: make arrived payloads resident and re-lower their users
    /// through an empty delta. Off-screen flip-book frames can stay in the store until the next
    /// apply. Also revisits unavailable textures and newly linked programs.
    pub fn revisit(&mut self, state: &ResolvedState, store: &PayloadStore) -> bool {
        self.needs_revisit(state, store) && self.reapply(state, store)
    }

    /// With no transaction waiting: an apply of an empty delta over the same state, whatever
    /// changed outside a transaction (a [`Applier::revisit`]'s reasons, or emitter buffers a client
    /// set after its simulation settled). False (nothing applied) while a transaction is prepared.
    pub fn reapply(&mut self, state: &ResolvedState, store: &PayloadStore) -> bool {
        if self.prepared {
            return false;
        }
        let empty = TxDelta {
            seq: state.seq,
            ..TxDelta::default()
        };
        self.prepare(state, &empty);
        self.absorb_deferred(state, store);
        self.apply(state, &empty, store);
        true
    }

    /// Free the GPU texture of an image whose current payload is still in flight, when its old
    /// contents must not stand in for it. True when one was resident.
    fn release_superseded(&mut self, id: Id) -> bool {
        let gpu = self.resident.get(&id).is_some_and(|r| {
            matches!(r.kind, TextureKind::Image | TextureKind::Placeholder)
        });
        if gpu {
            self.resident.remove(&id);
            self.kept.remove(&id);
            self.list.free_texture(id);
            self.stats.texture_frees += 1;
            self.account.freed += 1;
        }
        gpu
    }

    /// Bring residency in line with the texture table, the native receiver's way (`residency`):
    /// free what left the table or became a tombstone, then create, update or replace each chosen
    /// named texture. Returns the ids whose drawable size changed.
    pub(super) fn sync_textures(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        keep: &IntegerIdSet,
    ) -> Vec<Id> {
        use residency::{Resident, Upload};
        let mut resized = Vec::new();
        // Frees first, ascending (`rs_applier.gd` walks the resident ids sorted).
        let mut gone: Vec<Id> = if self.first {
            self.resident.keys().copied().collect()
        } else {
            delta
                .textures_removed
                .iter()
                .chain(delta.textures_upserted.iter())
                .copied()
                .collect()
        };
        gone.sort_unstable();
        gone.dedup();
        for id in gone {
            // FRZ-HOOK: a held record still draws from this texture; keep it resident so the
            // retention sweep keeps its payload.
            if keep.contains(&id) {
                continue;
            }
            let is_gone = state.textures.get(&id).is_none_or(|t| {
                t.status == EntryStatus::Freed
                    || (self.first
                        && (t.status != EntryStatus::Ok || self.resident[&id].kind != t.kind))
            });
            if !is_gone {
                continue;
            }
            self.kept.remove(&id);
            if let Some(r) = self.resident.remove(&id) {
                if bindable(r.kind) {
                    self.list.free_texture(id);
                    self.stats.texture_frees += 1;
                }
                self.surface_aliases.remove(&id);
                self.account.freed += 1;
                resized.push(id);
            }
        }
        if let Some(books) = &mut self.flipbooks {
            if std::mem::take(&mut books.textures_dirty) {
                self.pending.extend(&books.textures);
            }
        }
        let pending = std::mem::take(&mut self.pending);
        for &id in &pending {
            let Some(t) = state.textures.get(&id) else {
                continue;
            };
            if t.status != EntryStatus::Ok {
                continue;
            }
            match t.kind {
                TextureKind::Placeholder => {
                    if self
                        .resident
                        .get(&id)
                        .is_some_and(|r| r.kind == TextureKind::Placeholder)
                    {
                        continue;
                    }
                    let placeholder = Resident {
                        kind: TextureKind::Placeholder,
                        hash: None,
                        format: String::new(),
                        width: 0,
                        height: 0,
                        mipmaps: false,
                        uastc: false,
                        version: t.version,
                        shape: None,
                        opacity: None,
                    };
                    match self.resident.insert(id, placeholder) {
                        Some(_) => self.account.replaced += 1,
                        None => self.account.created += 1,
                    }
                    self.list
                        .upload_texture(id, 4, 4, &residency::placeholder_checker());
                    self.stats.texture_uploads += 1;
                    self.stats.texture_upload_bytes += 64;
                    resized.push(id);
                    self.account.uploads.push(Upload {
                        id,
                        hash: None,
                        op: "placeholder",
                        data_bytes: 0,
                        encoding: None,
                    });
                }
                // render-stream/16: a viewport's render target is an alias of its surface's
                // colour texture (TextureOp::Surface), defined once; it holds no bytes. A proxy
                // never becomes resident: draws bind its target (`proxy_hop`).
                TextureKind::Viewport => {
                    let Some(vp) = t.viewport else {
                        continue;
                    };
                    if self
                        .resident
                        .get(&id)
                        .is_some_and(|r| r.kind == TextureKind::Viewport)
                        && self.surface_aliases.get(&id) == Some(&vp)
                    {
                        continue;
                    }
                    self.resident.insert(
                        id,
                        Resident {
                            kind: TextureKind::Viewport,
                            hash: None,
                            format: String::new(),
                            width: 0,
                            height: 0,
                            mipmaps: false,
                            uastc: false,
                            version: t.version,
                            shape: None,
                            opacity: None,
                        },
                    );
                    self.surface_aliases.insert(id, vp);
                    self.list.alias_surface(id, vp as u32);
                    self.account.created += 1;
                    resized.push(id);
                }
                TextureKind::Proxy => {}
                TextureKind::Canvas => {
                    if self.resident.contains_key(&id) {
                        continue;
                    }
                    self.resident.insert(
                        id,
                        Resident {
                            kind: TextureKind::Canvas,
                            hash: None,
                            format: String::new(),
                            width: 0,
                            height: 0,
                            mipmaps: false,
                            uastc: false,
                            version: t.version,
                            shape: None,
                            opacity: None,
                        },
                    );
                    self.account.created += 1;
                    self.account.uploads.push(Upload {
                        id,
                        hash: None,
                        op: "canvas",
                        data_bytes: 0,
                        encoding: None,
                    });
                }
                TextureKind::Image => {
                    // G8kp: D3's choice of payload (the base `decoded` hash by default).
                    let Some(sel) = self.delivery.select(t) else {
                        if self.delivery.awaits(t) {
                            // Nothing to request yet. A payload of this version keeps drawing;
                            // older content must not.
                            let held = self.resident.get(&id)
                                .and_then(|r| kept_hash(&self.delivery, r, t));
                            if let Some(h) = held {
                                self.kept.insert(id, h);
                            } else if self.release_superseded(id) {
                                resized.push(id);
                            }
                        }
                        continue;
                    };
                    let hash = sel.hash;
                    let encoding = Some(sel.encoding);
                    let old = self.resident.get(&id).cloned();
                    let same = old
                        .as_ref()
                        .is_some_and(|r| r.kind == TextureKind::Image && r.hash == Some(hash));
                    // D6 (G8ku; G8kb in GSW): `keep` holds any payload of the entry's current
                    // version, so a variant appearing at an equal version is not refetched;
                    // `upgrade` switches to it. The kept hash is what the texture draws from.
                    let kept = !same && old.as_ref().and_then(|r| kept_hash(&self.delivery, r, t)).is_some();
                    if (same || kept) && !self.sabotage.reupload {
                        if let Some(r) = self.resident.get_mut(&id) {
                            r.version = t.version;
                            r.shape = Some(t.shape());
                            if kept {
                                self.kept.insert(id, r.hash.unwrap_or(hash));
                            } else {
                                self.kept.remove(&id);
                            }
                        }
                        continue;
                    }
                    if self.sabotage.stale_texture
                        && old
                            .as_ref()
                            .is_some_and(|r| r.kind == TextureKind::Image && r.format == "RGBA8")
                    {
                        continue;
                    }
                    let Some(px) = payloads.textures.get(&hash).filter(|_| payloads.has_pixels(&hash)) else {
                        if self.deferred.contains(&hash) {
                            // The old content stands in until this arrives, as does another
                            // encoding of the current content.
                            let held = old
                                .as_ref()
                                .filter(|r| r.kind == TextureKind::Image)
                                .and_then(|r| r.hash.filter(|h| {
                                    r.shape.as_ref() == Some(&t.shape())
                                        || t.hash == Some(*h)
                                        || t.variants.iter().any(|v| v.hash == *h)
                                }));
                            if let Some(h) = held {
                                self.kept.insert(id, h);
                                continue;
                            }
                            if self.release_superseded(id) {
                                resized.push(id);
                            }
                        }
                        continue;
                    };
                    let op = match &old {
                        None => {
                            self.account.created += 1;
                            "create"
                        }
                        Some(r)
                            if r.kind == TextureKind::Image
                                && r.format == px.format
                                && r.width == px.width
                                && r.height == px.height
                                && r.mipmaps == px.mipmaps =>
                        {
                            self.account.updated += 1;
                            "update"
                        }
                        Some(_) => {
                            self.account.replaced += 1;
                            "replace"
                        }
                    };
                    // `canvas2d`: the flag decides the samplers of its draws.
                    let mipmaps_changed =
                        self.mips.is_some() && old.as_ref().is_some_and(|o| o.mipmaps != px.mipmaps);
                    if old.as_ref().map(|o| (o.kind, o.width, o.height))
                        != Some((TextureKind::Image, px.width, px.height))
                        || mipmaps_changed
                    {
                        resized.push(id);
                        // A full and a reduced body can share one proof, which then covers
                        // different texels.
                        let proof = old.as_ref().and_then(|o| o.opacity.as_ref()).map(|o| o.id());
                        if proof.is_some() && proof == px.opacity.as_ref().map(|o| o.id()) {
                            self.opacity_changed();
                        }
                    }
                    self.resident.insert(
                        id,
                        Resident {
                            kind: TextureKind::Image,
                            hash: Some(hash),
                            format: px.format.clone(),
                            width: px.width,
                            height: px.height,
                            mipmaps: px.mipmaps,
                            uastc: sel.encoding == "uastc",
                            version: t.version,
                            shape: Some(t.shape()),
                            opacity: px.opacity.clone(),
                        },
                    );
                    self.kept.remove(&id);
                    debug_assert!(payloads.has_pixels(&hash));
                    self.uploaded_hashes.insert(hash);
                    upload_pixels(&mut self.list, id, px, self.sabotage.arena_upload);
                    self.stats.texture_uploads += 1;
                    self.stats.texture_upload_bytes += px.level0_bytes;
                    self.account.upload_bytes += px.data_len as u64;
                    self.account.uploads.push(Upload {
                        id,
                        hash: Some(hash),
                        op,
                        data_bytes: px.data_len as u64,
                        encoding,
                    });
                }
            }
        }
        self.pending = pending;
        // A map may arrive or change while the block payload stays resident. Refresh facts without
        // uploading pixels; disabling maps clears previously attached proofs on the next apply.
        if payloads.opacity_maps_enabled() || self.map_opacity_active {
            let mut changed = false;
            for r in self.resident.values_mut() {
                if crate::delivery::block_family(&r.format).is_some() {
                    let next = r.hash.and_then(|h| payloads.textures.get(&h))
                        .and_then(|px| px.opacity.clone());
                    changed |= r.opacity.as_ref().map(|o| o.id())
                        != next.as_ref().map(|o| o.id());
                    r.opacity = next;
                }
            }
            if changed { self.opacity_changed(); }
        }
        // Logical size can change while a resident payload stays identical (size_override).
        // Apply it after uploads, whose helpers seed the payload's source dimensions.
        // Viewport aliases read the live surface target: it can resize without a texture upsert.
        for &id in &self.pending {
            if let Some(t) = state.textures.get(&id) {
                let size = match t.kind {
                    TextureKind::Image if t.status == EntryStatus::Ok => {
                        Some(t.logical_size().map(|n| n.max(1) as u32))
                    }
                    _ => None,
                };
                if let Some(size) = size {
                    self.list.set_texture_size(id, size[0], size[1]);
                }
            }
        }
        self.map_opacity_active = payloads.opacity_maps_enabled();
        resized
    }
}

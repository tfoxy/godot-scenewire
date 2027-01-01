//! Payload delivery, retention and restoration.

use crate::*;

#[wasm_bindgen]
impl GswRs {
    /// The payload hashes held in memory, sorted hex, comma-separated (`live.reconnect`'s
    /// `memory_hashes`).
    pub fn memory_hashes(&self) -> String {
        let mut out: Vec<String> = self
            .payloads
            .textures
            .keys()
            .chain(self.payloads.meshes.keys())
            .chain(self.payloads.shaders.keys())
            .map(|h| h.to_hex())
            .collect();
        out.sort();
        out.join(",")
    }

    pub fn needed_count(&self) -> u32 {
        self.needed.len() as u32
    }

    pub fn needed_ptr(&self) -> *const u8 {
        self.needed_bytes.as_ptr()
    }

    /// One byte per needed hash: 0 a texture (GRT1, `.grt`), 1 a mesh surface (GRM1, `.grm`),
    /// 2 shader code (GRP1, `.grp`), 3 KTX2 (`.ktx2`), 4 opacity map (GOM1, `.gom1`), and, named by
    /// a rigid3d world alone, 5 a 3D mesh (GRG1) and 6 a texture (GRT1).
    pub fn needed_kinds_ptr(&self) -> *const u8 {
        self.needed_kinds.as_ptr()
    }

    /// Trailing needed hashes used only by flip-book frames can be deferred immediately.
    pub fn needed_flipbook_count(&self) -> usize {
        self.needed_flipbook_count
    }

    /// Enable GOM1 proofs and fetch map bodies. On from the start with the `opacity_maps` or `transcoder` option.
    pub fn set_opacity_maps(&mut self, on: bool) {
        self.payloads.set_opacity_maps(on);
    }

    pub fn opacity_maps_json(&self) -> String {
        format!("{{\"enabled\":{},\"missing\":{},\"mismatched\":{}}}",
            self.payloads.opacity_maps_enabled(), self.payloads.opacity_map_missing,
            self.payloads.opacity_map_mismatched)
    }

    /// Enable CPU pixel release only for sessions able to restore bodies over HTTP.
    pub fn set_release_uploaded(&mut self, on: bool) {
        self.release_uploaded = on;
    }

    /// Resolve one bounded slice and release completed uploaded textures. A lost context
    /// leaves pixels intact until its restore draw has uploaded them again.
    pub fn release_step(&mut self, budget_px: u32) -> i32 {
        let Some(a) = self.applier.as_ref() else {
            self.error = "release_step before start".into();
            return -1;
        };
        if !self.executor.as_mut().is_some_and(|x| x.context_state() == ContextState::Ready) {
            return self.opacity_resolve.len() as i32;
        }
        let t = prof::start();
        let pending = drain_releases(
            &mut self.opacity_resolve,
            &mut self.payloads,
            a,
            self.validator.as_ref().map(Validator::state),
            self.release_uploaded,
            u64::from(budget_px),
        );
        prof::add(prof::RELEASE_STEP, t);
        pending as i32
    }

    pub(crate) fn shrink_payload_buf(&mut self) {
        const PAYLOAD_BUF_KEEP_BYTES: usize = 1 << 20;
        if self.payload_buf.capacity() > PAYLOAD_BUF_KEEP_BYTES {
            self.payload_buf = Vec::new();
        }
    }

    /// Reserve room for the next needed payload; the caller writes it through a view.
    pub fn alloc_payload(&mut self, len: usize) -> *mut u8 {
        if self.payload_buf.len() < len {
            self.payload_buf.resize(len, 0);
        }
        self.payload_buf.as_mut_ptr()
    }

    /// Verify (SHA-256 against the next needed hash) and ingest the payload just written.
    pub fn provide(&mut self, len: usize) -> i32 {
        #[cfg(feature = "world3d")]
        if self.opts.rigid3d {
            if let Some(hash) = self.needed.get(self.provide_cursor).map(Hash::to_hex) {
                let code = self.world_payload(len, &hash);
                return if code < 0 { code } else { self.provide_staged() };
            }
        }
        let result = (|| {
            let Some(hash) = self.needed.get(self.provide_cursor).copied() else {
                self.error = "provide: nothing is needed".into();
                return -1;
            };
            let bytes = &self.payload_buf[..len];
            match self
                .payloads
                .provide(bytes, &hash, wire::LATEST, !self.opts.skip_payload_hash)
            {
                Ok(()) => {
                    self.note_quantized(&hash);
                    self.provide_cursor += 1;
                    self.totals.provided += 1;
                    self.totals.provided_bytes += len as u64;
                    self.verify.provided_in_frame += 1;
                    if self.opts.skip_payload_hash {
                        self.verify.unverified_used += 1;
                    }
                    0
                }
                Err(e) => {
                    self.error = fail(e);
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// G7o2: verify (SHA-256 against `hash_hex`, the needed hash the payload was fetched for) and
    /// decode the payload just written through `alloc_payload`, when it arrives (a fetch
    /// completion, between frames) rather than inside the frame that applies it. A mismatch is
    /// refused here (`resource-hash`, nothing staged), so the transaction can never use it.
    pub fn stage_payload(&mut self, len: usize, hash_hex: &str) -> i32 {
        #[cfg(feature = "world3d")]
        if self.opts.rigid3d {
            return self.world_payload(len, hash_hex);
        }
        let result = (|| {
            let Some(hash) = Hash::from_hex(hash_hex) else {
                self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
                return -1;
            };
            let bytes = &self.payload_buf[..len];
            if self.opts.parameters_only
                && render_stream_core::payload::payload_kind(bytes, wire::LATEST)
                    == render_stream_core::payload::PayloadKind::Shader
            {
                // Even discarded bodies must match the resource the caller requested.
                let result = render_stream_core::apply::payloads::verify_decode(
                    bytes, &hash, wire::LATEST, !self.opts.skip_payload_hash);
                return self.discard_shader(result.map(|_| ()));
            }
            if !self.payloads.opacity_maps_enabled()
                && render_stream_core::payload::payload_kind(bytes, wire::LATEST)
                    == render_stream_core::payload::PayloadKind::OpacityMap {
                return 0;
            }
            let result = if self.prefix_memo_on && self.ff_no_execute && !self.opts.skip_payload_hash {
                self.prefix_memo.stage(&mut self.stage, bytes, &hash, wire::LATEST)
            } else {
                self.stage.stage(bytes, &hash, wire::LATEST, !self.opts.skip_payload_hash)
            };
            match result {
                Ok(()) => {
                    self.stage.mark_refetchable(&hash);
                    self.verify.staged += 1;
                    0
                }
                Err(e) => {
                    self.verify.refused += 1;
                    self.error = fail(e);
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// Begin staging the payload fetched for `hash_hex` as it arrives, in pieces (a fetch
    /// body's chunks), instead of whole through `alloc_payload` and `stage_payload`. `size_hint`
    /// (the response's `Content-Length`, 0 when unknown) only sizes the buffer reserved for it,
    /// with no zero fill; a longer body grows it. Returns the stream's id (> 0), or -1 (`error`).
    /// Each piece: `stream_chunk_ptr`, a write through a view taken after that call (it may grow
    /// the memory), `stream_commit` (hashes it). Then `stream_finish`, or `stream_abort`.
    pub fn stream_begin(&mut self, hash_hex: &str, size_hint: usize) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        self.next_stream = if self.next_stream >= i32::MAX as u32 {
            1
        } else {
            self.next_stream + 1
        };
        let id = self.next_stream;
        self.streams.insert(
            id,
            PayloadStream::new(hash, wire::LATEST, !self.opts.skip_payload_hash, size_hint),
        );
        id as i32
    }

    /// A worker-owned body, hashed before transferring exclusive ownership to the caller.
    /// Its chunks must be exactly those bytes. The digest is checked against the main thread's
    /// requested hash at finish, through the same refusal and staging counters as a wasm hash.
    /// The `skip-payload-hash` sabotage takes the plain stream path and ignores the digest.
    pub fn stream_begin_hashed(&mut self, hash_hex: &str, digest_hex: &str, size_hint: usize) -> i32 {
        if self.opts.skip_payload_hash {
            return self.stream_begin(hash_hex, size_hint);
        }
        let Some(digest) = Hash::from_hex(digest_hex) else {
            self.error = "resource-hash: worker digest is not a sha256 hex name".into();
            self.verify.refused += 1;
            return -1;
        };
        let id = self.stream_begin(hash_hex, 0);
        if id > 0 {
            let hash = *self.streams[&(id as u32)].expected();
            self.streams.insert(id as u32,
                PayloadStream::with_digest(hash, wire::LATEST, digest, size_hint));
        }
        id
    }

    /// Room for the next `len` bytes of stream `id`, written by the caller through a view of
    /// the memory taken after this call. 0 when `id` is not open (aborted, or a reset dropped it).
    pub fn stream_chunk_ptr(&mut self, id: u32, len: usize) -> *mut u8 {
        match self.streams.get_mut(&id) {
            Some(s) => s.spare(len),
            None => std::ptr::null_mut(),
        }
    }

    /// The `len` bytes just written at `stream_chunk_ptr(id, n)` (`len <= n`) are the stream's
    /// next piece: hashed now. -1 when `id` is not open.
    pub fn stream_commit(&mut self, id: u32, len: usize) -> i32 {
        let Some(s) = self.streams.get_mut(&id) else {
            self.error = format!("resource-unavailable: payload stream {id} is not open");
            return -1;
        };
        // SAFETY: the caller wrote these `len` bytes at the spare capacity `stream_chunk_ptr`
        // returned (the ABI's contract), and wasm linear memory has no uninitialized bytes.
        unsafe { s.commit(len) };
        0
    }

    /// Stream `id` is complete: its SHA-256 (hashed piece by piece) checked against the hash it
    /// began for, and the payload decoded and staged, exactly as `stage_payload` stages the same
    /// bytes (and refuses them: `resource-hash`, nothing staged). An unmipmapped RGBA8 texture keeps
    /// the stream's buffer as its pixels. The buffer is freed either way.
    pub fn stream_finish(&mut self, id: u32) -> i32 {
        let Some(s) = self.streams.remove(&id) else {
            self.error = format!("resource-unavailable: payload stream {id} is not open");
            return -1;
        };
        #[cfg(feature = "world3d")]
        if self.opts.rigid3d {
            return self.world_arrival(s);
        }
        if self.opts.parameters_only && s.is_shader() {
            return self.discard_shader(s.finish().map(|_| ()));
        }
        if !self.payloads.opacity_maps_enabled() && s.is_opacity_map() { return 0; }
        let hash = *s.expected();
        match self.stage.stage_stream(s) {
            Ok(()) => {
                self.stage.mark_refetchable(&hash);
                self.verify.staged += 1;
                0
            }
            Err(e) => {
                self.verify.refused += 1;
                self.error = fail(e);
                -1
            }
        }
    }

    /// Drop stream `id` and free its buffer (a failed, aborted or superseded fetch).
    pub fn stream_abort(&mut self, id: u32) {
        self.streams.remove(&id);
    }

    /// The payload streams open now (the shell's leak check).
    pub fn stream_count(&self) -> u32 {
        self.streams.len() as u32
    }

    /// Diagnostic kind and decoded residency bytes for a staged payload.
    pub fn staged_info(&self, hash_hex: &str) -> String {
        let (kind, bytes) = Hash::from_hex(hash_hex)
            .map_or(("other", 0), |h| self.stage.info(&h));
        format!("{kind},{bytes}")
    }

    /// Whether `hash_hex` is staged (verified, not yet provided).
    pub fn is_staged(&self, hash_hex: &str) -> bool {
        #[cfg(feature = "world3d")]
        if Hash::from_hex(hash_hex).is_some_and(|h| self.world3d.has_arrived(&h)) {
            return true;
        }
        Hash::from_hex(hash_hex).is_some_and(|h| self.stage.has(&h))
    }

    /// G8kb: whether `hash_hex` names a KTX2 payload (a `uastc` variant of a texture of the
    /// accepted state): the shell transcodes it (`stage_ktx2`, the worker, `stage_transcoded`)
    /// instead of staging it with `stage_payload`.
    pub fn is_ktx2(&self, hash_hex: &str) -> bool {
        let (Some(h), Some(v)) = (Hash::from_hex(hash_hex), self.validator.as_ref()) else {
            return false;
        };
        uastc_hashes(v.state()).contains(&h)
    }

    /// Whether a context-restore hash identifies a resident UASTC texture.
    pub fn is_restore_ktx2(&self, hash_hex: &str) -> bool {
        Hash::from_hex(hash_hex).is_some_and(|hash| self.restore_ktx2_shape(hash).is_some())
    }

    /// Verify a refetched KTX2 against the source used by the resident upload.
    pub fn stage_restore_ktx2(&mut self, len: usize, hash_hex: &str) -> i32 {
        self.stage_ktx2_with(len, hash_hex, true)
    }

    /// step 1 of a KTX2 payload's arrival. Verify the
    /// bytes just written through `alloc_payload` (SHA-256 against `hash_hex`, then rs-core's KTX2
    /// header and shape checks against the entry listing it) before the shell posts them to its
    /// transcoder worker; nothing is staged yet. A mismatch is refused here (`resource-hash`), as
    /// `stage_payload` refuses one, so a perturbed KTX2 is never transcoded.
    pub fn stage_ktx2(&mut self, len: usize, hash_hex: &str) -> i32 {
        self.stage_ktx2_with(len, hash_hex, false)
    }

    fn restore_ktx2_shape(&self, hash: Hash) -> Option<(i64, i64, bool)> {
        self.applier.as_ref()?.restore_ktx2_shape(hash)
    }

    fn stage_ktx2_with(&mut self, len: usize, hash_hex: &str, restore: bool) -> i32 {
        let result = (|| {
            let Some(hash) = Hash::from_hex(hash_hex) else {
                self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
                return -1;
            };
            let shape = if restore {
                self.restore_ktx2_shape(hash)
            } else {
                self.validator.as_ref().and_then(|v| {
                    v.state().textures.values().find_map(|t| {
                        t.variants
                            .iter()
                            .any(|x| x.hash == hash && x.encoding == VariantEncoding::Uastc)
                            .then_some((t.width, t.height, t.mipmaps))
                    })
                })
            };
            let Some((w, h, mips)) = shape else {
                self.verify.refused += 1;
                let source = if restore {
                    "resident textures"
                } else {
                    "accepted state"
                };
                self.error =
                    format!("resource-payload: {hash_hex} is not a uastc variant of the {source}");
                return -1;
            };
            let verify = !self.opts.skip_payload_hash;
            match render_stream_core::apply::payloads::verify_ktx2(
                &self.payload_buf[..len],
                &hash,
                verify,
                w,
                h,
                mips,
            ) {
                Ok(()) => {
                    self.ktx2_verified
                        .insert((hash, restore), (w as u32, h as u32, mips, len, verify));
                    0
                }
                Err(e) => {
                    self.verify.refused += 1;
                    self.error = fail(e);
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// G8kb: step 3 of a KTX2 payload's arrival. Stage the worker's transcode of `hash_hex` (every
    /// level, level 0 first, just written through `alloc_payload`) as `format`, an Image.Format
    /// name (a block format this context uploads, or `RGBA8`). Only a KTX2 `stage_ktx2` verified
    /// may be staged; `provide_staged` then moves it to the store like any staged payload.
    pub fn stage_transcoded(&mut self, len: usize, hash_hex: &str, format: &str) -> i32 {
        self.stage_transcoded_with(len, hash_hex, format, TranscodeArrival::Replay)
    }

    /// Stage a transcode whose source KTX2 can be fetched again by its hash.
    pub fn stage_http_transcoded(&mut self, len: usize, hash_hex: &str, format: &str) -> i32 {
        self.stage_transcoded_with(len, hash_hex, format, TranscodeArrival::Http)
    }

    /// Restore a verified KTX2 into the store. A transaction can be fetching the same hash, so
    /// leave its staged body available for `provide_staged`.
    pub fn stage_restore_transcoded(&mut self, len: usize, hash_hex: &str, format: &str) -> i32 {
        self.stage_transcoded_with(len, hash_hex, format, TranscodeArrival::Restore)
    }

    fn stage_transcoded_with(
        &mut self,
        len: usize,
        hash_hex: &str,
        format: &str,
        arrival: TranscodeArrival,
    ) -> i32 {
        let restore = arrival == TranscodeArrival::Restore;
        let result = (|| {
            let Some(hash) = Hash::from_hex(hash_hex) else {
                self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
                return -1;
            };
            let Some((w, h, mips, ktx2_len, verified)) =
                self.ktx2_verified.remove(&(hash, restore))
            else {
                self.error = format!(
                    "resource-unverified: KTX2 {hash_hex} was transcoded without being verified"
                );
                return -1;
            };
            if self.astc_stopped && render_stream_core::delivery::block_family(format) == Some("astc") {
                // Transcoded before the context rejected ASTC.
                self.error = format!("delivery-transcode-failed: {format} is not usable");
                return -1;
            }
            match render_stream_core::apply::payloads::texture_transcoded(
                format,
                w,
                h,
                mips,
                &self.payload_buf[..len],
            ) {
                Ok(mut px) => {
                    px.encoded_len = ktx2_len;
                    px.refetchable = arrival != TranscodeArrival::Replay;
                    // `canvas2d`: the worker sends every level of the KTX2.
                    if self.payloads.lower_levels() {
                        px = px.with_lower_levels(&self.payload_buf[..len]);
                    }
                    let decoded = Decoded::Texture(px);
                    if restore {
                        self.insert_restored(hash, decoded, ktx2_len);
                    } else {
                        self.stage.put(hash, decoded, ktx2_len, verified);
                    }
                    self.verify.staged += 1;
                    0
                }
                Err(e) => {
                    self.error = format!("delivery-transcode-failed: {e}");
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// the transcode of KTX2
    /// `hash_hex` failed (`delivery-transcode-failed`). The variant is refused for the session, so
    /// D3 falls through to the entry's next choice (at worst `decoded`, always servable), and the
    /// needed set is recomputed for the transaction being fetched: the shell re-reads it and
    /// fetches what is neither held nor staged. Returns `accept`'s code (`ACCEPT_TRANSACTION`
    /// when nothing more is needed), or -1 before a session.
    pub fn transcode_failed(&mut self, hash_hex: &str) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        self.ktx2_verified.remove(&(hash, false));
        let Some(a) = self.applier.as_mut() else {
            self.error = "transcode_failed before start".into();
            return -1;
        };
        a.delivery.refuse(hash);
        self.compute_needed()
    }

    /// Refuse a failed transcode for this session. Replace it in deferred work using the
    /// currently accepted texture entries, and return missing replacement hashes as consecutive
    /// 64-character hex names. A replacement already in the store is picked up by the next apply
    /// or revisit. The remainder of a pending transaction's provide order is preserved.
    pub fn transcode_failed_current(
        &mut self,
        hash_hex: &str,
    ) -> Result<String, wasm_bindgen::JsError> {
        let hash = Hash::from_hex(hash_hex)
            .ok_or_else(|| wasm_bindgen::JsError::new("transcode_failed_current: bad hash"))?;
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return Err(wasm_bindgen::JsError::new(
                "transcode_failed_current before start",
            ));
        };
        self.ktx2_verified.remove(&(hash, false));
        let replacements = a.refuse_transcode(v.state(), hash);
        self.remove_needed(hash);
        Ok(replacements
            .into_iter()
            .filter(|h| !self.payloads.has_pixels(h))
            .map(|h| h.to_hex())
            .collect())
    }

    /// This context cannot upload ASTC after all (the caller's probe failed after a restore). Use
    /// none from here on, and defer the replacements of the textures in use. 1 when that changed
    /// the fetches the shell should make (`take_upload_fallback`), else 0.
    pub fn stop_astc(&mut self) -> i32 {
        self.astc_stopped = true;
        self.delivery.gpu_formats = match self
            .delivery
            .gpu_formats
            .split(',')
            .filter(|f| *f != "astc")
            .collect::<Vec<_>>()
            .join(",")
        {
            none if none.is_empty() => "none".into(),
            families => families,
        };
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        let staged = self.stage.take_astc();
        let (refused, mut replacements) = a.stop_astc(v.state(), &self.payloads, &staged);
        replacements.retain(|hash| !self.payloads.has_pixels(hash));
        self.set_upload_fallback(refused, replacements)
    }

    /// Whether this context rejected ASTC, so the next hello must not offer it.
    pub fn astc_stopped(&self) -> bool {
        self.astc_stopped
    }

    /// Bodies an apply refused before upload join what the next draw answers.
    pub(crate) fn note_refused_bodies(&mut self, refused: Option<(Vec<Hash>, Vec<Hash>)>) {
        if let Some((refused, replacements)) = refused {
            self.set_upload_fallback(refused, replacements);
        }
    }

    /// Queue refused and missing replacement hashes for the shell, after any it has not taken yet.
    /// 1 when there are any.
    pub(crate) fn set_upload_fallback(&mut self, refused: Vec<Hash>, replacements: Vec<Hash>) -> i32 {
        if refused.is_empty() && replacements.is_empty() {
            return i32::from(!self.upload_fallback.is_empty());
        }
        for &hash in &refused {
            self.remove_needed(hash);
        }
        append_fallback(&mut self.upload_fallback, refused, replacements);
        1
    }

    pub(crate) fn remove_needed(&mut self, hash: Hash) -> Option<bool> {
        let from = self.provide_cursor.min(self.needed.len());
        let i = self.needed[from..]
            .iter()
            .position(|h| *h == hash)
            .map(|i| from + i)?;
        let flipbook_only = i >= self.needed.len() - self.needed_flipbook_count;
        if flipbook_only {
            self.needed_flipbook_count -= 1;
        }
        self.needed.remove(i);
        if i < self.needed_kinds.len() {
            self.needed_kinds.remove(i);
        }
        if (i + 1) * 32 <= self.needed_bytes.len() {
            self.needed_bytes.drain(i * 32..(i + 1) * 32);
        }
        Some(flipbook_only)
    }

    /// A live client stops waiting for the needed payload `hash_hex`, still being fetched: it
    /// leaves the needed set, the apply goes ahead without it, and what draws it is skipped until it
    /// reaches the store (`restore_take`), when `revisit` or the next transaction's apply draws it.
    /// An image changed in place, with the same size and format, is drawn from its old payload
    /// meanwhile. Shader code may be deferred too: its
    /// shader gets no program meanwhile and what its materials draw is omitted (never drawn
    /// shaderless); once the code is in the store the shader is pending again (`pending_shaders`)
    /// and compiles before the revisit or apply that draws it. 0, or -1 (`error`).
    pub fn defer_payload(&mut self, hash_hex: &str) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        if self.applier.is_none() {
            self.error = "defer before start".into();
            return -1;
        }
        #[cfg(feature = "world3d")]
        if self.world_need(&hash) && self.remove_needed(hash).is_some() {
            return 0;
        }
        let Some(flipbook_only) = self.remove_needed(hash) else {
            self.error = format!("resource-defer: payload {hash_hex} is not needed");
            return -1;
        };
        let a = self.applier.as_mut().unwrap();
        if flipbook_only {
            a.defer_flipbook(hash);
        } else {
            a.defer(hash);
        }
        0
    }

    /// With no transaction accepted and unapplied: the deferred payloads that reached the store
    /// are made resident and what draws them re-lowered, an apply of an empty delta over the same
    /// state (no ack, no evidence row). 1 when it applied (the caller draws), else 0.
    pub fn revisit(&mut self) -> i32 {
        let applied = self.revisit_with(false);
        // A body of the applied world changes no 2D item.
        #[cfg(feature = "world3d")]
        let applied = applied | i32::from(self.world3d.take_due());
        applied
    }

    /// J1: with no transaction accepted and unapplied, an apply of an empty delta over the same
    /// state that takes the emitter buffers set since the last apply (a particle simulation that
    /// settled between transactions). 1 when it applied (the caller draws), else 0.
    pub fn reapply(&mut self) -> i32 {
        self.revisit_with(true)
    }

    fn revisit_with(&mut self, always: bool) -> i32 {
        // The first transaction reconciles inherited textures with the new session's state.
        if self.first_tx {
            return 0;
        }
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        self.payloads.prepare_opacity_maps(v.state());
        a.pinned_shader_time = self.pinned_shader_time;
        let applied = if let Some(ablation) = self.opts.ablation.as_mut() {
            render_stream_core::apply::ablation::revisit_web(
                ablation, v.state(), &self.payloads, a, always,
            )
        } else if always {
            a.reapply(v.state(), &self.payloads)
        } else {
            a.revisit(v.state(), &self.payloads)
        };
        let refused = a.take_refused_bodies();
        if !applied {
            return 0;
        }
        if self.opts.policy.shader_time == ShaderTime::Pinned && self.pinned_shader_time.is_none() {
            self.pinned_shader_time = v.state().shader_time.map(|time| time as f32);
        }
        let st = &a.stats;
        self.stats.lowered_draws = st.lowered_draws;
        self.stats.assembly_skips = st.assembly_skips;
        self.stats.emitted_draws = st.emitted_draws;
        self.stats.vertices = st.vertex_count;
        self.stats.indices = st.index_count;
        self.stats.draws = st.emitted_draws;
        self.stats.set_expected(a);
        self.note_refused_bodies(refused);
        1
    }

    /// Names membership for a live client's tracked payloads: `hashes_hex` is whole 64-char hex
    /// names back to back; one byte per name, 1 when the newest accepted state names it (any
    /// entry, any variant: `Validator::names_contains`), else 0. Only /11 and later keep the
    /// names, so below /11 every name answers 1 (nothing is pruned). A malformed name answers 1.
    pub fn names_mask(&self, hashes_hex: &str) -> Vec<u8> {
        let n = hashes_hex.len() / 64;
        let mut out = vec![1u8; n];
        let Some(v) = self.validator.as_ref() else {
            return out;
        };
        for (k, b) in out.iter_mut().enumerate() {
            let hex = hashes_hex.get(64 * k..64 * k + 64).unwrap_or("");
            if let Some(h) = Hash::from_hex(hex) {
                *b = u8::from(v.names_contains(&h));
            }
        }
        out
    }

    /// A staged payload (verified, not yet in the store) nothing uses any more is dropped. Whether
    /// one was.
    pub fn drop_staged(&mut self, hash_hex: &str) -> bool {
        #[cfg(feature = "world3d")]
        if Hash::from_hex(hash_hex).is_some_and(|h| self.world3d.drop_arrived(&h)) {
            self.stage.take(&Hash::from_hex(hash_hex).unwrap());
            return true;
        }
        Hash::from_hex(hash_hex).is_some_and(|h| self.stage.take(&h).is_some())
    }

    /// A context restore could not fetch `hash_hex` again (a resident texture payload the store
    /// no longer holds): the textures resident from it leave residency, never drawn from stale
    /// contents, and what draws them is re-lowered by the next `revisit` (no transaction prepared)
    /// or apply. Returns how many textures left residency, or -1 before a session.
    pub fn restore_unavailable(&mut self, hash_hex: &str) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        let Some(a) = self.applier.as_mut() else {
            self.error = "restore_unavailable before start".into();
            return -1;
        };
        self.ktx2_verified.remove(&(hash, true));
        a.restore_unavailable(hash) as i32
    }

    /// The payloads deferred and not in the store yet.
    pub fn deferred_count(&self) -> u32 {
        self.applier.as_ref().map_or(0, |a| a.deferred_len() as u32)
    }

    /// G7o2: provide the next needed payload from the stage (verified when it arrived). Fails when
    /// it was never staged, i.e. never verified: the caller must not apply.
    pub fn provide_staged(&mut self) -> i32 {
        let Some(hash) = self.needed.get(self.provide_cursor).copied() else {
            self.error = "provide: nothing is needed".into();
            return -1;
        };
        #[cfg(feature = "world3d")]
        match self.deliver_world_body(&hash) {
            Ok(false) => {}
            Ok(true) => {
                self.provide_cursor += 1;
                return 0;
            }
            Err(e) => {
                self.error = fail(e);
                return -1;
            }
        }
        let Some(s) = self.stage.take(&hash) else {
            self.error = format!(
                "resource-unverified: payload {} was not verified before use",
                hash.to_hex()
            );
            return -1;
        };
        self.payloads.insert(hash, s.decoded);
        self.note_quantized(&hash);
        self.provide_cursor += 1;
        self.totals.provided += 1;
        self.totals.provided_bytes += s.bytes as u64;
        self.verify.provided_staged += 1;
        if !s.verified {
            self.verify.unverified_used += 1;
        }
        0
    }

    /// On-demand cover diagnostics for the root list.
    pub fn cover_json(&self) -> String {
        let Some(a) = &self.applier else {
            return String::new();
        };
        format!(
            "{{\"culled_draws\":{},\"culled_tiles\":{},\"tile_hidden_pixels\":{},\"drawn_ops\":{}}}",
            a.stats.covered_draws,
            a.list.depth_tiles.len(),
            a.stats.tile_hidden_px,
            a.list.draws.len(),
        )
    }

    /// G7k (Q10 soak): residency, one JSON object. `entries`/`bytes` are the `PayloadStore`'s own
    /// cache held now, and `evictions` are what it has freed so far this connection
    /// (`budget_bytes` is `null` when no `RS_RECEIVER_MEMORY_BUDGET_BYTES` was set, so a caller
    /// can tell "no budget" from "budget respected with headroom"). `resident_textures`/
    /// `resident_meshes` are [`Applier::retained`]'s GPU-object counts -- 0 before a session
    /// starts, so this is safe to call at any time, not only after a context restore.
    pub fn residency_json(&self) -> String {
        let owned = self
            .applier
            .as_ref()
            .map(|a| a.retained())
            .unwrap_or_default();
        let (gl_bytes, pinned_bytes) = self.pinned_and_gl_bytes();
        // Diagnostic-only walk: no per-stage or per-frame accounting on the normal path.
        // Count shared pixel allocations once per store entry, not once per Arc owner.
        let (mut decoded_bytes, mut block_bytes, mut half_bytes) = (0u64, 0u64, 0u64);
        for px in self.payloads.textures.values() {
            decoded_bytes += px.rgba.len() as u64;
            block_bytes += px.compressed.as_ref().map_or(0, |b| b.len() as u64);
            half_bytes += px.half.as_ref().map_or(0, |b| b.len() as u64);
            // `canvas2d`: the lower levels count with their level 0's kind.
            let lower = px.lower.bytes.as_ref().map_or(0, |b| b.len() as u64);
            *match (&px.half, &px.compressed) {
                (Some(_), _) => &mut half_bytes,
                (None, Some(_)) => &mut block_bytes,
                (None, None) => &mut decoded_bytes,
            } += lower;
        }
        let released: Vec<_> = self.payloads.textures.values().filter(|px| px.released).collect();
        let pending_px: u64 = self.opacity_resolve.iter().filter_map(|(h, id, _)| {
            let px = self.payloads.textures.get(h)?;
            let o = px.opacity.as_ref()?;
            (!px.released && o.id() == *id).then(|| o.unresolved_pixels())
        }).sum();
        format!(
            "{{\"entries\":{},\"bytes\":{},\"gl_texture_bytes\":{},\"pinned_bytes\":{},\"evictions\":{},\"budget_bytes\":{},\"resident_items\":{},\"resident_textures\":{},\"resident_meshes\":{},\"resident_shaders\":{},\"resident_materials\":{},\"decoded_texture_bytes\":{},\"block_texture_bytes\":{},\"half_texture_bytes\":{},\"opacity_resolve_pending\":{},\"opacity_resolve_pending_px\":{},\"released_textures\":{},\"released_texture_bytes\":{},\"recording_capacity\":{},\"payload_scratch_capacity\":{},\"rx_capacity\":{},\"upload_arena_capacity\":{}{}}}",
            self.payloads.len(),
            self.payloads.total_bytes(),
            gl_bytes,
            pinned_bytes,
            self.totals.residency_evictions,
            match self.opts.memory_budget_bytes {
                Some(b) => b.to_string(),
                None => "null".to_string(),
            },
            owned[0],
            owned[2],
            owned[3],
            owned[4],
            owned[5],
            decoded_bytes,
            block_bytes,
            half_bytes,
            self.opacity_resolve.len(),
            pending_px,
            released.len(),
            released.iter().map(|px| px.level0_bytes + px.lower.len).sum::<u64>(),
            self.data.capacity(),
            self.payload_buf.capacity(),
            self.rx.capacity(),
            self.applier.as_ref().map_or(0, |a| a.list.texture_bytes.capacity()),
            self.retention_keys(),
        )
    }

    /// W11c: the stream residency report:
    /// the dynamic bodies held, the retention rule's drops and queue, and |names(S_n)| and |C|
    /// (`store-bounded`: entries <= |names| + window).
    fn retention_keys(&self) -> String {
        if !self.framed_stream {
            return String::new();
        }
        let d = &self.payloads.dynamic;
        let (names, carried) = self
            .validator
            .as_ref()
            .map(|v| (v.names_len(), v.carried_len()))
            .unwrap_or_default();
        format!(
            ",\"dynamic_meshes\":{},\"dynamic_surfaces\":{},\"dynamic_bytes\":{},\"dynamic_bodies_total\":{},\"released_total\":{},\"release_pending\":{},\"names\":{},\"carried\":{}",
            d.len(),
            d.surfaces(),
            d.bytes(),
            d.bodies_total,
            self.retention.released_total,
            self.retention.pending_len(),
            names,
            carried
        )
    }

    /// W11c (`inline-fetch-zero`): may the fetcher GET `hash_hex`
    /// over HTTP now? "" when it may, otherwise the validator's refusal
    /// (`inline-fetch-zero: ...`), which the fetcher reports as a receiver failure.
    pub fn check_fetch(&self, hash_hex: &str) -> String {
        let (Some(v), Some(h)) = (self.validator.as_ref(), Hash::from_hex(hash_hex)) else {
            return String::new();
        };
        match v.check_fetch(&h) {
            Ok(()) => String::new(),
            Err(e) => fail(e),
        }
    }

    /// G7k: (GL texture bytes, pinned bytes). GL texture bytes are the resident textures' level-0
    /// RGBA8 (what the page holds as texture objects, each resident texture once) and, under
    /// `canvas2d`, the lower levels their objects hold. Pinned bytes
    /// are the store's referenced entries -- the floor [`PayloadStore::evict_unreferenced`]
    /// cannot go below.
    fn pinned_and_gl_bytes(&self) -> (u64, u64) {
        let Some(a) = self.applier.as_ref() else {
            return (0, 0);
        };
        let gl: std::collections::HashSet<_> = a.resident_texture_hashes().collect();
        let gl_bytes = gl.iter().filter_map(|h| self.payloads.textures.get(h))
            .map(|px| px.level0_bytes).sum::<u64>() + a.gpu_level_bytes();
        let mut referenced = a.referenced_payload_hashes();
        self.held.protect_payloads(&mut referenced);
        if let Some(v) = self.validator.as_ref() {
            self.payloads.protect_opacity_maps(v.state(), &mut referenced);
            referenced.extend(
                self.payloads.hashes().filter(|h| v.check_fetch(h).is_err()).copied(),
            );
        }
        let pinned = self.payloads.bytes_of(&referenced);
        (gl_bytes, pinned)
    }

    /// G7o2 `payload-verified-before-use` counts, one JSON object.
    pub fn payload_verify_json(&self) -> String {
        let v = &self.verify;
        format!(
            "{{\"staged\":{},\"refused\":{},\"provided_staged\":{},\"provided_in_frame\":{},\"unverified_used\":{},\"still_staged\":{}}}",
            v.staged,
            v.refused,
            v.provided_staged,
            v.provided_in_frame,
            v.unverified_used,
            self.stage.len()
        )
    }

    /// GLJ: `{"arena":A,"shared":S}`, the texture bytes the last `draw` took from the draw list's
    /// byte arena (a copy `apply` made) and from the payload store's own bytes (shared, no copy).
    pub fn last_upload_bytes_json(&self) -> String {
        let (arena, shared) = self.last_upload_bytes;
        format!("{{\"arena\":{arena},\"shared\":{shared}}}")
    }

    /// G7u (D14, D29): the resident textures' payload hashes the store no longer holds, sorted
    /// hex, comma-separated. A context restore refetches each before the restore `draw`, which
    /// re-uploads only what the store holds.
    pub fn restore_missing(&mut self) -> String {
        let state = self.validator.as_ref().map(Validator::state);
        self.applier
            .as_mut()
            .map(|a| {
                if let Some(state) = state {
                    a.restore_awaited(state, &self.payloads);
                }
                let mut missing = a.restore_missing(&self.payloads);
                for &hash in &self.payloads.particles.requested {
                    if !self
                        .payloads
                        .textures
                        .get(&hash)
                        .is_some_and(|px| px.floats.is_some())
                        && !missing.contains(&hash)
                    {
                        missing.push(hash);
                    }
                }
                missing
                    .iter()
                    .map(|h| h.to_hex())
                    .collect::<Vec<_>>()
                    .join(",")
            })
            .unwrap_or_default()
    }

    /// G7u: a refetched payload (verified when it arrived, `stage_payload`) into the store, for a
    /// context restore. 0, or -1 when it was never staged (`error`).
    pub fn restore_take(&mut self, hash_hex: &str) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        #[cfg(feature = "world3d")]
        match self.deliver_world_body(&hash) {
            Ok(false) => {}
            Ok(true) => return 0,
            Err(e) => {
                self.error = fail(e);
                return -1;
            }
        }
        let Some(s) = self.stage.take(&hash) else {
            self.error =
                format!("resource-unverified: payload {hash_hex} was not verified before use");
            return -1;
        };
        self.insert_restored(hash, s.decoded, s.bytes);
        0
    }

    fn insert_restored(&mut self, hash: Hash, decoded: Decoded, bytes: usize) {
        self.payloads.insert(hash, decoded);
        self.note_quantized(&hash);
        self.totals.provided += 1;
        self.totals.provided_bytes += bytes as u64;
        if let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) {
            a.check_restored_body(v.state(), &self.payloads, hash);
            let refused = a.take_refused_bodies();
            self.note_refused_bodies(refused);
        }
    }

    /// G7u `live.context_loss` facts, one JSON object: what is resident (the applier's textures
    /// and meshes) and what the last `draw` sent (`restore_draw` true when it re-sent everything
    /// to a restored context: its texture uploads, and the vertex and index bytes that carry every
    /// mesh's geometry, since meshes are lowered into the list's shared buffers).
    pub fn restore_json(&self) -> String {
        let owned = self
            .applier
            .as_ref()
            .map(|a| a.retained())
            .unwrap_or_default();
        let es = &self.last_exec;
        format!(
            "{{\"restore_draw\":{},\"restores\":{},\"resident_textures\":{},\"resident_meshes\":{},\"texture_uploads\":{},\"vertex_bytes\":{},\"index_bytes\":{},\"draw_calls\":{}}}",
            self.last_restore_draw,
            self.totals.restores,
            owned[2],
            owned[3],
            es.texture_uploads,
            es.vertex_bytes,
            es.index_bytes,
            es.draw_calls
        )
    }
}


impl GswRs {
    fn discard_shader(&mut self, result: Result<(), wire::Error>) -> i32 {
        if let Err(error) = result {
            self.verify.refused += 1;
            self.error = fail(error);
            return -1;
        }
        0
    }
}

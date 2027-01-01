//! Recording and live session lifecycle.

use crate::*;

#[wasm_bindgen]
impl GswRs {
    /// Step 1, file mode: reserve `len` bytes for the recording; the caller writes them through a
    /// view of the returned pointer.
    pub fn alloc_recording(&mut self, len: usize) -> *mut u8 {
        self.prefix_memo = prefix_memo::PrefixMemo::default();
        self.data = vec![0; len];
        self.data.as_mut_ptr()
    }

    /// Frame the loaded recording: the record count, or -1 (see `error`).
    pub fn load(&mut self, len: usize) -> i32 {
        self.prefix_memo = prefix_memo::PrefixMemo::default();
        self.data.truncate(len);
        if !self.data.starts_with(&wire::MAGIC) {
            self.error = "bad-magic: not a render-stream/24 recording".into();
            return -1;
        }
        self.framed_stream = true;
        match wire::split_records(&self.data, wire::LATEST) {
            Ok(spans) => {
                self.spans = spans;
                self.spans.len() as i32
            }
            Err(e) => {
                self.error = fail(e);
                -1
            }
        }
    }

    /// Drop the session (state, payloads, list) and keep the GL context: a new repeat.
    pub fn reset(&mut self) -> i32 {
        self.prefix_memo.reset_hits();
        if let Some(ablation) = self.opts.ablation.as_mut() { ablation.reset_totals(); }
        self.validator = None;
        if let Some(background) = self.static_background.as_mut() {
            background.roots.clear();
        }
        if let Some(m) = self.movement.as_mut() { m.invalidate(); }
        self.pick_snapshot = PickSnapshotCache::default();
        self.deferred_frees.clear();
        self.query.gen += 1;
        self.opacity_resolve.clear();
        self.applier = None;
        self.payloads.clear();
        self.retention.clear();
        self.w11 = W11Totals::default();
        self.summary_dispose = (0, 0, 0);
        self.stage.clear();
        self.streams.clear();
        self.ktx2_verified.clear();
        self.upload_fallback.clear();
        self.verify = VerifyCounts::default();
        self.needed.clear();
        self.needed_flipbook_count = 0;
        self.flipbook_picture = false;
        self.accepted.clear();
        self.digested = 0;
        self.first_tx = true;
        self.totals = Totals::default();
        self.stats = Stats::default();
        self.evidence.clear();
        self.unsupported_out.clear();
        self.prev_unsupported.clear();
        self.reported_lights.clear();
        self.typed_seen.clear();
        self.pending.clear();
        self.held.clear();
        self.param_log.clear();
        #[cfg(feature = "world3d")]
        self.world3d.reset(false, self.executor.as_mut());
        0
    }

    /// Prepare the context before a live session arrives. Existing executors are retained.
    pub fn prepare_executor(&mut self) -> i32 {
        if self.executor.is_some() { return 0; }
        match CanvasItemsExecutor::begin(self.canvas.clone(), self.opts.exec) {
            Ok(executor) => {
                self.draw_loss = Some(LossWatch::new(self.canvas.as_ref()));
                self.executor = Some(executor);
                0
            }
            Err(e) => { self.error = e; -1 }
        }
    }

    /// Settle one builtin on the client's existing frame tick: 0 done, 1 more, -1 error.
    pub fn prepare_step(&mut self) -> i32 {
        let Some(executor) = self.executor.as_mut() else { return 0; };
        match executor.prepare_step() {
            Ok(true) => 0,
            Ok(false) => 1,
            Err(e) => { self.error = e; -1 }
        }
    }

    /// Accept the session record and size the target from its viewport.
    pub fn start(&mut self) -> i32 {
        match self.start_inner() {
            Ok(()) => 0,
            Err(e) => {
                self.error = e;
                -1
            }
        }
    }

    pub(crate) fn session_validator(&self) -> Result<Validator, String> {
        let span = *self.spans.first().ok_or("missing-session: no records")?;
        let opts = Options {
            version: wire::LATEST,
            // Live mode digests inline: a message is not kept after `live_accept`, and D31's
            // deferred digest needs the bytes, which only file mode holds. PH2: unless the caller
            // reads no digest at all.
            digest: if self.opts.digest_never {
                DigestPolicy::Never
            } else if self.opts.digest_inline || self.live {
                DigestPolicy::Inline
            } else {
                DigestPolicy::Deferred
            },
            verify_payload_hashes: !self.opts.skip_payload_hash,
            early_prune: false,
            no_predict_reset: self.opts.no_predict_reset,
            canvas2d: self.live.then_some(self.canvas2d_offered),
            item_meta: if self.movement.is_some() {
                use render_stream_core::item_meta::{ItemMetaAsk, ItemMetaRequest, V2_FIELDS};
                ItemMetaAsk::Asked(ItemMetaRequest {
                    fields: V2_FIELDS.iter().map(|name| name.to_string()).collect(),
                    groups: if self.static_background.is_some() {
                        vec![render_stream_core::item_meta::STATIC_BACKGROUND_GROUP.into()]
                    } else { Vec::new() },
                    meta_keys: Vec::new(),
                })
            } else {
                Default::default()
            },
        };
        let record = span.bytes(&self.data);
        #[cfg(feature = "world3d")]
        let made = if self.opts.rigid3d {
            self.world_validator(record, span.offset, opts)
        } else {
            Validator::new(record, span.offset, opts).map_err(fail)
        };
        #[cfg(not(feature = "world3d"))]
        let made = Validator::new(record, span.offset, opts).map_err(fail);
        let mut v = made?;
        if v.session().canvas2d.is_some_and(|grant| grant.version > 3) {
            return Err("canvas2d-grant: this consumer does not take the canvas2d grant".into());
        }
        if self.opts.parameters_only {
            v = v.parameters_only();
        }
        v.set_no_prune(self.opts.no_prune);
        Ok(v)
    }

    /// A program's translation depends on the `canvas2d` grant (canvas texture maps): a link
    /// begun for a session with the other one is dropped, and the new session asks again.
    pub(crate) fn translate_for(&mut self, version: u8) {
        // Both earlier grants translate the same canvas maps.
        let canvas2d = if version == 1 { 2 } else { version };
        if std::mem::replace(&mut self.linking_canvas2d, canvas2d) != canvas2d {
            self.linking.clear();
            self.lit_links.clear();
        }
    }

    fn start_inner(&mut self) -> Result<(), String> {
        let v = self.session_validator()?;
        self.translate_for(v.session().canvas2d.as_ref().map_or(0, |g| g.version));
        let s = v.session();
        if self.opts.client_tweens && !s.client_tweens {
            return Err("meta-schema: missing client_tweens grant".into());
        }
        if !self.opts.client_tweens && s.client_tweens {
            return Err("meta-schema: unrequested client_tweens grant".into());
        }
        if self.opts.loading_previews != s.loading_previews {
            return Err("meta-schema: loading_previews grant differs from request".into());
        }
        if self.live && self.opts.client_flipbooks != s.client_flipbooks {
            return Err("meta-schema: client_flipbooks grant differs from request".into());
        }
        self.echo.begin_session(&s.stream.stream_id, s.input_echo);
        let vp = &s.viewport;
        let size = vp.presentation_size.unwrap_or(vp.logical_size);
        let pres = [size[0].max(1) as u32, size[1].max(1) as u32];
        // An explicit alternate window computes its own canvas_items stretch.
        // The normal presentation shares its transform with movement and picking.
        let window = self.window.unwrap_or(pres);
        let canvas_items = vp.stretch.mode == "canvas_items" && !self.opts.ignore_presentation;
        let (global, oversampling) = if !canvas_items {
            (geom::IDENTITY, 1.0)
        } else if window == pres {
            let o = canvas_items_stretch(&vp.stretch, vp.logical_size, window).1;
            (geom::presentation_xform(s), o)
        } else {
            canvas_items_stretch(&vp.stretch, vp.logical_size, window)
        };
        let mut typed = Vec::new();
        // receiver.gd checks only a session that declares its presentation (/6 and later).
        let declares = vp.presentation_size.is_some();
        if declares && window != pres {
            typed.push("presentation-mismatch");
        }
        // Compared as float32, the wire's own precision (receiver.gd).
        if declares
            && vp
                .font_oversampling
            .is_some_and(|declared| declared as f32 != oversampling as f32)
        {
            typed.push("oversampling-mismatch");
        }
        self.presentation = Presentation {
            window,
            target: window,
            oversampling,
            stretch_applied: canvas_items,
            declares,
            typed,
        };
        let presentation = Viewport {
            width: window[0],
            height: window[1],
            clear: s.clear_color,
            global_xform: global,
            cull_mask: vp.canvas_cull_mask as u32,
            format: if self.opts.format_rgba8 {
                Format::Rgba8
            } else {
                Format::Rgb10A2
            },
        };
        self.presentation_overrides = (Vec::new(), Vec::new());
        self.transaction_pending = false;
        self.flipbook_picture = false;
        self.needed_flipbook_count = 0;
        // Read the device limit before sizing even the first session's canvas.
        let new_executor = self.executor.is_none();
        if new_executor {
            self.executor = Some(if self.live {
                CanvasItemsExecutor::begin(self.canvas.clone(), self.opts.exec)?
            } else {
                CanvasItemsExecutor::new(self.canvas.clone(), self.opts.exec)?
            });
            self.draw_loss = Some(LossWatch::new(self.canvas.as_ref()));
        }
        let limit = self.executor.as_ref().unwrap().max_texture_side();
        let viewport = self.session_backing(presentation, limit);
        // A retained executor keeps the current bitmap visible until it presents the new root.
        if new_executor {
            if self.canvas.width() != viewport.width {
                self.canvas.set_width(viewport.width);
            }
            if self.canvas.height() != viewport.height {
                self.canvas.set_height(viewport.height);
            }
        }
        let mut applier = Applier::new(viewport);
        applier.policy = self.opts.policy;
        applier.loading_placeholder = self.opts.loading_placeholder;
        applier.set_deferred_cover(true);
        applier.sabotage = self.opts.apply;
        applier.cover_walk = !self.opts.no_cover_walk;
        applier.set_cover_tiles(!self.opts.no_cover_tiles);
        applier.set_group_sink(!self.opts.no_group_sink);
        applier.viewports_enabled = !self.opts.no_viewports;
        applier.max_texture_side = limit;
        applier.ov_sabotage = self.opts.ov;
        applier.log_removed(self.log_removed);
        // Checked when it was set; an applier cannot refuse it.
        let _ = applier.set_hit_filters(&self.hit_filters.0, &self.hit_filters.1);
        applier.set_pick_order(self.pick_order);
        // J1: a link begun under the previous session's applier registers with this one.
        for (_, hash, _) in &self.linking {
            applier.mark_linking(*hash);
        }
        for (_, hash, _) in self.held.iter() {
            applier.mark_linking(*hash);
        }
        // PM3: GLES3 stores multimesh colours and custom data as half floats.
        applier.half_instances = s.engine.rendering_method == "gl_compatibility";
        // gpu_formats from this context's extensions,
        // minus the mask; the selection uses the stated list unless `ignore-format-mask`.
        let detected = self
            .executor
            .as_ref()
            .map(|e| e.gpu_families())
            .unwrap_or_default();
        let list = |fams: &[&str]| {
            if fams.is_empty() {
                "none".to_string()
            } else {
                fams.join(",")
            }
        };
        let stated: Vec<&str> = detected
            .iter()
            .copied()
            .filter(|f| !self.opts.gpu_format_mask.iter().any(|m| m == f))
            .filter(|f| !(self.astc_stopped && *f == "astc"))
            .collect();
        // The default lists astc for a context that uploads it, with its texture limit.
        // G8kb: with the transcoder worker it also lists uastc (D3: after block, before
        // decoded); without it GSW never states an encoding it cannot transcode (Q3).
        let max_side = self.opts.max_texture_side.or_else(|| {
            let side = self.executor.as_ref().map(CanvasItemsExecutor::max_texture_side);
            side.filter(|&side| side > 0).map(i64::from)
        });
        let encodings = self.opts.texture_encodings.clone().unwrap_or_else(|| {
            let astc = match max_side {
                _ if !stated.contains(&"astc") => String::new(),
                Some(side) => format!("astc,astcmax{side},"),
                None => "astc,".into(),
            };
            let uastc = if self.opts.transcoder { "uastc," } else { "" };
            format!("block,{astc}{uastc}decoded")
        });
        let selection = if self.opts.ignore_format_mask {
            list(&detected)
        } else {
            list(&stated)
        };
        applier.delivery =
            render_stream_core::delivery::DeliveryPrefs::parse(&encodings, &selection)?;
        // The context can have come back with another limit since the options were written.
        let encodings = match max_side.filter(|&side| side <= 999_999_999) {
            Some(side) if applier.delivery.has_family("astc") && encodings.split(',').any(|e| e == "astc") => {
                applier.delivery.astc_max = Some(side);
                applier.delivery.encodings_text()
            }
            _ => encodings,
        };
        // `upgrade` is the phone default: a context
        // with neither BC family holds `decoded` at 4 B/px until a uastc variant appears, and
        // upgrading to its ASTC/ETC2 transcode trades one refetch for a quarter of the GPU memory.
        // Desktop contexts keep (a block variant, or the decoded copy, is already resident).
        let phone_class = !stated.iter().any(|f| *f == "bptc" || *f == "s3tc");
        applier.delivery.upgrade = self.opts.variant_policy.unwrap_or(phone_class);
        // G8kwh: WebGL's BC alignment rule. A BC `block` variant of a texture whose level 0 is not
        // 4-aligned is never chosen; GSW's transcoder applies the rule to its own target (G8kb's
        // webglFamilies), so such a texture's uastc variant stays.
        applier.delivery.bc_aligned_only = true;
        applier.delivery.transcoder_aligns = true;
        applier.delivery.astc_session = s.resources.astc_delivery();
        applier.delivery.max_texture_side = max_side;
        applier.stream_version = wire::LATEST;
        if let Some(old) = self.previous_applier.take() {
            let lost = self.draw_loss.as_ref().is_some_and(LossWatch::lost)
                || self
                    .executor
                    .as_ref()
                    .is_some_and(|x| x.context().is_context_lost());
            if lost {
                self.retired_textures.extend(old.into_session_texture_ids());
            } else {
                applier.inherit_session_residency(old);
            }
        }
        // `canvas2d`: textures keep their lower levels under the grant alone.
        let lower_levels = s.canvas2d.is_some();
        self.payloads.set_lower_levels(lower_levels);
        self.stage.lower_levels = lower_levels;
        if !lower_levels {
            applier.drop_inherited_levels();
        }
        applier.set_canvas2d(s.canvas2d.as_ref());
        // A fresh applier will upload from the payload store during the first apply.
        if let Some(watch) = &self.draw_loss {
            let _restored = watch.take_restored();
            #[cfg(feature = "world3d")]
            if let Some(x) = self.executor.as_mut().filter(|_| _restored) {
                self.world3d.restored(x);
            }
        }
        applier.list.texture_ops.splice(
            0..0,
            std::mem::take(&mut self.retired_textures)
                .into_iter()
                .map(|id| TextureOp::Free { id }),
        );
        self.delivery = DeliveryReport {
            texture_encodings: encodings,
            gpu_formats: list(&stated),
            gpu_formats_detected: list(&detected),
            gpu_format_mask: self.opts.gpu_format_mask.join(","),
            variant_policy: if applier.delivery.upgrade { "upgrade" } else { "keep" },
            variant_policy_default: self.opts.variant_policy.is_none(),
        };
        self.astc_checked = false;
        self.query.gen += 1;
        // render-stream/16: a fresh applier holds no surface pass; the old ones' GL objects go.
        if let Some(x) = self.executor.as_mut() {
            x.free_all_surfaces();
        }
        if let Some(o) = self.oracle.as_mut() { o.executor.free_all_surfaces(); }
        self.applier = Some(applier);
        self.viewport = Some(viewport);
        self.stats.stream = self.stream_index;
        self.validator = Some(v);
        self.pick_snapshot = PickSnapshotCache::default();
        self.accepted.push(0);
        self.stats.accepted_records = 1;
        self.sync_motion();
        Ok(())
    }

    /// Hands `motion_on` to the validator (with the presentation viewport's params) and to the
    /// dynamic mesh store; a fresh connection starts with no facts. Motion is measured in
    /// presentation pixels so the frame cap's idle thresholds do not depend on the backing scale.
    pub(crate) fn sync_motion(&mut self) {
        let params = match (self.motion_on, self.presentation_viewport.or(self.viewport)) {
            (true, Some(vp)) => Some(render_stream_core::motion::MotionParams {
                global: vp.global_xform,
                size: [vp.width as f32, vp.height as f32],
            }),
            _ => None,
        };
        if let Some(v) = self.validator.as_mut() {
            v.set_motion(params);
        }
        self.payloads.dynamic.measure = params.is_some();
        self.payloads.multimeshes.measure = params.is_some();
        self.motion = MotionFacts::default();
    }

    /// Step 2: decode, validate and resolve record `index`. Returns `ACCEPT_*`, or -1 (`error`).
    pub fn accept(&mut self, index: usize) -> i32 {
        let Some(span) = self.spans.get(index).copied() else {
            self.error = format!("no record {index}");
            return -1;
        };
        self.accept_bytes(
            false,
            span.offset,
            span.offset + span.byte_length,
            span.offset,
            index,
        )
    }

    /// Decode, validate and resolve one record held in `rx` (`live`) or `data` at `[a, b)`;
    /// `offset` is its place in the stream (messages only), `index` its record index.
    fn accept_bytes(&mut self, live: bool, a: usize, b: usize, offset: usize, index: usize) -> i32 {
        let Some(v) = self.validator.as_mut() else {
            self.error = "accept before start".into();
            return -1;
        };
        let bytes = if live {
            &self.rx[a..b]
        } else {
            &self.data[a..b]
        };
        let item_meta_changed = v.item_meta_pending().is_some();
        let item_meta_pending = v.item_meta_pending().map(|record| {
            (!record.full).then(|| record.items.iter().map(|(id, _)| *id).collect::<Vec<_>>())
        });
        let accepted = match v.accept(bytes, offset) {
            Ok(a) => a,
            Err(e) => {
                self.error = fail(e);
                return -1;
            }
        };
        if let Some(a) = self.applier.as_mut() {
            a.accept_loading_previews(v, accepted);
            if let (Some(rows), Accepted::Transaction) = (&item_meta_pending, accepted) {
                match rows {
                    Some(ids) => a.update_opaque_shader_rows(v.item_meta(), ids),
                    None => a.update_opaque_shader_items(v.item_meta()),
                }
            }
        }
        if let Some(Some(d)) = v.record_digests().last() {
            self.last_digest = d.0;
        }
        match accepted {
            Accepted::InputEchoReady { .. } => {
                if let Some(r) = v.input_echo_ready() {
                    self.echo.on_ready(r);
                }
            }
            Accepted::Transaction => {
                if let Some(r) = v.input_echo() {
                    self.echo.on_transaction(r);
                }
            }
            _ => {}
        }
        self.accepted.push(index);
        self.stats.accepted_records = self.accepted.len() as u32;
        match accepted {
            Accepted::Resource { hash } => {
                // Inline delivery: the validator verified the payload against its hash. W11c's
                // `evict-carried` sabotage drops it on arrival (it is still in C).
                if let Some(bytes) = v.inline_payload(&hash).filter(|_| !self.opts.evict_carried) {
                    if let Err(e) = self.payloads.provide(bytes, &hash, wire::LATEST, false) {
                        self.error = fail(e);
                        return -1;
                    }
                    self.note_quantized(&hash);
                }
                ACCEPT_RESOURCE
            }
            Accepted::End => ACCEPT_END,
            Accepted::ItemMeta => ACCEPT_ITEM_META,
            Accepted::Tween => ACCEPT_TWEEN,
            Accepted::Flipbook => ACCEPT_FLIPBOOK,
            Accepted::InputEchoReady { .. } | Accepted::InputEcho => ACCEPT_INPUT_ECHO,
            Accepted::ResourceHint { .. } => ACCEPT_RESOURCE_HINT,
            Accepted::ResourceUnhint { .. } => ACCEPT_RESOURCE_UNHINT,
            Accepted::LoadingPreview { .. } => ACCEPT_LOADING_PREVIEW,
            Accepted::Transaction => {
                if let Some(background) = self.static_background.as_mut() {
                    if background.enabled {
                        if item_meta_changed { background.observe(v.item_meta()); }
                        background.roots.retain(|id| v.state().items.contains_key(id));
                    }
                }
                // Observe intermediate identity breaks even when this picture is folded away.
                if let Some(m) = self.movement.as_mut() {
                    let ids = match &item_meta_pending {
                        Some(rows) => rows.as_deref(),
                        None => Some(&[][..]),
                    };
                    m.observe(v.state(), v.delta(), v.item_meta(), ids, v.session());
                }
                self.transaction_pending = true;
                if self.opts.client_tweens {
                    if let Some(r) = v.tween_record() {
                        self.tween_records.push(r.clone());
                    }
                    self.tween_picture = true;
                }
                self.last_tx_record = self.accepted.len() - 1;
                let st = v.state();
                self.stats.seq = st.seq as u32;
                self.stats.frame = st.frame as u32;
                self.stats.encoding = u32::from(st.encoding.as_str() != "full");
                let Some(a) = self.applier.as_mut() else {
                    self.error = "accept before start".into();
                    return -1;
                };
                // W11c: the transaction's dynamic bodies replace their surfaces' geometry in
                // place (by mesh id, no store entry and no hash), while the record is in hand.
                // W13c: at /13 the validator's block ranges index the reconstructed /12
                // record (`record_view`), not the predicted one it was given.
                let rec = v.record_view(bytes);
                let t = prof::start();
                let ingested = if self.opts.stale_dynamic_rx {
                    // Sabotage: a body whose surface already holds one of the same shape is
                    // ignored (the surface keeps drawing its first pose).
                    let held = &self.payloads.dynamic;
                    let keep: Vec<_> = v
                        .dynamic_bodies()
                        .iter()
                        .filter(|b| {
                            let old = held
                                .get(b.mesh)
                                .and_then(|m| m.surfaces.get(b.surface as usize))
                                .and_then(|g| g.as_ref());
                            let new = st
                                .meshes
                                .get(&b.mesh)
                                .and_then(|m| m.surfaces.get(b.surface as usize));
                            !matches!((old, new), (Some(g), Some(n))
                                if g.layout.vertex_count as i64 == n.vertex_count
                                    && g.layout.index_count as i64 == n.index_count
                                    && g.layout.format == n.format)
                        })
                        .copied()
                        .collect();
                    self.payloads.dynamic.ingest(st, &keep, rec)
                } else {
                    self.payloads.dynamic.ingest(st, v.dynamic_bodies(), rec)
                };
                // PM6b: the transaction's emits. gl_compatibility's particles_emit is a no-op
                //, so GSW's simulation consumes
                // them as one: counted, not simulated.
                let emits = v.particle_emits().len() as u64;
                if self.opts.ignore_particle_emits {
                    self.payloads.particles.emits_dropped += emits;
                } else {
                    self.payloads.particles.emits_total += emits;
                }
                // PM3: the transaction's multimesh buffers, by multimesh id, likewise. The
                // motion measure reads this transaction's buffers only.
                self.payloads.multimeshes.recycle_moved();
                if !self.payloads.multimeshes.is_empty() || !v.multimesh_buffers().is_empty() {
                    self.payloads
                        .multimeshes
                        .ingest(st, v.multimesh_buffers(), rec);
                }
                prof::add(prof::PAYLOAD_DECODE, t);
                if let Err(e) = ingested {
                    self.error = fail(e);
                    return -1;
                }
                // W11c: hashes that left C ∪ names(S_n) leave the store now, unless the
                // displayed state still draws from them (then after the apply).
                if !self.opts.ignore_released {
                    self.retention.note(v);
                    let shown = &*a;
                    let held = &self.held;
                    self.retention
                        .sweep(v, &mut self.payloads, || {
                            let mut referenced = shown.referenced_payload_hashes();
                            held.protect_payloads(&mut referenced);
                            referenced
                        });
                }
                // A deferred payload the newest state names no longer is waited for by nothing:
                // it leaves the set (a client's failed or obsolete download never holds it).
                if a.deferred_len() > 0 {
                    a.prune_deferred(|h| v.names_contains(h));
                }
                if self.motion_on {
                    // The undo log's facts, plus what the receiver measures of what it just took
                    // in (dynamic bodies, multimesh buffers, static geometry swapped in place).
                    // No facts (measuring started at this very commit) count as a full change:
                    // never idle by default.
                    let mut m = v.motion().copied().unwrap_or(render_stream_core::motion::TxMotion {
                        changes: render_stream_core::motion::Change::FULL,
                        ..Default::default()
                    });
                    if let Some(p) = v.motion_params() {
                        render_stream_core::motion::ingested(&mut m, p, v, &self.payloads);
                    }
                    self.motion = MotionFacts {
                        seq: st.seq as u32,
                        changes: m.changes,
                        max_px: m.max_px,
                        color_step: m.color_step,
                        anim_px: m.anim_px,
                        anim_color: m.anim_color,
                    };
                }
                a.prepare(st, v.delta());
                if v.session().client_flipbooks {
                    a.prepare_flipbooks(st, v.flipbook_begins());
                    self.flipbook_picture = true;
                }
                self.compute_needed()
            }
        }
    }

    /// The accepted transaction's needed set (after `Applier::prepare`): `ACCEPT_TRANSACTION`
    /// when nothing is missing, else `ACCEPT_NEEDS_PAYLOADS` with `needed_*` filled.
    pub(crate) fn compute_needed(&mut self) -> i32 {
        let code = self.compute_table_needs();
        #[cfg(feature = "world3d")]
        let code = self.add_world_needs(code);
        code
    }

    fn compute_table_needs(&mut self) -> i32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            self.error = "accept before start".into();
            return -1;
        };
        let t = prof::start();
        let st = v.state();
        a.sync_particle_requests(&mut self.payloads);
        a.needed(st, v.delta(), &self.payloads, &mut self.needed);
        // A carried image may have arrived before its first particle sampler.
        // Re-expand the validator's verified bytes locally. Carried hashes
        // cannot be requested over the network.
        if !self.payloads.particles.requested.is_empty() && !self.opts.evict_carried {
            let mut i = 0;
            while i < self.needed.len() {
                let hash = self.needed[i];
                if self.payloads.particles.requested.contains(&hash) {
                    if let Some(bytes) = v.inline_payload(&hash) {
                        if let Err(e) = self.payloads.provide(bytes, &hash, wire::LATEST, false) {
                            self.error = fail(e);
                            return -1;
                        }
                        self.needed.remove(i);
                        continue;
                    }
                }
                i += 1;
            }
        }
        let maps: HashSet<Hash> = if self.payloads.opacity_maps_enabled() && !self.needed.is_empty() {
            st.textures.values().flat_map(|t| t.variants.iter()
                .filter_map(|v| v.opacity.map(|(h, _)| h))).collect()
        } else { HashSet::new() };
        if !maps.is_empty() {
            // An optional map dropped while disabled can remain carried and cannot be fetched.
            self.needed.retain(|h| !maps.contains(h) || v.check_fetch(h).is_ok());
        }
        if v.session().client_flipbooks {
            let required = self.needed.len();
            a.append_flipbook_payloads(st, &self.payloads, &mut self.needed);
            self.needed_flipbook_count = self.needed.len() - required;
        }
        self.provide_cursor = 0;
        self.stats.needed = self.needed.len() as u32;
        if self.needed.is_empty() {
            if !maps.is_empty() {
                self.needed_bytes.clear();
                self.needed_kinds.clear();
            }
            prof::add(prof::NEEDED, t);
            return ACCEPT_TRANSACTION;
        }
        self.needed_bytes.clear();
        self.needed_kinds.clear();
        let mesh: HashSet<Hash> = st
            .meshes
            .values()
            .flat_map(|m| m.surfaces.iter().filter_map(|s| s.hash))
            .collect();
        let shader: HashSet<Hash> = st.shaders.values().filter_map(|s| s.hash).collect();
        let ktx2 = uastc_hashes(st);
        for h in &self.needed {
            self.needed_bytes.extend_from_slice(&h.0);
            self.needed_kinds.push(if maps.contains(h) {
                4
            } else if shader.contains(h) {
                2
            } else if mesh.contains(h) {
                1
            } else if ktx2.contains(h) {
                3
            } else {
                0
            });
        }
        prof::add(prof::NEEDED, t);
        ACCEPT_NEEDS_PAYLOADS
    }

    // ------------------------------------------------------------------------ G7l: live mode

    /// Live step 1 (Q14c): room for one WebSocket message of `len` bytes, which the caller copies
    /// in once through a view of the returned pointer (taken after this call: it may grow memory).
    pub fn rx(&mut self, len: usize) -> *mut u8 {
        if self.rx.len() < len {
            self.rx.resize(len, 0);
        }
        self.rx.as_mut_ptr()
    }

    /// REC1: the receive buffer's current pointer, without resizing (after `decode_rx` grew it,
    /// `rx()`'s earlier pointer is stale).
    pub fn rx_ptr(&self) -> *const u8 {
        self.rx.as_ptr()
    }

    /// A connection's first message, `len` bytes in `rx`: the stream magic followed by
    /// exactly the session record. Starts the session as `start` does.
    /// 0, or -1 (`error`: `live-version`, `bad-magic`, `truncated`, `live-framing`, or a session error).
    pub fn live_session(&mut self, len: usize, version: f64) -> i32 {
        self.live = true;
        if version != f64::from(wire::LATEST) || !self.opts.live_configured {
            self.error = format!(
                "live-version: render-stream/{version} (requires live_protocol: 24)"
            );
            return -1;
        }
        let msg = &self.rx[..len];
        if !msg.starts_with(&wire::MAGIC) {
            self.error = format!(
                "bad-magic: expected {}, got {}",
                wire::hex(&wire::MAGIC),
                wire::hex(&msg[..len.min(wire::MAGIC_LEN)])
            );
            return -1;
        }
        let spans = match wire::split_records(msg, wire::LATEST) {
            Ok(s) => s,
            Err(e) => {
                self.error = fail(e);
                return -1;
            }
        };
        if spans.len() != 1 {
            self.error = format!(
                "live-framing: the first message holds {} records, expected exactly the session",
                spans.len()
            );
            return -1;
        }
        self.data = msg.to_vec();
        self.spans = spans;
        self.framed_stream = true;
        self.rx_offset = len;
        self.start()
    }

    /// Every later message, `len` bytes in `rx`: exactly one record, accepted as `accept` does
    /// (resource, transaction or end). Returns `ACCEPT_*`, or -1 (`error`; `live-framing` when the
    /// message is not exactly one record, after the record itself was accepted, as natively).
    pub fn live_accept(&mut self, len: usize) -> i32 {
        let offset = self.rx_offset;
        if len < 4 {
            self.error = format!(
                "truncated: record_len prefix at offset {offset} runs past the end of the input"
            );
            return -1;
        }
        let byte_length = 4 + wire::le_u32(&self.rx, 0) as usize;
        if byte_length > len {
            self.error = format!(
                "truncated: record at offset {offset} declares {byte_length} bytes but only {len} remain"
            );
            return -1;
        }
        #[cfg(feature = "world3d")]
        if self.opts.rigid3d {
            if let Err(e) = self.check_world_message(byte_length, offset) {
                self.error = e;
                return -1;
            }
        }
        // A lost transaction can name a preview hash absent from the last accepted state.
        // Previews are advisory, so discard them until the recovery full restores the names.
        if self.validator.as_ref().is_some_and(|v| {
                v.session().loading_previews.is_some() && (v.skipping() || self.predict_await_full)
            })
            && self.rx.get(8..byte_length).is_some_and(|m| m.starts_with(b"{\"type\":\"loading_preview\""))
        {
            if byte_length != len {
                self.error = format!(
                    "live-framing: a message of {len} bytes holds a {byte_length}-byte record; every message after the first is exactly one record"
                );
                return -1;
            }
            self.rx_offset += len;
            return ACCEPT_HELD;
        }
        // W13c: while a `predict-check` resync awaits its full transaction, patches are dropped.
        if self.predict_await_full {
            match peek_transaction(&self.rx[..byte_length]) {
                Some((_, false)) => {
                    self.predict_dropped += 1;
                    // TAG1: an item_meta record before this patch described it.
                    if let Some(v) = self.validator.as_mut() {
                        v.discard_item_meta_pending();
                    }
                    return ACCEPT_HELD;
                }
                Some((_, true)) => self.predict_await_full = false,
                None => {}
            }
        }
        let index = self.accepted.len();
        let code = self.accept_bytes(true, 0, byte_length, offset, index);
        if code < 0 {
            // W13c (render-stream.md "Limits and validation"): a /13 transaction whose
            // reconstructed blocks miss `predict_check` (W13r: or whose zero runs fail) applied
            // nothing; the caller resyncs it with reason `coding`, and the patches before the
            // full are dropped here.
            let err = self.error.split(':').next().unwrap_or("");
            if render_stream_core::predict::is_coding_error(err) {
                self.predict_await_full = true;
                self.predict_failures += 1;
            }
            return code;
        }
        #[cfg(feature = "world3d")]
        if self.opts.rigid3d && matches!(code, ACCEPT_TRANSACTION | ACCEPT_NEEDS_PAYLOADS) {
            self.world_accepted();
        }
        self.rx_offset += len;
        if byte_length != len {
            self.error = format!(
                "live-framing: a message of {len} bytes holds a {byte_length}-byte record; every message after the first is exactly one record"
            );
            return -1;
        }
        code
    }

    /// Input echo: one JSON operation on this connection's matcher (rs-core
    /// `input_echo::call`). Times are the caller's monotonic microseconds.
    pub fn input_echo(&mut self, op: &str) -> String {
        render_stream_core::input_echo::call(&mut self.echo, op.as_bytes())
    }

    /// The last accepted transaction's host capture time, when the session grants tweens.
    pub fn transaction_time_us(&self) -> Option<f64> {
        self.validator
            .as_ref()
            .and_then(Validator::tween_time)
            .map(|time| time as f64)
    }

    /// The last accepted record's SHA-256 (live mode digests inline): 32 bytes, zeros under
    /// `"digest":"none"`.
    pub fn last_digest_ptr(&self) -> *const u8 {
        self.last_digest.as_ptr()
    }

    /// GTS (rs-core `Validator::transport_skip`): the
    /// live coding skipped transactions (a `coding` resync, W11t), so the next one is the full
    /// transaction the resync forces, at a later seq than the last accepted + 1. The validator
    /// then accepts the seq jump and prunes C to names(S) after that full.
    pub fn transport_skip(&mut self) {
        // The next full may be delayed. Restore the host's retained pose and
        // order now, before the extension requests a redraw of this picture.
        if let Some(m) = self.movement.as_mut() {
            m.invalidate();
            if let Some(a) = self.applier.as_mut() {
                let ratio = self.presentation_viewport.map_or([1., 1.], |p| backing_ratio(a.viewport(), &p));
                if let Err(error) = static_background::install_movement(self.static_background.as_ref(), self.validator.as_ref(), m, a, ratio) {
                    self.error = error;
                }
                self.refresh_overrides();
            }
        }
        // A resync ends old playback before accepting its new full and announcements.
        self.tween_records.clear();
        self.tween_picture = false;
        self.flipbook_picture = false;
        if let Some(a) = self.applier.as_mut() {
            a.reset_tweens_for_resync();
            a.reset_flipbooks_for_resync();
        }
        if let Some(v) = self.validator.as_mut() {
            v.transport_skip();
        }
    }

    /// A resync (`RS_RECEIVER_RESYNC`) skipped transactions the applier never saw, and the
    /// applier is delta-driven, so the full transaction that ends it is applied by a fresh
    /// applier that walks the whole resolved state, as the native receiver's reconcile does.
    /// Payloads stay (content-addressed). Returns `ACCEPT_TRANSACTION` or `ACCEPT_NEEDS_PAYLOADS`.
    pub fn live_rebuild(&mut self) -> i32 {
        self.transaction_pending = true;
        let (Some(v), Some(viewport)) = (self.validator.as_ref(), self.viewport) else {
            self.error = "live_rebuild before start".into();
            return -1;
        };
        let mut applier = Applier::new(viewport);
        applier.policy = self.opts.policy;
        applier.loading_placeholder = self.opts.loading_placeholder;
        applier.set_deferred_cover(true);
        applier.sabotage = self.opts.apply;
        applier.cover_walk = !self.opts.no_cover_walk;
        applier.set_cover_tiles(!self.opts.no_cover_tiles);
        applier.set_group_sink(!self.opts.no_group_sink);
        applier.viewports_enabled = !self.opts.no_viewports;
        set_max_texture_side(&mut applier, self.executor.as_ref());
        applier.half_instances = v.session().engine.rendering_method == "gl_compatibility";
        // `canvas2d`: the session's grant states how its mipmap filters sample.
        applier.set_canvas2d(v.session().canvas2d.as_ref());
        // GRH: the executor still holds the GPU textures; the fresh applier reconciles against
        // them instead of uploading all of them again. The old applier's other state goes first.
        if let Some(mut old) = self.applier.take() {
            // The override table, removed-id log and frozen display survive supersession.
            applier.inherit_overrides(&mut old);
            applier.inherit_lit_programs(&mut old);
            applier.inherit_loading_previews(&mut old, v);
            // Supersession folds accepted records in call order and preserves the timeline.
            // transport_skip already reset playback and frozen poses for a coding resync.
            applier.tweens = std::mem::take(&mut old.tweens);
            applier.inherit_flipbooks(&mut old);
            if !self.opts.rebuild_reupload {
                applier.inherit_residency(old);
            } else {
                // Re-uploading residency must still flush the old queue: the executor keeps
                // its textures, including ones a pending Free or Size has yet to update.
                applier.inherit_pending_texture_ops(&mut old);
            }
        }
        // The session keeps the smallest limit it found; a larger one starts with the next.
        let known = applier.delivery.max_texture_side;
        applier.delivery.max_texture_side = known.into_iter().chain(self.opts.max_texture_side).min();
        // J1: a link still settling registers with this applier when it does.
        for (_, hash, _) in &self.linking {
            applier.mark_linking(*hash);
        }
        for (_, hash, _) in self.held.iter() {
            applier.mark_linking(*hash);
        }
        applier.update_opaque_shader_items(v.item_meta());
        applier.prepare(v.state(), v.delta());
        if v.session().client_flipbooks {
            applier.prepare_flipbooks(v.state(), v.flipbook_begins());
        }
        self.query.gen += 1;
        // render-stream/16: a fresh applier holds no surface pass; the old ones' GL objects go.
        if let Some(x) = self.executor.as_mut() {
            x.free_all_surfaces();
        }
        self.applier = Some(applier);
        self.compute_needed()
    }

    /// RS_RECEIVER_RECONNECT's dispose evidence (off the frame path), in the native receiver's
    /// RID terms with the applier's retained objects as the RIDs (items, non-root canvases,
    /// resident textures, meshes, shaders and materials): `{"created":..,"freed_by_apply":..,
    /// "owned":..}` over this connection, `created` and `freed_by_apply` summed from its applied
    /// transactions' counters and `owned` counted from the applier's own tables.
    pub fn dispose_json(&self) -> String {
        let (mut created, mut freed) = (0u64, 0u64);
        for e in self
            .evidence
            .iter()
            .filter(|e| e.stream == self.stream_index)
        {
            let (c, f) = tx_dispose_counts(e);
            created += c;
            freed += f;
        }
        if self.summary_dispose.0 == self.stream_index {
            created += self.summary_dispose.1;
            freed += self.summary_dispose.2;
        }
        let owned = self
            .applier
            .as_ref()
            .map(|a| a.retained())
            .unwrap_or_default();
        format!(
            "{{\"created\":{created},\"freed_by_apply\":{freed},\"owned\":{},\"items\":{},\"canvases\":{},\"textures\":{},\"meshes\":{},\"shaders\":{},\"materials\":{}}}",
            owned.iter().sum::<usize>(),
            owned[0],
            owned[1],
            owned[2],
            owned[3],
            owned[4],
            owned[5]
        )
    }

    /// Drop the connection's session while keeping the GL context and the displayed frame.
    /// With `keep_payloads`, the next session reconciles against the verified payloads and GPU
    /// textures. A cold reset retires those textures at the next draw.
    pub fn live_reset(&mut self, keep_payloads: bool) -> i32 {
        self.tween_records.clear();
        self.tween_picture = false;
        self.flipbook_picture = false;
        self.needed_flipbook_count = 0;
        self.validator = None;
        if let Some(background) = self.static_background.as_mut() {
            background.roots.clear();
        }
        if let Some(m) = self.movement.as_mut() { m.invalidate(); }
        self.pick_snapshot = PickSnapshotCache::default();
        self.query.gen += 1;
        let outgoing = self.applier.take();
        if self.executor.is_some() {
            if let Some(outgoing) = outgoing {
                self.previous_applier = Some(outgoing);
            }
            if !keep_payloads {
                if let Some(old) = self.previous_applier.take() {
                    self.retired_textures.extend(old.into_session_texture_ids());
                }
            }
        }
        self.window = None;
        self.viewport = None;
        self.presentation_viewport = None;
        self.presentation_overrides = (Vec::new(), Vec::new());
        self.transaction_pending = false;
        // The new client has neither simulation buffers nor the previous descriptions.
        if keep_payloads && !self.payloads.particles.requested.is_empty() {
            self.payloads.set_particle_requests(HashSet::new(), |hash| {
                if let Some(a) = self.previous_applier.as_mut() {
                    a.uploaded_hashes.insert(hash);
                }
            });
        }
        self.payloads.particles.clear();
        self.particles_curves.clear();
        if !keep_payloads {
            self.opacity_resolve.clear();
            self.payloads.clear();
        }
        // W11c: dynamic geometry is keyed by the old session's mesh ids, and the retention queue
        // by its states: neither survives a new session (its first full carries every body).
        self.payloads.dynamic.clear();
        self.retention.clear();
        self.stage.clear();
        self.streams.clear();
        self.ktx2_verified.clear();
        self.upload_fallback.clear();
        self.needed.clear();
        self.provide_cursor = 0;
        self.accepted.clear();
        self.digested = 0;
        self.first_tx = true;
        self.prev_unsupported.clear();
        self.reported_lights.clear();
        self.pending.clear();
        self.held.clear();
        self.spans.clear();
        self.data.clear();
        self.rx_offset = 0;
        self.predict_await_full = false;
        self.stream_index += 1;
        #[cfg(feature = "world3d")]
        self.world3d.reset(keep_payloads, self.executor.as_mut());
        self.stats = Stats {
            stream: self.stream_index,
            ..Stats::default()
        };
        0
    }
}

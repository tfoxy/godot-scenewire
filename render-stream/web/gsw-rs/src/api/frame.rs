//! Frame application, drawing and particles.

use crate::*;

/// `getError` after a lost context: says nothing about the uploads, and a restore checks again.
const CONTEXT_LOST_WEBGL: u32 = 0x9242;

#[wasm_bindgen]
impl GswRs {
    /// Step 3: the accepted transaction to the packed list.
    pub fn apply(&mut self) -> i32 {
        if self.provide_cursor < self.needed.len() {
            self.error = format!(
                "apply: {} needed payload(s) not provided",
                self.needed.len() - self.provide_cursor
            );
            return -1;
        }
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            self.error = "apply before start".into();
            return -1;
        };
        if let Some(m) = self.movement.as_mut() {
            m.applied();
            let ratio = self.presentation_viewport.map_or([1., 1.], |p| backing_ratio(a.viewport(), &p));
            if let Err(error) = static_background::install_movement(self.static_background.as_ref(), Some(v), m, a, ratio) {
                self.error = error;
                return -1;
            }
        }
        if self.movement.is_none() && self.static_background.as_ref().is_some_and(|b| b.enabled) {
            let ratio = self.presentation_viewport.map_or([1., 1.], |p| backing_ratio(a.viewport(), &p));
            if let Err(error) = static_background::install_current(self.static_background.as_ref(), Some(v), None, a, &self.presentation_overrides, ratio) {
                self.error = error;
                return -1;
            }
        }
        self.payloads.prepare_opacity_maps(v.state());
        // A deferred payload that reached the store since (`defer_payload`) is drawn by this apply.
        a.absorb_deferred(v.state(), &self.payloads);
        a.pinned_shader_time = self.pinned_shader_time;
        let st = if let Some(ablation) = self.opts.ablation.as_mut() {
            render_stream_core::apply::ablation::apply_web(
                ablation, v.state(), v.delta(), &self.payloads, a,
            );
            a.stats.clone()
        } else {
            a.apply(v.state(), v.delta(), &self.payloads).clone()
        };
        if let Some(m) = self.movement.as_mut() {
            use render_stream_core::apply::overrides::PickSource;
            // Lowered bounds are item-local; Movement applies its own presentation transform.
            m.capture_bounds(v.state(), v.flipbook_begins().map(|b| b.item), |item| a.drawn_rect(item.id));
        }
        if self.opts.policy.shader_time == ShaderTime::Pinned && self.pinned_shader_time.is_none() {
            self.pinned_shader_time = v.state().shader_time.map(|time| time as f32);
        }
        self.transaction_pending = false;
        // W11c: the display moved to S_n, so what only the old display held leaves now.
        if !self.opts.ignore_released {
            let shown = &*a;
            let held = &self.held;
            self.retention
                .sweep(v, &mut self.payloads, || {
                    let mut referenced = shown.referenced_payload_hashes();
                    held.protect_payloads(&mut referenced);
                    referenced
                });
        }
        let mut dynamic_sha = None;
        let w = &mut self.w11;
        let entries = self.payloads.len() as u64;
        w.store_max_entries = w.store_max_entries.max(entries);
        w.store_max_excess = w
            .store_max_excess
            .max(entries as i64 - (v.names_len() + v.carried_len()) as i64);
        w.dynamic_undrawn += a.meshes.dynamic_undrawn;
        // PH2: `"digest":"none"` keeps body identities, not SHA-256s, so it has no
        // `dynamic-applied` evidence to give.
        if !self.opts.summary_log && !self.opts.digest_never {
            let st = v.state();
            let mut ids: Vec<Id> = st
                .meshes
                .iter()
                .filter(|(_, m)| m.is_dynamic())
                .map(|(id, _)| *id)
                .collect();
            ids.sort_unstable();
            let mut digest = Vec::new();
            for id in ids {
                let m = &st.meshes[&id];
                let held = self.payloads.dynamic.get(id);
                for (k, s) in m.surfaces.iter().enumerate() {
                    let got = held
                        .and_then(|d| d.surfaces.get(k))
                        .and_then(|g| g.as_ref())
                        .map(render_stream_core::apply::dynamic::body_sha256);
                    w.dynamic_checked += 1;
                    if got != s.body_sha256 {
                        w.dynamic_mismatched += 1;
                        w.first_mismatch_seq.get_or_insert(st.seq);
                    }
                    digest.extend_from_slice(&id.to_le_bytes());
                    digest.extend_from_slice(&(k as u32).to_le_bytes());
                    digest.extend_from_slice(&got.map_or([0u8; 32], |h| h.0));
                }
            }
            dynamic_sha = Some(wire::sha256(&digest));
        }
        // G7k (Q10 soak): live mode, a budget set, `no-evict` not sabotaging it. Evicting after
        // `apply` (not before) means this transaction's own newly-resident hashes are always in
        // `referenced_payload_hashes` and so can never be the entries evicted to make room for
        // them (G6s's native rule: never evict the needed set).
        if self.live && !self.opts.no_evict {
            if let Some(budget) = self.opts.memory_budget_bytes {
                // D29 amendment: the budget counts the store's payload bytes plus the GL textures
                // the resident textures hold; only the store's unreferenced entries can go.
                let mut referenced = a.referenced_payload_hashes();
                // Budgeted definitions still need this code after the apply's cache sweep.
                self.held.protect_payloads(&mut referenced);
                self.payloads.protect_opacity_maps(v.state(), &mut referenced);
                // The same shared predicate native uses: named/carried inline bytes cannot
                // be fetched again, even when no currently drawn command references them.
                referenced.extend(
                    self.payloads.hashes().filter(|h| v.check_fetch(h).is_err()).copied(),
                );
                let gl: std::collections::HashSet<_> = a.resident_texture_hashes().collect();
                let store_budget = budget.saturating_sub(gl.iter().filter_map(|h| self.payloads.textures.get(h))
                    .map(|px| px.level0_bytes).sum::<u64>() + a.gpu_level_bytes());
                let evicted = self.payloads.evict_unreferenced(&referenced, store_budget);
                self.totals.residency_evictions += evicted as u64;
            }
        }
        let t = prof::start();
        // applied.json evidence (no serialization here: `applied_json_parts` does it later).
        let state = v.state();
        let tx = TxEvidence {
            stream: self.stream_index,
            seq: state.seq,
            frame: state.frame,
            encoding: state.encoding.as_str(),
            record: self.last_tx_record,
            created: st.created,
            freed: st.freed,
            commands_replayed: st.commands_replayed,
            msdf_commands: st.msdf_commands,
            mesh_commands: st.mesh_commands,
            canvases_created: st.canvases_created,
            canvas_attach: st.canvas_attach,
            canvas_stacking_sets: st.canvas_stacking_sets,
            tex: std::mem::take(&mut a.account),
            mat: a.material_counts,
            meshes: std::mem::take(&mut a.meshes.uploads),
            dynamic_sha256: dynamic_sha,
        };
        if self.opts.summary_log {
            // W11c: a summary log keeps only what `dispose_json` sums.
            let (created, freed) = tx_dispose_counts(&tx);
            if self.summary_dispose.0 != self.stream_index {
                self.summary_dispose = (self.stream_index, 0, 0);
            }
            self.summary_dispose.1 += created;
            self.summary_dispose.2 += freed;
        } else {
            self.evidence.push(tx);
        }
        let mut now = HashSet::with_capacity(state.unsupported.len());
        for u in &state.unsupported {
            let key = (u.op.clone(), u.item, u.reason);
            if !self.prev_unsupported.contains(&key) && !now.contains(&key) {
                self.unsupported_out.push(UnsupportedOut {
                    seq: state.seq,
                    item: u.item,
                    name: u.op.clone(),
                    reason: u.reason,
                    shader: None,
                    detail: None,
                });
            }
            now.insert(key);
        }
        self.prev_unsupported = now;
        // G7s: shaders drawn without their code, once per (shader, hash), in the native
        // receiver's shape (`shader_set_code` / `shader-withheld`, plus `gsw-shader-transpile`).
        for r in a.shader_refusals.drain(..) {
            self.unsupported_out.push(UnsupportedOut {
                seq: state.seq,
                item: None,
                name: "shader_set_code".into(),
                reason: r.reason,
                shader: Some(r.shader),
                detail: (r.reason != "shader-withheld").then_some(r.detail),
            });
        }
        for &slot in a.bindings_changed.iter().filter(|_| !self.opts.summary_log) {
            self.param_log.push(ParamLogEntry {
                seq: state.seq,
                slot,
                key: a.binding_key(slot),
                binding: a.list.bindings[slot as usize].clone(),
            });
        }
        // Receiver-typed refusals: a shortcut that fired for the first time this transaction.
        for (k, n) in &a.shortcut_totals {
            if *n == 0 {
                continue;
            }
            if let Some(reason) = typed_reason(k) {
                if self.typed_seen.insert(reason) {
                    self.unsupported_out.push(UnsupportedOut {
                        seq: state.seq,
                        item: None,
                        name: (*k).into(),
                        reason,
                        shader: None,
                        detail: None,
                    });
                }
            }
        }
        self.first_tx = false;
        self.totals.transactions += 1;
        self.totals.structural += u64::from(st.structural);
        self.totals.relowered += u64::from(st.relowered);
        self.totals.relowered_in_place += u64::from(st.relowered_in_place);
        self.stats.structural = u32::from(st.structural);
        self.stats.why = st.why;
        self.stats.back_buffer_items = st.back_buffer_items;
        self.stats.relowered = st.relowered;
        self.stats.rows_written = st.rows_written;
        self.stats.lowered_draws = st.lowered_draws;
        self.stats.assembly_skips = st.assembly_skips;
        self.stats.emitted_draws = st.emitted_draws;
        self.stats.vertices = st.vertex_count;
        self.stats.indices = st.index_count;
        self.stats.draws = st.emitted_draws;
        self.stats.set_expected(a);
        prof::add(prof::ADAPTER, t);
        let refused = a.take_refused_bodies();
        self.note_refused_bodies(refused);
        #[cfg(feature = "world3d")]
        self.apply_world();
        0
    }

    /// Install browser timer query hooks around the primary executor.
    pub fn lat_gpu_hooks(&mut self, start: js_sys::Function, end: js_sys::Function) {
        self.lat_gpu = Some((start, end));
    }

    /// Last draw's CPU phases in milliseconds and actual issue count.
    pub fn lat_take(&self) -> Vec<f64> {
        vec![
            prof::get(prof::COVER) / 1000.0,
            self.lat_exec[0],
            self.lat_exec[1],
            self.lat_exec[2],
            self.lat_exec[3],
        ]
    }

    /// Step 4: texture ops, dirty uploads, draws, blit. 1 when upload refusal changed the
    /// fetches the shell should make (`take_upload_fallback`), 0 otherwise, -1 on an error. With
    /// the `rigid3d` option, -2 (`DRAW_LOST`) when the context was lost: nothing was shown, and the
    /// first draw after its restore sends everything again.
    pub fn draw(&mut self) -> i32 {
        if self.lat_gpu.is_some() {
            self.draw_inner::<true>()
        } else {
            self.draw_inner::<false>()
        }
    }

    /// After draw returned 1, take the refused and missing replacement hashes.
    pub fn take_upload_fallback(&mut self) -> String {
        std::mem::take(&mut self.upload_fallback)
    }

    fn draw_inner<const LAT: bool>(&mut self) -> i32 {
        if LAT {
            self.lat_exec = [0.0; 4];
        }
        let (Some(a), Some(x)) = (self.applier.as_mut(), self.executor.as_mut()) else {
            self.error = "draw before start".into();
            return -1;
        };
        let cover_t = if LAT { prof::start() } else { None };
        a.settle_cover();
        if LAT {
            prof::add(prof::COVER, cover_t);
        }
        self.stats.set_expected(a);
        self.stats.emitted_draws = a.stats.emitted_draws;
        self.stats.draws = a.stats.emitted_draws;
        let t = prof::start();
        if self.opts.no_execute || self.ff_no_execute {
            self.deferred_frees.collect(a);
            consume_without_execute(a);
            self.last_exec = ExecStats::default();
            self.last_upload_bytes = (0, 0);
            self.stats.expected_calls = 0;
            self.stats.executed_calls = 0;
            prof::add(prof::EXECUTE, t);
            return 0;
        }
        let deferred_surface_frees: Vec<u32> = self.deferred_frees.surfaces.iter().copied().collect();
        // `canvas2d`: only a draw that executes takes the queued lower levels.
        settle_levels(a, &self.payloads, self.validator.as_ref(), &mut self.upload_fallback);
        let mut expected = expected_calls(a);
        if LAT {
            if let Some((begin, _)) = &self.lat_gpu {
                let _ = begin.call0(&JsValue::NULL);
            }
        }
        // Observe a restored context before even a fully dirty frame can submit its old
        // targets. Preparation may also have consumed the executor's restore event.
        let context = x.context_state();
        let watched_restore = self.draw_loss.as_ref().is_some_and(|watch| {
            watch.lost() && context != ContextState::Lost && watch.take_restored()
        });
        let restore_before_draw = watched_restore || context == ContextState::Restored;
        self.last_upload_bytes = (0, 0);
        let first_result = (!restore_before_draw).then(|| {
            self.last_upload_bytes = a.list.queued_texture_bytes();
            let result =
                execute_lists::<LAT>(x, a, self.opts.transparent_clear, &deferred_surface_frees, #[cfg(feature = "world3d")] &mut self.world3d);
            if LAT {
                self.lat_exec = x.lat_take();
            }
            result
        });
        // Restored GL objects need the entire list and every resident texture. Requeue them
        // before executing when the loss was observed, or retry if execution discovered it.
        let mut result = match first_result {
            Some(result)
                if !matches!(result, Err(ExecError::NeedsFullUpload))
                    && !matches!(&result, Ok(es) if es.restored == 1)
                    && x.context_state() != ContextState::Restored =>
            {
                self.last_restore_draw = false;
                result
            }
            _ => {
                let limit = x.max_texture_side();
                self.restore_executor(limit);
                let a = self.applier.as_mut().unwrap();
                let x = self.executor.as_mut().unwrap();
                #[cfg(feature = "world3d")]
                self.world3d.restored(x);
                let cover_t = if LAT { prof::start() } else { None };
                a.settle_cover();
                if LAT {
                    prof::add(prof::COVER, cover_t);
                }
                self.stats.set_expected(a);
                self.stats.emitted_draws = a.stats.emitted_draws;
                self.stats.draws = a.stats.emitted_draws;
                // The new context holds no levels: queue them with this execute, and count them.
                settle_levels(a, &self.payloads, self.validator.as_ref(), &mut self.upload_fallback);
                let (arena, shared) = a.list.queued_texture_bytes();
                self.last_upload_bytes.0 += arena;
                self.last_upload_bytes.1 += shared;
                self.totals.restores += 1;
                self.last_restore_draw = true;
                self.astc_checked = false;
                expected = expected_calls(a);
                let result =
                    execute_lists::<LAT>(x, a, self.opts.transparent_clear, &deferred_surface_frees, #[cfg(feature = "world3d")] &mut self.world3d);
                if LAT {
                    for (total, part) in self.lat_exec.iter_mut().zip(x.lat_take()) {
                        *total += part;
                    }
                }
                result
            }
        };
        let a = self.applier.as_mut().unwrap();
        let x = self.executor.as_mut().unwrap();
        let mut fallback = None;
        let mut refused_bodies = None;
        if let (Err(ExecError::OversizedCompressedTexture { max_side }), Some(v)) =
            (&result, self.validator.as_ref())
        {
            // GL validated the whole frame before issuing any uploads. Retry the retained list
            // after removing the rejected uploads and re-lowering their draws and dependents.
            let (refused, mut replacements) =
                a.refuse_oversized_uploads(v.state(), *max_side);
            let known = self.opts.max_texture_side.unwrap_or(i64::MAX);
            self.opts.max_texture_side = Some(known.min(i64::from(*max_side)));
            replacements.retain(|hash| !self.payloads.has_pixels(hash));
            fallback = Some((refused, replacements));
            a.revisit(v.state(), &self.payloads);
            refused_bodies = a.take_refused_bodies();
            a.settle_cover();
            self.stats.set_expected(a);
            self.stats.emitted_draws = a.stats.emitted_draws;
            self.stats.draws = a.stats.emitted_draws;
            settle_levels(a, &self.payloads, self.validator.as_ref(), &mut self.upload_fallback);
            self.last_upload_bytes = a.list.queued_texture_bytes();
            expected = expected_calls(a);
            result = execute_lists::<LAT>(x, a, self.opts.transparent_clear, &deferred_surface_frees, #[cfg(feature = "world3d")] &mut self.world3d);
            if LAT {
                for (total, part) in self.lat_exec.iter_mut().zip(x.lat_take()) {
                    *total += part;
                }
            }
        }
        if LAT {
            if let Some((_, end)) = &self.lat_gpu {
                let _ = end.call0(&JsValue::NULL);
            }
            let [prep, issue, blit, _] = self.lat_exec;
            for (phase, ms) in [
                (prof::EXEC_PREP, prep),
                (prof::EXEC_ISSUE, issue),
                (prof::EXEC_BLIT, blit),
            ] {
                prof::sub(phase, -ms * 1000.0);
            }
        }
        match result {
            Ok(es) => {
                if let Some(o) = self.oracle.as_mut() {
                    if let Err(e) = execute_lists::<false>(&mut o.executor, a, self.opts.transparent_clear, &deferred_surface_frees, #[cfg(feature = "world3d")] &mut Default::default())
                        .and_then(|_| o.observe(x, &es, self.stats.frame, self.stats.seq, a.viewport().width, a.viewport().height)) {
                        self.opacity_resolve.clear();
                        self.error = format!("damage oracle: {e:?}");
                        return -1;
                    }
                }
                if let Some(state) = self.validator.as_ref().map(Validator::state)
                    .filter(|s| !s.lights.is_empty())
                {
                    let mut report = |surface| {
                        for &(record, texture) in x.omitted_lights(surface) {
                            if let Some(id) = a.light_id(surface, record) {
                                report_omission(
                                    &mut self.reported_lights, &mut self.unsupported_out,
                                    state.seq, id, texture, surface,
                                );
                            }
                        }
                    };
                    report(a.list.target.surface);
                    if let Some(surfaces) = &a.surfaces {
                        for (list, _) in surfaces.passes() {
                            report(list.target.surface);
                        }
                    }
                }
                finish_successful_draw(
                    a,
                    self.opts.group_pass_inventory.then_some(&mut self.last_group_passes),
                );
                queue_uploaded(
                    &mut self.opacity_resolve,
                    &mut self.payloads,
                    a,
                    self.validator.as_ref().map(Validator::state),
                    self.release_uploaded,
                );
                self.deferred_frees.clear();
                #[cfg(feature = "world3d")]
                self.world3d.drawn();
                self.last_exec = es;
                self.last_exec_items = (self.query.gen, a.items_epoch());
                self.stats.damage_mode = es.damage_mode;
                self.stats.damage_us = es.damage_us;
                self.stats.damage_permille = es.damage_permille;
                self.stats.damage_regions = es.damage_regions;
                self.stats.damage_reason = es.damage_reason;
                self.stats.screen_copies = es.screen_copies;
                self.stats.surface_passes = es.surface_passes;
                self.stats.damage_trigger_kind = es.damage_trigger_kind;
                self.stats.damage_trigger_id = es.damage_trigger_id;
                self.stats.damage_trigger_detail = es.damage_trigger_detail;
                self.stats.executed_calls = es.draw_calls;
                self.stats.merged_draws = es.draws_merged;
                self.stats.texture_uploads = es.texture_uploads;
                self.stats.texture_upload_bytes = es.texture_upload_bytes;
                self.stats.item_bytes = es.item_bytes;
                self.stats.vertex_bytes = es.vertex_bytes;
                self.stats.index_bytes = es.index_bytes;
                self.stats.slot_calls = es.slot_calls;
                self.stats.slot_bytes = es.slot_bytes;
                self.stats.slot_fallbacks = es.slot_fallbacks;
                self.stats.use_programs = es.use_programs;
                // The independent K=1 expectation predates the executor's COPY boundaries.
                // Slot accounting below already includes those splits in draws_merged.
                expected += es.copy_splits;
                if es.slot_calls != 0 { expected = es.draws - es.draws_skipped - es.draws_merged; }
                self.totals.draw_calls += u64::from(es.draw_calls);
                self.totals.texture_uploads += u64::from(es.texture_uploads);
                // draw-count-parity: planned calls = lowered draws - typed skips - merges, over
                // the lists this execution ran (the root's and its surface passes'), counted
                // before they are consumed. Skip frames plan no calls and retain the prior picture.
                self.stats.expected_calls = expected;
                if es.parity_violation(expected) {
                    self.stats.parity_violations += 1;
                    self.totals.parity_violations += 1;
                }
                prof::add(prof::EXECUTE, t);
                self.release_step(OPACITY_RESOLVE_SLICE_PX as u32);
                // An apply since the last draw may have refused a body before its upload.
                let mut code = i32::from(!self.upload_fallback.is_empty());
                if let Some((refused, replacements)) = fallback.filter(|(r, _)| !r.is_empty()) {
                    code = self.set_upload_fallback(refused, replacements);
                }
                if refused_bodies.is_some() {
                    self.note_refused_bodies(refused_bodies);
                    code = 1;
                }
                if es.astc_uploads > 0 && !self.astc_checked {
                    self.astc_checked = true;
                    let error = self.executor.as_ref().map_or(0, |x| x.gl_error());
                    if error != 0 && error != CONTEXT_LOST_WEBGL {
                        // Drawn at most once from the rejected uploads: the shell's revisit drops
                        // them, and the replacements draw as they arrive.
                        code |= self.stop_astc();
                    }
                }
                code
            }
            Err(e) => {
                self.opacity_resolve.clear();
                self.error = format!("execute: {e:?}");
                #[cfg(feature = "world3d")]
                if self.opts.rigid3d && e == ExecError::Lost {
                    return DRAW_LOST;
                }
                -1
            }
        }
    }

    /// The emitters this receiver simulates and what changed since the last call: metadata JSON
    /// with curve offsets into `particles_curves_ptr`, or empty when nothing did. Call after
    /// transactions are accepted and before `apply`, and copy the curves before other wasm calls.
    pub fn particles_sync(&mut self) -> String {
        self.particles_curves.clear();
        let Some(v) = self.validator.as_ref() else {
            return String::new();
        };
        let st = v.state();
        self.payloads.particles.retain(st);
        if st.particles.is_empty() && !self.payloads.particles.has_described_program() {
            return String::new();
        }
        // PFB: a RendererRD host's process shader read its colour uniforms linearized.
        let linear = !self.opts.gl_particle_colors
            && render_stream_core::apply::particles::host_linearizes_particle_colors(
                &v.session().engine.rendering_method,
            );
        render_stream_core::apply::particles::describe_with_curves(
            st,
            &mut self.payloads,
            linear,
            self.opts.shared_process_key,
            &mut self.particles_curves,
        )
    }

    /// Curve arena from the most recent `particles_sync`, addressed in f32 units by its JSON.
    /// Copy into durable JS arrays before any other wasm call can grow memory or replace it.
    pub fn particles_curves_ptr(&self) -> *const f32 {
        self.particles_curves.as_ptr()
    }

    /// PM6b: the host's shader time for the newest accepted state (the process material reads
    /// `TIME`, so a /12 stream with an emitter carries it), or NaN without one.
    pub fn shader_time(&self) -> f64 {
        self.validator
            .as_ref()
            .and_then(|v| v.state().shader_time)
            .unwrap_or(f64::NAN)
    }

    /// PM6b: emitter `id`'s simulated instances (16 floats each), for the next `apply`.
    pub fn particles_set(&mut self, id: u32, data: &[f32]) {
        self.payloads.particles.set(id, data);
    }

    /// The scratch buffer for `floats` instance floats (grown, never shrunk): the glue packs one
    /// emitter into a view on it, then calls `particles_set_scratch`. The pointer is valid until
    /// the next call that may grow wasm memory.
    pub fn particles_scratch(&mut self, floats: usize) -> *mut f32 {
        if self.particles_scratch.len() < floats {
            self.particles_scratch.resize(floats, 0.0);
        }
        self.particles_scratch.as_mut_ptr()
    }

    /// `particles_set` with the first `floats` floats of the scratch buffer.
    pub fn particles_set_scratch(&mut self, id: u32, floats: usize) {
        let n = floats.min(self.particles_scratch.len());
        self.payloads.particles.set(id, &self.particles_scratch[..n]);
    }
}

// One light can have several records per viewport and appear in multiple passes.
fn report_omission(
    seen: &mut HashSet<Id>,
    out: &mut Vec<UnsupportedOut>,
    seq: i64,
    id: Id,
    texture: Id,
    surface: u32,
) {
    if seen.insert(id) {
        out.push(UnsupportedOut {
            seq,
            item: None,
            name: "canvas_light_set_texture".into(),
            reason: "canvas-light-omitted",
            shader: None,
            detail: Some(format!("light {id}, texture {texture}, surface {surface}").into()),
        });
    }
}

#[cfg(test)]
#[test]
#[wasm_bindgen]
pub fn omissions_once_per_light_across_passes() {
    let mut seen = HashSet::new();
    let mut reports = Vec::new();
    report_omission(&mut seen, &mut reports, 1, 7, 3, 0);
    report_omission(&mut seen, &mut reports, 2, 7, 3, 8);
    report_omission(&mut seen, &mut reports, 2, 9, 3, 8);
    assert_eq!(reports.len(), 2);
    assert_eq!(reports[0].detail.as_deref(), Some("light 7, texture 3, surface 0"));
    assert_eq!(reports[1].detail.as_deref(), Some("light 9, texture 3, surface 8"));
}

#[wasm_bindgen]
impl GswRs {
    pub fn particles_begin(&mut self, id: u32, definition: &str) -> String {
        let Some(x) = self.executor.as_mut() else {
            return "particle executor unavailable".into();
        };
        if let Err(log) = x.begin_particle_program(id, definition) {
            return log;
        }
        if let Some(o) = self.oracle.as_mut() {
            if let Err(log) = o.executor.begin_particle_program(id, definition) {
                return log;
            }
        }
        String::new()
    }

    pub fn particles_status(&self, id: u32) -> String {
        let Some(x) = self.executor.as_ref() else {
            return String::new();
        };
        let status = x.particle_status(id);
        if status == "ready" {
            if let Some(o) = self.oracle.as_ref() {
                return o.executor.particle_status(id);
            }
        }
        status
    }

    pub fn particles_free_program(&mut self, id: u32) {
        if let Some(x) = self.executor.as_mut() {
            x.free_particle_program(id);
        }
        if let Some(o) = self.oracle.as_mut() {
            o.executor.free_particle_program(id);
        }
    }

    pub fn particles_free_state(&mut self, id: u32) {
        self.payloads.particles.gpu(id, false, 0);
        if let Some(x) = self.executor.as_mut() {
            x.free_particle_state(id);
        }
        if let Some(o) = self.oracle.as_mut() {
            o.executor.free_particle_state(id);
        }
    }

    pub fn particles_pending(&self) -> bool {
        self.executor
            .as_ref()
            .is_some_and(|x| x.particle_queue_pending())
    }

    pub fn particles_retain_texture(&mut self, id: u32, binding: u32, texture: u32) {
        let Some(a) = self.applier.as_ref() else {
            return;
        };
        if let Some(x) = self.executor.as_mut() {
            x.retain_particle_texture(id, binding, texture, &a.list);
        }
        if let Some(o) = self.oracle.as_mut() {
            o.executor
                .retain_particle_texture(id, binding, texture, &a.list);
        }
    }

    pub fn particles_release_texture(&mut self, id: u32, binding: u32) {
        if let Some(x) = self.executor.as_mut() {
            x.release_particle_texture(id, binding);
        }
        if let Some(o) = self.oracle.as_mut() {
            o.executor.release_particle_texture(id, binding);
        }
    }

    pub fn particles_queue(
        &mut self,
        id: u32,
        steps: u32,
        visible: bool,
        batch: &str,
    ) -> Result<(), JsValue> {
        let Some(x) = self.executor.as_mut() else {
            return Ok(());
        };
        x.queue_particles(batch)
            .map_err(|log| JsValue::from_str(&log))?;
        if let Some(o) = self.oracle.as_mut() {
            o.executor
                .queue_particles(batch)
                .map_err(|log| JsValue::from_str(&log))?;
        }
        self.payloads.particles.gpu(id, visible, steps);
        Ok(())
    }

    /// A nearest upload is RGBA32F. Reuse it where both executors can
    /// filter it. Otherwise request the pixels again without retiring the
    /// nearest texture until its filterable replacement has been uploaded.
    pub fn particles_request_linear(&mut self, hash: &str) -> bool {
        let Some(key) = Hash::from_hex(hash) else {
            return false;
        };
        if self.executor.as_ref().is_some_and(|x| x.particle_float_linear())
            && self.oracle.as_ref().is_none_or(|o| o.executor.particle_float_linear())
        {
            return self.payloads.particles.precise.contains(&key);
        }
        self.payloads.particles.precise.remove(&key);
        false
    }

    pub fn particles_texture(&mut self, id: u32, hash: &str, linear: bool) -> bool {
        let (Some(v), Some(a), Some(x)) = (&self.validator, &mut self.applier, &mut self.executor)
        else {
            return false;
        };
        if hash.is_empty() {
            return a.particle_texture_ready(v.state(), id, &self.payloads);
        }
        let Some(key) = Hash::from_hex(hash) else {
            return false;
        };
        let Some(px) = self.payloads.textures.get(&key) else {
            return false;
        };
        let Some(floats) = px.floats.as_ref() else {
            return false;
        };
        if x.particle_texture(hash, px.width, px.height, floats, linear)
            .is_err()
        {
            return false;
        }
        if let Some(o) = self.oracle.as_mut() {
            if o.executor
                .particle_texture(hash, px.width, px.height, floats, linear)
                .is_err()
            {
                return false;
            }
        }
        a.particle_texture_uploaded(&mut self.payloads, key);
        true
    }

    pub fn particles_free_texture(&mut self, hash: &str) {
        if let Some(key) = Hash::from_hex(hash) {
            self.payloads.particles.precise.remove(&key);
        }
        if let Some(x) = self.executor.as_mut() {
            x.free_particle_texture(hash);
        }
        if let Some(o) = self.oracle.as_mut() {
            o.executor.free_particle_texture(hash);
        }
    }
}

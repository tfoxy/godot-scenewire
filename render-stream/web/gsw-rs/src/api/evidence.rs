//! Frame statistics and evidence.

use crate::*;

#[wasm_bindgen]
impl GswRs {
    pub fn stats_ptr(&self) -> *const Stats {
        &self.stats
    }

    /// Stats block size in bytes. Clients must bound their view before reading newer fields.
    pub fn stats_len(&self) -> u32 {
        std::mem::size_of::<Stats>() as u32
    }

    /// Measure each accepted transaction's motion (`motion_ptr`), or stop. Off by default: it
    /// costs O(changed) per transaction plus a read of every replaced dynamic body's positions.
    /// Kept across connections.
    pub fn set_motion(&mut self, on: bool) {
        self.motion_on = on;
        self.sync_motion();
    }

    /// The `MotionFacts` block: the last accepted transaction's facts while `set_motion(true)`.
    pub fn motion_ptr(&self) -> *const MotionFacts {
        &self.motion
    }

    /// The `MotionFacts` block's size in bytes: 24 with the animation measures (`anim_px`,
    /// `anim_color`). A core without this method has the first 16 only.
    pub fn motion_len(&self) -> u32 {
        std::mem::size_of::<MotionFacts>() as u32
    }

    /// D31: digest every accepted record that has none yet (the deferred policy; with inline there
    /// is nothing to do). Returns how many were digested. Sabotage `digest-skip` leaves the newest
    /// one undigested, which `record-digest-complete` must catch.
    pub fn digest(&mut self) -> u32 {
        let Some(v) = self.validator.as_mut() else {
            return 0;
        };
        if self.opts.digest_never {
            // PH2: `"digest":"none"` reads no digest, so none is owed.
            return 0;
        }
        let mut n = 0;
        let len = v.record_digests().len();
        let stop = if self.opts.digest_skip {
            len.saturating_sub(1)
        } else {
            len
        };
        for k in self.digested.min(stop)..stop {
            if v.record_digests()[k].is_none() {
                let index = self.accepted[k];
                let span = self.spans[index];
                let hash = if self.prefix_memo_on && self.ff_no_execute {
                    self.prefix_memo.digest(index, span.bytes(&self.data))
                } else {
                    wire::record_sha256(span.bytes(&self.data))
                };
                v.set_record_digest(k, hash);
                n += 1;
            }
        }
        self.digested = self.digested.max(stop);
        self.stats.digests_pending =
            v.record_digests().iter().filter(|d| d.is_none()).count() as u32;
        n
    }

    /// The last frame's fence: 1 complete, 0 pending, -1 none outstanding.
    pub fn poll_fence(&mut self) -> i32 {
        match self.executor.as_mut().map(|x| x.poll_fence()) {
            Some(FenceState::Complete { .. }) => 1,
            Some(FenceState::Pending { .. }) => 0,
            _ => -1,
        }
    }

    pub fn target_width(&self) -> u32 {
        self.applier
            .as_ref()
            .map(|a| a.viewport().width)
            .unwrap_or(0)
    }

    pub fn target_height(&self) -> u32 {
        self.applier
            .as_ref()
            .map(|a| a.viewport().height)
            .unwrap_or(0)
    }

    /// The shot: the target read back (RGBA/UNSIGNED_BYTE, rows top-down); a pointer to
    /// `4·w·h` bytes, or null.
    pub fn shot(&mut self) -> *const u8 {
        let (w, h) = (self.target_width() as usize, self.target_height() as usize);
        self.shot_buf.resize(4 * w * h, 0);
        match self
            .executor
            .as_mut()
            .map(|x| x.read_target(&mut self.shot_buf))
        {
            Some(Ok(())) => self.shot_buf.as_ptr(),
            Some(Err(e)) => {
                self.error = format!("shot: {e:?}");
                std::ptr::null()
            }
            None => std::ptr::null(),
        }
    }

    pub fn error(&self) -> String {
        self.error.clone()
    }

    /// The session record's meta, as the wire carries it (the shell reads the viewport, stream and
    /// resources blocks from it once, at start).
    /// `{texture_encodings, gpu_formats,
    /// gpu_formats_detected, gpu_format_mask}` as this receiver states them (after `start`).
    pub fn delivery_json(&self) -> String {
        let d = &self.delivery;
        format!(
            "{{\"texture_encodings\":{},\"gpu_formats\":{},\"gpu_formats_detected\":{},\"gpu_format_mask\":{},\"variant_policy\":{},\"variant_policy_default\":{},\"bc_aligned_only\":true,\"transcoder_aligns\":true}}",
            json_str(&d.texture_encodings),
            json_str(&d.gpu_formats),
            json_str(&d.gpu_formats_detected),
            json_str(&d.gpu_format_mask),
            json_str(d.variant_policy),
            d.variant_policy_default
        )
    }

    pub fn session_meta(&self) -> String {
        let Some(span) = self.spans.first() else {
            return String::new();
        };
        wire::frame(span.bytes(&self.data), span.offset)
            .map(|f| String::from_utf8_lossy(f.meta).into_owned())
            .unwrap_or_default()
    }

    /// The current resolved state as the native receiver dumps it (`state/seq-<n>.json`, Godot's
    /// float spelling): evidence, called only for the seqs `RS_RECEIVER_STATE_SEQS` names.
    pub fn state_dump(&self) -> String {
        let Some(v) = self.validator.as_ref() else {
            return String::new();
        };
        let mut out = Vec::with_capacity(8192);
        canon::write_state_godot(&mut out, v.state());
        out.push(b'\n');
        String::from_utf8(out).unwrap_or_default()
    }

    /// The canonical resolved state (`self-test-rs-core.ts`'s form) of the current transaction.
    pub fn state_canonical(&self) -> String {
        self.validator
            .as_ref()
            .map(|v| canon::transaction_json(v.state()))
            .unwrap_or_default()
    }

    /// Start a report window without discarding cached classification or projection.
    pub fn reset_ablation_totals(&mut self) {
        if let Some(a) = self.opts.ablation.as_mut() {
            a.clear_totals();
        }
    }

    pub fn ablation_json(&self) -> String {
        self.opts.ablation.as_ref().map_or_else(|| "[]".into(), |a| a.json())
    }

    /// applied.json's receiver-side parts (off the frame path, after `digest()`): every applied
    /// transaction (`seq`, `frame`, `encoding`, `record_sha256`, `created`, `freed`, the command
    /// counts and the texture accounting of `resources`), `uploads[]` and `unsupported[]`, in the
    /// native receiver's shapes. The shell adds its own fields (fetches, timings, frames).
    pub fn applied_json_parts(&self) -> String {
        let digests = self.validator.as_ref().map(|v| v.record_digests());
        let mut out = String::from("{\"transactions\":[");
        for (i, e) in self.evidence.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let sha = digests
                .and_then(|d| d.get(e.record).copied().flatten())
                .map(|h| format!("\"{}\"", h.to_hex()))
                .unwrap_or_else(|| "null".into());
            out.push_str(&format!(
                "{{\"stream\":{},\"seq\":{},\"frame\":{},\"encoding\":\"{}\",\"record_sha256\":{},\"created\":{},\"freed\":{},\"commands_replayed\":{},\"msdf_commands\":{},\"mesh_commands\":{},\"resources\":{{\"created\":{},\"updated\":{},\"replaced\":{},\"freed\":{},\"upload_bytes\":{},\"canvases_created\":{},\"canvas_attach\":{},\"canvas_stacking_sets\":{},\"shaders_created\":{},\"shader_code_sets\":{},\"materials_created\":{},\"param_sets\":{},\"instance_param_sets\":{},\"meshes_created\":{},\"meshes_rebuilt\":{},\"surface_updates\":{},\"mesh_upload_bytes\":{}}}}}",
                e.stream,
                e.seq,
                e.frame,
                e.encoding,
                sha,
                e.created,
                e.freed,
                e.commands_replayed,
                e.msdf_commands,
                e.mesh_commands,
                e.tex.created,
                e.tex.updated,
                e.tex.replaced,
                e.tex.freed,
                e.tex.upload_bytes,
                e.canvases_created,
                e.canvas_attach,
                e.canvas_stacking_sets,
                e.mat.shaders_created,
                e.mat.shader_code_sets,
                e.mat.materials_created,
                e.mat.param_sets,
                e.mat.instance_param_sets,
                e.meshes.iter().filter(|m| m.op == "create").count(),
                e.meshes.iter().filter(|m| m.op == "rebuild").count(),
                e.meshes.iter().filter(|m| m.op == "update").count(),
                e.meshes.iter().map(|m| m.bytes).sum::<u64>()
            ));
            if let Some(d) = e.dynamic_sha256 {
                // W11c: /11 only (None below), so /8-/10 parts are unchanged.
                out.pop();
                out.push_str(&format!(",\"dynamic_sha256\":\"{}\"}}", d.to_hex()));
            }
        }
        out.push_str("],\"uploads\":[");
        let mut first = true;
        for e in &self.evidence {
            for u in &e.tex.uploads {
                if !first {
                    out.push(',');
                }
                first = false;
                // G8kp: `encoding` (D3's choice) only from /9, so older reports are unchanged.
                out.push_str(&format!(
                    "{{\"id\":{},\"hash\":{},\"op\":\"{}\",\"data_bytes\":{},\"stream\":{},\"seq\":{}{}}}",
                    u.id,
                    u.hash
                        .map(|h| format!("\"{}\"", h.to_hex()))
                        .unwrap_or_else(|| "null".into()),
                    u.op,
                    u.data_bytes,
                    e.stream,
                    e.seq,
                    u.encoding
                        .map(|enc| format!(",\"encoding\":\"{enc}\""))
                        .unwrap_or_default()
                ));
            }
        }
        out.push_str("],\"mesh_uploads\":[");
        let mut first = true;
        for e in &self.evidence {
            for m in &e.meshes {
                if !first {
                    out.push(',');
                }
                first = false;
                let surfaces: Vec<String> = m.surfaces.iter().map(|k| k.to_string()).collect();
                let buffers: Vec<String> = m.buffers.iter().map(|b| format!("\"{b}\"")).collect();
                out.push_str(&format!(
                    "{{\"id\":{},\"op\":\"{}\",\"surfaces\":[{}],\"buffers\":[{}],\"bytes\":{},\"stream\":{},\"seq\":{}}}",
                    m.id,
                    m.op,
                    surfaces.join(","),
                    buffers.join(","),
                    m.bytes,
                    e.stream,
                    e.seq
                ));
            }
        }
        out.push_str("],\"unsupported\":[");
        for (i, u) in self.unsupported_out.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            out.push_str(&format!(
                "{{\"seq\":{},\"item\":{},\"name\":{},\"reason\":{}",
                u.seq,
                u.item
                    .map(|i| i.to_string())
                    .unwrap_or_else(|| "null".into()),
                json_str(&u.name),
                json_str(u.reason)
            ));
            if let Some(s) = u.shader {
                out.push_str(&format!(",\"shader\":{s}"));
            }
            if let Some(d) = &u.detail {
                out.push_str(&format!(",\"detail\":{}", json_str(d)));
            }
            out.push('}');
        }
        // G8g: the receiver-side caveat of a quantized float texture (no wire change), with the float formats it was taken for.
        let q: Vec<String> = self.quantized_float.iter().map(|f| format!("\"{f}\"")).collect();
        out.push(']');
        // PM6b: applied.json `w11.particles`, the native receiver's keys where GSW has them (the
        // shell adds what its simulation counts: emitters made, restarts, seed sets).
        if let Some(a) = self.applier.as_ref() {
            let p = &self.payloads.particles;
            let total = |k: &str| a.shortcut_totals.get(k).copied().unwrap_or(0);
            let undrawn = total("particles-undrawn");
            let skipped = total("particles-unavailable-skipped");
            if p.sets_total + a.particles_commands + undrawn + skipped + p.emits_total + p.emits_dropped > 0 {
                out.push_str(&format!(
                    ",\"w11_particles\":{{\"particles_commands\":{},\"skipped_particles_commands\":{},\"particles_commands_undrawn\":{},\"emits\":{},\"emits_dropped\":{},\"buffer_sets\":{},\"buffers_held\":{},\"buffers_dropped\":{}}}",
                    a.particles_commands,
                    skipped,
                    undrawn,
                    p.emits_total,
                    p.emits_dropped,
                    p.sets_total,
                    p.created_total,
                    p.freed_total
                ));
            }
        }
        // PM3: applied.json `w11.multimesh`, the native receiver's keys where GSW has them.
        if let Some(a) = self.applier.as_ref() {
            let m = &self.payloads.multimeshes;
            let total = |k: &str| a.shortcut_totals.get(k).copied().unwrap_or(0);
            let undrawn = total("multimesh-undrawn");
            let skipped = total("multimesh-unavailable-skipped");
            if m.buffers_total + a.multimesh_commands + undrawn + skipped > 0 {
                out.push_str(&format!(
                    ",\"w11_multimesh\":{{\"multimeshes_created\":{},\"multimeshes_freed\":{},\"buffer_sets\":{},\"buffer_bytes\":{},\"multimesh_commands\":{},\"skipped_multimesh_commands\":{},\"undrawn\":{},\"instances_written\":{}}}",
                    m.created_total,
                    m.freed_total,
                    m.buffers_total,
                    m.bytes_total,
                    a.multimesh_commands,
                    skipped,
                    undrawn,
                    a.instances_written
                ));
            }
        }
        out.push_str(&format!(",\"float_quantized\":[{}]", q.join(",")));
        out.push_str(if q.is_empty() {
            ",\"caveats\":[]}"
        } else {
            ",\"caveats\":[\"float-texture-quantized\"]}"
        });
        out
    }

    /// `shader-param-parity` evidence (off the frame path): every item-space binding's values each
    /// time they changed, `{seq, slot, material, canvas, item, program, post_modulate, uniforms:
    /// {name: [..]}, samplers: {name: texture}}`, one JSON object per line.
    pub fn shader_params_jsonl(&self) -> String {
        let mut out = String::new();
        // The f32 GL value, written exactly (as its f64 widening).
        let num = |x: f32| {
            if x.is_finite() {
                format!("{}", f64::from(x))
            } else {
                "null".to_string()
            }
        };
        for e in &self.param_log {
            let (material, canvas, item) = match e.key {
                Some(k) => (
                    k.material.to_string(),
                    k.canvas.to_string(),
                    k.item.map(|i| i.to_string()).unwrap_or("null".into()),
                ),
                None => ("null".into(), "null".into(), "null".into()),
            };
            let uniforms: Vec<String> = e
                .binding
                .uniforms
                .iter()
                .map(|u| {
                    let values: Vec<String> = match &u.value {
                        UniformValue::Float(v) => v.iter().map(|x| num(*x)).collect(),
                        UniformValue::Int(v) => v.iter().map(|x| x.to_string()).collect(),
                    };
                    format!("{}:[{}]", json_str(&u.name), values.join(","))
                })
                .collect();
            let samplers: Vec<String> = e
                .binding
                .samplers
                .iter()
                .map(|s| format!("{}:{}", json_str(&s.name), s.texture))
                .collect();
            let pm: Vec<String> = e.binding.post_modulate.iter().map(|x| num(*x)).collect();
            out.push_str(&format!(
                "{{\"seq\":{},\"slot\":{},\"material\":{material},\"canvas\":{canvas},\"item\":{item},\"program\":{},\"post_modulate\":[{}],\"uniforms\":{{{}}},\"samplers\":{{{}}}}}\n",
                e.seq,
                e.slot,
                e.binding.program,
                pm.join(","),
                uniforms.join(","),
                samplers.join(",")
            ));
        }
        out
    }

    /// G8g: records `hash`'s payload format when it is a float one (quantized to RGBA8 on decode).
    pub(crate) fn note_quantized(&mut self, hash: &Hash) {
        if let Some(t) = self.payloads.textures.get(hash) {
            if matches!(
                t.format.as_str(),
                "RF" | "RGF" | "RGBF" | "RGBAF" | "RH" | "RGH" | "RGBH" | "RGBAH"
            ) {
                self.quantized_float.insert(t.format.clone());
            }
        }
    }

    /// The last execution's full-redraw trigger (evidence only): its kind, id and detail words, the
    /// wire item id of a reader draw's item row (null once an item was freed or the applier was
    /// replaced since that draw, because a freed row is reused by the next new item), and
    /// the planner's reader triggers (count, and the first eight with their draw index, screen-op
    /// index, binding slot and device-pixel bounds).
    fn damage_trigger_json(&self) -> String {
        use scenewire_canvas::canvas_items::damage_trigger::READER_DRAW;
        let es = &self.last_exec;
        let item = (es.damage_trigger_kind == READER_DRAW)
            .then_some(self.applier.as_ref())
            .flatten()
            .and_then(|a| {
                trigger_item(
                    self.last_exec_items,
                    (self.query.gen, a.items_epoch()),
                    es.damage_trigger_detail,
                    |row| render_stream_core::apply::lower::census_item_rows(a).get(&row).copied(),
                )
            });
        let triggers = self.executor.as_ref().map(|x| x.damage_triggers()).unwrap_or(&[]);
        let opt = |v: Option<String>| v.unwrap_or_else(|| "null".into());
        let first: Vec<String> = triggers
            .iter()
            .take(8)
            .map(|t| {
                format!(
                    "{{\"draw\":{},\"op\":{},\"program_slot\":{},\"bounds\":[{},{},{},{}]}}",
                    t.draw,
                    opt(t.op.map(|o| o.to_string())),
                    opt(t.program_slot.map(|p| p.to_string())),
                    t.bounds[0],
                    t.bounds[1],
                    t.bounds[2],
                    t.bounds[3]
                )
            })
            .collect();
        format!(
            "{{\"kind\":{},\"id\":{},\"detail\":{},\"item\":{},\"triggers\":{},\"first\":[{}]}}",
            es.damage_trigger_kind,
            es.damage_trigger_id,
            es.damage_trigger_detail,
            opt(item.map(|i| i.to_string())),
            triggers.len(),
            first.join(",")
        )
    }

    /// The run's evidence (off the frame path): totals, the typed shortcuts, the wire's unsupported
    /// set, the digests, the last frame's executor counters.
    pub fn evidence_json(&self) -> String {
        let mut out = String::from("{");
        let t = &self.totals;
        out.push_str(&format!(
            "\"transactions\":{},\"structural\":{},\"relowered\":{},\"relowered_in_place\":{},\"draw_calls\":{},\"parity_violations\":{},\"texture_uploads\":{},\"provided\":{},\"provided_bytes\":{},\"restores\":{}",
            t.transactions,
            t.structural,
            t.relowered,
            t.relowered_in_place,
            t.draw_calls,
            t.parity_violations,
            t.texture_uploads,
            t.provided,
            t.provided_bytes,
            t.restores
        ));
        out.push_str(",\"shortcuts\":{");
        if let Some(a) = &self.applier {
            let parts: Vec<String> = a
                .shortcut_totals
                .iter()
                .map(|(k, v)| format!("\"{k}\":{v}"))
                .collect();
            out.push_str(&parts.join(","));
        }
        out.push('}');
        if let Some(v) = &self.validator {
            let st = v.state();
            let unsupported: Vec<String> = st
                .unsupported
                .iter()
                .map(|u| {
                    format!(
                        "{{\"op\":\"{}\",\"item\":{},\"reason\":\"{}\"}}",
                        u.op,
                        u.item.map(|i| i.to_string()).unwrap_or("null".into()),
                        u.reason
                    )
                })
                .collect();
            out.push_str(&format!(",\"unsupported\":[{}]", unsupported.join(",")));
            let digests = v.record_digests();
            out.push_str(&format!(
                ",\"records_accepted\":{},\"records_digested\":{}",
                digests.len(),
                digests.iter().filter(|d| d.is_some()).count()
            ));
            if let Some(Some(last)) = digests.last() {
                out.push_str(&format!(",\"last_record_sha256\":\"{}\"", last.to_hex()));
            }
        }
        if self.applier.as_ref().is_some_and(|a| a.static_cache.totals().registrations != 0) {
            out.push_str(&format!(",\"static_cache\":{}", self.static_cache_json()));
        }
        if self.opts.group_pass_inventory {
            out.push_str(&format!(",\"group_passes\":[{}]", self.last_group_passes));
        }
        out.push_str(&format!(",\"last_exec\":{}", self.last_exec.to_json()));
        if self.last_exec.damage_trigger_kind != 0 {
            out.push_str(&format!(",\"damage_trigger\":{}", self.damage_trigger_json()));
        }
        if self.framed_stream {
            let w = &self.w11;
            let d = &self.payloads.dynamic;
            out.push_str(&format!(
                ",\"w11\":{{\"store_max_entries\":{},\"store_max_excess\":{},\"store_entries\":{},\"released_total\":{},\"release_pending\":{},\"dynamic_meshes\":{},\"dynamic_bytes\":{},\"dynamic_bodies_total\":{},\"dynamic_body_bytes_total\":{},\"dynamic_checked\":{},\"dynamic_mismatched\":{},\"first_mismatch_seq\":{},\"dynamic_undrawn\":{}}}",
                w.store_max_entries,
                w.store_max_excess,
                self.payloads.len(),
                self.retention.released_total,
                self.retention.pending_len(),
                d.len(),
                d.bytes(),
                d.bodies_total,
                d.body_bytes_total,
                w.dynamic_checked,
                w.dynamic_mismatched,
                w.first_mismatch_seq.map_or("null".to_string(), |s| s.to_string()),
                w.dynamic_undrawn
            ));
            // W13c: the /13 accept path's evidence.
            let units = self
                .validator
                .as_ref()
                .map(|v| {
                    let (b, a, m) = v.prediction_history().h1().counts();
                    b + a + m
                })
                .unwrap_or(0);
            out.push_str(&format!(
                ",\"w13\":{{\"predict_failures\":{},\"predict_dropped\":{},\"no_predict_reset\":{},\"history_units\":{}}}",
                self.predict_failures, self.predict_dropped, self.opts.no_predict_reset, units
            ));
        }
        out.push('}');
        out
    }
}

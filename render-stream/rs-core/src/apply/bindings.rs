//! Binding slots, shader refusals and binding refresh.
use super::*;

/// The wire texture `sampler` samples: a global sampler's from the globals table (the material
/// and the shader's defaults do not reach it), any other's from the material's parameter, else
/// the shader's default texture.
pub(super) fn sampler_texture(
    params: &ParamIndex<'_>,
    globals: &[Param],
    shader: Option<&crate::state::Shader>,
    sampler: &programs::SamplerDecl,
) -> Option<Id> {
    let name = &*sampler.name;
    if sampler.global {
        return match programs::param(globals, name).map(|p| &p.value) {
            Some(crate::state::ParamValue::Tex(id)) => Some(*id),
            _ => None,
        };
    }
    match params.get(name).map(|p| &p.value) {
        Some(crate::state::ParamValue::Tex(id)) => Some(*id),
        _ => shader.and_then(|s| {
            s.default_textures
                .iter()
                .find(|d| &*d.name == name && d.index == 0)
                .map(|d| d.tex)
        }),
    }
}

pub(super) fn sampler_binding_id(state: &ResolvedState, wire: Id) -> Id {
    match state.textures.get(&wire) {
        Some(e) if e.kind == TextureKind::Canvas => {
            e.canvas.as_ref().and_then(|c| c.diffuse).unwrap_or(0)
        }
        _ => proxy_hop(state, wire),
    }
}

impl Applier {
    /// The binding slot of `key`, allocated on first use (a walk-time call).
    pub(super) fn binding_slot(&mut self, key: BindingKey) -> u32 {
        self.walk_keys.insert(key);
        if let Some(slot) = self.binding_slots.get(&key) {
            return *slot;
        }
        let slot = self.free_slots.pop().unwrap_or_else(|| {
            self.binding_keys.push(None);
            self.binding_keys.len() as u32 - 1
        });
        self.binding_keys[slot as usize] = Some(key);
        self.binding_slots.insert(key, slot);
        slot
    }

    /// Free the slot of `key`. It is logged as changed (program 0): its values no longer draw.
    pub(super) fn release_binding(&mut self, slot: u32, key: BindingKey) {
        self.binding_slots.remove(&key);
        self.binding_keys[slot as usize] = None;
        self.list.set_binding(slot, Binding::default());
        self.free_slots.push(slot);
        self.bindings_changed.push(slot);
    }

    /// Typed refusals: the first time each named custom shader (id, hash) is drawn without its
    /// code (receiver.gd `_withheld_reported`, once per shader and hash).
    pub(super) fn note_shader_refusals(&mut self, state: &ResolvedState) {
        for sid in self.names.named_shaders(state) {
            let Some(hash) = state.shaders.get(&sid).and_then(|s| s.hash) else {
                continue;
            };
            if let Some(ProgramEntry::Refused { reason, detail }) = self.programs.get(&hash) {
                if self.refusals_reported.insert((sid, hash)) {
                    self.shader_refusals.push(ShaderRefusal {
                        shader: sid,
                        hash,
                        reason,
                        detail: detail.clone(),
                    });
                }
            }
        }
    }

    /// Every live binding's values from the current state (`Binding`'s contract): the program's
    /// uniforms from the material's parameters (its instance uniforms from the item's), its
    /// samplers from a texture parameter, else the shader's default texture, else white, and the
    /// canvas modulate unless the code is unshaded. Only slots whose values differ are dirtied.
    ///
    /// MRA: a binding's values read its program, its material, its item's instance parameters,
    /// its material's shader (default textures), its canvas (modulate, transform) and the
    /// entries and residency of the textures it samples. Every slot is recomputed on a fresh
    /// applier, when a program, shader or canvas changed, or under `stale-param`; else only a
    /// new or re-keyed slot, one whose material or item the transaction upserted or removed, and
    /// one that reads a texture the transaction upserted or removed or whose residency changed
    /// (`resized`, which `sync_textures` fills for every resident image or placeholder that
    /// appeared, went or changed kind or size).
    pub(super) fn refresh_bindings(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        resized: &[Id],
        payloads: &PayloadStore,
    ) -> bool {
        #[cfg(test)]
        {
            self.binding_refreshes += 1;
        }
        match self.loading_placeholder {
            LoadingPlaceholder::White => self.refresh_bindings_with::<0>(state, delta, resized, payloads),
            LoadingPlaceholder::None => self.refresh_bindings_with::<1>(state, delta, resized, payloads),
            LoadingPlaceholder::Preview => self.refresh_bindings_with::<2>(state, delta, resized, payloads),
        }
    }

    // Specialize the binding loop so White never allocates, reads or writes pending slots,
    // and never resolves the additional pending-image dependencies per sampler.
    fn refresh_bindings_with<const MODE: u8>(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        resized: &[Id],
        payloads: &PayloadStore,
    ) -> bool {
        let mut pending_changed = false;
        let all = self.first
            || self.always_refresh_bindings
            || std::mem::take(&mut self.programs_changed)
            || self.sabotage.stale_param
            || !delta.shaders_upserted.is_empty()
            || !delta.shaders_removed.is_empty()
            || !delta.canvases_upserted.is_empty()
            || !delta.canvases_removed.is_empty();
        let has = |list: &[Id], id: Id| list.binary_search(&id).is_ok();
        let mut textures: Vec<Id> = Vec::new();
        if !all {
            textures.extend(&delta.textures_upserted);
            textures.extend(&delta.textures_removed);
            textures.extend(resized);
            if MODE != 0 {
                // A local redraw may precede the apply that consumes restore invalidation.
                textures.extend(&self.restore_resized);
            }
            textures.sort_unstable();
            textures.dedup();
        }
        if self.binding_inputs.len() < self.binding_keys.len() {
            self.binding_inputs.resize(self.binding_keys.len(), None);
        }
        self.cover.alpha_zero.resize(self.binding_keys.len(), false);
        if MODE != 0 {
            self.binding_pending.resize(self.binding_keys.len(), false);
        }
        let mut live = 0u32;
        for slot in 0..self.binding_keys.len() as u32 {
            let Some(key) = self.binding_keys[slot as usize] else {
                self.binding_inputs[slot as usize] = None;
                self.cover.alpha_zero[slot as usize] = false;
                if MODE != 0 {
                    self.binding_pending[slot as usize] = false;
                }
                continue;
            };
            live += 1;
            let stale = all
                || self
                    .tween_material_dirty
                    .binary_search(&key.material)
                    .is_ok()
                || match &self.binding_inputs[slot as usize] {
                    None => true,
                    Some((k, texs)) => {
                        *k != key
                            || (!self.skip_binding_refresh
                                && has(&delta.materials_upserted, key.material))
                            || has(&delta.materials_removed, key.material)
                            || key.item.is_some_and(|i| {
                                has(&delta.items_upserted, i) || has(&delta.items_removed, i)
                            })
                            || texs.iter().any(|t| has(&textures, *t))
                            || (!self.changed_globals.is_empty()
                                && (matches!(
                                    self.programs.get(&key.hash),
                                    Some(ProgramEntry::Ready(info))
                                        if info.reads_global(&self.changed_globals)
                                ) || self
                                    .lit_info(slot, &key.hash)
                                    .is_some_and(|info| info.reads_global(&self.changed_globals))))
                    }
                };
            if stale {
                pending_changed |= self.fill_binding::<MODE>(slot, key, state, payloads);
            }
        }
        self.tween_material_dirty.clear();
        self.stats.bindings = live;
        self.stats.bindings_changed = self.bindings_changed.len() as u32;
        pending_changed
    }

    /// Compute one slot's values from the current state; returns whether its pending-image state
    /// changed.
    pub(super) fn fill_binding<const MODE: u8>(
        &mut self,
        slot: u32,
        key: BindingKey,
        state: &ResolvedState,
        payloads: &PayloadStore,
    ) -> bool {
        let slots = self.binding_keys.len();
        if self.binding_inputs.len() < slots {
            self.binding_inputs.resize(slots, None);
        }
        if self.cover.alpha_zero.len() < slots {
            self.cover.alpha_zero.resize(slots, false);
        }
        if MODE != 0 && self.binding_pending.len() < slots {
            self.binding_pending.resize(slots, false);
        }
        let mut pending_changed = false;
        let Some(ProgramEntry::Ready(info)) = self.programs.get(&key.hash) else {
            self.binding_inputs[slot as usize] = Some((key, Vec::new()));
            self.cover.alpha_zero[slot as usize] = false;
            if MODE != 0 {
                self.binding_pending[slot as usize] = false;
            }
            return false;
        };
        // The translator can drop globals referenced only by light(). Resolve the union
        // once per active binding. Each executor program ignores locations it lacks.
        let lit = self.lit_info(slot, &key.hash);
        let combined;
        let effective = if let Some(extra) = lit {
            combined = info.with_lit_inputs(extra);
            &combined
        } else {
            info
        };
        let (mut binding, texs, pending) =
            self.binding_of::<MODE>(state, &key, effective, payloads);
        binding.lit_program = lit.map_or(0, |info| info.program);
        if self.mips.is_some() {
            for s in &mut binding.samplers {
                s.sampler = mips::sampled_levels(
                    &self.resident,
                    &mut self.levels.wanted,
                    payloads,
                    self.max_texture_side,
                    s.texture,
                    s.sampler,
                );
            }
        }
        if MODE != 0 && self.binding_pending[slot as usize] != pending {
            self.binding_pending[slot as usize] = pending;
            pending_changed = true;
        }
        // Named sampler formats are binding facts. TEXTURE varies per draw, so the
        // evaluator leaves it unbounded; no pixel data is read for this proof.
        let formats: Vec<_> = binding
            .samplers
            .iter()
            .map(|s| {
                let format = if gsw_canvas_draw_list::default_texture_texel(s.texture).is_some() {
                    Some("RGBA8".to_string())
                } else {
                    self.resident.get(&s.texture).and_then(|r| match r.kind {
                        TextureKind::Placeholder => Some("RGBA8".to_string()),
                        TextureKind::Image => Some(r.format.clone()),
                        _ => None,
                    })
                };
                (s.name.to_string(), format)
            })
            .collect();
        self.cover.alpha_zero[slot as usize] = self.cover.alpha_ranges.prove(
            key.hash,
            payloads.shaders.get(&key.hash).map(String::as_str),
            &binding,
            &formats,
        );
        self.binding_inputs[slot as usize] = Some((key, texs));
        // The draws of this slot carry a mark for it, which only the assembly writes.
        if self.mips.is_some()
            && mips::samples_lower(&binding)
                != self.list.bindings.get(slot as usize).is_some_and(mips::samples_lower)
        {
            self.lower_changed = true;
        }
        if self.list.set_binding(slot, binding) {
            self.bindings_changed.push(slot);
        }
        pending_changed
    }

    /// Keep every value from the held pass. The translator elides only unread
    /// globals, which can become live when the light function is linked.
    pub(super) fn complete_held_binding(
        &mut self,
        slot: u32,
        key: BindingKey,
        mut info: ProgramInfo,
        inputs: &ResolvedState,
        payloads: &PayloadStore,
    ) {
        let mut binding = self.list.bindings[slot as usize].clone();
        info.uniforms.retain(|u| {
            u.global.is_some() && !binding.uniforms.iter().any(|b| &*b.name == u.bound_name())
        });
        info.samplers
            .retain(|s| s.global && !binding.samplers.iter().any(|b| &*b.name == s.bound_name()));
        info.maps = false;
        info.vertex = false;
        info.screen = None;
        let (mut extra, _, _) = self.binding_of::<0>(inputs, &key, &info, payloads);
        if self.mips.is_some() {
            for s in &mut extra.samplers {
                s.sampler = mips::sampled_levels(
                    &self.resident,
                    &mut self.levels.wanted,
                    payloads,
                    self.max_texture_side,
                    s.texture,
                    s.sampler,
                );
            }
        }
        binding.lit_program = info.program;
        binding.uniforms.extend(extra.uniforms);
        binding.samplers.extend(extra.samplers);
        self.list.set_binding(slot, binding);
    }

    /// One binding's values, and the texture ids they read (see [`Applier::refresh_bindings`]).
    fn binding_of<const MODE: u8>(
        &self,
        state: &ResolvedState,
        key: &BindingKey,
        info: &ProgramInfo,
        payloads: &PayloadStore,
    ) -> (Binding, Vec<Id>, bool) {
        let material = state.materials.get(&key.material);
        let params: &[Param] = if self.sabotage.stale_param {
            self.stale_params
                .get(&key.material)
                .map(|p| p.as_slice())
                .unwrap_or(&[])
        } else {
            material.map(|m| m.params.as_slice()).unwrap_or(&[])
        };
        let instance: &[Param] = key
            .item
            .and_then(|i| state.items.get(&i))
            .map(|it| it.instance_params.as_slice())
            .unwrap_or(&[]);
        // MRA: one lookup table per binding, not a scan of the parameters per uniform.
        let by_name = ParamIndex::new(params);
        let uniforms = info
            .uniforms
            .iter()
            .map(|d| {
                if let Some(global) = d.global {
                    return Uniform {
                        name: d.bound_name().into(),
                        value: global.value(programs::param(&self.globals, &d.name)),
                    };
                }
                let host = if d.instance {
                    programs::param(instance, &d.name)
                } else {
                    by_name.get(&d.name)
                };
                let effective = if d.instance {
                    None
                } else {
                    host.and_then(|p| self.tweens.materials.effective(key.material, p))
                };
                Uniform {
                    name: d.bound_name().into(),
                    value: programs::uniform_value(d, effective.as_ref().or(host)),
                }
            })
            .collect();
        let mut texs: Vec<Id> = Vec::new();
        let mut pending = false;
        let shader = material
            .and_then(|m| m.shader)
            .and_then(|s| state.shaders.get(&s));
        // The program's own samplers, then the draw's specular map for a program that reads it.
        let specular = self.map_inputs(state, key, info);
        texs.extend(specular.and_then(|(_, _, _, canvas)| canvas));
        let own = info.samplers.iter().map(|s| {
            let linear = s.linear.unwrap_or(true);
            let repeat = s.repeat.unwrap_or(false);
            let levels = self
                .mips
                .filter(|_| s.mipmaps)
                .map_or(0, |m| m.bits(s.anisotropic));
            let bits = (if linear { Sampler::LINEAR } else { 0 })
                | if repeat {
                    Sampler::REPEAT
                } else {
                    Sampler::CLAMP
                }
                | levels;
            let wire = sampler_texture(&by_name, &self.globals, shader, s);
            (s.bound_name().into(), wire, s.default, bits)
        });
        let map = specular.map(|(wire, bits, _, _)| {
            (maps::SPECULAR_MAP.into(), wire, WHITE_TEXTURE, bits)
        });
        let samplers: Vec<SamplerUniform> = own
            .chain(map)
            .map(|(name, wire, default, bits): (Box<str>, _, _, u32)| {
                // P3-TM: an unset sampler takes GLES3's default for its hint
                // (material_storage.cpp:928-953). A canvas texture samples its diffuse; a set
                // texture that is not resident draws white, as GLES3 draws a texture it cannot
                // resolve.
                let Some(wire) = wire else {
                    return SamplerUniform {
                        name,
                        texture: default,
                        sampler: 0,
                    };
                };
                texs.push(wire);
                if MODE != 0 {
                    let resolved = match state.textures.get(&wire) {
                        Some(t) if t.kind == TextureKind::Canvas => {
                            t.canvas.as_ref().and_then(|c| c.diffuse)
                        }
                        _ => Some(wire),
                    };
                    if let Some(id) = resolved {
                        texs.push(id);
                        if let Some(target) = state
                            .textures
                            .get(&id)
                            .filter(|t| t.kind == TextureKind::Proxy)
                            .and_then(|t| t.target)
                        {
                            texs.push(target);
                        }
                    }
                    if let Some(id) =
                        pending_image(state, wire, &self.delivery, &self.kept, payloads)
                    {
                        pending |= !self.resident.get(&id).is_some_and(|r| bindable(r.kind))
                            && !(MODE == 2 && self.page_preview_gpu(state, wire).is_some());
                        texs.push(id);
                    }
                }
                let gpu = Some(sampler_binding_id(state, wire))
                    .inspect(|g| texs.push(*g))
                    .filter(|g| self.resident.get(g).is_some_and(|r| bindable(r.kind)))
                    .unwrap_or(WHITE_TEXTURE);
                let preview = if MODE == 2 { self.page_preview_gpu(state, wire) } else { None };
                let gpu = preview.unwrap_or_else(|| {
                    if MODE == 2 {
                        let resolved = loading_previews::image_id(state, wire);
                        resolved.filter(|g| self.resident.get(g).is_some_and(|r| bindable(r.kind))).unwrap_or(gpu)
                    } else { gpu }
                });
                SamplerUniform {
                    name,
                    texture: gpu,
                    sampler: bits | if preview.is_some() { Sampler::LINEAR } else { 0 },
                }
            })
            .collect();
        // P3-ST: the screen texture, which the module declares as SCREEN_TEXTURE.
        let mut samplers: Vec<SamplerUniform> = samplers;
        if info.screen.is_some() {
            samplers.push(SamplerUniform {
                name: "SCREEN_TEXTURE".into(),
                texture: SCREEN_TEXTURE,
                sampler: 0,
            });
        }
        let post_modulate = if info.light == LightMode::Unshaded {
            WHITE
        } else {
            canvas_modulate(state, key.canvas, self.sabotage.ignore_canvas_modulate)
        };
        // P3-VX: a program with its own vertex stage applies MODEL_MATRIX and CANVAS_MATRIX
        // apart, as GLES3 does (`model = canvas⁻¹ · final_transform`). A binding is per canvas
        // (`BindingKey::canvas`), so it carries the canvas transform the walk composes
        // (`viewport.global_xform · canvas.xform`) and Godot's float32 `affine_inverse` of it.
        let mut uniforms: Vec<Uniform> = uniforms;
        if let Some((_, _, shading, _)) = specular {
            uniforms.push(Uniform {
                name: maps::SPECULAR_SHININESS.into(),
                value: UniformValue::Float(shading.to_vec()),
            });
        }
        if info.vertex {
            let canvas_xf = self
                .canvas_xform(state, key.canvas)
                .unwrap_or(self.viewport.global_xform);
            uniforms.push(Uniform {
                name: "gsw_canvas_matrix".into(),
                value: UniformValue::Float(geom::to_mat4(&canvas_xf).to_vec()),
            });
            uniforms.push(Uniform {
                name: "gsw_canvas_inverse".into(),
                value: UniformValue::Float(
                    geom::to_mat4(&geom::affine_inverse(&canvas_xf)).to_vec(),
                ),
            });
        }
        texs.sort_unstable();
        texs.dedup();
        (
            Binding {
                lit_program: 0,
                program: info.program,
                post_modulate,
                uniforms,
                samplers,
            },
            texs,
            pending,
        )
    }
}

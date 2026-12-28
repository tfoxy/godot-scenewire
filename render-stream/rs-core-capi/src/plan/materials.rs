//! Shader and material operations.

use super::*;

/// The animation-sheet block the engine appends for `particles_animation`, verbatim.
const PARTICLES_ANIMATION: &str = "\
uniform int particles_anim_h_frames;
uniform int particles_anim_v_frames;
uniform bool particles_anim_loop;

void vertex() {
	float h_frames = float(particles_anim_h_frames);
	float v_frames = float(particles_anim_v_frames);
	VERTEX.xy /= vec2(h_frames, v_frames);
	float particle_total_frames = float(particles_anim_h_frames * particles_anim_v_frames);
	float particle_frame = floor(INSTANCE_CUSTOM.z * float(particle_total_frames));
	if (!particles_anim_loop) {
		particle_frame = clamp(particle_frame, 0.0, particle_total_frames - 1.0);
	} else {
		particle_frame = mod(particle_frame, particle_total_frames);
	}	UV /= vec2(h_frames, v_frames);
	UV += vec2(mod(particle_frame, h_frames) / h_frames, floor((particle_frame + 0.5) / h_frames) / v_frames);
}
";

/// The shader Godot generates for a `CanvasItemMaterial`, written from its three settings alone.
/// Parameters-only playback uses it, because blend and light modes exist only as render modes.
pub(super) fn canvas_template(b: &Builtin) -> String {
    let light = match b.light_mode {
        LightMode::Normal => "",
        LightMode::Unshaded => ",unshaded",
        LightMode::LightOnly => ",light_only",
    };
    let vertex = if b.particles_animation {
        PARTICLES_ANIMATION
    } else {
        ""
    };
    format!(
        "shader_type canvas_item;\nrender_mode blend_{}{light};\n{vertex}",
        b.blend_mode.as_str()
    )
}

fn set_shader_code(shader: u32, code: &str, ops: &mut OpBuf, c: &mut Counters) {
    ops.op(Op::ShaderSetCode, 1);
    ops.rid(RidRef::Shader(shader));
    ops.bytes(code.as_bytes());
    c.shader_code_sets += 1;
}

impl Planner {
    pub(super) fn free_shader(&mut self, id: Id, ops: &mut OpBuf, c: &mut Counters) {
        self.invalidate_process_variants(id, ops, c);
        let s = self.shaders.remove(&id).unwrap();
        ops.op(Op::FreeRid, 1);
        ops.rid(RidRef::Shader(s.handle));
        self.freed_by_apply += 1;
        c.shaders_freed += 1;
    }

    fn free_process_variant(&mut self, key: &ProcessVariantKey, ops: &mut OpBuf, c: &mut Counters) {
        let variant = self.process_variants.remove(key).unwrap();
        ops.op(Op::FreeRid, 1);
        ops.rid(RidRef::Shader(variant.handle));
        self.freed_by_apply += 1;
        c.shaders_freed += 1;
        c.process_variants_freed += 1;
        c.process_variants_resident -= 1;
    }

    pub(super) fn invalidate_process_variants(
        &mut self,
        shader: Id,
        ops: &mut OpBuf,
        c: &mut Counters,
    ) {
        let keys: Vec<_> = self
            .process_variants
            .keys()
            .filter(|k| k.0 == shader)
            .cloned()
            .collect();
        for key in keys {
            self.free_process_variant(&key, ops, c);
        }
        for material in self.materials.values_mut() {
            if material
                .process_variant
                .as_ref()
                .is_some_and(|k| k.0 == shader)
            {
                material.process_variant = None;
            }
        }
    }

    pub(super) fn process_variant(
        &mut self,
        st: &ResolvedState,
        material: Id,
        shader: Id,
        params: &[Param],
        ops: &mut OpBuf,
        c: &mut Counters,
    ) -> Option<u32> {
        if self.parameters_only
            || !self.gl_compatibility
            || self.sab.no_process_variants
            || self.globals.is_blocked(shader)
        {
            return None;
        }
        let entry = self.shaders.get(&shader)?;
        let code = entry.process_code.as_deref()?;
        if let Some(key) = self.materials[&material].process_variant.as_ref() {
            if key.0 == shader && process_switches_fit(&entry.process_switches, params, &key.1) {
                return Some(self.process_variants[key].handle);
            }
        }
        // Any variant that fits this material draws it. A new one also allows the switches of the
        // shader's other materials where it can, so that few programs are ever compiled. Both choices read
        // the state and the live variants only, never which materials this apply visits.
        let decls = &entry.process_switches;
        let fits = self
            .process_variants
            .keys()
            .find(|k| k.0 == shader && process_switches_fit(decls, params, &k.1))
            .cloned();
        let key = fits.unwrap_or_else(|| {
            let known = st
                .materials
                .values()
                .filter(|m| m.status == EntryStatus::Ok && m.shader == Some(shader))
                .map(|m| process_switch_values_from_decls(decls, &m.params));
            let needed = process_switch_values_from_decls(decls, params);
            (shader, shared_process_switches(decls, needed, known))
        });
        if !self.process_variants.contains_key(&key) {
            let limited = write_process_switches(code, decls, &key.1)?;
            let handle = self.handle(4);
            ops.op(Op::ShaderCreate, 1);
            ops.u(handle);
            ops.op(Op::ShaderSetCode, 1);
            ops.rid(RidRef::Shader(handle));
            ops.bytes(limited.as_bytes());
            for d in &st.shaders[&shader].default_textures {
                let (rid, _) = self.texture_rid(st, d.tex);
                ops.op(Op::ShaderSetDefaultTexture, 1);
                ops.rid(RidRef::Shader(handle));
                ops.bytes(d.name.as_bytes());
                ops.rid(rid);
                ops.i64(d.index);
                c.default_texture_sets += 1;
            }
            self.process_variants
                .insert(key.clone(), ProcessVariantM { handle, refs: 0 });
            self.created_rids += 1;
            c.shaders_created += 1;
            c.shader_code_sets += 1;
            c.process_variants_created += 1;
            c.process_variants_resident += 1;
        }
        self.release_process_variant(material);
        let variant = self.process_variants.get_mut(&key).unwrap();
        variant.refs += 1;
        let handle = variant.handle;
        self.materials.get_mut(&material).unwrap().process_variant = Some(key);
        Some(handle)
    }

    fn release_process_variant(&mut self, material: Id) {
        if let Some(key) = self
            .materials
            .get_mut(&material)
            .unwrap()
            .process_variant
            .take()
        {
            self.process_variants.get_mut(&key).unwrap().refs -= 1;
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(super) fn apply_shaders(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        prepared: &Prepared,
        ops: &mut OpBuf,
        c: &mut Counters,
        skipped: &mut Vec<SkippedShader>,
        touched: &Touched,
        named: &BTreeSet<Id>,
    ) {
        let free: Vec<Id> = if self.full_scan {
            self.shaders.keys().copied().collect()
        } else {
            touched
                .shaders
                .iter()
                .copied()
                .filter(|id| self.shaders.contains_key(id))
                .collect()
        };
        for id in free {
            let gone = st.shaders.get(&id).is_none_or(|e| {
                e.status != EntryStatus::Ok || (self.parameters_only && e.builtin.is_none())
            });
            if gone {
                self.free_shader(id, ops, c);
            }
        }
        if self.parameters_only {
            self.apply_canvas_templates(st, ops, c, named);
            return;
        }
        self.sync_globals(st, ops, c, named, skipped);
        for &id in named {
            let e = &st.shaders[&id];
            let hash = e.hash;
            let current = self.shaders.get(&id).is_some_and(|s| s.hash == hash);
            let mut code: &str = "";
            if !current && e.source == Some(ShaderSource::Payload) {
                code = prepared.shaders[&id];
            } else if !current && e.source == Some(ShaderSource::Withheld) {
                let key = hash.map(|h| h.to_hex()).unwrap_or_default();
                match payloads.library.get(&key) {
                    Some(Library::Ok(text)) => code = text.as_str(),
                    other => {
                        let detail = match other {
                            Some(Library::Missing(d)) => d.clone(),
                            _ => "the library result was not provided before apply".into(),
                        };
                        skipped.push(SkippedShader {
                            id,
                            hash: key,
                            reason: "shader-withheld",
                            detail,
                        });
                        if self.shaders.contains_key(&id) {
                            self.free_shader(id, ops, c);
                        }
                        continue;
                    }
                }
            }
            // FOG-T: the synthetic process-shader placeholder (an engine whose ParticleProcessMaterial
            // assigns its shader outside `get_rid()`); the GL receiver cannot reconstruct the RD-only
            // process shader from its empty `process()`, so emitters that name it are not drawn.
            if !current {
                if code.contains("// Synthetic") {
                    self.synthetic_shaders.insert(id);
                } else {
                    self.synthetic_shaders.remove(&id);
                }
            }
            if !self.shaders.contains_key(&id) {
                let h = self.handle(4);
                ops.op(Op::ShaderCreate, 1);
                ops.u(h);
                self.created_rids += 1;
                self.shaders.insert(
                    id,
                    ShaderM {
                        handle: h,
                        hash: None,
                        template: None,
                        defaults: vec![],
                        process_code: None,
                        process_switches: vec![],
                    },
                );
                c.shaders_created += 1;
            }
            let h = self.shaders[&id].handle;
            let changed = self.shaders[&id].hash != hash;
            if changed {
                self.invalidate_process_variants(id, ops, c);
                // `canvas2d`: a body with globals reads this receiver's private names.
                let renamed = self.globals.rewritten(id);
                let code = renamed.as_deref().unwrap_or(code);
                // P3-TM: a shader whose code reads TIME reads the host's shader time instead,
                // set per transaction as a material parameter (`apply_materials`).
                let timed;
                let code = if e.uses.contains(&ShaderUse::Time) {
                    timed = render_stream_core::apply::programs::host_time(code);
                    timed.as_str()
                } else {
                    code
                };
                // PSE: a RendererRD host's particles code
                // on a gl_compatibility receiver, whose GLES3 declares no `emit_subparticle`.
                let stubbed;
                let code = match (self.gl_compatibility, e.mode) {
                    (true, Some(ShaderMode::Particles)) if !self.sab.no_subparticle_stub => {
                        match render_stream_core::apply::programs::without_subparticles(code) {
                            Some(s) => {
                                stubbed = s;
                                c.shaders_subparticles_stubbed += 1;
                                stubbed.as_str()
                            }
                            None => code,
                        }
                    }
                    _ => code,
                };
                let looped;
                let code = match (self.gl_compatibility, e.mode) {
                    (true, Some(ShaderMode::Particles)) => {
                        match render_stream_core::apply::programs::loop_turbulence(code) {
                            Some(s) => {
                                looped = s;
                                looped.as_str()
                            }
                            None => code,
                        }
                    }
                    _ => code,
                };
                let flattened;
                let code = if self.sab.vertex_flat_varyings {
                    flattened = render_stream_core::apply::programs::flat_varyings(code);
                    flattened.as_str()
                } else {
                    code
                };
                let switches = if self.gl_compatibility && e.mode == Some(ShaderMode::Particles) {
                    process_switch_decls(code).unwrap_or_default()
                } else {
                    vec![]
                };
                let entry = self.shaders.get_mut(&id).unwrap();
                entry.process_code = (!switches.is_empty()).then(|| code.to_owned());
                entry.process_switches = switches;
                self.shaders.get_mut(&id).unwrap().hash = hash;
                if !self.globals.keep(id, code) {
                    set_shader_code(h, code, ops, c);
                }
            }
            if let Some(code) = self.globals.compile(id, changed) {
                set_shader_code(h, &code, ops, c);
            }
            let mut wanted: BTreeSet<String> = BTreeSet::new();
            for d in &e.default_textures {
                let key = format!("{}/{}", d.name, d.index);
                wanted.insert(key.clone());
                let (rid, serial) = self.texture_rid(st, d.tex);
                let sh = self.shaders.get_mut(&id).unwrap();
                if let Some(entry) = sh.defaults.iter_mut().find(|x| x.0 == key) {
                    if entry.3 == serial {
                        continue;
                    }
                    entry.3 = serial;
                } else {
                    sh.defaults.push((key, d.name.clone(), d.index, serial));
                }
                ops.op(Op::ShaderSetDefaultTexture, 1);
                ops.rid(RidRef::Shader(h));
                ops.bytes(d.name.as_bytes());
                ops.rid(rid);
                ops.i64(d.index);
                c.default_texture_sets += 1;
                self.set_process_default_texture(id, &d.name, d.index, rid, ops, c);
            }
            let stale: Vec<(Box<str>, i64)> = self.shaders[&id]
                .defaults
                .iter()
                .filter(|x| !wanted.contains(&x.0))
                .map(|x| (x.1.clone(), x.2))
                .collect();
            for (name, index) in stale {
                ops.op(Op::ShaderSetDefaultTexture, 1);
                ops.rid(RidRef::Shader(h));
                ops.bytes(name.as_bytes());
                ops.rid(RidRef::None);
                ops.i64(index);
                let sh = self.shaders.get_mut(&id).unwrap();
                sh.defaults.retain(|x| !(x.1 == name && x.2 == index));
                c.default_texture_sets += 1;
                self.set_process_default_texture(id, &name, index, RidRef::None, ops, c);
            }
        }
    }

    /// Parameters-only playback: the engine's own canvas materials, from local text. Every other
    /// shader stays without a program.
    fn apply_canvas_templates(
        &mut self,
        st: &ResolvedState,
        ops: &mut OpBuf,
        c: &mut Counters,
        named: &BTreeSet<Id>,
    ) {
        for &id in named {
            let Some(builtin) = &st.shaders[&id].builtin else {
                continue;
            };
            if !self.shaders.contains_key(&id) {
                let handle = self.handle(4);
                ops.op(Op::ShaderCreate, 1);
                ops.u(handle);
                self.created_rids += 1;
                self.shaders.insert(
                    id,
                    ShaderM {
                        handle,
                        hash: None,
                        template: None,
                        defaults: vec![],
                        process_code: None,
                        process_switches: vec![],
                    },
                );
                c.shaders_created += 1;
            }
            let shader = self.shaders.get_mut(&id).unwrap();
            if shader.template.as_ref() == Some(builtin) {
                continue;
            }
            ops.op(Op::ShaderSetCode, 1);
            ops.rid(RidRef::Shader(shader.handle));
            ops.bytes(canvas_template(builtin).as_bytes());
            shader.template = Some(builtin.clone());
            c.shader_code_sets += 1;
        }
    }

    fn set_process_default_texture(
        &self,
        shader: Id,
        name: &str,
        index: i64,
        rid: RidRef,
        ops: &mut OpBuf,
        c: &mut Counters,
    ) {
        for (key, variant) in &self.process_variants {
            if key.0 == shader {
                ops.op(Op::ShaderSetDefaultTexture, 1);
                ops.rid(RidRef::Shader(variant.handle));
                ops.bytes(name.as_bytes());
                ops.rid(rid);
                ops.i64(index);
                c.default_texture_sets += 1;
            }
        }
    }

    /// MRA: the named materials `apply_materials` visits: all of them under `full_scan` (the walk
    /// before MRA, the oracle), else only those that can send a call ([`MatWalk`]), ascending.
    fn material_visits(
        &mut self,
        st: &ResolvedState,
        named: &BTreeSet<Id>,
        touched: &Touched,
        shaders_moved: &BTreeSet<Id>,
        tex_rid_changed: bool,
    ) -> Vec<Id> {
        let flags = (self.gl_compatibility, self.host_linear_colors, self.sab);
        let w = &mut self.mat_walk;
        let flags_moved = w.flags != Some(flags);
        w.flags = Some(flags);
        if self.full_scan || flags_moved {
            return named.iter().copied().collect();
        }
        let mut v: BTreeSet<Id> = named.difference(&w.prev_named).copied().collect();
        v.extend(touched.materials.iter().filter(|id| named.contains(id)));
        v.extend(w.always.iter().filter(|id| named.contains(id)));
        if !shaders_moved.is_empty() {
            v.extend(named.iter().filter(|id| {
                st.materials
                    .get(id)
                    .and_then(|m| m.shader)
                    .is_some_and(|s| shaders_moved.contains(&s))
            }));
        }
        if tex_rid_changed || !touched.textures.is_empty() {
            for (id, texs) in &w.rid_texs {
                if named.contains(id)
                    && (tex_rid_changed || texs.iter().any(|t| touched.textures.contains(t)))
                {
                    v.insert(*id);
                }
            }
        }
        if self.mra_skip_changed {
            let drop = touched
                .materials
                .iter()
                .find(|id| v.contains(id) && self.materials.contains_key(id))
                .copied();
            if let Some(id) = drop {
                v.remove(&id);
            }
        }
        v.into_iter().collect()
    }

    #[allow(clippy::too_many_arguments)]
    pub(super) fn apply_materials(
        &mut self,
        st: &ResolvedState,
        ops: &mut OpBuf,
        c: &mut Counters,
        named: &BTreeSet<Id>,
        rid_changed: &mut BTreeSet<Id>,
        touched: &Touched,
        shaders_moved: &BTreeSet<Id>,
        tex_rid_changed: bool,
    ) {
        if self.policy.shader_time == render_stream_core::apply::ShaderTime::Pinned
            && self.pinned_shader_time.is_none()
        {
            self.pinned_shader_time = st.shader_time;
        }
        // An entry changes only through the applied transactions' upserts and removals.
        let resident: Vec<Id> = if self.full_scan {
            self.materials.keys().copied().collect()
        } else {
            touched
                .materials
                .iter()
                .copied()
                .filter(|id| self.materials.contains_key(id))
                .collect()
        };
        for id in resident {
            let gone = st
                .materials
                .get(&id)
                .is_none_or(|e| e.status != EntryStatus::Ok);
            if !gone {
                continue;
            }
            self.release_process_variant(id);
            let m = self.materials.remove(&id).unwrap();
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Material(m.handle));
            self.freed_by_apply += 1;
            c.materials_freed += 1;
            rid_changed.insert(id);
            self.mat_walk.always.remove(&id);
            self.mat_walk.rid_texs.remove(&id);
        }
        let visits = self.material_visits(st, named, touched, shaders_moved, tex_rid_changed);
        if self.mat_walk.prev_named != *named {
            self.mat_walk.prev_named = named.clone();
        }
        for id in visits {
            let e = &st.materials[&id];
            let is_new = !self.materials.contains_key(&id);
            if is_new {
                let h = self.handle(5);
                ops.op(Op::MaterialCreate, 1);
                ops.u(h);
                self.created_rids += 1;
                self.materials.insert(
                    id,
                    MaterialM {
                        handle: h,
                        shader: None,
                        params: vec![],
                        process_variant: None,
                    },
                );
                c.materials_created += 1;
                rid_changed.insert(id);
            }
            let h = self.materials[&id].handle;
            let variant = e
                .shader
                .and_then(|s| self.process_variant(st, id, s, &e.params, ops, c));
            if variant.is_none() {
                self.release_process_variant(id);
            }
            let shader = variant.or_else(|| {
                e.shader
                    .filter(|&s| !self.globals.is_blocked(s))
                    .and_then(|s| self.shaders.get(&s))
                    .map(|s| s.handle)
            });
            if shader != self.materials[&id].shader {
                ops.op(Op::MaterialSetShader, 1);
                ops.rid(RidRef::Material(h));
                ops.rid(shader.map(RidRef::Shader).unwrap_or(RidRef::None));
                self.materials.get_mut(&id).unwrap().shader = shader;
                c.material_shader_sets += 1;
            }
            if self.sab.stale_param && !is_new {
                continue;
            }
            let mut wanted: BTreeSet<&str> = e.params.iter().map(|p| &*p.name).collect();
            let repeated = wanted.len() < e.params.len();
            // PFB: a RendererRD host's particles shader read its colour uniforms linearized.
            let linear = self.gl_compatibility
                && self.host_linear_colors
                && !self.sab.gl_particle_colors
                && e
                    .shader
                    .and_then(|s| st.shaders.get(&s))
                    .is_some_and(|s| s.mode == Some(ShaderMode::Particles));
            let limited = self.materials[&id].process_variant.as_ref();
            let decls = limited.map_or(&[][..], |key| &self.shaders[&key.0].process_switches);
            let unset: Vec<_> = unset_switch_arrays(decls, &e.params).collect();
            let given = e
                .params
                .iter()
                .filter(|p| !unset.iter().any(|array| array.name == p.name));
            for (i, p) in given.chain(unset.iter().copied()).enumerate() {
                wanted.insert(&p.name);
                let converted;
                let p = match &p.value {
                    ParamValue::Flat(v) if linear && p.ty == VariantType::Color => {
                        converted = Param {
                            name: p.name.clone(),
                            ty: p.ty,
                            value: ParamValue::Flat(
                                render_stream_core::apply::particles::host_uniform_value(
                                    p.ty, v, true,
                                ),
                            ),
                        };
                        &converted
                    }
                    _ => p,
                };
                let m = &self.materials[&id];
                // Held names usually follow the entry order; a parameter that came or went shifts them.
                let at = if m.params.get(i).is_some_and(|x| x.0 == p.name) {
                    Some(i)
                } else {
                    m.params.iter().position(|x| x.0 == p.name)
                };
                if at.is_some_and(|at| self.param_matches(st, p, &m.params[at].1)) {
                    continue;
                }
                let (variant, key) = self.param(st, p);
                let m = self.materials.get_mut(&id).unwrap();
                if let Some(at) = at {
                    let entry = &mut m.params[at];
                    if entry.1 == key {
                        continue;
                    }
                    entry.1 = key;
                } else {
                    m.params.push((p.name.clone(), key));
                }
                ops.op(Op::MaterialSetParam, 1);
                ops.rid(RidRef::Material(h));
                ops.bytes(p.name.as_bytes());
                ops.bytes(&variant.out);
                c.param_sets += 1;
                if linear && p.ty == VariantType::Color {
                    c.particle_colors_linearized += 1;
                }
            }
            // P3-TM: the host's shader time, for a material whose shader reads TIME (its code was
            // rewritten to read this parameter, `apply_shaders`).
            let timed = e
                .shader
                .and_then(|s| st.shaders.get(&s))
                .is_some_and(|sh| sh.status == EntryStatus::Ok && sh.uses.contains(&ShaderUse::Time));
            if timed {
                let name = render_stream_core::apply::programs::HOST_TIME_PARAM;
                wanted.insert(name);
                let t = render_stream_core::apply::time::shader_time_policy(
                    st.shader_time,
                    self.policy.shader_time,
                    self.pinned_shader_time,
                    self.sab.shader_time_frozen,
                );
                let key = ParamKey::Val(VariantType::Float, ParamBits::Nums(vec![t.to_bits()], 0));
                let m = self.materials.get_mut(&id).unwrap();
                let send = match m.params.iter_mut().find(|x| &*x.0 == name) {
                    Some(entry) if entry.1 == key => false,
                    Some(entry) => {
                        entry.1 = key;
                        true
                    }
                    None => {
                        m.params.push((name.into(), key));
                        true
                    }
                };
                if send {
                    let mut v = Vt::new();
                    v.float(t);
                    ops.op(Op::MaterialSetParam, 1);
                    ops.rid(RidRef::Material(h));
                    ops.bytes(name.as_bytes());
                    ops.bytes(&v.out);
                    c.param_sets += 1;
                }
            }
            // MRA: what decides whether a later apply must visit this material again.
            if timed || repeated {
                self.mat_walk.always.insert(id);
            } else {
                self.mat_walk.always.remove(&id);
            }
            let texs: Vec<Id> = e
                .params
                .iter()
                .filter(|p| p.ty == VariantType::Rid)
                .filter_map(|p| match p.value {
                    ParamValue::Tex(t) => Some(t),
                    _ => None,
                })
                .collect();
            if e.params.iter().any(|p| p.ty == VariantType::Rid) {
                self.mat_walk.rid_texs.insert(id, texs);
            } else {
                self.mat_walk.rid_texs.remove(&id);
            }
            let stale: Vec<Box<str>> = self.materials[&id]
                .params
                .iter()
                .filter(|x| !wanted.contains(&*x.0))
                .map(|x| x.0.clone())
                .collect();
            for name in stale {
                ops.op(Op::MaterialSetParam, 1);
                ops.rid(RidRef::Material(h));
                ops.bytes(name.as_bytes());
                ops.bytes(&[crate::vt::T_NIL]);
                c.param_sets += 1;
                self.materials
                    .get_mut(&id)
                    .unwrap()
                    .params
                    .retain(|x| x.0 != name);
            }
        }
        // Sweep after every material rebind so two materials exchanging vectors share the
        // existing shaders, rather than freeing and recreating one midway through the walk.
        let unused: Vec<_> = self
            .process_variants
            .iter()
            .filter(|(_, v)| v.refs == 0)
            .map(|(k, _)| k.clone())
            .collect();
        for key in unused {
            self.free_process_variant(&key, ops, c);
        }
    }
}

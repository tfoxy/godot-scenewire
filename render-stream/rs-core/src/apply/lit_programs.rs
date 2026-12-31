//! A lit variant is optional. Only a selected draw requests it. Its absence never
//! changes the ordinary program, its linking state, or the shader's material mode.
use super::*;
use gsw_canvas_draw_list::{Draw, DRAW_LIGHT_ONLY};

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub(super) enum Variant {
    Builtin(bool),
    Custom(Hash),
}

impl Registry {
    pub fn linked(&self, variant: Variant) -> Option<bool> {
        match variant {
            Variant::Builtin(only) => self.builtin[only as usize].map(|id| id != 0),
            Variant::Custom(hash) => self
                .entries
                .get(&hash)
                .map(|entry| matches!(entry, ProgramEntry::Ready(_))),
        }
    }
}

#[derive(Clone, Default)]
pub(super) struct Registry {
    pub entries: HashMap<Hash, ProgramEntry, payloads::HashBuild>,
    pub globals: HashMap<Hash, ProgramInfo, payloads::HashBuild>,
    builtin: [Option<u32>; 2],
}

#[derive(Default)]
pub(super) struct Usage {
    // Count draws, since the same binding can serve lit and unlit items.
    slots: HashMap<u32, usize>,
    changed: std::collections::BTreeSet<u32>,
    requested: HashSet<Hash, payloads::HashBuild>,
    builtins: [bool; 2],
}

/// Unresolved variants on a held, clear-on-render surface. The child applier retains
/// geometry, globals and resident bindings. Only global declarations can be omitted
/// from the ordinary shader's inputs, so keep their texture indirections as well.
#[derive(Default)]
pub(super) struct OnceLighting {
    held: bool,
    builtins: [bool; 2],
    slots: Vec<u32>,
    inputs: Option<Box<ResolvedState>>,
}

impl OnceLighting {
    pub fn capture(a: &Applier, state: &ResolvedState) -> Self {
        let mut pending = Self {
            held: true,
            ..Default::default()
        };
        for (draw, facts) in a.list.draws.iter().zip(&a.list.draw_lighting) {
            if facts.is_none() {
                continue;
            }
            match a.variant(draw) {
                Some(Variant::Builtin(only)) if a.lit_registry.builtin[only as usize].is_none() => {
                    pending.builtins[only as usize] = true;
                }
                Some(Variant::Custom(hash)) if !a.lit_registry.entries.contains_key(&hash) => {
                    pending.slots.push(draw.program - 1);
                }
                _ => {}
            }
        }
        if !pending.slots.is_empty() {
            pending.slots.sort_unstable();
            pending.slots.dedup();
            let mut inputs = Box::new(ResolvedState::empty(state.version));
            for p in &a.globals {
                if let crate::state::ParamValue::Tex(id) = p.value {
                    for tex in [Some(id)].into_iter().chain(texture_links(state, id)).flatten() {
                        if let Some(texture) = state.textures.get(&tex) {
                            inputs.textures.insert(tex, texture.clone());
                        }
                    }
                }
            }
            pending.inputs = Some(inputs);
        }
        pending
    }

    /// Whether `settle` completes the held list, or already did in a display tick.
    pub fn held(&self) -> bool {
        self.held
    }

    pub fn settle(&mut self, a: &mut Applier, root: &Applier, payloads: &PayloadStore) -> bool {
        let mut changed = false;
        for (i, waiting) in self.builtins.iter_mut().enumerate() {
            if *waiting {
                if let Some(id) = root.lit_registry.builtin[i] {
                    *waiting = false;
                    a.lit_registry.builtin[i] = Some(id);
                    changed |= id != 0;
                }
            }
        }
        if changed {
            a.write_builtin_programs();
        }
        if let Some(inputs) = &self.inputs {
            self.slots.retain(|&slot| {
                let key = a.binding_keys[slot as usize].unwrap();
                let Some(entry) = root.lit_registry.entries.get(&key.hash) else {
                    return true;
                };
                if let ProgramEntry::Ready(info) = entry {
                    if let ProgramEntry::Ready(info) = globals::entry_for(info, &a.globals) {
                        a.complete_held_binding(slot, key, info, inputs, payloads);
                        changed = true;
                    }
                }
                false
            });
            if self.slots.is_empty() {
                self.inputs = None;
            }
        }
        changed
    }
}

impl Usage {
    pub fn merge(&mut self, child: &mut Self) {
        self.requested.extend(child.requested.drain());
        for (want, asked) in self.builtins.iter_mut().zip(&mut child.builtins) {
            *want |= std::mem::take(asked);
        }
    }

    pub fn reset_slots(&mut self) {
        self.changed.extend(self.slots.drain().map(|(k, _)| k));
    }

    pub fn select(
        &mut self,
        draw: &Draw,
        lit: bool,
        keys: &[Option<BindingKey>],
        registry: &Registry,
    ) {
        let Some(slot) = draw.program.checked_sub(1) else {
            let k = usize::from(draw.flags & DRAW_LIGHT_ONLY != 0);
            if lit && registry.builtin[k].is_none() {
                self.builtins[k] = true;
            }
            return;
        };
        if lit {
            let n = self.slots.entry(slot).or_default();
            *n += 1;
            if *n == 1 {
                self.changed.insert(slot);
                if let Some(key) = keys[slot as usize] {
                    if !registry.entries.contains_key(&key.hash) {
                        self.requested.insert(key.hash);
                    }
                }
            }
        } else if let Some(n) = self.slots.get_mut(&slot) {
            *n -= 1;
            if *n == 0 {
                self.slots.remove(&slot);
                self.changed.insert(slot);
            }
        }
    }
}

impl Applier {
    pub(super) fn variant(&self, draw: &Draw) -> Option<Variant> {
        match draw.program.checked_sub(1) {
            None => Some(Variant::Builtin(draw.flags & DRAW_LIGHT_ONLY != 0)),
            Some(slot) => self.binding_keys[slot as usize].map(|key| Variant::Custom(key.hash)),
        }
    }

    pub(super) fn lit_info(&self, slot: u32, hash: &Hash) -> Option<&ProgramInfo> {
        if self.lit_usage.slots.contains_key(&slot) {
            if let Some(ProgramEntry::Ready(info)) = self.lit_registry.entries.get(hash) {
                return Some(info);
            }
        }
        None
    }

    pub(super) fn refresh_lit_slots(&mut self, state: &ResolvedState, payloads: &PayloadStore) {
        for slot in std::mem::take(&mut self.lit_usage.changed) {
            let Some(key) = self.binding_keys[slot as usize] else {
                continue;
            };
            let next = self.lit_info(slot, &key.hash).map_or(0, |i| i.program);
            if self
                .list
                .bindings
                .get(slot as usize)
                .map_or(0, |b| b.lit_program)
                == next
            {
                continue;
            }
            match self.loading_placeholder {
                LoadingPlaceholder::White => self.fill_binding::<0>(slot, key, state, payloads),
                LoadingPlaceholder::None => self.fill_binding::<1>(slot, key, state, payloads),
                LoadingPlaceholder::Preview => self.fill_binding::<2>(slot, key, state, payloads),
            };
        }
    }

    /// Within a session a superseding full transaction can replace the applier.
    /// The executor and the decision on each variant, including refusals, survive.
    pub fn inherit_lit_programs(&mut self, old: &mut Self) {
        if self.lighting_enabled && old.lighting_enabled {
            self.lit_registry = std::mem::take(&mut old.lit_registry);
            // Rejudge against this applier's globals, including an empty table.
            for (hash, info) in &self.lit_registry.globals {
                self.lit_registry
                    .entries
                    .insert(*hash, globals::entry_for(info, &self.globals));
            }
            self.programs_epoch += 1;
        }
    }

    pub fn wants_builtin(&self, only: bool) -> bool {
        self.lit_usage.builtins[only as usize]
    }

    pub fn wants_lit_shaders(&self) -> bool {
        !self.lit_usage.requested.is_empty()
    }

    /// One definition per code hash. A request can outlive its last user.
    pub fn pending_lit_shaders(&mut self, state: &ResolvedState) -> Vec<(Id, Hash, ShaderSource)> {
        if !self.wants_lit_shaders() {
            return Vec::new();
        }
        let mut out = Vec::new();
        for s in state.shaders.values() {
            if let (Some(hash), Some(source)) = (s.hash, s.source) {
                if self.lit_usage.requested.contains(&hash) {
                    out.push((s.id, hash, source));
                }
            }
        }
        out.sort_unstable_by_key(|e| e.0);
        let mut seen = HashSet::new();
        out.retain(|e| seen.insert(e.1));
        // A shader may have been freed before a budgeted definition got a turn.
        self.lit_usage.requested.retain(|hash| seen.contains(hash));
        out
    }

    pub fn take_lit_request(&mut self, hash: Hash) {
        self.lit_usage.requested.remove(&hash);
    }

    fn variant_changed(&mut self, variant: Variant) {
        self.programs_dirty = true;
        self.programs_epoch += 1;
        for (&root, bake) in &self.static_render.bakes {
            if bake.variants.contains(&variant) {
                self.static_cache
                    .invalidate(root, static_cache::InvalidationReason::Payload);
            }
        }
    }

    /// Zero records a refusal. Both kinds are independent of the ordinary builtin.
    pub fn set_builtin_lit_program(&mut self, only: bool, program: u32) {
        self.lit_usage.builtins[only as usize] = false;
        self.lit_registry.builtin[only as usize] = Some(program);
        self.variant_changed(Variant::Builtin(only));
    }

    pub(super) fn write_builtin_programs(&mut self) {
        let [normal, only] = self.lit_registry.builtin.map(Option::unwrap_or_default);
        if (
            self.list.builtin_lit_program,
            self.list.builtin_light_only_program,
        ) != (normal, only)
        {
            self.list.builtin_lit_program = normal;
            self.list.builtin_light_only_program = only;
            self.list.dirty.draws = true;
            self.expected_calls = None;
        }
    }

    pub fn set_lit_program(&mut self, hash: Hash, entry: ProgramEntry) {
        self.take_lit_request(hash);
        self.lit_registry.globals.remove(&hash);
        let entry = match entry {
            ProgramEntry::Ready(info) if info.declares_globals() => {
                let entry = globals::entry_for(&info, &self.globals);
                self.lit_registry.globals.insert(hash, info);
                entry
            }
            other => other,
        };
        self.lit_registry.entries.insert(hash, entry);
        self.variant_changed(Variant::Custom(hash));
    }
}

impl ProgramInfo {
    pub(super) fn with_lit_inputs(&self, extra: &Self) -> Self {
        let mut merged = self.clone();
        merged.uniforms.extend(
            extra
                .uniforms
                .iter()
                .filter(|u| {
                    !self
                        .uniforms
                        .iter()
                        .any(|existing| existing.bound_name() == u.bound_name())
                })
                .cloned(),
        );
        merged.samplers.extend(
            extra
                .samplers
                .iter()
                .filter(|s| {
                    !self
                        .samplers
                        .iter()
                        .any(|existing| existing.bound_name() == s.bound_name())
                })
                .cloned(),
        );
        merged
    }
}

//! Texture residency the way the native receiver keeps it (the former GDScript applier, `rs_applier.gd`, removed),
//! so GSW's upload accounting and needed set are the native ones:
//!
//! - a texture becomes resident only once something *names* it: a command of any item (visible or
//!   not), an item's instance parameter, a named material's `rid` parameter or its shader's default
//!   texture (`_all_texture_ids`), or (P3-CT) the `diffuse` of an `ok` canvas texture one of those
//!   names: a canvas texture draws its diffuse, which no command need name itself. Under
//!   `canvas2d`, the textures of the `rid` globals are named too while a named material's shader
//!   reads globals (the wire says that it does, not which). The specular maps of the named canvas
//!   textures are named while a named material's shader may read them ([`Names::update_maps`]);
//! - it stays resident until it leaves the table or becomes a `freed` tombstone, never because
//!   nothing names it any more;
//! - an `ok` image is created, `update`d in place when its format, size and mipmaps are unchanged
//!   (`ImageTexture::update`), else `replace`d; a placeholder or canvas texture is created once
//!   (and an image-to-placeholder change is a replace); `unsupported` entries are left alone.
//!
//! The applier's GPU textures are exactly the resident `ok` images with pixels. Names are tracked
//! incrementally (per item, from the transaction's delta), so a transaction that names nothing new
//! costs nothing here.

use super::maps;
use crate::state::{
    EntryStatus, Hash, Id, ParamValue, ResolvedState, ShaderSource, ShaderUse,
    TextureKind, TxDelta,
};
use std::collections::BTreeSet;

/// The engine's placeholder texture (drivers/gles3/storage/texture_storage.cpp
/// `texture_2d_placeholder`): 4×4 RGBA8, magenta where `(x + y)` is even, else black.
pub fn placeholder_checker() -> [u8; 64] {
    let mut out = [0u8; 64];
    for (i, px) in out.chunks_exact_mut(4).enumerate() {
        let (x, y) = (i % 4, i / 4);
        px.copy_from_slice(if (x + y) % 2 == 0 {
            &[255, 0, 255, 255]
        } else {
            &[0, 0, 0, 255]
        });
    }
    out
}

/// What the native receiver's `TextureState` remembers of a resident texture.
#[derive(Clone, Debug, PartialEq)]
pub struct Resident {
    pub kind: TextureKind,
    /// `Some` for an image.
    pub hash: Option<Hash>,
    pub format: String,
    pub width: u32,
    pub height: u32,
    pub mipmaps: bool,
    /// This upload came from a KTX2 named by `hash`.
    pub uastc: bool,
    /// G8kb (D6): the entry's `version` when this payload was uploaded (or last kept): `keep`
    /// holds a resident payload only while the entry's version is unchanged.
    pub version: i64,
    /// What the entry of an image declared for this content. None once the session that numbered
    /// the entry is over: the next one can give the id to another image.
    pub shape: Option<crate::state::ImageShape>,
    /// The uploaded pixels' opaque texels ([`super::payloads::TexturePixels::opacity`]): what the
    /// GPU holds for this id, for the cover walk. None for anything but an RGBA8 image.
    pub opacity: Option<std::sync::Arc<gsw_canvas_draw_list::opacity::Opacity>>,
}

/// One `uploads[]` entry of applied.json (`{id, hash, op, data_bytes}`; the adapter adds `stream`
/// and `seq`).
#[derive(Clone, Debug, PartialEq)]
pub struct Upload {
    pub id: Id,
    pub hash: Option<Hash>,
    /// `create`, `update`, `replace`, `placeholder` or `canvas`.
    pub op: &'static str,
    pub data_bytes: u64,
    /// the encoding chosen (`decoded` or `block`), from /9
    /// only; None below /9 and for placeholders and canvas textures.
    pub encoding: Option<&'static str>,
}

/// Per-transaction texture accounting (`transactions[].resources`' texture fields).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct TextureAccount {
    pub created: u32,
    pub updated: u32,
    pub replaced: u32,
    pub freed: u32,
    pub upload_bytes: u64,
    pub uploads: Vec<Upload>,
}

/// Named-texture bookkeeping: per item, the texture ids its commands and instance parameters name,
/// with a reference count per texture; plus the set the named materials contribute.
#[derive(Default)]
pub struct Names {
    pub(super) per_item: super::IdMap<Vec<Id>>,
    per_item_material: super::IdMap<Id>,
    refs: super::IdMap<u32>,
    material_refs: super::IdMap<u32>,
    /// Textures the named materials' parameters and their shaders' default textures name.
    from_materials: BTreeSet<Id>,
    /// `canvas2d`: textures the globals table names (see the module note).
    from_globals: BTreeSet<Id>,
    /// Textures referenced by lights and canvas maps, including proxy targets.
    from_maps: BTreeSet<Id>,
    /// PH2: each material `from_materials` was last built from, with what it named then
    /// ([`material_textures`]), so a transaction that only upserts materials re-builds it only
    /// when one of them names other textures.
    pub(super) from_material: super::IdMap<Vec<Id>>,
    // A process material can change shaders without changing any texture IDs.
    process_shaders: super::IdMap<Option<Id>>,
    program_materials: BTreeSet<Id>,
    pub(super) particle_payloads: Vec<(Hash, bool)>,
    /// PH2 diagnostics: always re-build `from_materials` (the oracle of the fast path).
    pub always_rebuild_materials: bool,
    /// PH2 sabotage `ph2-skip-material-textures`: the fast path never re-builds, so a named
    /// material's new texture parameter is not named.
    pub skip_material_rebuild: bool,
    /// Preview draws follow a CanvasTexture diffuse proxy to its image payload.
    pub diffuse_proxies: bool,
    /// P3-CT: the directly named (commands, instance parameters, materials) `ok` canvas textures.
    canvas_named: BTreeSet<Id>,
    /// P3-CT: their diffuses, named through them.
    from_canvas: BTreeSet<Id>,
    /// Ids whose named-ness may have changed since the last [`Names::take_changed`].
    changed: BTreeSet<Id>,
    materials_dirty: bool,
    /// Bumped by every [`Names::update`]; with the state's identity it keys `named`.
    generation: u64,
    /// The last state brought in line by `update`; only that cache can be carried forward.
    prepared_key: Option<NamedKey>,
    /// G7o4: the last [`Names::named_materials`] and [`Names::named_shaders`] (one transaction
    /// asks for them several times: the adapter's pending shaders, `needed`, the refusals and the
    /// material residency), with the key they were computed for.
    named: std::cell::RefCell<Option<(NamedKey, BTreeSet<Id>, BTreeSet<Id>)>>,
}

/// What the named materials and shaders depend on: the names' generation and the state (its
/// address, sequence number and frame: a new transaction, or another state, misses).
type NamedKey = (u64, usize, i64, i64);

/// PH2: what material `mid` adds to `from_materials` (nothing unless `ok`): its texture
/// parameters, then its `ok` shader's default textures, in that order.
fn material_textures(state: &ResolvedState, mid: Id, out: &mut Vec<Id>) {
    out.clear();
    let Some(m) = state.materials.get(&mid) else {
        return;
    };
    if m.status != EntryStatus::Ok {
        return;
    }
    for p in &m.params {
        if let crate::state::ParamValue::Tex(t) = p.value {
            out.push(t);
        }
    }
    if let Some(sh) = m.shader.and_then(|s| state.shaders.get(&s)) {
        if sh.status == EntryStatus::Ok {
            out.extend(sh.default_textures.iter().map(|d| d.tex));
        }
    }
}

fn item_names(it: &crate::state::Item) -> Vec<Id> {
    let mut out: Vec<Id> = it.commands.list.iter().filter_map(|c| c.tex()).collect();
    for p in &it.instance_params {
        if let crate::state::ParamValue::Tex(t) = p.value {
            out.push(t);
        }
    }
    out.sort_unstable();
    out.dedup();
    out
}

impl Names {
    pub fn clear(&mut self) {
        let generation = self.generation + 1;
        let (oracle, sabotage, diffuse_proxies) = (self.always_rebuild_materials, self.skip_material_rebuild, self.diffuse_proxies);
        *self = Names::default();
        self.generation = generation;
        self.always_rebuild_materials = oracle;
        self.skip_material_rebuild = sabotage;
        self.diffuse_proxies = diffuse_proxies;
    }

    pub fn is_named(&self, id: Id) -> bool {
        self.is_named_directly(id)
            || self.from_canvas.contains(&id)
            || self.from_maps.contains(&id)
    }

    /// Lighting and map uploads can change shading without changing command geometry.
    pub fn only_for_shading(&self, id: Id) -> bool {
        self.from_maps.contains(&id)
            && !self.is_named_directly(id)
            && !self.from_canvas.contains(&id)
    }

    fn is_named_directly(&self, id: Id) -> bool {
        self.refs.get(&id).is_some_and(|n| *n > 0)
            || self.from_materials.contains(&id)
            || self.from_globals.contains(&id)
    }

    /// P3-CT: bring the canvas-texture closure in line: the named `ok` canvas textures among
    /// `check` (ids whose named-ness or entry may have changed), then, when that set or one of its
    /// entries changed, their diffuses (`upserted`: the transaction's upserted texture ids).
    /// LAR8 (late-arm-registry F2) retired GAP2-RX's "an adopted canvas texture names its diffuse"
    /// shortcut: an adopted canvas texture is named like any other, by a command, instance
    /// parameter or material (the capture adopts before the draw's mirror tap, so the adopting draw
    /// names it: `ct-adopt-named`).
    fn update_canvas(
        &mut self,
        state: &ResolvedState,
        check: BTreeSet<Id>,
        upserted: &[Id],
        all: bool,
    ) {
        let mut dirty = all;
        for id in check {
            // render-stream/16: a named `ok` proxy names its target the same way (a proxy draws
            // its target, one hop).
            let canvas = self.is_named_directly(id)
                && state.textures.get(&id).is_some_and(|t| {
                    matches!(t.kind, TextureKind::Canvas | TextureKind::Proxy)
                        && t.status == EntryStatus::Ok
                });
            if canvas {
                dirty |= self.canvas_named.insert(id);
            } else {
                dirty |= self.canvas_named.remove(&id);
            }
        }
        dirty |= upserted.iter().any(|id| self.canvas_named.contains(id)
            || (self.diffuse_proxies && self.from_canvas.contains(id)));
        if !dirty {
            return;
        }
        let mut set = BTreeSet::new();
        for c in &self.canvas_named {
            let Some(t) = state.textures.get(c) else { continue; };
            let target = match t.kind {
                TextureKind::Proxy => t.target,
                _ => t.canvas.as_ref().and_then(|c| c.diffuse),
            };
            if let Some(id) = target {
                set.insert(id);
                if self.diffuse_proxies && t.kind == TextureKind::Canvas {
                    if let Some(proxy) = state.textures.get(&id).filter(|p| {
                        p.kind == TextureKind::Proxy && p.status == EntryStatus::Ok
                    }) {
                        set.extend(proxy.target);
                    }
                }
            }
        }
        for t in set.symmetric_difference(&self.from_canvas) {
            self.changed.insert(*t);
        }
        self.from_canvas = set;
    }

    /// Bring the names in line with `state` after `delta` (`all`: a fresh applier, every item).
    pub fn update(&mut self, state: &ResolvedState, delta: &TxDelta, all: bool) {
        if all {
            self.clear();
        }
        let previous = self.prepared_key;
        let mut membership_before = Vec::new();
        self.generation += 1;
        let mut touch = |names: &mut Names, id: Id, it: Option<&crate::state::Item>| {
            let new = it.map(item_names).unwrap_or_default();
            let new_mat = it.and_then(|i| i.material);
            let old = names.per_item.remove(&id).unwrap_or_default();
            if old != new {
                for t in &old {
                    let e = names.refs.entry(*t).or_insert(0);
                    *e = e.saturating_sub(1);
                    names.changed.insert(*t);
                }
                for t in &new {
                    *names.refs.entry(*t).or_insert(0) += 1;
                    names.changed.insert(*t);
                }
            }
            if !new.is_empty() {
                names.per_item.insert(id, new);
            }
            let old_mat = names.per_item_material.remove(&id);
            if old_mat != new_mat {
                for m in old_mat.into_iter().chain(new_mat) {
                    if !membership_before.iter().any(|(id, _)| *id == m) {
                        membership_before.push((m, names.material_refs.get(&m).is_some_and(|n| *n > 0)));
                    }
                }
                if let Some(m) = old_mat {
                    let e = names.material_refs.entry(m).or_insert(0);
                    *e = e.saturating_sub(1);
                }
                if let Some(m) = new_mat {
                    let e = names.material_refs.entry(m).or_insert(0);
                    *e += 1;
                }
                names.materials_dirty = true;
            }
            if let Some(m) = new_mat {
                names.per_item_material.insert(id, m);
            }
        };
        if all {
            for (id, it) in &state.items {
                touch(self, *id, Some(it));
            }
        } else {
            for id in &delta.items_removed {
                touch(self, *id, None);
            }
            for id in &delta.items_upserted {
                touch(self, *id, state.items.get(id));
            }
        }
        // PH2: only materials were upserted (no naming, removal, shader or particles change): the
        // set can change only through what an upserted material it was built from names now.
        let only_upserts = !all
            && !self.materials_dirty
            && !self.always_rebuild_materials
            && delta.materials_removed.is_empty()
            && delta.shaders_upserted.is_empty()
            && delta.shaders_removed.is_empty()
            && delta.particles_upserted.is_empty()
            && delta.particles_removed.is_empty();
        // A replacement full can omit individual material, shader and emitter deltas.
        let replace_process =
            delta.full && (!state.particles.is_empty() || !self.process_shaders.is_empty());
        let rebuild = if replace_process {
            true
        } else if only_upserts {
            let mut now = Vec::new();
            delta.materials_upserted.iter().any(|mid| {
                !self.skip_material_rebuild
                    && (self.process_shaders.get(mid).is_some_and(|was| {
                        *was != state.materials.get(mid).and_then(|m| m.shader)
                    }) || self.from_material.get(mid).is_some_and(|was| {
                        material_textures(state, *mid, &mut now);
                        *was != now
                    }))
            })
        } else {
            all || self.materials_dirty
                || !delta.materials_upserted.is_empty()
                || !delta.materials_removed.is_empty()
                || !delta.shaders_upserted.is_empty()
                || !delta.shaders_removed.is_empty()
                || !delta.particles_upserted.is_empty()
                || !delta.particles_removed.is_empty()
        };
        if rebuild {
            self.materials_dirty = false;
            let mut set = BTreeSet::new();
            // PM6b: every `ok` emitter's process material too: GSW's simulation samples its curve
            // textures (apply/particles.rs), so they are named like a drawn material's.
            self.process_shaders.clear();
            self.program_materials.clear();
            self.particle_payloads.clear();
            let process = state
                .particles
                .values()
                .filter(|p| p.status == EntryStatus::Ok)
                .filter_map(|p| {
                    let mid = p.process_material?;
                    let shader = state.materials.get(&mid).and_then(|m| m.shader);
                    self.process_shaders.insert(mid, shader);
                    if let Some(s) = shader
                        .and_then(|id| state.shaders.get(&id))
                        .filter(|s| super::particles::program(s))
                    {
                        if s.source != Some(ShaderSource::Payload) {
                            return None;
                        }
                        if p.mode == crate::state::ParticlesMode::D2 && s.hash.is_some() {
                            self.program_materials.insert(mid);
                        }
                    }
                    Some(mid)
                });
            let mids = self
                .material_refs
                .iter()
                .filter(|(_, n)| **n > 0)
                .map(|(m, _)| *m)
                .chain(process)
                .collect::<BTreeSet<Id>>();
            self.from_material.clear();
            for mid in &mids {
                let mut named = Vec::new();
                material_textures(state, *mid, &mut named);
                set.extend(named.iter().copied());
                self.from_material.insert(*mid, named);
            }
            for t in set.symmetric_difference(&self.from_materials) {
                self.changed.insert(*t);
            }
            self.from_materials = set;
        }
        // Sampler overrides and texture hashes can change without changing the named set.
        if !self.program_materials.is_empty() {
            self.particle_payloads.clear();
            super::particles::program_payloads(state, &self.program_materials, |hash, precise| {
                self.particle_payloads.push((hash, precise));
            });
        }
        self.update_globals(state);
        let check: BTreeSet<Id> = if all {
            self.refs
                .keys()
                .chain(self.from_globals.iter())
                .chain(self.from_materials.iter())
                .copied()
                .collect()
        } else {
            self.changed
                .iter()
                .chain(delta.textures_upserted.iter())
                .chain(delta.textures_removed.iter())
                .copied()
                .collect()
        };
        self.update_canvas(state, check, &delta.textures_upserted, all);
        let membership_changed = membership_before.iter().any(|(m, before)| {
            *before != self.material_refs.get(m).is_some_and(|n| *n > 0)
        });
        let key = self.named_key(state);
        // Numeric item changes cannot affect these sets. Carry a cache forward only from
        // the state verified by the preceding update, never from an unrelated query.
        if !all
            && previous.is_some_and(|old| old.1 == key.1)
            && !membership_changed
            && delta.materials_upserted.is_empty()
            && delta.materials_removed.is_empty()
            && delta.shaders_upserted.is_empty()
            && delta.shaders_removed.is_empty()
        {
            if let Some((k, _, _)) = self.named.get_mut().as_mut() {
                if Some(*k) == previous {
                    *k = key;
                }
            }
        }
        self.prepared_key = Some(key);
    }

    /// Name the `rid` globals' textures while a named material's shader reads globals. Without
    /// the grant the table is empty.
    fn update_globals(&mut self, state: &ResolvedState) {
        let mut set: BTreeSet<Id> = state
            .globals
            .iter()
            .filter_map(|p| match p.value {
                ParamValue::Tex(t) => Some(t),
                _ => None,
            })
            .collect();
        let read = |mid: &Id| {
            state
                .materials
                .get(mid)
                .filter(|m| m.status == EntryStatus::Ok)
                .and_then(|m| state.shaders.get(&m.shader?))
                .is_some_and(|s| {
                    s.status == EntryStatus::Ok && s.uses.contains(&ShaderUse::GlobalUniform)
                })
        };
        if !set.is_empty()
            && !self
                .material_refs
                .iter()
                .any(|(mid, n)| *n > 0 && read(mid))
        {
            set.clear();
        }
        if set != self.from_globals {
            self.changed
                .extend(set.symmetric_difference(&self.from_globals).copied());
            self.from_globals = set;
        }
    }

    /// Whether a named material's shader may read maps (`may_read` of its code).
    pub fn reads_maps(&self, state: &ResolvedState, may_read: impl Fn(&Hash) -> bool) -> bool {
        self.shaders(state)
            .iter()
            .any(|&sid| maps::shader_reads(state, sid, &may_read))
    }

    /// Name light textures and both maps during lighting. Otherwise name specular maps while
    /// `may_read` holds of the code of a named material's canvas_item shader. Without the grant
    /// no canvas texture has maps. Call after [`Names::update`], before [`candidates`].
    pub fn update_maps(&mut self, state: &ResolvedState, lighting: bool, may_read: impl Fn(&Hash) -> bool) {
        let mut set: BTreeSet<Id> = self
            .canvas_named
            .iter()
            .filter_map(|id| state.textures.get(id)?.canvas.as_ref()?.maps?.specular)
            .collect();
        if lighting && !state.lights.is_empty() {
            set.extend(state.lights.values().map(|light| light.texture));
            set.extend(self.canvas_named.iter().filter_map(|id| {
                state.textures.get(id)?.canvas.as_ref()?.maps?.normal
            }));
        } else if !set.is_empty() && !self.reads_maps(state, may_read) {
            set.clear();
        }
        let targets: Vec<Id> = set
            .iter()
            .filter_map(|id| state.textures.get(id))
            .filter(|t| t.kind == TextureKind::Proxy && t.status == EntryStatus::Ok)
            .filter_map(|t| t.target)
            .collect();
        set.extend(targets);
        if set != self.from_maps {
            self.changed
                .extend(set.symmetric_difference(&self.from_maps).copied());
            self.from_maps = set;
        }
    }

    /// The ids whose named-ness may have changed, ascending, and forget them.
    pub fn take_changed(&mut self) -> BTreeSet<Id> {
        std::mem::take(&mut self.changed)
    }

    /// Every named texture id, ascending (`_all_texture_ids`).
    pub fn all(&self) -> BTreeSet<Id> {
        let mut out: BTreeSet<Id> = self
            .refs
            .iter()
            .filter(|(_, n)| **n > 0)
            .map(|(id, _)| *id)
            .collect();
        out.extend(self.from_materials.iter().copied());
        out.extend(self.from_globals.iter().copied());
        out.extend(self.from_canvas.iter().copied());
        out.extend(self.from_maps.iter().copied());
        out
    }

    /// Borrow the ordered shader set without cloning either prepared set.
    pub fn shaders(&self, state: &ResolvedState) -> std::cell::Ref<'_, BTreeSet<Id>> {
        std::cell::Ref::map(self.named_cached(state), |named| &named.2)
    }

    /// The `ok` shaders whose code is a payload, ascending.
    pub fn named_payload_shaders(&self, state: &ResolvedState) -> BTreeSet<Id> {
        self.shaders(state)
            .iter()
            .copied()
            .filter(|sid| {
                state.shaders.get(sid)
                    .is_some_and(|s| s.source == Some(ShaderSource::Payload))
            })
            .collect()
    }

    /// The `ok` materials some item names (`_named_material_ids`), ascending.
    pub fn named_materials(&self, state: &ResolvedState) -> BTreeSet<Id> {
        self.named_cached(state).1.clone()
    }

    /// The `ok` shaders of the named materials, whatever their code's source (`_named_shader_ids`).
    pub fn named_shaders(&self, state: &ResolvedState) -> BTreeSet<Id> {
        self.named_cached(state).2.clone()
    }

    fn named_key(&self, state: &ResolvedState) -> NamedKey {
        (
            self.generation,
            state as *const ResolvedState as usize,
            state.seq,
            state.frame,
        )
    }

    fn named_cached(
        &self,
        state: &ResolvedState,
    ) -> std::cell::Ref<'_, (NamedKey, BTreeSet<Id>, BTreeSet<Id>)> {
        let key = self.named_key(state);
        if !self.named.borrow().as_ref().is_some_and(|(k, _, _)| *k == key) {
            let m = self.compute_named_materials(state);
            let s = self.compute_named_shaders(state, &m);
            *self.named.borrow_mut() = Some((key, m, s));
        }
        std::cell::Ref::map(self.named.borrow(), |named| named.as_ref().unwrap())
    }

    fn compute_named_materials(&self, state: &ResolvedState) -> BTreeSet<Id> {
        self.material_refs
            .iter()
            .filter(|(mid, n)| {
                **n > 0
                    && state
                        .materials
                        .get(mid)
                        .is_some_and(|m| m.status == EntryStatus::Ok)
            })
            .map(|(mid, _)| *mid)
            .collect()
    }

    fn compute_named_shaders(&self, state: &ResolvedState, named: &BTreeSet<Id>) -> BTreeSet<Id> {
        let mut out = BTreeSet::new();
        for &mid in named {
            if let Some(sid) = state.materials.get(&mid).and_then(|m| m.shader) {
                if state
                    .shaders
                    .get(&sid)
                    .is_some_and(|s| s.status == EntryStatus::Ok)
                {
                    out.insert(sid);
                }
            }
        }
        out
    }
}

/// The texture ids to look at this transaction (ascending): every named id on a fresh applier;
/// else the ids whose named-ness changed, the upserted entries that are named, and (with the
/// `reupload` sabotage) every named id.
pub fn candidates(
    names: &mut Names,
    state: &ResolvedState,
    delta: &TxDelta,
    all: bool,
    reupload: bool,
) -> BTreeSet<Id> {
    let changed = names.take_changed();
    if all || reupload {
        return names.all();
    }
    let mut out: BTreeSet<Id> = changed.into_iter().filter(|t| names.is_named(*t)).collect();
    for t in &delta.textures_upserted {
        if names.is_named(*t) && state.textures.contains_key(t) {
            out.insert(*t);
        }
    }
    out
}

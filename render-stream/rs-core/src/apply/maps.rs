//! A canvas texture's specular map and shading (render-stream.md "Canvas 2D"), for programs whose
//! fragment() reads SPECULAR_SHININESS. They belong to the draw, as Godot binds them with the
//! draw's texture, so a draw of a canvas texture takes a binding slot of its own for each
//! (canvas texture, sampler): draws that agree share it and merge, the others differ in their
//! program slot. Such a slot is an ordinary binding, so damage, static caches, viewport surfaces
//! and residency follow it as any other. A draw without a canvas texture takes the item's slot,
//! which holds Godot's defaults (white, and 1). Only reading programs have such slots.
//!
//! Texture units: the map is one more sampler of its program, after the program's own, in every
//! kind of draw. A program with no unit left for it is refused when it links.

use super::lower::TexRef;
use super::programs::{ProgramEntry, ProgramInfo};
use super::table_view::sampler_bits;
use super::*;
use crate::state::{CanvasMaps, CanvasTexture, ShaderMode};

/// The module's uniforms (`ITEM_SHADER_PRELUDE_NAMES` of the translator).
pub(super) const SPECULAR_MAP: &str = "GSW_SPECULAR_MAP";
pub(super) const SPECULAR_SHININESS: &str = "GSW_SPECULAR_SHININESS";

/// What a shader reads of the specular colour and shininess: `_prepare_canvas_texture` packs each
/// component truncated to 8 bits (rasterizer_canvas_gles3.cpp:2394-2397) and canvas.glsl unpacks
/// it with `unpackUnorm4x8`.
pub(super) fn packed_shading(value: [f32; 4]) -> [f32; 4] {
    value.map(|v| (f64::from(v) * 255.0).clamp(0.0, 255.0) as u8 as f32 / 255.0)
}

/// Whether a draw of `texture` with a white diffuse still differs from an untextured draw in what
/// SPECULAR_SHININESS or the lighting pass reads.
pub(super) fn shades(texture: &CanvasTexture, lighting: bool) -> bool {
    texture.maps.is_some_and(|m: CanvasMaps| {
        (lighting && m.normal.is_some())
            || m.specular.is_some()
            || packed_shading(m.specular_shininess) != [1.0; 4]
    })
}

/// The canvas texture behind `tex`, when it has one that draws with it.
pub(super) fn canvas_of(state: &ResolvedState, tex: TexRef) -> Option<(Id, &CanvasTexture)> {
    let id = match tex {
        TexRef::Wire(id) | TexRef::CanvasWhite(id) | TexRef::Preview { wire: id, .. } => id,
        TexRef::White => return None,
    };
    let texture = state.textures.get(&id)?;
    if texture.status != EntryStatus::Ok {
        return None;
    }
    Some((id, texture.canvas.as_ref()?))
}

/// Whether tiling still forces REPEAT on a draw with a map slot: tiling sets the batch's repeat,
/// which the canvas texture's own overrides (`_bind_canvas_texture`).
pub(super) fn tiling_repeats(state: &ResolvedState, tex: TexRef, force_repeat: bool) -> bool {
    force_repeat && canvas_of(state, tex).is_none_or(|(_, c)| c.repeat == Repeat::Default)
}

/// The canvas texture a draw of `tex` samples and the sampler its maps take: the draw's filter
/// and repeat, the canvas texture's own where set. `None` for a draw without a canvas texture.
pub(super) fn map_sampling(
    state: &ResolvedState,
    tex: TexRef,
    filter: Filter,
    repeat: Repeat,
    force_repeat: bool,
    mips: Option<super::mips::MipSampling>,
) -> Option<(Id, u32)> {
    let (id, canvas) = canvas_of(state, tex)?;
    let filter = if canvas.filter == Filter::Default {
        filter
    } else {
        canvas.filter
    };
    let repeat = if canvas.repeat == Repeat::Default {
        repeat
    } else {
        canvas.repeat
    };
    let forced = tiling_repeats(state, tex, force_repeat);
    Some((id, sampler_bits(filter, repeat, forced, mips)))
}

/// Whether the program of the code `hash` may read a draw's maps: a reading one, one unknown or
/// still linking (`needed` asks before the program is registered), or one refused for a missing
/// global, which may return in `apply`.
pub(super) fn may_read(
    programs: &HashMap<Hash, ProgramEntry, payloads::HashBuild>,
    gated: &HashMap<Hash, ProgramInfo, payloads::HashBuild>,
    hash: &Hash,
) -> bool {
    match programs.get(hash) {
        None => true,
        Some(ProgramEntry::Ready(info)) => info.maps,
        Some(ProgramEntry::Refused { .. }) => gated.get(hash).is_some_and(|info| info.maps),
    }
}

/// Whether the shader `sid` is a canvas_item one whose code `may_read` says reads maps.
pub(super) fn shader_reads(
    state: &ResolvedState,
    sid: Id,
    may_read: impl Fn(&Hash) -> bool,
) -> bool {
    state.shaders.get(&sid).is_some_and(|s| {
        s.mode == Some(ShaderMode::CanvasItem)
            && s.builtin.as_ref().is_none_or(|b| b.particles_animation)
            && s.hash.as_ref().is_some_and(may_read)
    })
}

impl Applier {
    /// Whether `it` draws with a material whose program may read the draw's maps.
    pub(super) fn item_reads_maps(&self, state: &ResolvedState, it: &Item) -> bool {
        Self::material_owner(state, it)
            .material
            .and_then(|m| state.materials.get(&m)?.shader)
            .is_some_and(|sid| {
                shader_reads(state, sid, |hash| {
                    may_read(&self.programs, &self.global_programs, hash)
                })
            })
    }

    /// Before an assembly: give each (canvas texture, sampler) that a reading program draws its
    /// binding slot, with its values, and release the ones nothing draws any more.
    pub(super) fn sync_map_bindings<const MODE: u8>(
        &mut self,
        state: &ResolvedState,
        payloads: &PayloadStore,
    ) {
        let reads = |info: &ProgramEntry| matches!(info, ProgramEntry::Ready(info) if info.maps);
        let reading = self.programs.values().any(reads);
        if !reading && self.map_bindings == 0 {
            return;
        }
        let mut wanted: Vec<BindingKey> = Vec::new();
        for a in self.attach.iter().filter(|_| reading) {
            let Some(base) = self.base_key(a.program) else {
                continue;
            };
            if !self.programs.get(&base.hash).is_some_and(reads) {
                continue;
            }
            let Some(rec) = self.items.get(&a.item) else {
                continue;
            };
            wanted.extend(rec.lowered.draws.iter().filter_map(|ld| {
                map_sampling(
                    state,
                    ld.tex,
                    a.filter,
                    a.repeat,
                    ld.force_repeat,
                    self.mips,
                )
                .map(|map| BindingKey {
                    map: Some(map),
                    ..base
                })
            }));
        }
        wanted.sort_unstable();
        wanted.dedup();
        self.map_bindings = wanted.len();
        let mut gone: Vec<(u32, BindingKey)> = self
            .binding_slots
            .iter()
            .filter(|(k, _)| k.map.is_some() && wanted.binary_search(k).is_err())
            .map(|(&key, &slot)| (slot, key))
            .collect();
        gone.sort_unstable_by_key(|(slot, _)| *slot);
        for (slot, key) in gone {
            self.release_binding(slot, key);
        }
        for key in wanted {
            if !self.binding_slots.contains_key(&key) {
                let slot = self.binding_slot(key);
                self.fill_binding::<MODE>(slot, key, state, payloads);
            }
        }
        self.stats.bindings = self.binding_slots.len() as u32;
        self.stats.bindings_changed = self.bindings_changed.len() as u32;
    }

    /// The key of the binding an attached item's `program` names, when it names one.
    pub(super) fn base_key(&self, program: u32) -> Option<BindingKey> {
        let slot = (program as usize).checked_sub(1)?;
        self.binding_keys.get(slot).copied().flatten()
    }

    /// What `binding_of` adds for a reading program: the map's wire texture and sampler bits,
    /// the shading, and the canvas texture they came from.
    pub(super) fn map_inputs(
        &self,
        state: &ResolvedState,
        key: &BindingKey,
        info: &ProgramInfo,
    ) -> Option<(Option<Id>, u32, [f32; 4], Option<Id>)> {
        if !info.maps {
            return None;
        }
        let (texture, sampler) = key.map.map_or((None, 0), |(id, bits)| (Some(id), bits));
        let maps = texture
            .and_then(|id| state.textures.get(&id))
            .and_then(|t| t.canvas.as_ref())
            .and_then(|c| c.maps);
        let shading = maps.map_or([1.0; 4], |m| packed_shading(m.specular_shininess));
        Some((maps.and_then(|m| m.specular), sampler, shading, texture))
    }
}

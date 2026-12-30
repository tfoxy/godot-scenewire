//! `canvas2d`: the levels below level 0 of the textures a draw samples with a mipmap filter.
//!
//! A texture gets them on the GPU when a draw first samples it that way, and keeps them while it
//! is resident. Nothing happens unless the payload store keeps lower levels, which only a granted
//! session turns on.

use super::*;
use crate::state::{Canvas2dGrant, MipmapBlend};
use gsw_canvas_draw_list::{downscale_factor, LevelFormat, Sampler};

/// The session's `canvas2d` sampling of mipmapped canvas textures (Godot's
/// `use_nearest_mipmap_filter` and `anisotropic_filtering_level`, which `gl_set_filter` reads).
#[derive(Clone, Copy, PartialEq, Debug)]
pub(super) struct MipSampling {
    blend: bool,
    anisotropy_log2: u32,
}

impl MipSampling {
    fn of(grant: &Canvas2dGrant) -> Self {
        MipSampling {
            blend: grant.mipmap_blend == MipmapBlend::Linear,
            anisotropy_log2: u32::from(grant.anisotropy.max(1)).ilog2(),
        }
    }

    /// The [`Sampler`] bits of a mipmap filter.
    pub(super) fn bits(self, anisotropic: bool) -> u32 {
        Sampler::MIPMAP
            | if self.blend {
                Sampler::MIPMAP_LINEAR
            } else {
                0
            }
            | if anisotropic {
                self.anisotropy_log2 << Sampler::ANISOTROPY_SHIFT
            } else {
                0
            }
    }
}

/// `bits` as texture `gpu` is sampled. The mipmap bits stay only where it has levels below level
/// 0 to sample, and then its levels are wanted. A texture without them, a viewport's picture and
/// a texture reduced on upload take the plain filter (the last one is counted as it settles).
pub(super) fn sampled_levels(
    resident: &IdMap<residency::Resident>,
    wanted: &mut IntegerIdSet,
    store: &PayloadStore,
    max_texture_side: u32,
    gpu: Id,
    bits: u32,
) -> u32 {
    if bits & Sampler::MIPMAP == 0 {
        return bits;
    }
    let plain = bits & !Sampler::LEVELS;
    let Some(r) = resident.get(&gpu).filter(|r| {
        r.kind == TextureKind::Image
            && r.mipmaps
            && (r.width > 1 || r.height > 1)
            // The source has no level below level 0.
            && !r
                .hash
                .and_then(|h| store.textures.get(&h))
                .is_some_and(|px| px.lower.looked && px.lower.len == 0)
    }) else {
        return plain;
    };
    wanted.insert(gpu);
    if downscale_factor(r.width, r.height, max_texture_side) > 1 {
        return plain;
    }
    bits
}

/// Whether a sampler of `binding` samples levels below level 0.
pub(super) fn samples_lower(binding: &Binding) -> bool {
    binding
        .samplers
        .iter()
        .any(|s| s.sampler & Sampler::MIPMAP != 0)
}

/// The textures whose lower levels are wanted, and the bodies being fetched again for them.
#[derive(Default)]
pub(super) struct LevelState {
    /// Textures a draw has sampled with a mipmap filter. One stays while its texture does, so
    /// new contents under the same id get their levels too.
    pub(super) wanted: IntegerIdSet,
    /// Bodies asked for, so that each is asked once while a wanted texture holds it.
    requested: HashSet<Hash, payloads::HashBuild>,
    /// Bodies asked for and not yet taken by the adapter.
    fetches: Vec<Hash>,
    /// Textures already counted as reduced on upload.
    reduced: IntegerIdSet,
}

/// What a wanted texture needs.
enum LevelStep<'s> {
    /// Its levels are queued or on the GPU, or there are none to have.
    Settled,
    /// The executor reduces it at upload: it has no chain that continues its level 0.
    Reduced,
    /// The store holds them: queue them.
    Upload(
        Hash,
        u32,
        u32,
        LevelFormat,
        &'s gsw_canvas_draw_list::SharedBytes,
    ),
    /// The store no longer holds them and the body can be fetched again.
    Fetch(Hash),
}

impl Applier {
    /// `canvas2d`: the session's grant, or `None` without it. With it a mipmap filter samples
    /// the levels below level 0 as the grant states. Call before the first apply. The grant's
    /// `mipmap_bias` is counted and not applied: Godot's canvas renderers apply none.
    pub fn set_canvas2d(&mut self, grant: Option<&Canvas2dGrant>) {
        self.mips = grant.map(MipSampling::of);
        self.lighting_enabled = grant.is_some_and(|g| g.version == 3);
        if grant.is_some_and(|g| g.mipmap_bias != 0.0) {
            self.note(ApplyShortcut::MipmapBiasIgnored.as_str(), 1);
        }
    }

    /// A draw samples texture `id` with a mipmap filter.
    pub fn want_levels(&mut self, id: Id) {
        self.levels.wanted.insert(id);
    }

    /// The bodies to fetch again for their lower levels, each handed out once.
    pub fn take_level_fetches(&mut self) -> Vec<Hash> {
        std::mem::take(&mut self.levels.fetches)
    }

    fn level_step<'s>(&self, id: Id, store: &'s PayloadStore) -> LevelStep<'s> {
        let Some(r) = self
            .resident
            .get(&id)
            .filter(|r| r.kind == TextureKind::Image)
        else {
            return LevelStep::Settled;
        };
        if !r.mipmaps
            || (r.width <= 1 && r.height <= 1)
            || self.list.texture_levels.contains_key(&id)
        {
            return LevelStep::Settled;
        }
        if downscale_factor(r.width, r.height, self.max_texture_side) > 1 {
            return LevelStep::Reduced;
        }
        let Some(hash) = r.hash else {
            return LevelStep::Settled;
        };
        let Some(px) = store.textures.get(&hash) else {
            return LevelStep::Fetch(hash);
        };
        // The source has no level below level 0: nothing a fetch could bring.
        if px.lower.looked && px.lower.len == 0 {
            return LevelStep::Settled;
        }
        if px.released {
            return LevelStep::Fetch(hash);
        }
        match (&px.lower.bytes, px.level_format()) {
            // The levels continue the level 0 on the GPU only when the body is the one it is from.
            (Some(bytes), Some(format))
                if px.format == r.format && (px.width, px.height) == (r.width, r.height) =>
            {
                LevelStep::Upload(hash, px.width, px.height, format, bytes)
            }
            // Decoded without the grant: a fetch brings them. An inline body cannot be fetched.
            (None, _) if px.refetchable => LevelStep::Fetch(hash),
            _ => LevelStep::Settled,
        }
    }

    /// Whether a wanted texture's levels are in the store and not yet queued: only a redraw
    /// queues them.
    pub(super) fn levels_ready(&self, store: &PayloadStore) -> bool {
        store.lower_levels()
            && self
                .levels
                .wanted
                .iter()
                .any(|&id| matches!(self.level_step(id, store), LevelStep::Upload(..)))
    }

    /// Before an execute: queue the lower levels the store holds for the wanted textures, and
    /// ask for the bodies it no longer holds. Until those arrive the texture has level 0 alone.
    pub fn settle_levels(&mut self, store: &PayloadStore) {
        if !store.lower_levels() {
            return;
        }
        if let Some(set) = &mut self.surfaces {
            set.drain_level_wants(&mut self.levels.wanted);
        }
        if self.levels.wanted.is_empty() && self.levels.requested.is_empty() {
            return;
        }
        let resident = &self.resident;
        let image = |id: &Id| {
            resident
                .get(id)
                .is_some_and(|r| r.kind == TextureKind::Image)
        };
        self.levels.wanted.retain(image);
        self.levels.reduced.retain(image);
        let mut wanted: Vec<Id> = self.levels.wanted.iter().copied().collect();
        wanted.sort_unstable();
        let mut queued = surfaces::IdSet::default();
        for &id in &wanted {
            match self.level_step(id, store) {
                LevelStep::Settled => {
                    // A body fetched again that queues nothing is released as any fetched body.
                    if let Some(hash) = self.resident.get(&id).and_then(|r| r.hash) {
                        if store.has_pixels(&hash) && self.levels.requested.remove(&hash) {
                            self.uploaded_hashes.insert(hash);
                        }
                    }
                }
                LevelStep::Reduced => {
                    if self.levels.reduced.insert(id) {
                        self.note(ApplyShortcut::TextureLevelsReduced.as_str(), 1);
                    }
                }
                LevelStep::Upload(hash, width, height, format, bytes) => {
                    let arena = self.sabotage.arena_upload;
                    if self
                        .list
                        .upload_levels(id, width, height, format, bytes, arena)
                    {
                        self.stats.texture_upload_bytes += bytes.len() as u64;
                        queued.insert(id);
                        // The pixels are released again after the draw, as after any upload.
                        self.uploaded_hashes.insert(hash);
                        self.levels.requested.remove(&hash);
                    }
                }
                LevelStep::Fetch(hash) => {
                    if self.levels.requested.insert(hash) {
                        self.levels.fetches.push(hash);
                    } else if store.has_pixels(&hash) {
                        // It came back still unlooked (transcoded before the grant was set):
                        // release it as any fetched body.
                        self.uploaded_hashes.insert(hash);
                    }
                }
            }
        }
        // The screen follows from the executor's texture revision; a surface has to be ordered.
        if let Some(set) = self.surfaces.as_mut().filter(|_| !queued.is_empty()) {
            set.render_again(&queued, &self.surface_aliases);
        }
        if !self.levels.requested.is_empty() {
            let held: HashSet<Hash, payloads::HashBuild> = wanted
                .iter()
                .filter_map(|id| self.resident.get(id).and_then(|r| r.hash))
                .collect();
            self.levels.requested.retain(|h| held.contains(h));
            self.levels.fetches.retain(|h| held.contains(h));
        }
    }

    /// A session without the grant keeps no levels: a texture inherited with them leaves
    /// residency, so that the first apply uploads its level 0 alone. Call after the
    /// inheritance, before that apply.
    pub fn drop_inherited_levels(&mut self) {
        let ids: Vec<Id> = self.list.texture_levels.keys().copied().collect();
        self.levels = LevelState::default();
        self.drop_residents(ids);
    }

    /// The GPU bytes of the levels below level 0, queued or uploaded.
    pub fn gpu_level_bytes(&self) -> u64 {
        self.list.texture_levels.values().sum()
    }

    /// A lost context holds no levels, and a fetch asked before it may never be answered.
    pub(super) fn forget_levels_on_gpu(&mut self) {
        self.list.texture_levels.clear();
        self.levels.requested.clear();
        self.levels.fetches.clear();
    }
}

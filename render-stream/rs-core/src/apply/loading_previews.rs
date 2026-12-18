//! Client presentation textures. CPU records outlive GPU substitutes so a later refetch can
//! reuse a preview; full payloads alone satisfy residency and static-cache resource watches.
use super::*;
use crate::meta::{LoadingPreview, PreviewRegion};
use gsw_canvas_draw_list::opacity::Opacity;
use std::sync::Arc;

pub(super) type GpuPreviews = HashMap<(Hash, Option<PreviewRegion>, [u32; 2]), PreviewTexture>;

#[derive(Clone)]
pub(super) struct PreviewTexture {
    pub id: Id,
    pub preview: Arc<LoadingPreview>,
    pub opacity: Arc<Opacity>,
    pub logical_size: [u32; 2],
}

/// Resolve the same one-hop diffuse/proxy chain used by pending-image classification.
pub(super) fn image_id(state: &ResolvedState, wire: Id) -> Option<Id> {
    let mut t = state.textures.get(&wire)?;
    if t.status != EntryStatus::Ok {
        return None;
    }
    if t.kind == TextureKind::Canvas {
        t = state.textures.get(&t.canvas.as_ref()?.diffuse?)?;
        if t.status != EntryStatus::Ok {
            return None;
        }
    }
    if t.kind == TextureKind::Proxy {
        t = state.textures.get(&t.target?)?;
    }
    (t.status == EntryStatus::Ok && t.kind == TextureKind::Image).then_some(t.id)
}

impl Applier {
    pub(super) fn retire_preview_collisions(&mut self, state: &ResolvedState) {
        let keys: Vec<_> = self
            .preview_gpu
            .iter()
            .filter(|(_, p)| state.textures.contains_key(&p.id))
            .map(|(key, _)| *key)
            .collect();
        for key in keys {
            let p = self.preview_gpu.remove(&key).unwrap();
            self.list.free_texture(p.id);
            self.restore_resized.extend(
                state
                    .textures
                    .values()
                    .filter(|t| t.hash == Some(key.0))
                    .map(|t| t.id),
            );
            self.opacity_changed();
        }
    }

    pub(super) fn page_preview_gpu(&self, state: &ResolvedState, wire: Id) -> Option<Id> {
        page_gpu(state, &self.resident, &self.preview_gpu, wire)
    }

    pub(super) fn sync_previews(&mut self, state: &ResolvedState, store: &PayloadStore) -> Vec<Id> {
        let mut sizes: HashMap<Hash, HashSet<[u32; 2]>> = HashMap::new();
        for t in state.textures.values() {
            if t.kind != TextureKind::Image
                || t.status != EntryStatus::Ok
                || self.resident.get(&t.id).is_some_and(|r| bindable(r.kind))
                || pending_image(state, t.id, &self.delivery, &self.kept, store).is_none()
            {
                continue;
            }
            let Some(hash) = t.hash else {
                continue;
            };
            let logical_size = t.logical_size().map(|n| n.max(1) as u32);
            sizes.entry(hash).or_default().insert(logical_size);
        }
        let mut wanted = HashMap::new();
        for (&(hash, region), p) in &self.loading_previews {
            let Some(logical_sizes) = sizes.get(&hash) else {
                continue;
            };
            for &logical_size in logical_sizes {
                if region.is_some_and(|r| !region_inside(r, logical_size)) {
                    continue;
                }
                wanted.insert((hash, region, logical_size), (p.clone(), logical_size));
            }
        }
        let mut changed = HashSet::new();
        let mut gone: Vec<_> = self
            .preview_gpu
            .iter()
            .filter_map(|(key, old)| {
                let same = wanted.get(key).is_some_and(|(p, size)| {
                    Arc::ptr_eq(p, &old.preview) && *size == old.logical_size
                });
                (!same).then_some(*key)
            })
            .collect();
        gone.sort_unstable();
        for key in gone {
            let old = self.preview_gpu.remove(&key).unwrap();
            self.list.free_texture(old.id);
            changed.insert(key.0);
        }
        let mut keys: Vec<_> = wanted.keys().copied().collect();
        keys.sort_unstable();
        for key in keys {
            if self.preview_gpu.contains_key(&key) {
                continue;
            }
            let (preview, logical_size) = wanted.remove(&key).unwrap();
            let id = self.static_id(state, true);
            let px = payloads::texture_rgba8("RGBA8", preview.width, preview.height, &preview.rgba)
                .expect("validated loading preview");
            upload_pixels(&mut self.list, id, &px, self.sabotage.arena_upload);
            self.list
                .set_texture_size(id, logical_size[0], logical_size[1]);
            let opacity = Arc::new(Opacity::from_rgba8(
                preview.width,
                preview.height,
                &preview.rgba,
            ));
            self.preview_gpu.insert(
                key,
                PreviewTexture {
                    id,
                    preview,
                    opacity,
                    logical_size,
                },
            );
            changed.insert(key.0);
        }
        self.preview_applied_revision = self.loading_preview_revision;
        if changed.is_empty() {
            return Vec::new();
        }
        self.opacity_changed();
        self.surfaces_rebuild = true;
        let mut ids: Vec<_> = state
            .textures
            .values()
            .filter(|t| t.hash.is_some_and(|h| changed.contains(&h)))
            .map(|t| t.id)
            .collect();
        ids.sort_unstable();
        ids
    }
}

/// Region coordinates belong to each drawing entry's logical pixels, even for a shared hash.
pub(super) fn region_inside(r: PreviewRegion, size: [u32; 2]) -> bool {
    u64::from(r[0]) + u64::from(r[2]) <= u64::from(size[0])
        && u64::from(r[1]) + u64::from(r[3]) <= u64::from(size[1])
}

pub(super) fn page_gpu(
    state: &ResolvedState,
    resident: &IdMap<residency::Resident>,
    previews: &GpuPreviews,
    wire: Id,
) -> Option<Id> {
    let id = image_id(state, wire)?;
    if resident.get(&id).is_some_and(|r| bindable(r.kind)) {
        return None;
    }
    let t = state.textures.get(&id)?;
    previews
        .get(&(t.hash?, None, t.logical_size().map(|n| n.max(1) as u32)))
        .map(|p| p.id)
}

impl Applier {
    /// Enable offline text identity. Forces assembly on census applies so changes in any
    /// atlas user's commands are reflected even when the text geometry stays cached.
    pub fn set_census_text(&mut self, enabled: bool) {
        if self.census_text != enabled {
            self.census_text = enabled;
            self.force_walk = true;
            if !enabled {
                for rec in self.items.values_mut() {
                    for d in &mut rec.lowered.draws {
                        if d.text == lower::TextKind::Glyph {
                            d.text = lower::TextKind::None;
                        }
                    }
                }
            }
        }
    }

    /// Read-only advisory image store; full payload delivery remains unchanged.
    pub fn loading_preview(&self, hash: &Hash) -> Option<&crate::meta::LoadingPreview> {
        self.loading_preview_region(hash, None)
    }

    /// Lookup an exact region key, or the page when `region` is `None`.
    pub fn loading_preview_region(&self, hash: &Hash, region: Option<crate::meta::PreviewRegion>) -> Option<&crate::meta::LoadingPreview> {
        self.loading_previews.get(&(*hash, region)).map(std::sync::Arc::as_ref)
    }

    /// Changes on insertion, replacement or removal, independently of drawing.
    pub fn loading_preview_revision(&self) -> u64 {
        self.loading_preview_revision
    }

    /// Call after accepting a preview, transaction or unhint, even before the next draw.
    /// The same validator tracks name removals for the lifetime of this preview store.
    pub fn accept_loading_previews(&mut self, v: &crate::validate::Validator, accepted: crate::validate::Accepted) {
        if let crate::validate::Accepted::LoadingPreview { .. } = accepted {
            let p = v.loading_preview().expect("accepted preview");
            self.loading_previews.insert((p.hash, p.region), std::sync::Arc::new(p.clone()));
            // Check the new entry on the next prune even if the validator removed no names.
            self.loading_previews_pruned_at = None;
            self.loading_preview_revision = self.loading_preview_revision.wrapping_add(1);
        }
        if matches!(accepted, crate::validate::Accepted::Transaction | crate::validate::Accepted::ResourceUnhint { .. }) {
            self.prune_loading_previews(v);
        }
    }

    /// Carry advisory CPU pixels across a rebuild, independently of GPU residency.
    /// Prune against current names because the old applier may predate accepted transactions.
    pub fn inherit_loading_previews(&mut self, old: &mut Applier, v: &crate::validate::Validator) {
        self.carry_loading_previews(old);
        self.prune_loading_previews(v);
    }

    pub(super) fn carry_loading_previews(&mut self, old: &mut Applier) {
        self.loading_previews = std::mem::take(&mut old.loading_previews);
        self.loading_preview_revision = old.loading_preview_revision;
        self.loading_previews_pruned_at = None;
    }

    fn prune_loading_previews(&mut self, v: &crate::validate::Validator) {
        let removals = v.preview_name_removals();
        if self.loading_previews_pruned_at == Some(removals) {
            return;
        }
        self.loading_previews_pruned_at = Some(removals);
        if !self.loading_previews.is_empty() {
            let before = self.loading_previews.len();
            self.loading_previews.retain(|(h, _), _| v.preview_named(h));
            if self.loading_previews.len() != before {
                self.loading_preview_revision = self.loading_preview_revision.wrapping_add(1);
            }
        }
    }
}

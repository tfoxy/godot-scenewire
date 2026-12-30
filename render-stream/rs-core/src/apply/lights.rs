use super::geom::{self, Rect, Xform};
use crate::state::{Id, Light, LightBlend};
use gsw_canvas_draw_list::{LightBlend as Blend, PointLight};

#[derive(Clone, Copy, Debug, PartialEq)]
pub(super) struct Candidate {
    pub id: Id,
    pub rect: Rect,
    pub record: PointLight,
    mask: u32,
    z: [i32; 2],
}

pub(super) fn for_canvas<'a>(
    lights: impl Iterator<Item = &'a Light>,
    viewport: Rect,
    layer: i64,
    drawn: Xform,
    mut transform: impl FnMut(Id) -> Option<Xform>,
    mut size: impl FnMut(Id) -> Option<[f32; 2]>,
) -> Vec<Candidate> {
    // The viewport and canvas lists are each prepended in the engine, restoring
    // attachment order before the renderer assigns its 256 uniform slots.
    let mut visible = Vec::new();
    for light in lights {
        if !within(layer, light.layers) {
            continue;
        }
        let Some(own) = transform(light.canvas) else {
            continue;
        };
        let Some([width, height]) = size(light.texture) else {
            continue;
        };
        let [a, b, c, d, x, y, r, g, blue, alpha, energy, height_px, scale, dx, dy] = light.floats;
        let (w, h) = (width * scale, height * scale);
        let local = [dx - w * 0.5, dy - h * 0.5, w, h];
        let xf = geom::mul(&own, &[a, b, c, d, x, y]);
        let rect = geom::xform_rect(&xf, &local);
        if !geom::intersects(&viewport, &rect) {
            continue;
        }
        let uv_to_target = geom::mul(&xf, &[w, 0., 0., h, local[0], local[1]]);
        // RD uses the drawn canvas here, even when a different one owns the texture.
        let [px, py] = geom::xform_point(&drawn, [x, y]);
        let length = |x: f32, y: f32| (x * x + y * y).sqrt();
        let z = height_px * (length(drawn[0], drawn[1]) + length(drawn[2], drawn[3])) * 0.5;
        let candidate = Candidate {
            id: light.id,
            mask: light.item_mask,
            z: light.z,
            rect,
            record: PointLight {
                texture: light.texture,
                texture_matrix: geom::affine_inverse(&uv_to_target),
                position: [px, py, z],
                color: [r, g, blue, alpha],
                energy,
                blend: match light.blend {
                    LightBlend::Add => Blend::Add,
                    LightBlend::Sub => Blend::Sub,
                    LightBlend::Mix => Blend::Mix,
                },
            },
        };
        visible.push((light.order, candidate));
    }
    visible.sort_unstable_by_key(|entry| entry.0);
    visible.into_iter().take(256).map(|(_, c)| c).collect()
}

fn within(value: i64, [min, max]: [i32; 2]) -> bool {
    (i64::from(min)..=i64::from(max)).contains(&value)
}

/// The engine intersects the whole item before clipping, once for all its commands.
pub(super) fn choose(candidates: &[Candidate], mask: u32, z: i64, rect: Rect) -> Vec<u32> {
    candidates
        .iter()
        .enumerate()
        .filter(|(_, c)| c.mask & mask != 0 && within(z, c.z) && geom::intersects(&rect, &c.rect))
        .take(15)
        .map(|(index, _)| index as u32)
        .collect()
}

use super::{
    lower, maps, mips, mul4,
    residency::Resident,
    table_view::{bindable, proxy_hop},
    Applier, IdMap,
};
use crate::state::{ResolvedState, TextureKind};
use gsw_canvas_draw_list::{DrawLighting, ItemLighting, Sampler, DRAW_LOWER_LEVELS};

fn available(state: &ResolvedState, resident: &IdMap<Resident>, id: Id) -> Option<Id> {
    let gpu = proxy_hop(state, id);
    resident.get(&gpu).filter(|r| bindable(r.kind)).map(|_| gpu)
}

pub(super) fn facts(
    state: &ResolvedState,
    resident: &IdMap<Resident>,
    draw: &lower::LDraw,
) -> DrawLighting {
    let mut facts = DrawLighting {
        normal_sign: draw.normal_sign.map(|sign| sign as f32),
        transpose: draw.transpose,
        ..DrawLighting::default()
    };
    if let Some(m) = maps::canvas_of(state, draw.tex).and_then(|(_, ct)| ct.maps) {
        let map = |id: Option<Id>| {
            id.and_then(|id| available(state, resident, id))
                .unwrap_or(0)
        };
        facts.normal_map = map(m.normal);
        facts.specular_map = map(m.specular);
        facts.specular_shininess = m.specular_shininess;
    }
    facts
}

use std::collections::{BTreeSet, HashMap};

struct Entry {
    rect: Rect,
    z: i32,
    baked: Option<Id>,
    // Draw table index and the corresponding command, absent for synthesized quads.
    draws: Vec<(usize, Option<usize>)>,
}

// A white diffuse uses the item's sampler until a light selects its maps.
// Selection can change without assembly, including when the last light leaves.
struct WhiteSampler {
    unlit: u32,
    lower: u32,
    filter: crate::state::Filter,
    repeat: crate::state::Repeat,
}

#[derive(Default)]
pub(super) struct Index {
    white_samplers: HashMap<usize, WhiteSampler>,
    target: [u32; 2],
    entries: IdMap<Entry>,
    cells: HashMap<(i32, i32), BTreeSet<Id>>,
    pub(super) sets: IdMap<(u32, Vec<Candidate>)>,
    pub(super) moved: BTreeSet<Id>,
    surface_sizes: IdMap<Option<[f32; 2]>>,
    #[cfg(test)]
    pub(super) choices: usize,
}

// Clamp the outer buckets rather than clipping the rectangles: the selection
// intersection can itself be outside the viewport. Bound bucket count even
// for custom rectangles that dwarf the target.
fn cells([x, y, w, h]: Rect, [width, height]: [u32; 2]) -> impl Iterator<Item = (i32, i32)> {
    let axis = |lo: f32, hi: f32, size: u32| {
        let last = size.saturating_sub(1) / 64;
        let tile = |v: f32| ((v / 64.).floor() as u32).min(last) as i32;
        tile(lo)..=tile(hi)
    };
    let columns = axis(x, x + w, width);
    axis(y, y + h, height).flat_map(move |j| columns.clone().map(move |i| (i, j)))
}

impl Index {
    fn place(&mut self, id: Id, rect: Rect) {
        let Some(entry) = self.entries.get_mut(&id) else {
            return;
        };
        if rect == entry.rect {
            return;
        }
        for tile in cells(entry.rect, self.target) {
            if let Some(ids) = self.cells.get_mut(&tile) {
                ids.remove(&id);
            }
        }
        entry.rect = rect;
        for tile in cells(rect, self.target) {
            self.cells.entry(tile).or_default().insert(id);
        }
    }

    fn query(&self, rect: Rect, changed: &mut BTreeSet<Id>) {
        for tile in cells(rect, self.target) {
            if let Some(ids) = self.cells.get(&tile) {
                changed.extend(
                    ids.iter()
                        .copied()
                        .filter(|id| geom::intersects(&self.entries[id].rect, &rect)),
                );
            }
        }
    }
}

impl Applier {
    // Built from the existing packed table, including when the first light
    // arrives after assembly. Never revisit the tree or re-lower commands.
    fn index_lighting(&mut self) {
        let mut owners = IdMap::default();
        let index = &mut self.light_index;
        index.target = [self.viewport.width, self.viewport.height];
        index.entries.clear();
        index.cells.clear();
        index.white_samplers.clear();
        for (at, a) in self.attach.iter().enumerate() {
            let Some(rec) = self.items.get(&a.item) else {
                continue;
            };
            if !a.emit || rec.unshaded || self.static_render.bakes.contains_key(&a.item) {
                continue;
            }
            for slot in rec.rows() {
                owners.insert(slot, at);
            }
            let it = &rec.key;
            let rect = if a.canvas_group.is_some() || a.synth {
                a.global_rect
            } else {
                geom::xform_rect(
                    &rec.draw_xform,
                    if it.custom_rect {
                        &it.custom_rect_rect
                    } else {
                        &rec.lowered.rect
                    },
                )
            };
            index.entries.insert(
                a.item,
                Entry {
                    rect,
                    z: a.z.1,
                    baked: None,
                    draws: Vec::new(),
                },
            );
            for cell in cells(rect, index.target) {
                index.cells.entry(cell).or_default().insert(a.item);
            }
        }
        for (&root, bake) in &self.static_render.bakes {
            for id in &bake.members {
                let Some((rect, z, owner)) = self.items.get(id).and_then(|rec| rec.baked_region)
                else {
                    continue;
                };
                if root != owner {
                    continue;
                }
                index.entries.insert(
                    *id,
                    Entry {
                        rect,
                        z,
                        baked: Some(root),
                        draws: Vec::new(),
                    },
                );
                for cell in cells(rect, index.target) {
                    index.cells.entry(cell).or_default().insert(*id);
                }
            }
        }
        for (i, row) in self.list.item_lighting.iter_mut().enumerate() {
            if !row.lights.is_empty() && !owners.contains_key(&(i as u32)) {
                *row = ItemLighting::default();
                self.list.dirty.item_lighting.add(i as u32, i as u32 + 1);
            }
        }
        for (i, d) in self.list.draws.iter().enumerate() {
            if d.index_count == 0
                || d.flags
                    & (gsw_canvas_draw_list::DRAW_GROUP_CLIP
                        | gsw_canvas_draw_list::DRAW_GROUP_COMPOSITE)
                    != 0
            {
                continue;
            }
            let vertex = self.list.indices[d.first_index as usize];
            let Some(&at) = owners.get(&self.list.vertices[vertex as usize].item) else {
                continue;
            };
            let a = &self.attach[at];
            let id = a.item;
            let rec = &self.items[&id];
            let entry = index.entries.get_mut(&id).unwrap();
            let from = entry.draws.last().and_then(|d| d.1).map_or(0, |n| n + 1);
            // Unavailable images can leave gaps between emitted commands.
            let command = rec
                .lowered
                .draws
                .iter()
                .enumerate()
                .skip(from)
                .find_map(|(k, ld)| {
                    (ld.index_count != 0
                        && rec.vstart + rec.lowered.idx[ld.first_index as usize] == vertex)
                        .then_some(k)
                });
            if command
                .is_some_and(|k| matches!(rec.lowered.draws[k].tex, lower::TexRef::CanvasWhite(_)))
            {
                index.white_samplers.insert(
                    i,
                    WhiteSampler {
                        unlit: d.sampler,
                        lower: d.flags & DRAW_LOWER_LEVELS,
                        filter: a.filter,
                        repeat: a.repeat,
                    },
                );
            }
            entry.draws.push((i, command));
        }
    }

    fn select_rows(
        &mut self,
        state: &ResolvedState,
        id: Id,
        canvas: Xform,
        payloads: &super::PayloadStore,
    ) {
        let rec = &self.items[&id];
        let entry = &self.light_index.entries[&id];
        let (base, candidates) = &self.light_index.sets[&rec.canvas];
        let it = &rec.key;
        #[cfg(test)]
        {
            self.light_index.choices += 1;
        }
        let mut picked = choose(candidates, it.light_mask, i64::from(entry.z), entry.rect);
        for i in &mut picked {
            *i += base;
        }
        if let Some(root) = entry.baked {
            let old = self.static_render.bakes[&root]
                .lighting
                .get(&id)
                .into_iter()
                .flatten()
                .copied();
            let next = picked.iter().map(|&i| {
                (
                    candidates[(i - base) as usize].id,
                    self.list.lights[i as usize],
                )
            });
            if !old.eq(next) {
                self.static_cache
                    .invalidate(root, super::static_cache::InvalidationReason::Payload);
                self.static_render.environment_invalidated = true;
            }
            return;
        }
        let lit = !picked.is_empty();
        let list = &mut self.list;
        let local = geom::mul(&geom::affine_inverse(&canvas), &rec.draw_xform);
        let tint = super::table_view::canvas_modulate(
            state,
            rec.canvas,
            self.sabotage.ignore_canvas_modulate,
        );
        let own = self
            .tweens
            .display
            .get(&id)
            .filter(|_| !(self.ov_sabotage.frozen_still_applies && self.frozen.contains_key(&id)))
            .map_or(rec.self_modulate, |d| d.self_modulate);
        let basis = rec.lowered.draws.first().map_or(IDENTITY, |d| d.basis);
        for ([a, b, c, d], slot) in
            std::iter::once((basis, rec.row)).chain(rec.extra_rows.iter().copied())
        {
            let row = if lit {
                let [a, b, c, d, _, _] = geom::mul(&local, &[a, b, c, d, 0., 0.]);
                ItemLighting {
                    lights: picked.clone(),
                    modulate: mul4(rec.child_modulate, own),
                    canvas_tint: tint,
                    item_transform: [a, b, c, d],
                    canvas_transform: [canvas[0], canvas[1], canvas[2], canvas[3]],
                }
            } else {
                ItemLighting::default()
            };
            if list.item_lighting[slot as usize] != row {
                list.item_lighting[slot as usize] = row;
                list.dirty.item_lighting.add(slot, slot + 1);
            }
        }
        for &(i, command) in &entry.draws {
            let next = lit.then(|| {
                command.map_or_else(DrawLighting::default, |k| {
                    facts(state, &self.resident, &rec.lowered.draws[k])
                })
            });
            if let (Some(k), Some(saved)) = (command, self.light_index.white_samplers.get(&i)) {
                let draw = &mut list.draws[i];
                let maps = next.filter(|f| f.normal_map != 0 || f.specular_map != 0);
                let sampler = maps
                    .and_then(|facts| {
                        let ld = &rec.lowered.draws[k];
                        let (_, bits) = maps::map_sampling(
                            state,
                            ld.tex,
                            saved.filter,
                            saved.repeat,
                            ld.force_repeat,
                            self.mips,
                        )?;
                        // The maps share a sampler. The executor falls back to level zero
                        // for each texture that has no lower levels of its own.
                        let mut sampler = bits & !Sampler::LEVELS;
                        for map in [facts.normal_map, facts.specular_map] {
                            if map != 0 {
                                sampler |= mips::sampled_levels(
                                    &self.resident,
                                    &mut self.levels.wanted,
                                    payloads,
                                    self.max_texture_side,
                                    map,
                                    bits,
                                );
                            }
                        }
                        Some(sampler)
                    })
                    .unwrap_or(saved.unlit);
                let lower = if sampler & Sampler::MIPMAP != 0 {
                    DRAW_LOWER_LEVELS
                } else {
                    saved.lower
                };
                if draw.sampler != sampler || draw.flags & DRAW_LOWER_LEVELS != lower {
                    draw.sampler = sampler;
                    draw.flags = (draw.flags & !DRAW_LOWER_LEVELS) | lower;
                    list.dirty.draws = true;
                    self.expected_calls = None;
                }
            }
            if list.draw_lighting[i].is_some() != lit {
                self.lit_usage
                    .select(&list.draws[i], lit, &self.binding_keys, &self.lit_registry);
            }
            if list.draw_lighting[i] != next {
                list.draw_lighting[i] = next;
                list.dirty.draws = true;
                self.expected_calls = None;
            }
        }
    }
    // Viewport dimensions are not item or texture deltas.
    pub(super) fn light_resized(&self, state: &ResolvedState) -> bool {
        self.light_index
            .surface_sizes
            .iter()
            .any(|(&id, &size)| self.light_size(state, id) != size)
    }

    fn light_size(&self, state: &ResolvedState, texture: Id) -> Option<[f32; 2]> {
        let id = available(state, &self.resident, texture)?;
        let t = state.textures.get(&id)?;
        Some(match t.kind {
            TextureKind::Placeholder => [4.; 2],
            TextureKind::Viewport => state
                .viewports
                .get(&t.viewport?)
                .filter(|v| v.active && v.size[0] > 1 && v.size[1] > 1)?
                .size
                .map(|v| v.max(1) as f32),
            _ => t.logical_size().map(|v| v as f32),
        })
    }

    /// Recover the wire id for an executor diagnostic. Static passes copy the
    /// root's record indices. Viewports have independent candidate tables.
    pub fn light_id(&self, surface: u32, record: u32) -> Option<Id> {
        let owner = self
            .surfaces
            .as_ref()
            .and_then(|set| set.applier(surface))
            .unwrap_or(self);
        owner
            .light_index
            .sets
            .values()
            .find_map(|(base, set)| set.get(record.checked_sub(*base)? as usize).map(|c| c.id))
    }

    /// Build in the target's coordinates. A surface has its own attachment set and
    /// transforms, even for a canvas which the root also holds.
    pub(super) fn write_lighting(
        &mut self,
        state: &ResolvedState,
        assembled: bool,
        maps_changed: bool,
        payloads: &super::PayloadStore,
    ) {
        if state.lights.is_empty() && self.list.item_lighting.is_empty() {
            return;
        }
        self.write_builtin_programs();
        self.light_index.surface_sizes.clear();
        if !state.viewports.is_empty() {
            for light in state.lights.values() {
                if state
                    .textures
                    .get(&proxy_hop(state, light.texture))
                    .is_some_and(|t| t.kind == TextureKind::Viewport)
                {
                    let size = self.light_size(state, light.texture);
                    self.light_index.surface_sizes.insert(light.texture, size);
                }
            }
        }
        let vp = self.viewport;
        let viewport = [0., 0., vp.width as f32, vp.height as f32];
        let mut views = IdMap::default();
        if let Some(surface) = &self.surface {
            for row in &surface.rows {
                views.insert(
                    row.canvas,
                    (row.layer, geom::mul(&vp.global_xform, &row.xform)),
                );
            }
        } else {
            for canvas in state.canvases.values().filter(|c| c.attached) {
                views.insert(
                    canvas.id,
                    (canvas.layer, geom::mul(&vp.global_xform, &canvas.xform)),
                );
            }
        }
        let mut records = Vec::new();
        let mut sets = IdMap::default();
        let mut ids: Vec<_> = views.keys().copied().collect();
        ids.sort_unstable();
        for id in ids {
            let (layer, drawn) = views[&id];
            let candidates = for_canvas(
                state.lights.values(),
                viewport,
                layer,
                drawn,
                |own| views.get(&own).map(|v| v.1),
                |texture| self.light_size(state, texture),
            );
            let base = records.len() as u32;
            records.extend(candidates.iter().map(|c| PointLight {
                texture: proxy_hop(state, c.record.texture),
                ..c.record
            }));
            sets.insert(id, (base, candidates));
        }
        self.cover_unswap();
        let first =
            self.list.item_lighting.is_empty() || self.light_index.target != [vp.width, vp.height];
        if !assembled && (first || records.is_empty()) {
            for (&i, saved) in &self.light_index.white_samplers {
                let draw = &mut self.list.draws[i];
                draw.sampler = saved.unlit;
                draw.flags = (draw.flags & !DRAW_LOWER_LEVELS) | saved.lower;
            }
        }
        let mut changed = std::mem::take(&mut self.light_index.moved);
        if !records.is_empty() {
            if assembled || first {
                self.index_lighting();
                changed.extend(self.light_index.entries.keys().copied());
            } else {
                for &id in &changed {
                    if let Some(rec) = self.items.get(&id) {
                        let it = &rec.key;
                        let local = if it.custom_rect {
                            &it.custom_rect_rect
                        } else {
                            &rec.lowered.rect
                        };
                        self.light_index
                            .place(id, geom::xform_rect(&rec.draw_xform, local));
                    }
                }
                if maps_changed {
                    changed.extend(self.light_index.entries.keys().copied());
                }
                for (id, (base, next)) in &sets {
                    let Some((prev_base, prev)) = self.light_index.sets.get(id) else {
                        continue;
                    };
                    for k in 0..prev.len().max(next.len()) {
                        let (old, new) = (prev.get(k), next.get(k));
                        if base != prev_base || old != new {
                            for c in old.into_iter().chain(new) {
                                self.light_index.query(c.rect, &mut changed);
                            }
                        }
                    }
                }
            }
        }
        self.light_index.sets = sets;
        let list = &mut self.list;
        for (i, record) in records.iter().enumerate() {
            if list.lights.get(i) != Some(record) {
                list.dirty.lights.add(i as u32, i as u32 + 1);
            }
        }
        let had_lights = !list.lights.is_empty();
        list.lights = records;
        if assembled || first || list.lights.is_empty() {
            self.lit_usage.reset_slots();
        }
        if list.lights.is_empty() {
            for (&root, bake) in &self.static_render.bakes {
                if !bake.lighting.is_empty() {
                    self.static_cache
                        .invalidate(root, super::static_cache::InvalidationReason::Payload);
                    self.static_render.environment_invalidated = true;
                }
            }
            let sizes = std::mem::take(&mut self.light_index.surface_sizes);
            self.light_index = Index {
                surface_sizes: sizes,
                ..Index::default()
            };
            if had_lights || !list.item_lighting.is_empty() || !list.draw_lighting.is_empty() {
                list.item_lighting.clear();
                list.draw_lighting.clear();
                list.dirty.draws = true;
                self.expected_calls = None;
            }
            self.refresh_lit_slots(state, payloads);
            return;
        }
        if assembled || first {
            let old_len = list.item_lighting.len();
            list.item_lighting
                .resize(list.items.len(), ItemLighting::default());
            if old_len < list.items.len() {
                list.dirty
                    .item_lighting
                    .add(old_len as u32, list.items.len() as u32);
            }
            if list.draw_lighting.iter().any(Option::is_some) {
                list.dirty.draws = true;
                self.expected_calls = None;
            }
            list.draw_lighting.clear();
            list.draw_lighting.resize(list.draws.len(), None);
        }
        for id in changed {
            if self.light_index.entries.contains_key(&id) {
                self.select_rows(state, id, views[&self.items[&id].canvas].1, payloads);
            }
        }
        self.refresh_lit_slots(state, payloads);
    }
}

pub(super) const IDENTITY: [f32; 4] = [1., 0., 0., 1.];

pub(super) fn basis(xf: Option<Xform>) -> [f32; 4] {
    let Some([x, y, z, w, _, _]) = xf else {
        return IDENTITY;
    };
    let normalize = |x: f32, y: f32| {
        let len = x.hypot(y);
        if len > 0. {
            [x / len, y / len]
        } else {
            [0.; 2]
        }
    };
    let [x, y] = normalize(x, y);
    let [z, w] = normalize(z, w);
    [x, y, z, w]
}

#[cfg(test)]
mod tests {
    use super::*;
    use geom::IDENTITY;

    const VIEW: Rect = [0., 0., 128., 128.];
    const ITEM: Rect = [30., 30., 4., 4.];

    fn light(id: Id) -> Light {
        Light {
            id,
            canvas: 1,
            order: u64::from(id),
            blend: LightBlend::Mix,
            item_mask: 1,
            z: [-3, 5],
            layers: [-4, 6],
            texture: 9,
            floats: [
                1., 0., 0., 1., 32., 32., 0.5, 1., 0., 0.25, 3., 4., 1., 0., 0.,
            ],
        }
    }

    fn canvas(lights: &[Light], layer: i64) -> Vec<Candidate> {
        for_canvas(
            lights.iter(),
            VIEW,
            layer,
            IDENTITY,
            |id| (id == 1).then_some(IDENTITY),
            |_| Some([8., 4.]),
        )
    }

    #[test]
    fn light_tiles_bound_large_queries_and_preserve_edge_intersections() {
        let target = [1920, 1080];
        let mut index = Index {
            target,
            ..Default::default()
        };
        let count = cells([0., 0., 6500., 6500.], index.target).count();
        assert!(count <= 510, "tiles visited: {count}");
        let [w, h] = target.map(|v| v as f32);
        for (id, [x, y]) in [[-20., 50.], [w + 10., 50.], [50., -20.], [50., h + 10.]]
            .into_iter()
            .enumerate()
        {
            let id = id as Id;
            index.entries.insert(
                id,
                Entry {
                    rect: [0.; 4],
                    z: 0,
                    baked: None,
                    draws: vec![],
                },
            );
            index.place(id, [x, y, 8., 8.]);
            let mut changed = BTreeSet::new();
            index.query([x - 32., y - 32., 64., 64.], &mut changed);
            assert!(changed.contains(&id));
        }
    }

    #[test]
    fn canvas_limit_precedes_item_culling_but_follows_view_and_layer() {
        let mut lights: Vec<_> = (1..=257).rev().map(light).collect();
        for l in &mut lights[1..] {
            l.floats[4] = 80.;
        }
        let visible = canvas(&lights, 0);
        assert_eq!(visible.len(), 256);
        assert_eq!(visible[255].id, 256);
        assert!(choose(&visible, 1, 0, ITEM).is_empty());

        for l in &mut lights[1..] {
            l.layers = [1, 2];
        }
        let visible = canvas(&lights, 0);
        assert_eq!(visible.len(), 1);
        assert_eq!(visible[0].id, 257);
        assert_eq!(choose(&visible, 1, 0, ITEM), [0]);
        for l in &mut lights[1..] {
            l.layers = [0, 0];
            l.floats[4] = 132.;
        }
        assert_eq!(canvas(&lights, 0), visible);
    }

    #[test]
    fn first_fifteen_in_order_after_mask_filter() {
        let mut lights: Vec<_> = (1..=16).rev().map(light).collect();
        lights[15].item_mask = 1 << 31;
        let visible = canvas(&lights, 0);
        assert_eq!(
            choose(&visible, u32::MAX, 0, ITEM),
            (0..15).collect::<Vec<_>>()
        );
        assert_eq!(choose(&visible, 1, 0, ITEM), (1..16).collect::<Vec<_>>());
        assert_eq!(choose(&visible, 1 << 31, 0, ITEM), [0]);
        assert!(choose(&visible, 0, 0, ITEM).is_empty());
        lights[15].item_mask = 0;
        assert_eq!(choose(&canvas(&lights, 0), u32::MAX, 0, ITEM).len(), 15);
        assert!(choose(&canvas(&lights[15..], 0), u32::MAX, 0, ITEM).is_empty());
    }

    #[test]
    fn inclusive_limits_and_strict_rectangles() {
        let mut l = light(1);
        let hits = |l: &Light, layer, z, rect| {
            !choose(&canvas(std::slice::from_ref(l), layer), 1, z, rect).is_empty()
        };
        for layer in [-5, -4, 6, 7] {
            for z in [-4, -3, 5, 6] {
                assert_eq!(
                    hits(&l, layer, z, ITEM),
                    (-4..=6).contains(&layer) && (-3..=5).contains(&z)
                );
            }
        }
        for (x, y) in [(24., 30.), (36., 30.), (30., 26.), (30., 34.)] {
            assert!(!hits(&l, 0, 0, [x, y, 4., 4.]));
        }
        assert!(hits(&l, 0, 0, [35.9, 30., 4., 4.]));
        l.z = [1, -1];
        assert!(!hits(&l, 0, 0, ITEM));
        l.z = [0, 0];
        l.layers = [1, -1];
        assert!(!hits(&l, 0, 0, ITEM));
    }

    #[test]
    fn own_canvas_for_uv_drawn_canvas_for_origin_and_height() {
        let mut l = light(7);
        l.canvas = 2;
        assert!(canvas(&[l.clone()], 0).is_empty()); // Only a surface holds canvas 2.
        let own = [2., 0., 0., 1., 8., 4.];
        let surface = |drawn| {
            for_canvas(
                std::iter::once(&l),
                VIEW,
                0,
                drawn,
                |id| (id == 2).then_some(own),
                |_| Some([8., 4.]),
            )
        };
        let a = surface(own)[0];
        let b = surface([1., 0., 0., 3., 1., 2.])[0];
        assert_eq!(a.rect, [64., 34., 16., 4.]);
        assert_eq!(
            a.record,
            PointLight {
                texture: 9,
                texture_matrix: [0.0625, 0., 0., 0.25, -4., -8.5],
                position: [72., 36., 6.],
                color: [0.5, 1., 0., 0.25],
                energy: 3.,
                blend: Blend::Mix,
            }
        );
        assert_eq!(
            b.record,
            PointLight {
                position: [33., 98., 8.],
                ..a.record
            }
        );
    }

    #[test]
    fn rotated_scaled_offset_texture() {
        let mut l = light(1);
        l.floats[..4].copy_from_slice(&[0., 2., -1., 0.]);
        l.floats[12..].copy_from_slice(&[2., 1., -2.]);
        // Local rect (-7,-6,16,8), UV origin at (38,18), axes (0,32) and (-8,0).
        let c = canvas(&[l], 0)[0];
        assert_eq!(c.rect, [30., 18., 8., 32.]);
        assert_eq!(
            c.record.texture_matrix,
            [0., -0.125, 0.03125, 0., -0.5625, 4.75]
        );
        assert_eq!(c.record.position, [32., 32., 4.]);
    }
}

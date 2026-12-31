//! Opt-in content diagnostics. Classification always reads the original, unabated frame.
//! Common classes read resolved state and shader code; web-only classes read the cover walk.

use super::{cover::Facts, geom, payloads::PayloadStore, Applier};
use crate::state::*;
use gsw_canvas_draw_list::{cover, DRAW_GROUP_CLIP, DRAW_GROUP_COMPOSITE};
use std::collections::{BTreeMap, BTreeSet};

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Action {
    pub plain: bool,
    pub class: String,
}

#[derive(Debug, Default)]
pub struct Ablation {
    pub actions: Vec<Action>,
    totals: Vec<Total>,
    cache: Option<Box<ClassificationCache>>,
    projection: Option<Box<Projection>>,
}

// Cloning receiver options starts an independent diagnostic session.
impl Clone for Ablation {
    fn clone(&self) -> Self {
        Self {
            actions: self.actions.clone(),
            totals: self.totals.clone(),
            cache: None,
            projection: None,
        }
    }
}

#[derive(Clone, Debug, Default)]
struct Total {
    items: BTreeSet<Id>,
    shaders: BTreeSet<String>,
    bounds: Option<[f32; 4]>,
    surface_only: BTreeSet<Id>,
    bounds_incomplete: bool,
    commands_removed: u64,
    draws_removed: u64,
    draws_plain: u64,
    skipped_missing_children: u64,
}

#[derive(Clone, Debug, Default)]
pub struct Classes {
    viewport: Option<super::Viewport>,
    pub items: BTreeMap<Id, BTreeSet<String>>,
    pub draws: BTreeMap<Id, usize>,
    pub rects: BTreeMap<Id, [f32; 4]>,
}

impl Ablation {
    pub fn parse(selector: &str) -> Result<Self, String> {
        let mut out = Self::default();
        if selector.is_empty() {
            return Ok(out);
        }
        for token in selector.split(',') {
            let (verb, class) = token
                .split_once(':')
                .ok_or("ablate: expected action:class")?;
            let shader = class.strip_prefix("shader:");
            let valid = matches!(
                class,
                "noop"
                    | "covered"
                    | "alpha0"
                    | "particles"
                    | "mesh"
                    | "text"
                    | "clipgroup"
                    | "screenreader"
                    | "fullscreen"
            ) || shader.is_some_and(|s| {
                s == "*"
                    || (!s.is_empty()
                        && s.len() <= 64
                        && s.bytes()
                            .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b)))
            });
            if !valid || !matches!(verb, "drop" | "plain") || (verb == "plain" && shader.is_none())
            {
                return Err(format!("ablate: invalid selector {token:?}"));
            }
            let action = Action {
                plain: verb == "plain",
                class: class.into(),
            };
            if out.actions.contains(&action) {
                return Err(format!("ablate: duplicate selector {token:?}"));
            }
            out.actions.push(action);
            out.totals.push(Total::default());
        }
        Ok(out)
    }

    pub fn clear_totals(&mut self) {
        self.totals.fill(Total::default());
    }

    pub fn reset_totals(&mut self) {
        self.clear_totals();
        self.cache = None;
        self.projection = None;
    }

    pub fn matched(&self, classes: &Classes) -> Vec<Vec<Id>> {
        self.actions
            .iter()
            .map(|a| {
                classes
                    .items
                    .iter()
                    .filter_map(|(&id, set)| {
                        let hit = if let Some(prefix) = a.class.strip_prefix("shader:") {
                            set.iter().any(|s| {
                                s.strip_prefix("shader:").is_some_and(|h| {
                                    prefix == "*" || (h != "*" && h.starts_with(prefix))
                                })
                            })
                        } else {
                            set.contains(&a.class)
                        };
                        hit.then_some(id)
                    })
                    .collect()
            })
            .collect()
    }

    fn edits(&mut self, state: &ResolvedState, classes: &Classes) -> BTreeMap<Id, Edit> {
        let matches = self.matched(classes);
        let plain_ids: BTreeSet<_> = self
            .actions
            .iter()
            .zip(&matches)
            .filter(|(a, _)| a.plain)
            .flat_map(|(_, ids)| ids.iter().copied())
            .collect();
        let mut edits: BTreeMap<Id, Edit> = BTreeMap::new();
        for ((action, total), ids) in self.actions.iter().zip(&mut self.totals).zip(&matches) {
            for &id in ids {
                let Some(original) = state.items.get(&id) else {
                    continue;
                };
                total.items.insert(id);
                if action.class == "clipgroup" {
                    // Removing a clip or group can change descendants and their compositing
                    // outside the owner's own geometry, including owners with no draws.
                    total.bounds_incomplete = true;
                    if let Some(viewport) = classes.viewport {
                        let rect = [0.0, 0.0, viewport.width as f32, viewport.height as f32];
                        total.bounds = Some(total.bounds.map_or(rect, |r| geom::merge(&r, &rect)));
                    }
                }
                if classes.draws.get(&id).is_some_and(|n| *n > 0) {
                    if let (Some(viewport), Some(rect)) = (classes.viewport, classes.rects.get(&id))
                    {
                        let rect = if drawn_on_root(state, id) {
                            screen_bounds(state, id, *rect, viewport)
                        } else {
                            // Surface-local geometry cannot bound its root-space consumers.
                            total.surface_only.insert(id);
                            [0.0, 0.0, viewport.width as f32, viewport.height as f32]
                        };
                        if rect[2] > 0.0 && rect[3] > 0.0 {
                            total.bounds =
                                Some(total.bounds.map_or(rect, |r| geom::merge(&r, &rect)));
                        }
                    }
                }
                if let Some(hash) = effective_material(state, id)
                    .and_then(|m| state.materials.get(&m))
                    .and_then(|m| m.shader)
                    .and_then(|s| state.shaders.get(&s))
                    .filter(|s| s.mode == Some(ShaderMode::CanvasItem) && s.builtin.is_none())
                    .and_then(|s| s.hash)
                {
                    total.shaders.insert(hash.to_hex()[..16].to_string());
                }
                let draws = *classes.draws.get(&id).unwrap_or(&0) as u64;
                let edit = edits.entry(id).or_default();
                if action.plain {
                    total.draws_plain += draws;
                    edit.plain = true;
                    for child in &original.children {
                        let Some(item) = state.items.get(child) else {
                            total.skipped_missing_children += 1;
                            continue;
                        };
                        if item.use_parent_material && !plain_ids.contains(child) {
                            edits.entry(*child).or_default().pin =
                                Some(effective_material(state, *child));
                        }
                    }
                } else {
                    total.commands_removed +=
                        original.commands.list.iter().filter(|c| is_draw(c)).count() as u64;
                    total.draws_removed += draws;
                    edit.drop = true;
                    edit.clipgroup |= action.class == "clipgroup";
                    if !original.custom_rect {
                        edit.rect = Some(classes.rects.get(&id).copied().unwrap_or([0.0; 4]));
                    }
                }
            }
        }
        edits
    }

    /// Fresh projection oracle. Retained adapters use `project_cached` instead.
    pub fn project(&mut self, state: &ResolvedState, classes: &Classes) -> ResolvedState {
        let mut out = state.clone();
        for (id, edit) in self.edits(state, classes) {
            edit.apply(out.items.get_mut(&id).unwrap());
        }
        out
    }

    /// Keep the projected table, copying only changed wire items and changed selections.
    /// Synthetic content versions move only when a projection changes, including restoration.
    pub fn project_cached<'a>(
        &'a mut self,
        state: &'a ResolvedState,
        delta: &TxDelta,
        classes: &Classes,
    ) -> (&'a ResolvedState, &'a [Id]) {
        let edits = self.edits(state, classes);
        self.project_edits(state, delta, edits)
    }

    fn project_edits<'a>(
        &'a mut self,
        state: &'a ResolvedState,
        delta: &TxDelta,
        edits: BTreeMap<Id, Edit>,
    ) -> (&'a ResolvedState, &'a [Id]) {
        let projection = self
            .projection
            .get_or_insert_with(|| Box::new(Projection::new(state.version)));
        if edits.is_empty() && projection.state.items.is_empty() {
            projection.changed.clear();
            if !projection.initialized {
                projection.changed.extend(state.items.keys().copied());
            }
            projection.initialized = true;
            return (state, &projection.changed);
        }
        // A formerly empty selection starts materializing the original table once needed.
        if projection.state.items.is_empty() {
            projection.initialized = false;
        }
        projection.update(state, delta, edits);
        (&projection.state, &projection.changed)
    }

    /// Reuse the applied projection for redraws that have no new transaction.
    /// An empty selection may borrow the original table without materializing a projection.
    pub fn projected<'a>(&'a self, original: &'a ResolvedState) -> &'a ResolvedState {
        self.projection
            .as_ref()
            .filter(|p| !p.state.items.is_empty())
            .map_or(original, |p| &p.state)
    }

    pub fn projected_items(&self) -> u64 {
        self.projection.as_ref().map_or(0, |p| p.projected_items)
    }

    /// Native adapters borrow their dynamic bodies and do not run web cover classification.
    /// Godot owns native particle instance buffers; their drawable status comes from the wire state.
    pub fn project_shared_cached<'a>(
        &'a mut self,
        state: &'a ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        viewport: super::Viewport,
        dynamic: &super::dynamic::DynamicMeshes,
    ) -> (&'a ResolvedState, &'a [Id]) {
        let mut cache = self.cache.take().unwrap_or_default();
        cache.update_requested(
            state,
            delta,
            payloads,
            viewport,
            dynamic,
            None,
            &self.actions,
            true,
        );
        let edits = self.edits(state, &cache.classes);
        self.cache = Some(cache);
        self.project_edits(state, delta, edits)
    }

    /// Run totals count original commands/draws selected, including those cover already removes.
    /// Each action is counted independently, so overlapping actions remain comparable.
    pub fn json(&self) -> String {
        serde_json::Value::Array(self.actions.iter().zip(&self.totals).map(|(a, t)| {
            serde_json::json!({"action": format!("{}:{}", if a.plain {"plain"} else {"drop"}, a.class),
                "distinct_items": t.items.len(), "commands_removed": t.commands_removed,
                "draws_removed": t.draws_removed, "draws_plain": t.draws_plain,
                "skipped_missing_children": t.skipped_missing_children, "first_item_ids": t.items.iter().take(16).collect::<Vec<_>>(),
                "item_ids": t.items.iter().collect::<Vec<_>>(),
                "item_ids_truncated": false, "shader_hash_prefixes": t.shaders,
                "bounds_complete": !t.bounds_incomplete && t.surface_only.is_empty(),
                "surface_only_matches": t.surface_only.len(), "matched_bounds_px": t.bounds})
        }).collect()).to_string()
    }
}

#[derive(Clone, Debug, Default, PartialEq)]
struct Edit {
    plain: bool,
    drop: bool,
    clipgroup: bool,
    pin: Option<Option<Id>>,
    rect: Option<[f32; 4]>,
}

impl Edit {
    fn apply(&self, item: &mut Item) {
        if let Some(material) = self.pin {
            item.material = material;
            item.use_parent_material = false;
        }
        if self.plain {
            item.material = None;
            item.use_parent_material = false;
            item.instance_params.clear();
        }
        if self.drop {
            let had_commands = !item.commands.list.is_empty();
            if self.clipgroup {
                item.commands = Commands::default();
            } else {
                item.commands.list.retain(|c| !is_draw(c));
                item.commands.f32s.clear();
                item.commands.i32s.clear();
            }
            if !self.clipgroup
                && item.canvas_group.is_some()
                && had_commands
                && item.commands.list.is_empty()
            {
                item.commands.list.push(Command::SetTransform {
                    transform: geom::IDENTITY,
                });
            }
            if let Some(rect) = self.rect {
                item.custom_rect = true;
                item.custom_rect_rect = rect;
            }
        }
        if self.clipgroup {
            item.canvas_group = None;
            item.clip = false;
        }
    }
}

#[derive(Debug)]
struct Projection {
    state: ResolvedState,
    edits: BTreeMap<Id, Edit>,
    versions: BTreeMap<Id, (i64, i64)>,
    changed: Vec<Id>,
    initialized: bool,
    projected_items: u64,
}

impl Projection {
    fn new(version: u8) -> Self {
        Self {
            state: ResolvedState::empty(version),
            edits: BTreeMap::new(),
            versions: BTreeMap::new(),
            changed: Vec::new(),
            initialized: false,
            projected_items: 0,
        }
    }

    fn update(&mut self, state: &ResolvedState, delta: &TxDelta, edits: BTreeMap<Id, Edit>) {
        let first = !self.initialized;
        self.changed = self
            .edits
            .keys()
            .chain(edits.keys())
            .copied()
            .filter(|id| self.edits.get(id) != edits.get(id))
            .collect::<BTreeSet<_>>()
            .into_iter()
            .collect();
        if !self.initialized {
            // A new selector may replace one on retained root and viewport appliers.
            self.changed = state.items.keys().copied().collect();
        }
        let mut dirty: BTreeSet<_> = delta
            .items_upserted
            .iter()
            .chain(&delta.items_commands)
            .chain(&delta.items_removed)
            .chain(&self.changed)
            .copied()
            .collect();
        if !self.initialized || delta.full {
            dirty.extend(self.state.items.keys().chain(state.items.keys()).copied());
        }
        for id in dirty {
            let Some(wire) = state.items.get(&id) else {
                self.state.items.remove(&id);
                self.versions.remove(&id);
                continue;
            };
            let selection_changed = self.edits.get(&id) != edits.get(&id);
            let mut item = wire.clone();
            if let Some(edit) = edits.get(&id) {
                edit.apply(&mut item);
            }
            item.content_version = match self.versions.get(&id) {
                Some(&(original, projected))
                    if original == wire.content_version && !selection_changed =>
                {
                    projected
                }
                Some(&(_, projected)) if projected == wire.content_version => !wire.content_version,
                None if selection_changed => !wire.content_version,
                _ => wire.content_version,
            };
            self.versions
                .insert(id, (wire.content_version, item.content_version));
            self.state.items.insert(id, item);
            if edits.contains_key(&id) || self.edits.contains_key(&id) {
                self.projected_items += 1;
            }
        }
        self.edits = edits;
        self.initialized = true;
        // Metadata and resources can change without an item delta. Clone only changed entries.
        let out = &mut self.state;
        out.version = state.version;
        out.seq = state.seq;
        out.frame = state.frame;
        out.encoding = state.encoding;
        out.status = state.status;
        out.failures.clone_from(&state.failures);
        out.unsupported.clone_from(&state.unsupported);
        out.unknown_items.clone_from(&state.unknown_items);
        out.shader_time = state.shader_time;
        out.withheld_shaders.clone_from(&state.withheld_shaders);
        out.default_texture_filter = state.default_texture_filter;
        out.default_texture_repeat = state.default_texture_repeat;
        sync_delta_table(
            &mut out.canvases,
            &state.canvases,
            &delta.canvases_upserted,
            &delta.canvases_removed,
            delta.full || first,
        );
        sync_delta_table(
            &mut out.textures,
            &state.textures,
            &delta.textures_upserted,
            &delta.textures_removed,
            delta.full || first,
        );
        sync_delta_table(
            &mut out.meshes,
            &state.meshes,
            &delta.meshes_upserted,
            &delta.meshes_removed,
            delta.full || first,
        );
        sync_delta_table(
            &mut out.shaders,
            &state.shaders,
            &delta.shaders_upserted,
            &delta.shaders_removed,
            delta.full || first,
        );
        sync_delta_table(
            &mut out.materials,
            &state.materials,
            &delta.materials_upserted,
            &delta.materials_removed,
            delta.full || first,
        );
        sync_delta_table(
            &mut out.multimeshes,
            &state.multimeshes,
            &delta.multimeshes_upserted,
            &delta.multimeshes_removed,
            delta.full || first,
        );
        sync_delta_table(
            &mut out.skeletons,
            &state.skeletons,
            &delta.skeletons_upserted,
            &delta.skeletons_removed,
            delta.full || first,
        );
        sync_delta_table(
            &mut out.particles,
            &state.particles,
            &delta.particles_upserted,
            &delta.particles_removed,
            delta.full || first,
        );
        sync_table(&mut out.viewports, &state.viewports);
    }
}

fn is_draw(c: &Command) -> bool {
    !matches!(
        c,
        Command::SetTransform { .. } | Command::ClipIgnore { .. } | Command::Unsupported { .. }
    )
}

pub fn effective_material(state: &ResolvedState, mut id: Id) -> Option<Id> {
    for _ in 0..=state.items.len() {
        let item = state.items.get(&id)?;
        // A direct child of the canvas has no parent material owner to inherit from.
        let Some(parent) = item
            .parent
            .filter(|p| item.use_parent_material && p.kind == ParentKind::Item)
        else {
            return item.material;
        };
        id = parent.id;
    }
    None
}

/// An unabated diagnostic applier with registered shader programs and the original payloads.
/// Used only on web: native explicitly does not support noop/covered.
pub fn classify(state: &ResolvedState, applier: &mut Applier) -> Classes {
    applier.settle_cover();
    applier.cover_unswap();
    let mut out = Classes::default();
    let mut noops = BTreeMap::<Id, usize>::new();
    let mut dropped = BTreeMap::<Id, usize>::new();
    let mut count = |pass: &Applier| {
        let facts = Facts {
            resident: &pass.resident,
            applier: pass,
        };
        let mut walk = cover::CoverWalk::default();
        if let Some(original) = &applier.cover.walk {
            walk.min_cover_area = original.min_cover_area;
            walk.drop_noops = original.drop_noops;
        }
        walk.run(&pass.list, &facts);
        let rows: BTreeMap<_, _> = pass.items.iter().map(|(&id, r)| (r.row, id)).collect();
        for (n, draw) in pass.list.draws.iter().enumerate() {
            if draw.flags & (DRAW_GROUP_CLIP | DRAW_GROUP_COMPOSITE) != 0 {
                continue;
            }
            let Some(vertex) = pass
                .list
                .indices
                .get(draw.first_index as usize)
                .and_then(|i| pass.list.vertices.get(*i as usize))
            else {
                continue;
            };
            let Some(&id) = rows.get(&vertex.item) else {
                continue;
            };
            *out.draws.entry(id).or_default() += 1;
            if cover::noop(&pass.list, n, &facts) {
                *noops.entry(id).or_default() += 1;
            }
            if !walk.keep_draw[n] {
                *dropped.entry(id).or_default() += 1;
            }
        }
    };
    count(applier);
    if let Some(surfaces) = &applier.surfaces {
        for id in surfaces.ids() {
            let pass = surfaces.applier(id).unwrap();
            count(pass);
        }
    }
    for &id in state.items.keys() {
        let set = out.items.entry(id).or_default();
        if out
            .draws
            .get(&id)
            .is_some_and(|&n| n > 0 && noops.get(&id) == Some(&n))
        {
            set.insert("noop".into());
        }
        if out
            .draws
            .get(&id)
            .is_some_and(|&n| n > 0 && dropped.get(&id) == Some(&n))
        {
            set.insert("covered".into());
        }
    }
    applier.cull_covered();
    out
}

use super::lower::{self, Tables, TexDraw, TexRef};
struct SharedTables<'a>(
    &'a ResolvedState,
    &'a PayloadStore,
    &'a super::dynamic::DynamicMeshes,
    bool,
);
impl SharedTables<'_> {
    /// PM3: a multimesh's floats when GLES3 would draw it (`ok`, `TRANSFORM_2D`, a mesh set) and
    /// the store holds its whole buffer.
    fn mm_floats(&self, m: &crate::state::Multimesh) -> Option<&[f32]> {
        if m.status != EntryStatus::Ok
            || m.format != crate::state::MultimeshFormat::D2
            || m.mesh.is_none()
        {
            return None;
        }
        let want = m.instances.max(0) as usize * m.stride() as usize;
        self.1
            .multimeshes
            .get(m.id)
            .map(|b| &b.floats[..])
            .filter(|f| f.len() == want)
    }

    /// PM3: what an `add_multimesh` lowering read of `m`, but its floats.
    fn mm_key(&self, m: &crate::state::Multimesh, drawable: bool) -> u64 {
        use std::hash::{Hash as _, Hasher as _};
        let mut h = std::collections::hash_map::DefaultHasher::new();
        (
            drawable,
            m.status.as_str(),
            m.mesh,
            m.instances,
            m.visible,
            m.colors,
            m.custom,
        )
            .hash(&mut h);
        for v in m.custom_aabb.unwrap_or([0.0; 6]) {
            h.write_u32(v.to_bits());
        }
        h.finish()
    }
}
impl Tables for SharedTables<'_> {
    fn texture_draw(&self, id: Id) -> TexDraw {
        let Some(t) = self.0.textures.get(&id) else {
            return TexDraw::Skip;
        };
        if t.status == EntryStatus::Freed {
            return TexDraw::White;
        }
        if t.status != EntryStatus::Ok {
            return TexDraw::Skip;
        }
        if t.kind == TextureKind::Canvas {
            return t
                .canvas
                .as_ref()
                .and_then(|c| c.diffuse)
                .map_or(TexDraw::White, |id| {
                    if self
                        .0
                        .textures
                        .get(&id)
                        .is_some_and(|t| t.kind != TextureKind::Canvas)
                    {
                        self.texture_draw(id)
                    } else {
                        TexDraw::White
                    }
                });
        }
        let [w, h] = t.logical_size();
        TexDraw::Sized(w.max(1) as u32, h.max(1) as u32, t.mipmaps)
    }
    fn mesh(&self, id: Id) -> Option<(Vec<&super::payloads::MeshGeometry>, [f32; 4])> {
        let m = self.0.meshes.get(&id)?;
        if m.status != EntryStatus::Ok {
            return None;
        }
        let surfaces: Option<Vec<_>> = m
            .surfaces
            .iter()
            .enumerate()
            .map(|(k, s)| match s.hash {
                Some(h) => self.1.meshes.get(&h),
                None => self.2.get(id)?.surfaces.get(k)?.as_ref(),
            })
            .collect();
        let surfaces = surfaces?;
        let c = m.custom_aabb;
        let rect = if c.iter().any(|v| *v != 0.0) {
            [c[0], c[1], c[3], c[4]]
        } else {
            surfaces
                .iter()
                .map(|m| [m.aabb[0], m.aabb[1], m.aabb[3], m.aabb[4]])
                .reduce(|a, b| geom::merge(&a, &b))
                .unwrap_or([0.0; 4])
        };
        Some((surfaces, rect))
    }
    fn multimesh_key(&self, id: Id) -> Option<u64> {
        let m = self.0.multimeshes.get(&id)?;
        Some(self.mm_key(m, self.mm_floats(m).is_some()))
    }
    fn multimesh(&self, id: Id) -> Option<lower::MultimeshDraw> {
        let m = self.0.multimeshes.get(&id)?;
        let stride = m.stride() as usize;
        let count = m.drawn_instances().max(0) as usize;
        let floats = self.mm_floats(m);
        let drawable = floats.is_some();
        let mesh = m.mesh.filter(|_| drawable);
        let custom = m.custom_aabb.unwrap_or([0.0; 6]);
        let rect = if custom.iter().any(|v| *v != 0.0) {
            [custom[0], custom[1], custom[3], custom[4]]
        } else {
            // _multimesh_re_create_aabb over the drawn instances: each instance's transform of
            // the mesh's AABB, merged (AABB() when none).
            let mesh_rect = mesh.and_then(|mid| self.mesh(mid)).map(|(_, r)| r);
            let mut out: Option<geom::Rect> = None;
            if let (Some(f), Some(r)) = (floats, mesh_rect) {
                for i in 0..count {
                    let d = &f[i * stride..i * stride + 8];
                    let t: geom::Xform = [d[0], d[4], d[1], d[5], d[3], d[7]];
                    let b = geom::xform_rect(&t, &r);
                    out = Some(match out {
                        Some(a) => geom::merge(&a, &b),
                        None => b,
                    });
                }
            }
            out.unwrap_or([0.0; 4])
        };
        Some(lower::MultimeshDraw {
            mesh,
            count: if drawable { count as u32 } else { 0 },
            rect,
            key: self.mm_key(m, drawable),
        })
    }
    fn particles(&self, id: Id) -> Option<lower::MultimeshDraw> {
        use std::hash::{Hash as _, Hasher as _};
        let p = self.0.particles.get(&id)?;
        let mesh = p.draw_passes.first().copied().flatten();
        let amount = p.amount.max(0) as usize;
        let drawable = p.status == EntryStatus::Ok
            && p.mode == crate::state::ParticlesMode::D2
            && mesh.is_some()
            && (self.3
                || self.1.particles.get(id).is_some_and(|b| {
                    b.floats.len() == amount * super::particles::PT_INSTANCE_FLOATS
                }));
        let aabb = p.floats.as_ref().map(|f| f.custom_aabb).unwrap_or([0.0; 6]);
        let rect = [aabb[0], aabb[1], aabb[3], aabb[4]];
        let mut h = std::collections::hash_map::DefaultHasher::new();
        (drawable, p.status.as_str(), mesh, p.amount).hash(&mut h);
        for v in rect {
            v.to_bits().hash(&mut h);
        }
        Some(lower::MultimeshDraw {
            mesh: mesh.filter(|_| drawable),
            count: if drawable { amount as u32 } else { 0 },
            rect,
            key: h.finish(),
        })
    }
}

fn lower_shared(item: &Item, tables: &SharedTables<'_>) -> lower::Lowered {
    lower::lower_commands(&item.commands, tables, Default::default(), Default::default(),
        super::skin::binding(tables.0, item), |_| None)
}

/// The per-item fallback for a clip or input node without an explicit rectangle.
/// State provides texture dimensions. Payload-only geometry contributes no guessed bounds.
pub(super) fn movement_content_rect(state: &ResolvedState, item: &Item) -> geom::Rect {
    let payloads = PayloadStore::default();
    let tables = SharedTables(state, &payloads, &payloads.dynamic, false);
    lower_shared(item, &tables).rect
}

/// Classes available to every receiver. Neither shader reflection nor cover participates.
/// The lowering reads texture dimensions and mesh geometry, never GPU resources.
pub fn classify_shared(
    state: &ResolvedState,
    viewport: super::Viewport,
    payloads: &PayloadStore,
) -> Classes {
    classify_shared_with_dynamic(state, viewport, payloads, &payloads.dynamic)
}

/// Native adapters borrow their already-ingested dynamic bodies instead of copying them.
pub fn classify_shared_with_dynamic(
    state: &ResolvedState,
    viewport: super::Viewport,
    payloads: &PayloadStore,
    dynamic: &super::dynamic::DynamicMeshes,
) -> Classes {
    let tables = SharedTables(state, payloads, dynamic, false);
    let lowered: BTreeMap<_, _> = state
        .items
        .iter()
        .map(|(&id, it)| (id, lower_shared(it, &tables)))
        .collect();
    let passes = canvas_passes(state, viewport);
    classify_items(
        state,
        viewport,
        &passes,
        payloads,
        &lowered,
        state.items.keys().copied(),
        None,
    )
}

#[cfg(test)]
thread_local! {
    static CANVAS_PASS_CALLS: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
}

type CanvasPasses = BTreeMap<Id, Vec<(super::Viewport, geom::Xform)>>;

// Match the old Debug configuration's float identity: signed zeros differ, all NaNs agree.
fn config_float(value: f32) -> u32 {
    if value.is_nan() {
        f32::NAN.to_bits()
    } else {
        value.to_bits()
    }
}

#[derive(PartialEq, Eq)]
struct ViewportConfig {
    size: [u32; 2],
    clear: [u32; 4],
    global_xform: [u32; 6],
    cull_mask: u32,
    format: gsw_canvas_draw_list::Format,
}

impl From<super::Viewport> for ViewportConfig {
    fn from(viewport: super::Viewport) -> Self {
        Self {
            size: [viewport.width, viewport.height],
            clear: viewport.clear.map(config_float),
            global_xform: viewport.global_xform.map(config_float),
            cull_mask: viewport.cull_mask,
            format: viewport.format,
        }
    }
}

#[derive(PartialEq, Eq)]
struct ClassificationConfig {
    has_viewports: bool,
    viewport: ViewportConfig,
    cover: Option<(u32, bool)>,
}

fn same_passes(a: &CanvasPasses, b: &CanvasPasses) -> bool {
    a.len() == b.len()
        && a.iter().zip(b).all(|((id, rows), (other_id, other_rows))| {
            id == other_id
                && rows.len() == other_rows.len()
                && rows
                    .iter()
                    .zip(other_rows)
                    .all(|((vp, xf), (other_vp, other_xf))| {
                        ViewportConfig::from(*vp) == ViewportConfig::from(*other_vp)
                            && xf.map(config_float) == other_xf.map(config_float)
                    })
        })
}

// Resolve each ancestor only once, including missing parents and cycles. A provisional None
// marks the current path; finding it again means the whole path has no canvas ancestor.
fn item_canvases(state: &ResolvedState) -> IdTable<Option<Id>> {
    let mut canvases = IdTable::new();
    let mut path = Vec::new();
    for &id in state.items.keys() {
        let mut current = id;
        let canvas = loop {
            if let Some(canvas) = canvases.get(&current) {
                break *canvas;
            }
            canvases.insert(current, None);
            path.push(current);
            match state.items.get(&current).and_then(|item| item.parent) {
                Some(parent) if parent.kind == ParentKind::Canvas => break Some(parent.id),
                Some(parent) => current = parent.id,
                None => break None,
            }
        };
        for id in path.drain(..) {
            canvases.insert(id, canvas);
        }
    }
    canvases
}

// One canvas can be drawn in several targets, with different masks and row transforms.
fn canvas_passes(state: &ResolvedState, root: super::Viewport) -> CanvasPasses {
    #[cfg(test)]
    CANVAS_PASS_CALLS.with(|calls| calls.set(calls.get() + 1));
    let mut out = BTreeMap::<Id, Vec<_>>::new();
    for (&id, c) in &state.canvases {
        if c.attached {
            out.entry(id).or_default().push((root, c.xform));
        }
    }
    if state.viewports.is_empty() {
        return out;
    }
    // Viewport sampling also reads commands, inherited materials, shader defaults and proxies.
    // Viewports have no TxDelta list, so recompute per apply rather than use a partial gate.
    let canvases = item_canvases(state);
    let mut reached = BTreeSet::new();
    loop {
        let mut sampled = BTreeSet::new();
        for item in state.items.values() {
            if canvases
                .get(&item.id)
                .copied()
                .flatten()
                .is_some_and(|id| out.contains_key(&id))
            {
                let material =
                    effective_material(state, item.id).and_then(|id| state.materials.get(&id));
                let samplers = material
                    .into_iter()
                    .flat_map(|m| &m.params)
                    .chain(&item.instance_params)
                    .filter_map(|p| match p.value {
                        ParamValue::Tex(id) => Some(id),
                        _ => None,
                    });
                let defaults = material
                    .and_then(|m| m.shader)
                    .and_then(|id| state.shaders.get(&id))
                    .into_iter()
                    .flat_map(|s| &s.default_textures)
                    .map(|t| t.tex);
                for tex in item
                    .commands
                    .list
                    .iter()
                    .filter_map(Command::tex)
                    .chain(samplers)
                    .chain(defaults)
                {
                    let tex = super::proxy_hop(state, tex);
                    if let Some(v) = state.textures.get(&tex).and_then(|t| t.viewport) {
                        sampled.insert(v);
                    }
                }
            }
        }
        let mut added = false;
        for id in sampled {
            if reached.contains(&id) {
                continue;
            }
            let Some(v) = state.viewports.get(&id) else {
                continue;
            };
            if !v.active || v.size[0] <= 1 || v.size[1] <= 1 {
                continue;
            }
            let due = match v.update {
                ViewportUpdate::Always | ViewportUpdate::WhenVisible => true,
                ViewportUpdate::Once | ViewportUpdate::Disabled => v.once_seq > 0,
                ViewportUpdate::WhenParentVisible => {
                    v.parent.is_some_and(|p| p == 0 || reached.contains(&p))
                }
            };
            if !due {
                continue;
            }
            reached.insert(id);
            added = true;
            if v.disable_2d {
                continue;
            }
            let viewport = super::Viewport {
                width: v.size[0] as u32,
                height: v.size[1] as u32,
                global_xform: v.global_xform,
                cull_mask: v.canvas_cull_mask,
                ..root
            };
            for (row, xf) in v.canvases.iter().zip(&v.canvas_xforms) {
                out.entry(row.canvas).or_default().push((viewport, *xf));
            }
        }
        if !added {
            break;
        }
    }
    out
}

fn classify_items(
    state: &ResolvedState,
    viewport: super::Viewport,
    passes: &CanvasPasses,
    payloads: &PayloadStore,
    lowered: &BTreeMap<Id, super::lower::Lowered>,
    ids: impl IntoIterator<Item = Id>,
    requested: Option<&[Action]>,
) -> Classes {
    let wants = |class: &str| {
        requested.is_none_or(|actions| {
            actions
                .iter()
                .any(|a| a.class == class || (class == "shader" && a.class.starts_with("shader:")))
        })
    };
    let mut out = Classes {
        viewport: Some(viewport),
        ..Classes::default()
    };
    for id in ids {
        let Some(it) = state.items.get(&id) else {
            continue;
        };
        let l = &lowered[&id];
        out.rects.insert(id, l.rect);
        out.draws.insert(id, l.draws.len());
        let mut chain = vec![id];
        let mut parent = it.parent;
        while let Some(p) = parent.filter(|p| p.kind == ParentKind::Item) {
            if chain.contains(&p.id) {
                break;
            }
            let Some(pit) = state.items.get(&p.id) else {
                break;
            };
            chain.push(p.id);
            parent = pit.parent;
        }
        let cv = parent
            .filter(|p| p.kind == ParentKind::Canvas)
            .and_then(|p| state.canvases.get(&p.id));
        let canvas_id = parent
            .filter(|p| p.kind == ParentKind::Canvas)
            .map(|p| p.id);
        let contexts = canvas_id.and_then(|id| passes.get(&id));
        let fallback = [(viewport, geom::IDENTITY)];
        for &(viewport, row_xform) in contexts.map_or(&fallback[..], |v| &v[..]) {
            let canvas_xf = geom::mul(&viewport.global_xform, &row_xform);
            let mut xf = canvas_xf;
            let canvas_alpha = cv.map_or(1.0, |c| c.modulate[3]);
            let mut alpha = 1.0;
            let mut bounds = [0.0, 0.0, viewport.width as f32, viewport.height as f32];
            let mut visible = contexts.is_some();
            for &ancestor in chain.iter().rev() {
                let a = &state.items[&ancestor];
                xf = geom::mul(&xf, &a.xform);
                alpha *= a.modulate[3];
                visible &=
                    a.visible && a.visibility_layer & viewport.cull_mask != 0 && alpha >= 0.007;
                if a.clip {
                    let r = if a.custom_rect {
                        a.custom_rect_rect
                    } else {
                        lowered[&ancestor].rect
                    };
                    let r = geom::xform_rect(
                        if a.use_identity_transform {
                            &canvas_xf
                        } else {
                            &xf
                        },
                        &r,
                    );
                    bounds[0] = bounds[0].max(r[0]);
                    bounds[1] = bounds[1].max(r[1]);
                    bounds[2] = bounds[2].min(r[0] + r[2]);
                    bounds[3] = bounds[3].min(r[1] + r[3]);
                }
            }
            let set = out.items.entry(id).or_default();
            if wants("alpha0")
                && visible
                && canvas_alpha * alpha * it.self_modulate[3] == 0.0
                && it.commands.list.iter().any(is_draw)
            {
                set.insert("alpha0".into());
            }
            if wants("clipgroup") && (it.canvas_group.is_some() || it.clip) {
                set.insert("clipgroup".into());
            }
            if wants("particles")
                && it
                    .commands
                    .list
                    .iter()
                    .any(|c| matches!(c, Command::Particles { .. } | Command::Multimesh { .. }))
            {
                set.insert("particles".into());
            }
            // Skeleton poses arrive as baked add_mesh geometry, including dynamic bodies.
            if wants("mesh")
                && it
                    .commands
                    .list
                    .iter()
                    .any(|c| matches!(c, Command::Mesh { .. }))
            {
                set.insert("mesh".into());
            }
            if wants("text")
                && it
                    .commands
                    .list
                    .iter()
                    .any(|c| matches!(c, Command::MsdfTextureRectRegion { .. }))
            {
                set.insert("text".into());
            }
            let shader = effective_material(state, id)
                .and_then(|m| state.materials.get(&m))
                .and_then(|m| m.shader)
                .and_then(|s| state.shaders.get(&s))
                .filter(|s| s.mode == Some(ShaderMode::CanvasItem) && s.builtin.is_none());
            if let Some(shader) = shader {
                // A custom program without an available body still belongs to shader:*.
                if wants("shader") {
                    set.insert("shader:*".into());
                }
                if let Some(hash) = shader.hash {
                    if wants("shader") {
                        set.insert(format!("shader:{}", hash.to_hex()));
                    }
                    if wants("screenreader")
                        && payloads.shaders.get(&hash).is_some_and(|code| {
                            code.contains("hint_screen_texture") || code.contains("SCREEN_TEXTURE")
                        })
                    {
                        set.insert("screenreader".into());
                    }
                }
            } else if wants("fullscreen") && visible {
                let xf = if it.use_identity_transform {
                    canvas_xf
                } else {
                    xf
                };
                for d in &l.draws {
                    if !matches!(d.tex, TexRef::Wire(_) | TexRef::Preview { .. }) || d.instanced.is_some() {
                        continue;
                    }
                    let target = if d.clip_ignored {
                        [0.0, 0.0, viewport.width as f32, viewport.height as f32]
                    } else {
                        bounds
                    };
                    let mut triangles = Vec::new();
                    for tri in l.idx
                        [d.first_index as usize..(d.first_index + d.index_count) as usize]
                        .chunks_exact(3)
                    {
                        let tri = std::array::from_fn(|k| {
                            geom::xform_point(&xf, l.verts[tri[k] as usize].pos)
                        });
                        triangles.push(tri);
                    }
                    if disjoint_area(&triangles, target)
                        >= 0.9 * f64::from(viewport.width) * f64::from(viewport.height)
                    {
                        set.insert("fullscreen".into());
                    }
                }
            }
        }
    }
    out
}

// Refuse overlapping triangles rather than counting their shared coverage twice. Edge-sharing
// triangles (including rect and nine-patch tessellation) still contribute their full area.
fn disjoint_area(triangles: &[[[f32; 2]; 3]], target: [f32; 4]) -> f64 {
    fn overlap(a: &[[f32; 2]; 3], b: &[[f32; 2]; 3]) -> bool {
        for tri in [a, b] {
            for k in 0..3 {
                let p = tri[k].map(f64::from);
                let q = tri[(k + 1) % 3].map(f64::from);
                let normal = [p[1] - q[1], q[0] - p[0]];
                let project = |t: &[[f32; 2]; 3]| {
                    t.iter()
                        .map(|v| normal[0] * f64::from(v[0]) + normal[1] * f64::from(v[1]))
                        .fold([f64::INFINITY, f64::NEG_INFINITY], |r, v| {
                            [r[0].min(v), r[1].max(v)]
                        })
                };
                let x = project(a);
                let y = project(b);
                if x[1] <= y[0] || y[1] <= x[0] {
                    return false;
                }
            }
        }
        true
    }
    let mut area = 0.0;
    for (i, tri) in triangles.iter().enumerate() {
        let contribution = clipped_area(tri.to_vec(), target);
        if contribution == 0.0 {
            continue;
        }
        if triangles[..i].iter().any(|other| overlap(tri, other)) {
            return 0.0;
        }
        area += contribution;
    }
    area
}

fn drawn_on_root(state: &ResolvedState, id: Id) -> bool {
    let mut parent = state.items.get(&id).and_then(|it| it.parent);
    let mut seen = BTreeSet::new();
    while let Some(p) = parent {
        if p.kind == ParentKind::Canvas {
            return state.canvases.get(&p.id).is_some_and(|c| c.attached);
        }
        if !seen.insert(p.id) {
            break;
        }
        parent = state.items.get(&p.id).and_then(|it| it.parent);
    }
    false
}

// Conservative geometry bounds before clipping; shader displacement is not inferred.
fn screen_bounds(
    state: &ResolvedState,
    id: Id,
    rect: [f32; 4],
    viewport: super::Viewport,
) -> [f32; 4] {
    let mut chain = Vec::new();
    let mut current = Some(Parent {
        kind: ParentKind::Item,
        id,
    });
    while let Some(p) = current.filter(|p| p.kind == ParentKind::Item) {
        if chain.contains(&p.id) {
            break;
        }
        let Some(item) = state.items.get(&p.id) else {
            break;
        };
        chain.push(p.id);
        current = item.parent;
    }
    let canvas = current
        .filter(|p| p.kind == ParentKind::Canvas)
        .and_then(|p| state.canvases.get(&p.id));
    let canvas_xf = geom::mul(
        &viewport.global_xform,
        &canvas.map_or(geom::IDENTITY, |c| c.xform),
    );
    let mut xf = canvas_xf;
    if !state.items[&id].use_identity_transform {
        for ancestor in chain.iter().rev() {
            xf = geom::mul(&xf, &state.items[ancestor].xform);
        }
    }
    geom::intersect(
        &geom::xform_rect(&xf, &rect),
        &[0.0, 0.0, viewport.width as f32, viewport.height as f32],
    )
}

fn clipped_area(mut poly: Vec<[f32; 2]>, bounds: [f32; 4]) -> f64 {
    for (axis, edge, greater) in [
        (0, bounds[0], true),
        (1, bounds[1], true),
        (0, bounds[2], false),
        (1, bounds[3], false),
    ] {
        let old = std::mem::take(&mut poly);
        for (p, q) in old.iter().zip(old.iter().cycle().skip(1)).take(old.len()) {
            let inside = |v: &[f32; 2]| {
                if greater {
                    v[axis] >= edge
                } else {
                    v[axis] <= edge
                }
            };
            if inside(p) {
                poly.push(*p);
            }
            if inside(p) != inside(q) {
                let t = (edge - p[axis]) / (q[axis] - p[axis]);
                poly.push([p[0] + t * (q[0] - p[0]), p[1] + t * (q[1] - p[1])]);
            }
        }
    }
    poly.iter()
        .zip(poly.iter().cycle().skip(1))
        .take(poly.len())
        .map(|(p, q)| f64::from(p[0]) * f64::from(q[1]) - f64::from(p[1]) * f64::from(q[0]))
        .sum::<f64>()
        .abs()
        * 0.5
}

/// Diagnostic-only cache. Resource comparisons find changes that can arrive without an item
/// delta (payload delivery, shader linking and viewport resize).
#[derive(Default)]
struct ClassificationCache {
    resources: ResourceInputs,
    alpha_inputs: IdTable<AlphaInput>,
    alpha_canvases: BTreeMap<Id, (bool, f32)>,
    alpha_mask: Option<u32>,
    alpha_has_viewports: bool,
    passes: CanvasPasses,
    lowered: BTreeMap<Id, super::lower::Lowered>,
    lowered_versions: BTreeMap<Id, i64>,
    classes: Classes,
    children: BTreeMap<Id, BTreeSet<Id>>,
    parents: BTreeMap<Id, Id>,
    diagnostic: Option<Applier>,
    config: Option<ClassificationConfig>,
    shader_code: BTreeMap<Id, (Option<Hash>, bool)>,
    mesh_bodies: BTreeMap<Id, MeshBodyKey>,
    instance_bodies: BTreeMap<(bool, Id), u64>,
    texture_bodies: BTreeMap<Id, TextureBodyKey>,
    dependencies: ResourceDependencies,
    classified_items: u64,
    lowered_items: u64,
    web_refreshes: u64,
}

impl std::fmt::Debug for ClassificationCache {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("ClassificationCache")
            .field("classified_items", &self.classified_items)
            .field("lowered_items", &self.lowered_items)
            .field("web_refreshes", &self.web_refreshes)
            .finish_non_exhaustive()
    }
}

/// Content-addressed bodies need presence checks, not copies of decoded content.
#[derive(Default)]
struct MeshBodyKey {
    surfaces: Vec<(Option<Hash>, bool)>,
    serials: Vec<u64>,
}

struct TextureBodyKey {
    hash: Option<Hash>,
    present: bool,
    // Keep the previous object alive so its address cannot be recycled before comparison.
    opacity: Option<std::sync::Arc<gsw_canvas_draw_list::opacity::Opacity>>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
enum Resource {
    Canvas(Id),
    Material(Id),
    Shader(Id),
    Texture(Id),
    Mesh(Id),
    Multimesh(Id),
    Particles(Id),
}

/// Direct users only. Item inheritance is expanded through the existing child graph.
/// Each resource below reads at most one other resource for shared classification.
#[derive(Default)]
struct ResourceDependencies {
    item_inputs: BTreeMap<Id, Vec<Resource>>,
    item_users: BTreeMap<Resource, BTreeSet<Id>>,
    resource_inputs: BTreeMap<Resource, Resource>,
    resource_users: BTreeMap<Resource, BTreeSet<Resource>>,
}

impl ResourceDependencies {
    fn resource(&mut self, resource: Resource, input: Option<Resource>) {
        if self.resource_inputs.get(&resource).copied() == input {
            return;
        }
        if let Some(old) = self.resource_inputs.remove(&resource) {
            let users = self.resource_users.get_mut(&old).unwrap();
            users.remove(&resource);
            if users.is_empty() {
                self.resource_users.remove(&old);
            }
        }
        if let Some(input) = input {
            self.resource_inputs.insert(resource, input);
            self.resource_users
                .entry(input)
                .or_default()
                .insert(resource);
        }
    }

    fn item(&mut self, state: &ResolvedState, id: Id) {
        let item = state.items.get(&id);
        let inputs = || {
            item.into_iter().flat_map(|item| {
                item.parent
                    .filter(|p| p.kind == ParentKind::Canvas)
                    .map(|p| Resource::Canvas(p.id))
                    .into_iter()
                    .chain(
                        item.material
                            .filter(|_| !item.use_parent_material)
                            .map(Resource::Material),
                    )
                    .chain(item.commands.list.iter().flat_map(|command| {
                        [
                            command.tex().map(Resource::Texture),
                            match command {
                                Command::Mesh { mesh, .. } => Some(Resource::Mesh(*mesh)),
                                Command::Multimesh { multimesh, .. } => {
                                    Some(Resource::Multimesh(*multimesh))
                                }
                                Command::Particles { particles, .. } => {
                                    Some(Resource::Particles(*particles))
                                }
                                _ => None,
                            },
                        ]
                        .into_iter()
                        .flatten()
                    }))
            })
        };
        if item.is_some()
            && self
                .item_inputs
                .get(&id)
                .is_some_and(|old| old.iter().copied().eq(inputs()))
        {
            return;
        }
        if let Some(old) = self.item_inputs.remove(&id) {
            for input in old {
                // Commands can repeat a resource; erase its reverse edge only once.
                if let Some(users) = self.item_users.get_mut(&input) {
                    users.remove(&id);
                    if users.is_empty() {
                        self.item_users.remove(&input);
                    }
                }
            }
        }
        if item.is_none() {
            return;
        }
        let inputs: Vec<_> = inputs().collect();
        for &input in &inputs {
            self.item_users.entry(input).or_default().insert(id);
        }
        self.item_inputs.insert(id, inputs);
    }

    fn affected(
        &self,
        roots: impl IntoIterator<Item = Resource>,
    ) -> (BTreeSet<Resource>, BTreeSet<Id>) {
        let mut resources: BTreeSet<_> = roots.into_iter().collect();
        let mut todo: Vec<_> = resources.iter().copied().collect();
        let mut items = BTreeSet::new();
        while let Some(resource) = todo.pop() {
            if let Some(users) = self.item_users.get(&resource) {
                items.extend(users);
            }
            if let Some(users) = self.resource_users.get(&resource) {
                for &user in users {
                    if resources.insert(user) {
                        todo.push(user);
                    }
                }
            }
        }
        (resources, items)
    }
}

#[derive(Default)]
struct ResourceInputs {
    canvases: IdTable<Canvas>,
    materials: IdTable<Material>,
    shaders: IdTable<Shader>,
    textures: IdTable<Texture>,
    meshes: IdTable<Mesh>,
    viewports: IdTable<ViewportSurface>,
    multimeshes: IdTable<Multimesh>,
    particles: IdTable<Particles>,
}

fn sync_table<T: Clone + PartialEq>(old: &mut IdTable<T>, new: &IdTable<T>) -> BTreeSet<Id> {
    let changed: BTreeSet<_> = old
        .keys()
        .chain(new.keys())
        .copied()
        .filter(|id| old.get(id) != new.get(id))
        .collect();
    for id in &changed {
        if let Some(value) = new.get(id) {
            old.insert(*id, value.clone());
        } else {
            old.remove(id);
        }
    }
    changed
}

fn sync_delta_table<T: Clone + PartialEq>(
    old: &mut IdTable<T>,
    new: &IdTable<T>,
    upserted: &[Id],
    removed: &[Id],
    full: bool,
) -> BTreeSet<Id> {
    if full {
        return sync_table(old, new);
    }
    let mut changed = BTreeSet::new();
    for &id in upserted.iter().chain(removed) {
        if old.get(&id) == new.get(&id) {
            continue;
        }
        changed.insert(id);
        if let Some(value) = new.get(&id) {
            old.insert(id, value.clone());
        } else {
            old.remove(&id);
        }
    }
    changed
}

fn descendants(roots: &BTreeSet<Id>, children: &BTreeMap<Id, BTreeSet<Id>>) -> BTreeSet<Id> {
    let mut out = roots.clone();
    let mut todo: Vec<_> = roots.iter().copied().collect();
    while let Some(id) = todo.pop() {
        if let Some(children) = children.get(&id) {
            for &child in children {
                if out.insert(child) {
                    todo.push(child);
                }
            }
        }
    }
    out
}

fn diagnostic(reference: &Applier) -> Applier {
    let mut out = Applier::new(*reference.viewport());
    out.cover_walk = false;
    out.delivery = reference.delivery.clone();
    out.kept = reference.kept.clone();
    // Seed kept residency so the fresh sync preserves the same selected bodies and opacity.
    for id in reference.kept.keys() {
        if let Some(resident) = reference.resident.get(id) {
            out.resident.insert(*id, resident.clone());
        }
    }
    if let Some(walk) = &reference.cover.walk {
        out.set_cover_min_area(walk.min_cover_area);
        out.set_cover_noops(walk.drop_noops);
    }
    for (&hash, entry) in &reference.programs {
        out.set_program(hash, entry.clone());
    }
    out
}

/// Independent full classification oracle; never reads the incremental cache.
pub fn classify_fresh(
    state: &ResolvedState,
    payloads: &PayloadStore,
    reference: &Applier,
) -> Classes {
    let mut out = classify_shared(state, *reference.viewport(), payloads);
    let mut diagnostic = diagnostic(reference);
    diagnostic.apply(state, &TxDelta::default(), payloads);
    for (id, set) in classify(state, &mut diagnostic).items {
        out.items.entry(id).or_default().extend(set);
    }
    out
}

// Alpha membership reads no shaders, textures, geometry, transforms or cover facts.
#[derive(Clone, PartialEq)]
struct AlphaInput {
    parent: Option<Parent>,
    visible: bool,
    layer: u32,
    alpha: f32,
    self_alpha: f32,
}
impl AlphaInput {
    fn new(item: &Item) -> Self {
        Self {
            parent: item.parent,
            visible: item.visible,
            layer: item.visibility_layer,
            alpha: item.modulate[3],
            self_alpha: item.self_modulate[3],
        }
    }
}

impl ClassificationCache {
    fn mesh_body_changes(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        dynamic: &super::dynamic::DynamicMeshes,
    ) -> BTreeSet<Id> {
        if delta.full {
            self.mesh_bodies
                .retain(|id, _| state.meshes.contains_key(id));
        } else {
            for id in &delta.meshes_removed {
                if !state.meshes.contains_key(id) {
                    self.mesh_bodies.remove(id);
                }
            }
        }
        let mut changed = BTreeSet::new();
        for (&id, mesh) in &state.meshes {
            let serials = dynamic.get(id).map_or(&[][..], |m| m.serials.as_slice());
            let surfaces = || {
                mesh.surfaces.iter().map(|s| {
                    (
                        s.hash,
                        s.hash.is_some_and(|h| payloads.meshes.contains_key(&h)),
                    )
                })
            };
            if self.mesh_bodies.get(&id).is_some_and(|old| {
                old.serials == serials && old.surfaces.iter().copied().eq(surfaces())
            }) {
                continue;
            }
            let key = self.mesh_bodies.entry(id).or_default();
            key.surfaces.clear();
            key.surfaces.extend(surfaces());
            // Dynamic bodies expose per-surface serials. Copy only when those serials change.
            if key.serials != serials {
                key.serials.clear();
                key.serials.extend_from_slice(serials);
            }
            changed.insert(id);
        }
        changed
    }

    fn body_changes(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        dynamic: &super::dynamic::DynamicMeshes,
        shader: &mut BTreeSet<Id>,
        mesh: &mut BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        if delta.full {
            self.shader_code
                .retain(|id, _| state.shaders.contains_key(id));
            self.texture_bodies
                .retain(|id, _| state.textures.contains_key(id));
        } else {
            for id in &delta.shaders_removed {
                if !state.shaders.contains_key(id) {
                    self.shader_code.remove(id);
                }
            }
            for id in &delta.textures_removed {
                if !state.textures.contains_key(id) {
                    self.texture_bodies.remove(id);
                }
            }
        }
        for (&id, entry) in &state.shaders {
            let key = (
                entry.hash,
                entry
                    .hash
                    .is_some_and(|h| payloads.shaders.contains_key(&h)),
            );
            if self.shader_code.get(&id) != Some(&key) {
                self.shader_code.insert(id, key);
                shader.insert(id);
            }
        }
        mesh.extend(self.mesh_body_changes(state, delta, payloads, dynamic));
        let mut pixels_changed = BTreeSet::new();
        for (&id, texture) in &state.textures {
            let pixels = texture.hash.and_then(|h| payloads.textures.get(&h));
            let opacity = pixels.and_then(|p| p.opacity.as_ref());
            let pointer = |p: Option<&std::sync::Arc<gsw_canvas_draw_list::opacity::Opacity>>| {
                p.map(std::sync::Arc::as_ptr)
            };
            if self.texture_bodies.get(&id).is_some_and(|old| {
                old.hash == texture.hash
                    && old.present == pixels.is_some()
                    && pointer(old.opacity.as_ref()) == pointer(opacity)
            }) {
                continue;
            }
            self.texture_bodies.insert(
                id,
                TextureBodyKey {
                    hash: texture.hash,
                    present: pixels.is_some(),
                    opacity: opacity.cloned(),
                },
            );
            pixels_changed.insert(id);
        }
        pixels_changed
    }

    fn instance_changes(
        &mut self,
        state: &ResolvedState,
        payloads: &PayloadStore,
    ) -> (BTreeSet<Id>, BTreeSet<Id>) {
        let mut mm = sync_table(&mut self.resources.multimeshes, &state.multimeshes);
        let mut pt = sync_table(&mut self.resources.particles, &state.particles);
        let bodies: BTreeMap<_, _> = state
            .multimeshes
            .keys()
            .map(|&id| {
                (
                    (false, id),
                    payloads.multimeshes.get(id).map_or(0, |b| b.serial),
                )
            })
            .chain(state.particles.keys().map(|&id| {
                (
                    (true, id),
                    payloads.particles.get(id).map_or(0, |b| b.serial),
                )
            }))
            .collect();
        for (&(particles, id), serial) in &bodies {
            if self.instance_bodies.get(&(particles, id)) != Some(serial) {
                if particles {
                    pt.insert(id);
                } else {
                    mm.insert(id);
                }
            }
        }
        self.instance_bodies = bodies;
        (mm, pt)
    }

    fn update_requested(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        viewport: super::Viewport,
        dynamic: &super::dynamic::DynamicMeshes,
        reference: Option<&Applier>,
        actions: &[Action],
        native_particles: bool,
    ) {
        self.classes.viewport = Some(viewport);
        if actions.iter().all(|a| a.class == "alpha0") {
            self.update_alpha(state, delta, payloads, viewport, dynamic, native_particles);
        } else {
            self.update(
                state,
                delta,
                payloads,
                viewport,
                dynamic,
                reference,
                Some(actions),
                native_particles,
            );
        }
    }

    fn update_alpha(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        viewport: super::Viewport,
        dynamic: &super::dynamic::DynamicMeshes,
        native_particles: bool,
    ) {
        let canvases: BTreeMap<_, _> = state
            .canvases
            .iter()
            .map(|(&id, c)| (id, (c.attached, c.modulate[3])))
            .collect();
        let viewport_changes = sync_table(&mut self.resources.viewports, &state.viewports);
        let passes = canvas_passes(state, viewport);
        let has_viewports = !state.viewports.is_empty();
        let passes_changed = self.alpha_has_viewports != has_viewports
            || (has_viewports && !same_passes(&self.passes, &passes));
        self.alpha_has_viewports = has_viewports;
        self.passes = passes;
        let reset = passes_changed
            || !viewport_changes.is_empty()
            || self.alpha_mask != Some(viewport.cull_mask)
            || self.alpha_canvases != canvases
            || delta.full;
        self.alpha_canvases = canvases;
        self.alpha_mask = Some(viewport.cull_mask);
        let min_canvas_alpha = self
            .alpha_canvases
            .values()
            .map(|(_, a)| a.abs())
            .fold(1.0_f32, f32::min);
        // Include subnormal products: two nonzero alphas can still multiply to zero.
        let could_match = |alpha: f32| alpha.abs() * min_canvas_alpha * 0.007 < f32::MIN_POSITIVE;
        let ids: Vec<_> = if reset {
            self.alpha_inputs
                .keys()
                .chain(state.items.keys())
                .copied()
                .collect()
        } else {
            delta
                .items_upserted
                .iter()
                .chain(&delta.items_removed)
                .chain(&delta.items_commands)
                .copied()
                .collect()
        };
        let mut roots = BTreeSet::new();
        for id in ids {
            let input = state.items.get(&id).map(AlphaInput::new);
            if self.alpha_inputs.get(&id) == input.as_ref() && !reset {
                // Commands affect selected geometry/statistics, not inherited alpha.
                if input.as_ref().is_some_and(|i| could_match(i.self_alpha)) {
                    roots.insert(id);
                }
                continue;
            }
            roots.insert(id);
            if let Some(parent) = self.parents.remove(&id) {
                if let Some(children) = self.children.get_mut(&parent) {
                    children.remove(&id);
                }
            }
            if let Some(input) = input {
                if let Some(p) = input.parent.filter(|p| p.kind == ParentKind::Item) {
                    self.parents.insert(id, p.id);
                    self.children.entry(p.id).or_default().insert(id);
                }
                self.alpha_inputs.insert(id, input);
            } else {
                self.alpha_inputs.remove(&id);
            }
        }
        // An ancestor transform can change a selected mesh's clip bounds
        // without changing any of the inherited alpha inputs.
        if !delta.items_upserted.is_empty() && !state.skeletons.is_empty() {
            roots.extend(self.classes.items.keys().copied().filter(|id| {
                state.items.get(id).is_some_and(|it| it.skeleton.is_some())
            }));
        }
        let (mm, pt) = self.instance_changes(state, payloads);
        if !mm.is_empty() || !pt.is_empty()
            || !delta.skeletons_upserted.is_empty() || !delta.skeletons_removed.is_empty()
        {
            roots.extend(self.classes.items.keys().copied());
        }
        if !self.classes.items.is_empty() {
            // Only selected geometry needs its texture sizes and mesh bodies watched.
            let texture = sync_table(&mut self.resources.textures, &state.textures);
            let mesh = sync_table(&mut self.resources.meshes, &state.meshes);
            let bodies_changed = self.mesh_body_changes(state, delta, payloads, dynamic);
            if !texture.is_empty() || !mesh.is_empty() || !bodies_changed.is_empty() {
                roots.extend(self.classes.items.keys().copied());
            }
        }
        // Keep the old child edges until removed parents' descendants have been visited.
        let dirty = descendants(&roots, &self.children);
        let tables = SharedTables(state, payloads, dynamic, native_particles);
        for id in dirty {
            self.classes.items.remove(&id);
            self.classes.draws.remove(&id);
            self.classes.rects.remove(&id);
            let Some(item) = state.items.get(&id) else {
                continue;
            };
            self.classified_items += 1;
            if !could_match(item.self_modulate[3]) || !item.commands.list.iter().any(is_draw) {
                continue;
            }
            let mut chain = Vec::new();
            let mut current = Some(id);
            let mut canvas = None;
            while let Some(id) = current {
                if chain.contains(&id) {
                    break;
                }
                let Some(item) = state.items.get(&id) else {
                    break;
                };
                chain.push(id);
                current = match item.parent {
                    Some(p) if p.kind == ParentKind::Item => Some(p.id),
                    Some(p) => {
                        canvas = state.canvases.get(&p.id);
                        None
                    }
                    None => None,
                };
            }
            let mut alpha = 1.0;
            let contexts = canvas.and_then(|c| self.passes.get(&c.id));
            let mut visible = contexts.is_some_and(|views| {
                views.iter().any(|(vp, _)| {
                    let mut alpha = 1.0;
                    chain.iter().rev().all(|id| {
                        let a = &state.items[id];
                        alpha *= a.modulate[3];
                        a.visible && a.visibility_layer & vp.cull_mask != 0 && alpha >= 0.007
                    })
                })
            });
            for ancestor in chain.iter().rev() {
                let a = &state.items[ancestor];
                alpha *= a.modulate[3];
                visible &= a.visible && alpha >= 0.007;
            }
            if visible
                && canvas.map_or(1.0, |c| c.modulate[3]) * alpha * item.self_modulate[3] == 0.0
            {
                let lowered = lower_shared(item, &tables);
                self.lowered_items += 1;
                self.classes.rects.insert(id, lowered.rect);
                self.classes.draws.insert(id, lowered.draws.len());
                self.classes
                    .items
                    .insert(id, BTreeSet::from(["alpha0".into()]));
            }
        }
    }

    fn update(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        viewport: super::Viewport,
        dynamic: &super::dynamic::DynamicMeshes,
        reference: Option<&Applier>,
        requested: Option<&[Action]>,
        native_particles: bool,
    ) {
        let passes = canvas_passes(state, viewport);
        let config = ClassificationConfig {
            has_viewports: !state.viewports.is_empty(),
            viewport: viewport.into(),
            cover: reference
                .and_then(|r| r.cover.walk.as_ref())
                .map(|w| (w.min_cover_area, w.drop_noops)),
        };
        let reset = self.config.as_ref() != Some(&config)
            || (config.has_viewports && !same_passes(&self.passes, &passes));
        self.config = Some(config);
        self.passes = passes;
        let canvas = sync_delta_table(
            &mut self.resources.canvases,
            &state.canvases,
            &delta.canvases_upserted,
            &delta.canvases_removed,
            reset || delta.full,
        );
        let material = sync_delta_table(
            &mut self.resources.materials,
            &state.materials,
            &delta.materials_upserted,
            &delta.materials_removed,
            reset || delta.full,
        );
        let mut shader = sync_delta_table(
            &mut self.resources.shaders,
            &state.shaders,
            &delta.shaders_upserted,
            &delta.shaders_removed,
            reset || delta.full,
        );
        let mut texture = sync_delta_table(
            &mut self.resources.textures,
            &state.textures,
            &delta.textures_upserted,
            &delta.textures_removed,
            reset || delta.full,
        );
        let mut mesh = sync_delta_table(
            &mut self.resources.meshes,
            &state.meshes,
            &delta.meshes_upserted,
            &delta.meshes_removed,
            reset || delta.full,
        );
        let (mm, pt) = self.instance_changes(state, payloads);
        let viewport_changes = sync_table(&mut self.resources.viewports, &state.viewports);
        let pixels_changed =
            self.body_changes(state, delta, payloads, dynamic, &mut shader, &mut mesh);
        // Refresh only changed resource edges. Full states rebuild the index, including removals.
        if reset || delta.full {
            self.dependencies = ResourceDependencies::default();
        }
        for id in if reset || delta.full {
            state.textures.keys().copied().collect()
        } else {
            texture.clone()
        } {
            self.dependencies.resource(
                Resource::Texture(id),
                state
                    .textures
                    .get(&id)
                    .and_then(|t| t.canvas.as_ref())
                    .and_then(|c| c.diffuse)
                    .map(Resource::Texture),
            );
        }
        for id in if reset || delta.full {
            state.materials.keys().copied().collect()
        } else {
            material.clone()
        } {
            self.dependencies.resource(
                Resource::Material(id),
                state
                    .materials
                    .get(&id)
                    .and_then(|m| m.shader)
                    .map(Resource::Shader),
            );
        }
        for id in if reset || delta.full {
            state.multimeshes.keys().copied().collect()
        } else {
            mm.clone()
        } {
            self.dependencies.resource(
                Resource::Multimesh(id),
                state
                    .multimeshes
                    .get(&id)
                    .and_then(|m| m.mesh)
                    .map(Resource::Mesh),
            );
        }
        for id in if reset || delta.full {
            state.particles.keys().copied().collect()
        } else {
            pt.clone()
        } {
            self.dependencies.resource(
                Resource::Particles(id),
                state
                    .particles
                    .get(&id)
                    .and_then(|p| p.draw_passes.first().copied().flatten())
                    .map(Resource::Mesh),
            );
        }
        let roots: BTreeSet<_> = delta
            .items_upserted
            .iter()
            .chain(&delta.items_removed)
            .chain(&delta.items_commands)
            .copied()
            .collect();
        let mut dirty = descendants(&roots, &self.children);
        for &id in &roots {
            if let Some(parent) = self.parents.remove(&id) {
                if let Some(children) = self.children.get_mut(&parent) {
                    children.remove(&id);
                }
            }
            if let Some(p) = state
                .items
                .get(&id)
                .and_then(|i| i.parent)
                .filter(|p| p.kind == ParentKind::Item)
            {
                self.parents.insert(id, p.id);
                self.children.entry(p.id).or_default().insert(id);
            }
        }
        if reset || delta.full {
            self.children.clear();
            self.parents.clear();
            for (&id, item) in &state.items {
                if let Some(p) = item.parent.filter(|p| p.kind == ParentKind::Item) {
                    self.parents.insert(id, p.id);
                    self.children.entry(p.id).or_default().insert(id);
                }
            }
            dirty.extend(state.items.keys().copied());
        }
        for id in if reset || delta.full {
            state.items.keys().copied().collect()
        } else {
            roots
        } {
            self.dependencies.item(state, id);
        }
        // A canvas texture reads its diffuse; shaders and instance meshes have direct resource
        // users too. Traverse from the changed set, with a visited set for diffuse cycles.
        let changed_resources = canvas
            .iter()
            .copied()
            .map(Resource::Canvas)
            .chain(material.iter().copied().map(Resource::Material))
            .chain(shader.iter().copied().map(Resource::Shader))
            .chain(texture.iter().copied().map(Resource::Texture))
            .chain(pixels_changed.iter().copied().map(Resource::Texture))
            .chain(mesh.iter().copied().map(Resource::Mesh))
            .chain(mm.iter().copied().map(Resource::Multimesh))
            .chain(pt.iter().copied().map(Resource::Particles));
        let (resources, resource_roots) = self.dependencies.affected(changed_resources);
        texture.extend(resources.iter().filter_map(|r| match r {
            Resource::Texture(id) => Some(*id),
            _ => None,
        }));
        if reset || !viewport_changes.is_empty() {
            dirty.extend(state.items.keys().copied());
        } else {
            dirty.extend(resource_roots);
        }
        if !delta.skeletons_upserted.is_empty() || !delta.skeletons_removed.is_empty() {
            dirty.extend(self.lowered.iter().filter_map(|(&id, old)| {
                let item = state.items.get(&id)?;
                super::skin::changed(state, delta, item, old).then_some(id)
            }));
        }
        dirty = descendants(&dirty, &self.children);
        self.lowered.retain(|id, _| state.items.contains_key(id));
        self.lowered_versions
            .retain(|id, _| state.items.contains_key(id));
        self.classes
            .items
            .retain(|id, _| state.items.contains_key(id));
        self.classes
            .rects
            .retain(|id, _| state.items.contains_key(id));
        self.classes
            .draws
            .retain(|id, _| state.items.contains_key(id));
        let tables = SharedTables(state, payloads, dynamic, native_particles);
        for &id in &dirty {
            if let Some(item) = state.items.get(&id) {
                let geometry_changed = item.commands.list.iter().any(|c| {
                    c.tex().is_some_and(|t| texture.contains(&t))
                        || matches!(c, Command::Mesh { mesh: m, .. } if mesh.contains(m))
                        || matches!(c, Command::Multimesh { multimesh: m, .. } if mm.contains(m)
                            || state.multimeshes.get(m).and_then(|m| m.mesh).is_some_and(|m| mesh.contains(&m)))
                        || matches!(c, Command::Particles { particles: p, .. } if pt.contains(p)
                            || state.particles.get(p).and_then(|p| p.draw_passes.first().copied().flatten()).is_some_and(|m| mesh.contains(&m)))
                });
                if self.lowered_versions.get(&id) != Some(&item.content_version) || geometry_changed
                    || self.lowered.get(&id).is_some_and(|old| super::skin::changed(state, delta, item, old))
                {
                    self.lowered
                        .insert(id, lower_shared(item, &tables));
                    self.lowered_versions.insert(id, item.content_version);
                    self.lowered_items += 1;
                }
            }
        }
        let changed = classify_items(
            state,
            viewport,
            &self.passes,
            payloads,
            &self.lowered,
            dirty.iter().copied(),
            requested,
        );
        self.classified_items += changed.items.len() as u64;
        self.classes.items.extend(changed.items);
        self.classes.rects.extend(changed.rects);
        self.classes.draws.extend(changed.draws);
        let Some(reference) = reference else { return };
        let delivery_changed = self
            .diagnostic
            .as_ref()
            .is_some_and(|d| d.delivery != reference.delivery || d.kept != reference.kept);
        if reset || self.diagnostic.is_none() || delivery_changed {
            // Rebuilding refreshes every affected texture and its lowered users together.
            self.diagnostic = Some(diagnostic(reference));
        }
        let diagnostic = self.diagnostic.as_mut().unwrap();
        let programs_changed = diagnostic.programs != reference.programs;
        if programs_changed {
            diagnostic
                .programs
                .retain(|hash, _| reference.programs.contains_key(hash));
            for (&hash, entry) in &reference.programs {
                diagnostic.set_program(hash, entry.clone());
            }
        }
        // Classification is an oracle over current inputs, so it must not inherit an older
        // image when the normal retained renderer keeps one for a now-unavailable texture.
        for id in texture.union(&pixels_changed) {
            if reference.kept.contains_key(id) {
                continue;
            }
            if diagnostic.resident.remove(id).is_some() {
                diagnostic.restore_resized.push(*id);
            }
        }
        let mut diagnostic_delta = delta.clone();
        diagnostic_delta
            .textures_upserted
            .extend(texture.iter().copied());
        diagnostic_delta
            .textures_upserted
            .extend(pixels_changed.iter().copied());
        diagnostic_delta.textures_upserted.sort_unstable();
        diagnostic_delta.textures_upserted.dedup();
        diagnostic_delta
            .meshes_upserted
            .extend(mesh.iter().copied());
        diagnostic_delta.meshes_upserted.sort_unstable();
        diagnostic_delta.meshes_upserted.dedup();
        diagnostic.apply(state, &diagnostic_delta, payloads);
        // Opacity may be learned after upload, with no new wire texture version.
        for id in &pixels_changed {
            if let Some(resident) = diagnostic.resident.get_mut(id) {
                if let Some(pixels) = resident.hash.and_then(|h| payloads.textures.get(&h)) {
                    resident.opacity = pixels.opacity.clone();
                }
            }
        }
        let web_dirty = reset
            || delivery_changed
            || !dirty.is_empty()
            || programs_changed
            || !pixels_changed.is_empty()
            || !delta.multimeshes_upserted.is_empty()
            || !delta.multimeshes_removed.is_empty()
            || !delta.particles_upserted.is_empty()
            || !delta.particles_removed.is_empty()
            || delta.defaults_changed;
        if web_dirty {
            for set in self.classes.items.values_mut() {
                set.remove("noop");
                set.remove("covered");
            }
            for (id, set) in classify(state, diagnostic).items {
                self.classes.items.entry(id).or_default().extend(set);
            }
            self.web_refreshes += 1;
        }
        diagnostic.list.consumed();
        if let Some(set) = diagnostic.surfaces.as_mut() {
            set.consumed();
        }
    }
}

impl Ablation {
    /// Original-state classes, cached independently of the projected output.
    pub fn classify_cached(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        payloads: &PayloadStore,
        reference: &Applier,
    ) -> &Classes {
        let cache = self.cache.get_or_insert_with(Default::default);
        if !self.actions.is_empty() {
            cache.update_requested(
                state,
                delta,
                payloads,
                *reference.viewport(),
                &payloads.dynamic,
                Some(reference),
                &self.actions,
                false,
            );
        } else {
            cache.update(
                state,
                delta,
                payloads,
                *reference.viewport(),
                &payloads.dynamic,
                Some(reference),
                None,
                false,
            );
        }
        &cache.classes
    }

    pub fn cache_counts(&self) -> (u64, u64, u64) {
        self.cache.as_ref().map_or((0, 0, 0), |c| {
            (c.classified_items, c.lowered_items, c.web_refreshes)
        })
    }
}

/// Revisit or reapply through the selector, including deferred-payload surface rebuilds.
/// A prepared transaction owns the next apply; a conditional revisit also needs a reason.
pub fn revisit_web(
    ablation: &mut Ablation,
    state: &ResolvedState,
    payloads: &PayloadStore,
    applier: &mut Applier,
    always: bool,
) -> bool {
    if applier.prepared || (!always && !applier.needs_revisit(state, payloads)) {
        return false;
    }
    let empty = TxDelta {
        seq: state.seq,
        ..TxDelta::default()
    };
    applier.prepare(state, &empty);
    applier.absorb_deferred(state, payloads);
    apply_web(ablation, state, &empty, payloads, applier);
    true
}

/// Web diagnostic entry point. A separate lowering sees the original content every frame,
/// so selector feedback cannot change next frame's matches.
pub fn apply_web(
    ablation: &mut Ablation,
    state: &ResolvedState,
    delta: &TxDelta,
    payloads: &PayloadStore,
    applier: &mut Applier,
) {
    let effective_delta = applier.merged.as_ref().unwrap_or(delta).clone();
    let delta = &effective_delta;
    let mut cache = ablation.cache.take().unwrap_or_default();
    let web = ablation
        .actions
        .iter()
        .any(|a| matches!(a.class.as_str(), "noop" | "covered"));
    cache.update_requested(
        state,
        delta,
        payloads,
        *applier.viewport(),
        &payloads.dynamic,
        web.then_some(&*applier),
        &ablation.actions,
        false,
    );
    let (projected, changed) = ablation.project_cached(state, delta, &cache.classes);
    let mut effective = delta.clone();
    effective.items_upserted.extend(changed);
    effective.items_upserted.sort_unstable();
    effective.items_upserted.dedup();
    effective.items_commands.extend(changed);
    effective.items_commands.sort_unstable();
    effective.items_commands.dedup();
    // Preserve the adapter's named set: preparing twice consumes names.take_changed() twice.
    if !applier.prepared {
        applier.prepare(state, delta);
    }
    applier.merged = Some(effective.clone());
    applier.apply(projected, &effective, payloads);
    ablation.cache = Some(cache);
}

/// Replace a diagnostic selection without losing the last applied projection. Keeping the
/// projection lets the next apply restore items selected by the previous arm. Classification
/// caches and totals belong to the new selection; an unused empty selector keeps the plain path.
/// A mid-run swap does not reach a retained once snapshot; callers reset() first.
pub fn set_ablate(slot: &mut Option<Ablation>, selector: &str) -> Result<(), String> {
    let next = Ablation::parse(selector)?;
    if let Some(current) = slot.as_mut() {
        current.actions = next.actions;
        current.totals = next.totals;
        current.cache = None;
    } else if !next.actions.is_empty() {
        *slot = Some(next);
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use crate as fixture_core;
    include!("ablation_fixture.rs");
    include!("ablation_canvas_tests.rs");
    include!("ablation_resource_tests.rs");
    use fixture_core::apply::ablation::{
        apply_web, classify, classify_fresh, classify_shared, revisit_web, Ablation,
    };

    #[test]
    fn runtime_selection_restores_the_previous_projection() {
        let (s, mut a, store) = synthetic();
        let mut slot = None;
        super::set_ablate(&mut slot, "").unwrap();
        assert!(
            slot.is_none(),
            "an unused selector must keep the plain path"
        );
        a.apply(&s, &full_delta(&s), &store);
        a.list.consumed();
        super::set_ablate(&mut slot, "drop:text").unwrap();
        let selector = slot.as_mut().unwrap();
        apply_web(selector, &s, &TxDelta::default(), &store, &mut a);
        assert!(selector.projected(&s).items[&6].commands.list.is_empty());
        a.list.consumed();
        assert!(super::set_ablate(&mut slot, "bad").is_err());
        assert_eq!(slot.as_ref().unwrap().actions[0].class, "text");
        super::set_ablate(&mut slot, "drop:alpha0").unwrap();
        let selector = slot.as_mut().unwrap();
        assert!(selector.cache.is_none());
        apply_web(selector, &s, &TxDelta::default(), &store, &mut a);
        assert_eq!(
            selector.projected(&s).items[&6].commands,
            s.items[&6].commands
        );
        assert!(selector.projected(&s).items[&4].commands.list.is_empty());
        a.list.consumed();
        super::set_ablate(&mut slot, "").unwrap();
        let selector = slot.as_mut().unwrap();
        apply_web(selector, &s, &TxDelta::default(), &store, &mut a);
        for (&id, item) in &s.items {
            assert_eq!(selector.projected(&s).items[&id].commands, item.commands);
        }
    }

    #[test]
    fn regression_drop_text_preserves_owner_group_and_child() {
        let (s, mut a, store) = grouped_text();
        a.apply(&s, &full_delta(&s), &store);
        assert!(a.groups.contains_key(&6));
        let mut selector = Ablation::parse("drop:text").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert!(
            a.groups.contains_key(&6),
            "drop:text disabled the owner's group"
        );
        let projected = &selector.projection.as_ref().unwrap().state;
        assert!(!projected.items[&6].commands.list.iter().any(super::is_draw));
        let child_row = a.items[&11].row;
        assert!(a.list.draws.iter().any(|d| a.list.vertices
            [a.list.indices[d.first_index as usize] as usize]
            .item
            == child_row));
    }

    #[test]
    fn regression_drop_particles_keeps_clipped_child_and_bounds() {
        let (s, mut a, store) = clipped_multimesh();
        let mut selector = Ablation::parse("drop:particles").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert!(
            a.attach.iter().any(|i| i.item == 2),
            "zero multimesh rect clipped the child"
        );
        assert_eq!(a.list.draws.len(), 1, "only the unmatched child draws");
        let stats: serde_json::Value = serde_json::from_str(&selector.json()).unwrap();
        assert!(stats[0]["draws_removed"].as_u64().unwrap() > 0);
        assert_eq!(
            stats[0]["matched_bounds_px"],
            serde_json::json!([0.0, 0.0, 8.0, 8.0])
        );
        assert_eq!(
            selector.cache.as_ref().unwrap().classes.rects[&1],
            [0.0, 0.0, 8.0, 8.0]
        );
    }

    #[test]
    fn regression_instanced_cache_watches_state_and_late_bodies() {
        let (mut s, a, mut store) = clipped_multimesh();
        let mut selector = Ablation::parse("drop:particles").unwrap();
        assert_eq!(
            selector
                .classify_cached(&s, &full_delta(&s), &store, &a)
                .rects[&1],
            [0.0, 0.0, 8.0, 8.0]
        );
        s.multimeshes.get_mut(&1).unwrap().custom_aabb = Some([0.0, 0.0, 0.0, 12.0, 9.0, 0.0]);
        let delta = TxDelta {
            multimeshes_upserted: vec![1],
            ..TxDelta::default()
        };
        assert_eq!(
            selector.classify_cached(&s, &delta, &store, &a).rects[&1],
            [0.0, 0.0, 12.0, 9.0]
        );
        s.multimeshes.get_mut(&1).unwrap().custom_aabb = None;
        let delta = TxDelta {
            multimeshes_upserted: vec![1],
            ..TxDelta::default()
        };
        assert_eq!(
            selector.classify_cached(&s, &delta, &store, &a).rects[&1],
            [0.0, 0.0, 8.0, 8.0]
        );
        let f = [1.0_f32, 0.0, 0.0, 4.0, 0.0, 1.0, 0.0, 0.0];
        let bytes: Vec<_> = f.iter().flat_map(|f| f.to_le_bytes()).collect();
        store.multimeshes.ingest(
            &s,
            &[fixture_core::validate::MmBufferRef {
                multimesh: 1,
                start: 0,
                floats: 8,
            }],
            &bytes,
        );
        assert_eq!(
            selector
                .classify_cached(&s, &TxDelta::default(), &store, &a)
                .rects[&1],
            [4.0, 0.0, 8.0, 8.0]
        );
        s.items.get_mut(&1).unwrap().commands.list = vec![Command::Particles {
            particles: 1,
            tex: None,
        }];
        s.items.get_mut(&1).unwrap().content_version += 1;
        let mut f = [0.0; 31];
        f[13] = 8.0;
        f[14] = 8.0;
        s.particles.insert(
            1,
            Particles {
                id: 1,
                origin: Origin::Created,
                status: EntryStatus::Ok,
                reason: None,
                version: 1,
                mode: ParticlesMode::D2,
                emitting: true,
                amount: 1,
                one_shot: false,
                fixed_fps: 0,
                interpolate: false,
                fractional_delta: false,
                local: false,
                draw_order: ParticlesDrawOrder::Index,
                transform_align: ParticlesTransformAlign::Disabled,
                trails: false,
                trail_poses: 0,
                seed: 0,
                restarts: 0,
                emits: 0,
                process_requests: 0,
                process_material: None,
                draw_passes: vec![Some(1)],
                subemitter: None,
                floats: Some(ParticleFloats::from_wire(&f)),
            },
        );
        let delta = TxDelta {
            items_upserted: vec![1],
            particles_upserted: vec![1],
            ..TxDelta::default()
        };
        assert_eq!(
            selector.classify_cached(&s, &delta, &store, &a).draws[&1],
            0
        );
        store.particles.set(1, &[0.0; 16]);
        let classes = selector.classify_cached(&s, &TxDelta::default(), &store, &a);
        assert_eq!(classes.draws[&1], 1);
        assert_eq!(classes.rects[&1], [0.0, 0.0, 8.0, 8.0]);
        assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
    }

    #[test]
    fn synthetic_classes_and_projection() {
        let (s, mut a, store) = synthetic();
        a.apply(&s, &full_delta(&s), &store);
        let mut classes = classify_shared(&s, *a.viewport(), &store);
        for (id, set) in classify(&s, &mut a).items {
            classes.items.entry(id).or_default().extend(set);
        }
        for (id, class) in [
            (1, "covered"),
            (3, "noop"),
            (4, "alpha0"),
            (5, "particles"),
            (6, "text"),
            (7, "clipgroup"),
            (8, "screenreader"),
            (9, "fullscreen"),
        ] {
            assert!(
                classes.items[&id].contains(class),
                "{id} missing {class}: {:?}",
                classes.items
            );
        }
        let mut selector = Ablation::parse("drop:noop,plain:shader:02,drop:clipgroup").unwrap();
        assert_eq!(
            selector.matched(&classes),
            vec![vec![3, 4, 10], vec![8], vec![7]]
        );
        let projected = selector.project(&s, &classes);
        assert!(projected.items[&3].commands.list.is_empty());
        assert_eq!(projected.items[&8].material, None);
        assert!(projected.items[&7].canvas_group.is_none());
        assert_eq!(projected.items[&10].parent, s.items[&10].parent);
        assert_eq!(projected.items[&3].custom_rect_rect, [0.0, 0.0, 64.0, 32.0]);
    }

    #[test]
    fn web_entrypoint_uses_the_shared_matches_and_updates_unchanged_items() {
        let (s, mut a, store) = synthetic();
        let mut selector = Ablation::parse("drop:noop,plain:shader:02").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        let totals: serde_json::Value = serde_json::from_str(&selector.json()).unwrap();
        assert_eq!(totals[0]["first_item_ids"], serde_json::json!([3, 4, 10]));
        assert_eq!(totals[1]["first_item_ids"], serde_json::json!([8]));
        let mut selector = Ablation::parse("plain:shader:01").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert!(a
            .list
            .draws
            .iter()
            .all(|d| d.program == 0 || a.binding_key(d.program - 1).unwrap().material != 1));
        a.list.consumed();
        apply_web(&mut selector, &s, &TxDelta::default(), &store, &mut a);
        assert_eq!(a.stats.relowered, 0, "unchanged apply must reuse lowering");
        assert!(a
            .list
            .draws
            .iter()
            .all(|d| d.program == 0 || a.binding_key(d.program - 1).unwrap().material != 1));
    }

    #[test]
    fn retained_projection_restores_matches_and_preserves_clip() {
        let (mut s, mut a, store) = synthetic();
        a.cover_walk = false;
        s.items.get_mut(&1).unwrap().clip = true;
        let mut selector = Ablation::parse("drop:alpha0,plain:shader:02").unwrap();
        let mut delta = full_delta(&s);
        for step in 0..5 {
            let classes = classify_shared(&s, viewport(), &store);
            let mut oracle = Ablation::parse("drop:alpha0,plain:shader:02").unwrap();
            let expected = oracle.project(&s, &classes);
            apply_web(&mut selector, &s, &delta, &store, &mut a);
            let projected = &selector.projection.as_ref().unwrap().state;
            let mut normalized = projected.clone();
            for (&id, item) in &expected.items {
                normalized.items.get_mut(&id).unwrap().content_version = item.content_version;
            }
            assert_eq!(normalized, expected, "projection at step {step}");
            assert!(a.items[&1].clip_eff, "unchanged clip survives projection");
            let count = selector.projected_items();
            a.list.consumed();
            apply_web(&mut selector, &s, &TxDelta::default(), &store, &mut a);
            assert_eq!(selector.projected_items(), count);
            assert_eq!(a.stats.relowered, 0);
            assert!(a.items[&1].clip_eff);
            a.list.consumed();
            // The command version stays unchanged while alpha changes class membership.
            s.items.get_mut(&4).unwrap().self_modulate[3] = if step % 2 == 0 { 1.0 } else { 0.0 };
            s.materials.get_mut(&2).unwrap().shader = if step % 2 == 0 { None } else { Some(2) };
            delta = TxDelta {
                items_upserted: vec![4],
                materials_upserted: vec![2],
                ..TxDelta::default()
            };
        }
    }

    #[test]
    fn invalid_selectors_are_errors() {
        for text in [
            "plain:text",
            "drop:shader:",
            "drop:unknown",
            "drop:noop,drop:noop",
            "ablate=drop:noop",
        ] {
            assert!(Ablation::parse(text).is_err(), "{text}");
        }
    }

    #[test]
    fn prepared_new_texture_survives_ablation() {
        let (mut s, mut a, store) = synthetic();
        a.cover_walk = false;
        let textured = s.items[&9].commands.clone();
        s.items.get_mut(&6).unwrap().commands = Commands::default();
        s.items.get_mut(&9).unwrap().commands = Commands::default();
        a.apply(&s, &full_delta(&s), &store);
        assert!(!a.texture_named(5));
        a.list.consumed();
        s.items.get_mut(&9).unwrap().commands = textured;
        s.items.get_mut(&9).unwrap().content_version += 1;
        let delta = TxDelta {
            items_upserted: vec![9],
            items_commands: vec![9],
            ..TxDelta::default()
        };
        a.prepare(&s, &delta);
        assert_eq!(a.prepared_textures().collect::<Vec<_>>(), vec![5]);
        let mut selector = Ablation::parse("drop:alpha0").unwrap();
        apply_web(&mut selector, &s, &delta, &store, &mut a);
        assert!(
            a.resident.contains_key(&5),
            "newly named texture must remain resident"
        );
        assert_eq!(a.stats.texture_uploads, 1);
        assert!(
            a.list.draws.iter().any(|d| d.texture == 5),
            "newly named texture must draw"
        );
    }

    #[test]
    fn regression_mesh_drop_preserves_custom_aabb_clip() {
        let (mut s, mut a, store) = clipped_multimesh();
        s.items.get_mut(&1).unwrap().commands.list = vec![Command::Mesh {
            mesh: 1,
            tex: None,
            transform: geom::IDENTITY,
            modulate: [1.0; 4],
        }];
        s.meshes.get_mut(&1).unwrap().custom_aabb = [0.0, 0.0, 0.0, 64.0, 32.0, 0.0];
        s.items.get_mut(&2).unwrap().commands = rect_cmds([32.0, 16.0, 8.0, 8.0], [1.0; 4]);
        a.cover_walk = false;
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.list.draws.len(), 2, "base draws parent and child");
        let mut selector = Ablation::parse("drop:mesh").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert_eq!(
            a.list.draws.len(),
            1,
            "custom AABB must keep the unmatched child drawn"
        );
        assert_eq!(a.list.draws[0].scissor, [0, 0, 64, 32]);
    }

    #[test]
    fn regression_clipgroup_bounds_cover_exposed_child() {
        for own_draw in [false, true] {
            let mut owner = item(1, ON_ROOT, Commands::default());
            owner.clip = true;
            owner.custom_rect = true;
            owner.custom_rect_rect = [0.0, 0.0, 8.0, 8.0];
            owner.children = vec![2];
            if own_draw {
                owner.commands = rect_cmds([0.0, 0.0, 8.0, 8.0], [1.0; 4]);
            }
            let child = item(
                2,
                Parent {
                    kind: ParentKind::Item,
                    id: 1,
                },
                rect_cmds([32.0, 16.0, 8.0, 8.0], [1.0; 4]),
            );
            let s = state_with(vec![owner, child]);
            let store = PayloadStore::default();
            let mut a = Applier::new(viewport());
            a.cover_walk = false;
            a.apply(&s, &full_delta(&s), &store);
            assert_eq!(a.list.draws.len(), 1 + usize::from(own_draw));
            assert!(a.list.draws.iter().all(|d| d.scissor == [0, 0, 8, 8]));
            let mut selector = Ablation::parse("drop:clipgroup").unwrap();
            apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
            assert_eq!(a.list.draws.len(), 1, "removing the clip exposes its child");
            assert_eq!(
                a.list.draws[0].flags & gsw_canvas_draw_list::DRAW_SCISSOR,
                0
            );
            let json: serde_json::Value = serde_json::from_str(&selector.json()).unwrap();
            assert_eq!(
                json[0]["matched_bounds_px"],
                serde_json::json!([0.0, 0.0, 64.0, 32.0]),
                "bounds must include the newly exposed child, even without owner draws"
            );
            assert_eq!(json[0]["bounds_complete"], false);
        }
    }

    #[test]
    fn mesh_selector_and_screen_bounds() {
        let (mut s, mut a, store) = synthetic();
        let it = s.items.get_mut(&1).unwrap();
        it.xform = [1.0, 0.0, 0.0, 1.0, 12.0, 4.0];
        it.commands.list = vec![Command::Mesh {
            mesh: 99,
            tex: None,
            transform: geom::IDENTITY,
            modulate: [1.0; 4],
        }];
        let mut selector = Ablation::parse("drop:mesh").unwrap();
        let classes = classify_shared(&s, viewport(), &store);
        assert_eq!(selector.matched(&classes), vec![vec![1]]);
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert!(Ablation::parse("plain:mesh").is_err());
        // Rects are screen pixels after canvas/item transforms, clamped to the viewport.
        let mut selector = Ablation::parse("plain:shader:02").unwrap();
        s.items.get_mut(&8).unwrap().xform = [1.0, 0.0, 0.0, 1.0, 12.0, 4.0];
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        let totals: serde_json::Value = serde_json::from_str(&selector.json()).unwrap();
        assert_eq!(
            totals[0]["matched_bounds_px"],
            serde_json::json!([12.0, 4.0, 52.0, 28.0])
        );
        assert_eq!(totals[0]["item_ids"], serde_json::json!([8]));
        assert_eq!(
            totals[0]["shader_hash_prefixes"],
            serde_json::json!(["0202020202020202"])
        );
        selector.reset_totals();
        let totals: serde_json::Value = serde_json::from_str(&selector.json()).unwrap();
        assert_eq!(totals[0]["matched_bounds_px"], serde_json::Value::Null);
    }

    #[test]
    fn plain_skips_and_counts_missing_children() {
        let (mut s, _, store) = synthetic();
        s.items.get_mut(&8).unwrap().children.push(999);
        let classes = classify_shared(&s, viewport(), &store);
        let mut selector = Ablation::parse("plain:shader:02").unwrap();
        let projected = selector.project(&s, &classes);
        assert_eq!(projected.items[&8].material, None);
        let totals: serde_json::Value = serde_json::from_str(&selector.json()).unwrap();
        assert_eq!(totals[0]["skipped_missing_children"], 1);
        selector.reset_totals();
        let totals: serde_json::Value = serde_json::from_str(&selector.json()).unwrap();
        assert_eq!(totals[0]["skipped_missing_children"], 0);
    }

    #[test]
    fn shared_classifier_lowers_dynamic_meshes_without_payload_hashes() {
        use fixture_core::{
            validate::{Accepted, Options, Validator},
            wire,
        };
        let data = include_bytes!("../../../protocol/golden-24/scene-inline.rs24");
        let spans = wire::split_records(data, 24).unwrap();
        let mut v =
            Validator::new(spans[0].bytes(data), spans[0].offset, Options::new(24)).unwrap();
        let mut store = PayloadStore::default();
        let mut cache = Ablation::default();
        let reference = Applier::new(viewport());
        let mut checked = 0;
        for span in &spans[1..] {
            let rec = span.bytes(data);
            match v.accept(rec, span.offset).unwrap() {
                Accepted::Resource { hash } => {
                    if let Some(body) = v.inline_payload(&hash) {
                        if fixture_core::payload::payload_kind(body, 24)
                            != fixture_core::payload::PayloadKind::Ktx2
                        {
                            store.provide(body, &hash, 24, false).unwrap();
                        }
                    }
                }
                Accepted::Transaction => {
                    store.accept_transaction(&v, rec).unwrap();
                    assert_cache_matches_fresh(
                        &mut cache,
                        v.state(),
                        v.delta(),
                        &store,
                        &reference,
                    );
                    let classes = classify_shared(v.state(), viewport(), &store);
                    for (&id, item) in &v.state().items {
                        if item.commands.list.iter().any(|c| matches!(c, Command::Mesh { mesh, .. }
                            if v.state().meshes.get(mesh).is_some_and(|m| m.is_dynamic() && m.status == EntryStatus::Ok))) {
                            assert!(classes.items[&id].contains("mesh"));
                            assert!(classes.draws[&id] > 0, "dynamic mesh item {id} at {}", v.state().seq);
                            checked += 1;
                        }
                    }
                }
                _ => {}
            }
        }
        assert!(checked > 0);
    }

    fn surface_fixture() -> (ResolvedState, Applier, PayloadStore) {
        let (mut s, mut a, store) = synthetic();
        a.cover_walk = false;
        s.version = 16;
        for id in [2, 3, 4, 5, 6, 7, 8, 10] {
            s.items.remove(&id);
        }
        s.items.get_mut(&1).unwrap().parent = Some(Parent {
            kind: ParentKind::Canvas,
            id: 2,
        });
        s.canvases.get_mut(&1).unwrap().items = vec![9];
        let mut canvas = root();
        canvas.id = 2;
        canvas.root = false;
        canvas.attached = false;
        canvas.items = vec![1];
        s.canvases.insert(2, canvas);
        let t = s.textures.get_mut(&5).unwrap();
        t.kind = TextureKind::Viewport;
        t.hash = None;
        t.viewport = Some(2);
        t.width = 64;
        t.height = 32;
        s.viewports.insert(
            2,
            ViewportSurface {
                id: 2,
                origin: Origin::Created,
                parent: Some(0),
                active: true,
                active_seq: 1,
                size: [64, 32],
                transparent: true,
                update: ViewportUpdate::Always,
                once_seq: 0,
                clear: ViewportClear::Always,
                clear_seq: 0,
                disable_2d: false,
                renders_3d: false,
                hdr_2d: false,
                msaa_2d: 0,
                canvas_cull_mask: u32::MAX,
                default_texture_filter: Filter::Linear,
                default_texture_repeat: Repeat::Disabled,
                snap_2d: [false; 2],
                canvases: vec![ViewportCanvas {
                    canvas: 2,
                    layer: 0,
                    sublayer: 0,
                }],
                global_xform: geom::IDENTITY,
                canvas_xforms: vec![geom::IDENTITY],
            },
        );
        (s, a, store)
    }

    #[test]
    fn regression_selector_reapply_keeps_surface_dropped() {
        let (mut s, mut a, mut store) = surface_fixture();
        s.items.get_mut(&1).unwrap().material = Some(2);
        let mut selector = Ablation::parse("drop:shader:02").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert!(a
            .surfaces
            .as_ref()
            .unwrap()
            .applier(2)
            .unwrap()
            .list
            .draws
            .is_empty());
        a.list.consumed();
        a.surfaces.as_mut().unwrap().consumed();
        // A deferred arrival rebuilds every retained surface, even without a wire delta.
        let hash = Hash([77; 32]);
        a.defer(hash);
        store
            .shaders
            .insert(hash, "shader_type canvas_item;".into());
        assert!(revisit_web(&mut selector, &s, &store, &mut a, false));
        assert!(a
            .surfaces
            .as_ref()
            .unwrap()
            .applier(2)
            .unwrap()
            .list
            .draws
            .is_empty());
        a.surfaces_rebuild = true;
        assert!(revisit_web(&mut selector, &s, &store, &mut a, true));
        assert!(a
            .surfaces
            .as_ref()
            .unwrap()
            .applier(2)
            .unwrap()
            .list
            .draws
            .is_empty());
    }

    #[test]
    fn regression_diagnostic_variant_delivery_and_kept() {
        let (mut s, mut a, mut store) = synthetic();
        for id in [1, 2, 3, 4, 5, 6, 7, 8, 10] {
            s.items.remove(&id);
        }
        s.items.get_mut(&9).unwrap().draw_index = 0;
        let mut cover = item(11, ON_ROOT, rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4]));
        cover.draw_index = 1;
        s.items.insert(11, cover);
        s.canvases.get_mut(&1).unwrap().items = vec![9, 11];
        let decoded = s.textures[&5].hash.unwrap();
        let block = Hash([88; 32]);
        s.textures
            .get_mut(&5)
            .unwrap()
            .variants
            .push(TextureVariant {
                encoding: VariantEncoding::Block,
                opacity: None,
                hash: block,
                payload_bytes: 8,
                format: Some("DXT1".into()),
                params: None,
            });
        let mut pixels = store.textures.remove(&decoded).unwrap();
        pixels.format = "DXT1".into();
        pixels.compressed = Some(vec![0; 8].into());
        pixels.data_len = 8;
        store.textures.insert(block, pixels);
        a.delivery = crate::delivery::DeliveryPrefs::parse("block,decoded", "s3tc").unwrap();
        a.apply(&s, &full_delta(&s), &store);
        assert!(classify(&s, &mut a).items[&9].contains("covered"));
        let mut selector = Ablation::parse("drop:covered").unwrap();
        assert!(classify_fresh(&s, &store, &a).items[&9].contains("covered"));
        assert!(selector
            .classify_cached(&s, &full_delta(&s), &store, &a)
            .items[&9]
            .contains("covered"));
        // Policy changes without a transaction must invalidate the retained diagnostic.
        a.delivery = crate::delivery::DeliveryPrefs::default();
        assert!(!selector
            .classify_cached(&s, &TxDelta::default(), &store, &a)
            .items[&9]
            .contains("covered"));
        a.kept.insert(5, block);
        assert!(classify_fresh(&s, &store, &a).items[&9].contains("covered"));
        assert!(selector
            .classify_cached(&s, &TxDelta::default(), &store, &a)
            .items[&9]
            .contains("covered"));
        a.kept.clear();
        assert!(!selector
            .classify_cached(&s, &TxDelta::default(), &store, &a)
            .items[&9]
            .contains("covered"));
    }

    #[test]
    fn regression_surface_bounds_are_conservative_root_bounds() {
        let (mut s, mut a, store) = surface_fixture();
        s.viewports.get_mut(&2).unwrap().size = [16, 8];
        s.items.get_mut(&1).unwrap().material = Some(2);
        s.items.get_mut(&1).unwrap().commands = rect_cmds([0.0, 0.0, 16.0, 8.0], [1.0; 4]);
        s.items.get_mut(&9).unwrap().commands.list = vec![Command::TextureRect {
            tex: Some(5),
            tile: false,
            transpose: false,
            rect: [32.0, 16.0, 32.0, 16.0],
            modulate: [1.0; 4],
        }];
        let mut selector = Ablation::parse("drop:shader:02").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        let json: serde_json::Value = serde_json::from_str(&selector.json()).unwrap();
        assert_eq!(json[0]["bounds_complete"], false);
        assert_eq!(json[0]["surface_only_matches"], 1);
        assert_eq!(
            json[0]["matched_bounds_px"],
            serde_json::json!([0.0, 0.0, 64.0, 32.0])
        );
    }

    #[test]
    fn regression_fullscreen_rejects_overlapping_half_mesh() {
        let (mut s, a, mut store) = synthetic();
        let (meshes, _, mesh_store) = clipped_multimesh();
        s.meshes = meshes.meshes;
        let hash = Hash([42; 32]);
        let mut mesh = mesh_store.meshes[&hash].clone();
        mesh.positions = vec![[0.0, 0.0], [32.0, 0.0], [32.0, 32.0], [0.0, 32.0]];
        mesh.indices = Some(vec![0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3]);
        mesh.uvs = Some(vec![[0.0; 2]; 4]);
        mesh.aabb = [0.0, 0.0, 0.0, 32.0, 32.0, 0.0];
        store.meshes.insert(hash, mesh);
        s.items.get_mut(&1).unwrap().commands.list = vec![Command::Mesh {
            mesh: 1,
            tex: Some(5),
            transform: geom::IDENTITY,
            modulate: [1.0; 4],
        }];
        let classes = classify_shared(&s, *a.viewport(), &store);
        assert!(
            classes.items[&9].contains("fullscreen"),
            "full-target rect must match"
        );
        assert!(
            !classes.items[&1].contains("fullscreen"),
            "overlapping half-target quads are only 50% coverage"
        );
    }

    #[test]
    fn regression_surface_alpha_fullscreen_and_noop() {
        let (mut s, mut a, store) = surface_fixture();
        s.items.get_mut(&1).unwrap().self_modulate[3] = 0.0;
        assert!(
            classify_shared(&s, viewport(), &store).items[&1].contains("alpha0"),
            "surface-only alpha0 was missed"
        );
        let mut cache = Ablation::parse("drop:alpha0").unwrap();
        assert_eq!(
            cache.matched(&classify_shared(&s, viewport(), &store)),
            vec![vec![1]]
        );
        assert_cache_matches_fresh(&mut cache, &s, &full_delta(&s), &store, &a);
        s.viewports.get_mut(&2).unwrap().canvas_cull_mask = 0;
        assert_cache_matches_fresh(
            &mut cache,
            &s,
            &TxDelta {
                ..TxDelta::default()
            },
            &store,
            &a,
        );
        assert!(cache
            .cache
            .as_ref()
            .unwrap()
            .classes
            .items
            .get(&1)
            .is_none_or(|c| !c.contains("alpha0")));
        s.viewports.get_mut(&2).unwrap().canvas_cull_mask = u32::MAX;
        assert_cache_matches_fresh(
            &mut cache,
            &s,
            &TxDelta {
                ..TxDelta::default()
            },
            &store,
            &a,
        );
        let mut selector = Ablation::parse("drop:alpha0").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert!(a
            .surfaces
            .as_ref()
            .unwrap()
            .applier(2)
            .unwrap()
            .list
            .draws
            .is_empty());
        s.items.get_mut(&1).unwrap().self_modulate[3] = 1.0;
        s.items.get_mut(&1).unwrap().commands = s.items[&9].commands.clone();
        s.items.get_mut(&1).unwrap().commands.list = vec![Command::TextureRect {
            tex: Some(5),
            tile: false,
            transpose: false,
            rect: [0.0, 0.0, 16.0, 8.0],
            modulate: [1.0; 4],
        }];
        s.viewports.get_mut(&2).unwrap().size = [16, 8];
        assert!(classify_shared(&s, viewport(), &store).items[&1].contains("fullscreen"));
        let mut selector = Ablation::parse("drop:fullscreen").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert!(a
            .surfaces
            .as_ref()
            .unwrap()
            .applier(2)
            .unwrap()
            .list
            .draws
            .is_empty());
        s.items.get_mut(&1).unwrap().material = Some(1);
        let classes = super::classify_fresh(&s, &store, &a);
        assert!(
            classes.items[&1].contains("noop"),
            "surface noop was missed"
        );
        assert!(classes.items[&1].contains("covered"));
    }

    #[test]
    fn selection_reaches_retained_subviewport_draws() {
        let (mut s, mut a, store) = surface_fixture();
        s.items.get_mut(&1).unwrap().material = Some(2);
        let mut selector = Ablation::parse("").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert_eq!(
            a.surfaces
                .as_ref()
                .unwrap()
                .applier(2)
                .unwrap()
                .list
                .draws
                .len(),
            1
        );
        a.list.consumed();
        a.surfaces.as_mut().unwrap().consumed();
        let mut selector = Ablation::parse("drop:shader:02").unwrap();
        let delta = TxDelta {
            items_upserted: vec![1],
            ..TxDelta::default()
        };
        apply_web(&mut selector, &s, &delta, &store, &mut a);
        assert!(a
            .surfaces
            .as_ref()
            .unwrap()
            .applier(2)
            .unwrap()
            .list
            .draws
            .is_empty());
        // Removing the diagnostic selection restores the original own draws, even without commands changing.
        let mut selector = Ablation::parse("").unwrap();
        apply_web(&mut selector, &s, &TxDelta::default(), &store, &mut a);
        assert_eq!(
            a.surfaces
                .as_ref()
                .unwrap()
                .applier(2)
                .unwrap()
                .list
                .draws
                .len(),
            1
        );
    }

    fn assert_cache_matches_fresh(
        selector: &mut Ablation,
        s: &ResolvedState,
        d: &TxDelta,
        store: &PayloadStore,
        a: &Applier,
    ) {
        let fresh = super::classify_fresh(s, store, a);
        let cached = selector.classify_cached(s, d, store, a).clone();
        if selector.actions.is_empty() {
            assert_eq!(cached.items, fresh.items);
            assert_eq!(cached.draws, fresh.draws);
            assert_eq!(cached.rects, fresh.rects);
        } else {
            assert_eq!(selector.matched(&cached), selector.matched(&fresh));
            for id in cached.items.keys() {
                assert_eq!(cached.draws.get(id), fresh.draws.get(id));
                assert_eq!(cached.rects.get(id), fresh.rects.get(id));
            }
        }
    }

    #[test]
    fn alpha_selection_matches_fresh_after_inherited_and_command_changes() {
        let (mut s, a, store) = synthetic();
        let mut selector = Ablation::parse("drop:alpha0").unwrap();
        let mut delta = full_delta(&s);
        for step in 0..9 {
            let fresh = super::classify_fresh(&s, &store, &a);
            let expected = selector.matched(&fresh);
            let cached = selector.classify_cached(&s, &delta, &store, &a).clone();
            assert_eq!(selector.matched(&cached), expected, "step {step}");
            for id in cached.items.keys() {
                assert_eq!(cached.draws.get(id), fresh.draws.get(id));
                assert_eq!(cached.rects.get(id), fresh.rects.get(id));
            }
            delta = TxDelta {
                items_upserted: vec![4],
                items_commands: vec![4],
                ..TxDelta::default()
            };
            match step {
                0 => s.items.get_mut(&4).unwrap().commands = Commands::default(),
                1 => {
                    s.items.get_mut(&4).unwrap().commands =
                        rect_cmds([0.0, 0.0, 2.0, 2.0], [1.0; 4])
                }
                2 => s.items.get_mut(&4).unwrap().modulate[3] = 0.0,
                3 => s.items.get_mut(&4).unwrap().modulate[3] = 0.01,
                4 => {
                    s.items.get_mut(&4).unwrap().self_modulate[3] = f32::from_bits(1);
                }
                5 => {
                    s.canvases.get_mut(&1).unwrap().modulate[3] = 0.0;
                    delta = TxDelta::default();
                }
                6 => {
                    s.items.remove(&4);
                    delta.items_removed = vec![4];
                }
                7 => {
                    s.items.remove(&3);
                    delta = full_delta(&s);
                }
                _ => (),
            }
        }
    }

    #[test]
    fn alpha_selection_ignores_unrelated_geometry_and_transform_changes() {
        let (mut s, mut a, store) = synthetic();
        s.items.get_mut(&4).unwrap().self_modulate[3] = 1.0;
        let mut selector = Ablation::parse("drop:alpha0").unwrap();
        apply_web(&mut selector, &s, &full_delta(&s), &store, &mut a);
        assert_eq!(
            selector.cache_counts().1,
            0,
            "no selected geometry to lower"
        );
        let counts = selector.cache_counts();
        a.list.consumed();
        s.items.get_mut(&1).unwrap().xform[4] += 1.0;
        apply_web(
            &mut selector,
            &s,
            &TxDelta {
                items_upserted: vec![1],
                ..TxDelta::default()
            },
            &store,
            &mut a,
        );
        assert_eq!(
            selector.cache_counts(),
            counts,
            "transforms cannot change alpha membership"
        );
        assert!(selector.cache.as_ref().unwrap().diagnostic.is_none());
    }

    #[test]
    fn cached_unchanged_frame_retains_diagnostic_and_classification() {
        let (s, a, store) = synthetic();
        let mut selector = Ablation::default();
        assert_cache_matches_fresh(&mut selector, &s, &full_delta(&s), &store, &a);
        let counts = selector.cache_counts();
        assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
        assert_eq!(
            selector.cache_counts(),
            counts,
            "unchanged inputs must not be reclassified"
        );
        let diagnostic = selector
            .cache
            .as_ref()
            .unwrap()
            .diagnostic
            .as_ref()
            .unwrap();
        assert_eq!(
            diagnostic.serial, 2,
            "diagnostic applier must survive applies"
        );
        assert_eq!(diagnostic.stats.relowered, 0);
    }

    #[test]
    fn cached_invalidates_resources_payload_arrival_and_programs() {
        let (mut s, mut a, mut store) = synthetic();
        let mut selector = Ablation::default();
        assert_cache_matches_fresh(&mut selector, &s, &full_delta(&s), &store, &a);
        // Shader code can arrive independently of an item or shader-table transaction.
        let code = store.shaders.remove(&Hash([2; 32])).unwrap();
        assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
        store.shaders.insert(Hash([2; 32]), code);
        assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
        s.materials.get_mut(&1).unwrap().shader = Some(2);
        assert_cache_matches_fresh(
            &mut selector,
            &s,
            &TxDelta {
                materials_upserted: vec![1],
                ..TxDelta::default()
            },
            &store,
            &a,
        );
        s.textures.get_mut(&5).unwrap().status = EntryStatus::Unsupported;
        assert_cache_matches_fresh(
            &mut selector,
            &s,
            &TxDelta {
                textures_upserted: vec![5],
                ..TxDelta::default()
            },
            &store,
            &a,
        );
        s.textures.get_mut(&5).unwrap().status = EntryStatus::Ok;
        assert_cache_matches_fresh(
            &mut selector,
            &s,
            &TxDelta {
                textures_upserted: vec![5],
                ..TxDelta::default()
            },
            &store,
            &a,
        );
        // Opacity is an adapter fact, and may be learned after the texture was uploaded.
        let hash = s.textures[&5].hash.unwrap();
        let opacity = store.textures.get_mut(&hash).unwrap().opacity.take();
        assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
        store.textures.get_mut(&hash).unwrap().opacity = opacity;
        assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
        let program = a.program_entry(&Hash([1; 32])).unwrap().clone();
        a.set_program(Hash([2; 32]), program);
        assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
        s.canvases.get_mut(&1).unwrap().modulate[3] = 0.0;
        assert_cache_matches_fresh(
            &mut selector,
            &s,
            &TxDelta {
                canvases_upserted: vec![1],
                ..TxDelta::default()
            },
            &store,
            &a,
        );
        a.viewport.width *= 2;
        assert_cache_matches_fresh(&mut selector, &s, &TxDelta::default(), &store, &a);
    }

    #[test]
    fn cached_invalidates_descendants_and_removed_parents() {
        let (mut s, a, store) = synthetic();
        let mut selector = Ablation::default();
        assert_cache_matches_fresh(&mut selector, &s, &full_delta(&s), &store, &a);
        let counts = selector.cache_counts();
        s.items.get_mut(&3).unwrap().visible = false;
        assert_cache_matches_fresh(
            &mut selector,
            &s,
            &TxDelta {
                items_upserted: vec![3],
                ..TxDelta::default()
            },
            &store,
            &a,
        );
        assert_eq!(
            selector.cache_counts().0 - counts.0,
            2,
            "only parent and child are dirty"
        );
        s.items.remove(&3);
        s.canvases.get_mut(&1).unwrap().items.retain(|&id| id != 3);
        assert_cache_matches_fresh(
            &mut selector,
            &s,
            &TxDelta {
                items_removed: vec![3],
                canvases_upserted: vec![1],
                ..TxDelta::default()
            },
            &store,
            &a,
        );
        s.items.get_mut(&10).unwrap().parent = Some(ON_ROOT);
        s.canvases.get_mut(&1).unwrap().items.push(10);
        assert_cache_matches_fresh(
            &mut selector,
            &s,
            &TxDelta {
                items_upserted: vec![10],
                canvases_upserted: vec![1],
                ..TxDelta::default()
            },
            &store,
            &a,
        );
    }
}

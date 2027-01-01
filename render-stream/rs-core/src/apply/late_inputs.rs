//! Inputs absent from the last picture. A list alone cannot tell us what was
//! omitted, or which wire texture a white or preview sampler stood in for.
use super::*;

#[derive(Clone, PartialEq, Eq, PartialOrd, Ord)]
enum Input {
    Image(Id),
    Mesh(Id, Hash),
    Program(Id, Hash),
    Light(Id, lit_programs::Variant),
    Rows(Id, std::sync::Arc<[Id]>),
}

#[derive(Default)]
pub(super) struct LateInputs(Vec<Input>);

impl LateInputs {
    pub fn is_empty(&self) -> bool {
        self.0.is_empty()
    }

    /// Walk the state only while inputs are in flight. Geometry and even
    /// entire subtrees can be absent from the walk that built the list.
    pub fn capture(
        a: &Applier,
        root: &Applier,
        state: &ResolvedState,
        sampled: &mut Vec<Id>,
        waiting: bool,
    ) -> Self {
        let mut missing = Self::default();
        let lighting = a.lighting_enabled && !state.lights.is_empty();
        let view = a.surface.as_ref().unwrap();
        // Only selected draws request a lighting variant. Taking the request
        // starts the link, so it can be absent from the queue but still pending.
        if lighting {
            for (draw, facts) in a.list.draws.iter().zip(&a.list.draw_lighting) {
                if facts.is_none() {
                    continue;
                }
                if let Some(v) = a
                    .variant(draw)
                    .filter(|&v| root.lit_registry.linked(v).is_none())
                {
                    missing.0.push(Input::Light(view.id, v));
                }
            }
        }
        if !waiting {
            return missing;
        }
        let mut stack = Vec::new();
        for row in &view.rows {
            if let Some(c) = state.canvases.get(&row.canvas) {
                stack.extend_from_slice(&c.items);
            }
        }
        let mut visited = surfaces::IdSet::default();
        let mut textures = Vec::new();
        let mut globals = false;
        let mut mask = 0;
        while let Some(id) = stack.pop() {
            let Some(it) = state.items.get(&id) else {
                continue;
            };
            if !it.visible || it.visibility_layer & a.viewport.cull_mask == 0 || !visited.insert(id)
            {
                continue;
            }
            stack.extend_from_slice(&it.children);
            // These indices name commands and parameters from the state,
            // independently of residency, lowering and culling.
            if let Some(ids) = root.names.per_item.get(&id) {
                textures.extend_from_slice(ids);
            }
            if let Some((_, frame)) = root.flipbooks.as_ref().and_then(|b| b.selected(it)) {
                textures.push(frame.texture);
                textures.extend(flipbook::frame_map(state, frame.texture));
            }
            for &mesh in root.meshes.named_by.get(&id).into_iter().flatten() {
                if let Some(m) = state
                    .meshes
                    .get(&mesh)
                    .filter(|m| m.status == EntryStatus::Ok)
                {
                    for hash in m.surfaces.iter().filter_map(|s| s.hash) {
                        if root.is_deferred(&hash) {
                            missing.0.push(Input::Mesh(mesh, hash));
                        }
                    }
                }
            }
            mask |= it.light_mask;
            let mat = Applier::material_owner(state, it).material;
            let shader = mat
                .and_then(|id| state.materials.get(&id))
                .filter(|m| m.status == EntryStatus::Ok)
                .and_then(|m| m.shader)
                .and_then(|id| state.shaders.get(&id))
                .filter(|s| s.status == EntryStatus::Ok);
            if let Some(ids) = mat.and_then(|mid| root.names.from_material.get(&mid)) {
                textures.extend_from_slice(ids);
            }
            if let Some(s) = shader {
                globals = true;
                if let Some(h) = s.hash {
                    if root.program_entry(&h).is_none()
                        && (root.is_deferred(&h) || root.is_linking(&h))
                    {
                        missing.0.push(Input::Program(s.id, h));
                    }
                }
            }
        }
        // A light function may introduce globals absent from the ordinary program.
        if globals {
            textures.extend(a.globals.iter().filter_map(|p| match p.value {
                crate::state::ParamValue::Tex(id) => Some(id),
                _ => None,
            }));
        }
        if lighting {
            for light in state.lights.values() {
                if light.item_mask & mask != 0 && view.rows.iter().any(|r| r.canvas == light.canvas)
                {
                    textures.push(light.texture);
                }
            }
        }
        textures.sort_unstable();
        textures.dedup();
        for id in textures {
            if let Some(maps) = state
                .textures
                .get(&id)
                .and_then(|t| t.canvas.as_ref())
                .and_then(|c| c.maps)
            {
                for tex in maps.normal.into_iter().chain(maps.specular) {
                    missing.texture(root, state, tex, sampled);
                }
            }
            missing.texture(root, state, id, sampled);
        }
        missing
    }

    fn texture(&mut self, root: &Applier, state: &ResolvedState, wire: Id, sampled: &mut Vec<Id>) {
        for id in [Some(wire)]
            .into_iter()
            .chain(texture_links(state, wire))
            .flatten()
        {
            let Some(t) = state
                .textures
                .get(&id)
                .filter(|t| t.status == EntryStatus::Ok)
            else {
                continue;
            };
            if let Some(v) = t.viewport {
                sampled.push(v);
            }
            // A resident image of another version only stands in for the missing one.
            if root.resident.get(&id).is_none_or(|r| r.version != t.version)
                && (root.delivery.awaits(t)
                    || root
                        .delivery
                        .select(t)
                        .is_some_and(|sel| root.is_deferred(&sel.hash)))
            {
                self.0.push(Input::Image(id));
            }
        }
    }

    /// Only what is still loading: a picture that is not due keeps settled entries.
    pub fn sample(
        &mut self,
        child: &Self,
        root: &Applier,
        state: &ResolvedState,
        store: &PayloadStore,
    ) {
        let start = self.0.len();
        self.0.extend(
            child
                .0
                .iter()
                .filter(|input| input.status(root, state, store).is_none())
                .cloned(),
        );
        // Rows sort last and signal changes only while an input is missing.
        if matches!(self.0.get(start), Some(Input::Rows(..))) {
            self.0.truncate(start);
        }
    }

    pub fn finish(&mut self, view: &crate::state::ViewportSurface) {
        if self.is_empty() {
            return;
        }
        // Retained inputs can move to new ids without another once request.
        // Consumers need the same signal even when their own rows stay put.
        self.0.push(Input::Rows(
            view.id,
            view.canvases.iter().map(|c| c.canvas).collect(),
        ));
        self.0.sort_unstable();
        self.0.dedup();
    }

    /// Follow the current image version. Rebuild on a mesh or program hash
    /// change to record any new dependencies. Drop terminal failures.
    /// `patches_light` tells that the held list takes its own late lights.
    pub fn arrived(
        &mut self,
        id: Id,
        root: &Applier,
        state: &ResolvedState,
        store: &PayloadStore,
        patches_light: bool,
    ) -> bool {
        let mut arrived = false;
        self.0
            .retain(|input| match input.status(root, state, store) {
                Some(true) => {
                    // A light patched into the held list needs a new apply only
                    // in the pictures that sample this one.
                    arrived |= !(patches_light
                        && matches!(input, Input::Light(owner, _) if *owner == id));
                    false
                }
                Some(false) => false,
                None => true,
            });
        // Rows sort last and matter only while a real input is missing.
        if matches!(self.0.first(), Some(Input::Rows(..))) {
            self.0.clear();
        }
        arrived
    }
}

impl Input {
    /// None while loading, then whether the missing input became usable.
    fn status(&self, root: &Applier, state: &ResolvedState, store: &PayloadStore) -> Option<bool> {
        match *self {
            Input::Rows(id, ref rows) => {
                let Some(view) = state.viewports.get(&id) else {
                    return Some(false);
                };
                view.canvases
                    .iter()
                    .map(|c| c.canvas)
                    .ne(rows.iter().copied())
                    .then_some(true)
            }
            Input::Light(_, variant) => root.lit_registry.linked(variant),
            Input::Image(id) => {
                let Some(t) = state
                    .textures
                    .get(&id)
                    .filter(|t| t.status == EntryStatus::Ok)
                else {
                    return Some(false);
                };
                // A same-version payload can remain drawable across a variant change.
                if root
                    .resident
                    .get(&id)
                    .is_some_and(|r| r.version == t.version)
                {
                    return Some(true);
                }
                (root.delivery.select(t).is_none() && !root.delivery.awaits(t)).then_some(false)
            }
            Input::Mesh(id, hash) => {
                let Some(m) = state
                    .meshes
                    .get(&id)
                    .filter(|m| m.status == EntryStatus::Ok)
                else {
                    return Some(false);
                };
                // New content: draw it, and record what that lacks.
                if !m.surfaces.iter().any(|s| s.hash == Some(hash)) {
                    return Some(true);
                }
                store.meshes.contains_key(&hash).then_some(true)
            }
            Input::Program(id, hash) => {
                let Some(s) = state
                    .shaders
                    .get(&id)
                    .filter(|s| s.status == EntryStatus::Ok)
                else {
                    return Some(false);
                };
                if s.hash != Some(hash) {
                    return Some(true);
                }
                root.program_entry(&hash)
                    .map(|entry| matches!(entry, ProgramEntry::Ready(_)))
            }
        }
    }
}

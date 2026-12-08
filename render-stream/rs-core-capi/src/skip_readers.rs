//! Incremental native visibility overrides backed by the shared cover and order proofs.
use crate::plan::{Payloads, Touched};
use gsw_canvas_draw_list::cover::{CoverFacts, ProgramFacts, PxRect};
use gsw_canvas_draw_list::opacity::Opacity;
use render_stream_core::apply::{geom, lower, occlusion, payloads::MeshGeometry};
use render_stream_core::state::*;
use rustc_hash::{FxHashMap as HashMap, FxHashSet as HashSet};

#[derive(Default)]
pub struct SkipReaders {
    initialized: bool,
    readers: HashSet<Id>,
    subtree_readers: HashSet<Id>,
    copies: HashMap<Id, Id>,
    reader_bounds: HashMap<Id, Option<(Id, PxRect)>>,
    eligible: HashMap<Id, (Id, PxRect)>,
    watch: HashMap<(u8, Id), HashSet<Id>>,
    dep_versions: Slots<i64>,
    material_links: Slots<Option<Id>>,
    mesh_facts: HashMap<Id, Mesh>,
    texture_facts: HashMap<Id, (Texture, Option<Hash>)>,
    kinds: Slots<ItemKind>,
    pub changed: HashSet<Id>,
    candidates: Slots<Candidate>,
    claims: HashMap<Id, Claims>,
    candidate_ids: Vec<Id>,
    tick: u64,
    scratch: Scratch,
    orders: HashMap<(Id, Id), Option<bool>>,
    pub hidden: HashMap<Id, (Id, PxRect)>,
    opacity: HashMap<Hash, Option<Opacity>>,
    // Item dependencies include inherited materials and ancestors, for targeted invalidation.
    deps: HashMap<Id, Dependencies>,
    dependents: HashMap<(u8, Id), HashSet<Id>>,
    defaults: Option<(Filter, Repeat, [i32; 4], u32)>,
    pub evaluated: usize,
    pub proofs: usize,
    pub claims_computed: usize,
    pub dirty_seen: usize,
    pub dirty_local_rejects: usize,
    #[cfg(test)]
    pub claims_calls: usize,
    #[cfg(test)]
    pub chain_updates: usize,
    #[cfg(test)]
    pub opacity_builds: usize,
}

// IDs are mapped once to retained slots. Deactivation and ordinary edits only change the
// slot, so a former candidate never causes hash-table removal or reinsertion.
struct Slots<T> {
    index: HashMap<Id, usize>,
    rows: Vec<(Id, Option<T>)>,
}
impl<T> Default for Slots<T> {
    fn default() -> Self { Self { index: HashMap::default(), rows: Vec::new() } }
}
impl<T> Slots<T> {
    fn get(&self, id: &Id) -> Option<&T> { self.rows.get(*self.index.get(id)?)?.1.as_ref() }
    fn get_mut(&mut self, id: &Id) -> Option<&mut T> {
        self.rows.get_mut(*self.index.get(id)?)?.1.as_mut()
    }
    fn insert(&mut self, id: Id, value: T) {
        if let Some(&slot) = self.index.get(&id) { self.rows[slot].1 = Some(value); }
        else { self.index.insert(id, self.rows.len()); self.rows.push((id, Some(value))); }
    }
    fn remove(&mut self, id: &Id) -> Option<T> { self.rows.get_mut(*self.index.get(id)?)?.1.take() }
    fn iter(&self) -> impl Iterator<Item = (&Id, &T)> {
        self.rows.iter().filter_map(|(id, value)| value.as_ref().map(|v| (id, v)))
    }
}

#[derive(Default)]
struct Candidate {
    local: bool,
    bounds: Option<(Id, PxRect)>,
    refresh: bool,
}

#[derive(Default)]
struct Scratch {
    search: HashSet<Id>,
    stale: HashSet<Id>,
    reader_dirty: HashSet<Id>,
    dirty: HashSet<Id>,
    chain_dirty: HashSet<Id>,
    previous: HashMap<Id, (Id, PxRect)>,
    candidates: Vec<Id>,
}

#[derive(Default)]
struct Claims {
    rects: Vec<PxRect>,
    stale: bool,
    last_dirty: u64,
    last_computed: u64,
    due: u64,
    backoff: u8,
    covering: bool,
}
impl Claims {
    fn invalidate(&mut self, tick: u64) {
        self.stale = true;
        if self.last_dirty + 1 < tick || self.covering {
            self.backoff = 0;
            self.due = tick;
        }
        self.last_dirty = tick;
    }
}

#[derive(Clone, Copy, PartialEq)]
struct ItemKind {
    parent: Option<Parent>,
    material: Option<Id>,
    use_parent_material: bool,
    copy: bool,
    xform: [f32; 6],
    modulate: [f32; 4],
    self_modulate: [f32; 4],
    visible: bool,
    clip: bool,
    layer: u32,
    group: Option<CanvasGroup>,
    identity: bool,
    content: i64,
    order: (i64, i64, bool, bool),
    custom: (bool, [f32; 4]),
    sampling: (Filter, Repeat),
}
impl ItemKind {
    fn of(it: &Item) -> Self {
        Self { parent: it.parent, material: it.material,
            use_parent_material: it.use_parent_material, copy: it.copy_to_backbuffer.is_some(),
            xform: it.xform, modulate: it.modulate, self_modulate: it.self_modulate,
            visible: it.visible, clip: it.clip, layer: it.visibility_layer, group: it.canvas_group,
            identity: it.use_identity_transform, content: it.content_version,
            order: (it.draw_index, it.z_index, it.z_relative, it.behind),
            custom: (it.custom_rect, it.custom_rect_rect), sampling: (it.texture_filter, it.texture_repeat) }
    }
}

#[derive(Default, PartialEq, Eq)]
struct Dependencies {
    items: HashSet<Id>,
    canvases: HashSet<Id>,
    textures: HashSet<Id>,
    materials: HashSet<Id>,
    shaders: HashSet<Id>,
    meshes: HashSet<Id>,
}

impl Dependencies {
    fn keys(&self) -> impl Iterator<Item = (u8, Id)> + '_ {
        [&self.items, &self.canvases, &self.textures, &self.materials, &self.shaders, &self.meshes]
            .into_iter().enumerate().flat_map(|(kind, ids)| ids.iter().map(move |&id| (kind as u8, id)))
    }
    fn of(st: &ResolvedState, id: Id) -> Self {
        let mut d = Self::default();
        let mut next = Some(id);
        while let Some(id) = next {
            if !d.items.insert(id) { break; }
            let Some(it) = st.items.get(&id) else { break; };
            if let Some(mid) = it.material {
                d.materials.insert(mid);
                if let Some(sid) = st.materials.get(&mid).and_then(|m| m.shader) { d.shaders.insert(sid); }
            }
            next = match it.parent {
                Some(Parent { kind: ParentKind::Item, id }) => Some(id),
                Some(Parent { kind: ParentKind::Canvas, id }) => { d.canvases.insert(id); None }
                None => None,
            };
        }
        if let Some(it) = st.items.get(&id) {
            for cmd in &it.commands.list {
                if let Some(tex) = cmd.tex() {
                    let mut next = Some(tex);
                    while let Some(tex) = next {
                        if !d.textures.insert(tex) { break; }
                        next = st.textures.get(&tex).and_then(|t|
                            if t.kind == TextureKind::Canvas { t.canvas.as_ref().and_then(|c| c.diffuse) }
                            else { t.target });
                    }
                }
                if let Command::Mesh { mesh, .. } = cmd { d.meshes.insert(*mesh); }
            }
        }
        d
    }
}

pub type MeshProof = (Vec<MeshGeometry>, geom::Rect);

struct Tables<'a> {
    st: &'a ResolvedState,
    meshes: &'a HashMap<Id, MeshProof>,
    hashes: &'a dyn Fn(Id) -> Option<Hash>,
    opacity: &'a HashMap<Hash, Option<Opacity>>,
}
impl lower::Tables for Tables<'_> {
    fn texture_draw(&self, mut id: Id) -> lower::TexDraw {
        for _ in 0..=self.st.textures.len() {
            let Some(t) = self.st.textures.get(&id) else { return lower::TexDraw::Skip };
            if t.kind == TextureKind::Canvas {
                let Some(diffuse) = t.canvas.as_ref().and_then(|c| c.diffuse) else {
                    return lower::TexDraw::White;
                };
                id = diffuse;
                continue;
            }
            if let Some(target) = t.target { id = target; continue; }
            if (self.hashes)(id).is_none() { return lower::TexDraw::Skip; }
            let [w, h] = t.logical_size();
            return lower::TexDraw::Sized(w as u32, h as u32, t.mipmaps);
        }
        lower::TexDraw::Skip
    }
    fn mesh(&self, id: Id) -> Option<(Vec<&MeshGeometry>, geom::Rect)> {
        let (surfaces, bounds) = self.meshes.get(&id)?;
        Some((surfaces.iter().collect(), *bounds))
    }
}
impl CoverFacts for Tables<'_> {
    fn opacity(&self, id: u32) -> Option<&Opacity> {
        self.opacity.get(&(self.hashes)(id)?)?.as_ref()
    }
    fn program(&self, _: u32) -> ProgramFacts { ProgramFacts::UNKNOWN }
}

impl SkipReaders {
    pub fn considered(&self) -> usize { self.readers.len() }
    // The per-frame inputs the planner already holds as separate borrows; a bundle struct would only
    // rename them.
    #[allow(clippy::too_many_arguments)]
    pub fn update(&mut self, st: &ResolvedState, touched: &Touched, full: bool,
        payloads: &Payloads, hashes: &dyn Fn(Id) -> Option<Hash>,
        mesh: &dyn Fn(Id) -> Option<MeshProof>, viewport: [i32; 4], cull_mask: u32)
    {
        self.changed.clear();
        self.evaluated = 0;
        self.proofs = 0;
        self.claims_computed = 0;
        self.dirty_seen = 0;
        self.dirty_local_rejects = 0;
        self.tick += 1;
        #[cfg(test)]
        { self.claims_calls = 0; self.chain_updates = 0; }
        let defaults = (st.default_texture_filter, st.default_texture_repeat, viewport, cull_mask);
        let full = full || !self.initialized || self.defaults != Some(defaults);
        self.defaults = Some(defaults);
        self.initialized = true;
        let mut watch_dirty = full;
        let Scratch { mut search, mut stale, mut reader_dirty, mut dirty,
            mut chain_dirty, mut previous, mut candidates } = std::mem::take(&mut self.scratch);
        let mut candidate_set_changed = false;
        // Rejected leaves do not enter any dirty/dependency map. Only local fields are
        // inspected here; chain and bounds work is deferred until a reader needs a candidate.
        for &id in &touched.items {
            self.dirty_seen += 1;
            let it = st.items.get(&id);
            let local = it.is_some_and(|it| occlusion::local_cover_candidate(st, it));
            if !local { self.dirty_local_rejects += 1; }
            let changed = self.admit(id, local);
            candidate_set_changed |= changed;
            let old = self.kinds.get(&id);
            if (local || changed || old.is_some() || it.is_some_and(|it|
                it.copy_to_backbuffer.is_some() || occlusion::local_reader_candidate(st, it)))
                && (changed || it.map(ItemKind::of) != old.copied()) {
                dirty.insert(id);
            }
        }
        let mut reader_set_changed = full;
        // Geometry resources cannot change reader/copy kind or the conservative mesh bounds.
        // Only current proof dependencies, or candidates for an unproven reader, watch them.
        for (&(kind, id), items) in &self.dependents {
            if kind != 0 || !touched.items.contains(&id) { continue; }
            dirty.extend(items);
            if let Some(readers) = self.watch.get(&(kind, id)) { search.extend(readers); }
            stale.extend(items);
        }
        for (kind, ids) in [&touched.canvases, &touched.textures,
            &touched.materials, &touched.shaders, &touched.meshes].into_iter().enumerate() {
            let kind = kind + 1;
            for &id in ids {
                let key = (kind as u8, id);
                if kind != 2 && kind != 5 {
                    dirty.extend(self.dependents.get(&key).into_iter().flatten().copied());
                }
                let Some(readers) = self.watch.get(&key) else {
                    if kind == 2 || kind == 5 {
                        stale.extend(self.dependents.get(&key).into_iter().flatten().copied());
                        if kind == 2 { dirty.extend(self.dependents.get(&key).into_iter().flatten().copied()); }
                    }
                    continue;
                };
                let unchanged = match kind {
                    5 => self.mesh_facts.get_mut(&id).zip(st.meshes.get(&id))
                        .is_some_and(|(old, now)| {
                            // A version stamp alone does not change geometry. Dynamic bodies
                            // need their digest; an absent digest cannot preserve a proof.
                            old.version = now.version;
                            old == now && now.surfaces.iter()
                                .all(|s| s.hash.is_some() || s.body_sha256.is_some())
                        }),
                    2 => self.texture_facts.get_mut(&id).zip(st.textures.get(&id))
                        .is_some_and(|((old, hash), now)| {
                            old.version = now.version;
                            old == now && *hash == hashes(id)
                        }),
                    _ => false,
                };
                if unchanged { continue; }
                if kind == 2 { dirty.extend(self.dependents.get(&key).into_iter().flatten().copied()); }
                match kind {
                    5 => { if let Some(m) = st.meshes.get(&id) { self.mesh_facts.insert(id, m.clone()); } }
                    2 => { if let Some(t) = st.textures.get(&id) { self.texture_facts.insert(id, (t.clone(), hashes(id))); } }
                    _ => {}
                }
                // Keep the old ancestor chain until removals/reparents have been processed.
                for item in self.dependents.get(&key).into_iter().flatten() {
                    if let Some(d) = self.deps.get(item) {
                        reader_dirty.extend(d.items.intersection(&self.readers));
                    }
                }
                search.extend(readers);
                stale.extend(self.dependents.get(&key).into_iter().flatten().copied());
            }
        }
        if full {
            for (&id, it) in &st.items {
                if !touched.items.contains(&id) {
                    self.dirty_seen += 1;
                    let local = occlusion::local_cover_candidate(st, it);
                    if !local { self.dirty_local_rejects += 1; }
                    candidate_set_changed |= self.admit(id, local);
                }
                if self.candidates.get(&id).is_some_and(|c| c.local)
                    || it.copy_to_backbuffer.is_some()
                    || occlusion::local_reader_candidate(st, it) { dirty.insert(id); }
            }
            dirty.extend(self.deps.keys().copied());
            search.extend(&self.readers);
            self.claims.clear();
            self.orders.clear();
        }
        // Classification can be reused for a leaf whose material chain did not change.
        // Bounds of unused candidates are refreshed on the next search, before any proof.
        let mut material_kind_changed = false;
        for &id in &touched.materials {
            let now = st.materials.get(&id).map(|m| m.shader);
            if self.material_links.get(&id).copied() == now { continue; }
            material_kind_changed = true;
            if let Some(shader) = now { self.material_links.insert(id, shader); }
            else { self.material_links.remove(&id); }
        }
        if full {
            for (&id, m) in &st.materials { self.material_links.insert(id, m.shader); }
        }
        if material_kind_changed || !touched.shaders.is_empty() {
            for (&id, it) in &st.items {
                if it.material.is_some() || it.use_parent_material { dirty.insert(id); }
            }
        }
        for &id in &dirty {
            let old_kind = self.kinds.get(&id).copied();
            let kind = st.items.get(&id).map(ItemKind::of);
            let chain_changed = self.deps.get(&id).is_some_and(|d|
                d.items.iter().any(|i| *i != id && touched.items.contains(i))
                || d.canvases.iter().any(|c| touched.canvases.contains(c))
                || d.materials.iter().any(|m| touched.materials.contains(m))
                || d.shaders.iter().any(|s| touched.shaders.contains(s))
                || d.textures.iter().any(|t| touched.textures.contains(t)));
            let refresh = full || kind != old_kind || chain_changed;
            if let Some(kind) = kind { self.kinds.insert(id, kind); }
            else { self.kinds.remove(&id); }
            let old_candidate = self.candidates.get(&id).and_then(|c| c.bounds);
            let old_reader = self.reader_bounds.get(&id).copied();
            let was_reader = self.readers.contains(&id);
            if let Some(canvas) = self.copies.remove(&id) { chain_dirty.insert(canvas); }
            if self.readers.remove(&id) {
                reader_dirty.insert(id);
                match self.reader_bounds.remove(&id).flatten() {
                    Some((canvas, _)) => { chain_dirty.insert(canvas); }
                    None => { chain_dirty.extend(st.canvases.keys().copied()); }
                }
            }
            if self.deps.contains_key(&id) {
                let version = st.items.get(&id).map(|it| it.content_version);
                if full || chain_changed || version != self.dep_versions.get(&id).copied()
                    || old_kind.map(|k| (k.parent, k.material, k.use_parent_material))
                        != kind.map(|k| (k.parent, k.material, k.use_parent_material)) {
                    watch_dirty |= self.refresh_dependencies(st, id);
                }
            }
            if !full && !touched.items.contains(&id) {
                let local = st.items.get(&id).is_some_and(|it| occlusion::local_cover_candidate(st, it));
                candidate_set_changed |= self.admit(id, local);
            }
            if refresh {
                if let Some(c) = self.candidates.get_mut(&id) { c.refresh = true; }
            }
            if st.items.get(&id).is_some_and(|it|
                it.use_parent_material || it.copy_to_backbuffer.is_some())
                && !self.deps.contains_key(&id) { self.refresh_dependencies(st, id); }
            if st.items.contains_key(&id) {
                if st.items.get(&id).is_some_and(|it| occlusion::local_reader_candidate(st, it))
                    && occlusion::screen_reader(st, id) {
                    self.readers.insert(id);
                    let b = occlusion::item_bounds(st, id, viewport);
                    if let Some((canvas, _)) = b { chain_dirty.insert(canvas); }
                    else { chain_dirty.extend(st.canvases.keys().copied()); }
                    self.reader_bounds.insert(id, b);
                    reader_dirty.insert(id);
                }
                if st.items[&id].copy_to_backbuffer.is_some() {
                    if let Some(canvas) = occlusion::copy_canvas(st, id, cull_mask) {
                        self.copies.insert(id, canvas); chain_dirty.insert(canvas);
                    }
                }
            }
            reader_set_changed |= was_reader != self.readers.contains(&id);
            watch_dirty |= old_reader != self.reader_bounds.get(&id).copied();
            // A valid occluder memo wins over changes to other possible occluders. For a
            // reader with no proof, only a candidate that can contain its bounds matters.
            for &r in &self.readers {
                if self.eligible.contains_key(&r) { continue; }
                let Some(Some((canvas, bounds))) = self.reader_bounds.get(&r) else { continue; };
                let contains = |candidate: Option<(Id, PxRect)>|
                    candidate.is_some_and(|(c, b)| c == *canvas && b.contains(bounds));
                let old = contains(old_candidate);
                // Unknown lazy bounds may contain this reader; the shared check below
                // decides before any lowering or visibility override.
                if old || self.candidates.get(&id).is_some_and(|c| c.local) { search.insert(r); }
                watch_dirty |= old && !self.candidates.get(&id).is_some_and(|c| c.local);
            }
            stale.insert(id);
            if !self.candidates.get(&id).is_some_and(|c| c.local)
                && !self.readers.contains(&id) && !self.copies.contains_key(&id)
                && !st.items.get(&id).is_some_and(|it| it.use_parent_material) {
                self.kinds.remove(&id);
            }
        }
        // A changed descendant invalidates the reader's subtree proof as well.
        for &id in &dirty {
            if let Some(d) = self.deps.get(&id) {
                reader_dirty.extend(d.items.intersection(&self.subtree_readers));
            }
        }
        search.extend(&reader_dirty);
        if full { search.extend(&self.readers); }
        // Claims are facts about a candidate only. A reader's animation changes containment,
        // order and subtree checks, but never lowers that candidate again.
        for &o in &stale {
            if self.candidates.get(&o).is_some_and(|c| c.local) {
                self.claims.entry(o).or_default().invalidate(self.tick);
            } else { self.claims.remove(&o); }
        }
        if reader_set_changed {
            for claims in self.claims.values_mut() { claims.backoff = 0; claims.due = self.tick; }
            search.extend(&self.readers);
        }
        if candidate_set_changed {
            self.candidate_ids.clear();
            self.candidate_ids.extend(self.candidates.iter().filter_map(|(&id, c)| c.local.then_some(id)));
            self.candidate_ids.sort_unstable();
        }
        self.orders.retain(|(o, r), _| !stale.contains(o)
            && !reader_dirty.contains(r) && self.readers.contains(r));
        // A stale candidate is retried when due even if its animation stopped during backoff.
        for (&o, claims) in &self.claims {
            if !claims.stale || self.tick < claims.due { continue; }
            let Some((canvas, ob)) = self.candidates.get(&o).filter(|c| c.local).and_then(|c| c.bounds) else { continue; };
            for (&r, bounds) in &self.reader_bounds {
                if !self.eligible.contains_key(&r)
                    && bounds.is_some_and(|(c, b)| c == canvas && !b.is_empty() && ob.contains(&b)) {
                    search.insert(r);
                }
            }
        }
        if !search.is_empty() || !chain_dirty.is_empty() {
            previous.clone_from(&self.eligible);
            for &r in &search {
                self.eligible.remove(&r);
                if !self.readers.contains(&r) { continue; }
                self.evaluated += 1;
                if !st.items[&r].visible { continue; }
                let Some(Some((canvas, bounds))) = self.reader_bounds.get(&r).copied() else { continue; };
                if bounds.is_empty() { continue; }
                let prior = previous.get(&r).map(|&(o, _)| o);
                candidates.clear();
                candidates.extend(prior.into_iter().chain(self.candidate_ids.iter().copied()
                    .filter(|o| Some(*o) != prior)));
                for &o in &candidates {
                    let Some((oc, ob)) = self.candidate_bounds(st, o, viewport, cull_mask) else { continue; };
                    if o == r || oc != canvas || !ob.contains(&bounds) { continue; }
                    let claims = self.claims.entry(o).or_default();
                    if !claims.stale && !claims.rects.iter().any(|c| c.contains(&bounds)) { continue; }
                    // A current proof must be refreshed now, even in a churn backoff window.
                    if claims.stale && self.tick < claims.due
                        && !previous.values().any(|&(current, _)| current == o) { continue; }
                    let after = self.orders.entry((o, r))
                        .or_insert_with(|| occlusion::paints_after(st, o, r));
                    if *after != Some(true) { continue; }
                    if self.claims[&o].stale {
                        let rects = self.prove(st, o, payloads, hashes, mesh, viewport, cull_mask);
                        let covering = self.reader_bounds.values().flatten().any(|&(c, b)|
                            c == oc && !b.is_empty() && rects.iter().any(|claim| claim.contains(&b)));
                        let claims = self.claims.get_mut(&o).unwrap();
                        if covering { claims.backoff = 0; }
                        else if claims.last_computed != 0 && claims.last_dirty == self.tick {
                            claims.backoff = (claims.backoff + 1).min(6);
                        }
                        claims.covering = covering;
                        claims.rects = rects;
                        claims.stale = false;
                        claims.last_computed = self.tick;
                        claims.due = self.tick + (1 << claims.backoff);
                    }
                    if let Some(&claim) = self.claims[&o].rects.iter().find(|claim|
                        claim.contains(&bounds) && subtree_covered(st, r, o, **claim, viewport)) {
                        self.eligible.insert(r, (o, claim)); break;
                    }
                }
            }
            for &r in &search {
                if previous.get(&r) != self.eligible.get(&r) {
                    if let Some(Some((canvas, _))) = self.reader_bounds.get(&r) { chain_dirty.insert(*canvas); }
                }
            }
            self.refresh_watch(st, hashes);
            self.update_chains(st, &chain_dirty);
        } else if watch_dirty { self.refresh_watch(st, hashes); }
        search.clear(); stale.clear(); reader_dirty.clear(); dirty.clear();
        chain_dirty.clear(); previous.clear(); candidates.clear();
        self.scratch = Scratch { search, stale, reader_dirty, dirty, chain_dirty, previous, candidates };
    }

    fn admit(&mut self, id: Id, local: bool) -> bool {
        if let Some(candidate) = self.candidates.get_mut(&id) {
            let changed = candidate.local != local;
            if changed { candidate.local = local; candidate.refresh = true; }
            changed
        } else if local {
            self.candidates.insert(id, Candidate { local: true, refresh: true, bounds: None });
            true
        } else { false }
    }

    fn refresh_dependencies(&mut self, st: &ResolvedState, id: Id) -> bool {
        let version = st.items.get(&id).map(|it| it.content_version);
        let d = Dependencies::of(st, id);
        let changed = self.deps.get(&id) != Some(&d) || version.is_none();
        if changed {
            if let Some(old) = self.deps.remove(&id) {
                for key in old.keys() {
                    if let Some(ids) = self.dependents.get_mut(&key) { ids.remove(&id); }
                }
            }
            if version.is_some() {
                for key in d.keys() { self.dependents.entry(key).or_default().insert(id); }
                self.deps.insert(id, d);
            }
        }
        if let Some(v) = version { self.dep_versions.insert(id, v); }
        else { self.dep_versions.remove(&id); }
        changed
    }

    fn candidate_bounds(&mut self, st: &ResolvedState, id: Id, viewport: [i32; 4],
        cull_mask: u32) -> Option<(Id, PxRect)>
    {
        let candidate = self.candidates.get(&id)?;
        if !candidate.local { return None; }
        if candidate.refresh {
            if !self.deps.contains_key(&id) { self.refresh_dependencies(st, id); }
            let bounds = occlusion::cover_candidate(st, id, viewport, cull_mask);
            let candidate = self.candidates.get_mut(&id).unwrap();
            candidate.bounds = bounds;
            candidate.refresh = false;
        }
        self.candidates.get(&id)?.bounds
    }

    // Same inputs as `update`, plus the item under proof.
    #[allow(clippy::too_many_arguments)]
    fn prove(&mut self, st: &ResolvedState, o: Id,
        payloads: &Payloads, hashes: &dyn Fn(Id) -> Option<Hash>,
        mesh: &dyn Fn(Id) -> Option<MeshProof>, viewport: [i32; 4], cull_mask: u32) -> Vec<PxRect>
    {
        let d = &self.deps[&o];
        for tex in &d.textures {
            if let Some(h) = hashes(*tex) {
                if let std::collections::hash_map::Entry::Vacant(slot) = self.opacity.entry(h) {
                    if let Some(bytes) = payloads.provided.get(&h) {
                        let table = render_stream_core::payload::decode_texture_v(bytes, payloads.version)
                            .ok().filter(|t| t.format == "RGBA8")
                            .map(|t| {
                                #[cfg(test)]
                                { self.opacity_builds += 1; }
                                Opacity::from_rgba8(t.width as u32, t.height as u32, t.data)
                            });
                        slot.insert(table);
                    }
                }
            }
        }
        let meshes = d.meshes.iter().filter_map(|&id| mesh(id).map(|m| (id, m))).collect();
        let tables = Tables { st, hashes, meshes: &meshes, opacity: &self.opacity };
        self.proofs += 1;
        self.claims_computed += 1;
        #[cfg(test)]
        { self.claims_calls += 1; }
        occlusion::item_claims(st, o, &tables, &tables, viewport, cull_mask)
    }

    fn refresh_watch(&mut self, st: &ResolvedState, hashes: &dyn Fn(Id) -> Option<Hash>) {
        self.watch.clear();
        self.subtree_readers.clear();
        for &r in &self.readers {
            let mut ids = HashSet::from_iter([r]);
            // Subtree changes cannot rescue an occluder with no covering claim. Watch the
            // subtree only once a claim could hide it, including a refused subtree proof.
            let subtree = self.eligible.contains_key(&r) || self.reader_bounds.get(&r)
                .copied().flatten().is_some_and(|(_, b)| self.claims.iter().any(|(&o, claims)|
                    !claims.stale && occlusion::paints_after(st, o, r) == Some(true)
                        && claims.rects.iter().any(|c| c.contains(&b))));
            if subtree {
                self.subtree_readers.insert(r);
                let mut pending = vec![r];
                while let Some(id) = pending.pop() {
                    if let Some(it) = st.items.get(&id) {
                        for &child in &it.children { if ids.insert(child) { pending.push(child); } }
                    }
                }
            }
            if let Some(&(o, _)) = self.eligible.get(&r) { ids.insert(o); }
            else if let Some(Some((canvas, bounds))) = self.reader_bounds.get(&r) {
                if !bounds.is_empty() {
                    ids.extend(self.candidates.iter().filter_map(|(&o, candidate)|
                        candidate.bounds.filter(|(c, b)| candidate.local && c == canvas && b.contains(bounds)).map(|_| o)));
                }
            }
            for id in ids {
                if !self.deps.contains_key(&id) {
                    let d = Dependencies::of(st, id);
                    for key in d.keys() { self.dependents.entry(key).or_default().insert(id); }
                    self.deps.insert(id, d);
                    if let Some(it) = st.items.get(&id) { self.dep_versions.insert(id, it.content_version); }
                }
                for key in self.deps[&id].keys() { self.watch.entry(key).or_default().insert(r); }
            }
        }
        self.mesh_facts.clear(); self.texture_facts.clear();
        for &(kind, id) in self.watch.keys() {
            if kind == 5 {
                if let Some(m) = st.meshes.get(&id) { self.mesh_facts.insert(id, m.clone()); }
            } else if kind == 2 {
                if let Some(t) = st.textures.get(&id) { self.texture_facts.insert(id, (t.clone(), hashes(id))); }
            }
        }
    }

    fn update_chains(&mut self, st: &ResolvedState, dirty: &HashSet<Id>) {
        if dirty.is_empty() { return; }
        #[cfg(test)]
        { self.chain_updates += dirty.len(); }
        let before: HashSet<_> = self.hidden.keys().copied().collect();
        let in_dirty = |r: &Id| self.reader_bounds.get(r).copied().flatten()
            .is_none_or(|(c, _)| dirty.contains(&c));
        self.hidden.retain(|r, _| self.readers.contains(r) && !in_dirty(r));
        // Start each changed canvas with no hidden readers and admit the last of each chain.
        loop {
            let mut changed = false;
            for (&r, &proof) in &self.eligible {
                if !in_dirty(&r) || self.hidden.contains_key(&r) { continue; }
                let canvas = self.reader_bounds.get(&r).copied().flatten().map(|b| b.0);
                let later_kept = self.readers.iter().any(|&later| {
                    if later == r || self.hidden.contains_key(&later) || !st.items[&later].visible { return false; }
                    let later_canvas = self.reader_bounds.get(&later).copied().flatten().map(|b| b.0);
                    if canvas.zip(later_canvas).is_some_and(|(a, b)| a != b)
                        || occlusion::paints_after(st, later, r) == Some(false) { return false; }
                    !self.copies.iter().any(|(&copy, &c)| Some(c) == canvas
                        && occlusion::paints_after(st, copy, r) == Some(true)
                        && (copy == later || occlusion::paints_after(st, later, copy) == Some(true)))
                });
                if !later_kept { self.hidden.insert(r, proof); changed = true; }
            }
            if !changed { break; }
        }
        self.changed.extend(before.iter().filter(|r| !self.hidden.contains_key(r)).copied());
        self.changed.extend(self.hidden.keys().filter(|r| !before.contains(r)).copied());
    }
}

fn subtree_covered(st: &ResolvedState, r: Id, o: Id, claim: PxRect, viewport: [i32; 4]) -> bool {
    let mut pending = vec![r];
    let mut seen = HashSet::default();
    while let Some(id) = pending.pop() {
        if !seen.insert(id) { return false; }
        let Some(it) = st.items.get(&id) else { return false; };
        if id == o || it.copy_to_backbuffer.is_some() || it.canvas_group.is_some()
            || occlusion::paints_after(st, o, id) != Some(true)
            || !occlusion::item_bounds(st, id, viewport).is_some_and(|(_, b)| claim.contains(&b)) {
            return false;
        }
        pending.extend(&it.children);
    }
    true
}

#[cfg(test)]
// The shared fixture file is included whole by several crates: each includer uses a subset and
// the file itself belongs to rs-core.
#[allow(dead_code, unused_imports, clippy::unnecessary_cast)]
mod local_tests {
    use super::*;
    use render_stream_core as fixture_core;
    include!("../../rs-core/src/apply/ablation_fixture.rs");

    fn update(skip: &mut SkipReaders, st: &ResolvedState, touched: &Touched, full: bool) {
        let provided = std::collections::HashMap::new();
        let library = std::collections::HashMap::new();
        let dynamic = render_stream_core::apply::dynamic::DynamicMeshes::default();
        let mm = crate::mm::MmStore::default();
        let payloads = Payloads { provided: &provided, library: &library, dynamic: &dynamic,
            multimeshes: &mm, particle_emits: &[], version: 19 };
        skip.update(st, touched, full, &payloads, &|_| None, &|_| None,
            [0, 0, 64, 32], u32::MAX);
    }

    #[test]
    fn locally_rejected_churn_never_tracks_dependencies() {
        let mut st = state_with(vec![item(20, ON_ROOT, Commands::default())]);
        let mut skip = SkipReaders::default();
        update(&mut skip, &st, &Touched::default(), true);
        assert!(skip.deps.is_empty(), "empty commands must not allocate ancestor dependencies");
        for frame in 1..4 {
            let it = st.items.get_mut(&20).unwrap();
            it.xform[4] = frame as f32;
            it.commands = rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4]);
            it.modulate[3] = 0.5;
            it.content_version += 1;
            let mut touched = Touched::default(); touched.items.insert(20);
            update(&mut skip, &st, &touched, false);
            assert!(skip.deps.is_empty(), "local alpha rejection must not track dependencies");
        }
    }

    #[test]
    fn leaving_candidate_set_restores_without_a_full_proof() {
        let mut st = state_with(vec![
            item(10, ON_ROOT, rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4])),
            item(20, ON_ROOT, rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4])),
        ]);
        st.shaders.insert(1, Shader { id: 1, origin: Origin::Created, status: EntryStatus::Ok,
            reason: None, version: 1, mode: Some(ShaderMode::CanvasItem), source: None,
            hash: None, payload_bytes: 0, builtin: None, process: None,
            uses: vec![ShaderUse::ScreenTexture], default_textures: vec![] });
        st.materials.insert(1, Material { id: 1, origin: Origin::Created, status: EntryStatus::Ok,
            reason: None, version: 1, shader: Some(1), params: vec![] });
        st.items.get_mut(&10).unwrap().material = Some(1);
        let mut skip = SkipReaders::default();
        update(&mut skip, &st, &Touched::default(), true);
        assert!(skip.hidden.contains_key(&10));
        st.items.get_mut(&20).unwrap().commands.list = vec![Command::Multimesh { multimesh: 1, tex: None }];
        st.items.get_mut(&20).unwrap().content_version += 1;
        let mut touched = Touched::default(); touched.items.insert(20);
        update(&mut skip, &st, &touched, false);
        assert!(skip.hidden.is_empty());
        assert_eq!(skip.claims_calls, 0, "a locally rejected former cover must not be lowered");
        st.items.get_mut(&20).unwrap().commands = rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4]);
        st.items.get_mut(&20).unwrap().content_version += 1;
        update(&mut skip, &st, &touched, false);
        assert!(skip.hidden.contains_key(&10), "a retained slot must admit a returning candidate");
    }
}

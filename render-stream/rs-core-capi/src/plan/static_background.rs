//! The host tree stays reconciled while its first draws are on a private canvas.
//! Only that canvas is rendered once. Returning to live needs no command replay.
#[cfg(test)]
#[allow(dead_code, unused_imports, clippy::unnecessary_cast)]
#[path = "static_background_tests.rs"]
mod tests;
use super::*;
use render_stream_core::apply::static_cache::{
    background_has_reader, BakeDecision, BakeInputs, InvalidationReason, StaticCache, StaticState,
};
use render_stream_core::item_meta::{ItemMetaTable, STATIC_BACKGROUND_GROUP};
use serde_json::json;

#[derive(Default)]
pub(crate) struct Background {
    pub enabled: bool,
    marked: Vec<Id>,
    cache: StaticCache,
    held: Option<Held>,
    last_ticket: u64,
    failed_draws: u64,
    size: [u32; 2],
    stretch: [f32; 6],
    view: Option<RootView>,
}

struct Held {
    root: Id,
    // First draw stays live. A refresh keeps the previous image until Show.
    displayed: Option<Edge>,
    pending: Option<u64>,
    retired: bool,
    canvas: RidRef,
    parents: Vec<RidRef>,
    snapshot: Snapshot,
    resources: Resources,
}

#[derive(PartialEq)]
struct Snapshot {
    members: BTreeMap<Id, (Option<Parent>, Vec<Id>, i64)>,
    env: Environment,
    edge: Edge,
}

/// A subtree occupies one contiguous DFS interval before the z sort. The last
/// occupied z and the root's position in that walk suffice to check the suffix.
#[derive(Default, PartialEq, Clone, Copy)]
struct Edge {
    last_z: Option<i64>,
    behind: bool,
    copies: bool,
}

#[derive(PartialEq)]
struct Environment {
    canvas: Id,
    xform: [f32; 6],
    modulate: [f32; 4],
    layer: (i64, i64),
    filter: Filter,
    repeat: Repeat,
    view: RootView,
    ancestors: Vec<Ancestor>,
}

// Mirror inherited inputs without retaining commands or duplicating any host resource.
#[derive(PartialEq)]
struct Ancestor {
    id: Id,
    xform: [f32; 6],
    modulate: [f32; 4],
    z: i64,
    relative: bool,
    filter: Filter,
    repeat: Repeat,
    material: Option<u32>,
    inherit: bool,
    layer: i64,
}

impl Background {
    pub(crate) fn observe(&mut self, meta: &ItemMetaTable) {
        self.marked.clear();
        if let Some(bit) = meta.grant.as_ref().and_then(|g| {
            g.groups
                .iter()
                .position(|name| name == STATIC_BACKGROUND_GROUP)
        }) {
            self.marked.extend(
                meta.rows
                    .keys()
                    .copied()
                    .filter(|&id| meta.groups(id).is_some_and(|mask| mask & (1 << bit) != 0)),
            );
            self.marked.sort_unstable();
        }
        if let Some(h) = &mut self.held {
            h.retired |= self.marked.binary_search(&h.root).is_err();
        }
    }

    pub(crate) fn removed(&mut self, id: Id) {
        if let Some(h) = &mut self.held {
            h.retired |= h.root == id;
        }
    }

    pub(crate) fn stats(&self) -> String {
        let mut ids: Vec<_> = self.cache.roots().collect();
        ids.sort_unstable();
        let roots: Vec<_> = ids.into_iter().map(|root| {
            let s = self.cache.stats(root).unwrap();
            json!({"root": root, "state": s.state.as_str(), "reason": s.reason.map(|r| r.as_str()),
                "bakes": s.bakes, "last_invalidation": s.last_invalidation.map(|i|
                    json!({"frame": i.frame, "reason": format!("{:?}", i.reason)}))})
        }).collect();
        let t = self.cache.totals();
        json!({"background":{"enabled": self.enabled, "markedRoots": self.marked,
            "failedDraws":self.failed_draws},
            "roots": roots, "totals":{"registrations":t.registrations, "releases":t.releases,
                "bakes":t.bakes,"invalidations":t.invalidations,"live_fallbacks":t.live_fallbacks,
                "target_texels":t.target_texels.to_string()}})
        .to_string()
    }
}

impl Snapshot {
    fn capture(p: &Planner, st: &ResolvedState, root: Id, view: RootView) -> Option<Self> {
        let mut ancestors = vec![];
        let mut parent = st.items.get(&root)?.parent?;
        while parent.kind == ParentKind::Item {
            let id = parent.id;
            if ancestors.len() >= st.items.len() {
                return None;
            }
            let item = p.items.get(&id)?;
            ancestors.push(Ancestor {
                id,
                xform: item.xform,
                modulate: item.modulate,
                z: item.z_index,
                relative: item.z_relative,
                filter: item.texture_filter,
                repeat: item.texture_repeat,
                material: item.material_rid,
                inherit: item.use_parent_material,
                layer: item.visibility_layer,
            });
            parent = st.items.get(&id)?.parent?;
        }
        ancestors.reverse();
        let c = st.canvases.get(&parent.id)?;
        let env = Environment {
            canvas: c.id,
            xform: c.xform,
            modulate: c.modulate,
            layer: (c.layer, c.sublayer),
            filter: st.default_texture_filter,
            repeat: st.default_texture_repeat,
            view,
            ancestors,
        };
        let mut members = BTreeMap::new();
        let mut stack = vec![root];
        while let Some(id) = stack.pop() {
            let i = st.items.get(&id)?;
            if members
                .insert(id, (i.parent, i.children.clone(), i.draw_index))
                .is_some()
            {
                return None;
            }
            stack.extend(i.children.iter().copied());
        }
        Some(Self {
            members,
            env,
            edge: Edge::default(),
        })
    }

    fn affected(&self, id: Id) -> bool {
        self.members.contains_key(&id) || self.env.ancestors.iter().any(|a| a.id == id)
    }
}

// Member property edits, including visibility and z animation, are frozen.
// Only structural or inherited changes require walking their draws again.
impl Edge {
    fn measure(st: &ResolvedState, root: Id, env: &Environment) -> Self {
        use render_stream_core::apply::{absolute_z, occlusion};
        let z = env
            .ancestors
            .iter()
            .fold(0, |z, a| absolute_z(z, &st.items[&a.id]));
        let mut edge = Self {
            behind: st.items[&root].behind,
            ..Self::default()
        };
        let mut stack = vec![(root, z)];
        while let Some((id, parent_z)) = stack.pop() {
            let item = &st.items[&id];
            if !visible(item, env.view) {
                continue;
            }
            let z = absolute_z(parent_z, item);
            stack.extend(item.children.iter().map(|&child| (child, z)));
            if draws(item) {
                edge.last_z = Some(edge.last_z.map_or(z, |last| last.max(z)));
                edge.copies |= item.copy_to_backbuffer.is_some()
                    || item.canvas_group.is_some()
                    || occlusion::screen_reader(st, id);
            }
        }
        edge
    }
}

fn visible(item: &Item, view: RootView) -> bool {
    item.visible && item.visibility_layer & view.canvas_cull_mask != 0
}

fn draws(item: &Item) -> bool {
    !item.commands.list.is_empty()
        || item.copy_to_backbuffer.is_some()
        || item.canvas_group.is_some()
}

impl Snapshot {
    fn check_prefix(&self, st: &ResolvedState, root: Id, edge: Edge, inputs: &mut BakeInputs) {
        use render_stream_core::apply::absolute_z;
        inputs.is_prefix = false;
        let e = &self.env;
        let c = &st.canvases[&e.canvas];
        inputs.enclosing_group = e.ancestors.iter().any(|a| {
            let i = &st.items[&a.id];
            i.canvas_group.is_some() || i.copy_to_backbuffer.is_some()
        });
        let Some(last) = edge.last_z else { return };
        if !c.attached || e.ancestors.iter().any(|a| st.items[&a.id].clip) {
            return;
        }
        // Equal stacking keys across canvases have no portable RID tie-break.
        if st.canvases.values().any(|other| {
            other.attached
                && other.id != c.id
                && (other.layer, other.sublayer) <= e.layer
                && !other.items.is_empty()
        }) {
            return;
        }
        // Compare siblings only where their paths diverge. Godot sorts by
        // draw index without a stable tie-break. Equal keys cannot prove that
        // a sibling follows the root, but a strictly higher z still can.
        let mut path = e.ancestors.iter().map(|a| a.id).chain([root]);
        let first = path.next().unwrap();
        let mut stack = Vec::new();
        for &id in &c.items {
            let later = st.items[&id].draw_index > st.items[&first].draw_index;
            stack.push((id, 0, (id != first).then_some(later)));
        }
        let mut found = false;
        let mut remaining = st.items.len();
        while let Some((id, parent_z, after)) = stack.pop() {
            if remaining == 0 {
                return;
            }
            remaining -= 1;
            if id == root {
                found = true;
                continue;
            }
            let item = &st.items[&id];
            if !visible(item, e.view) {
                continue;
            }
            let z = absolute_z(parent_z, item);
            let later = if let Some(later) = after {
                stack.extend(item.children.iter().map(|&child| (child, z, after)));
                later
            } else {
                // On the path, behind children precede the parent's own draw.
                let Some(branch) = path.next() else { return };
                let behind = if branch == root {
                    edge.behind
                } else {
                    st.items[&branch].behind
                };
                let key = (!behind, st.items[&branch].draw_index);
                for &child in &item.children {
                    let i = &st.items[&child];
                    let later = (!i.behind, i.draw_index) > key;
                    stack.push((child, z, (child != branch).then_some(later)));
                }
                behind
            };
            if draws(item) && (z < last || (z == last && !later)) {
                return;
            }
        }
        inputs.is_prefix = found;
    }
}

#[derive(Default)]
struct Resources {
    globals: BTreeMap<String, Option<Param>>,
    textures: BTreeMap<Id, Option<Image>>,
    meshes: BTreeMap<Id, Option<Vec<Hash>>>,
}

#[derive(PartialEq)]
struct Image(Option<Hash>, [i64; 2], [i64; 2]);

fn image(p: &Planner, id: Id) -> Option<Image> {
    let t = p.textures.get(&id)?;
    (t.kind == TexKind::Image).then_some(Image(t.hash, t.logical, [t.width, t.height]))
}

/// An `unsupported` mesh keeps its RID, but its draws are left out until it is `ok` again.
fn mesh(p: &Planner, id: Id) -> Option<&Vec<Hash>> {
    let m = p.meshes.get(&id)?;
    p.drawable_meshes.contains(&id).then_some(&m.hashes)
}

impl Resources {
    fn capture(p: &Planner, st: &ResolvedState, snapshot: &Snapshot) -> Self {
        let mut textures = BTreeSet::new();
        let mut meshes = BTreeSet::new();
        let mut materials = BTreeSet::new();
        let mut effective = BTreeSet::new();
        let mut particles = BTreeSet::new();
        // Private ancestors have no commands. Only their inherited materials
        // can contribute resources to a member's draw, even without canvas2d.
        for &id in snapshot.members.keys() {
            let Some(n) = p.named.get(&id) else { continue };
            textures.extend(&n.textures);
            materials.extend(n.material);
            if draws(&st.items[&id]) {
                effective.extend(render_stream_core::apply::ablation::effective_material(
                    st, id,
                ));
            }
            meshes.extend(&n.meshes);
            for mm in &n.multimeshes {
                meshes.extend(st.multimeshes.get(mm).and_then(|m| m.mesh));
            }
            for &pt in &n.particles {
                let mut next = Some(pt);
                while let Some(id) = next {
                    if !particles.insert(id) {
                        break;
                    }
                    let Some(e) = st.particles.get(&id) else {
                        break;
                    };
                    meshes.extend(e.draw_passes.iter().flatten());
                    materials.extend(e.process_material);
                    effective.extend(e.process_material);
                    next = e.subemitter;
                }
            }
        }
        materials.extend(&effective);
        materials.retain(|id| {
            st.materials
                .get(id)
                .is_some_and(|m| m.status == EntryStatus::Ok)
        });
        let shaders = Planner::named_shaders(st, &materials);
        textures.extend(Planner::material_textures(st, &materials, &shaders));
        // Watch the globals used for drawing, excluding a shadowed material
        // on an inheriting item and unused materials on its ancestors.
        effective.retain(|id| materials.contains(id));
        let effective_shaders = Planner::named_shaders(st, &effective);
        textures.extend(p.globals.textures(st, &effective_shaders));
        let mut resources = Self {
            globals: p.globals.snapshot(st, &effective_shaders),
            ..Self::default()
        };
        for id in textures {
            resources.textures.insert(id, image(p, id));
            if let Some(c) = st.textures.get(&id).and_then(|t| t.canvas.as_ref()) {
                for channel in canvas_channels(c).into_iter().flatten() {
                    resources.textures.insert(channel, image(p, channel));
                }
            }
        }
        for id in meshes {
            resources.meshes.insert(id, mesh(p, id).cloned());
        }
        resources
    }

    // Watch identities from the held picture. A new animation frame may name
    // different resources. Refresh on changes to declared globals or drawable
    // arrivals at watched IDs.
    fn changed(&self, p: &Planner, st: &ResolvedState) -> bool {
        if self
            .globals
            .iter()
            .any(|(name, old)| globals::global(st, name) != old.as_ref())
        {
            return true;
        }
        self.textures
            .iter()
            .any(|(&id, old)| image(p, id).is_some_and(|t| Some(&t) != old.as_ref()))
            || self
                .meshes
                .iter()
                .any(|(&id, old)| mesh(p, id).is_some_and(|m| Some(m) != old.as_ref()))
    }
}

impl Background {
    pub(crate) fn begin(&mut self, size: [u32; 2], stretch: [f32; 6], view: RootView) {
        *self = Self {
            enabled: self.enabled,
            last_ticket: self.last_ticket,
            size,
            stretch,
            view: Some(view),
            ..Self::default()
        };
    }

    pub(super) fn owned_rids(&self) -> i64 {
        self.held.as_ref().map_or(0, |h| 1 + h.parents.len() as i64)
    }

    fn release(&mut self, p: &Planner, ops: &mut OpBuf, restore: bool) -> i64 {
        let count = self.owned_rids();
        let Some(held) = self.held.take() else {
            return 0;
        };
        if restore {
            // Reparenting appends. Replay the suffix to preserve the order of equal indices.
            if let Some(item) = p.items.get(&held.root) {
                let parent = p.container_rid(item.parent);
                let siblings = match item.parent {
                    Some(Container::Item(id)) => &p.items[&id].children[..],
                    Some(Container::Canvas(id)) => &p.canvases[&id].children[..],
                    None => std::slice::from_ref(&held.root),
                };
                for id in siblings.iter().skip_while(|&&id| id != held.root) {
                    set_parent(ops, RidRef::Item(p.items[id].handle), parent);
                }
            }
        }
        ops.u(ops::BackgroundOp::Release as u32);
        free(ops, held.parents.into_iter().rev().chain([held.canvas]));
        count
    }

    fn bake(
        &mut self,
        p: &mut Planner,
        ops: &mut OpBuf,
        root: Id,
        snapshot: Snapshot,
        resources: Resources,
    ) {
        let env = &snapshot.env;
        let displayed = self.held.as_ref().and_then(|old| old.displayed);
        let canvas = if let Some(old) = self.held.take() {
            debug_assert_eq!(old.root, root);
            p.freed_by_apply += old.parents.len() as i64;
            free(ops, old.parents.into_iter().rev());
            old.canvas
        } else {
            let handle = p.handle(ops::KIND_CANVAS as usize);
            ops.op(Op::CanvasCreate, 1);
            ops.u(handle);
            p.created_rids += 1;
            RidRef::Canvas(handle)
        };
        ops.op(Op::CanvasSetModulate, 1);
        ops.rid(canvas);
        ops.fs(&env.modulate);
        let mut parent = canvas;
        let mut parents = Vec::new();
        for a in &env.ancestors {
            let h = p.handle(ops::KIND_ITEM as usize);
            p.created_rids += 1;
            ops.op(Op::CanvasItemCreate, 1);
            ops.u(h);
            let rid = RidRef::Item(h);
            set_parent(ops, rid, parent);
            ops.op(Op::ItemSetTransform, 1);
            ops.rid(rid);
            ops.fs(&a.xform);
            ops.op(Op::ItemSetModulate, 1);
            ops.rid(rid);
            ops.fs(&a.modulate);
            ops.op(Op::ItemSetZIndex, 1);
            ops.rid(rid);
            ops.i64(a.z);
            ops.op(Op::ItemSetVisibilityLayer, 1);
            ops.rid(rid);
            ops.i64(a.layer);
            for (op, v) in [
                (Op::ItemSetZRelative, u32::from(a.relative)),
                (Op::ItemSetDefaultFilter, filter_index(a.filter)),
                (Op::ItemSetDefaultRepeat, repeat_index(a.repeat)),
                (Op::ItemSetUseParentMaterial, u32::from(a.inherit)),
            ] {
                ops.op(op, 1);
                ops.rid(rid);
                ops.u(v);
            }
            if let Some(m) = a.material {
                ops.op(Op::ItemSetMaterial, 1);
                ops.rid(rid);
                ops.rid(RidRef::Material(m));
            }
            parents.push(rid);
            parent = rid;
        }
        set_parent(ops, RidRef::Item(p.items[&root].handle), parent);
        ops.u(ops::BackgroundOp::Bake as u32);
        ops.rid(canvas);
        ops.u(self.size[0]);
        ops.u(self.size[1]);
        ops.fs(&self.stretch);
        ops.fs(&env.xform);
        ops.fs(&env.view.clear_color);
        ops.u(env.view.canvas_cull_mask);
        // Without canvas2d the live viewport keeps its own snap flags.
        for snap in env.view.snap_2d {
            ops.u(if p.root_view.is_some() {
                u32::from(snap)
            } else {
                2
            });
        }
        ops.u(filter_index(env.filter));
        ops.u(repeat_index(env.repeat));
        self.last_ticket += 1;
        ops.i64(self.last_ticket as i64);
        self.held = Some(Held {
            root,
            displayed,
            pending: Some(self.last_ticket),
            retired: false,
            canvas,
            parents,
            snapshot,
            resources,
        });
    }

    fn report(&mut self, p: &Planner, ops: &mut OpBuf, success: bool) -> i64 {
        let h = self.held.as_mut().unwrap();
        if success && !h.retired && self.cache.complete_bake(h.root) {
            h.pending = None;
            h.displayed = Some(h.snapshot.edge);
            ops.u(ops::BackgroundOp::Show as u32);
            return 0;
        }
        self.failed_draws += u64::from(!success);
        self.cache.release(h.root);
        self.release(p, ops, true)
    }
}

fn set_parent(ops: &mut OpBuf, item: RidRef, parent: RidRef) {
    ops.op(Op::ItemSetParent, 1);
    ops.rid(item);
    ops.rid(parent);
}
fn free(ops: &mut OpBuf, rids: impl Iterator<Item = RidRef>) {
    for rid in rids {
        ops.op(Op::FreeRid, 1);
        ops.rid(rid);
    }
}

impl Background {
    fn plan(&mut self, p: &mut Planner, st: &ResolvedState, ops: &mut OpBuf) {
        self.cache.begin_frame();
        if let Some(h) = self.held.as_ref().filter(|h| h.retired) {
            self.cache.release(h.root);
            p.freed_by_apply += self.release(p, ops, true);
        }
        self.marked.retain(|id| st.items.contains_key(id));
        let mut candidates = Vec::new();
        let view = st.root_view.or(self.view).expect("background session");
        for &root in &self.marked {
            let snapshot = Snapshot::capture(p, st, root, view);
            if snapshot.as_ref().is_some_and(|s| {
                s.env
                    .ancestors
                    .iter()
                    .any(|a| self.marked.binary_search(&a.id).is_ok())
                    || p.movement_items.keys().any(|&id| s.affected(id))
                    // A cover outside this tree may move without invalidating the bake.
                    || p.skip_readers.as_ref().is_some_and(|skip| {
                        skip.hidden.keys().any(|&id| s.affected(id))
                    })
            }) {
                continue;
            }
            candidates.push((root, snapshot));
        }
        let retired: Vec<_> = self
            .cache
            .roots()
            .filter(|id| !candidates.iter().any(|(r, _)| r == id))
            .collect();
        for root in retired {
            self.cache.release(root);
        }
        let mut next = None;
        let mut reuse = false;
        for (root, mut snapshot) in candidates {
            self.cache.register(root);
            let mut inputs = BakeInputs {
                root_size: self.size,
                target_size: self.size,
                max_texture_side: p
                    .delivery
                    .max_texture_side
                    .and_then(|n| n.try_into().ok())
                    .unwrap_or(0),
                is_prefix: false,
                backbuffer_crossing: false,
                enclosing_group: false,
                payloads_pending: false,
            };
            let held = self.held.as_ref().filter(|h| h.root == root);
            let displayed = held.and_then(|h| h.displayed);
            let showing = displayed.is_some()
                && self
                    .cache
                    .stats(root)
                    .is_some_and(|s| s.state == StaticState::Baked);
            let mut reason = held.and_then(|old| match &snapshot {
                None => Some(InvalidationReason::Structure),
                Some(s) if s.members != old.snapshot.members => Some(InvalidationReason::Structure),
                Some(s) if s.env != old.snapshot.env => {
                    Some(InvalidationReason::AncestorEnvironment)
                }
                _ if old.resources.changed(p, st) => Some(InvalidationReason::Payload),
                _ => None,
            });
            if let Some(s) = &mut snapshot {
                s.edge = match displayed {
                    Some(edge) if showing && reason.is_none() => edge,
                    _ => Edge::measure(st, root, &s.env),
                };
                s.check_prefix(st, root, s.edge, &mut inputs);
                // Until Show, the old quad still has to precede the current
                // foreground, even if a refresh waits or an upload is refused.
                if let Some(old) = displayed.filter(|old| inputs.is_prefix && *old != s.edge) {
                    s.check_prefix(st, root, old, &mut inputs);
                }
                if s.edge.copies || displayed.is_some_and(|old| old.copies) {
                    inputs.backbuffer_crossing =
                        background_has_reader(st, root, view.canvas_cull_mask);
                }
            }
            if showing {
                if inputs.max_texture_side != 0
                    && self.size.iter().any(|&n| n > inputs.max_texture_side)
                {
                    reason = Some(InvalidationReason::Target);
                } else if !inputs.is_prefix || inputs.backbuffer_crossing || inputs.enclosing_group
                {
                    reason.get_or_insert(InvalidationReason::AttachInterleaved);
                }
                if let Some(reason) = reason {
                    self.cache.invalidate(root, reason);
                } else {
                    reuse = self.cache.prepare(root, inputs) == Some(BakeDecision::Reuse);
                    continue;
                }
            }
            let resources = snapshot
                .as_ref()
                .filter(|_| inputs.is_prefix)
                .map(|s| Resources::capture(p, st, s));
            inputs.payloads_pending = resources.as_ref().is_some_and(|r| {
                r.textures
                    .keys()
                    .any(|&id| p.awaited_image(st, id).is_some())
            });
            // Invalidation changes the cache state to Pending, but the complete
            // image stays displayed across every deferred frame of a refresh.
            let displayed = displayed.is_some();
            match self.cache.prepare_with_wait(root, inputs, displayed) {
                Some(BakeDecision::Bake) => {
                    next = Some((root, snapshot.unwrap(), resources.unwrap()));
                }
                Some(BakeDecision::Defer) if displayed => {
                    // The old image remains on screen while the replacement
                    // waits for its payloads. Do not restart the defer clock.
                    let h = self.held.as_mut().unwrap();
                    h.pending = None;
                    h.snapshot = snapshot.unwrap();
                    h.resources = resources.unwrap();
                    reuse = true;
                }
                _ => {}
            }
        }
        if !reuse {
            if self
                .held
                .as_ref()
                .is_some_and(|h| next.as_ref().is_none_or(|(root, ..)| *root != h.root))
            {
                p.freed_by_apply += self.release(p, ops, true);
            }
            if let Some((root, snapshot, resources)) = next {
                self.bake(p, ops, root, snapshot, resources);
            }
        }
    }
}

impl Planner {
    /// Each apply supersedes an unreported draw. A stale callback must
    /// neither present an old image nor replace the current operation buffer.
    pub(crate) fn report_background(
        &mut self,
        ticket: u64,
        success: bool,
        ops: &mut OpBuf,
    ) -> bool {
        let Some(mut bg) = self.background.take() else {
            return false;
        };
        let matched = bg.held.as_ref().is_some_and(|h| h.pending == Some(ticket));
        if matched {
            ops.clear();
            self.freed_by_apply += bg.report(self, ops, success);
            self.rs_calls += ops.rs_calls as i64;
        }
        self.background = Some(bg);
        matched
    }

    pub(super) fn cancel_failed_bake(&mut self, failed: &[(u32, bool)], ops: &mut OpBuf) {
        let Some(h) = self.background.as_mut().and_then(|bg| bg.held.as_mut()) else {
            return;
        };
        let Some(ticket) = h.pending else { return };
        if h.resources.textures.keys().any(|id| {
            self.textures
                .get(id)
                .is_some_and(|t| failed.iter().any(|&(handle, _)| handle == t.handle))
        }) {
            if h.displayed.is_some() {
                // Keep the cache pending until the fallback arrives. Merely
                // ignoring the callback would let UPDATE_ONCE overwrite it.
                h.pending = None;
                ops.u(ops::BackgroundOp::Cancel as u32);
            } else {
                self.report_background(ticket, false, ops);
            }
        }
    }

    pub(crate) fn plan_background(&mut self, st: &ResolvedState, ops: &mut OpBuf) {
        let Some(mut bg) = self.background.take() else {
            return;
        };
        let before = ops.rs_calls;
        bg.plan(self, st, ops);
        self.rs_calls += (ops.rs_calls - before) as i64;
        self.background = Some(bg);
    }

    // Physical parenting starts at Bake. Only the matching successful
    // report lets the receiver substitute the frozen image for this tree.
    pub(super) fn private_root(&self) -> Option<Id> {
        self.background.as_ref()?.held.as_ref().map(|h| h.root)
    }

    pub(super) fn release_moving_background(&mut self, ops: &mut OpBuf) {
        let Some(mut bg) = self.background.take() else {
            return;
        };
        if let Some(h) = bg.held.as_ref().filter(|h| {
            self.movement_items
                .keys()
                .any(|&id| h.snapshot.affected(id))
        }) {
            bg.cache.release(h.root);
            let before = ops.rs_calls;
            self.freed_by_apply += bg.release(self, ops, true);
            self.rs_calls += (ops.rs_calls - before) as i64;
        }
        self.background = Some(bg);
    }

    pub(crate) fn release_background(&mut self, ops: &mut OpBuf) {
        let before = ops.rs_calls;
        self.freed_by_apply += self.end_background(ops, true);
        self.rs_calls += (ops.rs_calls - before) as i64;
    }

    pub(super) fn dispose_background(&mut self, ops: &mut OpBuf) -> i64 {
        self.end_background(ops, false)
    }

    fn end_background(&mut self, ops: &mut OpBuf, restore: bool) -> i64 {
        let Some(mut bg) = self.background.take() else {
            return 0;
        };
        let n = bg.release(self, ops, restore);
        for id in bg.cache.roots().collect::<Vec<_>>() {
            bg.cache.release(id);
        }
        bg.marked.clear();
        self.background = Some(bg);
        n
    }
}

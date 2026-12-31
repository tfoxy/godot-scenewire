//! Retained presentation controls shared by the two receivers. Identity follows every
//! accepted transaction, but only a successfully applied picture can be queried or moved.
//! No commands, textures or protocol acknowledgements are copied into this table.
use super::geom::{self, affine_inverse, mul, xform_point, Rect, Xform};
use super::overrides::{contains_rect, Override, HIT_INPUT};
use super::{lower, Applier, IdMap};
use crate::item_meta::ItemMetaTable;
use crate::meta::Session;
use crate::state::{
    Command, EntryStatus, Id, Item, Parent, ParentKind, ResolvedState, TextureKind,
};
use serde_json::{json, Value};
use std::collections::{HashMap, HashSet};

const LIMIT: usize = 64;

enum Query {
    Root,
    Pose,
    Bounds,
}

// Empty geometry still allows a child's drawing to contribute. Unknown geometry
// invalidates the entire subtree so callers never receive a partial union.
enum Drawing {
    Unknown,
    Known(Option<Rect>),
}

struct Node {
    parent: Option<Parent>,
    children: Vec<Id>,
    instance: Option<Box<str>>,
    epoch: u32,
    local: Xform,
    visible: bool,
    host_visible: bool,
    drawing: Drawing,
    input: bool,
    rect: Rect,
    clip: Option<Rect>,
    alpha: f32,
    z: i64,
    inherits_z: bool,
    attach_order: usize,
    identity: bool,
}

#[derive(Default)]
struct Picture {
    frame: i64,
    sequence: i64,
    size: [f32; 2],
    canvases: IdMap<Xform>,
    nodes: IdMap<Node>,
    // None is an ambiguous match. Never pick the first of several visual roots.
    index: HashMap<Box<str>, Option<Id>>,
    // Nonzero host z values that can compete with a raised subtree.
    positive_z: Vec<(Id, Id, i64)>,
}

#[derive(Clone)]
struct Target {
    id: Id,
    generation: u32,
    handle: String,
    instance: String,
    bounds: Rect,
    order: u32,
    raised: bool,
    enabled: bool,
    visible: bool,
    group: Option<String>,
    // The desired presentation delta relative to the host, independent of ancestors.
    delta: Xform,
    host: Xform,
    drawn: Xform,
    local: Xform,
    relative: Xform,
    z: i64,
    // Descendants with their own z setter need explicit ranks as well.
    layers: Vec<(Id, Xform, i64)>,
}

#[derive(Default)]
pub struct Movement {
    epoch: u32,
    pending: Option<Picture>,
    displayed: Option<Picture>,
    targets: Vec<Target>,
}

// A host serializes its pose separately from the float32 canvas chain. Allow
// 1/64 pixel translation error and 0.0001 per basis entry for their rounding.
fn matches_pose(a: &Xform, b: &Xform) -> bool {
    a.iter()
        .zip(b)
        .enumerate()
        .all(|(i, (a, b))| (a - b).abs() <= if i < 4 { 0.0001 } else { 1. / 64. })
}

fn valid(x: &Xform) -> bool {
    let det = x[0] * x[3] - x[1] * x[2];
    x.iter().all(|v| v.is_finite())
        && det.is_finite()
        && det != 0.
        && affine_inverse(x).iter().all(|v| v.is_finite())
}

fn array<const N: usize>(v: &Value) -> Option<[f32; N]> {
    let a = v.as_array().filter(|a| a.len() == N)?;
    let mut out = [0.; N];
    for (n, value) in out.iter_mut().zip(a) {
        *n = value.as_f64()? as f32;
        if !n.is_finite() {
            return None;
        }
    }
    Some(out)
}

fn uint(v: &Value) -> Option<u32> {
    let n = v.as_f64()?;
    (n >= 0. && n <= u32::MAX as f64 && n.fract() == 0.).then_some(n as u32)
}

fn name(v: &Value) -> Option<&str> {
    v.as_str().filter(|s| !s.is_empty() && s.len() <= 128)
}

fn fits(x: &Xform, [a, b, w, h]: Rect) -> bool {
    valid(x)
        && w > 0.
        && h > 0.
        && [[a, b], [a + w, b], [a, b + h], [a + w, b + h]]
            .iter()
            .all(|&p| xform_point(x, p).iter().all(|v| v.is_finite()))
}

impl Picture {
    fn chain(&self, id: Id) -> Option<(Xform, Vec<Id>)> {
        let mut path = Vec::new();
        let mut cursor = id;
        for _ in 0..self.nodes.len() {
            path.push(cursor);
            let p = self.nodes.get(&cursor)?.parent?;
            if p.kind == ParentKind::Canvas {
                path.reverse();
                return Some((*self.canvases.get(&p.id)?, path));
            }
            cursor = p.id;
        }
        None
    }

    fn root(&self, instance: &str) -> Option<(Id, u32)> {
        let id = (*self.index.get(instance)?)?;
        let (_, path) = self.chain(id)?;
        let generation = path.iter().map(|id| self.nodes[id].epoch).max()?;
        Some((id, generation))
    }

    // Match query_subtree_rect: the root itself need not be visible. Below
    // it only the host's visible flag matters, independent of GUI pick rules.
    fn subtree_bounds(&self, root: Id) -> Option<Rect> {
        let (canvas, path) = self.chain(root)?;
        let mut pose = canvas;
        for id in path {
            pose = mul(&pose, &self.nodes.get(&id)?.local);
        }
        let mut stack = vec![(root, pose)];
        let mut out: Option<Rect> = None;
        while let Some((id, xf)) = stack.pop() {
            let n = self.nodes.get(&id)?;
            let Drawing::Known(own) = &n.drawing else {
                return None;
            };
            if let Some(rect) = own {
                let draw = if n.identity { &canvas } else { &xf };
                let bounds = geom::xform_rect(draw, rect);
                if !bounds.iter().all(|v| v.is_finite()) {
                    return None;
                }
                out = Some(out.map_or(bounds, |prev| geom::merge(&prev, &bounds)));
            }
            for child in &n.children {
                let item = self.nodes.get(child)?;
                if item.host_visible {
                    stack.push((*child, mul(&xf, &item.local)));
                }
            }
        }
        out.filter(|r| r.iter().all(|v| v.is_finite()))
    }

    // Compute the local transform required by Godot and the left factor required by
    // the packed applier. The nearest granted ancestor has already moved the subtree.
    fn layout(&self, targets: &mut [Target], initial: bool) -> Option<()> {
        let deltas: IdMap<Xform> = targets.iter().map(|t| (t.id, t.delta)).collect();
        for target in targets.iter_mut() {
            if self.root(&target.instance)? != (target.id, target.generation) {
                return None;
            }
            let (mut host_parent, mut path) = self.chain(target.id)?;
            path.pop()?;
            let mut inherited = geom::IDENTITY;
            for id in path {
                host_parent = mul(&host_parent, &self.nodes[&id].local);
                if let Some(&delta) = deltas.get(&id) {
                    inherited = delta;
                }
            }
            let node = self.nodes.get(&target.id)?;
            if node.identity || !valid(&host_parent) {
                return None;
            }
            let actual = mul(&host_parent, &node.local);
            if initial && !matches_pose(&target.host, &actual) {
                return None;
            }
            target.host = actual;
            target.drawn = mul(&target.delta, &target.host);
            let parent = mul(&inherited, &host_parent);
            if !valid(&parent)
                || !fits(&target.drawn, target.bounds)
                || !fits(&target.host, target.bounds)
            {
                return None;
            }
            target.local = if target.delta == inherited {
                node.local
            } else {
                mul(&affine_inverse(&parent), &target.drawn)
            };
            target.relative = if target.delta == inherited {
                geom::IDENTITY
            } else {
                mul(&target.delta, &affine_inverse(&inherited))
            };
            if !valid(&target.local) || !valid(&target.relative) {
                return None;
            }
        }
        self.order(targets)
    }

    // Godot has no separate raised band. Assign consecutive absolute z values
    // inside each target, preserving every internal host z tie. Relative-zero
    // descendants naturally inherit the assigned level. Never change an
    // unrelated item's order to make room or compare across separate canvases.
    fn order(&self, targets: &mut [Target]) -> Option<()> {
        if targets.is_empty() {
            return Some(());
        }
        // An ordinary grant is only a transform. Its pick order follows the
        // host's effective z and stable attachment order, including later frames.
        targets.sort_unstable_by(|a, b| match (a.raised, b.raised) {
            (true, true) => (a.order, &a.handle).cmp(&(b.order, &b.handle)),
            (false, false) => {
                let key = |id: Id| (self.nodes[&id].z, self.nodes[&id].attach_order);
                key(a.id).cmp(&key(b.id))
            }
            _ => a.raised.cmp(&b.raised),
        });
        let grants: IdMap<_> = targets.iter().map(|t| (t.id, t.raised)).collect();
        let mut canvas = None;
        let mut owners = HashSet::new();
        let mut raised = 4097;
        // Allocate raised bands backwards from CANVAS_ITEM_Z_MAX.
        for t in targets.iter_mut().rev() {
            let (_, path) = self.chain(t.id)?;
            let root_canvas = self.nodes[path.first()?].parent?.id;
            if *canvas.get_or_insert(root_canvas) != root_canvas {
                return None;
            }
            t.layers.clear();
            if !t.raised {
                continue;
            }
            let mut levels = Vec::new();
            let mut stack = vec![t.id];
            while let Some(id) = stack.pop() {
                let n = self.nodes.get(&id)?;
                if id != t.id {
                    if let Some(raised_child) = grants.get(&id) {
                        // A raised ancestor also raises its children on the web.
                        if !raised_child {
                            return None;
                        }
                        continue;
                    }
                }
                if !owners.insert(id) {
                    return None;
                }
                // A nonzero relative z can equal its parent's only because of
                // clamping. Reassign the tie explicitly before moving to a new band.
                if id == t.id || !n.inherits_z {
                    levels.push(n.z);
                    if id != t.id {
                        t.layers.push((id, n.local, n.z));
                    }
                }
                stack.extend(n.children.iter().copied());
            }
            levels.sort_unstable();
            levels.dedup();
            let count = levels.len() as i64;
            raised -= count;
            t.z = raised + levels.binary_search(&self.nodes[&t.id].z).ok()? as i64;
            for (_, _, z) in &mut t.layers {
                *z = raised + levels.binary_search(z).ok()? as i64;
            }
        }
        if raised <= 0
            || self
                .positive_z
                .iter()
                .any(|&(c, id, z)| Some(c) == canvas && z >= raised && !owners.contains(&id))
        {
            return None;
        }
        Some(())
    }

    fn receives(&self, target: &Target, all: &[Target], point: [f32; 2]) -> bool {
        let Some((canvas, mut path)) = self.chain(target.id) else {
            return false;
        };
        let mut parent = canvas;
        let mut alpha = 1.;
        let mut clip = [0., 0., self.size[0], self.size[1]];
        path.pop();
        for id in path {
            let n = &self.nodes[&id];
            let control = all.iter().find(|t| t.id == id);
            if control.is_some_and(|t| !t.visible) {
                return false;
            }
            parent = mul(&parent, control.map_or(&n.local, |t| &t.local));
            let Some(next) = n.admit(canvas, parent, alpha, clip, point) else {
                return false;
            };
            (alpha, clip) = next;
        }
        // A nested grant owns its own input region, never its ancestor's.
        let mut stack = vec![(target.id, target.drawn, alpha, clip)];
        while let Some((id, pose, alpha, clip)) = stack.pop() {
            let Some(n) = self.nodes.get(&id) else {
                continue;
            };
            let Some((alpha, clip)) = n.admit(canvas, pose, alpha, clip, point) else {
                continue;
            };
            let own = if n.identity { canvas } else { pose };
            if n.input && contains_rect(&n.rect, xform_point(&affine_inverse(&own), point)) {
                return true;
            }
            for child in &n.children {
                if all.iter().any(|t| t.id == *child) {
                    continue;
                }
                if let Some(c) = self.nodes.get(child) {
                    stack.push((*child, mul(&pose, &c.local), alpha, clip));
                }
            }
        }
        false
    }
}

impl Node {
    // Match cull_pose and cull_clip. The local input rectangle remains distinct
    // from the rounded, presentation-space draw scissor.
    fn admit(
        &self,
        canvas: Xform,
        pose: Xform,
        parent_alpha: f32,
        mut clip: Rect,
        point: [f32; 2],
    ) -> Option<(f32, Rect)> {
        let alpha = self.alpha * parent_alpha;
        if !self.visible || alpha < 0.007 || !valid(&pose) {
            return None;
        }
        if let Some(rect) = self.clip {
            let xf = if self.identity { canvas } else { pose };
            let intersection = geom::intersect(&clip, &geom::xform_rect(&xf, &rect));
            if intersection[2] < 0.5 || intersection[3] < 0.5 {
                return None;
            }
            clip = intersection.map(geom::round_half_away);
            if !contains_rect(&clip, point) {
                return None;
            }
        }
        Some((alpha, clip))
    }
}

impl Movement {
    /// Called even for a transaction coalesced away before apply. Replacing the latest
    /// pending picture does not lose a temporary removal, ambiguity or reparent.
    pub fn observe(&mut self, state: &ResolvedState, meta: &ItemMetaTable, session: &Session) {
        let v = &session.viewport;
        self.observe_scene(
            state,
            meta,
            geom::presentation_xform(session),
            v.presentation_size
                .unwrap_or(v.logical_size)
                .map(|v| v as f32),
            v.canvas_cull_mask as u32,
        );
    }

    pub(super) fn observe_scene(
        &mut self,
        state: &ResolvedState,
        meta: &ItemMetaTable,
        viewport: Xform,
        size: [f32; 2],
        mask: u32,
    ) {
        // `canvas2d`: the root view's mask, not the one the session started with.
        let mask = state.root_view.map_or(mask, |v| v.canvas_cull_mask);
        let previous = self.pending.as_ref().or(self.displayed.as_ref());
        let mut next = Picture {
            frame: state.frame,
            sequence: state.seq,
            size,
            ..Picture::default()
        };
        let Some(epoch) = self.epoch.checked_add(1) else {
            // Never wrap an identity into a live generation in this view.
            self.pending = Some(next);
            return;
        };
        self.epoch = epoch;
        for canvas in state.canvases.values().filter(|c| c.attached) {
            next.canvases
                .insert(canvas.id, mul(&viewport, &canvas.xform));
        }
        for item in state.items.values() {
            let id = item.id;
            let instance = meta.instance_id(id);
            if let Some(key) = instance {
                next.index
                    .entry(key.into())
                    .and_modify(|v| *v = None)
                    .or_insert(Some(id));
            }
            let prior = previous
                .and_then(|p| p.nodes.get(&id))
                .filter(|n| n.instance.as_deref() == instance && n.parent == item.parent);
            let input = crate::client::hit_filter(meta, id) == Some(HIT_INPUT);
            // Control sends its box even when disable_visibility_clip is set.
            // Only the renderer consults the custom_rect flag for draw clipping.
            let control = item.custom_rect || item.custom_rect_rect != [0.; 4];
            let content = if (item.clip && !item.custom_rect) || (input && !control) {
                super::ablation::movement_content_rect(state, item)
            } else {
                [0.; 4]
            };
            next.nodes.insert(
                id,
                Node {
                    parent: item.parent,
                    children: item.children.clone(),
                    instance: instance.map(Into::into),
                    epoch: prior.map_or(epoch, |n| n.epoch),
                    local: item.xform,
                    visible: item.visible && item.visibility_layer & mask != 0,
                    host_visible: item.visible,
                    drawing: Drawing::Unknown,
                    input,
                    rect: if control {
                        item.custom_rect_rect
                    } else {
                        content
                    },
                    clip: item.clip.then_some(if item.custom_rect {
                        item.custom_rect_rect
                    } else {
                        content
                    }),
                    alpha: item.modulate[3],
                    z: item.z_index,
                    inherits_z: item.z_relative && item.z_index == 0,
                    attach_order: 0,
                    identity: item.use_identity_transform,
                },
            );
        }
        // Use the same order as the canvas walk: stable sibling draw index,
        // behind-parent children, the parent, then the other children. A group
        // composites its children before attaching its own command.
        let mut stack = Vec::new();
        let mut ordinal = 0;
        let mut children = Vec::new();
        let sort = |ids: &mut Vec<Id>| {
            ids.sort_by_key(|id| state.items.get(id).map(|it| it.draw_index));
        };
        for canvas in state.canvases.values().filter(|c| c.attached) {
            children.clone_from(&canvas.items);
            sort(&mut children);
            stack.extend(children.iter().rev().map(|&id| (id, 0, false)));
            while let Some((id, parent_z, attach)) = stack.pop() {
                let Some(item) = state.items.get(&id) else {
                    continue;
                };
                if attach {
                    next.nodes.get_mut(&id).unwrap().attach_order = ordinal;
                    ordinal += 1;
                    continue;
                }
                let z = super::table_view::absolute_z(parent_z, item);
                next.nodes.get_mut(&id).unwrap().z = z;
                if z > 0 {
                    next.positive_z.push((canvas.id, id, z));
                }
                children.clone_from(&item.children);
                sort(&mut children);
                let group = item
                    .canvas_group
                    .is_some_and(|g| g.fit_empty || !item.commands.list.is_empty());
                let behind = |id: &Id| group || state.items.get(id).is_some_and(|it| it.behind);
                stack.extend(
                    children
                        .iter()
                        .rev()
                        .filter(|id| !behind(id))
                        .map(|&id| (id, z, false)),
                );
                stack.push((id, z, true));
                stack.extend(
                    children
                        .iter()
                        .rev()
                        .filter(|id| behind(id))
                        .map(|&id| (id, z, false)),
                );
            }
        }
        // Advance the surviving root's generation too if a duplicate came and went.
        for (instance, id) in &next.index {
            if let Some(id) = id {
                if previous.and_then(|p| p.index.get(instance)) != Some(&Some(*id)) {
                    next.nodes.get_mut(id).unwrap().epoch = epoch;
                }
            }
        }
        self.pending = Some(next);
    }

    pub fn applied(&mut self) {
        if let Some(next) = self.pending.take() {
            if next.layout(&mut self.targets, false).is_none() {
                self.clear();
            }
            self.displayed = Some(next);
        }
    }

    /// Freeze the applied command geometry, without retaining any command or
    /// texture buffers. Both adapters exclude payload-dependent geometry.
    pub fn capture_bounds(
        &mut self,
        state: &ResolvedState,
        animated: impl Iterator<Item = Id>,
        mut drawn: impl FnMut(&Item) -> Option<Rect>,
    ) {
        let Some(p) = self
            .displayed
            .as_mut()
            .filter(|p| p.sequence == state.seq && p.frame == state.frame)
        else {
            return;
        };
        for (id, node) in &mut p.nodes {
            node.drawing = Drawing::Unknown;
            let Some(item) = state.items.get(id) else {
                continue;
            };
            let unsupported = item.commands.list.iter().any(|cmd| {
                matches!(
                    cmd,
                    Command::Mesh { .. }
                        | Command::Multimesh { .. }
                        | Command::Particles { .. }
                        | Command::Unsupported { .. }
                ) || cmd
                    .tex()
                    .and_then(|id| state.textures.get(&id))
                    .is_some_and(|t| {
                        matches!(t.kind, TextureKind::Viewport | TextureKind::Proxy)
                            || t.canvas
                                .as_ref()
                                .and_then(|c| c.diffuse)
                                .and_then(|d| state.textures.get(&d))
                                .is_some_and(|d| {
                                    matches!(d.kind, TextureKind::Viewport | TextureKind::Proxy)
                                })
                    })
            });
            if unsupported {
                continue;
            }
            node.drawing = if item.commands.list.is_empty() {
                Drawing::Known(None)
            } else {
                Drawing::Known(drawn(item))
            };
        }
        for id in animated {
            if let Some(node) = p.nodes.get_mut(&id) {
                node.drawing = Drawing::Unknown;
            }
        }
    }

    /// Native apply issues RenderingServer calls and retains no packed draw
    /// list. Reuse the same lowering scratch for every supported item.
    pub fn capture_native_bounds(
        &mut self,
        state: &ResolvedState,
        animated: impl Iterator<Item = Id>,
        available: impl Fn(Id) -> bool,
    ) {
        let tables = AppliedTextures {
            state,
            available: &available,
        };
        let mut scratch = lower::Lowered::default();
        self.capture_bounds(state, animated, |item| {
            scratch = lower::lower_reusing(
                &item.commands,
                &tables,
                Default::default(),
                std::mem::take(&mut scratch),
            );
            (!scratch.draws.is_empty()).then_some(scratch.rect)
        });
    }

    pub fn picture(&self) -> Value {
        self.displayed.as_ref().map_or_else(
            || json!({}),
            |p| json!({"frame":p.frame,"sequence":p.sequence}),
        )
    }

    pub fn roots(&self, ids: &Value) -> Value {
        self.resolve_rows(ids, Query::Root)
    }

    /// Global host poses at the displayed picture. Deliberately independent of the
    /// active grant, pending metadata and any local lift or presentation override.
    pub fn poses(&self, ids: &Value) -> Value {
        self.resolve_rows(ids, Query::Pose)
    }

    pub fn bounds(&self, ids: &Value) -> Value {
        self.resolve_rows(ids, Query::Bounds)
    }

    fn resolve_rows(&self, ids: &Value, query: Query) -> Value {
        let Some((p, ids)) = self
            .displayed
            .as_ref()
            .zip(ids.as_array().filter(|a| a.len() <= LIMIT))
        else {
            return json!([]);
        };
        let mut roots = Vec::new();
        let mut seen = HashSet::new();
        for instance in ids {
            let Some(key) = name(instance) else {
                return json!([]);
            };
            // Preserve evidence for unaffected siblings. The client rejects a
            // partial new grant but can retire only the identities it lost.
            let Some((root, generation)) = p.root(key) else {
                continue;
            };
            if !seen.insert(root) {
                return json!([]);
            }
            let mut row =
                json!({"instanceId":instance,"root":root.to_string(),"itemGeneration":generation});
            if matches!(query, Query::Bounds) {
                let Some(bounds) = p.subtree_bounds(root) else {
                    continue;
                };
                row["bounds"] = json!(bounds);
            } else if matches!(query, Query::Pose) {
                let Some((mut pose, path)) = p.chain(root) else {
                    continue;
                };
                for id in path {
                    pose = mul(&pose, &p.nodes[&id].local);
                }
                if !valid(&pose) || p.nodes[&root].identity {
                    continue;
                }
                row["pose"] = json!(pose);
            }
            roots.push(row);
        }
        Value::Array(roots)
    }

    fn parse(&self, frame: i64, rows: &Value) -> Option<Vec<Target>> {
        let p = self.displayed.as_ref().filter(|p| p.frame == frame)?;
        let rows = rows.as_array().filter(|a| a.len() <= LIMIT)?;
        let mut targets = Vec::with_capacity(rows.len());
        let mut items = HashSet::new();
        let mut handles = HashSet::new();
        let mut raised_groups = HashSet::new();
        for row in rows {
            let instance = name(&row["instanceId"])?;
            let (id, generation) = p.root(instance)?;
            let handle = name(&row["handle"])?;
            if !items.insert(id)
                || !handles.insert(handle)
                || name(&row["root"])? != id.to_string()
                || uint(&row["itemGeneration"])? != generation
                || uint(&row["generation"])? == 0
            {
                return None;
            }
            let flags = uint(&row["flags"])?;
            let bounds = array(&row["bounds"])?;
            let pose = array(&row["pose"])?;
            let drawn = array(&row["drawn"])?;
            if flags > 15 || !fits(&pose, bounds) || !fits(&drawn, bounds) {
                return None;
            }
            let delta = if pose == drawn {
                geom::IDENTITY
            } else {
                mul(&drawn, &affine_inverse(&pose))
            };
            if !valid(&delta) {
                return None;
            }
            let group = if row["group"].is_null() {
                None
            } else {
                Some(name(&row["group"])?.to_owned())
            };
            let raised = row["raised"].as_bool()?;
            if let Some(g) = group.as_ref().filter(|_| raised) {
                raised_groups.insert(g.clone());
            }
            targets.push(Target {
                id,
                generation,
                instance: instance.to_owned(),
                handle: handle.to_owned(),
                order: uint(&row["order"])?,
                enabled: flags & 2 != 0,
                visible: flags & 1 != 0,
                bounds,
                group,
                raised,
                delta,
                host: pose,
                drawn,
                local: geom::IDENTITY,
                relative: geom::IDENTITY,
                z: 0,
                layers: Vec::new(),
            });
        }
        for t in &mut targets {
            t.raised |= t.group.as_ref().is_some_and(|g| raised_groups.contains(g));
        }
        p.layout(&mut targets, true)?;
        Some(targets)
    }

    pub fn replace(&mut self, frame: i64, rows: &Value) -> bool {
        let Some(next) = self.parse(frame, rows) else {
            return false;
        };
        self.targets = next;
        true
    }

    pub fn invalidate(&mut self) {
        self.pending = None;
        self.displayed = None;
        self.clear();
    }

    pub fn clear(&mut self) {
        self.targets.clear();
    }

    fn hit(&self, point: [f32; 2], capture: Option<&str>) -> Option<Value> {
        let p = self.displayed.as_ref()?;
        if capture.is_none() && !contains_rect(&[0., 0., p.size[0], p.size[1]], point) {
            return None;
        }
        for t in self.targets.iter().rev() {
            if !t.enabled || !t.visible || capture.is_some_and(|h| h != t.handle) {
                continue;
            }
            let local = xform_point(&affine_inverse(&t.drawn), point);
            if capture.is_none()
                && (!contains_rect(&t.bounds, local) || !p.receives(t, &self.targets, point))
            {
                continue;
            }
            let mapped = xform_point(&t.host, local);
            if !mapped.iter().chain(&local).all(|f| f.is_finite()) {
                return None;
            }
            return Some(json!({"handle":t.handle,"local":local,"drawn":point,"mapped":mapped}));
        }
        None
    }

    pub fn pick(&self, x: f32, y: f32) -> Value {
        self.hit([x, y], None).unwrap_or_else(|| json!({}))
    }

    /// Both platform bindings carry only bounded shell-owned JSON, never remote code.
    pub fn request(&mut self, json: &str) -> String {
        if json.len() > 131072 {
            return "false".into();
        }
        let Ok(v) = serde_json::from_str::<Value>(json) else {
            return "false".into();
        };
        match v["op"].as_str() {
            Some("picture") => self.picture(),
            Some("roots") => self.roots(&v["ids"]),
            Some("poses") => self.poses(&v["ids"]),
            Some("bounds") => self.bounds(&v["ids"]),
            Some("pick") => array(&v["point"])
                .and_then(|point| self.hit(point, name(&v["handle"])))
                .unwrap_or_else(|| json!({})),
            Some("replace") => Value::Bool(
                uint(&v["frame"]).is_some_and(|frame| self.replace(i64::from(frame), &v["rows"])),
            ),
            Some("clear") => {
                self.clear();
                Value::Bool(true)
            }
            _ => Value::Bool(false),
        }
        .to_string()
    }

    /// Godot receives parent-local poses, while both tree pickers and the canvas
    /// applier use a presentation-space left factor.
    /// None means the host's z and z_relative must remain in force.
    pub fn native(&self) -> impl Iterator<Item = (Id, Xform, Option<i64>, bool)> + '_ {
        self.targets.iter().flat_map(|t| {
            std::iter::once((t.id, t.local, t.raised.then_some(t.z), t.visible))
                .chain(t.layers.iter().map(|&(id, xf, z)| (id, xf, Some(z), true)))
        })
    }

    pub fn override_of(&self, id: Id) -> Option<Override> {
        let t = self.targets.iter().find(|t| t.id == id)?;
        Some(Override {
            xform: t.relative,
            modulate: [1.; 4],
            visible: t.visible,
            frozen: false,
            cached: false,
            raise: t.raised,
            clip_outset: [0.; 4],
        })
    }

    pub fn packed(&self) -> (Vec<Id>, Vec<f32>) {
        let mut ids = Vec::new();
        let mut values = Vec::new();
        for t in &self.targets {
            ids.push(t.id);
            values.extend(t.relative);
            values.extend([1.; 4]);
            values.extend([
                if t.visible { 1. } else { 0. },
                if t.raised { 4. } else { 0. },
            ]);
            values.extend([0.; 4]);
        }
        (ids, values)
    }

    pub fn install(&self, applier: &mut Applier) -> Result<(), String> {
        let (ids, values) = self.packed();
        applier.set_overrides(&ids, &values)?;
        self.install_order(applier);
        Ok(())
    }

    /// Install the retained movement order alongside a composed override table.
    pub fn install_order(&self, applier: &mut Applier) {
        let order: IdMap<i64> = self
            .native()
            .filter_map(|(id, _, z, _)| z.map(|z| (id, z)))
            .collect();
        if order != applier.movement_order {
            applier.movement_order = order;
            applier.ov_walk = true;
        }
    }
}

struct AppliedTextures<'a> {
    state: &'a ResolvedState,
    available: &'a dyn Fn(Id) -> bool,
}

impl lower::Tables for AppliedTextures<'_> {
    fn texture_draw(&self, id: Id) -> lower::TexDraw {
        use lower::TexDraw;
        let Some(t) = self.state.textures.get(&id) else {
            return TexDraw::Skip;
        };
        if !(self.available)(id) {
            return TexDraw::Skip;
        }
        if t.status == EntryStatus::Freed {
            return TexDraw::White;
        }
        match t.kind {
            TextureKind::Canvas => {
                let diffuse = t
                    .canvas
                    .as_ref()
                    .and_then(|c| c.diffuse)
                    .and_then(|id| self.state.textures.get(&id));
                match diffuse
                    .filter(|d| d.kind != TextureKind::Canvas)
                    .map(|d| self.texture_draw(d.id))
                {
                    Some(size @ TexDraw::Sized(..)) => size,
                    _ => TexDraw::White,
                }
            }
            TextureKind::Image => {
                let [w, h] = t.logical_size();
                TexDraw::Sized(w as u32, h as u32, t.mipmaps)
            }
            TextureKind::Placeholder => TexDraw::Sized(4, 4, false),
            TextureKind::Viewport | TextureKind::Proxy => TexDraw::Skip,
        }
    }

    fn mesh(&self, _id: Id) -> Option<(Vec<&super::payloads::MeshGeometry>, Rect)> {
        None
    }
}

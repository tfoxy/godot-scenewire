//! Retained presentation controls shared by the two receivers. Identity follows every
//! accepted transaction, but only a successfully applied picture can be queried or moved.
//! No commands, textures or protocol acknowledgements are copied into this table.
use super::geom::{self, affine_inverse, mul, xform_point, Rect, Xform};
use super::overrides::{contains_rect, Override};
use super::{lower, Applier, IdMap, IdSet};
use crate::item_meta::{ItemMetaCol, ItemMetaRow, ItemMetaTable};
use crate::meta::Session;
use crate::state::{
    Command, EntryStatus, Id, Item, Parent, ParentKind, ResolvedState, TextureKind, TxDelta,
};
use serde_json::{json, Value};
use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet};
use std::sync::Arc;

const LIMIT: usize = 64;

enum Query {
    Root,
    Pose,
    Bounds,
}

// Empty geometry still allows a child's drawing to contribute. Unknown geometry
// invalidates the entire subtree so callers never receive a partial union.
#[derive(Clone, Debug, PartialEq)]
enum Drawing {
    Unknown,
    Known(Option<Rect>),
}

#[derive(Clone, Debug, PartialEq)]
struct Node {
    parent: Option<Parent>,
    children: Arc<[Id]>,
    instance: Option<Arc<str>>,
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
    order: OrderInputs,
    fallback_rect: bool,
    rect_inputs: RectInputs,
    attach_order: usize,
    identity: bool,
}

#[derive(Clone, Debug, PartialEq, Eq)]
struct OrderInputs {
    draw_index: i64,
    z_index: i64,
    relative: bool,
    behind: bool,
    group: bool,
}

#[derive(Clone, Debug, PartialEq)]
struct RectInputs {
    custom: bool,
    rect: Rect,
    clip: bool,
}

impl RectInputs {
    fn from_item(item: &Item) -> Self {
        Self {
            custom: item.custom_rect,
            rect: item.custom_rect_rect,
            clip: item.clip,
        }
    }

    fn resolve(
        &self,
        state: &ResolvedState,
        item: &Item,
        input: bool,
    ) -> (Rect, Option<Rect>, bool) {
        // Control sends its box even when disable_visibility_clip is set.
        // Only the renderer consults the custom_rect flag for draw clipping.
        let control = self.custom || self.rect != [0.; 4];
        let fallback = (self.clip && !self.custom) || (input && !control);
        let content = if fallback {
            super::ablation::movement_content_rect(state, item)
        } else {
            [0.; 4]
        };
        (
            if control { self.rect } else { content },
            self.clip
                .then_some(if self.custom { self.rect } else { content }),
            fallback,
        )
    }
}

impl OrderInputs {
    fn from_item(item: &Item) -> Self {
        Self {
            draw_index: item.draw_index,
            z_index: item.z_index,
            relative: item.z_relative,
            behind: item.behind,
            group: item
                .canvas_group
                .is_some_and(|g| g.fit_empty || !item.commands.list.is_empty()),
        }
    }
}

#[derive(Clone, Debug, PartialEq)]
struct Canvas {
    xform: Xform,
    items: Arc<[Id]>,
}

type InstanceIndex = HashMap<Arc<str>, BTreeSet<Id>>;
type PriorOwners = HashMap<Arc<str>, Option<Id>>;

#[derive(Clone, Debug, Default, PartialEq)]
struct Picture {
    frame: i64,
    sequence: i64,
    size: [f32; 2],
    viewport: Xform,
    mask: u32,
    canvases: BTreeMap<Id, Canvas>,
    nodes: IdMap<Node>,
    // Keep every holder so removing a duplicate restores its surviving owner.
    index: InstanceIndex,
    fallback_rects: IdSet,
    order_stale: bool,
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

#[cfg(test)]
#[derive(Default, Debug, PartialEq, Eq)]
pub(super) struct MovementWork {
    pub observed: usize,
    pub applied: usize,
    pub captured: usize,
    pub child_lists_copied: usize,
    pub names_copied: usize,
    pub fallback_rects_computed: usize,
}

#[derive(Default)]
pub struct Movement {
    epoch: u32,
    latest: Option<Picture>,
    pending: bool,
    rebuild_displayed: bool,
    changed_items: IdSet,
    changed_canvases: IdSet,
    capture_dirty: IdSet,
    capture_all: bool,
    captured_animated: IdSet,
    #[cfg(test)]
    work: MovementWork,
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
                return Some((self.canvases.get(&p.id)?.xform, path));
            }
            cursor = p.id;
        }
        None
    }

    fn root(&self, instance: &str) -> Option<(Id, u32)> {
        let id = self.unique_owner(instance)?;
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
            for child in n.children.iter() {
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
    fn layout(&mut self, targets: &mut [Target], initial: bool) -> Option<()> {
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
        if !targets.is_empty() && self.order_stale {
            self.refresh_order();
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
        let mut owners = IdSet::default();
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
                if id == t.id || !(n.order.relative && n.order.z_index == 0) {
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
            for child in n.children.iter() {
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

// Resolve the two requested columns once per observation.
struct MovementMeta<'a> {
    table: &'a ItemMetaTable,
    instance: Option<usize>,
    mouse: Option<usize>,
}

impl<'a> MovementMeta<'a> {
    fn new(table: &'a ItemMetaTable) -> Self {
        Self {
            table,
            instance: table
                .grant
                .as_ref()
                .and_then(|g| g.field_column("instance_id")),
            mouse: table
                .grant
                .as_ref()
                .and_then(|g| g.field_column("mouse_filter")),
        }
    }

    fn fields(&self, id: Id) -> (Option<&'a str>, bool) {
        let Some(ItemMetaRow::Node(cells)) = self.table.row(id) else {
            return (None, false);
        };
        let instance = self
            .instance
            .and_then(|col| cells.get(col))
            .and_then(ItemMetaCol::str);
        let mouse = self
            .mouse
            .and_then(|col| cells.get(col))
            .and_then(ItemMetaCol::uint);
        (instance, matches!(mouse.map(|v| v as u8 & 3), Some(0 | 1)))
    }
}

impl Node {
    fn from_item(
        state: &ResolvedState,
        item: &Item,
        meta: &MovementMeta<'_>,
        mask: u32,
        epoch: u32,
        prior: Option<&Node>,
    ) -> Self {
        let (instance, input) = meta.fields(item.id);
        let epoch = prior
            .filter(|n| n.instance.as_deref() == instance && n.parent == item.parent)
            .map_or(epoch, |n| n.epoch);
        let rect_inputs = RectInputs::from_item(item);
        let (rect, clip, fallback_rect) = rect_inputs.resolve(state, item, input);
        Self {
            parent: item.parent,
            children: Arc::from(item.children.as_slice()),
            instance: instance.map(Into::into),
            epoch,
            local: item.xform,
            visible: item.visible && item.visibility_layer & mask != 0,
            host_visible: item.visible,
            drawing: Drawing::Unknown,
            input,
            rect,
            clip,
            alpha: item.modulate[3],
            z: item.z_index,
            order: OrderInputs::from_item(item),
            fallback_rect,
            rect_inputs,
            attach_order: 0,
            identity: item.use_identity_transform,
        }
    }
}

fn same_instance(before: Option<&Arc<str>>, after: Option<&Arc<str>>) -> bool {
    match (before, after) {
        (Some(a), Some(b)) => Arc::ptr_eq(a, b),
        (None, None) => true,
        _ => false,
    }
}

fn unique_owner(index: &InstanceIndex, instance: &str) -> Option<Id> {
    let holders = index.get(instance)?;
    (holders.len() == 1).then(|| *holders.first().unwrap())
}

fn update_index(
    index: &mut InstanceIndex,
    id: Id,
    before: Option<&Arc<str>>,
    after: Option<&Arc<str>>,
    prior_owners: Option<&mut PriorOwners>,
) {
    if same_instance(before, after) {
        return;
    }
    // Record the owner before the first edit of each name in this transaction.
    if let Some(owners) = prior_owners {
        for key in before.into_iter().chain(after) {
            owners
                .entry(key.clone())
                .or_insert_with(|| unique_owner(index, key));
        }
    }
    if let Some(key) = before {
        let holders = index.get_mut(key).unwrap();
        holders.remove(&id);
        if holders.is_empty() {
            index.remove(key);
        }
    }
    if let Some(key) = after {
        index.entry(key.clone()).or_default().insert(id);
    }
}

impl Picture {
    fn unique_owner(&self, instance: &str) -> Option<Id> {
        unique_owner(&self.index, instance)
    }

    fn set_node(&mut self, id: Id, mut node: Option<Node>, prior_owners: Option<&mut PriorOwners>) {
        let old = self.nodes.get(&id);
        let before = old.and_then(|n| n.instance.as_ref());
        let after = node.as_ref().and_then(|n| n.instance.as_ref());
        update_index(&mut self.index, id, before, after, prior_owners);
        match (old, node.as_mut()) {
            (Some(old), Some(new)) => {
                self.order_stale |= old.parent != new.parent
                    || !Arc::ptr_eq(&old.children, &new.children)
                    || old.order != new.order;
                new.z = old.z;
                new.attach_order = old.attach_order;
            }
            _ => self.order_stale = true,
        }
        let was_fallback = old.is_some_and(|n| n.fallback_rect);
        let is_fallback = node.as_ref().is_some_and(|n| n.fallback_rect);
        if was_fallback != is_fallback {
            if is_fallback {
                self.fallback_rects.insert(id);
            } else {
                self.fallback_rects.remove(&id);
            }
        }
        if let Some(node) = node {
            self.nodes.insert(id, node);
        } else {
            self.nodes.remove(&id);
        }
    }

    fn set_canvas(&mut self, id: Id, canvas: Option<Canvas>) {
        self.order_stale |= match (self.canvases.get(&id), canvas.as_ref()) {
            (Some(old), Some(new)) => !Arc::ptr_eq(&old.items, &new.items),
            (None, None) => false,
            _ => true,
        };
        if let Some(canvas) = canvas {
            self.canvases.insert(id, canvas);
        } else {
            self.canvases.remove(&id);
        }
    }

    fn canvas(
        state: &ResolvedState,
        id: Id,
        viewport: Xform,
        prior: Option<&Canvas>,
    ) -> Option<Canvas> {
        let canvas = state.canvases.get(&id).filter(|c| c.attached)?;
        Some(Canvas {
            xform: mul(&viewport, &canvas.xform),
            items: prior
                .filter(|p| p.items.as_ref() == canvas.items.as_slice())
                .map_or_else(|| Arc::from(canvas.items.as_slice()), |p| p.items.clone()),
        })
    }

    fn rebuild(
        mut self,
        state: &ResolvedState,
        meta: &MovementMeta<'_>,
        epoch: u32,
        previous: Option<&Picture>,
    ) -> Self {
        for canvas in state.canvases.values().filter(|c| c.attached) {
            self.set_canvas(
                canvas.id,
                Self::canvas(state, canvas.id, self.viewport, None),
            );
        }
        for item in state.items.values() {
            let prior = previous.and_then(|p| p.nodes.get(&item.id));
            self.set_node(
                item.id,
                Some(Node::from_item(state, item, meta, self.mask, epoch, prior)),
                None,
            );
        }
        // Advance only an owner that is unique now and was not unique before.
        for (instance, holders) in &self.index {
            if holders.len() == 1 {
                let id = *holders.first().unwrap();
                if previous.and_then(|p| p.unique_owner(instance)) != Some(id) {
                    self.nodes.get_mut(&id).unwrap().epoch = epoch;
                }
            }
        }
        self
    }

    fn refresh_order(&mut self) {
        self.order_stale = false;
        self.positive_z.clear();
        for node in self.nodes.values_mut() {
            node.z = node.order.z_index;
            node.attach_order = 0;
        }
        // Stable sibling draw index, behind-parent children, parent, then the
        // other children. A group composites children before its own command.
        let mut stack = Vec::new();
        let mut ordinal = 0;
        let mut children = Vec::new();
        for (&canvas, c) in &self.canvases {
            children.clear();
            children.extend_from_slice(&c.items);
            children.sort_by_key(|id| self.nodes.get(id).map(|n| n.order.draw_index));
            stack.extend(children.iter().rev().map(|&id| (id, 0, false)));
            while let Some((id, parent_z, attach)) = stack.pop() {
                let Some(node) = self.nodes.get_mut(&id) else {
                    continue;
                };
                if attach {
                    node.attach_order = ordinal;
                    ordinal += 1;
                    continue;
                }
                let z = if node.order.relative {
                    (parent_z + node.order.z_index)
                        .clamp(super::table_view::Z_MIN, super::table_view::Z_MAX)
                } else {
                    node.order.z_index
                };
                node.z = z;
                if z > 0 {
                    self.positive_z.push((canvas, id, z));
                }
                children.clear();
                children.extend_from_slice(&node.children);
                let group = node.order.group;
                children.sort_by_key(|id| self.nodes.get(id).map(|n| n.order.draw_index));
                let behind = |id: &Id| group || self.nodes.get(id).is_some_and(|n| n.order.behind);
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
    }
}

impl Movement {
    /// Called even for a transaction coalesced away before apply. None for
    /// meta_ids denotes a full item_meta record; an empty slice means no changed rows.
    pub fn observe(
        &mut self,
        state: &ResolvedState,
        delta: &TxDelta,
        meta: &ItemMetaTable,
        meta_ids: Option<&[Id]>,
        session: &Session,
    ) {
        let v = &session.viewport;
        self.observe_scene(
            state,
            delta,
            meta,
            meta_ids,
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
        delta: &TxDelta,
        meta: &ItemMetaTable,
        meta_ids: Option<&[Id]>,
        viewport: Xform,
        size: [f32; 2],
        mask: u32,
    ) {
        // canvas2d: the root view's mask can change after the session starts.
        let mask = state.root_view.map_or(mask, |v| v.canvas_cull_mask);
        self.pending = true;
        // Texture kind and canvas diffuse can change whether any command is supported.
        self.capture_all |=
            !delta.textures_upserted.is_empty() || !delta.textures_removed.is_empty();
        let header = Picture {
            frame: state.frame,
            sequence: state.seq,
            size,
            viewport,
            mask,
            ..Picture::default()
        };
        let Some(epoch) = self.epoch.checked_add(1) else {
            // Never wrap an identity into a live generation in this view.
            self.latest = Some(header);
            self.rebuild_displayed = true;
            return;
        };
        self.epoch = epoch;
        let meta = MovementMeta::new(meta);
        let rebuild = delta.full
            || meta_ids.is_none()
            || self
                .latest
                .as_ref()
                .is_none_or(|p| p.mask != mask || Some(p.sequence) != state.seq.checked_sub(1));
        if rebuild {
            let picture = header.rebuild(state, &meta, epoch, self.latest.as_ref());
            #[cfg(test)]
            {
                self.work.observed += picture.nodes.len();
                self.work.child_lists_copied += picture.nodes.len();
                self.work.names_copied += picture
                    .nodes
                    .values()
                    .filter(|node| node.instance.is_some())
                    .count();
                self.work.fallback_rects_computed += picture.fallback_rects.len();
            }
            self.latest = Some(picture);
            self.rebuild_displayed = true;
            self.changed_items.clear();
            self.changed_canvases.clear();
            return;
        }
        let latest = self.latest.as_mut().unwrap();
        let mut canvases: IdSet = delta
            .canvases_upserted
            .iter()
            .chain(&delta.canvases_removed)
            .copied()
            .collect();
        if latest.viewport != viewport {
            canvases.extend(latest.canvases.keys().copied());
        }
        for id in canvases {
            let canvas = Picture::canvas(state, id, viewport, latest.canvases.get(&id));
            latest.set_canvas(id, canvas);
            self.changed_canvases.insert(id);
        }
        latest.frame = state.frame;
        latest.sequence = state.seq;
        latest.viewport = viewport;
        latest.size = size;
        let meta_ids: IdSet = meta_ids.unwrap().iter().copied().collect();
        let mut ids: IdSet = delta
            .items_upserted
            .iter()
            .chain(&delta.items_removed)
            .chain(&delta.items_commands)
            .chain(&meta_ids)
            .copied()
            .collect();
        let resources_changed = delta.movement_resources_changed();
        if resources_changed {
            ids.extend(&latest.fallback_rects);
        }
        let mut prior_owners = PriorOwners::new();
        for id in ids {
            #[cfg(test)]
            {
                self.work.observed += 1;
            }
            let item = state.items.get(&id);
            if let (Some(node), Some(item)) = (latest.nodes.get_mut(&id), item) {
                let mut previous_instance = None;
                let mut input_changed = false;
                if meta_ids.contains(&id) {
                    let (instance, input) = meta.fields(id);
                    if node.instance.as_deref() != instance {
                        previous_instance = Some(std::mem::replace(
                            &mut node.instance,
                            instance.map(Arc::from),
                        ));
                        node.epoch = epoch;
                        #[cfg(test)]
                        {
                            self.work.names_copied += usize::from(instance.is_some());
                        }
                    }
                    input_changed = node.input != input;
                    node.input = input;
                }
                if node.parent != item.parent {
                    node.parent = item.parent;
                    node.epoch = epoch;
                    latest.order_stale = true;
                }
                if node.children.as_ref() != item.children.as_slice() {
                    node.children = Arc::from(item.children.as_slice());
                    latest.order_stale = true;
                    #[cfg(test)]
                    {
                        self.work.child_lists_copied += 1;
                    }
                }
                let order = OrderInputs::from_item(item);
                if node.order != order {
                    node.order = order;
                    latest.order_stale = true;
                }
                let rect_inputs = RectInputs::from_item(item);
                if input_changed
                    || node.rect_inputs != rect_inputs
                    || (node.fallback_rect
                        && (resources_changed || delta.items_commands.binary_search(&id).is_ok()))
                {
                    let (rect, clip, fallback) = rect_inputs.resolve(state, item, node.input);
                    node.rect_inputs = rect_inputs;
                    node.rect = rect;
                    node.clip = clip;
                    #[cfg(test)]
                    {
                        self.work.fallback_rects_computed += usize::from(fallback);
                    }
                    if node.fallback_rect != fallback {
                        node.fallback_rect = fallback;
                        if fallback {
                            latest.fallback_rects.insert(id);
                        } else {
                            latest.fallback_rects.remove(&id);
                        }
                    }
                }
                node.local = item.xform;
                node.visible = item.visible && item.visibility_layer & mask != 0;
                node.host_visible = item.visible;
                node.alpha = item.modulate[3];
                node.identity = item.use_identity_transform;
                if let Some(before) = previous_instance.as_ref() {
                    update_index(
                        &mut latest.index,
                        id,
                        before.as_ref(),
                        node.instance.as_ref(),
                        Some(&mut prior_owners),
                    );
                }
            } else {
                let node = item.map(|item| Node::from_item(state, item, &meta, mask, epoch, None));
                #[cfg(test)]
                if let Some(node) = &node {
                    self.work.child_lists_copied += 1;
                    self.work.names_copied += usize::from(node.instance.is_some());
                    self.work.fallback_rects_computed += usize::from(node.fallback_rect);
                }
                latest.set_node(id, node, Some(&mut prior_owners));
            }
            self.changed_items.insert(id);
        }
        for (key, before) in prior_owners {
            if let Some(id) = latest.unique_owner(&key).filter(|id| Some(*id) != before) {
                #[cfg(test)]
                {
                    self.work.observed += 1;
                }
                latest.nodes.get_mut(&id).unwrap().epoch = epoch;
                self.changed_items.insert(id);
            }
        }
    }

    pub fn applied(&mut self) {
        if !std::mem::take(&mut self.pending) {
            return;
        }
        let latest = self.latest.as_ref().unwrap();
        if std::mem::take(&mut self.rebuild_displayed) {
            #[cfg(test)]
            {
                self.work.applied += latest.nodes.len();
            }
            self.displayed = Some(latest.clone());
            self.capture_all = true;
            self.changed_items.clear();
            self.changed_canvases.clear();
        } else {
            let displayed = self.displayed.as_mut().unwrap();
            displayed.frame = latest.frame;
            displayed.sequence = latest.sequence;
            displayed.size = latest.size;
            displayed.viewport = latest.viewport;
            displayed.mask = latest.mask;
            for id in self.changed_items.drain() {
                #[cfg(test)]
                {
                    self.work.applied += 1;
                }
                self.capture_dirty.insert(id);
                displayed.set_node(id, latest.nodes.get(&id).cloned(), None);
            }
            for id in self.changed_canvases.drain() {
                displayed.set_canvas(id, latest.canvases.get(&id).cloned());
            }
        }
        if self
            .displayed
            .as_mut()
            .unwrap()
            .layout(&mut self.targets, false)
            .is_none()
        {
            self.clear();
        }
    }

    /// Freeze the applied command geometry, without retaining any command or
    /// texture buffers. Both adapters exclude payload-dependent geometry.
    fn capture_bounds(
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
        let animated: IdSet = animated.collect();
        if std::mem::take(&mut self.capture_all) {
            self.capture_dirty.extend(p.nodes.keys().copied());
        }
        self.capture_dirty.extend(self.captured_animated.drain());
        self.capture_dirty.extend(&animated);
        for id in self.capture_dirty.drain() {
            #[cfg(test)]
            {
                self.work.captured += 1;
            }
            let Some(node) = p.nodes.get_mut(&id) else {
                continue;
            };
            node.drawing = Drawing::Unknown;
            if animated.contains(&id) {
                continue;
            }
            let Some(item) = state.items.get(&id) else {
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
        self.captured_animated = animated;
    }

    /// A fresh web applier has no prior lowering history. Enable tracking before it applies.
    pub fn track_web_bounds(&mut self, applier: &mut Applier) {
        if applier.movement_bounds_dirty.is_none() {
            applier.movement_bounds_dirty = Some(IdSet::default());
            self.capture_all = true;
        }
    }

    /// Relowerings outside a transaction remain dirty until the next capture.
    pub fn capture_web_bounds(
        &mut self,
        state: &ResolvedState,
        animated: impl Iterator<Item = Id>,
        applier: &mut Applier,
    ) {
        use super::overrides::PickSource;
        if let Some(ids) = &mut applier.movement_bounds_dirty {
            self.capture_dirty.extend(ids.drain());
        }
        self.capture_bounds(state, animated, |item| applier.drawn_rect(item.id));
    }

    /// Native apply issues RenderingServer calls and retains no packed draw
    /// list. Reuse the same lowering scratch for every supported item.
    pub fn capture_native_bounds(
        &mut self,
        state: &ResolvedState,
        animated: impl Iterator<Item = Id>,
        textures_changed: bool,
        available: impl Fn(Id) -> bool,
    ) {
        self.capture_all |= textures_changed;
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

    #[cfg(test)]
    pub(super) fn shared_node_data(&self, id: Id) -> (Arc<[Id]>, Arc<str>) {
        let latest = &self.latest.as_ref().unwrap().nodes[&id];
        let displayed = &self.displayed.as_ref().unwrap().nodes[&id];
        assert!(Arc::ptr_eq(&latest.children, &displayed.children));
        assert!(same_instance(
            latest.instance.as_ref(),
            displayed.instance.as_ref()
        ));
        (
            latest.children.clone(),
            latest.instance.as_ref().unwrap().clone(),
        )
    }

    #[cfg(test)]
    pub(super) fn take_work(&mut self) -> MovementWork {
        std::mem::take(&mut self.work)
    }

    #[cfg(test)]
    pub(super) fn assert_matches(&self, reference: &Self) {
        let normalize = |picture: &Option<Picture>| {
            picture.clone().map(|mut p| {
                p.refresh_order();
                p
            })
        };
        assert_eq!(
            normalize(&self.latest),
            normalize(&reference.latest),
            "latest picture"
        );
        assert_eq!(
            normalize(&self.displayed),
            normalize(&reference.displayed),
            "displayed picture"
        );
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
        let mut seen = IdSet::default();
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

    fn parse(&mut self, frame: i64, rows: &Value) -> Option<Vec<Target>> {
        let p = self.displayed.as_mut().filter(|p| p.frame == frame)?;
        let rows = rows.as_array().filter(|a| a.len() <= LIMIT)?;
        let mut targets = Vec::with_capacity(rows.len());
        let mut items = IdSet::default();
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
        self.latest = None;
        self.pending = false;
        self.rebuild_displayed = false;
        self.changed_items.clear();
        self.changed_canvases.clear();
        self.capture_dirty.clear();
        self.capture_all = false;
        self.captured_animated.clear();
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
            // What a shell checks its grants against, from one displayed picture.
            Some("evidence") => json!({
                "picture": self.picture(),
                "priorPoses": self.poses(&v["prior"]),
                "nextRoots": self.roots(&v["next"]),
                "recentRoots": self.roots(&v["recent"]),
                "recentPoses": self.poses(&v["recent"]),
            }),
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

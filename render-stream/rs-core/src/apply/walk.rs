//! Canvas traversal and ordered child collection.
use super::*;

impl Applier {
    // ------------------------------------------------------------------------------- the walk

    pub(super) fn walk_canvas(&self, canvas: &Canvas, layer: i64, sublayer: i64, xform: Xform) -> WalkCanvas {
        WalkCanvas {
            id: canvas.id,
            layer,
            sublayer,
            xform,
            modulate: if canvas.root && self.sabotage.ignore_canvas_modulate {
                WHITE
            } else {
                canvas.modulate
            },
        }
    }

    pub(super) fn walk(&mut self, state: &ResolvedState) {
        self.stats.structural = true;
        self.parking = !self.move_walks && self.back_buffer_items.is_empty();
        self.attach.clear();
        if !self.static_cache.is_empty() {
            for bake in self.static_render.bakes.values_mut() {
                bake.attached = false;
            }
        }
        self.static_render.order_offset = 0;
        self.walk_keys.clear();
        self.walk_serial += 1;
        self.groups.clear();
        let vp = self.viewport;
        let held = self.frozen_walk(state);
        // The canvases this viewport draws, with their (layer, sublayer) and transform: the root's
        // attached canvases, or (render-stream/16) a surface's `canvases` rows.
        let mut canvases: Vec<(&Canvas, i64, i64, Xform)> = match &self.surface {
            None => state
                .canvases
                .values()
                .filter(|c| c.attached)
                .map(|c| (c, c.layer, c.sublayer, geom::mul(&vp.global_xform, &c.xform)))
                .collect(),
            Some(sv) => sv
                .rows
                .iter()
                .filter_map(|r| {
                    let c = state.canvases.get(&r.canvas)?;
                    Some((c, r.layer, r.sublayer, geom::mul(&vp.global_xform, &r.xform)))
                })
                .collect(),
        };
        if self.sabotage.ignore_canvas_stacking {
            canvases.sort_by_key(|c| c.0.id);
        } else {
            canvases.sort_by_key(|c| (c.1, c.2, c.0.id));
        }
        if canvases
            .windows(2)
            .any(|w| (w[0].1, w[0].2) == (w[1].1, w[1].2))
        {
            self.note(ApplyShortcut::TieAppendOrder.as_str(), 1);
        }
        // G7o3: every item's children in draw order, looked up once, on one stack (a call's
        // children sit above its caller's).
        let mut stack: Vec<(Id, &Item)> = Vec::new();
        for (canvas, layer, sublayer, canvas_xf) in canvases {
            let start = self.attach.len();
            let cv = self.walk_canvas(canvas, layer, sublayer, canvas_xf);
            let (from, to) = self.children_into(
                state,
                &held,
                crate::state::Parent {
                    kind: crate::state::ParentKind::Canvas,
                    id: canvas.id,
                },
                &canvas.items,
                &mut stack,
            );
            // TAG2: the table is looked at once per walk, never per item: an empty table walks
            // the instance without it.
            let ov = !self.overrides.is_empty();
            for k in from..to {
                let (child, it) = stack[k];
                self.cull(
                    state, &held, child, it, &canvas_xf, None, WHITE, 0, None, &cv, &mut stack, ov,
                    false, false,
                );
            }
            stack.truncate(from);
            // Unraised items precede raised ones. Within each band sort by z, then attach order.
            if !self.sabotage.ignore_z && self.attach[start..].windows(2).any(|w| w[0].z > w[1].z) {
                // The stable sort without its scratch allocation: (z, attach order) is unique.
                self.attach[start..].sort_unstable_by_key(|a| (a.z, a.order));
            }
        }
        self.record_attach_positions();
        // Free synthesized rectangles no longer needed by a group or shader fallback.
        if !self.group_quads.is_empty() {
            let groups = &self.groups;
            let before = self.group_quads.len();
            let fallbacks = &self.opaque_shader_rects;
            self.group_quads.retain(|id, _| {
                fallbacks.contains_key(id) || groups.get(id).is_some_and(|g| g.synth)
            });
            self.vertex_holes += 4 * (before - self.group_quads.len()) as u32;
        }
        // Release unused bindings by slot: this orders dirty ranges, change reports and the
        // free-slot stack independently of the binding map's per-process hash seed.
        let mut gone: Vec<(u32, BindingKey)> = self
            .binding_slots
            .iter()
            .filter(|(k, _)| !self.walk_keys.contains(k))
            .map(|(&key, &slot)| (slot, key))
            .collect();
        gone.sort_unstable_by_key(|(slot, _)| *slot);
        for (_, key) in gone {
            if let Some(slot) = self.binding_slots.remove(&key) {
                self.binding_keys[slot as usize] = None;
                self.list.set_binding(slot, Binding::default());
                self.free_slots.push(slot);
                // A released slot is logged too (program 0): its values no longer draw.
                self.bindings_changed.push(slot);
            }
        }
    }

    /// Pushes `children` that the state holds, in draw order, onto `stack` with their items and
    /// returns their range: as listed when their `draw_index`es already increase strictly (the
    /// common case), else stably sorted by `draw_index` (ties keep list order, typed).
    pub(super) fn children_into<'s>(
        &mut self,
        state: &'s ResolvedState,
        held: &'s overrides::FrozenWalk,
        parent: crate::state::Parent,
        children: &[Id],
        stack: &mut Vec<(Id, &'s Item)>,
    ) -> (usize, usize) {
        let from = stack.len();
        let mut last = i64::MIN;
        let mut in_order = true;
        let extra = held.children(parent);
        for c in children
            .iter()
            .chain(extra.iter().filter(|c| !children.contains(c)))
        {
            match state.items.get(c).or_else(|| held.items.get(c)) {
                Some(it) => {
                    if it.draw_index > last {
                        last = it.draw_index;
                    } else {
                        in_order = false;
                    }
                    stack.push((*c, it));
                }
                None => in_order = false,
            }
        }
        if !in_order {
            let order = &mut stack[from..];
            order.sort_by_key(|(_, it)| it.draw_index);
            if order
                .windows(2)
                .any(|w| w[0].1.draw_index == w[1].1.draw_index)
            {
                self.note(ApplyShortcut::TieAppendOrder.as_str(), 1);
            }
        }
        (from, stack.len())
    }
}

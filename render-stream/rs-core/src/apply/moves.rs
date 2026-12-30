//! Dirty-range coalescing and rows-only subtree moves.
use super::*;

impl Applier {
    /// G7o2: the dirty ranges sorted and merged across small gaps, so an executor uploads a few
    /// spans instead of one call per item (re-sending unchanged elements in a gap is harmless).
    pub(super) fn coalesce_dirty(&mut self) {
        fn merge(r: &mut gsw_canvas_draw_list::Ranges, gap: u32) {
            if r.as_slice().len() < 2 {
                return;
            }
            let mut v = r.as_slice().to_vec();
            v.sort_unstable();
            r.clear();
            let mut cur = v[0];
            for &(a, b) in &v[1..] {
                if a <= cur.1.saturating_add(gap) {
                    cur.1 = cur.1.max(b);
                } else {
                    r.add(cur.0, cur.1);
                    cur = (a, b);
                }
            }
            r.add(cur.0, cur.1);
        }
        merge(&mut self.list.dirty.items, DIRTY_GAP_ROWS);
        merge(&mut self.list.dirty.vertices, DIRTY_GAP_VERTICES);
        merge(&mut self.list.dirty.indices, DIRTY_GAP_INDICES);
    }

    // ------------------------------------------------------------------------------- rows-only

    /// Recompute the rows of `id`'s subtree after a transform or modulate change. Returns false
    /// when the change needs the walk (a clipping item in the subtree, or the alpha cut flips,
    /// including for `id` itself when the last walk left it out).
    pub(super) fn move_subtree(&mut self, state: &ResolvedState, id: Id) -> bool {
        let Some(it) = state.items.get(&id) else {
            return true;
        };
        if !self.items.contains_key(&id) {
            return true;
        }
        // An item the last walk did not reach is still checked against its walked parent's pose:
        // a modulate-only change can raise it back over the alpha cut, and only the walk can add
        // it (`move_rec` asks for it then). Under an unwalked parent it stays undrawn.
        let (parent_xf, parent_mod) = match it.parent {
            Some(p) if p.kind == crate::state::ParentKind::Item => match self.items.get(&p.id) {
                Some(pr) if pr.walked == self.walk_serial => (pr.final_xform, pr.child_modulate),
                _ => return true,
            },
            Some(p) => match self.canvas_xform(state, p.id) {
                Some(xf) => (xf, WHITE),
                None => return true,
            },
            None => return true,
        };
        // TAG2: one table check per moved root. `override-fast-path-miss` forgets the table on a
        // transaction's rows-only path (the redraw path still composes it).
        let ov = !self.overrides.is_empty() && !(self.ov_sabotage.fast_path_miss && self.in_apply);
        match (ov, !self.static_render.bakes.is_empty()) {
            (false, false) => self.move_rec::<false, false>(state, id, &parent_xf, parent_mod),
            (true, false) => self.move_rec::<true, false>(state, id, &parent_xf, parent_mod),
            (false, true) => self.move_rec::<false, true>(state, id, &parent_xf, parent_mod),
            (true, true) => self.move_rec::<true, true>(state, id, &parent_xf, parent_mod),
        }
    }

    fn move_rec<const OV: bool, const STATIC: bool>(
        &mut self,
        state: &ResolvedState,
        id: Id,
        parent_xf: &Xform,
        parent_mod: [f32; 4],
    ) -> bool {
        // The ancestor-chain check already validated this bake before row updates. Its
        // synthetic entry stays attached; held member records must not be visited or moved.
        if STATIC && self.static_render.bakes.contains_key(&id) {
            return true;
        }
        let Some(it) = state.items.get(&id) else {
            return true;
        };
        if !it.visible || it.visibility_layer & self.viewport.cull_mask == 0 {
            return true;
        }
        let ov = if OV { self.overrides.get(&id).copied() } else { None };
        if ov.is_some_and(|o| !o.visible) {
            return true;
        }
        if it.clip && !self.sabotage.ignore_clip {
            return false;
        }
        #[allow(unused_mut)]
        let mut modulate = mul4(self.display_local(id, it).modulate, parent_mod);
        if let Some(o) = ov {
            modulate = mul4(modulate, o.modulate);
        }
        let was_visited = self
            .items
            .get(&id)
            .is_some_and(|r| r.walked == self.walk_serial);
        if (modulate[3] < 0.007) == was_visited {
            // Crossing the alpha cut changes what draws.
            return false;
        }
        if !was_visited {
            return true;
        }
        let mut final_xf = geom::mul(parent_xf, &self.display_local(id, it).xform);
        let mut own_xf: Option<Xform> = None;
        if let Some(o) = ov {
            if self.ov_sabotage.no_inherit {
                own_xf = Some(geom::mul(&o.xform, &final_xf));
            } else {
                final_xf = geom::mul(&o.xform, &final_xf);
            }
        }
        // UIT: the item's own draw transform under `use_identity_transform` is its canvas's, which
        // a parent's move does not change.
        let identity = it.use_identity_transform && !self.sabotage.ignore_identity_transform;
        let draw_xf = match self.items.get(&id) {
            Some(rec) if identity => self
                .canvas_xform(state, rec.canvas)
                .unwrap_or(self.viewport.global_xform),
            _ => own_xf.unwrap_or(final_xf),
        };
        if let Some(rec) = self.items.get(&id) {
            let rect = if let Some(rect) = self.opaque_shader_rects.get(&id) {
                *rect
            } else if it.custom_rect {
                it.custom_rect_rect
            } else {
                rec.lowered.rect
            };
            let vp = [
                0.0,
                0.0,
                self.viewport.width as f32,
                self.viewport.height as f32,
            ];
            let on = geom::intersects_inclusive(&vp, &geom::xform_rect(&draw_xf, &rect));
            if on != rec.on_screen {
                // Moving on or off screen changes what is attached: the walk decides, unless it
                // parked (PH2): then the item's entry is flipped in place and re-assembled.
                if !self.parking {
                    return false;
                }
                let serial = self.walk_serial;
                let at = rec.attach_at;
                if let Some(rec) = self.items.get_mut(&id) {
                    rec.on_screen = on;
                }
                if at.0 == serial && !self.park_stale {
                    if let Some(a) = self.attach.get_mut(at.1 as usize) {
                        if a.item == id && a.would_emit {
                            a.parked = !on;
                            a.emit = on;
                            self.move_attach = true;
                        }
                    }
                }
            }
        }
        let ignore_canvas_modulate = self.sabotage.ignore_canvas_modulate;
        if let Some(rec) = self.items.get_mut(&id) {
            rec.final_xform = final_xf;
            rec.draw_xform = draw_xf;
            rec.child_modulate = modulate;
            rec.canvas_modulate = if rec.unshaded || rec.program_bound {
                WHITE
            } else {
                canvas_modulate(state, rec.canvas, ignore_canvas_modulate)
            };
        }
        if !self.list.item_lighting.is_empty() {
            self.light_index.moved.insert(id);
        }
        self.write_row(state, id);
        for &c in &it.children {
            if !self.move_rec::<OV, STATIC>(state, c, &final_xf, modulate) {
                return false;
            }
        }
        true
    }

    /// PH2: where each entry landed, for a later move's parking flip. Any edit of `attach` after
    /// a walk (the static bake's prefix splice) must call this again, or the flip reads a stale
    /// index and silently skips an item moving on screen.
    pub(super) fn record_attach_positions(&mut self) {
        if !self.parking {
            return;
        }
        let serial = self.walk_serial;
        for (k, a) in self.attach.iter().enumerate() {
            if let Some(rec) = self.items.get_mut(&a.item) {
                rec.attach_at = (serial, k as u32);
            }
        }
    }
}

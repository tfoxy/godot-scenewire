//! Item pose, material, clip and visibility during traversal.
use super::*;

impl Applier {
    /// One pose fold for both recursive cull and the cached root's ancestor-chain check.
    pub(super) fn cull_pose(
        &self,
        id: Id,
        it: &Item,
        parent_xf: &Xform,
        parent_modulate: [f32; 4],
        cv: &WalkCanvas,
        ov: bool,
    ) -> Option<CullPose> {
        if !it.visible || it.visibility_layer & self.viewport.cull_mask == 0 {
            return None;
        }
        #[allow(unused_mut)]
        let mut modulate = mul4(self.display_local(id, it).modulate, parent_modulate);
        #[allow(unused_mut)]
        let mut final_xf = geom::mul(parent_xf, &self.display_local(id, it).xform);
        let mut own_xf: Option<Xform> = None;
        let mut raise = false;
        // TAG2 (§3.2): `final_xf' = O · (parent_xf · it.xform)`; children, cull and clips follow.
        if ov {
            if let Some(o) = self.overrides.get(&id) {
                if !o.visible {
                    return None;
                }
                raise = o.raise;
                modulate = mul4(modulate, o.modulate);
                if self.ov_sabotage.no_inherit {
                    own_xf = Some(geom::mul(&o.xform, &final_xf));
                } else {
                    final_xf = geom::mul(&o.xform, &final_xf);
                }
            }
        }
        if modulate[3] < 0.007 {
            return None;
        }
        // UIT (renderer_canvas_cull.cpp:330-333, :257, :373-377): the children always get the
        // composed transform; the item itself draws (and clips and culls) with the canvas's alone.
        let draw_xf = if it.use_identity_transform && !self.sabotage.ignore_identity_transform {
            cv.xform
        } else {
            own_xf.unwrap_or(final_xf)
        };
        Some(CullPose {
            final_xf,
            draw_xf,
            modulate,
            raise,
        })
    }

    #[allow(clippy::too_many_arguments)]
    pub(super) fn cull_clip(
        &self,
        id: Id,
        it: &Item,
        clip: Option<Rect>,
        draw_xf: Xform,
        content_rect: Rect,
        clip_eff: bool,
        ov: bool,
    ) -> Option<Option<Rect>> {
        let mut own_clip = clip;
        let clips = if self.sabotage.ignore_clip {
            false
        } else if self.sabotage.clip_before_clear {
            clip_eff
        } else {
            it.clip
        };
        if clips {
            let rect = if it.custom_rect {
                it.custom_rect_rect
            } else {
                content_rect
            };
            let global = geom::xform_rect(&draw_xf, &rect);
            let global = if ov {
                self.overrides.get(&id).map_or(global, |o| o.outset_clip(global))
            } else {
                global
            };
            let vp = [
                0.0,
                0.0,
                self.viewport.width as f32,
                self.viewport.height as f32,
            ];
            let fc = geom::intersect(&clip.unwrap_or(vp), &global);
            if fc[2] < 0.5 || fc[3] < 0.5 {
                return None;
            }
            own_clip = Some([
                geom::round_half_away(fc[0]),
                geom::round_half_away(fc[1]),
                geom::round_half_away(fc[2]),
                geom::round_half_away(fc[3]),
            ]);
        }
        Some(own_clip)
    }

    /// The item whose material `it` draws with, as the walk's [`Self::cull_material_owner`] has it:
    /// a canvas child that uses its parent's material keeps its own.
    pub(super) fn material_owner<'a>(state: &'a ResolvedState, mut it: &'a Item) -> &'a Item {
        while it.use_parent_material {
            let parent = it
                .parent
                .filter(|p| p.kind == crate::state::ParentKind::Item)
                .and_then(|p| state.items.get(&p.id));
            let Some(parent) = parent else { break };
            it = parent;
        }
        it
    }

    pub(super) fn cull_material_owner(
        id: Id,
        it: &Item,
        inherited: Option<(Id, Option<Id>)>,
    ) -> (Id, Option<Id>) {
        match inherited {
            Some(owner) if it.use_parent_material => owner,
            _ => (id, it.material),
        }
    }

    pub(super) fn cull_group(&self, id: Id, it: &Item, held: bool) -> (Option<CanvasGroup>, bool, bool) {
        let group = if self.sabotage.drop_canvas_group {
            None
        } else {
            it.canvas_group
        };
        let has_commands = if held {
            self.items.get(&id).is_some_and(|r| r.has_commands)
        } else {
            !it.commands.list.is_empty()
        };
        let use_group = group.is_some_and(|g| g.fit_empty || has_commands);
        (group, has_commands, use_group)
    }

    #[allow(clippy::too_many_arguments)]
    pub(super) fn static_environment(
        &self,
        state: &ResolvedState,
        it: &Item,
        parent_xf: &Xform,
        clip: Option<Rect>,
        parent_modulate: [f32; 4],
        z: i64,
        material_owner: Option<(Id, Option<Id>)>,
        cv: &WalkCanvas,
        ov: bool,
        enclosing_group: bool,
        raised: bool,
    ) -> static_cache::InheritedEnvironment {
        static_cache::InheritedEnvironment {
            parent_xform: parent_xf.map(f32::to_bits),
            parent_modulate: parent_modulate.map(f32::to_bits),
            parent_z: z,
            raised,
            z_relative: it.z_relative,
            material_owner,
            clip: clip.map(|r| r.map(f32::to_bits)),
            filter: self.default_filter(state),
            repeat: self.default_repeat(state),
            visibility_layer: it.visibility_layer,
            cull_mask: self.viewport.cull_mask,
            canvas: cv.id,
            layer: cv.layer,
            sublayer: cv.sublayer,
            canvas_xform: cv.xform.map(f32::to_bits),
            canvas_modulate: cv.modulate.map(f32::to_bits),
            overrides: ov,
            enclosing_group,
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(super) fn cull<'s>(
        &mut self,
        state: &'s ResolvedState,
        held: &'s overrides::FrozenWalk,
        id: Id,
        it: &Item,
        parent_xf: &Xform,
        clip: Option<Rect>,
        parent_modulate: [f32; 4],
        z: i64,
        material_owner: Option<(Id, Option<Id>)>,
        cv: &WalkCanvas,
        stack: &mut Vec<(Id, &'s Item)>,
        ov: bool,
        enclosing_group: bool,
        raised: bool,
    ) {
        let Some(CullPose {
            final_xf,
            draw_xf,
            modulate,
            raise,
        }) = self.cull_pose(id, it, parent_xf, parent_modulate, cv, ov)
        else {
            return;
        };
        let raised = raised || raise;
        // A hidden root reserves neither a quad nor attach order; retain its bake for show.
        let static_active = !self.static_cache.is_empty();
        if static_active && self.static_cache.stats(id).is_some() {
            let environment = self.static_environment(
                state,
                it,
                parent_xf,
                clip,
                parent_modulate,
                z,
                material_owner,
                cv,
                ov,
                enclosing_group,
                raised,
            );
            if self.attach_static(id, environment) {
                return;
            }
        }
        // G7o3: what the walk reads of the item's record, in one lookup (the walk changes no
        // lowering).
        let (content_rect, draws_something, clip_eff) = match self.items.get(&id) {
            Some(r) => (r.lowered.rect, !r.lowered.draws.is_empty(), r.clip_eff),
            None => ([0.0; 4], false, false),
        };
        let fallback_rect = self.opaque_shader_rects.get(&id).copied();
        let Some(own_clip) = self.cull_clip(
            id, it, clip, draw_xf, fallback_rect.unwrap_or(content_rect), clip_eff, ov,
        ) else {
            return;
        };
        let z = if ov { self.movement_order.get(&id).copied() } else { None }
            .unwrap_or_else(|| absolute_z(z, it));
        let attach_z = (raised, z as i32);
        // The material owner and its material (the owner is this item or a walked ancestor).
        let owner = Self::cull_material_owner(id, it, material_owner);
        let eff = if fallback_rect.is_some() {
            MaterialEff {
                blend: Blend::Disabled,
                unshaded: true,
                ..NO_MATERIAL
            }
        } else {
            self.material_of(state, owner.1)
        };
        let MaterialEff {
            blend,
            unshaded,
            light_only,
            skip,
            ..
        } = eff;
        let skip = skip || (fallback_rect.is_none() && self.withheld_fills.contains(id));
        let canvas = cv.id;
        // CG3 (renderer_canvas_cull.cpp:458-478): an item with a canvas group and commands (or
        // `fit_empty`) culls every child, behind or not, before it attaches, and its range is
        // what they attached at its z and in its draw-order band since it began.
        let (group, has_commands, use_group) =
            self.cull_group(id, it, held.items.contains_key(&id));
        let child_enclosing_group =
            static_active && (enclosing_group || use_group || it.copy_to_backbuffer.is_some());
        let group_from = self.attach.len();
        let (from, to) = self.children_into(
            state,
            held,
            crate::state::Parent {
                kind: crate::state::ParentKind::Item,
                id,
            },
            &it.children,
            stack,
        );
        for k in from..to {
            let (c, ci) = stack[k];
            if ci.behind || use_group {
                self.cull(
                    state,
                    held,
                    c,
                    ci,
                    &final_xf,
                    own_clip,
                    modulate,
                    z,
                    Some(owner),
                    cv,
                    stack,
                    ov,
                    child_enclosing_group,
                    raised,
                );
            }
        }
        // CG3: the item's global rect (`_cull_canvas_item`'s `global_rect`), and for a group owner
        // with a range Godot's adjustments in `_attach_canvas_item_for_draw` (:185-240): the range's
        // rects merged, a `fit_empty` owner without commands drawing that union grown by
        // `fit_margin` (a rect synthesized in its local space), and the owner's rect grown by
        // `clear_margin`.
        let own_rect = if it.custom_rect {
            it.custom_rect_rect
        } else {
            content_rect
        };
        let mut global_rect = geom::xform_rect(&draw_xf, &fallback_rect.unwrap_or(own_rect));
        let mut synth_rect = fallback_rect;
        let mut ranged = false;
        if let (true, Some(g)) = (use_group, group) {
            let mut first: Option<usize> = None;
            let mut accum: Rect = [0.0; 4];
            for k in group_from..self.attach.len() {
                let a = &self.attach[k];
                if a.z != attach_z {
                    continue;
                }
                accum = match first {
                    None => a.global_rect,
                    Some(_) => geom::merge(&accum, &a.global_rect),
                };
                first.get_or_insert(k);
            }
            if let Some(k) = first {
                ranged = true;
                if g.fit_empty && !has_commands && fallback_rect.is_none() {
                    if accum == [0.0; 4] {
                        accum = [0.0, 0.0, 1.0, 1.0];
                    }
                    let fitted = grow(accum, g.fit_margin);
                    synth_rect = Some(geom::xform_rect(&geom::affine_inverse(&final_xf), &fitted));
                    global_rect = grow(fitted, g.clear_margin);
                } else {
                    global_rect = grow(geom::merge(&global_rect, &accum), g.clear_margin);
                }
                self.attach[k].group_start = Some(id);
                self.groups.insert(
                    id,
                    GroupInfo {
                        group: g,
                        global_rect,
                        synth: synth_rect.is_some(),
                    },
                );
            }
        }
        // CG3: an owner drawn through Godot's default group shader is `unshaded` (its row carries
        // no canvas modulate); a clip-and-draw owner's plain pass in the back buffer is shaded.
        let group_unshaded = ranged
            && owner.1.is_none()
            && group.is_some_and(|g| g.mode != CanvasGroupMode::ClipAndDraw);
        // An item-space program takes the canvas modulate after its code (the binding's
        // `post_modulate`), so its row carries none.
        let program = match eff.program {
            Some((material, hash)) if (draws_something || synth_rect.is_some()) && (!light_only || self.lighting_enabled) => {
                let instanced = matches!(
                    self.programs.get(&hash),
                    Some(ProgramEntry::Ready(info)) if info.has_instance_uniforms()
                );
                1 + self.binding_slot(BindingKey {
                    material,
                    canvas,
                    item: instanced.then_some(id),
                    hash,
                    map: None,
                })
            }
            _ => 0,
        };
        // A missing payload or linking material can omit the entire replacement.
        // Reserve its position for the prefix check without emitting a placeholder.
        let reserve_order = static_active
            && (!draws_something || skip)
            && has_commands
            && self
                .static_render
                .previous
                .keys()
                .any(|&root| self.static_under(state, id, root));
        if let Some(rec) = self.items.get_mut(&id) {
            rec.walked = self.walk_serial;
            rec.scissor = own_clip;
            rec.final_xform = final_xf;
            rec.draw_xform = draw_xf;
            rec.child_modulate = modulate;
            rec.canvas = canvas;
            rec.unshaded = unshaded || (self.lighting_enabled && group_unshaded);
            rec.light_only = light_only;
            rec.program_bound = eff.program.is_some();
            rec.screen = eff.screen;
            rec.canvas_modulate = if unshaded || rec.program_bound || group_unshaded {
                WHITE
            } else {
                cv.modulate
            };
            // _attach_canvas_item_for_draw: an item is drawn only when its global rect (the custom
            // rect, else its content's; CG3: a group owner's adjusted one) touches the viewport
            // rect, borders included (renderer_canvas_cull.cpp:247; gate 3's `cull` region).
            let vp = [
                0.0,
                0.0,
                self.viewport.width as f32,
                self.viewport.height as f32,
            ];
            rec.on_screen = geom::intersects_inclusive(&vp, &global_rect);
            // The item's row (write_row's), now that its walk results are set.
            let row = Row {
                xform: rec.draw_xform,
                modulate: if fallback_rect.is_some() {
                    WHITE
                } else {
                    mul4(
                        mul4(
                            rec.child_modulate,
                            self.tweens
                                .display
                                .get(&id)
                                .filter(|_| {
                                    !(self.ov_sabotage.frozen_still_applies
                                        && self.frozen.contains_key(&id))
                                })
                                .map_or(it.self_modulate, |d| d.self_modulate),
                        ),
                        rec.canvas_modulate,
                    )
                },
                flags: row_flags(&rec.lowered),
                reserved: 0,
            };
            rec.store_row(&mut self.list, row, &mut self.stats);
            let row_index = rec.row;
            let would_emit =
                (!rec.lowered.draws.is_empty() || synth_rect.is_some()) && (!light_only || self.lighting_enabled) && !skip;
            let emit = would_emit && rec.on_screen;
            // CG3: a `copy_to_backbuffer` item is attached for its copy whatever it draws
            // (renderer_canvas_cull.cpp:247), and a group owner whenever its range is on screen
            // (its group must close).
            let copy = it.copy_to_backbuffer.map(|r| {
                if self.sabotage.full_backbuffer_copy {
                    [0.0; 4]
                } else {
                    r
                }
            });
            // PH2: parked (see `Attach::parked`); with parking on there is no group or copy.
            let parked = (self.parking && would_emit && !rec.on_screen)
                || (reserve_order && !emit && copy.is_none() && !ranged);
            if emit || parked || copy.is_some() || (ranged && rec.on_screen) {
                let scissor =
                    own_clip.map(|r| [r[0] as i32, r[1] as i32, r[2] as i32, r[3] as i32]);
                let order = self.attach.len() as u32 + self.static_render.order_offset;
                if let Some(local) = synth_rect {
                    self.write_group_quad(id, row_index, local);
                }
                self.attach.push(Attach {
                    order,
                    global_rect,
                    group_start: None,
                    canvas_group: group,
                    copy,
                    has_material: owner.1.is_some(),
                    emit,
                    synth: synth_rect.is_some(),
                    would_emit,
                    parked,
                    item: id,
                    z: attach_z,
                    scissor,
                    blend,
                    program,
                    filter: if it.texture_filter == Filter::Default {
                        self.default_filter(state)
                    } else {
                        it.texture_filter
                    },
                    repeat: if it.texture_repeat == Repeat::Default {
                        self.default_repeat(state)
                    } else {
                        it.texture_repeat
                    },
                });
            }
        }
        for k in from..to {
            let (c, ci) = stack[k];
            if !ci.behind && !use_group {
                self.cull(
                    state,
                    held,
                    c,
                    ci,
                    &final_xf,
                    own_clip,
                    modulate,
                    z,
                    Some(owner),
                    cv,
                    stack,
                    ov,
                    child_enclosing_group,
                    raised,
                );
            }
        }
        stack.truncate(from);
    }
}

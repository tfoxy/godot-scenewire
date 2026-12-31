//! Materials, instance and row writes, and draw-list assembly.
use super::*;

impl Applier {
    /// The effective material's blend, and whether it is unshaded or light-only (
    /// no lights reach the wire, so `normal` draws unlit and `light_only` draws nothing).
    pub(super) fn material_of(&mut self, state: &ResolvedState, material: Option<Id>) -> MaterialEff {
        let mut eff = self.material_unswapped(state, material);
        if self.sabotage.blend_swap {
            eff.blend = match eff.blend {
                Blend::Add => Blend::Sub,
                Blend::Sub => Blend::Add,
                other => other,
            };
        }
        eff
    }

    /// `material`: the material owner's material.
    fn material_unswapped(&mut self, state: &ResolvedState, material: Option<Id>) -> MaterialEff {
        let (eff, note) = resolve_material(
            state, material, &self.sabotage, &self.programs, &self.deferred, &self.linking,
        );
        if let Some(note) = note {
            self.note(note.as_str(), 1);
        }
        eff
    }

    /// PM3: fill every instanced draw's range from its multimesh's newest buffer, where the
    /// buffer moved since the range was last written (every range after an assembly), and mark
    /// the instances that changed. Per instance: the transform rows (preceded by the item's draw
    /// transform when one is set), the colour (white without colours) and the custom data (zero
    /// without), the last two through GLES3's half floats when [`Applier::half_instances`].
    pub(super) fn write_instances(&mut self, state: &ResolvedState, payloads: &PayloadStore) {
        let half = self.half_instances;
        for slot in &mut self.mm_slots {
            // PM6b: an emitter's simulated buffer is the 2D layout with colours and custom data.
            let (floats, serial, stride, colors, custom) = if slot.particles {
                let Some(buf) = payloads.particles.get(slot.multimesh) else {
                    continue;
                };
                if buf.gpu {
                    let range = gsw_canvas_draw_list::ParticleRange {
                        emitter: slot.multimesh,
                        count: slot.count,
                        serial: buf.serial,
                        transform: slot.draw_xform,
                        half,
                    };
                    // Surface reuse follows instance damage even for ranges excluded from uploads.
                    if self.list.particle_ranges.insert(slot.first, range) != Some(range) {
                        self.list
                            .dirty
                            .instances
                            .add(slot.first, slot.first + slot.count);
                    }
                    continue;
                }
                let n = particles::PT_INSTANCE_FLOATS;
                (&buf.floats[..], buf.serial, n, true, true)
            } else {
                let (Some(buf), Some(m)) = (
                    payloads.multimeshes.get(slot.multimesh),
                    state.multimeshes.get(&slot.multimesh),
                ) else {
                    continue;
                };
                (&buf.floats[..], buf.serial, m.stride() as usize, m.colors, m.custom)
            };
            if serial == slot.written {
                continue;
            }
            let (first, count) = (slot.first as usize, slot.count as usize);
            if floats.len() < count * stride || self.list.instances.len() < first + count {
                continue;
            }
            slot.written = serial;
            let round = |c: [f32; 4]| if half { geom::godot_half4(c) } else { c };
            let mut changed: Option<(u32, u32)> = None;
            for i in 0..count {
                let d = &floats[i * stride..(i + 1) * stride];
                let xform = match &slot.draw_xform {
                    None => [d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]],
                    Some(t) => {
                        // draw × instance, as columns: x = (d0, d4), y = (d1, d5), o = (d3, d7).
                        let x = [t[0] * d[0] + t[2] * d[4], t[1] * d[0] + t[3] * d[4]];
                        let y = [t[0] * d[1] + t[2] * d[5], t[1] * d[1] + t[3] * d[5]];
                        let o = [
                            t[0] * d[3] + t[2] * d[7] + t[4],
                            t[1] * d[3] + t[3] * d[7] + t[5],
                        ];
                        [x[0], y[0], 0.0, o[0], x[1], y[1], 0.0, o[1]]
                    }
                };
                let mut at = 8;
                let color = if colors {
                    at += 4;
                    round([d[8], d[9], d[10], d[11]])
                } else {
                    [1.0; 4]
                };
                let custom = if custom {
                    round([d[at], d[at + 1], d[at + 2], d[at + 3]])
                } else {
                    [0.0; 4]
                };
                let inst = Instance {
                    xform,
                    color,
                    custom,
                };
                let k = first + i;
                if self.list.instances[k] != inst {
                    self.list.instances[k] = inst;
                    changed = Some(match changed {
                        Some((a, _)) => (a, k as u32 + 1),
                        None => (k as u32, k as u32 + 1),
                    });
                }
            }
            self.instances_written += count as u64;
            if let Some((a, b)) = changed {
                self.list.dirty.instances.add(a, b);
            }
        }
    }

    /// CG3: the four vertices of `id`'s synthesized group rect (`local`, in its item space): a
    /// white `TYPE_RECT` as the lowering writes one (`lower::Builder::quad`, src `(0, 0, 1, 1)`),
    /// allocated at the slab's end on first use and marked dirty only when they change.
    pub(super) fn write_group_quad(&mut self, id: Id, row: u32, local: Rect) {
        let start = match self.group_quads.get(&id) {
            Some(&v) => v,
            None => {
                let v = self.list.vertices.len() as u32;
                self.list
                    .vertices
                    .extend_from_slice(&[Vertex::default(); 4]);
                self.group_quads.insert(id, v);
                v
            }
        };
        let base = [[0.0f32, 0.0], [0.0, 1.0], [1.0, 1.0], [1.0, 0.0]];
        let [x, y, w, h] = local;
        let mut quad = [Vertex::default(); 4];
        for (v, b) in quad.iter_mut().zip(base) {
            *v = Vertex {
                pos: [x + w.abs() * b[0], y + h.abs() * b[1]],
                uv: b,
                color: WHITE,
                item: row,
            };
        }
        let at = start as usize;
        if self.list.vertices[at..at + 4] != quad {
            self.list.vertices[at..at + 4].copy_from_slice(&quad);
            self.list.dirty.vertices.add(start, start + 4);
        }
    }

    pub(super) fn write_row(&mut self, state: &ResolvedState, id: Id) {
        let Some(rec) = self.items.get(&id) else {
            return;
        };
        if rec.walked != self.walk_serial {
            return;
        }
        let Some(it) = state.items.get(&id) else {
            return;
        };
        let modulate = if self.opaque_shader_rects.contains_key(&id) {
            WHITE
        } else {
            mul4(
                mul4(rec.child_modulate,
                    self.tweens
                        .display
                        .get(&id)
                        .filter(|_| {
                            !(self.ov_sabotage.frozen_still_applies && self.frozen.contains_key(&id))
                        })
                        .map_or(it.self_modulate, |d| d.self_modulate),
                ),
                rec.canvas_modulate,
            )
        };
        let row = Row {
            xform: rec.draw_xform,
            modulate,
            flags: row_flags(&rec.lowered),
            reserved: 0,
        };
        rec.store_row(&mut self.list, row, &mut self.stats);
    }

    // ------------------------------------------------------------------------------- assembly

    pub(super) fn assemble(&mut self, state: &ResolvedState, payloads: &PayloadStore) {
        match self.loading_placeholder {
            LoadingPlaceholder::White => {
                self.sync_map_bindings::<0>(state, payloads);
                self.assemble_with::<0>(state, payloads);
            }
            LoadingPlaceholder::None => {
                self.sync_map_bindings::<1>(state, payloads);
                self.assemble_with::<1>(state, payloads);
            }
            LoadingPlaceholder::Preview => {
                self.sync_map_bindings::<2>(state, payloads);
                self.assemble_with::<2>(state, payloads);
            }
        }
    }

    // White has the standard assembly loop, without a pending-slot lookup per draw.
    fn assemble_with<const MODE: u8>(&mut self, state: &ResolvedState, payloads: &PayloadStore) {
        if MODE != 0 {
            debug_assert!(
                self.binding_pending.len() == self.binding_keys.len()
                    && self.binding_keys.iter().enumerate().all(|(slot, key)| {
                        key.is_none_or(|key| {
                            self.binding_inputs
                                .get(slot)
                                .and_then(Option::as_ref)
                                .is_some_and(|(cached, _)| *cached == key)
                        })
                    }),
                "pending sampler bindings must be refreshed before assembly"
            );
        }
        if self.census_text {
            lower::classify_census_text(state, self.items.values_mut().map(|r| &mut r.lowered));
        }
        // The table the cover walk culled is rebuilt from the assembled one.
        self.cover_unswap();
        // G7o2: the previous index buffer and draw table, to mark only what changed.
        let old_indices = std::mem::take(&mut self.list.indices);
        let old_draws = std::mem::take(&mut self.list.draws);
        self.list.indices = std::mem::take(&mut self.spare_indices);
        self.list.draws = std::mem::take(&mut self.spare_draws);
        self.list.indices.clear();
        self.list.draws.clear();
        self.list.instanced.clear();
        for (&first, range) in &self.list.particle_ranges {
            self.list.dirty.instances.add(first, first + range.count);
        }
        self.list.particle_ranges.clear();
        self.mm_slots.clear();
        let mut instances = 0u32;
        let mut lowered_draws = 0u32;
        let mut skips = 0u32;
        let mut attached = 0u32;
        // G7o3: the last wire texture's table facts (consecutive draws mostly share one): its
        // canvas-texture diffuse, filter and repeat, and whether what it draws is resident.
        // render-stream/16: and the texture the draw binds (a proxy's target, one hop).
        type TexFacts = (Option<(Id, Filter, Repeat)>, bool, Id);
        let mut memo: Option<(Id, TexFacts)> = None;
        // P3-ST, CG3: GLES3's per-item back-buffer bookkeeping (`canvas_render_items`,
        // rasterizer_canvas_gles3.cpp:409-540), reset per canvas (one call each), first as a list
        // of emissions (which attach entry draws, how) with the back-buffer operations before
        // each, then as draws.
        let static_active = !self.static_cache.is_empty();
        // Only generic cache requests depend on which copy a draw reads.
        let track_sources = static_active
            && self
                .static_cache
                .roots()
                .any(|id| !self.static_render.backgrounds.contains(&id));
        if static_active {
            self.static_render.draw_owners.clear();
            self.static_render.uses.clear();
            self.static_render.cached_copies.clear();
            self.static_render.op_before.clear();
            self.static_render.op_owners.clear();
        }
        let (vw, vh) = (self.viewport.width, self.viewport.height);
        let whole = [0, 0, vw as i32, vh as i32];
        let mut emits = std::mem::take(&mut self.spare_emits);
        let mut ops = std::mem::take(&mut self.spare_ops);
        emits.clear();
        ops.clear();
        self.list.screen_ops.clear();
        // CG3: each group owner's attach entry (a clip-and-draw owner draws first in its group).
        let mut owner_at: IdMap<u32> = IdMap::default();
        if !self.groups.is_empty() {
            for (i, a) in self.attach.iter().enumerate() {
                if self.groups.contains_key(&a.item) {
                    owner_at.insert(a.item, i as u32);
                }
            }
        }
        {
            let mut cached_source = None;
            let mut group_source = None;
            let mut canvas: Option<Id> = None;
            let mut open: Option<Id> = None;
            let (mut backbuffer_copy, mut gen_mipmaps) = (false, false);
            let (mut cached, mut mips_cached) = (false, false);
            // `back_buffer_rect`: `None` is `Rect2()`, the whole target.
            let mut bb_rect: Option<[i32; 4]> = None;
            let op = |kind, region: [i32; 4], mipmaps, sample_mips| ScreenOp {
                before: 0,
                kind,
                region,
                mipmaps,
                sample_mips,
            };
            for (i, a) in self.attach.iter().enumerate() {
                if a.parked {
                    continue;
                }
                let Some(rec) = self.items.get(&a.item) else {
                    continue;
                };
                if canvas != Some(rec.canvas) {
                    canvas = Some(rec.canvas);
                    open = None;
                    (backbuffer_copy, gen_mipmaps, cached, mips_cached) =
                        (false, false, false, false);
                    bb_rect = None;
                    cached_source = None;
                    group_source = None;
                }
                let ops_from = ops.len() as u32;
                // A BackBufferCopy outside any group (its rect untransformed; `Rect2()` is whole).
                if let (Some(c), None) = (a.copy, open) {
                    backbuffer_copy = true;
                    bb_rect = Some(back_buffer_region(&c, vw, vh));
                }
                // A screen reader outside any group: a copy unless one was taken in this canvas.
                if let (true, Some(mips), None) = (a.program != BUILTIN_PROGRAM, rec.screen, open) {
                    if !cached || self.sabotage.screen_copy_per_reader {
                        backbuffer_copy = true;
                        bb_rect = None;
                        gen_mipmaps = mips;
                    } else if !mips_cached {
                        gen_mipmaps = mips;
                    }
                }
                // The first entry of a group's range opens it (an inner owner's is ignored while
                // one is open): a clip group copies its rect (a clip-and-draw owner then draws
                // plainly into it), a transparent one clears the back buffer.
                let mut pre_owner: Option<u32> = None;
                let mut opens_group = false;
                if let (Some(owner), None) = (a.group_start, open) {
                    if let Some(g) = self.groups.get(&owner) {
                        if g.group.mode == CanvasGroupMode::Transparent {
                            ops.push(op(ScreenOpKind::Clear, whole, false, mips_cached));
                        } else {
                            let region = back_buffer_region(&g.global_rect, vw, vh);
                            ops.push(op(ScreenOpKind::Copy, region, false, mips_cached));
                            if g.group.mode == CanvasGroupMode::ClipAndDraw {
                                pre_owner = owner_at.get(&owner).copied();
                            }
                        }
                        backbuffer_copy = false;
                        open = Some(owner);
                        opens_group = true;
                        group_source = Some(ops.len() - 1);
                    }
                }
                if let Some(at) = pre_owner {
                    emits.push(Emit {
                        at,
                        ops: (ops_from, ops.len() as u32),
                        flags: DRAW_TO_BACK_BUFFER,
                        group: 0,
                        pre: true,
                        opens_group: true,
                        closes_group: false,
                    });
                }
                let ops_mid = ops.len() as u32;
                // An item with group state reached with no group open draws nothing, unless it
                // is clip-and-draw (which then draws plainly).
                let skip = open.is_none()
                    && a.canvas_group
                        .is_some_and(|g| g.mode != CanvasGroupMode::ClipAndDraw);
                // The owner closes its group and draws through its group program.
                let mut group = 0u32;
                let closes_group = open == Some(a.item);
                if closes_group {
                    if let Some(g) = self.groups.get(&a.item) {
                        if g.group.blur_mipmaps {
                            let region = back_buffer_region(&g.global_rect, vw, vh);
                            ops.push(op(ScreenOpKind::Mipmaps, region, false, mips_cached));
                        }
                        group = match g.group.mode {
                            CanvasGroupMode::ClipAndDraw => DRAW_GROUP_CLIP,
                            _ if a.has_material => 0,
                            CanvasGroupMode::ClipOnly => DRAW_GROUP_CLIP,
                            CanvasGroupMode::Transparent => DRAW_GROUP_COMPOSITE,
                        };
                    }
                    open = None;
                }
                if backbuffer_copy {
                    let region = bb_rect.unwrap_or(whole);
                    ops.push(op(ScreenOpKind::Copy, region, gen_mipmaps, gen_mipmaps));
                    backbuffer_copy = false;
                    cached = true;
                    cached_source = Some(ops.len() - 1);
                    if track_sources {
                        // With a cached copy a reader keeps its own rectangle. Without
                        // one it gets a whole-target copy, even for a partial request.
                        let explicit_whole = a
                            .copy
                            .is_some_and(|c| back_buffer_region(&c, vw, vh) == whole);
                        self.static_render
                            .cached_copies
                            .push((ops.len() - 1, explicit_whole));
                    }
                    mips_cached = gen_mipmaps;
                    gen_mipmaps = false;
                }
                if track_sources && gen_mipmaps {
                    if let Some(source) = cached_source {
                        self.static_render.uses.push((a.item, source));
                    }
                }
                if gen_mipmaps {
                    let region = bb_rect.unwrap_or(whole);
                    ops.push(op(ScreenOpKind::Mipmaps, region, false, true));
                    gen_mipmaps = false;
                    mips_cached = true;
                }
                if track_sources && a.emit && !skip {
                    let source = if closes_group || open.is_some() {
                        group_source
                    } else if a.program != BUILTIN_PROGRAM && rec.screen.is_some() {
                        cached_source
                    } else {
                        None
                    };
                    if let Some(source) = source {
                        self.static_render.uses.push((a.item, source));
                    }
                }
                if closes_group {
                    group_source = None;
                }
                let to_back_buffer = if open.is_some() {
                    DRAW_TO_BACK_BUFFER
                } else {
                    0
                };
                emits.push(Emit {
                    at: if skip || !a.emit { u32::MAX } else { i as u32 },
                    ops: (
                        if pre_owner.is_some() {
                            ops_mid
                        } else {
                            ops_from
                        },
                        ops.len() as u32,
                    ),
                    flags: to_back_buffer | group,
                    group,
                    pre: false,
                    opens_group: opens_group && pre_owner.is_none(),
                    closes_group,
                });
                if a.synth {
                    if let Some(bake) = self.static_render.bakes.get(&a.item) {
                        let from = ops.len() as u32;
                        for &o in &bake.tail_ops {
                            ops.push(o);
                            match o.kind {
                                ScreenOpKind::Copy => {
                                    cached = true;
                                    mips_cached = o.mipmaps;
                                    bb_rect = Some(o.region);
                                    cached_source = Some(ops.len() - 1);
                                    if track_sources {
                                        self.static_render
                                            .cached_copies
                                            .push((ops.len() - 1, o.region == whole));
                                    }
                                }
                                ScreenOpKind::Mipmaps => {
                                    mips_cached = true;
                                }
                                ScreenOpKind::Clear => {}
                            }
                        }
                        emits.push(Emit {
                            at: u32::MAX,
                            ops: (from, ops.len() as u32),
                            flags: 0,
                            group: 0,
                            pre: false,
                            opens_group: false,
                            closes_group: false,
                        });
                    }
                }
                if static_active {
                    self.static_render.op_owners.resize(ops.len(), a.item);
                }
            }
        }
        // The draws, each operation run before the next non-empty draw.
        if static_active {
            self.static_render.op_before.resize(ops.len(), None);
        }
        let mut pending_sources: Vec<usize> = Vec::new();
        let mut pending: Vec<ScreenOp> = Vec::new();
        let mut emit_starts = if self.groups.is_empty() {
            Vec::new()
        } else {
            Vec::with_capacity(emits.len() + 1)
        };
        for e in &emits {
            if !self.groups.is_empty() {
                emit_starts.push(self.list.draws.len());
            }
            pending.extend_from_slice(&ops[e.ops.0 as usize..e.ops.1 as usize]);
            if static_active {
                pending_sources.extend(e.ops.0 as usize..e.ops.1 as usize);
            }
            if e.at == u32::MAX {
                continue;
            }
            let a = &self.attach[e.at as usize];
            // Every attached item has its record (and so its state entry: a removal re-walks).
            let Some(rec) = self.items.get(&a.item) else {
                continue;
            };
            if !e.pre {
                attached += 1;
            }
            // A group program is Godot's default material: builtin, mix.
            let (program, blend) = if e.group != 0 {
                (BUILTIN_PROGRAM, Blend::Mix)
            } else {
                (a.program, a.blend)
            };
            if MODE != 0
                && program != BUILTIN_PROGRAM
                && self
                    .binding_pending
                    .get((program - 1) as usize)
                    .copied()
                    .unwrap_or(false)
            {
                skips += rec.lowered.draws.len() as u32;
                continue;
            }
            let extra = e.flags | if e.group == 0 && rec.light_only && self.lighting_enabled {
                gsw_canvas_draw_list::DRAW_LIGHT_ONLY
            } else { 0 };
            let (item_filter, item_repeat) = (a.filter, a.repeat);
            // G7o4: an untextured item's draws through the builtin program ignore the texture.
            let untextured = if program == BUILTIN_PROGRAM && row_flags(&rec.lowered) != 0 {
                DRAW_UNTEXTURED
            } else {
                0
            };
            let mut push = |list: &mut DrawList, draw: Draw| {
                let mut draw = draw;
                if !pending.is_empty() && draw.index_count > 0 {
                    draw.flags |= DRAW_SCREEN_OPS;
                    let before = list.draws.len() as u32;
                    if static_active {
                        for source in pending_sources.drain(..) {
                            self.static_render.op_before[source] = Some(before as usize);
                        }
                    }
                    for mut o in pending.drain(..) {
                        o.before = before;
                        list.screen_ops.push(o);
                    }
                }
                if static_active {
                    self.static_render.draw_owners.push(a.item);
                }
                list.draws.push(draw);
            };
            if a.synth {
                if let Some(bake) = self.static_render.bakes.get(&a.item) {
                    let first = self.list.indices.len() as u32;
                    self.list
                        .indices
                        .extend([0, 2, 1, 3, 2, 0].iter().map(|i| bake.vstart + i));
                    push(
                        &mut self.list,
                        Draw {
                            first_index: first,
                            index_count: 6,
                            texture: bake.texture,
                            sampler: Sampler::CLAMP,
                            blend: Blend::Disabled as u32,
                            program: BUILTIN_PROGRAM,
                            ..Draw::default()
                        },
                    );
                    continue;
                }
                // An opaque shader fallback or the group's synthesized white rectangle.
                if let Some(&base) = self.group_quads.get(&a.item) {
                    lowered_draws += 1;
                    let first = self.list.indices.len() as u32;
                    self.list
                        .indices
                        .extend([0, 2, 1, 3, 2, 0].iter().map(|i| base + i));
                    let scissor = a.scissor;
                    push(
                        &mut self.list,
                        Draw {
                            first_index: first,
                            index_count: 6,
                            texture: WHITE_TEXTURE,
                            sampler: sampler_bits(item_filter, item_repeat, false, None),
                            blend: blend as u32,
                            program,
                            scissor: scissor.unwrap_or([0; 4]),
                            flags: if scissor.is_some() { DRAW_SCISSOR } else { 0 } | extra,
                            msdf: [0.0; 2],
                        },
                    );
                }
                continue;
            }
            // A canvas texture's draw by a program that reads its maps has a slot of its own.
            let map_base = (self.map_bindings > 0 && program != BUILTIN_PROGRAM)
                .then(|| self.binding_keys[(program - 1) as usize])
                .flatten();
            let item_program = program;
            for ld in &rec.lowered.draws {
                lowered_draws += 1;
                let LDraw {
                    text,
                    first_index,
                    index_count,
                    tex,
                    force_repeat,
                    clip_ignored,
                    msdf,
                    instanced,
                    ..
                } = *ld;
                let program = map_base
                    .and_then(|base| {
                        let map = maps::map_sampling(
                            state,
                            tex,
                            item_filter,
                            item_repeat,
                            force_repeat,
                            self.mips,
                        );
                        let key = BindingKey { map: Some(map?), ..base };
                        let slot = self.binding_slots.get(&key);
                        // A miss would draw with the item's slot: the maps silently missing.
                        // Fields, not `&self` methods: `push` holds others of them.
                        debug_assert!(
                            slot.is_some()
                                || !matches!(
                                    self.programs.get(&key.hash),
                                    Some(ProgramEntry::Ready(info)) if info.maps
                                ),
                            "a canvas texture's draw without its map slot"
                        );
                        slot.map(|slot| slot + 1)
                    })
                    .unwrap_or(item_program);
                if MODE != 0
                    && program != item_program
                    && self.binding_pending[(program - 1) as usize]
                {
                    skips += 1;
                    continue;
                }
                let (texture, filter, repeat) = match tex {
                    TexRef::White | TexRef::CanvasWhite(_) => {
                        (WHITE_TEXTURE, item_filter, item_repeat)
                    }
                    TexRef::Wire(tid) | TexRef::Preview { wire: tid, .. } => {
                        let (canvas, drawable, gpu) = match memo {
                            Some((t, facts)) if t == tid => facts,
                            _ => {
                                let entry = state.textures.get(&tid);
                                let canvas = match entry {
                                    Some(t) if t.kind == TextureKind::Canvas => {
                                        let ct = t.canvas.as_ref();
                                        Some((
                                            ct.and_then(|c| c.diffuse).unwrap_or(0),
                                            ct.map_or(Filter::Default, |c| c.filter),
                                            ct.map_or(Repeat::Default, |c| c.repeat),
                                        ))
                                    }
                                    _ => None,
                                };
                                let gpu = match (canvas, entry) {
                                    (Some(c), _) => proxy_hop(state, c.0),
                                    (None, Some(t))
                                        if t.kind == TextureKind::Proxy
                                            && t.status == EntryStatus::Ok =>
                                    {
                                        t.target.unwrap_or(tid)
                                    }
                                    _ => tid,
                                };
                                let drawable =
                                    self.resident.get(&gpu).is_some_and(|r| bindable(r.kind));
                                memo = Some((tid, (canvas, drawable, gpu)));
                                (canvas, drawable, gpu)
                            }
                        };
                        // A canvas texture draws its diffuse with its own filter/repeat when set.
                        let preview = if MODE == 2 {
                            match tex {
                                TexRef::Preview { gpu, .. } => Some(gpu),
                                _ => loading_previews::page_gpu(state, &self.resident, &self.preview_gpu, tid),
                            }
                        } else { None };
                        let drawable = drawable || preview.is_some();
                        let gpu = preview.unwrap_or(gpu);
                        let (gpu, f, r) = match canvas {
                            Some((_, cf, cr)) => (
                                gpu,
                                if cf != Filter::Default {
                                    cf
                                } else {
                                    item_filter
                                },
                                if cr != Repeat::Default {
                                    cr
                                } else {
                                    item_repeat
                                },
                            ),
                            None => (gpu, item_filter, item_repeat),
                        };
                        if !drawable {
                            skips += 1;
                            continue;
                        }
                        (gpu, if preview.is_some() { Filter::Linear } else { f }, r)
                    }
                };
                // A draw without a map slot keeps the sampler it has always had.
                let force_repeat = if program != item_program {
                    maps::tiling_repeats(state, tex, force_repeat)
                } else {
                    force_repeat
                };
                let first = self.list.indices.len() as u32;
                let base = rec.vstart;
                self.list.indices.extend(
                    rec.lowered.idx[first_index as usize..(first_index + index_count) as usize]
                        .iter()
                        .map(|i| base + i),
                );
                let sampler = mips::sampled_levels(
                    &self.resident,
                    &mut self.levels.wanted,
                    payloads,
                    self.max_texture_side,
                    texture,
                    sampler_bits(filter, repeat, force_repeat, self.mips),
                );
                let lower = sampler & Sampler::MIPMAP != 0
                    || (self.mips.is_some()
                        && program != BUILTIN_PROGRAM
                        && self
                            .list
                            .bindings
                            .get((program - 1) as usize)
                            .is_some_and(mips::samples_lower));
                let scissor = if clip_ignored { None } else { a.scissor };
                push(
                    &mut self.list,
                    Draw {
                        first_index: first,
                        index_count,
                        texture,
                        sampler,
                        blend: blend as u32,
                        program,
                        scissor: scissor.unwrap_or([0; 4]),
                        flags: if scissor.is_some() { DRAW_SCISSOR } else { 0 }
                            | if msdf.is_some() { DRAW_MSDF } else { 0 }
                            | if self.census_text && text == lower::TextKind::Glyph {
                                gsw_canvas_draw_list::DRAW_TEXT_GLYPH
                            } else {
                                0
                            }
                            | if instanced.is_some() {
                                DRAW_INSTANCED
                            } else {
                                0
                            }
                            | untextured
                            | if lower { gsw_canvas_draw_list::DRAW_LOWER_LEVELS } else { 0 }
                            | extra,
                        msdf: msdf.unwrap_or([0.0; 2]),
                    },
                );
                // PM3: the draw's instance range; `write_instances` fills it after the assembly.
                if let Some(li) = instanced {
                    self.list.instanced.push(InstancedDraw {
                        draw: self.list.draws.len() as u32 - 1,
                        first: instances,
                        count: li.count,
                    });
                    self.mm_slots.push(MmSlot {
                        multimesh: li.multimesh,
                        particles: li.particles,
                        draw_xform: li.draw_xform,
                        first: instances,
                        count: li.count,
                        written: 0,
                    });
                    instances += li.count;
                }
            }
        }
        if !self.groups.is_empty() {
            emit_starts.push(self.list.draws.len());
        }
        self.cover.group_ranges.clear();
        let mut group_start = None;
        for (i, e) in emits.iter().enumerate().filter(|_| !self.groups.is_empty()) {
            if e.opens_group {
                group_start = Some(emit_starts[i]);
            }
            if e.closes_group {
                if let Some(first) = group_start.take() {
                    self.cover.group_ranges.push(gsw_canvas_draw_list::cover::groups::GroupRange {
                        first,
                        composite: emit_starts[i]..emit_starts[i + 1],
                    });
                }
            }
        }
        if self.lighting_enabled {
            self.write_lighting(state, true, false, payloads);
        }
        self.spare_emits = emits;
        self.spare_ops = ops;
        // A previous GPU-written range has no matching CPU bytes. Even
        // equal CPU instances replacing it need to be uploaded.
        // PM3: stale contents past a moved slot are rewritten (and marked) by `write_instances`.
        self.list
            .instances
            .resize(instances as usize, Instance::default());
        if skips > 0 {
            self.note(ApplyShortcut::TextureNotResident.as_str(), u64::from(skips));
        }
        self.stats.lowered_draws = lowered_draws;
        self.stats.assembly_skips = skips;
        self.stats.attached_items = attached;
        // The changed span: from the first index that differs to the last one that does (to the
        // end when the length changed). Pending ranges of an unconsumed list are kept.
        let new = &self.list.indices;
        let n = new.len();
        let common = n.min(old_indices.len());
        let first = (0..common)
            .find(|&i| new[i] != old_indices[i])
            .unwrap_or(common);
        let end = if n == old_indices.len() {
            (first..n)
                .rev()
                .find(|&i| new[i] != old_indices[i])
                .map_or(first, |i| i + 1)
        } else {
            n
        };
        if first < end {
            self.list.dirty.indices.add(first as u32, end as u32);
        }
        if self.list.draws != old_draws {
            self.list.dirty.draws = true;
        }
        self.spare_indices = old_indices;
        self.spare_draws = old_draws;
    }
}

//! Lowering installation and row and vertex storage.
use super::*;

impl ItemRec {
    pub(super) fn rows(&self) -> impl Iterator<Item = u32> + '_ {
        std::iter::once(self.row).chain(self.extra_rows.iter().map(|&(_, r)| r))
    }

    pub(super) fn store_row(&self, list: &mut DrawList, row: Row, stats: &mut ApplyStats) {
        for r in self.rows() {
            if list.items[r as usize] != row {
                list.items[r as usize] = row;
                list.dirty.items.add(r, r + 1);
                stats.rows_written += 1;
            }
        }
    }
}

fn allocate(list: &mut DrawList, free: &mut Vec<u32>) -> u32 {
    free.pop().unwrap_or_else(|| {
        list.items.push(Row::default());
        list.items.len() as u32 - 1
    })
}

impl Applier {
    pub(super) fn count_commands(&mut self, it: &Item) {
        self.stats.commands_replayed += it.commands.list.len() as u32;
        for c in &it.commands.list {
            match c {
                crate::state::Command::MsdfTextureRectRegion { .. } => {
                    self.stats.msdf_commands += 1
                }
                crate::state::Command::Mesh { .. } => self.stats.mesh_commands += 1,
                _ => {}
            }
        }
    }

    pub(super) fn note(&mut self, s: &'static str, n: u64) {
        *self.shortcut_totals.entry(s).or_insert(0) += n;
    }

    pub(super) fn alloc_row(&mut self) -> u32 {
        allocate(&mut self.list, &mut self.free_rows)
    }

    /// Writes `lowered`'s vertices for `id` into its slab range (in place when it fits), returning
    /// whether the range moved.
    pub(super) fn place_vertices(
        list: &mut DrawList,
        free: &mut Vec<u32>,
        rec: &mut ItemRec,
        holes: &mut u32,
    ) -> bool {
        let n = rec.lowered.verts.len() as u32;
        let moved = n > rec.vcap;
        if moved {
            *holes += rec.vcap;
            rec.vstart = list.vertices.len() as u32;
            rec.vcap = n;
            list.vertices.extend_from_slice(&rec.lowered.verts);
        } else {
            let start = rec.vstart as usize;
            list.vertices[start..start + n as usize].copy_from_slice(&rec.lowered.verts);
        }
        let row = rec.row;
        for v in &mut list.vertices[rec.vstart as usize..(rec.vstart + n) as usize] {
            v.item = row;
        }
        if rec.lowered.lighting {
            // A change in light coverage must never repack the vertex slab. Pick the
            // rows here, including for items that currently have no lights.
            free.extend(rec.extra_rows.drain(..).rev().map(|(_, r)| r));
            let first = rec.lowered.draws.first().map(|d| d.basis);
            for draw in &rec.lowered.draws {
                if Some(draw.basis) == first {
                    continue;
                }
                let slot = match rec.extra_rows.iter().find(|(b, _)| *b == draw.basis) {
                    Some(&(_, r)) => r,
                    None => {
                        let r = allocate(list, free);
                        rec.extra_rows.push((draw.basis, r));
                        if list.items[r as usize] != list.items[row as usize] {
                            list.items[r as usize] = list.items[row as usize];
                            list.dirty.items.add(r, r + 1);
                        }
                        r
                    }
                };
                for &i in &rec.lowered.idx
                    [draw.first_index as usize..(draw.first_index + draw.index_count) as usize]
                {
                    list.vertices[(rec.vstart + i) as usize].item = slot;
                }
            }
        }
        if n > 0 {
            list.dirty.vertices.add(rec.vstart, rec.vstart + n);
        }
        moved
    }

    /// G7o4: a re-lowering that changes whether the item is untextured ([`row_flags`]) rewrites
    /// the flags of its row when the last walk wrote that row (a walk later in this apply writes
    /// the whole row again; an unwalked row is written by the walk that first visits it).
    pub(super) fn sync_row_flags(
        list: &mut DrawList,
        rec: &ItemRec,
        walk_serial: u64,
        stats: &mut ApplyStats,
    ) {
        if rec.walked != walk_serial {
            return;
        }
        let flags = row_flags(&rec.lowered);
        let mut row = list.items[rec.row as usize];
        if row.flags != flags {
            row.flags = flags;
            rec.store_row(list, row, stats);
        }
    }

    /// Re-pack every item's vertices contiguously (when the slab's holes outgrow its use).
    pub(super) fn compact(&mut self) {
        let mut verts = Vec::with_capacity(self.list.vertices.len() - self.vertex_holes as usize);
        let mut ids: Vec<Id> = self.items.keys().copied().collect();
        ids.sort_unstable();
        for id in ids {
            let rec = self.items.get_mut(&id).unwrap();
            let n = rec.lowered.verts.len();
            let start = rec.vstart as usize;
            let new_start = verts.len() as u32;
            verts.extend_from_slice(&self.list.vertices[start..start + n]);
            rec.vstart = new_start;
            rec.vcap = n as u32;
        }
        // CG3: the synthesized group rects keep four vertices each (the walk that follows a
        // compaction rewrites them).
        let mut owners: Vec<Id> = self.group_quads.keys().copied().collect();
        owners.sort_unstable();
        for id in owners {
            let start = verts.len() as u32;
            verts.extend_from_slice(&[Vertex::default(); 4]);
            self.group_quads.insert(id, start);
        }
        for bake in self
            .static_render
            .bakes
            .values_mut()
            .chain(self.static_render.previous.values_mut())
        {
            let start = verts.len() as u32;
            verts.extend_from_slice(
                &self.list.vertices[bake.vstart as usize..bake.vstart as usize + 4],
            );
            bake.vstart = start;
        }
        self.list.vertices = verts;
        self.vertex_holes = 0;
        self.list.dirty.all = true;
    }

    pub(super) fn lower_item(
        &mut self,
        it: &Item,
        tables: &TableView<'_>,
    ) -> (Lowered, TexDraws, Vec<(Id, i64)>) {
        if let Some(ids) = &mut self.movement_bounds_dirty {
            ids.insert(it.id);
        }
        let t = prof::start();
        let mut spare = std::mem::take(&mut self.spare);
        spare.lowered.lighting = self.lighting_enabled;
        let selected = self.flipbooks.as_ref().and_then(|books| books.selected(it));
        // Where the item's program may read it, the frame's specular map is as much its payload as
        // its image.
        let map = selected
            .and_then(|(_, frame)| flipbook::frame_map(tables.state, frame.texture))
            .filter(|_| self.item_reads_maps(tables.state, it));
        let resident = |id| flipbook::frame_resident(tables.state, &self.resident, id);
        let skin = skin::binding(tables.state, it);
        let mut lowered = match selected {
            Some((command, frame)) if resident(frame.texture) && map.is_none_or(resident) => {
                lower::lower_flipbook(
                    &it.commands,
                    tables,
                    self.sabotage.lower,
                    spare.lowered,
                    skin,
                    command,
                    frame,
                )
            }
            _ => lower::lower_commands(
                &it.commands,
                tables,
                self.sabotage.lower,
                spare.lowered,
                skin,
                |_| None,
            ),
        };
        // The selected page is a dependency even when the original command is the fallback.
        let frame = selected.map(|(_, frame)| frame.texture);
        for texture in frame.into_iter().chain(map) {
            if !lowered.texture_deps.contains(&texture) {
                lowered.texture_deps.push(texture);
            }
        }
        // Availability and UV scale depend on a canvas texture's diffuse and a proxy's target.
        // Keep those dependencies before payloads exist so image arrivals re-lower their users.
        if !self.sabotage.canvas_texture_deps_dropped {
            for i in 0..lowered.texture_deps.len() {
                for dep in texture_links(tables.state, lowered.texture_deps[i])
                    .into_iter()
                    .flatten()
                {
                    if !lowered.texture_deps.contains(&dep) {
                        lowered.texture_deps.push(dep);
                    }
                }
            }
        }
        prof::add(prof::LOWER, t);
        for (s, n) in &lowered.shortcuts {
            // Under the `canvas2d` grant a mipmap filter samples the levels, and Godot samples
            // level 0 for any other filter: level 0 stands in for nothing.
            if *s == lower::Shortcut::MipmapsLevel0 && self.mips.is_some() {
                continue;
            }
            *self.shortcut_totals.entry(s.as_str()).or_insert(0) += u64::from(*n);
        }
        self.multimesh_commands += u64::from(lowered.multimesh_drawn);
        self.particles_commands += u64::from(lowered.particles_drawn);
        let mut tex_draws = spare.tex_draws;
        tex_draws.clear();
        tex_draws.extend(
            lowered
                .texture_deps
                .iter()
                .map(|id| (*id, lower::Tables::texture_draw(tables, *id))),
        );
        let mut mesh_versions = spare.mesh_versions;
        mesh_versions.clear();
        mesh_versions.extend(lowered.mesh_deps.iter().map(|id| {
            (
                *id,
                tables.state.meshes.get(id).map(|m| m.version).unwrap_or(-1),
            )
        }));
        (lowered, tex_draws, mesh_versions)
    }

    /// G7o3: install a re-lowering in `rec`, keeping the replaced buffers as the next spare.
    pub(super) fn install_lowering(
        spare: &mut Spare,
        rec: &mut ItemRec,
        lowered: Lowered,
        tex_draws: TexDraws,
        mesh_versions: Vec<(Id, i64)>,
    ) {
        rec.skin_stale = false;
        spare.lowered = std::mem::replace(&mut rec.lowered, lowered);
        spare.tex_draws = std::mem::replace(&mut rec.tex_draws, tex_draws);
        spare.mesh_versions = std::mem::replace(&mut rec.mesh_versions, mesh_versions);
    }
}

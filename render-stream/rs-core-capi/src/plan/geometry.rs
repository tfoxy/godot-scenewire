//! Mesh, multimesh and particle operations.

use super::*;

impl Planner {
    #[allow(clippy::too_many_arguments)]
    pub(super) fn apply_meshes(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        prepared: &mut Prepared,
        ops: &mut OpBuf,
        c: &mut Counters,
        uploads: &mut MeshUploadRows,
        touched: &Touched,
        cands: &[Id],
    ) {
        let free: Vec<Id> = if self.full_scan {
            self.meshes.keys().copied().collect()
        } else {
            touched
                .meshes
                .iter()
                .copied()
                .filter(|id| self.meshes.contains_key(id))
                .collect()
        };
        for id in free {
            // W11d: a mesh that turns dynamic (or back) keeps its RID and is rebuilt in place, so
            // the items drawing it need no replay.
            let gone = st
                .meshes
                .get(&id)
                .is_none_or(|e| e.status == EntryStatus::Freed);
            if !gone {
                continue;
            }
            let m = self.meshes.remove(&id).unwrap();
            ops.op(Op::FreeRid, 1);
            ops.rid(RidRef::Mesh(m.handle));
            self.freed_by_apply += 1;
            c.meshes_freed += 1;
            uploads.push(|| MeshUpload {
                id,
                op: "free",
                surfaces: vec![],
                buffers: vec![],
                bytes: 0,
            });
        }
        for &id in cands {
            let Some(e) = st.meshes.get(&id) else {
                continue;
            };
            if e.status != EntryStatus::Ok {
                continue;
            }
            if e.is_dynamic() {
                self.apply_dynamic_mesh(id, e, payloads, ops, c, uploads);
                continue;
            }
            if self.mesh_missing(st, id) {
                continue;
            }
            let wire_hashes: Vec<Hash> = e.surfaces.iter().filter_map(|s| s.hash).collect();
            let mut decoded: Vec<SurfaceBytes> = Vec::with_capacity(wire_hashes.len());
            for (k, h) in wire_hashes.iter().enumerate() {
                let kept = self
                    .meshes
                    .get(&id)
                    .filter(|m| m.hashes.get(k) == Some(h))
                    .and_then(|m| m.surfaces.get(k))
                    .cloned();
                match kept {
                    Some(s) => decoded.push(s),
                    None => decoded.push(SurfaceBytes::of(
                        &prepared.meshes.remove(&(id, k)).expect("prepared mesh"),
                    )),
                }
            }
            let layouts: Vec<Layout> = decoded.iter().map(|s| s.layout.clone()).collect();
            let custom_aabb = e.custom_aabb;
            let rebuild = match self.meshes.get(&id) {
                None => true,
                // W11d: a mesh last built from dynamic bodies has no hashed surfaces to diff.
                Some(m) => m.layouts != layouts || !m.serials.is_empty(),
            };
            if rebuild {
                let op_name = if !self.meshes.contains_key(&id) {
                    let h = self.handle(3);
                    ops.op(Op::MeshCreate, 1);
                    ops.u(h);
                    self.created_rids += 1;
                    self.meshes.insert(
                        id,
                        MeshM {
                            handle: h,
                            hashes: vec![],
                            layouts: vec![],
                            surfaces: vec![],
                            custom_aabb: None,
                            serials: vec![],
                            index_bytes: vec![],
                        },
                    );
                    c.meshes_created += 1;
                    "create"
                } else {
                    let h = self.meshes[&id].handle;
                    ops.op(Op::MeshClear, 1);
                    ops.rid(RidRef::Mesh(h));
                    c.meshes_rebuilt += 1;
                    "rebuild"
                };
                let h = self.meshes[&id].handle;
                let mut added = Vec::new();
                let mut built = 0i64;
                for (k, s) in decoded.iter().enumerate() {
                    if self.sab.drop_mesh_surface && k == 1 {
                        continue;
                    }
                    ops.op(Op::MeshAddSurface, 1);
                    ops.rid(RidRef::Mesh(h));
                    ops.u(primitive_index(s.layout.primitive));
                    ops.i64(s.layout.format);
                    ops.i64(s.layout.vertex_count);
                    ops.i64(s.layout.index_count);
                    ops.fs(&s.aabb);
                    ops.fs(&s.uv_scale);
                    for b in &s.bufs {
                        ops.bytes(b);
                    }
                    if uploads.rows.is_some() {
                        added.push(k as i64);
                    }
                    built += s.data_bytes();
                }
                let m = self.meshes.get_mut(&id).unwrap();
                m.hashes = wire_hashes;
                m.layouts = layouts;
                m.surfaces = decoded;
                m.serials.clear();
                m.index_bytes.clear();
                c.mesh_upload_bytes += built;
                uploads.push(|| MeshUpload {
                    id,
                    op: op_name,
                    surfaces: added,
                    buffers: vec![],
                    bytes: built,
                });
                let differs = m.custom_aabb.is_none_or(|a| !feq(&a, &custom_aabb));
                if op_name == "create" || differs {
                    m.custom_aabb = Some(custom_aabb);
                    ops.op(Op::MeshSetCustomAabb, 1);
                    ops.rid(RidRef::Mesh(h));
                    ops.fs(&custom_aabb);
                    if op_name == "rebuild" {
                        uploads.push(|| MeshUpload {
                            id,
                            op: "custom_aabb",
                            surfaces: vec![],
                            buffers: vec![],
                            bytes: 0,
                        });
                    }
                }
                continue;
            }
            let h = self.meshes[&id].handle;
            for (k, wh) in wire_hashes.iter().enumerate() {
                if self.meshes[&id].hashes[k] == *wh {
                    continue;
                }
                if self.sab.stale_mesh {
                    continue;
                }
                if self.sab.drop_mesh_surface && k == 1 {
                    let m = self.meshes.get_mut(&id).unwrap();
                    m.hashes[k] = *wh;
                    m.surfaces[k] = decoded[k].clone();
                    continue;
                }
                let mut changed = Vec::new();
                let mut surface_bytes = 0i64;
                const NAMES: [&str; 4] = ["vertex", "attribute", "skin", "index"];
                for (b, name) in NAMES.iter().enumerate() {
                    let new = &decoded[k].bufs[b];
                    if self.meshes[&id].surfaces[k].bufs[b] == *new {
                        continue;
                    }
                    ops.op(Op::MeshSurfaceUpdateRegion, 1);
                    ops.rid(RidRef::Mesh(h));
                    ops.u(b as u32);
                    ops.u(k as u32);
                    ops.bytes(new);
                    c.surface_updates += 1;
                    if uploads.rows.is_some() {
                        changed.push(*name);
                    }
                    surface_bytes += new.len() as i64;
                }
                let m = self.meshes.get_mut(&id).unwrap();
                m.hashes[k] = *wh;
                m.surfaces[k] = decoded[k].clone();
                c.mesh_upload_bytes += surface_bytes;
                uploads.push(|| MeshUpload {
                    id,
                    op: "update",
                    surfaces: vec![k as i64],
                    buffers: changed,
                    bytes: surface_bytes,
                });
            }
            let m = self.meshes.get_mut(&id).unwrap();
            if m.custom_aabb.is_none_or(|a| !feq(&a, &custom_aabb)) {
                m.custom_aabb = Some(custom_aabb);
                ops.op(Op::MeshSetCustomAabb, 1);
                ops.rid(RidRef::Mesh(h));
                ops.fs(&custom_aabb);
                uploads.push(|| MeshUpload {
                    id,
                    op: "custom_aabb",
                    surfaces: vec![],
                    buffers: vec![],
                    bytes: 0,
                });
            }
        }
    }

    /// W11d (W11c's residency rule): one named `ok` dynamic mesh,
    /// drawn from its newest bodies (`Payloads::dynamic`). `create` when it is not resident;
    /// `rebuild` (`mesh_clear` plus `mesh_add_surface`, the same RID) when it was built from hashed
    /// surfaces, or a surface's layout (primitive, format, counts, buffer sizes, the body's AABB
    /// and uv_scale) or a moved body's index bytes changed; otherwise one `update` per surface
    /// whose body moved since it was built: `mesh_surface_update_vertex_region` and
    /// `_attribute_region` (and `_skin_region` when the format has one) at offset 0, in place. The
    /// AABB is in the layout because a region upload keeps the surface's old one (Godot's canvas
    /// culls a mesh command by `mesh_get_aabb`); the capture keeps a surface's add-time AABB, so
    /// it moves only with a rebuild on the host too. `drop-mesh-surface` acts as on a hashed mesh;
    /// `stale-mesh` does not apply (the receiver sabotage `stale-dynamic-rx` skips the ingest).
    fn apply_dynamic_mesh(
        &mut self,
        id: Id,
        e: &Mesh,
        payloads: &Payloads,
        ops: &mut OpBuf,
        c: &mut Counters,
        uploads: &mut MeshUploadRows,
    ) {
        let n = e.surfaces.len();
        let Some(dm) = payloads.dynamic.get(id) else {
            c.meshes_dynamic_undrawn += 1;
            return;
        };
        let geos: Vec<&MeshGeometry> = dm.surfaces.iter().take(n).flatten().collect();
        if geos.len() != n || dm.serials.len() < n {
            c.meshes_dynamic_undrawn += 1;
            return;
        }
        let layouts: Vec<Layout> = geos.iter().map(|g| layout_of_geometry(g)).collect();
        let custom_aabb = e.custom_aabb;
        let rebuild = match self.meshes.get(&id) {
            None => true,
            Some(m) => {
                m.serials.is_empty()
                    || m.layouts != layouts
                    || (0..n).any(|k| {
                        m.serials[k] != dm.serials[k]
                            && m.index_bytes
                                .get(k)
                                .is_none_or(|b| b != &geos[k].buffers[3])
                    })
            }
        };
        if rebuild {
            let op_name = if !self.meshes.contains_key(&id) {
                let h = self.handle(3);
                ops.op(Op::MeshCreate, 1);
                ops.u(h);
                self.created_rids += 1;
                self.meshes.insert(
                    id,
                    MeshM {
                        handle: h,
                        hashes: vec![],
                        layouts: vec![],
                        surfaces: vec![],
                        custom_aabb: None,
                        serials: vec![],
                        index_bytes: vec![],
                    },
                );
                c.meshes_created += 1;
                "create"
            } else {
                let h = self.meshes[&id].handle;
                ops.op(Op::MeshClear, 1);
                ops.rid(RidRef::Mesh(h));
                c.meshes_rebuilt += 1;
                "rebuild"
            };
            let h = self.meshes[&id].handle;
            let mut added = Vec::new();
            let mut built = 0i64;
            for (k, g) in geos.iter().enumerate() {
                if self.sab.drop_mesh_surface && k == 1 {
                    continue;
                }
                let aabb = g.layout.aabb_bits.map(f32::from_bits);
                let uv_scale = g.layout.uv_scale_bits.map(f32::from_bits);
                ops.op(Op::MeshAddSurface, 1);
                ops.rid(RidRef::Mesh(h));
                ops.u(primitive_index(g.layout.primitive));
                ops.i64(g.layout.format);
                ops.i64(g.layout.vertex_count as i64);
                ops.i64(g.layout.index_count as i64);
                ops.fs(&aabb);
                ops.fs(&uv_scale);
                for b in &g.buffers {
                    ops.bytes(b);
                }
                if uploads.rows.is_some() {
                    added.push(k as i64);
                }
                built += g.data_bytes() as i64;
            }
            let m = self.meshes.get_mut(&id).unwrap();
            m.hashes.clear();
            m.surfaces.clear();
            m.layouts = layouts;
            m.serials = dm.serials[..n].to_vec();
            m.index_bytes = geos.iter().map(|g| g.buffers[3].clone()).collect();
            c.mesh_upload_bytes += built;
            uploads.push(|| MeshUpload {
                id,
                op: op_name,
                surfaces: added,
                buffers: vec![],
                bytes: built,
            });
            let differs = m.custom_aabb.is_none_or(|a| !feq(&a, &custom_aabb));
            if op_name == "create" || differs {
                m.custom_aabb = Some(custom_aabb);
                ops.op(Op::MeshSetCustomAabb, 1);
                ops.rid(RidRef::Mesh(h));
                ops.fs(&custom_aabb);
                if op_name == "rebuild" {
                    uploads.push(|| MeshUpload {
                        id,
                        op: "custom_aabb",
                        surfaces: vec![],
                        buffers: vec![],
                        bytes: 0,
                    });
                }
            }
            return;
        }
        let h = self.meshes[&id].handle;
        const NAMES: [&str; 3] = ["vertex", "attribute", "skin"];
        for (k, g) in geos.iter().enumerate() {
            if self.meshes[&id].serials[k] == dm.serials[k] {
                continue;
            }
            self.meshes.get_mut(&id).unwrap().serials[k] = dm.serials[k];
            if self.sab.drop_mesh_surface && k == 1 {
                continue;
            }
            let mut changed = Vec::new();
            let mut surface_bytes = 0i64;
            for (b, name) in NAMES.iter().enumerate() {
                let buf = &g.buffers[b];
                if buf.is_empty() {
                    continue;
                }
                ops.op(Op::MeshSurfaceUpdateRegion, 1);
                ops.rid(RidRef::Mesh(h));
                ops.u(b as u32);
                ops.u(k as u32);
                ops.bytes(buf);
                c.surface_updates += 1;
                if uploads.rows.is_some() {
                    changed.push(*name);
                }
                surface_bytes += buf.len() as i64;
            }
            c.mesh_upload_bytes += surface_bytes;
            uploads.push(|| MeshUpload {
                id,
                op: "update",
                surfaces: vec![k as i64],
                buffers: changed,
                bytes: surface_bytes,
            });
        }
        let m = self.meshes.get_mut(&id).unwrap();
        if m.custom_aabb.is_none_or(|a| !feq(&a, &custom_aabb)) {
            m.custom_aabb = Some(custom_aabb);
            ops.op(Op::MeshSetCustomAabb, 1);
            ops.rid(RidRef::Mesh(h));
            ops.fs(&custom_aabb);
            uploads.push(|| MeshUpload {
                id,
                op: "custom_aabb",
                surfaces: vec![],
                buffers: vec![],
                bytes: 0,
            });
        }
    }

    /// PM2: the multimeshes in `cands`. A named `ok` entry
    /// is resident: `multimesh_create`, then, each only when it differs from what this planner
    /// last sent, `multimesh_allocate_data` (TRANSFORM_2D; an identical shape is a no-op on GLES3,
    /// a new one zeroes the buffer and clamps `visible`), `multimesh_set_mesh` (the mesh's RID, or
    /// `RID()` when it is not resident), `multimesh_set_custom_aabb`,
    /// `multimesh_set_visible_instances` and `multimesh_set_buffer` (the newest ingested buffer,
    /// when its serial moved), these two only with a mesh. Anything else resident is freed. Returns
    /// the multimeshes whose RID was made or freed, or whose mesh gained or lost its RID: their
    /// items replay.
    pub(super) fn apply_multimeshes(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        ops: &mut OpBuf,
        c: &mut Counters,
        cands: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let mut changed = BTreeSet::new();
        for &id in cands {
            let e = st.multimeshes.get(&id);
            let want = !self.sab.undrawn_multimesh
                && count(&self.mm_count, id) > 0
                && e.is_some_and(|e| e.status == EntryStatus::Ok);
            if !want {
                if let Some(m) = self.multimeshes.remove(&id) {
                    ops.op(Op::FreeRid, 1);
                    ops.rid(RidRef::Multimesh(m.handle));
                    self.freed_by_apply += 1;
                    c.mm_freed += 1;
                    changed.insert(id);
                }
                continue;
            }
            let e = e.unwrap();
            if !self.multimeshes.contains_key(&id) {
                let h = self.handle(3);
                ops.op(Op::MultimeshCreate, 1);
                ops.u(h);
                self.created_rids += 1;
                c.mm_created += 1;
                changed.insert(id);
                self.multimeshes.insert(
                    id,
                    MultimeshM {
                        handle: h,
                        shape: None,
                        mesh: None,
                        aabb: [0.0; 6],
                        visible: -1,
                        serial: 0,
                    },
                );
            }
            let mesh = e
                .mesh
                .filter(|mid| {
                    st.meshes
                        .get(mid)
                        .is_some_and(|me| me.status == EntryStatus::Ok)
                })
                .and_then(|mid| self.meshes.get(&mid))
                .map(|me| me.handle);
            let m = self.multimeshes.get_mut(&id).unwrap();
            let rid = RidRef::Multimesh(m.handle);
            let shape = (e.instances, e.colors, e.custom);
            if m.shape != Some(shape) {
                ops.op(Op::MultimeshAllocate, 1);
                ops.rid(rid);
                ops.i64(e.instances);
                ops.b(e.colors);
                ops.b(e.custom);
                c.mm_allocations += 1;
                m.shape = Some(shape);
                // GLES3: a new shape zeroes the buffer and clamps a non-negative `visible`.
                m.serial = 0;
                if m.visible >= 0 {
                    m.visible = m.visible.min(e.instances);
                }
            }
            if m.mesh != mesh {
                ops.op(Op::MultimeshSetMesh, 1);
                ops.rid(rid);
                ops.rid(mesh.map(RidRef::Mesh).unwrap_or(RidRef::None));
                c.mm_mesh_sets += 1;
                if m.mesh.is_none() != mesh.is_none() {
                    changed.insert(id);
                }
                m.mesh = mesh;
            }
            let aabb = e.custom_aabb.unwrap_or([0.0; 6]);
            if !feq(&aabb, &m.aabb) {
                ops.op(Op::MultimeshSetCustomAabb, 1);
                ops.rid(rid);
                ops.fs(&aabb);
                c.mm_aabb_sets += 1;
                m.aabb = aabb;
            }
            // GLES3 measures the instances with the multimesh's mesh when the buffer or the visible
            // count changes, and keeps a freed mesh: without a mesh both wait, as not sent.
            if mesh.is_none() {
                continue;
            }
            if let Some(b) = payloads.multimeshes.get(id) {
                if b.serial != m.serial {
                    if !b.bytes.is_empty() {
                        ops.op(Op::MultimeshSetBuffer, 1);
                        ops.rid(rid);
                        ops.bytes(&b.bytes);
                        c.mm_buffer_sets += 1;
                        c.mm_buffer_bytes += b.bytes.len() as i64;
                    }
                    m.serial = b.serial;
                }
            }
            if m.visible != e.visible {
                ops.op(Op::MultimeshSetVisibleInstances, 1);
                ops.rid(rid);
                ops.i64(e.visible);
                c.mm_visible_sets += 1;
                m.visible = e.visible;
            }
        }
        changed
    }

    /// PM6a: frees every resident emitter in `cands` that
    /// `now` no longer holds (its entry left the table, turned `freed`/`unsupported`, or nothing
    /// names it). Runs before shaders and materials, so an emitter never outlives its process
    /// material. Returns the emitters freed.
    pub(super) fn free_particles(
        &mut self,
        ops: &mut OpBuf,
        c: &mut Counters,
        cands: &BTreeSet<Id>,
        now: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let mut changed = BTreeSet::new();
        for &id in cands {
            if now.contains(&id) {
                continue;
            }
            if let Some(m) = self.particles.remove(&id) {
                ops.op(Op::FreeRid, 1);
                ops.rid(RidRef::Particles(m.handle));
                self.freed_by_apply += 1;
                c.pt_freed += 1;
                changed.insert(id);
            }
        }
        changed
    }

    /// FOG-T: whether the emitter's process material names the synthetic process-shader
    /// placeholder (an engine whose ParticleProcessMaterial assigns its shader outside
    /// `get_rid()`). The GL receiver cannot reconstruct the RD-only process shader from its empty
    /// `process()`, so such an emitter is not drawn (GSW's builtin-driven simulation draws the same
    /// emitter as a handful of tiny, near-invisible particles).
    fn synthetic_emitter(&self, st: &ResolvedState, id: Id) -> bool {
        st.particles
            .get(&id)
            .and_then(|p| p.process_material)
            .and_then(|m| st.materials.get(&m))
            .and_then(|m| m.shader)
            // A native emitter cannot run its process shader without source.
            .is_some_and(|s| {
                self.parameters_only
                    || self.synthetic_shaders.contains(&s)
                    || self
                        .shaders
                        .get(&s)
                        .is_none_or(|shader| shader.hash.is_none())
            })
    }

    /// PM6a: the resident emitters `now`. Each new one is
    /// `particles_create`d, then every emitter is configured in the order the wire prescribes
    /// ("The emit list"): the setters whose value differs from what this planner last sent (all
    /// of them once after the create), `particles_set_seed`, the process material, draw passes
    /// and subemitter (by the RIDs resident now), then `particles_restart` once if `restarts`
    /// moved since the last apply, `particles_request_process_time` if `process_requests` moved,
    /// and the accepted `particle_emits` naming it, in order. Static playback substitutes
    /// timing and consumes requests and emits. Return every emitter whose draw changed.
    pub(super) fn apply_particles(
        &mut self,
        st: &ResolvedState,
        payloads: &Payloads,
        ops: &mut OpBuf,
        c: &mut Counters,
        now: &BTreeSet<Id>,
    ) -> BTreeSet<Id> {
        let mut draw_changed = BTreeSet::new();
        // A burst can start before the emitter is drawn, even as the child of
        // an unsupported parent. Only native resources depend on residency.
        let live = |e: &Particles| e.status == EntryStatus::Ok && e.mode == ParticlesMode::D2;
        self.particle_clocks
            .retain(|id, _| st.particles.get(id).is_some_and(live));
        for (&id, e) in st.particles.iter().filter(|(_, e)| live(e)) {
            self.particle_clocks
                .entry(id)
                .or_default()
                .observe(e, self.particle_time);
        }
        for &id in now {
            // FOG-T: not drawn (see `synthetic_emitter`). A previously made one is freed.
            if self.synthetic_emitter(st, id) {
                if let Some(m) = self.particles.remove(&id) {
                    ops.op(Op::FreeRid, 1);
                    ops.rid(RidRef::Particles(m.handle));
                    self.freed_by_apply += 1;
                    c.pt_freed += 1;
                }
                c.pt_synthetic_skipped += 1;
                continue;
            }
            if self.particles.contains_key(&id) {
                continue;
            }
            let h = self.handle(3);
            ops.op(Op::ParticlesCreate, 1);
            ops.u(h);
            self.created_rids += 1;
            c.pt_created += 1;
            draw_changed.insert(id);
            self.particles.insert(
                id,
                ParticlesM {
                    handle: h,
                    last: None,
                    playback: Default::default(),
                    emitted_manually: false,
                    may_have_pending_request: false,
                    material: None,
                    passes: Vec::new(),
                    sub: None,
                    // A new emitter restarts once if the host's ever did (every GPUParticles2D
                    // constructor does), but never replays an old process request: a joiner's
                    // emitter starts fresh.
                    restarts: 0,
                    process_requests: st.particles[&id].process_requests,
                },
            );
        }
        for &id in now {
            if self.synthetic_emitter(st, id) {
                continue;
            }
            let e = &st.particles[&id];
            let Some(f) = e.floats.as_ref() else { continue };
            let material = e
                .process_material
                .filter(|m| {
                    st.materials
                        .get(m)
                        .is_some_and(|x| x.status == EntryStatus::Ok)
                })
                .and_then(|m| self.materials.get(&m))
                .map(|m| m.handle);
            let passes: Vec<Option<u32>> = e
                .draw_passes
                .iter()
                .map(|p| {
                    p.filter(|mid| {
                        st.meshes
                            .get(mid)
                            .is_some_and(|me| me.status == EntryStatus::Ok)
                    })
                    .and_then(|mid| self.meshes.get(&mid))
                    .map(|me| me.handle)
                })
                .collect();
            let sub = e
                .subemitter
                .filter(|p| *p != id)
                .and_then(|p| self.particles.get(&p))
                .map(|p| p.handle);
            let sab = self.sab;
            let key = self.particle_material_key(st, e);
            let m = self.particles.get_mut(&id).unwrap();
            let rid = RidRef::Particles(m.handle);
            let last = m.last.take();
            let lf = last.as_ref().and_then(|l| l.floats.as_ref());
            let was_frozen = m.playback.frozen;
            let was_expired = m.playback.expired;
            let fresh = m.playback.update(
                last.as_ref(),
                e,
                f,
                key,
                self.static_particles,
                self.particle_clocks[&id].elapsed(self.particle_time),
            );
            if was_expired != m.playback.expired {
                // A retained canvas item needs its command list replayed on both edges.
                draw_changed.insert(id);
            }
            let timing = static_particles::timing(e, f, self.static_particles);
            let old_timing = last
                .as_ref()
                .zip(lf)
                .map(|(l, f)| static_particles::timing(l, f, was_frozen));
            let mut n = 0i64;
            let mut set_b = |ops: &mut OpBuf, which: u32, v: bool, old: Option<bool>| {
                if old != Some(v) {
                    ops.op(Op::ParticlesSetBool, 1);
                    ops.rid(rid);
                    ops.u(which);
                    ops.b(v);
                    n += 1;
                }
            };
            // A one-shot wrap or an RD manual emit can clear emitting internally.
            // Restart only resets phase, so restore automatic emission first.
            let mut old_emitting = last.as_ref().map(|l| l.emitting);
            if fresh && e.emitting {
                // Godot advances in whole steps. An explicit warm just short
                // of a lifetime can still wrap on its last step.
                let explicit_warm = lf.is_some_and(|f| f.pre_process_time > 0.0);
                let could_wrap =
                    last.as_ref().is_some_and(|l| l.one_shot) && (!was_frozen || explicit_warm);
                if m.emitted_manually || could_wrap {
                    old_emitting = None;
                }
            }
            set_b(ops, ops::PT_BOOL_EMITTING, e.emitting, old_emitting);
            if old_emitting != Some(e.emitting) {
                m.emitted_manually = false;
            }
            set_b(ops, ops::PT_BOOL_ONE_SHOT, e.one_shot, last.as_ref().map(|l| l.one_shot));
            set_b(ops, ops::PT_BOOL_INTERPOLATE, e.interpolate, last.as_ref().map(|l| l.interpolate));
            set_b(
                ops,
                ops::PT_BOOL_FRACTIONAL_DELTA,
                e.fractional_delta,
                last.as_ref().map(|l| l.fractional_delta),
            );
            set_b(ops, ops::PT_BOOL_LOCAL, e.local, last.as_ref().map(|l| l.local));
            let mut set_i = |ops: &mut OpBuf, which: u32, v: i64, old: Option<i64>| {
                if old != Some(v) {
                    ops.op(Op::ParticlesSetInt, 1);
                    ops.rid(rid);
                    ops.u(which);
                    ops.i64(v);
                    n += 1;
                }
            };
            set_i(ops, ops::PT_INT_MODE, pt_mode(e), last.as_ref().map(pt_mode));
            set_i(ops, ops::PT_INT_AMOUNT, e.amount, last.as_ref().map(|l| l.amount));
            set_i(
                ops,
                ops::PT_INT_FIXED_FPS,
                timing.fixed_fps,
                old_timing.as_ref().map(|t| t.fixed_fps),
            );
            set_i(ops, ops::PT_INT_DRAW_ORDER, pt_order(e), last.as_ref().map(pt_order));
            set_i(ops, ops::PT_INT_TRANSFORM_ALIGN, pt_align(e), last.as_ref().map(pt_align));
            // Floats by bit pattern (the wire's `version` rule): an identical re-set is not sent.
            let mut set_f = |ops: &mut OpBuf, which: u32, v: f32, old: Option<f32>| {
                if old.map(f32::to_bits) != Some(v.to_bits()) {
                    ops.op(Op::ParticlesSetFloat, 1);
                    ops.rid(rid);
                    ops.u(which);
                    ops.f(v);
                    n += 1;
                }
            };
            set_f(ops, ops::PT_FLOAT_AMOUNT_RATIO, f.amount_ratio, lf.map(|l| l.amount_ratio));
            set_f(ops, ops::PT_FLOAT_LIFETIME, f.lifetime, lf.map(|l| l.lifetime));
            set_f(
                ops,
                ops::PT_FLOAT_PRE_PROCESS_TIME,
                timing.preprocess,
                old_timing.as_ref().map(|t| t.preprocess),
            );
            set_f(ops, ops::PT_FLOAT_EXPLOSIVENESS, f.explosiveness, lf.map(|l| l.explosiveness));
            set_f(ops, ops::PT_FLOAT_RANDOMNESS, f.randomness, lf.map(|l| l.randomness));
            set_f(ops, ops::PT_FLOAT_SPEED_SCALE, timing.speed, old_timing.map(|t| t.speed));
            set_f(
                ops,
                ops::PT_FLOAT_COLLISION_BASE_SIZE,
                f.collision_base_size,
                lf.map(|l| l.collision_base_size),
            );
            set_f(ops, ops::PT_FLOAT_INTERP_TO_END, f.interp_to_end, lf.map(|l| l.interp_to_end));
            // Restart does not cancel a live request queued since the last draw.
            if self.static_particles && !was_frozen && m.may_have_pending_request {
                set_f(ops, ops::PT_FLOAT_REQUEST_PROCESS_TIME, 0.0, None);
                m.may_have_pending_request = false;
            }
            let bits = |a: &[f32], b: &[f32]| {
                a.len() == b.len() && a.iter().zip(b).all(|(x, y)| x.to_bits() == y.to_bits())
            };
            if !lf.is_some_and(|l| bits(&l.custom_aabb, &f.custom_aabb)) {
                ops.op(Op::ParticlesSetCustomAabb, 1);
                ops.rid(rid);
                ops.fs(&f.custom_aabb);
                n += 1;
            }
            if !lf.is_some_and(|l| bits(&l.emission_transform, &f.emission_transform)) {
                ops.op(Op::ParticlesSetEmissionTransform, 1);
                ops.rid(rid);
                ops.fs(&f.emission_transform);
                n += 1;
            }
            if !lf.is_some_and(|l| bits(&l.emitter_velocity, &f.emitter_velocity)) {
                ops.op(Op::ParticlesSetEmitterVelocity, 1);
                ops.rid(rid);
                ops.fs(&f.emitter_velocity);
                n += 1;
            }
            if last.as_ref().map(|l| l.trails) != Some(e.trails)
                || lf.is_none_or(|l| l.trail_length.to_bits() != f.trail_length.to_bits())
            {
                // RD rejects these lengths even when trails are disabled. Keep the observed
                // state as the diff baseline, but do not send a setter the renderer ignores.
                if f.trail_length < 0.01 - 1e-5 {
                    c.pt_trails_skipped += 1;
                } else {
                    ops.op(Op::ParticlesSetTrails, 1);
                    ops.rid(rid);
                    ops.b(e.trails);
                    ops.f(f.trail_length);
                    n += 1;
                }
            }
            // The wire carries no poses while trails are off (PM5 rule 4) but the host keeps
            // them; the receiver keeps what it set too, so an empty list is never sent.
            let poses: Vec<f32> = f.trail_poses.iter().flatten().copied().collect();
            let old_poses: Option<Vec<f32>> =
                lf.map(|l| l.trail_poses.iter().flatten().copied().collect());
            if !poses.is_empty() && !old_poses.is_some_and(|o| bits(&o, &poses)) {
                ops.op(Op::ParticlesSetTrailBindPoses, 1);
                ops.rid(rid);
                ops.farray(&poses, 12);
                n += 1;
            }
            c.pt_setters += n;
            if last.as_ref().map(|l| l.seed) != Some(e.seed) {
                ops.op(Op::ParticlesSetSeed, 1);
                ops.rid(rid);
                ops.i64(e.seed as i64);
                c.pt_seed_sets += 1;
            }
            if last.is_none() || m.material != material {
                ops.op(Op::ParticlesSetRid, 1);
                ops.rid(rid);
                ops.u(ops::PT_RID_PROCESS_MATERIAL);
                ops.rid(material.map(RidRef::Material).unwrap_or(RidRef::None));
                m.material = material;
                c.pt_material_sets += 1;
            }
            if m.passes.len() != passes.len() || last.is_none() {
                ops.op(Op::ParticlesSetDrawPasses, 1);
                ops.rid(rid);
                ops.i64(passes.len() as i64);
                // GLES3 resizes its pass list, keeping what is set.
                m.passes.resize(passes.len(), None);
                c.pt_draw_pass_sets += 1;
            }
            for (k, want) in passes.iter().enumerate() {
                if m.passes[k] != *want || (last.is_none() && want.is_some()) {
                    ops.op(Op::ParticlesSetDrawPassMesh, 1);
                    ops.rid(rid);
                    ops.i64(k as i64);
                    ops.rid(want.map(RidRef::Mesh).unwrap_or(RidRef::None));
                    m.passes[k] = *want;
                    c.pt_draw_pass_sets += 1;
                }
            }
            if m.sub != sub {
                ops.op(Op::ParticlesSetRid, 1);
                ops.rid(rid);
                ops.u(ops::PT_RID_SUBEMITTER);
                ops.rid(sub.map(RidRef::Particles).unwrap_or(RidRef::None));
                m.sub = sub;
                c.pt_subemitter_sets += 1;
            }
            if fresh || e.restarts > m.restarts {
                if !sab.drop_particles_restart {
                    ops.op(Op::ParticlesRestart, 1);
                    ops.rid(rid);
                    c.pt_restarts += 1;
                }
                m.restarts = e.restarts;
            }
            if e.process_requests > m.process_requests {
                m.process_requests = e.process_requests;
                // Explicit process time advances even at speed zero. Never replay it later.
                if !self.static_particles {
                    ops.op(Op::ParticlesSetFloat, 1);
                    ops.rid(rid);
                    ops.u(ops::PT_FLOAT_REQUEST_PROCESS_TIME);
                    ops.f(f.request_process_time);
                    m.may_have_pending_request = f.request_process_time > 0.0;
                    c.pt_process_requests += 1;
                }
            }
            for em in payloads.particle_emits.iter().filter(|x| x.particles == id) {
                // Like the web simulator, a held emitter ignores individual emit calls.
                if self.static_particles || sab.ignore_particle_emits {
                    c.pt_emits_dropped += 1;
                    continue;
                }
                ops.op(Op::ParticlesEmit, 1);
                ops.rid(rid);
                ops.fs(&em.transform);
                ops.fs(&em.velocity);
                ops.fs(&em.color);
                ops.fs(&em.custom);
                ops.i64(em.flags as i64);
                m.emitted_manually = e.emitting;
                c.pt_emits += 1;
            }
            m.last = Some(e.clone());
        }
        // Emits naming an emitter this receiver does not hold are dropped (counted).
        c.pt_emits_dropped += payloads
            .particle_emits
            .iter()
            .filter(|x| !now.contains(&x.particles))
            .count() as i64;
        draw_changed
    }
}

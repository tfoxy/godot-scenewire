//! Resolved-state invariants, unsupported entries and version checks.

use super::*;

impl Validator {
    /// `checkResolvedInvariants`, over what the transaction touched.
    pub(super) fn check_invariants(&mut self) -> Result<(), Error> {
        let tx = &self.tx;
        let st = &self.state;
        let ix = &self.idx;
        let d = &self.dirty;
        let r = &self.removed;
        let w = std::format_args!("transaction seq {}", tx.seq);
        let first = |mut c: Vec<Id>| -> Option<Id> {
            c.sort_unstable();
            c.first().copied()
        };

        for t in &tx.textures {
            if let Some(msg) = texture_entry_error(t) {
                return Err(Error::new(
                    "texture-entry",
                    format!("{w}: texture {}: {msg}", t.id),
                ));
            }
        }
        for m in &tx.meshes {
            if let Some(msg) = mesh_entry_error(&st.meshes[&m.id]) {
                return Err(Error::new(
                    "mesh-entry",
                    format!("{w}: mesh {}: {msg}", m.id),
                ));
            }
        }
        for s in &tx.shaders {
            if (s.status == EntryStatus::Ok) != s.reason.is_none() {
                return Err(Error::new(
                    "shader-entry",
                    format!(
                        "{w}: shader {}: \"reason\" must be null exactly for status \"ok\"",
                        s.id
                    ),
                ));
            }
        }
        for m in &tx.materials {
            if (m.status == EntryStatus::Ok) != m.reason.is_none() {
                return Err(Error::new(
                    "material-entry",
                    format!(
                        "{w}: material {}: \"reason\" must be null exactly for status \"ok\"",
                        m.id
                    ),
                ));
            }
        }
        {
            let mut bad: Vec<Id> = tx
                .materials
                .iter()
                .filter(|m| m.shader.is_some_and(|s| !st.shaders.contains_key(&s)))
                .map(|m| m.id)
                .collect();
            for &s in &r.shaders {
                bad.extend(users(&ix.shader_users, s));
            }
            if let Some(m) = first(bad) {
                let s = st.materials[&m].shader.unwrap_or(0);
                return Err(Error::new(
                    "shader-ref",
                    format!("{w}: material {m} names shader {s}, which has no entry"),
                ));
            }
            let mut bad: Vec<Id> = tx
                .items
                .iter()
                .filter(|i| i.material.is_some_and(|m| !st.materials.contains_key(&m)))
                .map(|i| i.id)
                .collect();
            for &m in &r.materials {
                bad.extend(users(&ix.mat_users, m));
            }
            if let Some(i) = first(bad) {
                let m = st.items[&i].material.unwrap_or(0);
                return Err(Error::new(
                    "material-ref",
                    format!("{w}: item {i} names material {m}, which has no entry"),
                ));
            }
        }
        if ix.root_count != 1 || !st.canvases.get(&1).is_some_and(|c| c.root) {
            return Err(Error::new(
                "root-canvas",
                format!("{w}: expected exactly one canvas with role \"root\" and id 1"),
            ));
        }
        // dangling-parent
        let exists = |p: &Parent| match p.kind {
            ParentKind::Canvas => st.canvases.contains_key(&p.id),
            ParentKind::Item => st.items.contains_key(&p.id),
        };
        let mut bad: Vec<Id> = tx
            .items
            .iter()
            .filter(|i| i.parent.as_ref().is_some_and(|p| !exists(p)))
            .map(|i| i.id)
            .collect();
        for &c in &r.canvases {
            bad.extend(users(&ix.claims, canvas_key(c)));
        }
        for &i in &r.items {
            bad.extend(users(&ix.claims, item_key(i)));
        }
        if let Some(i) = first(bad) {
            let p = st.items[&i].parent.unwrap();
            return Err(Error::new(
                "dangling-parent",
                format!(
                    "{w}: item {i} names parent {}:{}, which does not exist",
                    p.kind.as_str(),
                    p.id
                ),
            ));
        }
        // child-list-mismatch: canvases first, then items, lowest id first.
        let mut keys: Vec<PKey> =
            Vec::with_capacity(tx.canvases.len() + d.items.len() + ix.touched.len());
        keys.extend(tx.canvases.iter().map(|c| canvas_key(c.id)));
        keys.extend(d.items.iter().map(|&(id, _)| item_key(id)));
        keys.extend(&ix.touched);
        sorted_dedup(&mut keys);
        let mut scratch: Vec<Id> = Vec::new();
        for &k in &keys {
            let id = k as Id;
            let declared: &[Id] = if k >> 32 == 0 {
                match st.canvases.get(&id) {
                    Some(c) => &c.items,
                    None => continue,
                }
            } else {
                match st.items.get(&id) {
                    Some(i) => &i.children,
                    None => continue,
                }
            };
            // G7o3: the declared list, sorted, must be the claims (ascending, distinct) exactly:
            // the same count, all claimed, no duplicate; one range walk, no lookup per child.
            scratch.clear();
            scratch.extend_from_slice(declared);
            scratch.sort_unstable();
            let ok = scratch
                .iter()
                .copied()
                .eq(ix.claims.range((k, 0)..=(k, Id::MAX)).map(|&(_, c)| c));
            if !ok {
                let what = if k >> 32 == 0 {
                    format!("canvas {id}'s items[]")
                } else {
                    format!("item {id}'s children[]")
                };
                return Err(Error::new(
                    "child-list-mismatch",
                    format!("{w}: {what} disagrees with items' parent fields"),
                ));
            }
        }
        // parent-cycle: a new cycle runs through an item whose parent changed (or a new item).
        let mut starts: Vec<Id> = d
            .items
            .iter()
            .map(|&(i, _)| i)
            .filter(|i| st.items.contains_key(i))
            .collect();
        starts.sort_unstable();
        if let Some(mut next) = parent_cycle(st, &starts) {
            // A moved item can lead into the cycle from a lower id. On failure repeat
            // the original walk so the error names exactly the same revisited item.
            if !d.moved_items.is_empty() {
                starts.extend(&d.moved_items);
                starts.sort_unstable();
                next = parent_cycle(st, &starts)
                    .expect("a larger starting set still finds the cycle");
            }
            return Err(Error::new(
                "parent-cycle",
                format!("{w}: following parent links revisits item {next}"),
            ));
        }
        // texture-ref
        let mut bad: Vec<Id> = Vec::new();
        for &(i, cmds_changed) in &d.items {
            if !cmds_changed {
                continue;
            }
            if let Some(e) = ix.item.get(&i) {
                if e.tex_ids.iter().any(|t| !st.textures.contains_key(t)) {
                    bad.push(i);
                }
            }
        }
        for &t in &r.textures {
            bad.extend(users(&ix.tex_users, t));
        }
        if let Some(i) = first(bad) {
            let (op, t) = st.items[&i]
                .commands
                .list
                .iter()
                .find_map(|c| {
                    c.tex()
                        .filter(|t| !st.textures.contains_key(t))
                        .map(|t| (c.op(), t))
                })
                .unwrap_or(("?", 0));
            return Err(Error::new(
                "texture-ref",
                format!("{w}: item {i}'s {op} names texture {t}, which has no entry"),
            ));
        }
        let mut bad: Vec<Id> = Vec::new();
        // render-stream.md "Non-root viewports": at /16 a diffuse may also name a viewport or a
        // proxy entry (neither kind exists below /16).
        let diffuse_ok = |t: Id| {
            st.textures.get(&t).is_some_and(|x| {
                matches!(
                    x.kind,
                    TextureKind::Image
                        | TextureKind::Placeholder
                        | TextureKind::Viewport
                        | TextureKind::Proxy
                )
            })
        };
        for t in &tx.textures {
            if let Some(df) = t.canvas.as_ref().and_then(|c| c.diffuse) {
                if !diffuse_ok(df) {
                    bad.push(t.id);
                }
            }
            if t.kind == TextureKind::Canvas {
                bad.extend(users(&ix.diffuse_users, t.id));
            }
        }
        for &t in &r.textures {
            bad.extend(users(&ix.diffuse_users, t));
        }
        if let Some(t) = first(bad) {
            let df = st.textures[&t]
                .canvas
                .as_ref()
                .and_then(|c| c.diffuse)
                .unwrap_or(0);
            return Err(Error::new(
                "texture-ref",
                match st.textures.get(&df) {
                    None => format!("{w}: canvas texture {t}'s diffuse names texture {df}, which has no entry"),
                    Some(x) => format!(
                        "{w}: canvas texture {t}'s diffuse names texture {df}, whose kind is \"{}\" (must be image or placeholder, or at /16 viewport or proxy)",
                        x.kind.as_str()
                    ),
                },
            ));
        }
        if self.session.canvas2d.is_some() {
            self.check_canvas2d_refs()?;
        }
        // mesh-ref
        let mut bad: Vec<Id> = Vec::new();
        for &(i, cmds_changed) in &d.items {
            if !cmds_changed {
                continue;
            }
            if let Some(e) = ix.item.get(&i) {
                if e.meshes.iter().any(|m| !st.meshes.contains_key(m)) {
                    bad.push(i);
                }
            }
        }
        for &m in &r.meshes {
            bad.extend(users(&ix.mesh_users, m));
        }
        if let Some(i) = first(bad) {
            let m = ix.item[&i]
                .meshes
                .iter()
                .copied()
                .find(|m| !st.meshes.contains_key(m))
                .unwrap_or(0);
            return Err(Error::new(
                "mesh-ref",
                format!("{w}: item {i}'s add_mesh names mesh {m}, which has no entry"),
            ));
        }
        // multimesh-ref (/11).
        {
            let mut bad: Vec<Id> = Vec::new();
            for &(i, cmds_changed) in &d.items {
                if !cmds_changed {
                    continue;
                }
                if let Some(e) = ix.item.get(&i) {
                    if e.mms.iter().any(|m| !st.multimeshes.contains_key(m)) {
                        bad.push(i);
                    }
                }
            }
            for &m in &r.multimeshes {
                bad.extend(users(&ix.mm_users, m));
            }
            if let Some(i) = first(bad) {
                let m = ix.item[&i]
                    .mms
                    .iter()
                    .copied()
                    .find(|m| !st.multimeshes.contains_key(m))
                    .unwrap_or(0);
                return Err(Error::new(
                    "multimesh-ref",
                    format!(
                        "{w}: item {i}'s add_multimesh names multimesh {m}, which has no entry"
                    ),
                ));
            }
            // A multimesh's mesh names an entry of the resolved mesh table (any status): the
            // entries this transaction carried, and every entry when a mesh left the table.
            let dangling = |mm: &Multimesh| mm.mesh.filter(|x| !st.meshes.contains_key(x));
            let found = if r.meshes.is_empty() {
                tx.multimeshes
                    .iter()
                    .find_map(|m| dangling(&st.multimeshes[&m.id]).map(|x| (m.id, x)))
            } else {
                st.multimeshes
                    .values()
                    .find_map(|m| dangling(m).map(|x| (m.id, x)))
            };
            if let Some((id, mesh)) = found {
                return Err(Error::new(
                    "multimesh-ref",
                    format!("{w}: multimesh {id} names mesh {mesh}, which has no entry"),
                ));
            }
        }
        // particles-ref (/12): every add_particles names a
        // resolved particles entry (any status); every entry's process material, draw passes and
        // subemitter name resolved entries.
        {
            let mut bad: Vec<Id> = Vec::new();
            for &(i, cmds_changed) in &d.items {
                if !cmds_changed {
                    continue;
                }
                if let Some(e) = ix.item.get(&i) {
                    if e.pts.iter().any(|p| !st.particles.contains_key(p)) {
                        bad.push(i);
                    }
                }
            }
            for &p in &r.particles {
                bad.extend(users(&ix.pt_users, p));
            }
            if let Some(i) = first(bad) {
                let p = ix.item[&i]
                    .pts
                    .iter()
                    .copied()
                    .find(|p| !st.particles.contains_key(p))
                    .unwrap_or(0);
                return Err(Error::new(
                    "particles-ref",
                    format!("{w}: item {i}'s add_particles names particles {p}, which has no entry"),
                ));
            }
            let dangling = |p: &Particles| -> Option<String> {
                if let Some(m) = p.process_material.filter(|x| !st.materials.contains_key(x)) {
                    return Some(format!("process material {m}"));
                }
                if let Some(m) = p
                    .draw_passes
                    .iter()
                    .flatten()
                    .find(|x| !st.meshes.contains_key(x))
                {
                    return Some(format!("draw pass mesh {m}"));
                }
                p.subemitter
                    .filter(|x| !st.particles.contains_key(x))
                    .map(|x| format!("subemitter particles {x}"))
            };
            let whole = !(r.materials.is_empty() && r.meshes.is_empty() && r.particles.is_empty());
            let found = if whole {
                st.particles
                    .values()
                    .find_map(|p| dangling(p).map(|x| (p.id, x)))
            } else {
                tx.particles
                    .iter()
                    .find_map(|p| dangling(&st.particles[&p.id]).map(|x| (p.id, x)))
            };
            if let Some((id, what)) = found {
                return Err(Error::new(
                    "particles-ref",
                    format!("{w}: particles {id} names {what}, which has no entry"),
                ));
            }
        }
        self.check_unsupported()
    }

    /// render-stream.md "Canvas 2D": the textures that maps and `rid` globals name. A map is
    /// re-checked when its canvas texture, the map, or a proxy map's target changed or went.
    fn check_canvas2d_refs(&self) -> Result<(), Error> {
        let (tx, st, ix) = (&self.tx, &self.state, &self.idx);
        let w = std::format_args!("transaction seq {}", tx.seq);
        let plain = |t: &Texture| {
            t.status == EntryStatus::Ok
                && matches!(
                    t.kind,
                    TextureKind::Image | TextureKind::Placeholder | TextureKind::Viewport
                )
        };
        let may_be_map = |id: Id| {
            st.textures.get(&id).is_some_and(|t| {
                plain(t)
                    || (t.kind == TextureKind::Proxy
                        && t.status == EntryStatus::Ok
                        && t.target.and_then(|tg| st.textures.get(&tg)).is_some_and(plain))
            })
        };
        if !st.lights.is_empty() {
            let mut orders = std::collections::HashSet::new();
            for light in st.lights.values() {
                if !st.canvases.contains_key(&light.canvas) {
                    return Err(Error::new("light-ref", format!("{w}: light {} names absent canvas {}", light.id, light.canvas)));
                }
                if !orders.insert(light.order) {
                    return Err(Error::new("light-order", format!("{w}: light order {} is repeated", light.order)));
                }
                if !may_be_map(light.texture) {
                    return Err(Error::new("texture-ref", format!("{w}: light {} names invalid texture {}", light.id, light.texture)));
                }
            }
        }
        let mut check: Vec<Id> = Vec::new();
        let changed = tx.textures.iter().map(|t| t.id);
        for id in changed.chain(self.removed.textures.iter().copied()) {
            check.push(id);
            check.extend(users(&ix.map_users, id));
            for proxy in users(&ix.proxy_users, id) {
                check.extend(users(&ix.map_users, proxy));
            }
        }
        sorted_dedup(&mut check);
        for id in check {
            let Some(maps) = st.textures.get(&id).and_then(|t| t.canvas.as_ref()?.maps) else {
                continue;
            };
            for map in [maps.normal, maps.specular].into_iter().flatten() {
                if !may_be_map(map) {
                    return Err(Error::new(
                        "texture-ref",
                        format!("{w}: canvas texture {id}'s map names texture {map}, which cannot be a map"),
                    ));
                }
            }
        }
        if !tx.globals.is_empty() || !self.removed.textures.is_empty() {
            for g in &st.globals {
                let ParamValue::Tex(t) = g.value else { continue };
                if !st.textures.contains_key(&t) {
                    return Err(Error::new(
                        "texture-ref",
                        format!("{w}: global \"{}\" names texture {t}, which has no entry", g.name),
                    ));
                }
            }
        }
        Ok(())
    }

    /// The declared `unsupported[]` list against the maintained derived entries.
    #[allow(clippy::collapsible_match)]
    fn check_unsupported(&self) -> Result<(), Error> {
        let tx = &self.tx;
        let w = std::format_args!("transaction seq {}", tx.seq);
        let st = &self.state;
        let ix = &self.idx;
        let mm = |d: String| Error::new("unsupported-mismatch", format!("{w}: {d}"));
        let mut last_item: i64 = -1;
        let mut last_op: &[u8] = b"";
        let mut last_reason = "";
        let mut item_level = false;
        let (mut d_ops, mut d_ties, mut d_tex, mut d_mesh, mut d_mat) =
            (0usize, 0usize, 0usize, 0usize, 0usize);
        let mut d_mm = 0usize;
        let mut d_pt = 0usize;
        let mut declared_stack = false;
        let mut declared_snap = false;
        let mut declared_channel = false;
        let mut declared_light_ops = [false; 4];
        // Under `canvas2d` the snap flags are this transaction's, not the session's.
        let snap_declared = tx
            .root_view
            .map_or(self.snap_declared, |v| v.snap_2d != [false; 2]);
        let actual_stack = ix.stack_ties > 0;
        // WB (/11): a patch's null `unsupported` resolves to the base's list, which must still
        // hold for the new state.
        let entries: Box<dyn Iterator<Item = (&str, Option<i64>, &'static str)>> =
            if tx.unsupported_null {
                Box::new(
                    st.unsupported
                        .iter()
                        .map(|u| (&*u.op, u.item.map(|i| i as i64), u.reason)),
                )
            } else {
                Box::new(tx.unsupported.iter().map(|u| (&*u.op, u.item, u.reason)))
            };
        for (op, item, reason) in entries {
            let Some(item) = item else {
                if item_level {
                    return Err(mm(format!(
                        "session-level entry {op} follows an item-level entry"
                    )));
                }
                if reason == "canvas-light" && op != "canvas_light_attach_to_canvas" {
                    return Err(mm(format!(
                        "canvas-light entry names op {op}, expected canvas_light_attach_to_canvas"
                    )));
                }
                if reason == "extra-canvas" {
                    return Err(mm(format!(
                        "extra-canvas entry (op {op}) is never valid at /6 (a canvas attached to the root viewport is supported)"
                    )));
                }
                // render-stream.md "Session record": each `viewport-*`
                // reason has one op; under "viewports":"on" a non-root viewport is captured, so
                // `non-root-viewport` never occurs.
                let viewport_op = match reason {
                    "viewport-3d" => Some("viewport_attach_camera"),
                    "viewport-hdr-2d" => Some("viewport_set_use_hdr_2d"),
                    "viewport-msaa-2d" => Some("viewport_set_msaa_2d"),
                    _ => None,
                };
                if let Some(want) = viewport_op.filter(|&want| op != want) {
                    return Err(mm(format!(
                        "{reason} entry names op {op}, expected {want}"
                    )));
                }
                if reason == "non-root-viewport" && self.viewports_on {
                    return Err(mm(format!(
                        "non-root-viewport entry (op {op}) under \"viewports\":\"on\" (the host captures non-root viewports)"
                    )));
                }
                if let Some(want) = light_unsupported_op(reason) {
                    let index = match reason {
                        "canvas-light-directional" => 0,
                        "canvas-light-shadow" => 1,
                        "canvas-light-texture" => 2,
                        _ => 3,
                    };
                    if op != want || std::mem::replace(&mut declared_light_ops[index], true) {
                        return Err(mm(format!("{reason} entry names wrong or repeated op {op}, expected {want}")));
                    }
                }
                match reason {
                    "canvas-stacking-tie" => {
                        if op != "viewport_set_canvas_stacking" {
                            return Err(mm(format!("canvas-stacking-tie entry names op {op}, expected viewport_set_canvas_stacking")));
                        }
                        if !actual_stack {
                            return Err(mm("canvas-stacking-tie entry does not correspond to two attached canvases sharing (layer, sublayer)".into()));
                        }
                        declared_stack = true;
                    }
                    "canvas-repeat" => {
                        if op != "canvas_set_item_mirroring" && op != "canvas_set_item_repeat" {
                            return Err(mm(format!(
                                "canvas-repeat entry names op {op}, expected canvas_set_item_mirroring or canvas_set_item_repeat"
                            )));
                        }
                    }
                    "canvas-follow-viewport" => {
                        if op != "canvas_set_parent" {
                            return Err(mm(format!("canvas-follow-viewport entry names op {op}, expected canvas_set_parent")));
                        }
                    }
                    "global-canvas-transform" => {
                        if op != "viewport_set_global_canvas_transform" {
                            return Err(mm(format!(
                                "global-canvas-transform entry names op {op}, expected viewport_set_global_canvas_transform"
                            )));
                        }
                    }
                    "snap-2d" => {
                        if op != "viewport_set_snap_2d_transforms_to_pixel"
                            && op != "viewport_set_snap_2d_vertices_to_pixel"
                        {
                            return Err(mm(format!("snap-2d entry names op {op}, expected a viewport_set_snap_2d_*_to_pixel setter")));
                        }
                        if !snap_declared {
                            return Err(mm("snap-2d entry present while no snap_2d flag is set".into()));
                        }
                        declared_snap = true;
                    }
                    "canvas-texture-channel" => {
                        if op != "canvas_texture_set_channel" {
                            return Err(mm(format!(
                                "canvas-texture-channel entry names op {op}, expected canvas_texture_set_channel"
                            )));
                        }
                        if declared_channel {
                            return Err(mm("canvas-texture-channel entry is repeated".into()));
                        }
                        declared_channel = true;
                    }
                    _ => {}
                }
                continue;
            };
            item_level = true;
            let id = u32::try_from(item)
                .ok()
                .filter(|i| st.items.contains_key(i));
            let Some(id) = id else {
                return Err(Error::new(
                    "dangling-parent",
                    format!("{w}: unsupported entry names item {item}, which does not exist"),
                ));
            };
            // One item can fail one op for several reasons: an add_mesh whose mesh and texture
            // are both unsupported has an entry for each.
            let order = item
                .cmp(&last_item)
                .then_with(|| crate::json::js_cmp(op.as_bytes(), last_op))
                .then_with(|| reason.cmp(last_reason));
            if order != std::cmp::Ordering::Greater {
                return Err(mm(format!(
                    "unsupported entry ({item}, {op}, {reason}) is out of order or repeated"
                )));
            }
            last_item = item;
            last_op = op.as_bytes();
            last_reason = reason;
            let x = &ix.item[&id];
            match reason {
                "unsupported-op"
                | "unknown-texture"
                | "canvas-texture-headless"
                | "unknown-mesh"
                | "skinned-geometry"
                | "unknown-multimesh"
                | "unknown-particles" => {
                    let cmds = &st.items[&id].commands.list;
                    let matches = x.ops.iter().any(|&(k, actual)| {
                        actual == reason
                            && matches!(&cmds[k as usize],
                                Command::Unsupported { name, .. } if &**name == op)
                    });
                    if !matches {
                        return Err(mm(format!(
                            "{} entry ({item}, {op}) has no matching command",
                            reason
                        )));
                    }
                    d_ops += 1;
                }
                "draw-index-tie" => {
                    if op != "canvas_item_set_draw_index" {
                        return Err(mm(format!(
                            "draw-index-tie entry for item {item} names op {op}, expected canvas_item_set_draw_index"
                        )));
                    }
                    if !ix.is_tie_item(id) {
                        return Err(mm(format!("draw-index-tie entry for item {item} does not correspond to an actual tie")));
                    }
                    d_ties += 1;
                }
                "unsupported-state" => {
                    if op == "canvas_item_set_material" {
                        return Err(mm(format!(
                            "unsupported-state entry for item {item} names canvas_item_set_material, which /5 decoders reject (superseded by unsupported-material/unknown-material)"
                        )));
                    }
                    if op != "canvas_item_set_material" && op != "canvas_item_attach_skeleton" {
                        return Err(mm(format!(
                            "unsupported-state entry for item {item} names {op}, expected canvas_item_set_material or canvas_item_attach_skeleton"
                        )));
                    }
                }
                "unsupported-texture" => {
                    let m = RS_METHODS.iter().position(|&m| m == op).map(|m| m as u8);
                    if !m.is_some_and(|m| x.tex_unsup.contains(&m)) {
                        return Err(mm(format!(
                            "unsupported-texture entry ({item}, {op}) does not correspond to a command naming an unsupported texture"
                        )));
                    }
                    d_tex += 1;
                }
                "unsupported-mesh" => {
                    if !(op == "canvas_item_add_mesh" && x.mesh_unsup) {
                        return Err(mm(format!(
                            "unsupported-mesh entry ({item}, {op}) does not correspond to an add_mesh naming an unsupported mesh"
                        )));
                    }
                    d_mesh += 1;
                }
                "unsupported-multimesh" => {
                    if !(op == "canvas_item_add_multimesh" && x.mm_unsup) {
                        return Err(mm(format!(
                            "unsupported-multimesh entry ({item}, {op}) does not correspond to an add_multimesh naming an unsupported multimesh"
                        )));
                    }
                    d_mm += 1;
                }
                "unsupported-particles" => {
                    if !(op == "canvas_item_add_particles" && x.pt_unsup) {
                        return Err(mm(format!(
                            "unsupported-particles entry ({item}, {op}) does not correspond to an add_particles naming an unsupported emitter"
                        )));
                    }
                    d_pt += 1;
                }
                "unsupported-material" => {
                    if op != "canvas_item_set_material" {
                        return Err(mm(format!(
                            "unsupported-material entry for item {item} names {op}, expected canvas_item_set_material"
                        )));
                    }
                    if !x.mat_unsup {
                        return Err(mm(format!(
                            "unsupported-material entry ({item}, {op}) does not correspond to an item whose effective material is unsupported"
                        )));
                    }
                    d_mat += 1;
                }
                "unknown-material" => {
                    if op != "canvas_item_set_material" {
                        return Err(mm(format!(
                            "unknown-material entry for item {item} names {op}, expected canvas_item_set_material"
                        )));
                    }
                    if st.items[&id].material.is_some() {
                        return Err(mm(format!("unknown-material entry for item {item}, whose resolved material is non-null")));
                    }
                }
                "param-type" => {
                    if op != "canvas_item_set_instance_shader_parameter" {
                        return Err(mm(format!(
                            "param-type entry for item {item} names {op}, expected canvas_item_set_instance_shader_parameter"
                        )));
                    }
                }
                _ => {}
            }
        }
        if d_ops != ix.n_ops {
            return Err(mm(
                "an unsupported command has no matching unsupported[] entry".into(),
            ));
        }
        if d_ties != ix.tie_groups {
            return Err(mm(
                "items tie on draw_index, but no draw-index-tie entry is declared".into(),
            ));
        }
        if d_tex != ix.n_tex_unsup {
            return Err(mm("a tex-bearing command names an unsupported texture, with no unsupported-texture entry".into()));
        }
        if d_mesh != ix.n_mesh_unsup {
            return Err(mm(
                "an add_mesh command names an unsupported mesh, with no unsupported-mesh entry"
                    .into(),
            ));
        }
        if d_mm != ix.n_mm_unsup {
            return Err(mm(
                "an add_multimesh command names an unsupported multimesh, with no unsupported-multimesh entry"
                    .into(),
            ));
        }
        if d_pt != ix.n_pt_unsup {
            return Err(mm(
                "an add_particles command names an unsupported emitter, with no unsupported-particles entry"
                    .into(),
            ));
        }
        if d_mat != ix.n_mat_unsup {
            return Err(mm(
                "an item's effective material is unsupported, with no unsupported-material entry"
                    .into(),
            ));
        }
        if actual_stack && !declared_stack {
            return Err(mm(
                "two attached canvases share (layer, sublayer), but no canvas-stacking-tie entry is declared".into(),
            ));
        }
        if snap_declared && !declared_snap {
            return Err(mm("a snap_2d flag is set, but this transaction has no snap-2d entry".into()));
        }
        Ok(())
    }

    /// texture-version / mesh-version / shader-version / material-version.
    pub(super) fn check_versions(&self, offset: usize) -> Result<(), Error> {
        let tx = &self.tx;
        let st = &self.state;
        let e = |code: &'static str, what: &str, id: Id| {
            Error::new(
                code,
                format!("record at offset {offset}: {what} {id}'s version/content is inconsistent with its earlier entry"),
            )
        };
        for t in &tx.textures {
            if let Some(p) = self.last_texture.get(&t.id) {
                let regressed = t.version < p.version
                    || (t.version == p.version
                        && !texture_states_equal(p, t)
                        && !variants_only_grew(p, t)
                        && (p.status == EntryStatus::Freed || t.status != EntryStatus::Freed));
                if regressed {
                    return Err(e("texture-version", "texture", t.id));
                }
            }
        }
        for m in &tx.meshes {
            let cur = &st.meshes[&m.id];
            if let Some(p) = self.last_mesh.get(&m.id) {
                let regressed = cur.version < p.version
                    || (cur.version == p.version
                        && !mesh_states_equal(p, cur)
                        && (p.status == EntryStatus::Freed || cur.status != EntryStatus::Freed));
                if regressed {
                    return Err(e("mesh-version", "mesh", m.id));
                }
            }
        }
        // PM1: the floats' half of `multimesh-version` (the JSON half ran before resolving): at an
        // unmoved version the custom AABB and the buffer's digest are the earlier entry's.
        for m in &tx.multimeshes {
            if let Some(p) = self.last_multimesh.get(&m.id) {
                let cur = &st.multimeshes[&m.id];
                if cur.version == p.version && !mm_floats_equal(p, cur) {
                    return Err(Error::new(
                        "multimesh-version",
                        format!("record at offset {offset}: multimesh {}'s custom AABB or buffer changed, but its version {} did not move", m.id, cur.version),
                    ));
                }
            }
        }
        // PM5: the floats' half of `particles-version`: at an
        // unmoved version every float is the earlier entry's, by bit pattern.
        for p in &tx.particles {
            if let Some(q) = self.last_particles.get(&p.id) {
                let cur = &st.particles[&p.id];
                if cur.version == q.version && !pt_floats_equal(q, cur) {
                    return Err(Error::new(
                        "particles-version",
                        format!("record at offset {offset}: particles {}'s floats changed, but its version {} did not move", p.id, cur.version),
                    ));
                }
            }
        }
        for s in &tx.shaders {
            if let Some(p) = self.last_shader.get(&s.id) {
                if s.version < p.version || (s.version == p.version && !shader_states_equal(p, s)) {
                    return Err(e("shader-version", "shader", s.id));
                }
            }
        }
        for m in &tx.materials {
            let cur = &st.materials[&m.id];
            if let Some(p) = self.last_material.get(&m.id) {
                if cur.version < p.version
                    || (cur.version == p.version && !material_states_equal(p, cur))
                {
                    return Err(e("material-version", "material", m.id));
                }
            }
        }
        Ok(())
    }
}

/// The first revisited item when following parents from the ascending starting ids.
fn parent_cycle(st: &ResolvedState, starts: &[Id]) -> Option<Id> {
    let mut ok_set: std::collections::HashSet<Id, BuildHasherDefault<IdHasher>> =
        Default::default();
    let mut path: Vec<Id> = Vec::new();
    for &start in starts {
        path.clear();
        let mut cur = start;
        loop {
            if ok_set.contains(&cur) {
                break;
            }
            path.push(cur);
            let next = match st.items[&cur].parent {
                Some(Parent {
                    kind: ParentKind::Item,
                    id,
                }) if st.items.contains_key(&id) => id,
                _ => break,
            };
            if path.contains(&next) || path.len() > st.items.len() {
                return Some(next);
            }
            cur = next;
        }
        ok_set.extend(path.iter().copied());
    }
    None
}

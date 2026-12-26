//! Read-only single-item cover and paint-order proofs over resolved state.
//! These use the same lowering and per-draw opacity proof as the assembled cover walk.

use super::*;
use crate::state::Command;
use gsw_canvas_draw_list::cover::{draw_claim, CoverFacts, PxRect};

/// A root-to-leaf item chain and its canvas. Missing links and cycles are unproven.
fn chain(st: &ResolvedState, id: Id) -> Option<(&Canvas, Vec<&Item>)> {
    let mut path = Vec::new();
    let mut it = st.items.get(&id)?;
    // A valid chain cannot visit more items than the state holds.
    for _ in 0..st.items.len() {
        path.push(it);
        let parent = it.parent?;
        match parent.kind {
            ParentKind::Item => it = st.items.get(&parent.id)?,
            ParentKind::Canvas => {
                let canvas = st.canvases.get(&parent.id)?;
                path.reverse();
                return Some((canvas, path));
            }
        }
    }
    None
}

fn material(path: &[&Item]) -> Option<Id> {
    let mut owner = None;
    for (i, it) in path.iter().enumerate() {
        if i == 0 || !it.use_parent_material {
            owner = it.material;
        }
    }
    owner
}

/// Parameters-only playback cannot reconstruct the output of a withheld full-screen
/// effect. Keep its item and children, but omit the opaque input quad's plain fallback.
/// Index local candidates by item delta. Recheck their chains even on resource-only
/// updates because the effective shader, transform or opacity can change independently.
#[derive(Default)]
pub struct WithheldFills {
    initialized: bool,
    candidates: HashSet<Id>,
    omitted: HashSet<Id>,
}

impl WithheldFills {
    pub fn contains(&self, id: Id) -> bool {
        self.omitted.contains(&id)
    }

    /// Return only ids whose retained draw decisions changed.
    pub fn update(
        &mut self,
        st: &ResolvedState,
        full: bool,
        touched: impl Iterator<Item = Id>,
        size: [u32; 2],
        global: Xform,
    ) -> Vec<Id> {
        let candidate = |it: &Item| {
            (it.material.is_some() || it.use_parent_material)
                && matches!(it.commands.list.as_slice(),
                    [Command::Rect { aa: false, color, .. }] if color[3] == 1.0)
        };
        if full || !self.initialized {
            self.candidates.clear();
            self.candidates.extend(st.items.values().filter(|it| candidate(it)).map(|it| it.id));
            self.initialized = true;
        } else {
            for id in touched {
                if st.items.get(&id).is_some_and(candidate) {
                    self.candidates.insert(id);
                } else {
                    self.candidates.remove(&id);
                }
            }
        }
        let mut changed = Vec::new();
        self.omitted.retain(|id| {
            let keep = self.candidates.contains(id);
            if !keep { changed.push(*id); }
            keep
        });
        for &id in &self.candidates {
            let omit = withheld_fill(st, id, size, global);
            let flipped = if omit { self.omitted.insert(id) } else { self.omitted.remove(&id) };
            if flipped {
                changed.push(id);
            }
        }
        changed
    }
}

fn withheld_fill(st: &ResolvedState, id: Id, [w, h]: [u32; 2], global: Xform) -> bool {
    use crate::state::ShaderMode;
    let Some((canvas, path)) = chain(st, id) else { return false };
    let Some(mat) = material(&path).and_then(|mid| st.materials.get(&mid)) else { return false };
    let Some(shader) = mat.shader.and_then(|sid| st.shaders.get(&sid)) else { return false };
    if mat.status != EntryStatus::Ok || shader.status != EntryStatus::Ok
        || shader.mode != Some(ShaderMode::CanvasItem) || shader.builtin.is_some()
        || !(shader.source == Some(ShaderSource::Withheld)
            || (shader.source.is_none() && st.withheld_shaders.contains(&shader.id)))
        || !canvas.attached || canvas.modulate[3] != 1.0 || w == 0 || h == 0
    {
        return false;
    }
    let it = path[path.len() - 1];
    let [Command::Rect { rect, .. }] = it.commands.list.as_slice() else { return false };
    if it.self_modulate[3] != 1.0 || rect[2] <= 0.0 || rect[3] <= 0.0 {
        return false;
    }
    let mut xf = geom::mul(&global, &canvas.xform);
    for node in path {
        if node.clip || node.canvas_group.is_some() || node.modulate[3] != 1.0 {
            return false;
        }
        if !it.use_identity_transform {
            xf = geom::mul(&xf, &node.xform);
        }
    }
    // A rotated or sheared bounding box can cover the target while missing corners.
    if xf[1] != 0.0 || xf[2] != 0.0 || !xf.iter().all(|v| v.is_finite()) {
        return false;
    }
    let [x, y, width, height] = geom::xform_rect(&xf, rect);
    x <= 0.0 && y <= 0.0 && x + width >= w as f32 && y + height >= h as f32
}

fn cover_context<'a>(st: &'a ResolvedState, id: Id, viewport: [i32; 4], cull_mask: u32)
    -> Option<(&'a Canvas, Vec<&'a Item>, [f32; 6], [f32; 4], MaterialEff)>
{
    let (canvas, path) = chain(st, id)?;
    if !canvas.attached || viewport[2] <= 0 || viewport[3] <= 0
        || path.iter().any(|it| !it.visible || it.visibility_layer & cull_mask == 0
            || it.canvas_group.is_some()
            || it.copy_to_backbuffer.is_some() || it.clip)
    {
        return None;
    }
    let owner = material(&path);
    // Without the executor's compiled-program state, custom code cannot prove builtin cover.
    // This also excludes particles_animation's program-dependent vertex stage.
    if owner.and_then(|mid| st.materials.get(&mid))
        .and_then(|m| m.shader).and_then(|sid| st.shaders.get(&sid))
        .is_some_and(|s| s.builtin.as_ref().is_none_or(|b| b.particles_animation))
    {
        return None;
    }
    let (eff, _) = resolve_material(st, owner, &ApplySabotage::default(),
        &HashMap::default(), &HashSet::default(), &HashSet::default());
    if eff.skip || eff.light_only || eff.program.is_some() {
        return None;
    }
    let mut xform = canvas.xform;
    let mut modulate = WHITE;
    for it in &path {
        xform = geom::mul(&xform, &it.xform);
        modulate = mul4(it.modulate, modulate);
        if modulate[3] < 0.007 { return None }
    }
    let it = path[path.len() - 1];
    let draw_xform = if it.use_identity_transform { canvas.xform } else { xform };
    let modulate = mul4(mul4(modulate, it.self_modulate),
        if eff.unshaded { WHITE } else { canvas.modulate });
    Some((canvas, path, draw_xform, modulate, eff))
}

/// Cheap cover candidate check, sharing the final proof's chain and material checks.
/// The bounds are a conservative screen envelope; unknown geometry uses the viewport.
/// No triangles or opacity tables are built here.
pub fn cover_candidate(st: &ResolvedState, id: Id, viewport: [i32; 4], cull_mask: u32)
    -> Option<(Id, PxRect)>
{
    let (canvas, _, _, _, _) = cover_context(st, id, viewport, cull_mask)?;
    Some((canvas.id, item_bounds(st, id, viewport)?.1))
}

/// A conservative local admission check for the native candidate cache. It never follows
/// parents or lowers commands; passing still requires the complete shared cover proof.
pub fn local_cover_candidate(st: &ResolvedState, it: &Item) -> bool {
    if !it.visible || it.modulate[3] < 1.0 || it.self_modulate[3] < 1.0
        || it.clip || it.canvas_group.is_some() || it.copy_to_backbuffer.is_some()
        || it.commands.list.is_empty()
    { return false; }
    if it.material.and_then(|m| st.materials.get(&m))
        .and_then(|m| m.shader).and_then(|s| st.shaders.get(&s))
        .is_some_and(|s| s.builtin.as_ref().is_none_or(|b| b.particles_animation))
    { return false; }
    let mut draws = false;
    for cmd in &it.commands.list {
        match cmd {
            Command::Rect { aa: false, .. } | Command::TextureRect { .. }
                | Command::TextureRectRegion { .. } | Command::NinePatch { .. }
                | Command::Polygon { .. } | Command::TriangleArray { .. }
                | Command::Mesh { .. } => { draws = true; }
            Command::SetTransform { .. } | Command::ClipIgnore { .. } => {}
            _ => return false,
        }
    }
    draws
}

/// Whether a local edit can introduce a screen reader. An inherited material needs the
/// normal chain check; items with no own or inherited material cannot become readers.
pub fn local_reader_candidate(st: &ResolvedState, it: &Item) -> bool {
    it.use_parent_material || it.material.and_then(|m| st.materials.get(&m))
        .and_then(|m| m.shader).and_then(|s| st.shaders.get(&s))
        .is_some_and(|s| s.uses.contains(&ShaderUse::ScreenTexture))
}

/// Conservative viewport-clipped pixel bounds without lowering. Unknown command geometry or
/// a custom vertex program can reach the whole viewport. A custom cull rect is not a draw clip.
pub fn item_bounds(st: &ResolvedState, id: Id, viewport: [i32; 4]) -> Option<(Id, PxRect)> {
    let (canvas, path) = chain(st, id)?;
    let vp = PxRect::xywh(viewport);
    let it = *path.last()?;
    if material(&path).and_then(|m| st.materials.get(&m))
        .and_then(|m| m.shader).and_then(|s| st.shaders.get(&s))
        .is_some_and(|s| s.builtin.is_none()) {
        return Some((canvas.id, vp));
    }
    let mut x = canvas.xform;
    for item in &path { x = geom::mul(&x, &item.xform); }
    if it.use_identity_transform { x = canvas.xform; }
    let mut command_x = geom::IDENTITY;
    let mut bounds: Option<Rect> = None;
    for cmd in &it.commands.list {
        let r = match cmd {
            Command::SetTransform { transform } => { command_x = *transform; continue; }
            Command::ClipIgnore { .. } => continue,
            Command::Rect { rect, aa: false, .. } => *rect,
            Command::TextureRect { rect, transpose, .. } => {
                let mut r = [rect[0], rect[1], rect[2].abs(), rect[3].abs()];
                if *transpose { r.swap(2, 3); }
                r
            }
            // Region clipping only shrinks the destination rectangle.
            Command::TextureRectRegion { rect, transpose, .. } => {
                let mut r = [rect[0], rect[1], rect[2].abs(), rect[3].abs()];
                if *transpose { r.swap(2, 3); }
                r
            }
            Command::MsdfTextureRectRegion { rect, .. } =>
                [rect[0], rect[1], rect[2].abs(), rect[3].abs()],
            _ => return Some((canvas.id, vp)),
        };
        let r = geom::xform_rect(&geom::mul(&x, &command_x), &r);
        if r.iter().any(|v| !v.is_finite() || v.abs() > gsw_canvas_draw_list::cover::FAR as f32) {
            return Some((canvas.id, vp));
        }
        bounds = Some(bounds.map_or(r, |b| geom::merge(&b, &r)));
    }
    let b = bounds.unwrap_or([0.0; 4]);
    let m = gsw_canvas_draw_list::cover::MARGIN as f32;
    let rect = if bounds.is_none() { PxRect::EMPTY } else { PxRect {
        x0: (b[0] - m - 0.5).ceil() as i32,
        y0: (b[1] - m - 0.5).ceil() as i32,
        x1: (b[0] + b[2] + m - 0.5).ceil() as i32,
        y1: (b[1] + b[3] + m - 0.5).ceil() as i32,
    }};
    Some((canvas.id, rect.intersect(&vp)))
}

/// Rectangles `[x0, x1) × [y0, y1)` this item's draws opaquely overwrite on the root
/// viewport `[x, y, width, height]`. An unsupported chain or material proves nothing.
/// `cull_mask` is the root viewport's `canvas_cull_mask`.
/// Texture facts use the resolved diffuse/proxy texture IDs, as the assembled list does.
pub fn item_claims(
    st: &ResolvedState,
    id: Id,
    tables: &dyn lower::Tables,
    facts: &impl CoverFacts,
    viewport: [i32; 4],
    cull_mask: u32,
) -> Vec<PxRect> {
    let Some((_, path, draw_xform, modulate, eff)) = cover_context(st, id, viewport, cull_mask)
        else { return Vec::new() };
    let it = path[path.len() - 1];
    let lowered = lower::lower(&it.commands, tables);
    let bounds = geom::xform_rect(&draw_xform,
        &if it.custom_rect { it.custom_rect_rect } else { lowered.rect });
    if !geom::intersects_inclusive(&viewport.map(|v| v as f32), &bounds) {
        return Vec::new();
    }
    let Some(width) = viewport[0].checked_add(viewport[2]) else { return Vec::new() };
    let Some(height) = viewport[1].checked_add(viewport[3]) else { return Vec::new() };
    let mut list = DrawList::new(Target {
        width: width.max(0) as u32,
        height: height.max(0) as u32,
        opaque: true,
        ..Target::default()
    });
    list.items.push(Row { xform: draw_xform, modulate, ..Row::default() });
    list.vertices = lowered.verts;
    for v in &mut list.vertices { v.item = 0; }
    list.indices = lowered.idx;
    let filter = if it.texture_filter == Filter::Default {
        st.default_texture_filter
    } else { it.texture_filter };
    let repeat = if it.texture_repeat == Repeat::Default {
        st.default_texture_repeat
    } else { it.texture_repeat };
    for ld in lowered.draws {
        let (texture, filter, repeat) = match ld.tex {
            TexRef::White | TexRef::CanvasWhite(_) => (WHITE_TEXTURE, filter, repeat),
            TexRef::Preview { gpu, .. } => (gpu, Filter::Linear, repeat),
            TexRef::Wire(tid) => match st.textures.get(&tid) {
                Some(t) if t.kind == TextureKind::Canvas => {
                    let ct = t.canvas.as_ref();
                    let diffuse = ct.and_then(|c| c.diffuse).unwrap_or(0);
                    let cf = ct.map_or(Filter::Default, |c| c.filter);
                    let cr = ct.map_or(Repeat::Default, |c| c.repeat);
                    (proxy_hop(st, diffuse),
                        if cf == Filter::Default { filter } else { cf },
                        if cr == Repeat::Default { repeat } else { cr })
                }
                _ => (proxy_hop(st, tid), filter, repeat),
            },
        };
        list.draws.push(Draw {
            first_index: ld.first_index,
            index_count: ld.index_count,
            texture,
            // Only the native receiver asks, and it samples level 0.
            sampler: sampler_bits(filter, repeat, ld.force_repeat, None),
            blend: eff.blend as u32,
            program: BUILTIN_PROGRAM,
            scissor: viewport,
            flags: DRAW_SCISSOR | if ld.msdf.is_some() { DRAW_MSDF } else { 0 }
                | if ld.instanced.is_some() { DRAW_INSTANCED } else { 0 }
                | if texture == WHITE_TEXTURE { DRAW_UNTEXTURED } else { 0 },
            msdf: ld.msdf.unwrap_or([0.0; 2]),
            ..Draw::default()
        });
    }
    (0..list.draws.len())
        .filter_map(|d| draw_claim(&list, d, facts, 0).map(|(r, _)| r))
        .collect()
}

/// Whether `a` paints strictly after `b` in the walk's same-canvas z/DFS order.
/// Missing links, cycles and canvas-group emission are unproven.
pub fn paints_after(st: &ResolvedState, a: Id, b: Id) -> Option<bool> {
    let (ca, pa) = chain(st, a)?;
    let (cb, pb) = chain(st, b)?;
    if ca.id != cb.id || pa.iter().chain(&pb).any(|it| it.canvas_group.is_some()) {
        return None;
    }
    let z = |path: &[&Item]| path.iter().fold(0, |z, it| absolute_z(z, it));
    let (za, zb) = (z(&pa), z(&pb));
    if za != zb { return Some(za > zb) }
    let common = pa.iter().zip(&pb).take_while(|(a, b)| a.id == b.id).count();
    match (pa.get(common), pb.get(common)) {
        (None, None) => Some(false),
        (None, Some(child)) => Some(child.behind),
        (Some(child), None) => Some(!child.behind),
        (Some(a), Some(b)) => {
            // Canvas roots have no parent draw: the walk emits them by draw_index alone.
            if common > 0 && a.behind != b.behind { return Some(!a.behind) }
            if a.draw_index != b.draw_index { return Some(a.draw_index > b.draw_index) }
            let siblings = if common == 0 { &ca.items } else { &pa[common - 1].children };
            Some(siblings.iter().position(|id| *id == a.id)?
                > siblings.iter().position(|id| *id == b.id)?)
        }
    }
}

/// Whether the inherited effective material's shader declares a screen-texture read.
pub fn screen_reader(st: &ResolvedState, id: Id) -> bool {
    let Some((_, path)) = chain(st, id) else { return false };
    material(&path).and_then(|mid| st.materials.get(&mid))
        .and_then(|m| m.shader).and_then(|sid| st.shaders.get(&sid))
        .is_some_and(|s| s.uses.contains(&ShaderUse::ScreenTexture))
}

/// Canvas of an explicit full back-buffer copy that survives visibility, layer and alpha culling.
/// Grouped or clipped copies are unproven reset boundaries. A region copy leaves the rest of the
/// buffer unchanged while disabling the automatic full copy, so it cannot terminate reuse.
pub fn copy_canvas(st: &ResolvedState, id: Id, cull_mask: u32) -> Option<Id> {
    let (canvas, path) = chain(st, id)?;
    if !canvas.attached || path.last()?.copy_to_backbuffer != Some([0.0; 4])
        || path.iter().any(|it| !it.visible || it.visibility_layer & cull_mask == 0
            || it.canvas_group.is_some() || it.clip) { return None; }
    let mut modulate = WHITE;
    for it in path {
        modulate = mul4(it.modulate, modulate);
        if modulate[3] < 0.007 { return None; }
    }
    Some(canvas.id)
}

#[cfg(test)]
#[allow(dead_code, unused_imports)]
mod local_tests {
    use super::*;
    use crate as fixture_core;
    include!("ablation_fixture.rs");

    #[test]
    fn local_admission_needs_no_chain_and_rejects_unsupported_items() {
        let mut st = state_with(vec![item(10, ON_ROOT,
            rect_cmds([0.0, 0.0, 64.0, 32.0], WHITE))]);
        let mut it = st.items.remove(&10).unwrap();
        it.parent = Some(Parent { kind: ParentKind::Item, id: 999 });
        assert!(local_cover_candidate(&st, &it));
        st.items.insert(10, it.clone());
        assert!(cover_candidate(&st, 10, [0, 0, 64, 32], u32::MAX).is_none());
        for cmd in [
            Command::MsdfTextureRectRegion { tex: None, outline: 0, rect: [0.0; 4],
                src: [0.0; 4], modulate: WHITE, px_range: 1.0, scale: 1.0 },
            Command::Particles { particles: 1, tex: None },
            Command::Multimesh { multimesh: 1, tex: None },
            Command::Primitive { tex: None, points: Span::default(),
                colors: Span::default(), uvs: Span::default() },
        ] {
            it.commands.list = vec![cmd];
            assert!(!local_cover_candidate(&st, &it));
        }
        it.commands = rect_cmds([0.0, 0.0, 64.0, 32.0], WHITE);
        it.modulate[3] = 0.5;
        assert!(!local_cover_candidate(&st, &it));
        it.modulate = WHITE; it.self_modulate[3] = 0.5;
        assert!(!local_cover_candidate(&st, &it));
        it.self_modulate = WHITE; it.commands = Commands::default();
        assert!(!local_cover_candidate(&st, &it));
    }
}

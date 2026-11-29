//! Read-only single-item cover and paint-order proofs over resolved state.
//! These use the same lowering and per-draw opacity proof as the assembled cover walk.

use super::*;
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
    let Some((canvas, path)) = chain(st, id) else { return Vec::new() };
    if !canvas.attached || viewport[2] <= 0 || viewport[3] <= 0
        || path.iter().any(|it| !it.visible || it.visibility_layer & cull_mask == 0
            || it.canvas_group.is_some()
            || it.copy_to_backbuffer.is_some() || it.clip)
    {
        return Vec::new();
    }
    let owner = material(&path);
    // Without the executor's compiled-program state, custom code cannot prove builtin cover.
    // This also excludes particles_animation's program-dependent vertex stage.
    if owner.and_then(|mid| st.materials.get(&mid))
        .and_then(|m| m.shader).and_then(|sid| st.shaders.get(&sid))
        .is_some_and(|s| s.builtin.as_ref().is_none_or(|b| b.particles_animation))
    {
        return Vec::new();
    }
    let (eff, _) = resolve_material(st, owner, &ApplySabotage::default(),
        &HashMap::default(), &HashSet::default(), &HashSet::default());
    if eff.skip || eff.light_only || eff.program.is_some() {
        return Vec::new();
    }
    let mut xform = canvas.xform;
    let mut modulate = WHITE;
    for it in &path {
        xform = geom::mul(&xform, &it.xform);
        modulate = mul4(it.modulate, modulate);
        if modulate[3] < 0.007 { return Vec::new() }
    }
    let it = path[path.len() - 1];
    let draw_xform = if it.use_identity_transform { canvas.xform } else { xform };
    let modulate = mul4(mul4(modulate, it.self_modulate),
        if eff.unshaded { WHITE } else { canvas.modulate });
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
            TexRef::White => (WHITE_TEXTURE, filter, repeat),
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
            sampler: sampler_bits(filter, repeat, ld.force_repeat),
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

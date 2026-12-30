use super::occlusion::{item_claims, paints_after, screen_reader};
use super::*;
use crate::state::*;
use gsw_canvas_draw_list::cover::{CoverFacts, ProgramFacts, PxRect};
use gsw_canvas_draw_list::opacity::Opacity;

struct NoTextures;
impl CoverFacts for NoTextures {
    fn opacity(&self, _: u32) -> Option<&Opacity> { None }
    fn program(&self, _: u32) -> ProgramFacts { ProgramFacts::UNKNOWN }
}
impl lower::Tables for NoTextures {
    fn texture_draw(&self, _: Id) -> lower::TexDraw { lower::TexDraw::Skip }
    fn mesh(&self, _: Id) -> Option<(Vec<&MeshGeometry>, Rect)> { None }
}

fn item(id: Id, parent: Parent) -> Item {
    Item {
        id, origin: Origin::Created, parent: Some(parent), children: Vec::new(),
        visible: true, draw_index: id as i64, z_index: 0, z_relative: true,
        behind: false, clip: false, custom_rect: false, visibility_layer: 1,
        texture_filter: Filter::Default, texture_repeat: Repeat::Default,
        material: None, use_parent_material: false, instance_params: Vec::new(),
        canvas_group: None, copy_to_backbuffer: None, use_identity_transform: false,
        skeleton: None,
        light_mask: 1,
        content_version: 1, xform: geom::IDENTITY, modulate: WHITE, self_modulate: WHITE,
        custom_rect_rect: [0.0; 4],
        commands: Commands {
            list: vec![Command::Rect { aa: false, rect: [8.0, 4.0, 32.0, 16.0], color: WHITE }],
            ..Commands::default()
        },
    }
}

fn state() -> ResolvedState {
    let mut st = ResolvedState::empty(20);
    st.canvases.insert(1, Canvas {
        id: 1, origin: Origin::RootQuery, root: true, attached: true,
        layer: 0, sublayer: 0, items: vec![10, 30], xform: geom::IDENTITY, modulate: WHITE,
    });
    let mut parent = item(10, Parent { kind: ParentKind::Canvas, id: 1 });
    parent.children.push(20);
    st.items.insert(10, parent);
    st.items.insert(20, item(20, Parent { kind: ParentKind::Item, id: 10 }));
    st.items.insert(30, item(30, Parent { kind: ParentKind::Canvas, id: 1 }));
    st
}

fn claims(st: &ResolvedState, id: Id) -> Vec<PxRect> {
    item_claims(st, id, &NoTextures, &NoTextures, [0, 0, 64, 32], u32::MAX)
}

fn builtin(st: &mut ResolvedState, blend_mode: BlendMode, light_mode: LightMode) {
    st.shaders.insert(2, Shader {
        id: 2, origin: Origin::Created, status: EntryStatus::Ok, reason: None,
        version: 1, mode: Some(ShaderMode::CanvasItem), source: None, hash: None,
        payload_bytes: 0, builtin: Some(Builtin { blend_mode, light_mode, particles_animation: false }),
        process: None, uses: Vec::new(), default_textures: Vec::new(),
    });
    st.materials.insert(3, Material {
        id: 3, origin: Origin::Created, status: EntryStatus::Ok, reason: None,
        version: 1, shader: Some(2), params: Vec::new(),
    });
    st.items.get_mut(&20).unwrap().material = Some(3);
}

#[test]
fn opaque_rect_and_composed_transform_claim_their_screen_rect() {
    let mut st = state();
    assert_eq!(claims(&st, 20), [PxRect::xywh([8, 4, 32, 16])]);
    st.canvases.get_mut(&1).unwrap().xform[4] = 2.0;
    st.items.get_mut(&10).unwrap().xform[4] = 3.0;
    st.items.get_mut(&20).unwrap().xform[5] = 5.0;
    assert_eq!(claims(&st, 20), [PxRect::xywh([13, 9, 32, 16])]);
    st.items.get_mut(&20).unwrap().use_identity_transform = true;
    assert_eq!(claims(&st, 20), [PxRect::xywh([10, 4, 32, 16])]);
    assert_eq!(item_claims(&st, 20, &NoTextures, &NoTextures, [12, 6, 20, 10], u32::MAX),
        [PxRect::xywh([12, 6, 20, 10])]);
}

#[test]
fn alpha_anywhere_in_the_effective_chain_refuses_cover() {
    for node in [0, 10, 20, 21] {
        let mut st = state();
        match node {
            0 => st.canvases.get_mut(&1).unwrap().modulate[3] = 0.5,
            21 => st.items.get_mut(&20).unwrap().self_modulate[3] = 0.5,
            id => st.items.get_mut(&id).unwrap().modulate[3] = 0.5,
        }
        assert!(claims(&st, 20).is_empty(), "alpha at {node}");
    }
    let mut st = state();
    st.items.get_mut(&10).unwrap().self_modulate[3] = 0.5;
    assert!(!claims(&st, 20).is_empty(), "ancestor self_modulate is local");
}

#[test]
fn builtin_mix_claims_but_custom_and_noncover_blends_do_not() {
    let mut st = state();
    builtin(&mut st, BlendMode::Mix, LightMode::Normal);
    assert!(!claims(&st, 20).is_empty());
    st.shaders.get_mut(&2).unwrap().builtin = None;
    assert!(claims(&st, 20).is_empty());
    for blend in [BlendMode::Add, BlendMode::Sub, BlendMode::Mul] {
        builtin(&mut st, blend, LightMode::Normal);
        assert!(claims(&st, 20).is_empty());
    }
    builtin(&mut st, BlendMode::PremulAlpha, LightMode::Normal);
    assert!(!claims(&st, 20).is_empty());
    builtin(&mut st, BlendMode::Mix, LightMode::LightOnly);
    assert!(claims(&st, 20).is_empty());
    builtin(&mut st, BlendMode::Mix, LightMode::Unshaded);
    st.canvases.get_mut(&1).unwrap().modulate[3] = 0.5;
    assert!(!claims(&st, 20).is_empty(), "unshaded omits canvas modulate");
}

#[test]
fn visibility_clips_groups_and_copies_make_the_chain_unproven() {
    for id in [10, 20] {
        for mode in 0..4 {
            let mut st = state();
            let it = st.items.get_mut(&id).unwrap();
            match mode {
                0 => it.visible = false,
                1 => it.clip = true,
                2 => it.copy_to_backbuffer = Some([0.0; 4]),
                _ => it.canvas_group = Some(CanvasGroup {
                    mode: CanvasGroupMode::ClipOnly, clear_margin: 0.0,
                    fit_empty: false, fit_margin: 0.0, blur_mipmaps: false,
                }),
            }
            assert!(claims(&st, 20).is_empty(), "id={id} mode={mode}");
        }
    }
}

#[test]
fn visibility_layers_match_the_full_walk_cull_mask() {
    for (id, layer, cull_mask, paints) in [
        (20, 0, u32::MAX, false),
        (10, 0, u32::MAX, false),
        (20, 0b10, 0b01, false),
        (20, 0b10, 0b11, true),
        (10, 0b10, 0b01, false),
    ] {
        let mut st = state();
        st.items.get_mut(&id).unwrap().visibility_layer = layer;
        let mut a = Applier::new(Viewport { width: 64, height: 32, clear: WHITE,
            global_xform: geom::IDENTITY, cull_mask, format: Format::Rgba8 });
        a.cover_walk = false;
        a.apply(&st, &TxDelta { full: true, ..TxDelta::default() }, &PayloadStore::default());
        let row = a.items.get(&20).unwrap().row;
        let assembled = a.list.draws.iter().any(|draw| {
            let start = draw.first_index as usize;
            let end = start + draw.index_count as usize;
            a.list.indices[start..end].iter()
                .any(|&index| a.list.vertices[index as usize].item == row)
        });
        assert_eq!(assembled, paints, "walk: item {id} layer {layer:b}, mask {cull_mask:b}");
        let actual = item_claims(&st, 20, &NoTextures, &NoTextures,
            [0, 0, 64, 32], cull_mask);
        let expected = if paints { vec![PxRect::xywh([8, 4, 32, 16])] } else { Vec::new() };
        assert_eq!(actual, expected, "proof: item {id} layer {layer:b}, mask {cull_mask:b}");
    }
}

#[test]
fn inherited_material_decides_cover_and_screen_reads() {
    let mut st = state();
    builtin(&mut st, BlendMode::Mix, LightMode::Normal);
    st.items.get_mut(&20).unwrap().material = None;
    st.items.get_mut(&10).unwrap().material = Some(3);
    st.shaders.get_mut(&2).unwrap().builtin = None;
    st.shaders.get_mut(&2).unwrap().uses.push(ShaderUse::ScreenTexture);
    assert!(!screen_reader(&st, 20));
    assert!(!claims(&st, 20).is_empty());
    st.items.get_mut(&20).unwrap().use_parent_material = true;
    assert!(screen_reader(&st, 20));
    assert!(claims(&st, 20).is_empty());
    st.items.get_mut(&10).unwrap().material = None;
    st.items.get_mut(&20).unwrap().material = Some(3);
    assert!(!screen_reader(&st, 20), "inherits even the parent's null material");
}

fn assert_matches_walk(st: &ResolvedState) {
    let mut a = Applier::new(Viewport { width: 64, height: 32, clear: WHITE,
        global_xform: geom::IDENTITY, cull_mask: u32::MAX, format: Format::Rgba8 });
    a.cover_walk = false;
    a.apply(st, &TxDelta { full: true, ..TxDelta::default() }, &PayloadStore::default());
    let order: Vec<_> = a.paint_order().iter().map(|(id, _, _)| *id).collect();
    assert_eq!(order.len(), st.items.len());
    for (i, &a) in order.iter().enumerate() {
        for (j, &b) in order.iter().enumerate() {
            assert_eq!(paints_after(st, a, b), Some(i > j), "{a} after {b}: {order:?}");
        }
    }
}

#[test]
fn paint_order_models_z_relative_clamping_behind_and_draw_index() {
    let mut st = state();
    assert_matches_walk(&st);
    st.items.get_mut(&20).unwrap().behind = true;
    assert_matches_walk(&st);
    st.items.get_mut(&30).unwrap().behind = true;
    assert_matches_walk(&st);
    st.items.get_mut(&10).unwrap().z_index = 2;
    st.items.get_mut(&20).unwrap().z_index = -1;
    assert_matches_walk(&st);
    st.items.get_mut(&20).unwrap().z_relative = false;
    assert_matches_walk(&st);
    st.items.get_mut(&20).unwrap().z_relative = true;
    st.items.get_mut(&10).unwrap().z_index = 4096;
    st.items.get_mut(&20).unwrap().z_index = 100;
    assert_matches_walk(&st);
    st.items.get_mut(&10).unwrap().z_index = 0;
    st.items.get_mut(&20).unwrap().z_index = 0;
    st.items.get_mut(&30).unwrap().behind = false;
    st.items.get_mut(&10).unwrap().draw_index = 100;
    assert_matches_walk(&st);
    st.items.get_mut(&10).unwrap().draw_index = 30;
    assert_matches_walk(&st);
}

#[test]
fn missing_links_cycles_and_different_canvases_are_unproven() {
    let mut st = state();
    st.items.get_mut(&10).unwrap().parent = Some(Parent { kind: ParentKind::Item, id: 20 });
    assert_eq!(paints_after(&st, 10, 30), None);
    assert!(claims(&st, 20).is_empty());
    assert!(!screen_reader(&st, 20));
    st.items.get_mut(&10).unwrap().parent = Some(Parent { kind: ParentKind::Item, id: 999 });
    assert_eq!(paints_after(&st, 20, 30), None);
    let mut st = state();
    let mut other = st.canvases.get(&1).unwrap().clone();
    other.id = 2;
    st.canvases.insert(2, other);
    st.items.get_mut(&30).unwrap().parent = Some(Parent { kind: ParentKind::Canvas, id: 2 });
    assert_eq!(paints_after(&st, 20, 30), None);
}

#[test]
fn sibling_subtrees_keep_their_dfs_emission_order() {
    let mut st = state();
    st.items.get_mut(&10).unwrap().children.extend([40, 50]);
    st.items.get_mut(&20).unwrap().children.push(60);
    for (id, parent) in [(40, 10), (50, 10), (60, 20)] {
        st.items.insert(id, item(id, Parent { kind: ParentKind::Item, id: parent }));
    }
    for mask in 0..16 {
        for (bit, id) in [20, 40, 50, 60].iter().enumerate() {
            st.items.get_mut(id).unwrap().behind = mask & (1 << bit) != 0;
        }
        assert_matches_walk(&st);
    }
    st.items.get_mut(&40).unwrap().draw_index = 20;
    st.items.get_mut(&50).unwrap().draw_index = 20;
    assert_matches_walk(&st);
}

#[test]
fn vertex_alpha_and_offscreen_custom_bounds_refuse_cover() {
    let mut st = state();
    if let Command::Rect { color, .. } = &mut st.items.get_mut(&20).unwrap().commands.list[0] {
        color[3] = 0.5;
    }
    assert!(claims(&st, 20).is_empty());
    let mut st = state();
    let it = st.items.get_mut(&20).unwrap();
    it.custom_rect = true;
    it.custom_rect_rect = [100.0, 100.0, 1.0, 1.0];
    assert!(claims(&st, 20).is_empty());
}

/// Proves containment in a union without replacing it by the union's bounding box.
fn inside_union(claim: PxRect, covers: &[PxRect]) -> bool {
    let mut remaining = vec![claim];
    for cover in covers {
        let mut next = Vec::new();
        for r in remaining {
            let cut = r.intersect(cover);
            if cut.is_empty() {
                next.push(r);
                continue;
            }
            for piece in [
                PxRect { x0: r.x0, y0: r.y0, x1: r.x1, y1: cut.y0 },
                PxRect { x0: r.x0, y0: cut.y1, x1: r.x1, y1: r.y1 },
                PxRect { x0: r.x0, y0: cut.y0, x1: cut.x0, y1: cut.y1 },
                PxRect { x0: cut.x1, y0: cut.y0, x1: r.x1, y1: cut.y1 },
            ] {
                if !piece.is_empty() { next.push(piece); }
            }
        }
        remaining = next;
        if remaining.is_empty() { return true; }
    }
    remaining.is_empty()
}

#[test]
fn union_containment_keeps_holes() {
    let target = PxRect::xywh([0, 0, 10, 10]);
    assert!(inside_union(target, &[PxRect::xywh([0, 0, 5, 10]), PxRect::xywh([5, 0, 5, 10])]));
    assert!(!inside_union(target, &[PxRect::xywh([0, 0, 4, 10]), PxRect::xywh([5, 0, 5, 10])]));
}

#[test]
fn recording_claims_and_order_match_the_full_walk() {
    use crate::validate::{Accepted, Options, Validator};
    use crate::wire;
    use gsw_canvas_draw_list::cover::draw_claim;
    let (Ok(path), Ok(store), Ok(seqs)) = (
        std::env::var("RS_CORE_OCCLUSION_RECORDING"),
        std::env::var("RS_CORE_OCCLUSION_STORE"),
        std::env::var("RS_CORE_OCCLUSION_SEQS"),
    ) else {
        eprintln!("occlusion-model: not run (RS_CORE_OCCLUSION_RECORDING / RS_CORE_OCCLUSION_STORE / RS_CORE_OCCLUSION_SEQS unset)");
        return;
    };
    let mut seqs: Vec<i64> = seqs.split(',')
        .map(|s| s.trim().parse().expect("RS_CORE_OCCLUSION_SEQS: integers")).collect();
    seqs.sort_unstable();
    seqs.dedup();
    assert!(!seqs.is_empty());
    let data = std::fs::read(&path).expect("occlusion recording");
    let version = wire::version_of_magic(&data).expect("render-stream recording");
    let spans = wire::split_records(&data, version).expect("framing");
    let mut v = Validator::new(spans[0].bytes(&data), spans[0].offset, Options::new(version))
        .expect("session");
    let session = v.session();
    let size = session.viewport.logical_size;
    let cull_mask = session.viewport.canvas_cull_mask as u32;
    let viewport = [0, 0, size[0] as i32, size[1] as i32];
    let mut a = Applier::new(Viewport {
        width: size[0] as u32, height: size[1] as u32, clear: session.clear_color,
        global_xform: geom::IDENTITY, cull_mask,
        format: Format::Rgb10A2,
    });
    // Keep every assembled draw, including draws a later cover would remove. The claims below
    // are the walk's per-draw proof over that full assembly, independent of item_claims' assembly.
    a.cover_walk = false;
    let mut payloads = PayloadStore::default();
    let mut need = Vec::new();
    let mut checked = 0;
    let mut missing = HashSet::new();
    let mut inline = 0;
    let (mut items, mut claims, mut pairs) = (0, 0, 0);
    for span in &spans[1..] {
        match v.accept(span.bytes(&data), span.offset).expect("record accepted") {
            Accepted::Resource { hash } => {
                if let Some(bytes) = v.inline_payload(&hash) {
                    payloads.provide(bytes, &hash, version, true).expect("inline resource");
                    inline += 1;
                }
            }
            Accepted::Transaction => {
                payloads.accept_transaction(&v, span.bytes(&data)).expect("transaction payloads");
                a.prepare(v.state(), v.delta());
                a.needed(v.state(), v.delta(), &payloads, &mut need);
                for hash in &need {
                    let bytes = ["grt", "grm", "grp"].iter().find_map(|ext| {
                        std::fs::read(std::path::Path::new(&store).join("sha256")
                            .join(format!("{}.{ext}", hash.to_hex()))).ok()
                    });
                    if let Some(bytes) = bytes {
                        payloads.provide(&bytes, hash, version, true).expect("store payload");
                    } else {
                        // Match fill's replay: unavailable payloads remain unavailable to both
                        // lowerings. The required viewport claim still needs its real payloads.
                        missing.insert(*hash);
                    }
                }
                // Custom programs cannot establish builtin cover. Conservative vertex facts
                // keep the order model's readers in the full assembly without claiming opacity.
                for (sid, hash, _) in a.pending_shaders(v.state()) {
                    let shader = v.state().shaders.get(&sid).unwrap();
                    let builtin = shader.builtin.as_ref();
                    a.set_program(hash, ProgramEntry::Ready(ProgramInfo {
                        program: 1,
                        blend: builtin.map_or(BlendMode::Mix, |b| b.blend_mode),
                        light: builtin.map_or(LightMode::Normal, |b| b.light_mode),
                        uniforms: Vec::new(), samplers: Vec::new(),
                        screen: shader.uses.contains(&ShaderUse::ScreenTexture).then_some(false),
                        vertex: true, time: false, vertex_moves: true, alpha: None, maps: false,
                    }));
                }
                a.apply(v.state(), v.delta(), &payloads);
                if v.state().seq != seqs[checked] {
                    a.list.consumed();
                    continue;
                }
                let st = v.state();
                let tables = TableView {
                    lighting_enabled: a.lighting_enabled,
                    state: st,
                    payloads: &payloads,
                    meshes: &a.meshes,
                    delivery: &a.delivery,
                    kept: &a.kept,
                    loading_placeholder: a.loading_placeholder,
                    previews: &a.preview_gpu,
                };
                let facts = super::cover::Facts {
                    resident: &a.resident,
                    applier: &a,
                };
                let mut walk_claims: HashMap<Id, Vec<PxRect>> = HashMap::new();
                for (d, draw) in a.list.draws.iter().enumerate() {
                    let Some((rect, _)) = draw_claim(&a.list, d, &facts, 0) else { continue };
                    let row = a.list.vertices[a.list.indices[draw.first_index as usize] as usize].item;
                    let id = a.items.iter().find(|(_, rec)| rec.row == row).unwrap().0;
                    walk_claims.entry(*id).or_default().push(rect);
                }
                for &id in st.items.keys() {
                    let actual = item_claims(st, id, &tables, &facts, viewport, cull_mask);
                    for rect in &actual {
                        assert!(inside_union(*rect, walk_claims.get(&id).map_or(&[], Vec::as_slice)),
                            "seq {} item {id}: claim {rect:?} exceeds full-walk claims {:?}",
                            st.seq, walk_claims.get(&id));
                    }
                    items += 1;
                    claims += actual.len();
                }
                let order: Vec<_> = a.paint_order().iter().map(|(id, _, _)| *id).collect();
                for (i, &id) in order.iter().enumerate() {
                    let candidates: Vec<_> = if order.len() <= 256 {
                        (0..order.len()).collect()
                    } else {
                        [0, 1, order.len() / 2, order.len() - 1].map(|k| (i + k) % order.len()).to_vec()
                    };
                    for j in candidates {
                        if let Some(after) = paints_after(st, id, order[j]) {
                            assert_eq!(after, i > j, "seq {}: {id} after {}", st.seq, order[j]);
                            pairs += 1;
                        }
                    }
                }
                if path.ends_with("b1-lobby-ended.rs") {
                    let rects = item_claims(st, 1282, &tables, &facts, viewport, cull_mask);
                    assert!(rects.contains(&PxRect::xywh([0, 0, 1920, 1080])),
                        "seq {}: item 1282 did not claim the viewport: {rects:?}", st.seq);
                    assert!(screen_reader(st, 121), "item 121 is a screen reader");
                    assert_eq!(paints_after(st, 1282, 121), Some(true));
                    pairs += 1;
                    let occluder = order.iter().position(|id| *id == 1282).expect("1282 in walk");
                    let reader = order.iter().position(|id| *id == 121).expect("121 in walk");
                    assert!(occluder > reader);
                }
                checked += 1;
                a.list.consumed();
                if checked == seqs.len() { break; }
            }
            _ => {}
        }
    }
    assert_eq!(checked, seqs.len(), "every requested seq was reached");
    eprintln!("occlusion-model: ran {checked} seqs of {path}: {items} items checked, {claims} claims, {pairs} pairs; {inline} inline resources, {} missing store payloads", missing.len());
}

fn withheld_scene() -> ResolvedState {
    let mut st = state();
    builtin(&mut st, BlendMode::Mix, LightMode::Normal);
    st.shaders.get_mut(&2).unwrap().builtin = None;
    st.withheld_shaders.insert(2);
    let parent = st.items.get_mut(&10).unwrap();
    parent.material = Some(3);
    parent.xform[4] = -8.0;
    parent.commands.list = vec![Command::Rect {
        aa: false, rect: [0.0, 0.0, 80.0, 32.0], color: WHITE,
    }];
    let child = st.items.get_mut(&20).unwrap();
    child.material = None;
    child.use_parent_material = true;
    st
}

#[test]
fn parameters_only_omits_withheld_fill_but_keeps_child_and_rechecks_moves() {
    let mut st = withheld_scene();
    let vp = Viewport { width: 64, height: 32, clear: WHITE,
        global_xform: geom::IDENTITY, cull_mask: u32::MAX, format: Format::Rgba8 };
    let mut store = PayloadStore::default();
    let full = TxDelta { full: true, ..TxDelta::default() };
    let mut legacy = Applier::new(vp);
    legacy.cover_walk = false;
    legacy.apply(&st, &full, &store);
    assert_eq!(legacy.paint_order().len(), 3);

    store.disable_shader_source();
    let mut a = Applier::new(vp);
    a.cover_walk = false;
    a.apply(&st, &full, &store);
    let ids = |a: &Applier| a.paint_order().into_iter().map(|v| v.0).collect::<Vec<_>>();
    assert_eq!(ids(&a), [20, 30]);
    let moved = TxDelta { items_upserted: vec![10], ..TxDelta::default() };
    st.items.get_mut(&10).unwrap().xform[4] = 1.0;
    a.apply(&st, &moved, &store);
    assert_eq!(ids(&a), [10, 20, 30]);
    st.items.get_mut(&10).unwrap().xform[4] = -8.0;
    a.apply(&st, &moved, &store);
    assert_eq!(ids(&a), [20, 30]);
    st.withheld_shaders.clear();
    a.apply(&st, &TxDelta { shaders_upserted: vec![2], ..TxDelta::default() }, &store);
    assert_eq!(ids(&a), [10, 20, 30]);
}

#[test]
fn parameters_only_preserves_unproven_and_non_custom_fills() {
    let omitted = |st: &ResolvedState| {
        let mut fills = occlusion::WithheldFills::default();
        fills.update(st, true, std::iter::empty(), [64, 32], geom::IDENTITY);
        fills.contains(10)
    };
    let mut st = withheld_scene();
    assert!(omitted(&st));
    st.items.get_mut(&10).unwrap().material = None;
    assert!(!omitted(&st));
    builtin(&mut st, BlendMode::Mix, LightMode::Normal);
    st.items.get_mut(&10).unwrap().material = Some(3);
    assert!(!omitted(&st));
    let mut st = withheld_scene();
    st.canvases.get_mut(&1).unwrap().modulate[3] = 0.5;
    assert!(!omitted(&st));
    st.canvases.get_mut(&1).unwrap().modulate = WHITE;
    st.items.get_mut(&10).unwrap().xform[2] = 1.0;
    assert!(!omitted(&st));
    let mut st = withheld_scene();
    let rect = [0.0, 0.0, 80.0, 32.0];
    for cmd in [
        Command::Rect { aa: false, rect, color: [1.0, 1.0, 1.0, 0.9] },
        Command::TextureRect { tex: Some(5), tile: false, transpose: false, rect, modulate: WHITE },
    ] {
        st.items.get_mut(&10).unwrap().commands.list = vec![cmd];
        assert!(!omitted(&st));
    }
    let mut st = withheld_scene();
    st.items.get_mut(&10).unwrap().commands.list.push(
        Command::Rect { aa: false, rect, color: WHITE });
    assert!(!omitted(&st));
}

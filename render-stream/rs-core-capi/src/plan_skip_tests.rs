use super::*;
use render_stream_core as fixture_core;
include!("../../rs-core/src/apply/ablation_fixture.rs");

fn scene() -> ResolvedState {
    let mut st = state_with(vec![
        item(10, ON_ROOT, rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4])),
        item(20, ON_ROOT, rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4])),
    ]);
    st.shaders.insert(1, Shader { id: 1, origin: Origin::Created, status: EntryStatus::Ok,
        reason: None, version: 1, mode: Some(ShaderMode::CanvasItem), source: None,
        hash: None, payload_bytes: 0, builtin: None, process: None,
        uses: vec![ShaderUse::ScreenTexture], default_textures: vec![] });
    st.materials.insert(1, Material { id: 1, origin: Origin::Created, status: EntryStatus::Ok,
        reason: None, version: 1, shader: Some(1), params: vec![] });
    st.items.get_mut(&10).unwrap().material = Some(1);
    st
}
fn planner(on: bool) -> Planner {
    let mut p = Planner::new();
    assert!(p.configure_hsr(if on { "skip-covered-readers" } else { "off" }));
    p.skip_viewport = [0, 0, 64, 32];
    p.skip_cull_mask = u32::MAX;
    p
}
fn apply(p: &mut Planner, st: &ResolvedState, touched: &[Id]) -> OpBuf {
    p.touched.items.extend(touched);
    if p.items.is_empty() { p.touched.items.extend(st.items.keys()); p.touched.canvases.insert(1); }
    let payloads = Payloads { provided: &HashMap::new(), library: &HashMap::new(),
        dynamic: &DynamicMeshes::default(), multimeshes: &MmStore::default(),
        particle_emits: &[] };
    let mut ops = OpBuf::default();
    p.apply(st, &payloads, &mut ops, &mut Vt::default()).unwrap();
    ops
}
#[test]
fn covered_reader_hides_and_moving_or_removed_cover_restores() {
    let mut st = scene();
    let mut p = planner(true);
    apply(&mut p, &st, &[]);
    assert!(!p.items[&10].visible);
    st.items.get_mut(&20).unwrap().xform[4] = 1.0;
    let ops = apply(&mut p, &st, &[20]);
    assert!(p.items[&10].visible);
    assert!(ops.words.windows(3).any(|w| w == [Op::ItemSetVisible as u32, RidRef::Item(p.items[&10].handle).word(), 1]));
    st.items.get_mut(&20).unwrap().xform[4] = 0.0;
    apply(&mut p, &st, &[20]);
    assert!(!p.items[&10].visible);
    st.items.remove(&20);
    st.canvases.get_mut(&1).unwrap().items.retain(|id| *id != 20);
    apply(&mut p, &st, &[20]);
    assert!(p.items[&10].visible);
}
#[test]
fn alpha_custom_partial_and_earlier_cover_refuse() {
    for case in 0..4 {
        let mut st = scene();
        let o = st.items.get_mut(&20).unwrap();
        match case {
            0 => o.modulate[3] = 0.5,
            1 => o.material = Some(1),
            2 => o.xform[4] = 1.0,
            _ => o.draw_index = 0,
        }
        let mut p = planner(true); apply(&mut p, &st, &[]);
        assert!(p.items[&10].visible, "case {case}");
    }
}
#[test]
fn copy_chain_keeps_earlier_reader_including_offscreen_later_reader() {
    let mut st = scene();
    let mut later = st.items[&10].clone(); later.id = 30; later.draw_index = 30;
    later.xform[4] = 200.0;
    st.items.insert(30, later); st.canvases.get_mut(&1).unwrap().items.push(30);
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible);
    // An explicit copy resets reuse before the later reader.
    let copy = st.items.get_mut(&20).unwrap();
    copy.copy_to_backbuffer = Some([0.0; 4]);
    // Keep a separate opaque cover after the explicit copy.
    let mut cover = st.items[&20].clone(); cover.id = 25; cover.draw_index = 25;
    cover.copy_to_backbuffer = None;
    st.items.insert(25, cover); st.canvases.get_mut(&1).unwrap().items.push(25);
    apply(&mut p, &st, &[20, 25]);
    assert!(!p.items[&10].visible);
}
#[test]
fn copy_chain_all_covered_readers_can_hide() {
    let mut st = scene();
    let mut r = st.items[&10].clone(); r.id = 15; r.draw_index = 15;
    st.items.insert(15, r); st.canvases.get_mut(&1).unwrap().items.insert(1, 15);
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert!(!p.items[&10].visible); assert!(!p.items[&15].visible);
}

fn copy_boundary_scene(copy_id: Id) -> ResolvedState {
    let mut st = scene();
    let mut later = st.items[&10].clone();
    later.id = 30; later.draw_index = 30;
    later.commands = rect_cmds([32.0, 0.0, 32.0, 32.0], [1.0; 4]);
    let mut copy = item(copy_id, ON_ROOT, Commands::default());
    copy.copy_to_backbuffer = Some([0.0; 4]);
    st.items.insert(copy_id, copy);
    st.items.insert(30, later);
    st.canvases.get_mut(&1).unwrap().items.extend([copy_id, 30]);
    st
}

#[test]
fn copy_boundary_own_alpha_cull_keeps_reader_and_restores_on_edit() {
    let mut st = copy_boundary_scene(15);
    st.items.get_mut(&15).unwrap().modulate[3] = 0.0;
    let mut p = planner(true);
    apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible, "an alpha-culled copy cannot reset reuse");
    st.items.get_mut(&15).unwrap().modulate[3] = 1.0;
    apply(&mut p, &st, &[15]);
    assert!(!p.items[&10].visible);
    st.items.get_mut(&15).unwrap().modulate[3] = 0.0;
    apply(&mut p, &st, &[15]);
    assert!(p.items[&10].visible, "touching only the copy must restore the reader");
}

#[test]
fn copy_boundary_ancestor_alpha_cull_keeps_reader_and_restores_on_edit() {
    let mut st = copy_boundary_scene(15);
    let mut parent = item(14, ON_ROOT, Commands::default());
    parent.children.push(15); parent.modulate[3] = 0.005;
    st.items.insert(14, parent);
    st.items.get_mut(&15).unwrap().parent = Some(Parent { kind: ParentKind::Item, id: 14 });
    let roots = &mut st.canvases.get_mut(&1).unwrap().items;
    roots.retain(|id| *id != 15); roots.push(14);
    let mut p = planner(true);
    apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible, "an ancestor alpha cull also suppresses the copy");
    st.items.get_mut(&14).unwrap().modulate[3] = 1.0;
    apply(&mut p, &st, &[14]);
    assert!(!p.items[&10].visible);
    st.items.get_mut(&14).unwrap().modulate[3] = 0.0;
    apply(&mut p, &st, &[14]);
    assert!(p.items[&10].visible, "touching only the ancestor must restore the reader");
}

#[test]
fn copy_boundary_region_to_full_and_back_updates_reader_in_same_apply() {
    let mut st = copy_boundary_scene(25);
    st.items.get_mut(&25).unwrap().copy_to_backbuffer = Some([0.0, 0.0, 32.0, 32.0]);
    let mut p = planner(true);
    apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible, "a region copy leaves the right half unchanged");
    st.items.get_mut(&25).unwrap().copy_to_backbuffer = Some([0.0; 4]);
    apply(&mut p, &st, &[25]);
    assert!(!p.items[&10].visible);
    st.items.get_mut(&25).unwrap().copy_to_backbuffer = Some([0.0, 0.0, 32.0, 32.0]);
    apply(&mut p, &st, &[25]);
    assert!(p.items[&10].visible, "touching only the region copy must restore the reader");
}

#[test]
fn copy_boundary_alpha_cull_checks_each_ancestor_and_ignores_self_modulate() {
    let mut st = copy_boundary_scene(15);
    let mut parent = item(14, ON_ROOT, Commands::default());
    parent.children.push(15); parent.modulate[3] = 0.005;
    st.items.insert(14, parent);
    st.items.get_mut(&15).unwrap().parent = Some(Parent { kind: ParentKind::Item, id: 14 });
    st.items.get_mut(&15).unwrap().modulate[3] = 200.0;
    let roots = &mut st.canvases.get_mut(&1).unwrap().items;
    roots.retain(|id| *id != 15); roots.push(14);
    let mut p = planner(true);
    apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible, "a descendant cannot undo an ancestor's early alpha cull");
    for id in [14, 15] {
        let it = st.items.get_mut(&id).unwrap();
        it.modulate[3] = 1.0; it.self_modulate[3] = 0.0;
    }
    apply(&mut p, &st, &[14, 15]);
    assert!(!p.items[&10].visible, "self_modulate does not cull an explicit copy");
    st.items.get_mut(&15).unwrap().modulate[3] = 0.007;
    apply(&mut p, &st, &[15]);
    assert!(!p.items[&10].visible, "the alpha cull threshold is strict");
}

#[test]
fn covered_subtree_hides_but_later_child_refuses_parent_hide() {
    for later in [false, true] {
        let mut st = scene();
        let mut child = item(11, Parent {kind: ParentKind::Item, id:10}, rect_cmds([0.0,0.0,64.0,32.0],[1.0;4]));
        if later { child.z_index = 1; }
        st.items.insert(11, child); st.items.get_mut(&10).unwrap().children.push(11);
        let mut p=planner(true); apply(&mut p,&st,&[]);
        assert_eq!(p.items[&10].visible, later);
    }
}
#[test]
fn off_is_identical_over_sequence_and_toggle_restores() {
    let mut st=scene(); let mut a=planner(false); let mut b=Planner::new();
    for step in 0..4 {
        if step == 1 { st.items.get_mut(&20).unwrap().xform[4]=1.0; }
        if step == 2 { st.items.get_mut(&20).unwrap().visible=false; }
        if step == 3 { st.items.remove(&20); st.canvases.get_mut(&1).unwrap().items.pop(); }
        let x=apply(&mut a,&st,&[20]); let y=apply(&mut b,&st,&[20]);
        assert_eq!(x.words,y.words); assert_eq!(x.arena,y.arena);
        assert!(a.skip_readers.is_none());
    }
    let st=scene(); let mut p=planner(true); apply(&mut p,&st,&[]);
    assert!(!p.items[&10].visible); assert!(p.configure_hsr("off"));
    apply(&mut p,&st,&[]); assert!(p.items[&10].visible);
}
#[test]
fn shared_prefilter_bounds_and_invalidation_are_conservative() {
    let mut st=scene();
    assert_eq!(render_stream_core::apply::occlusion::cover_candidate(&st,20,[0,0,64,32],u32::MAX),
        Some((1,gsw_canvas_draw_list::cover::PxRect::xywh([0,0,64,32]))));
    let mut p=planner(true); apply(&mut p,&st,&[]);
    apply(&mut p,&st,&[]); assert_eq!(p.skip_readers.as_ref().unwrap().evaluated,0);
    st.items.get_mut(&20).unwrap().clip=true; apply(&mut p,&st,&[20]);
    assert!(p.items[&10].visible);
}

#[test]
fn invisible_copy_does_not_break_the_chain_and_material_changes_restore() {
    let mut st = scene();
    let mut later = st.items[&10].clone(); later.id = 30; later.draw_index = 30;
    st.items.insert(30, later); st.canvases.get_mut(&1).unwrap().items.push(30);
    let mut copy = item(25, ON_ROOT, rect_cmds([0.0;4], [1.0;4]));
    copy.visible = false; copy.copy_to_backbuffer = Some([0.0;4]);
    st.items.insert(25, copy); st.canvases.get_mut(&1).unwrap().items.push(25);
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible);
    st.items.get_mut(&25).unwrap().visible = true;
    apply(&mut p, &st, &[25]); assert!(!p.items[&10].visible);
    assert!(!p.configure_hsr("unknown"));
    assert!(p.skip_readers.is_some());
    st.items.get_mut(&20).unwrap().material = Some(1);
    apply(&mut p, &st, &[20]); assert!(p.items[&10].visible);
}
#[test]
fn region_transpose_bounds_include_the_swapped_destination() {
    let mut st = scene();
    st.items.get_mut(&20).unwrap().commands.list = vec![Command::TextureRectRegion {
        rect: [0.0, 0.0, 12.0, 24.0], src: [0.0,0.0,12.0,24.0], tex: Some(1), clip_uv: false,
        modulate: [1.0;4], transpose: true,
    }];
    let (_, b) = render_stream_core::apply::occlusion::item_bounds(&st,20,[0,0,64,32]).unwrap();
    assert_eq!(b, gsw_canvas_draw_list::cover::PxRect::xywh([0,0,24,12]));
}
#[test]
fn shader_resource_changes_refresh_the_reader_kind_and_restore_visibility() {
    let mut st = scene(); let mut p = planner(true);
    apply(&mut p, &st, &[]); assert!(!p.items[&10].visible);
    st.shaders.get_mut(&1).unwrap().uses.clear();
    p.touched.shaders.insert(1);
    apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible);
    assert_eq!(p.skip_readers.as_ref().unwrap().considered(), 0);
    st.shaders.get_mut(&1).unwrap().uses.push(ShaderUse::ScreenTexture);
    p.touched.shaders.insert(1);
    apply(&mut p, &st, &[]);
    assert!(!p.items[&10].visible);
}

#[test]
fn unrelated_dynamic_mesh_does_not_reclaim_a_hidden_reader() {
    use render_stream_core::apply::payloads::{mesh_geometry, MeshBuffers};
    let mut st = scene();
    let mut dynamic = item(15, ON_ROOT, Commands::default());
    dynamic.commands.list.push(Command::Mesh { mesh: 1, tex: None,
        transform: geom::IDENTITY, modulate: [1.0; 4] });
    st.items.insert(15, dynamic);
    st.canvases.get_mut(&1).unwrap().items.insert(1, 15);
    st.meshes.insert(1, Mesh { id: 1, origin: Origin::Created, adopted_content: None,
        status: EntryStatus::Ok, reason: None, version: 1, custom_aabb: [0.0; 6],
        surfaces: vec![MeshSurface { hash: None, body_sha256: Some(Hash([1; 32])),
            payload_bytes: 48, primitive: Primitive::Triangles, format: 1,
            vertex_count: 6, index_count: 0 }] });
    let provided = HashMap::new(); let library = HashMap::new();
    let dynamic = DynamicMeshes::default(); let mm = MmStore::default();
    let payloads = Payloads { provided: &provided, library: &library, dynamic: &dynamic,
        multimeshes: &mm, particle_emits: &[] };
    let vertex: Vec<u8> = [[0.0f32, 0.0], [64.0, 0.0], [0.0, 32.0],
        [64.0, 0.0], [64.0, 32.0], [0.0, 32.0]].into_iter()
        .flatten().flat_map(f32::to_le_bytes).collect();
    let attribute: Vec<u8> = (0..6).flat_map(|_| [255, 255, 255, 127]).collect();
    let geometry = mesh_geometry(Primitive::Triangles, 1 | (1 << 3),
        [0.0, 0.0, 0.0, 64.0, 32.0, 0.0], 6, 0,
        MeshBuffers { vertex: &vertex, attribute: &attribute, skin: &[], index: &[],
            uv_scale: [0.0; 4] }).unwrap();
    let generation = std::cell::Cell::new(1u8);
    let mesh = |id| (id == 1).then(|| {
        let mut surface = geometry.clone();
        for color in surface.colors.as_mut().unwrap() { color[3] = f32::from(generation.get()) / 16.0; }
        (vec![surface], [0.0, 0.0, 64.0, 32.0])
    });
    let mut skip = crate::skip_readers::SkipReaders::default();
    skip.update(&st, &Touched::default(), true, &payloads, &|_| None, &mesh,
        [0, 0, 64, 32], u32::MAX);
    assert_eq!(skip.hidden[&10].0, 20);
    assert!(skip.claims_calls > 0);
    for frame in 2..12 {
        generation.set(frame);
        st.meshes.get_mut(&1).unwrap().surfaces[0].body_sha256 = Some(Hash([frame; 32]));
        let mut touched = Touched::default(); touched.meshes.insert(1);
        skip.update(&st, &touched, false, &payloads, &|_| None, &mesh,
            [0, 0, 64, 32], u32::MAX);
        assert_eq!(skip.hidden[&10].0, 20);
        assert_eq!(skip.claims_calls, 0, "steady frame {frame} must reuse the static proof");
        assert_eq!(skip.evaluated, 0);
        assert_eq!(skip.chain_updates, 0);
    }
}

#[test]
fn decoded_limit_does_not_hide_a_reader_under_a_filtered_alpha_edge() {
    let mut st = scene();
    let hash = Hash([9; 32]);
    st.textures.insert(5, Texture { id: 5, origin: Origin::Created, adopted_content: None,
        kind: TextureKind::Image, status: EntryStatus::Ok, reason: None, version: 1,
        hash: Some(hash), format: Some("RGBA8".into()), source_format: None,
        width: 8, height: 8, mipmaps: false, payload_bytes: 256, variants: vec![],
        pending: Default::default(), size_override: None, canvas: None, target: None, viewport: None });
    // The region is opaque at full size. At 1x1 the transparent right edge contributes too.
    st.items.get_mut(&20).unwrap().commands.list = vec![Command::TextureRectRegion {
        rect: [0., 0., 64., 32.], src: [1., 1., 3., 4.], tex: Some(5),
        clip_uv: false, modulate: [1.; 4], transpose: false }];
    let meta = br#"{"type":"texture-2d","format":"RGBA8","width":8,"height":8,"mipmaps":false,"data_bytes":256}"#;
    let mut body = render_stream_core::payload::GRT1_MAGIC.to_vec();
    body.extend((meta.len() as u32).to_le_bytes());
    body.extend(meta);
    body.extend(256u32.to_le_bytes());
    let mut row = [255; 32];
    row[31] = 0;
    body.extend(row.repeat(8));
    let payloads = Payloads { provided: &HashMap::from([(hash, body)]), library: &HashMap::new(),
        dynamic: &DynamicMeshes::default(), multimeshes: &MmStore::default(), particle_emits: &[] };
    for limit in [8, 1] {
        let mut p = planner(true);
        p.delivery.max_texture_side = Some(limit);
        p.touched.items.extend(st.items.keys());
        p.touched.canvases.insert(1);
        p.touched.textures.insert(5);
        p.apply(&st, &payloads, &mut OpBuf::default(), &mut Vt::default()).unwrap();
        let skip = p.skip_readers.unwrap();
        assert_eq!(skip.hidden.contains_key(&10), limit == 8, "limit {limit}");
        assert_eq!(skip.opacity_builds, usize::from(limit == 8));
    }
}

#[test]
fn opacity_is_built_once_per_hash_even_when_the_occluder_is_invalidated() {
    let mut st = scene();
    let h = Hash([9; 32]);
    st.textures.insert(5, Texture { id: 5, origin: Origin::Created, adopted_content: None,
        kind: TextureKind::Image, status: EntryStatus::Ok, reason: None, version: 1,
        hash: Some(h), format: Some("RGBA8".into()), source_format: None,
        width: 2, height: 2, mipmaps: false, payload_bytes: 16, variants: vec![],
        pending: Default::default(), size_override: None, canvas: None, target: None, viewport: None });
    st.items.get_mut(&20).unwrap().commands.list = vec![Command::TextureRect {
        rect: [0.0, 0.0, 64.0, 32.0], tex: Some(5), tile: false,
        modulate: [1.0; 4], transpose: false }];
    let meta = br#"{"type":"texture-2d","format":"RGBA8","width":2,"height":2,"mipmaps":false,"data_bytes":16}"#;
    let mut body = render_stream_core::payload::GRT1_MAGIC.to_vec();
    body.extend((meta.len() as u32).to_le_bytes()); body.extend(meta);
    body.extend(16u32.to_le_bytes()); body.extend([255; 16]);
    let provided = HashMap::from([(h, body)]); let library = HashMap::new();
    let dynamic = DynamicMeshes::default(); let mm = MmStore::default();
    let payloads = Payloads { provided: &provided, library: &library, dynamic: &dynamic,
        multimeshes: &mm, particle_emits: &[] };
    let hashes = |id| (id == 5).then_some(h);
    let mut skip = crate::skip_readers::SkipReaders::default();
    skip.update(&st, &Touched::default(), true, &payloads, &hashes, &|_| None,
        [0, 0, 64, 32], u32::MAX);
    assert!(skip.hidden.contains_key(&10)); assert_eq!(skip.opacity_builds, 1);
    for _ in 0..3 {
        let mut touched = Touched::default(); touched.items.insert(20);
        skip.update(&st, &touched, false, &payloads, &hashes, &|_| None,
            [0, 0, 64, 32], u32::MAX);
        assert!(skip.hidden.contains_key(&10)); assert!(skip.claims_calls > 0);
        assert_eq!(skip.opacity_builds, 1);
    }
}

#[test]
fn previous_occluder_is_tried_before_other_dirty_candidates() {
    let mut st = scene();
    let mut other = st.items[&20].clone(); other.id = 15; other.draw_index = 15;
    other.modulate[3] = 0.5;
    st.items.insert(15, other); st.canvases.get_mut(&1).unwrap().items.insert(1, 15);
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert!(!p.items[&10].visible);
    st.items.get_mut(&15).unwrap().modulate[3] = 0.4;
    st.items.get_mut(&20).unwrap().modulate[0] = 0.9;
    apply(&mut p, &st, &[15, 20]);
    assert!(!p.items[&10].visible);
    assert_eq!(p.skip_readers.as_ref().unwrap().claims_calls, 1);
}

#[test]
fn changed_child_rechecks_a_previously_refused_subtree() {
    let mut st = scene();
    let mut child = item(11, Parent { kind: ParentKind::Item, id: 10 },
        rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4]));
    child.z_index = 1;
    st.items.insert(11, child); st.items.get_mut(&10).unwrap().children.push(11);
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible);
    st.items.get_mut(&11).unwrap().z_index = 0;
    apply(&mut p, &st, &[11]);
    assert!(!p.items[&10].visible);
}

#[test]
fn removed_child_rechecks_a_previously_refused_subtree() {
    let mut st = scene();
    let mut child = item(11, Parent { kind: ParentKind::Item, id: 10 },
        rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4]));
    child.z_index = 1;
    st.items.insert(11, child); st.items.get_mut(&10).unwrap().children.push(11);
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible);
    st.items.remove(&11); st.items.get_mut(&10).unwrap().children.clear();
    apply(&mut p, &st, &[11]);
    assert!(!p.items[&10].visible);
}

#[test]
fn negative_claim_survives_unrelated_reader_subtree_changes() {
    let mut st = scene();
    st.items.get_mut(&20).unwrap().commands.list =
        rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0, 1.0, 1.0, 0.5]).list;
    let child = item(11, Parent { kind: ParentKind::Item, id: 10 }, Commands::default());
    st.items.insert(11, child); st.items.get_mut(&10).unwrap().children.push(11);
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible);
    for frame in 1..4 {
        st.items.get_mut(&11).unwrap().xform[4] = frame as f32;
        apply(&mut p, &st, &[11]);
        assert!(p.items[&10].visible);
        assert_eq!(p.skip_readers.as_ref().unwrap().claims_calls, 0,
            "a negative occluder claim does not depend on the reader subtree");
    }
    st.items.get_mut(&20).unwrap().commands.list =
        rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0; 4]).list;
    st.items.get_mut(&20).unwrap().content_version += 1;
    apply(&mut p, &st, &[20]);
    assert!(!p.items[&10].visible);
}

#[test]
fn reader_without_candidates_ignores_non_candidate_subtree_animation() {
    let mut st = scene();
    st.items.get_mut(&20).unwrap().modulate[3] = 0.0;
    let child = item(11, Parent { kind: ParentKind::Item, id: 10 }, Commands::default());
    st.items.insert(11, child); st.items.get_mut(&10).unwrap().children.push(11);
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible);
    for frame in 1..4 {
        st.items.get_mut(&11).unwrap().xform[4] = frame as f32;
        apply(&mut p, &st, &[11]);
        assert_eq!(p.skip_readers.as_ref().unwrap().evaluated, 0);
        assert_eq!(p.skip_readers.as_ref().unwrap().claims_calls, 0);
    }
    st.items.get_mut(&20).unwrap().modulate[3] = 1.0;
    apply(&mut p, &st, &[20]);
    assert!(!p.items[&10].visible);
}

#[test]
fn candidate_claims_are_shared_and_reader_animation_never_lowers() {
    let mut st = scene();
    let mut later = st.items[&10].clone(); later.id = 15; later.draw_index = 15;
    st.items.insert(15, later); st.canvases.get_mut(&1).unwrap().items.insert(1, 15);
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert_eq!(p.skip_readers.as_ref().unwrap().claims_calls, 1,
        "one candidate must be lowered once for both readers");
    for frame in 1..5 {
        st.items.get_mut(&10).unwrap().xform[4] = frame as f32;
        st.items.get_mut(&15).unwrap().content_version += 1;
        apply(&mut p, &st, &[10, 15]);
        assert_eq!(p.skip_readers.as_ref().unwrap().claims_calls, 0);
        assert!(!p.items[&10].visible); assert!(!p.items[&15].visible);
    }
}

#[test]
fn animated_noncovering_mesh_backs_off_but_current_cover_reproves_now() {
    use render_stream_core::apply::payloads::{mesh_geometry, MeshBuffers};
    let mut st = scene();
    let mut dynamic = item(20, ON_ROOT, Commands::default());
    dynamic.commands.list.push(Command::Mesh { mesh: 1, tex: None,
        transform: geom::IDENTITY, modulate: [1.0; 4] });
    st.items.insert(20, dynamic);
    st.meshes.insert(1, Mesh { id: 1, origin: Origin::Created, adopted_content: None,
        status: EntryStatus::Ok, reason: None, version: 1, custom_aabb: [0.0; 6],
        surfaces: vec![MeshSurface { hash: None, body_sha256: Some(Hash([1; 32])),
            payload_bytes: 48, primitive: Primitive::Triangles, format: 1,
            vertex_count: 6, index_count: 0 }] });
    let provided = HashMap::new(); let library = HashMap::new();
    let dynamic = DynamicMeshes::default(); let mm = MmStore::default();
    let payloads = Payloads { provided: &provided, library: &library, dynamic: &dynamic,
        multimeshes: &mm, particle_emits: &[] };
    let vertex: Vec<u8> = [[0.0f32, 0.0], [64.0, 0.0], [0.0, 32.0],
        [64.0, 0.0], [64.0, 32.0], [0.0, 32.0]].into_iter()
        .flatten().flat_map(f32::to_le_bytes).collect();
    let attribute: Vec<u8> = (0..6).flat_map(|_| [255, 255, 255, 127]).collect();
    let geometry = mesh_geometry(Primitive::Triangles, 1 | (1 << 3),
        [0.0, 0.0, 0.0, 64.0, 32.0, 0.0], 6, 0,
        MeshBuffers { vertex: &vertex, attribute: &attribute, skin: &[], index: &[],
            uv_scale: [0.0; 4] }).unwrap();

    let opaque = std::cell::Cell::new(false);
    let mesh = |id| (id == 1).then(|| {
        let mut surface = geometry.clone();
        if opaque.get() { for color in surface.colors.as_mut().unwrap() { color[3] = 1.0; } }
        (vec![surface], [0.0, 0.0, 64.0, 32.0])
    });
    let mut skip = crate::skip_readers::SkipReaders::default();
    skip.update(&st, &Touched::default(), true, &payloads, &|_| None, &mesh,
        [0, 0, 64, 32], u32::MAX);
    assert_eq!(skip.claims_calls, 1); assert!(skip.hidden.is_empty());
    let mut calls = Vec::new();
    for frame in 2..=256 {
        st.meshes.get_mut(&1).unwrap().surfaces[0].body_sha256 = Some(Hash([frame as u8; 32]));
        let mut touched = Touched::default(); touched.meshes.insert(1);
        skip.update(&st, &touched, false, &payloads, &|_| None, &mesh,
            [0, 0, 64, 32], u32::MAX);
        calls.push(skip.claims_calls);
        assert!(skip.hidden.is_empty());
    }
    assert!(calls[..16].iter().sum::<usize>() > calls[191..255].iter().sum::<usize>(),
        "claims must decay under continuous non-covering mesh churn");
    assert!(calls[191..255].iter().sum::<usize>() <= 1, "backoff caps retries at once per 64 applies");
    // A new reader resets backoff. Both readers share the candidate proof.
    opaque.set(true);
    let mut later = st.items[&10].clone(); later.id = 15; later.draw_index = 15;
    st.items.insert(15, later); st.canvases.get_mut(&1).unwrap().items.insert(1, 15);
    let mut touched = Touched::default(); touched.items.insert(15); touched.meshes.insert(1);
    st.meshes.get_mut(&1).unwrap().surfaces[0].body_sha256 = Some(Hash([4; 32]));
    skip.update(&st, &touched, false, &payloads, &|_| None, &mesh,
        [0, 0, 64, 32], u32::MAX);
    assert_eq!(skip.claims_calls, 1); assert_eq!(skip.hidden.len(), 2);
    opaque.set(false);
    let mut touched = Touched::default(); touched.meshes.insert(1);
    st.meshes.get_mut(&1).unwrap().surfaces[0].body_sha256 = Some(Hash([5; 32]));
    skip.update(&st, &touched, false, &payloads, &|_| None, &mesh,
        [0, 0, 64, 32], u32::MAX);
    assert_eq!(skip.claims_calls, 1, "a changed current cover must reprove immediately");
    assert!(skip.hidden.is_empty(), "lost cover must restore both readers in the same apply");
}

#[test]
fn rejected_ancestor_edits_invalidate_lazy_candidate_chain() {
    let mut st = scene();
    let mut parent = item(15, ON_ROOT, Commands::default());
    parent.children.push(20); parent.modulate[3] = 0.5;
    st.items.insert(15, parent);
    st.items.get_mut(&20).unwrap().parent = Some(Parent { kind: ParentKind::Item, id: 15 });
    st.canvases.get_mut(&1).unwrap().items = vec![10, 15];
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert!(p.items[&10].visible);
    st.items.get_mut(&15).unwrap().modulate[3] = 1.0;
    apply(&mut p, &st, &[15]);
    assert!(!p.items[&10].visible);
    st.items.get_mut(&15).unwrap().xform[4] = 1.0;
    apply(&mut p, &st, &[15]);
    assert!(p.items[&10].visible, "a rejected empty ancestor must still invalidate its cover");
}

#[test]
fn inherited_reader_is_discovered_when_a_rejected_ancestor_changes() {
    let mut st = scene();
    st.items.get_mut(&10).unwrap().material = None;
    st.items.get_mut(&10).unwrap().use_parent_material = true;
    st.items.get_mut(&10).unwrap().parent = Some(Parent { kind: ParentKind::Item, id: 5 });
    let mut parent = item(5, ON_ROOT, Commands::default()); parent.children.push(10);
    st.items.insert(5, parent);
    st.canvases.get_mut(&1).unwrap().items = vec![5, 20];
    let mut p = planner(true); apply(&mut p, &st, &[]);
    assert_eq!(p.skip_readers.as_ref().unwrap().considered(), 0);
    st.items.get_mut(&5).unwrap().material = Some(1);
    apply(&mut p, &st, &[5]);
    assert_eq!(p.skip_readers.as_ref().unwrap().considered(), 2);
    assert!(!p.items[&10].visible);
    st.items.get_mut(&5).unwrap().material = None;
    apply(&mut p, &st, &[5]);
    assert!(p.items[&10].visible);
}

#[test]
fn parameters_only_replays_inherited_fill_when_coverage_or_shader_changes() {
    let mut st = scene();
    let shader = st.shaders.get_mut(&1).unwrap();
    shader.uses.clear();
    shader.source = Some(ShaderSource::Withheld);
    let parent = st.items.get_mut(&10).unwrap();
    parent.children.push(20);
    parent.commands = Commands::default();
    st.canvases.get_mut(&1).unwrap().items.retain(|id| *id != 20);
    let child = st.items.get_mut(&20).unwrap();
    child.parent = Some(Parent { kind: ParentKind::Item, id: 10 });
    child.use_parent_material = true;
    let mut p = planner(false);
    p.parameters_only = true;
    let first = apply(&mut p, &st, &[]);
    let rid = RidRef::Item(p.items[&20].handle).word();
    let has = |ops: &OpBuf, op: Op| ops.words.windows(2).any(|w| w == [op as u32, rid]);
    assert!(!has(&first, Op::AddRect));
    assert!(p.items[&20].screen_skip);
    st.items.get_mut(&10).unwrap().xform[4] = 1.0;
    assert!(has(&apply(&mut p, &st, &[10]), Op::AddRect));
    st.items.get_mut(&10).unwrap().xform[4] = 0.0;
    let cleared = apply(&mut p, &st, &[10]);
    assert!(has(&cleared, Op::ItemClear));
    assert!(!has(&cleared, Op::AddRect));
    st.materials.get_mut(&1).unwrap().shader = None;
    p.touched.materials.insert(1);
    assert!(has(&apply(&mut p, &st, &[]), Op::AddRect));
}

#[test]
fn parameters_only_keeps_builtin_blend_modes_without_host_code() {
    let mut st = scene();
    let shader = st.shaders.get_mut(&1).unwrap();
    shader.uses.clear();
    shader.builtin = Some(Builtin { blend_mode: BlendMode::Add, light_mode: LightMode::Unshaded,
        particles_animation: false });
    let mut p = planner(false);
    p.parameters_only = true;
    let codes = |ops: &OpBuf| -> Vec<String> {
        ops.words.windows(4).filter(|w| w[0] == Op::ShaderSetCode as u32)
            .filter_map(|w| ops.arena.get(w[2] as usize..w[2] as usize + w[3] as usize))
            .filter_map(|b| std::str::from_utf8(b).ok())
            .filter(|s| s.starts_with("shader_type ")).map(str::to_owned).collect()
    };
    let bound = |p: &Planner| p.materials[&1].shader;
    let first = apply(&mut p, &st, &[]);
    assert_eq!(codes(&first), ["shader_type canvas_item;\nrender_mode blend_add,unshaded;\n"]);
    assert_eq!(bound(&p), Some(p.shaders[&1].handle));
    assert!(codes(&apply(&mut p, &st, &[10])).is_empty(), "an unchanged shader is not sent again");

    // The same shader can change its template in place.
    let b = st.shaders.get_mut(&1).unwrap().builtin.as_mut().unwrap();
    (b.blend_mode, b.light_mode) = (BlendMode::PremulAlpha, LightMode::Normal);
    p.touched.shaders.insert(1);
    let changed = codes(&apply(&mut p, &st, &[]));
    assert_eq!(changed, ["shader_type canvas_item;\nrender_mode blend_premul_alpha;\n"]);

    // Custom code stays withheld, and the blend mode it replaces must not linger.
    st.shaders.get_mut(&1).unwrap().builtin = None;
    p.touched.shaders.insert(1);
    assert!(codes(&apply(&mut p, &st, &[])).is_empty());
    assert_eq!(bound(&p), None);
    assert!(p.shaders.is_empty());
}

#[test]
fn local_canvas_template_is_the_engines_text() {
    let dir = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../protocol/golden-24/sha256");
    let mut seen = 0;
    for file in std::fs::read_dir(dir).unwrap() {
        let bytes = std::fs::read(file.unwrap().path()).unwrap();
        let text = String::from_utf8_lossy(&bytes);
        if let Some((_, body)) = text.split_once("'s CanvasItemMaterial.\n\n") {
            let add = Builtin { blend_mode: BlendMode::Add, light_mode: LightMode::Normal,
                particles_animation: false };
            assert_eq!(body, materials::canvas_template(&add));
            seen += 1;
        }
    }
    assert_eq!(seen, 1);
    let sheet = materials::canvas_template(&Builtin { blend_mode: BlendMode::Mix,
        light_mode: LightMode::LightOnly, particles_animation: true });
    assert!(sheet.starts_with("shader_type canvas_item;\nrender_mode blend_mix,light_only;\n\
        uniform int particles_anim_h_frames;\n"));
}

#[test]
fn ordinary_movement_never_sets_z_and_lowering_restores_the_latest_host_values_once() {
    let mut st = scene();
    let mut p = planner(false);
    apply(&mut p, &st, &[]);
    let rid = RidRef::Item(p.items[&10].handle).word();
    let operations = |p: &mut Planner, z| {
        let mut ops = OpBuf::default();
        p.redraw_movement_rows(std::iter::once((10, geom::IDENTITY, z, true)), &mut ops);
        ops
    };
    let ordinary = operations(&mut p, None);
    assert_eq!(ordinary.rs_calls, 2, "transform and visibility only");
    let raised = operations(&mut p, Some(4096));
    assert_eq!(raised.rs_calls, 4);
    assert!(raised.words.windows(3).any(|w| w == [Op::ItemSetZRelative as u32, rid, 0]));
    let wire = st.items.get_mut(&10).unwrap();
    wire.z_index = 5;
    wire.z_relative = true;
    apply(&mut p, &st, &[10]);
    let lowered = operations(&mut p, None);
    assert!(lowered.words.windows(3).any(|w| w == [Op::ItemSetZRelative as u32, rid, 1]));
    assert!(lowered.words.windows(4).any(|w| w == [Op::ItemSetZIndex as u32, rid, 5, 0]));
    assert_eq!(operations(&mut p, None).rs_calls, 2);
    let mut cleared = OpBuf::default();
    p.redraw_movement_rows(std::iter::empty(), &mut cleared);
    assert_eq!(cleared.rs_calls, 2);
}

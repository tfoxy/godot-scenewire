//! Applier unit tests over hand-built resolved states (no decoder, no GPU).

use super::*;
use crate::state::*;

fn item(id: Id, parent: Parent, commands: Commands) -> Item {
    Item {
        id,
        origin: Origin::Created,
        parent: Some(parent),
        children: Vec::new(),
        visible: true,
        draw_index: id as i64,
        z_index: 0,
        z_relative: true,
        behind: false,
        clip: false,
        custom_rect: false,
        visibility_layer: 1,
        texture_filter: Filter::Default,
        texture_repeat: Repeat::Default,
        material: None,
        use_parent_material: false,
        instance_params: Vec::new(),
        canvas_group: None,
        copy_to_backbuffer: None,
        use_identity_transform: false,
        skeleton: None,
        light_mask: 1,
        content_version: 1,
        xform: geom::IDENTITY,
        modulate: [1.0; 4],
        self_modulate: [1.0; 4],
        custom_rect_rect: [0.0; 4],
        commands,
    }
}

fn rect_cmds(r: [f32; 4], c: [f32; 4]) -> Commands {
    Commands {
        list: vec![Command::Rect {
            aa: false,
            rect: r,
            color: c,
        }],
        ..Commands::default()
    }
}

fn root() -> Canvas {
    Canvas {
        id: 1,
        origin: Origin::RootQuery,
        root: true,
        attached: true,
        layer: 0,
        sublayer: 0,
        items: Vec::new(),
        xform: geom::IDENTITY,
        modulate: [1.0; 4],
    }
}

pub(super) fn viewport() -> Viewport {
    Viewport {
        width: 64,
        height: 32,
        clear: [0.2, 0.2, 0.4, 1.0],
        global_xform: geom::IDENTITY,
        cull_mask: 0xffff_ffff,
        format: Format::Rgb10A2,
    }
}

fn state_with(items: Vec<Item>) -> ResolvedState {
    let mut s = ResolvedState::empty(6);
    let mut c = root();
    for it in items {
        if it.parent.map(|p| p.kind) == Some(ParentKind::Canvas) {
            c.items.push(it.id);
        }
        s.items.insert(it.id, it);
    }
    s.canvases.insert(1, c);
    s
}

pub(super) fn full_delta(s: &ResolvedState) -> TxDelta {
    TxDelta {
        full: true,
        canvases_upserted: s.canvases.keys().copied().collect(),
        items_upserted: s.items.keys().copied().collect(),
        items_commands: s.items.keys().copied().collect(),
        ..TxDelta::default()
    }
}

const ON_ROOT: Parent = Parent {
    kind: ParentKind::Canvas,
    id: 1,
};

#[test]
fn two_rects_paint_in_draw_index_order_and_merge() {
    let s = state_with(vec![
        item(
            1,
            ON_ROOT,
            rect_cmds([0.0, 0.0, 4.0, 4.0], [1.0, 0.0, 0.0, 1.0]),
        ),
        item(
            2,
            ON_ROOT,
            rect_cmds([2.0, 2.0, 4.0, 4.0], [0.0, 1.0, 0.0, 1.0]),
        ),
    ]);
    let mut a = Applier::new(viewport());
    let store = PayloadStore::default();
    let st = a.apply(&s, &full_delta(&s), &store).clone();
    assert!(st.structural);
    assert_eq!(st.lowered_draws, 2);
    assert_eq!(st.emitted_draws, 2);
    assert_eq!(st.expected_calls, 1, "adjacent white-texel MIX draws merge");
    assert_eq!(a.list.vertices.len(), 8);
    assert_eq!(a.list.indices.len(), 12);
    // Paint order: item 1's quad then item 2's.
    assert_eq!(
        a.list.vertices[a.list.indices[0] as usize].color,
        [1.0, 0.0, 0.0, 1.0]
    );
    assert_eq!(
        a.list.vertices[a.list.indices[6] as usize].color,
        [0.0, 1.0, 0.0, 1.0]
    );
}

#[test]
fn transform_only_patch_moves_one_row_and_no_vertex() {
    let mut s = state_with(vec![
        item(1, ON_ROOT, rect_cmds([0.0, 0.0, 4.0, 4.0], [1.0; 4])),
        item(2, ON_ROOT, rect_cmds([0.0, 0.0, 4.0, 4.0], [1.0; 4])),
    ]);
    let mut a = Applier::new(viewport());
    // The assembly under test, not the cover walk (which would drop the covered rects).
    a.cover_walk = false;
    let store = PayloadStore::default();
    a.apply(&s, &full_delta(&s), &store);
    a.list.consumed();
    s.items.get_mut(&2).unwrap().xform = [1.0, 0.0, 0.0, 1.0, 5.0, 3.0];
    let delta = TxDelta {
        items_upserted: vec![2],
        ..TxDelta::default()
    };
    let st = a.apply(&s, &delta, &store).clone();
    assert!(!st.structural);
    assert_eq!(st.rows_written, 1);
    assert!(a.list.dirty.vertices.is_empty());
    assert!(a.list.dirty.indices.is_empty());
    assert!(!a.list.dirty.draws);
    assert_eq!(a.list.dirty.items.total(), 1);
    let row = a.list.items[a.items[&2].row as usize];
    assert_eq!(row.xform, [1.0, 0.0, 0.0, 1.0, 5.0, 3.0]);
}

#[test]
fn same_shape_content_change_rewrites_vertices_in_place() {
    let mut s = state_with(vec![item(
        1,
        ON_ROOT,
        rect_cmds([0.0, 0.0, 4.0, 4.0], [1.0; 4]),
    )]);
    let mut a = Applier::new(viewport());
    let store = PayloadStore::default();
    a.apply(&s, &full_delta(&s), &store);
    a.list.consumed();
    let it = s.items.get_mut(&1).unwrap();
    it.commands = rect_cmds([0.0, 0.0, 4.0, 4.0], [0.0, 0.0, 1.0, 1.0]);
    it.content_version = 2;
    let delta = TxDelta {
        items_upserted: vec![1],
        items_commands: vec![1],
        ..TxDelta::default()
    };
    let st = a.apply(&s, &delta, &store).clone();
    assert!(!st.structural);
    assert_eq!(st.relowered_in_place, 1);
    assert_eq!(a.list.dirty.vertices.total(), 4);
    assert!(a.list.dirty.indices.is_empty());
}

#[test]
fn behind_child_draws_before_parent_and_z_orders_items() {
    let mut parent = item(
        1,
        ON_ROOT,
        rect_cmds([0.0, 0.0, 4.0, 4.0], [1.0, 0.0, 0.0, 1.0]),
    );
    parent.children = vec![2, 3];
    let mut behind = item(
        2,
        Parent {
            kind: ParentKind::Item,
            id: 1,
        },
        rect_cmds([0.0, 0.0, 2.0, 2.0], [0.0, 1.0, 0.0, 1.0]),
    );
    behind.behind = true;
    let mut high = item(
        3,
        Parent {
            kind: ParentKind::Item,
            id: 1,
        },
        rect_cmds([0.0, 0.0, 1.0, 1.0], [0.0, 0.0, 1.0, 1.0]),
    );
    high.z_index = 1;
    let low = item(
        4,
        ON_ROOT,
        rect_cmds([0.0, 0.0, 1.0, 1.0], [1.0, 1.0, 0.0, 1.0]),
    );
    let s = state_with(vec![parent, behind, high, low]);
    let mut a = Applier::new(viewport());
    // The assembly under test, not the cover walk (which would drop the covered rects).
    a.cover_walk = false;
    a.apply(&s, &full_delta(&s), &PayloadStore::default());
    let colors: Vec<[f32; 4]> = a
        .list
        .draws
        .iter()
        .map(|d| a.list.vertices[a.list.indices[d.first_index as usize] as usize].color)
        .collect();
    // z 0: behind (green), parent (red), item 4 (yellow); z 1: item 3 (blue).
    assert_eq!(
        colors,
        vec![
            [0.0, 1.0, 0.0, 1.0],
            [1.0, 0.0, 0.0, 1.0],
            [1.0, 1.0, 0.0, 1.0],
            [0.0, 0.0, 1.0, 1.0]
        ]
    );
}

#[test]
fn clip_is_the_rounded_scissor_of_the_item_rect() {
    let mut clipper = item(1, ON_ROOT, rect_cmds([0.4, 0.6, 10.2, 5.0], [1.0; 4]));
    clipper.clip = true;
    clipper.children = vec![2];
    clipper.xform = [1.0, 0.0, 0.0, 1.0, 3.0, 2.0];
    let child = item(
        2,
        Parent {
            kind: ParentKind::Item,
            id: 1,
        },
        rect_cmds([0.0, 0.0, 40.0, 40.0], [1.0; 4]),
    );
    let s = state_with(vec![clipper, child]);
    let mut a = Applier::new(viewport());
    a.apply(&s, &full_delta(&s), &PayloadStore::default());
    for d in &a.list.draws {
        assert_eq!(d.flags & DRAW_SCISSOR, DRAW_SCISSOR);
        assert_eq!(d.scissor, [3, 3, 10, 5]);
    }
}

#[test]
fn invisible_subtree_and_alpha_cut_draw_nothing() {
    let mut hidden = item(1, ON_ROOT, rect_cmds([0.0, 0.0, 4.0, 4.0], [1.0; 4]));
    hidden.visible = false;
    let mut faint = item(2, ON_ROOT, rect_cmds([0.0, 0.0, 4.0, 4.0], [1.0; 4]));
    faint.modulate = [1.0, 1.0, 1.0, 0.005];
    let s = state_with(vec![hidden, faint]);
    let mut a = Applier::new(viewport());
    let st = a
        .apply(&s, &full_delta(&s), &PayloadStore::default())
        .clone();
    assert_eq!(st.emitted_draws, 0);
}

#[test]
fn texture_region_uses_texpixel_size_and_flips() {
    let mut s = state_with(vec![item(
        1,
        ON_ROOT,
        Commands {
            list: vec![Command::TextureRectRegion {
                tex: Some(5),
                transpose: false,
                clip_uv: false,
                rect: [10.0, 4.0, -8.0, 8.0],
                src: [8.0, 0.0, 8.0, 16.0],
                modulate: [1.0; 4],
            }],
            ..Commands::default()
        },
    )]);
    let hash = Hash([7; 32]);
    s.textures.insert(
        5,
        Texture {
            id: 5,
            origin: Origin::Created,
            adopted_content: None,
            kind: TextureKind::Image,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            hash: Some(hash),
            format: Some("RGBA8".into()),
            source_format: None,
            width: 16,
            height: 16,
            mipmaps: false,
            payload_bytes: 100,
            variants: Vec::new(),
            pending: Default::default(),
            size_override: None,
            viewport: None,
            target: None,
            canvas: None,
        },
    );
    let mut store = PayloadStore::default();
    store.textures.insert(
        hash,
        payloads::TexturePixels {
            width: 16,
            height: 16,
            rgba: vec![255; 16 * 16 * 4].into(),
            format: "RGBA8".into(),
            mipmaps: false,
            data_len: 16 * 16 * 4,
            encoded_len: 0,
            refetchable: false,
            released: false,
            level0_bytes: (16 * 16 * 4) as u64,
            lower: Default::default(),
            compressed: None,
            half: None,
            floats: None,
            opacity: None,
        },
    );
    let mut a = Applier::new(viewport());
    let st = a.apply(&s, &full_delta(&s), &store).clone();
    assert_eq!(st.texture_uploads, 1);
    assert_eq!(a.list.texture_ops.len(), 1);
    assert_eq!(a.list.draws[0].texture, 5);
    // Flip H keeps the position (sizes made positive in place): base (0,0) lands at the right edge, u = 0.5.
    let v0 = a.list.vertices[0];
    assert_eq!(v0.pos, [18.0, 4.0]);
    assert_eq!(v0.uv, [0.5, 0.0]);
    let v2 = a.list.vertices[2];
    assert_eq!(v2.pos, [10.0, 12.0]);
    assert_eq!(v2.uv, [1.0, 1.0]);
}

/// GRH: a fresh applier that replaces another after a live coding resync inherits the resident
/// textures, so the resync's full transaction uploads nothing the GPU already holds (the defect
/// re-queued every texture's pixels into the draw list's byte arena at once: +384 MB of wasm heap
/// on STS2 combat). A texture the new state no longer names is freed, as the native reconcile does.
#[test]
fn rebuilt_applier_inherits_resident_textures_and_uploads_nothing_again() {
    check_rebuilt_applier_resident_upload(true);
}

#[test]
fn rebuilt_applier_preserves_pending_resident_upload() {
    check_rebuilt_applier_resident_upload(false);
}

fn check_rebuilt_applier_resident_upload(consumed: bool) {
    let mut s = state_with(vec![item(
        1,
        ON_ROOT,
        Commands {
            list: vec![Command::TextureRectRegion {
                tex: Some(5),
                transpose: false,
                clip_uv: false,
                rect: [10.0, 4.0, 8.0, 8.0],
                src: [0.0, 0.0, 16.0, 16.0],
                modulate: [1.0; 4],
            }],
            ..Commands::default()
        },
    )]);
    let hash = Hash([7; 32]);
    let texture = |id: Id, hash: Hash| Texture {
        id,
        origin: Origin::Created,
        adopted_content: None,
        kind: TextureKind::Image,
        status: EntryStatus::Ok,
        reason: None,
        version: 1,
        hash: Some(hash),
        format: Some("RGBA8".into()),
        source_format: None,
        width: 16,
        height: 16,
        mipmaps: false,
        payload_bytes: 100,
        variants: Vec::new(),
        pending: Default::default(),
        size_override: None,
        viewport: None,
        target: None,
        canvas: None,
    };
    s.textures.insert(5, texture(5, hash));
    let mut store = PayloadStore::default();
    store.textures.insert(
        hash,
        payloads::TexturePixels {
            width: 16,
            height: 16,
            rgba: vec![255; 16 * 16 * 4].into(),
            format: "RGBA8".into(),
            mipmaps: false,
            data_len: 16 * 16 * 4,
            encoded_len: 0,
            refetchable: false,
            released: false,
            level0_bytes: (16 * 16 * 4) as u64,
            lower: Default::default(),
            compressed: None,
            half: None,
            floats: None,
            opacity: None,
        },
    );
    let mut old = Applier::new(viewport());
    assert_eq!(old.apply(&s, &full_delta(&s), &store).texture_uploads, 1);
    if consumed {
        old.list.consumed();
    }

    // Without inheritance the fresh applier uploads the texture again (the defect's shape). GLJ:
    // a first apply's upload shares the store's pixels, so nothing is copied into the arena; the
    // `arena-upload` sabotage copies them, as before GLJ.
    let mut fresh = Applier::new(viewport());
    let st = fresh.apply(&s, &full_delta(&s), &store).clone();
    assert_eq!((st.texture_uploads, fresh.list.queued_texture_bytes()), (1, (0, 1024)));
    let rgba = &store.textures[&hash].rgba;
    let retained = if consumed { 1 } else { 2 };
    assert_eq!(
        std::sync::Arc::strong_count(rgba),
        retained + 1,
        "the list holds the store's own pixels"
    );
    fresh.list.consumed();
    assert_eq!(std::sync::Arc::strong_count(rgba), retained, "consumed releases them");
    let mut copying = Applier::new(viewport());
    copying.sabotage.arena_upload = true;
    let st = copying.apply(&s, &full_delta(&s), &store).clone();
    assert_eq!((st.texture_uploads, copying.list.queued_texture_bytes()), (1, (1024, 0)));

    // The same full uploads nothing new; an unconsumed upload still reaches the executor.
    let mut rebuilt = Applier::new(viewport());
    rebuilt.inherit_residency(old);
    let st = rebuilt.apply(&s, &full_delta(&s), &store).clone();
    assert_eq!(st.texture_uploads, 0);
    assert_eq!(st.texture_frees, 0);
    if consumed {
        assert_eq!(rebuilt.list.queued_texture_bytes(), (0, 0));
        assert!(rebuilt.list.texture_ops.is_empty());
    } else {
        assert_eq!(rebuilt.list.queued_texture_bytes(), (0, 1024));
        assert_eq!(rebuilt.list.texture_ops.len(), 1);
        let (bytes, len) = rebuilt.list.texture_ops[0].byte_len().unwrap();
        assert_eq!(rebuilt.list.texture_data(bytes, len), Some(&rgba[..]));
    }
    assert_eq!(rebuilt.list.draws[0].texture, 5);

    // A texture the full no longer holds is freed (the native reconcile).
    let mut again = Applier::new(viewport());
    again.inherit_residency(rebuilt);
    s.textures.remove(&5);
    let st = again.apply(&s, &full_delta(&s), &store).clone();
    assert_eq!((st.texture_frees, st.texture_uploads), (1, 0));
}

#[test]
fn rebuilt_applier_preserves_pending_arena_texture_ops() {
    rebuilt_applier_preserves_pending_texture_ops(false, true);
}

#[test]
fn rebuilt_applier_preserves_pending_shared_texture_ops() {
    rebuilt_applier_preserves_pending_texture_ops(true, true);
}

#[test]
fn rebuilt_applier_preserves_pending_ops_without_residency() {
    rebuilt_applier_preserves_pending_texture_ops(false, false);
    rebuilt_applier_preserves_pending_texture_ops(true, false);
}

fn rebuilt_applier_preserves_pending_texture_ops(shared: bool, residency: bool) {
    use gsw_canvas_draw_list::CompressedFormat;

    let mut old = Applier::new(viewport());
    let rgba: gsw_canvas_draw_list::SharedBytes = vec![11, 22, 33, 44].into();
    let half: gsw_canvas_draw_list::SharedBytes = vec![55; 8].into();
    let block: gsw_canvas_draw_list::SharedBytes = vec![66; 8].into();
    if shared {
        old.list.upload_texture_shared(5, 1, 1, rgba.clone());
    } else {
        old.list.upload_texture(5, 1, 1, &rgba);
    }
    old.list.free_texture(6);
    old.list.set_texture_size(5, 32, 16);
    if shared {
        old.list.upload_half_texture_shared(7, 1, 1, half.clone());
        old.list.upload_compressed_texture_shared(8, 4, 4, CompressedFormat::Dxt1, block.clone());
    } else {
        old.list.upload_half_texture(7, 1, 1, &half);
        old.list.upload_compressed_texture(8, 4, 4, CompressedFormat::Dxt1, &block);
    }
    old.list.alias_surface(9, 10);
    let expected_ops = old.list.texture_ops.clone();
    let expected_bytes = old.list.queued_texture_bytes();
    let arena_ptr = old.list.texture_bytes.as_ptr();

    let mut rebuilt = Applier::new(viewport());
    if residency {
        rebuilt.inherit_residency(old);
        assert_eq!(rebuilt.list.texture_sizes.get(&5), Some(&[32, 16]));
    } else {
        rebuilt.inherit_pending_texture_ops(&mut old);
        assert!(old.list.texture_ops.is_empty());
        assert_eq!(old.list.queued_texture_bytes(), (0, 0));
        assert!(rebuilt.list.texture_sizes.is_empty());
    }
    assert_eq!(
        rebuilt.list.texture_ops,
        expected_ops,
        "all pending ops survive in order"
    );
    assert_eq!(rebuilt.list.queued_texture_bytes(), expected_bytes);
    if shared {
        assert!(std::sync::Arc::ptr_eq(&rebuilt.list.texture_shared[0], &rgba));
    } else {
        assert_eq!(
            rebuilt.list.texture_bytes.as_ptr(),
            arena_ptr,
            "move the arena without copying"
        );
    }

    // New operations must follow the inherited ones, with both stores still addressable.
    rebuilt.list.upload_texture(11, 1, 1, &[77; 4]);
    rebuilt.list.upload_texture_shared(12, 1, 1, vec![88; 4].into());
    assert_eq!(&rebuilt.list.texture_ops[..expected_ops.len()], expected_ops);
    let expected_pixels: [&[u8]; 5] = [&rgba, &half, &block, &[77; 4], &[88; 4]];
    for (op, pixels) in rebuilt.list.texture_ops.iter()
        .filter(|op| op.byte_len().is_some())
        .zip(expected_pixels)
    {
        let (bytes, len) = op.byte_len().unwrap();
        assert_eq!(rebuilt.list.texture_data(bytes, len), Some(pixels));
    }
    rebuilt.list.consumed();
    assert!(rebuilt.list.texture_ops.is_empty());
    assert_eq!(rebuilt.list.queued_texture_bytes(), (0, 0));
    assert_eq!(std::sync::Arc::strong_count(&rgba), 1);
}

#[test]
fn custom_rect_off_screen_hides_on_screen_content_and_moving_on_screen_reassembles() {
    // _attach_canvas_item_for_draw: the item's global rect (here its custom rect) must touch the
    // viewport for the item to draw, whatever its commands cover (gate 3's `cull` region).
    // PH2: the walk parks the off-screen item, so coming on screen (and going off again) flips
    // its entry and re-assembles; under `move_walks` (the oracle) it re-walks.
    for move_walks in [false, true] {
        let mut it = item(1, ON_ROOT, rect_cmds([0.0, 0.0, 8.0, 8.0], [1.0; 4]));
        it.custom_rect = true;
        it.custom_rect_rect = [-100.0, 0.0, 10.0, 10.0];
        let mut s = state_with(vec![it]);
        let mut a = Applier::new(viewport());
        // The assembly under test, not the cover walk (which would drop the covered rects).
        a.cover_walk = false;
        a.move_walks = move_walks;
        let store = PayloadStore::default();
        a.apply(&s, &full_delta(&s), &store);
        a.list.consumed();
        assert!(a.list.draws.is_empty());
        // Touching the viewport's edge counts (Rect2::intersects with borders).
        s.items.get_mut(&1).unwrap().xform = [1.0, 0.0, 0.0, 1.0, 90.0, 0.0];
        let delta = TxDelta {
            items_upserted: vec![1],
            ..TxDelta::default()
        };
        let st = a.apply(&s, &delta, &store).clone();
        a.list.consumed();
        assert_eq!(a.list.draws.len(), 1);
        if move_walks {
            assert!(st.structural, "coming on screen re-walks");
        } else {
            assert!(!st.structural && st.reassembled, "coming on screen re-assembles");
            assert_eq!(st.why, Why::MOVE_ATTACH);
        }
        // And off again.
        s.items.get_mut(&1).unwrap().xform = [1.0, 0.0, 0.0, 1.0, 0.0, 0.0];
        let st = a.apply(&s, &delta, &store).clone();
        assert!(a.list.draws.is_empty());
        assert_eq!(st.structural, move_walks);
    }
}

#[test]
fn clip_uv_splits_the_quad_where_the_uv_meets_the_half_texel_inset() {
    let mut cmds = Commands::default();
    cmds.list.push(Command::TextureRectRegion {
        tex: Some(5),
        transpose: false,
        clip_uv: true,
        rect: [0.0, 0.0, 32.0, 32.0],
        src: [4.0, 0.0, 8.0, 8.0],
        modulate: [1.0; 4],
    });
    let mut s = state_with(vec![item(1, ON_ROOT, cmds)]);
    let hash = Hash([7; 32]);
    s.textures.insert(
        5,
        Texture {
            id: 5,
            origin: Origin::Created,
            adopted_content: None,
            kind: TextureKind::Image,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            hash: Some(hash),
            format: Some("RGBA8".into()),
            source_format: None,
            width: 16,
            height: 16,
            mipmaps: false,
            payload_bytes: 100,
            variants: Vec::new(),
            pending: Default::default(),
            size_override: None,
            viewport: None,
            target: None,
            canvas: None,
        },
    );
    let mut store = PayloadStore::default();
    store.textures.insert(
        hash,
        payloads::TexturePixels {
            width: 16,
            height: 16,
            rgba: vec![255; 16 * 16 * 4].into(),
            format: "RGBA8".into(),
            mipmaps: false,
            data_len: 16 * 16 * 4,
            encoded_len: 0,
            refetchable: false,
            released: false,
            level0_bytes: (16 * 16 * 4) as u64,
            lower: Default::default(),
            compressed: None,
            half: None,
            floats: None,
            opacity: None,
        },
    );
    let mut a = Applier::new(viewport());
    a.apply(&s, &full_delta(&s), &store);
    // 3 × 3 cells of 4 vertices; UVs clamped to [4.5, 11.5] / 16 and [0.5, 7.5] / 16.
    assert_eq!(a.list.vertices.len(), 36);
    let (lo, hi) = (4.5 / 16.0, 11.5 / 16.0);
    for v in &a.list.vertices {
        assert!(v.uv[0] >= lo - 1e-7 && v.uv[0] <= hi + 1e-7, "{:?}", v.uv);
        assert!(v.uv[1] >= 0.5 / 16.0 - 1e-7 && v.uv[1] <= 7.5 / 16.0 + 1e-7);
    }
    // The cut is where the uv reaches the inset: half a texel of 8 is 1/16 of the 32-px rect.
    assert!(a.list.vertices.iter().any(|v| (v.pos[0] - 2.0).abs() < 1e-5));
    assert!(a.list.vertices.iter().any(|v| (v.pos[0] - 30.0).abs() < 1e-5));
}

/// The cover walk: a full-viewport opaque rect leaves the rect under it out of the list, a
/// rows-only move that uncovers it brings it back (and marks the table and call count), and the
/// walk can be turned off.
#[test]
fn an_opaque_cover_leaves_what_it_hides_out_of_the_list() {
    let mut s = state_with(vec![
        item(
            1,
            ON_ROOT,
            rect_cmds([2.0, 2.0, 4.0, 4.0], [1.0, 0.0, 0.0, 0.5]),
        ),
        item(
            2,
            ON_ROOT,
            rect_cmds([0.0, 0.0, 64.0, 32.0], [0.0, 1.0, 0.0, 1.0]),
        ),
        item(
            3,
            ON_ROOT,
            rect_cmds([8.0, 8.0, 4.0, 4.0], [0.0, 0.0, 1.0, 0.5]),
        ),
    ]);
    let store = PayloadStore::default();
    let mut a = Applier::new(viewport());
    // The 64x32 viewport is below the default smallest cover.
    a.set_cover_min_area(0);
    let st = a.apply(&s, &full_delta(&s), &store).clone();
    assert_eq!((st.covered_draws, st.emitted_draws), (1, 2));
    let mut off = Applier::new(viewport());
    off.cover_walk = false;
    assert_eq!(off.apply(&s, &full_delta(&s), &store).emitted_draws, 3);
    assert_eq!(a.assembled_draws().len(), 3);
    a.list.consumed();
    // Move the cover right by 10: item 1 shows again, without a walk.
    s.items.get_mut(&2).unwrap().xform = [1.0, 0.0, 0.0, 1.0, 10.0, 0.0];
    let delta = TxDelta {
        items_upserted: vec![2],
        ..TxDelta::default()
    };
    let st = a.apply(&s, &delta, &store).clone();
    assert!(!st.structural && !st.reassembled);
    assert_eq!((st.covered_draws, st.emitted_draws), (0, 3));
    assert!(a.list.dirty.draws);
    assert_eq!(st.expected_calls, a.list.merged_draw_count() as u32);
    a.list.consumed();
    // Back: covered again.
    s.items.get_mut(&2).unwrap().xform = geom::IDENTITY;
    let st = a.apply(&s, &delta, &store).clone();
    assert_eq!((st.covered_draws, st.emitted_draws), (1, 2));
    assert!(a.list.dirty.draws);
    a.list.consumed();
    // Nothing moves: the table stays as the executor has it.
    let st = a.apply(&s, &TxDelta::default(), &store).clone();
    assert_eq!(st.emitted_draws, 2);
    assert!(!a.list.dirty.draws);
}

/// Deferred tile switches refresh depth tables even without another transaction.
#[test]
fn cover_tiles_switch_matches_fresh_replay() {
    use sha2::{Digest, Sha256};
    fn make() -> Applier {
        let mut vp = viewport();
        vp.width = 256;
        vp.height = 256;
        let mut a = Applier::new(vp);
        a.set_deferred_cover(true);
        a.set_cover_min_area(0);
        a.set_cover_tiles_min_hidden(1);
        a
    }
    let mut states = Vec::new();
    let mut s = state_with(vec![
        item(1, ON_ROOT, rect_cmds([0.0, 0.0, 256.0, 256.0], [1.0, 0.0, 0.0, 0.5])),
        item(2, ON_ROOT, rect_cmds([0.0, 0.0, 160.0, 256.0], [0.0, 1.0, 0.0, 1.0])),
        // Exercise the whole-draw compaction/shown memo beside the depth tables.
        item(3, ON_ROOT, rect_cmds([8.0, 8.0, 4.0, 4.0], [1.0, 0.0, 0.0, 0.5])),
        item(4, ON_ROOT, rect_cmds([0.0, 0.0, 160.0, 256.0], [0.0, 0.0, 1.0, 1.0])),
    ]);
    let store = PayloadStore::default();
    let mut a = make();
    for (step, on) in [true, false, false, true].into_iter().enumerate() {
        a.list.consumed();
        a.set_cover_tiles(on);
        if step == 1 || step == 3 {
            assert!(a.list.dirty.draws, "a switch must reach the executor");
            assert!(a.settle_cover(), "a switch must settle without an apply");
            assert_eq!(a.list.depth_tiles.is_empty(), !on);
            assert_eq!(a.list.depth_draws.is_empty(), !on);
        }
        let dirt = a.list.dirty.draws;
        a.set_cover_tiles(on);
        assert_eq!(a.list.dirty.draws, dirt, "same setting is a no-op");
        assert!(!a.cover_due());
        // Move an owner while off, then restore it on re-enable.
        s.items.get_mut(&4).unwrap().xform[4] = if step == 2 { 32.0 } else { 0.0 };
        let delta = if step == 0 { full_delta(&s) } else {
            TxDelta { items_upserted: vec![4], ..TxDelta::default() }
        };
        a.apply(&s, &delta, &store);
        a.settle_cover();
        let mut fresh = make();
        // The tile memo starts empty on re-enable. Replay earlier applies with tiles off.
        fresh.set_cover_tiles(on && states.is_empty());
        for (state, delta) in &states {
            fresh.list.consumed();
            fresh.apply(state, delta, &store);
            fresh.settle_cover();
        }
        fresh.list.consumed();
        fresh.set_cover_tiles(on);
        if step > 0 && on {
            fresh.settle_cover();
        }
        fresh.apply(&s, &delta, &store);
        fresh.settle_cover();
        states.push((s.clone(), delta));
        assert_eq!(a.list.depth_tiles, fresh.list.depth_tiles, "step {step}");
        assert_eq!(a.list.depth_draws, fresh.list.depth_draws, "step {step}");
        if step == 0 {
            assert!(!a.list.depth_tiles.is_empty());
            assert!(!a.list.depth_draws.is_empty());
        }
        if !on {
            assert!(a.list.depth_tiles.is_empty());
            assert!(a.list.depth_draws.is_empty());
        }
        assert!(a.cover_recheck());
        // Compare all executor fields after consumption: toggles deliberately add dirt that
        // a replay with a fixed setting does not have.
        a.list.consumed();
        fresh.list.consumed();
        assert_eq!(Sha256::digest(format!("{:?}", a.list)),
            Sha256::digest(format!("{:?}", fresh.list)), "step {step}");
    }
}

/// Eager switches must not leave deferred work that restores the unculled surface table.
#[test]
fn cover_tiles_eager_switch_keeps_surface_root_culled() {
    use sha2::{Digest, Sha256};
    fn make() -> Applier {
        let mut a = Applier::new(viewport());
        a.set_cover_min_area(0);
        a
    }
    let mut s = super::surface_tests::scene();
    s.canvases.get_mut(&1).unwrap().items.extend([11, 12]);
    s.items.insert(11, item(11, ON_ROOT,
        rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0, 0.0, 0.0, 0.5])));
    s.items.insert(12, item(12, ON_ROOT,
        rect_cmds([0.0, 0.0, 64.0, 32.0], [0.0, 1.0, 0.0, 1.0])));
    let store = PayloadStore::default();
    let mut a = make();
    let mut deltas = Vec::new();
    for (step, on) in [false, true, false].into_iter().enumerate() {
        a.list.consumed();
        a.set_cover_tiles(on);
        assert!(!a.cover_due(), "eager switches must not queue deferred cover work");
        let mut delta = if step == 0 { full_delta(&s) } else {
            TxDelta { items_upserted: vec![12], ..TxDelta::default() }
        };
        if step == 0 {
            delta.textures_upserted = s.textures.keys().copied().collect();
        }
        deltas.push(delta.clone());
        // Deliberately never settle: eager callers execute the list produced by apply.
        a.apply(&s, &delta, &store);
        assert!(!a.cover_due());
        assert_eq!(a.list.draws.len(), 1, "the opaque root hides the viewport draw");
        let mut fresh = make();
        fresh.set_cover_tiles(on);
        for delta in &deltas {
            fresh.list.consumed();
            fresh.apply(&s, delta, &store);
        }
        assert_eq!(a.list.depth_tiles, fresh.list.depth_tiles);
        assert_eq!(a.list.depth_draws, fresh.list.depth_draws);
        if !on {
            assert!(a.list.depth_tiles.is_empty());
            assert!(a.list.depth_draws.is_empty());
        }
        a.list.consumed();
        fresh.list.consumed();
        assert_eq!(Sha256::digest(format!("{:?}", a.list)),
            Sha256::digest(format!("{:?}", fresh.list)), "step {step}");
    }
}

/// A textured cover counts only when every texel its draw samples is opaque: an atlas region
/// inside a transparent frame covers, one translucent texel in it does not.
#[test]
fn a_textured_cover_needs_every_sampled_texel_opaque() {
    for hole in [false, true] {
        let mut s = state_with(vec![
            item(
                1,
                ON_ROOT,
                rect_cmds([2.0, 2.0, 4.0, 4.0], [1.0, 0.0, 0.0, 1.0]),
            ),
            item(
                2,
                ON_ROOT,
                Commands {
                    list: vec![Command::TextureRectRegion {
                        tex: Some(5),
                        transpose: false,
                        clip_uv: false,
                        rect: [0.0, 0.0, 64.0, 32.0],
                        src: [4.0, 4.0, 8.0, 8.0],
                        modulate: [1.0; 4],
                    }],
                    ..Commands::default()
                },
            ),
        ]);
        let hash = Hash([9; 32]);
        s.textures.insert(
            5,
            Texture {
                id: 5,
                origin: Origin::Created,
                adopted_content: None,
                kind: TextureKind::Image,
                status: EntryStatus::Ok,
                reason: None,
                version: 1,
                hash: Some(hash),
                format: Some("RGBA8".into()),
                source_format: None,
                width: 16,
                height: 16,
                mipmaps: false,
                payload_bytes: 1024,
                variants: Vec::new(),
                pending: Default::default(),
                size_override: None,
                canvas: None,
                target: None,
                viewport: None,
            },
        );
        // A 16x16 texture: a transparent 2-texel frame around an opaque core.
        let mut px = vec![255u8; 16 * 16 * 4];
        for y in 0..16 {
            for x in 0..16 {
                if !(2..14).contains(&x) || !(2..14).contains(&y) || (hole && (x, y) == (8, 8)) {
                    px[4 * (y * 16 + x) + 3] = 0;
                }
            }
        }
        let mut store = PayloadStore::default();
        store.textures.insert(
            hash,
            payloads::TexturePixels {
                width: 16,
                height: 16,
                rgba: px.into(),
                format: "RGBA8".into(),
                mipmaps: false,
                data_len: 16 * 16 * 4,
                encoded_len: 0,
                refetchable: false,
                released: false,
                level0_bytes: (16 * 16 * 4) as u64,
                lower: Default::default(),
                compressed: None,
                half: None,
                floats: None,
                opacity: None,
            }
            .with_opacity(),
        );
        let mut a = Applier::new(viewport());
        a.set_cover_min_area(0);
        let st = a.apply(&s, &full_delta(&s), &store).clone();
        assert_eq!(st.covered_draws, u32::from(!hole), "hole {hole}");
    }
}

fn map_body(flags: u8, mask: u64) -> Vec<u8> {
    let mut b = crate::payload::GOM1_MAGIC.to_vec();
    b.extend_from_slice(&16u32.to_le_bytes());
    b.extend_from_slice(&16u32.to_le_bytes());
    b.extend_from_slice(&[2, flags]);
    if flags == 0 {
        b.push(3);
        b.extend_from_slice(&mask.to_le_bytes());
    }
    b
}

fn block_map_scene(map: Hash, bytes: usize) -> ResolvedState {
    let mut s = state_with(vec![
        item(1, ON_ROOT, rect_cmds([2., 2., 4., 4.], [1., 0., 0., 1.])),
        item(2, ON_ROOT, Commands {
            list: vec![Command::TextureRectRegion {
                tex: Some(5), transpose: false, clip_uv: false,
                rect: [0., 0., 64., 32.], src: [5., 5., 6., 6.], modulate: [1.; 4],
            }], ..Commands::default()
        }),
    ]);
    s.textures.insert(5, Texture {
        id: 5, origin: Origin::Created, adopted_content: None, kind: TextureKind::Image,
        status: EntryStatus::Ok, reason: None, version: 1, hash: Some(Hash([8; 32])),
        format: Some("RGBA8".into()), source_format: None, width: 16, height: 16,
        mipmaps: false, payload_bytes: 1024,
        variants: vec![TextureVariant {
            encoding: VariantEncoding::Block, hash: Hash([9; 32]), payload_bytes: 256,
            format: Some("DXT5".into()), params: None, opacity: Some((map, bytes as u64)),
        }], pending: Default::default(), size_override: None, canvas: None, target: None, viewport: None,
    });
    s
}

fn block_map_store(on: bool, body: &[u8]) -> PayloadStore {
    let mut p = PayloadStore::default();
    p.set_opacity_maps(on);
    p.textures.insert(Hash([9; 32]),
        payloads::texture_block_level0("DXT5", 16, 16, &[0; 256]).unwrap().unwrap());
    p.provide(body, &crate::wire::sha256(body), 20, true).unwrap();
    p
}

fn block_map_applier() -> Applier {
    let mut a = Applier::new(viewport());
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,decoded", "s3tc").unwrap();
    a.stream_version = 20;
    a.set_cover_min_area(0);
    a
}

#[test]
fn block_map_opaque_proves_cover_and_maps_off_preserves_list() {
    let body = map_body(1, 0);
    let mut s = block_map_scene(crate::wire::sha256(&body), body.len());
    let mut on = block_map_store(true, &body);
    on.prepare_opacity_maps(&s);
    let table = on.textures[&Hash([9; 32])].opacity.as_ref().unwrap();
    assert!(table.all());
    assert!(table.nonzero().is_none());
    let id = table.id();
    on.prepare_opacity_maps(&s);
    assert_eq!(on.textures[&Hash([9; 32])].opacity.as_ref().unwrap().id(), id);
    let mut a = block_map_applier();
    assert_eq!(a.apply(&s, &full_delta(&s), &on).covered_draws, 1);

    let mut off = block_map_store(false, &body);
    off.prepare_opacity_maps(&s);
    let mut before = block_map_applier();
    before.apply(&s, &full_delta(&s), &off);
    assert_eq!(before.stats.covered_draws, 0);
    before.list.consumed();
    let baseline = format!("{:?}", before.list);
    s.textures.get_mut(&5).unwrap().variants[0].opacity = None;
    let mut unchanged = block_map_applier();
    unchanged.apply(&s, &full_delta(&s), &off);
    unchanged.list.consumed();
    assert_eq!(format!("{:?}", unchanged.list), baseline);
}

#[test]
fn block_map_mixed_matches_rgba_cells_and_254_fails_closed() {
    use gsw_canvas_draw_list::opacity::Opacity;
    for hole in [false, true] {
        let mut rgba = vec![255; 16 * 16 * 4];
        let mut mask = 0u64;
        for cy in 0..4usize {
            for cx in 0..4usize {
                let opaque = (1..3).contains(&cx) && (1..3).contains(&cy)
                    && !(hole && (cx, cy) == (2, 2));
                if opaque { mask |= 1 << (cy * 8 + cx); }
                for y in cy * 4..cy * 4 + 4 {
                    for x in cx * 4..cx * 4 + 4 {
                        if !(1..3).contains(&cx) || !(1..3).contains(&cy) {
                            rgba[4 * (y * 16 + x) + 3] = 0;
                        }
                    }
                }
            }
        }
        if hole { rgba[4 * (8 * 16 + 8) + 3] = 254; }
        let body = map_body(0, mask);
        let s = block_map_scene(crate::wire::sha256(&body), body.len());
        let mut p = block_map_store(true, &body);
        p.prepare_opacity_maps(&s);
        let map = p.textures[&Hash([9; 32])].opacity.as_ref().unwrap();
        let oracle = Opacity::from_rgba8(16, 16, &rgba);
        for y0 in (0..16).step_by(4) {
            for x0 in (0..16).step_by(4) {
                for y1 in (y0 + 4..=16).step_by(4) {
                    for x1 in (x0 + 4..=16).step_by(4) {
                        assert_eq!(map.region(x0, y0, x1 - 1, y1 - 1),
                            oracle.region(x0, y0, x1 - 1, y1 - 1));
                    }
                }
            }
        }
        assert!(!map.region(0, 0, 4, 4));
        assert_eq!(map.region(4, 4, 11, 11), !hole);
        if hole {
            assert!(oracle.region(9, 9, 10, 10));
            assert!(!map.region(9, 9, 10, 10), "a clear cell proves none of its texels");
        }
        let mut a = block_map_applier();
        assert_eq!(a.apply(&s, &full_delta(&s), &p).covered_draws, u32::from(!hole));
    }
}

#[test]
fn uastc_map_matches_decoded_cover_only_on_astc() {
    let body = map_body(1, 0);
    let hash = crate::wire::sha256(&body);
    let mut s = block_map_scene(hash, body.len());
    let v = &mut s.textures.get_mut(&5).unwrap().variants[0];
    v.encoding = VariantEncoding::Uastc;
    v.format = None;
    let mut p = PayloadStore::default();
    p.set_opacity_maps(true);
    let decoded = payloads::texture_rgba8("RGBA8", 16, 16, &[255; 1024]).unwrap();
    p.textures.insert(Hash([8; 32]), decoded.clone());
    let mut a = Applier::new(viewport());
    a.stream_version = 23;
    a.set_cover_min_area(0);
    let expected = a.apply(&s, &full_delta(&s), &p).covered_draws;
    assert_eq!(expected, 1);

    let variant = Hash([9; 32]);
    for (family, format, size) in [
        ("astc", "ASTC_4x4", 256),
        ("etc2", "ETC2_RGBA8", 256),
        ("astc", "ETC2_RGBA8", 256),
        ("none", "RGBA8", 1024),
    ] {
        let astc = format == "ASTC_4x4";
        let mut a = Applier::new(viewport());
        a.stream_version = 23;
        a.set_cover_min_area(0);
        a.delivery = crate::delivery::DeliveryPrefs::parse("uastc,decoded", family).unwrap();
        let delta = full_delta(&s);
        a.prepare(&s, &delta);
        let mut needed = Vec::new();
        p.textures.remove(&variant);
        a.needed(&s, &delta, &p, &mut needed);
        assert_eq!(needed, if family == "astc" { vec![variant, hash] } else { vec![variant] });

        p.textures.insert(
            variant,
            payloads::texture_transcoded(format, 16, 16, false, &vec![255; size]).unwrap(),
        );
        a.needed(&s, &delta, &p, &mut needed);
        assert_eq!(needed, if astc { vec![hash] } else { vec![] });
        p.provide(&body, &hash, 23, true).unwrap();
        p.prepare_opacity_maps(&s);
        let table = p.textures[&variant].opacity.as_ref();
        assert_eq!(table.is_some(), astc, "{format}");
        if let Some(table) = table {
            assert_eq!(table.all(), decoded.opacity.as_ref().unwrap().all());
        }
        assert_eq!(a.apply(&s, &delta, &p).covered_draws, if astc { expected } else { 0 });
        p.release(&hash);
    }
}

#[test]
fn block_map_late_replacement_mismatch_and_disable_refresh_resident() {
    let opaque = map_body(1, 0);
    let opaque_hash = crate::wire::sha256(&opaque);
    let mut s = block_map_scene(opaque_hash, opaque.len());
    let mut p = block_map_store(true, &opaque);
    p.release(&opaque_hash);
    p.prepare_opacity_maps(&s);
    assert_eq!(p.opacity_map_missing, 1);
    assert!(p.textures[&Hash([9; 32])].opacity.is_none());
    let mut a = block_map_applier();
    assert_eq!(a.apply(&s, &full_delta(&s), &p).covered_draws, 0);
    assert_eq!(a.stats.texture_uploads, 1);
    p.provide(&opaque, &opaque_hash, 20, true).unwrap();
    p.prepare_opacity_maps(&s);
    a.list.consumed();
    assert_eq!(a.apply(&s, &TxDelta::default(), &p).covered_draws, 1);
    assert_eq!(a.stats.texture_uploads, 0);
    let first_id = p.textures[&Hash([9; 32])].opacity.as_ref().unwrap().id();

    let zero = map_body(2, 0);
    let zero_hash = crate::wire::sha256(&zero);
    s.textures.get_mut(&5).unwrap().variants[0].opacity = Some((zero_hash, zero.len() as u64));
    p.prepare_opacity_maps(&s);
    a.list.consumed();
    assert_eq!(a.apply(&s, &TxDelta::default(), &p).covered_draws, 0);
    p.provide(&zero, &zero_hash, 20, true).unwrap();
    p.prepare_opacity_maps(&s);
    let table = p.textures[&Hash([9; 32])].opacity.as_ref().unwrap();
    assert!(!table.any());
    assert_ne!(table.id(), first_id);
    assert!(table.nonzero().is_none());

    let mut wrong = opaque.clone();
    wrong[8..12].copy_from_slice(&32u32.to_le_bytes());
    let wrong_hash = crate::wire::sha256(&wrong);
    s.textures.get_mut(&5).unwrap().variants[0].opacity = Some((wrong_hash, wrong.len() as u64));
    p.provide(&wrong, &wrong_hash, 20, true).unwrap();
    p.prepare_opacity_maps(&s);
    assert_eq!(p.opacity_map_mismatched, 1);
    assert!(p.textures[&Hash([9; 32])].opacity.is_none());
    s.textures.get_mut(&5).unwrap().variants[0].opacity = Some((opaque_hash, opaque.len() as u64));
    p.prepare_opacity_maps(&s);
    a.list.consumed();
    assert_eq!(a.apply(&s, &TxDelta::default(), &p).covered_draws, 1);
    p.set_opacity_maps(false);
    a.list.consumed();
    assert_eq!(a.apply(&s, &TxDelta::default(), &p).covered_draws, 0);
}

#[test]
fn block_map_fetch_only_for_enabled_selected_blocks_and_rgba_keeps_own_table() {
    let body = map_body(1, 0);
    let hash = crate::wire::sha256(&body);
    let mut s = block_map_scene(hash, body.len());
    let mut p = block_map_store(false, &body);
    let mut a = block_map_applier();
    a.prepare(&s, &full_delta(&s));
    let mut needed = Vec::new();
    a.needed(&s, &full_delta(&s), &p, &mut needed);
    assert!(needed.is_empty());
    p.set_opacity_maps(true);
    a.needed(&s, &full_delta(&s), &p, &mut needed);
    assert_eq!(needed, vec![hash]);
    let mut referenced = std::collections::HashSet::from([Hash([9; 32])]);
    p.protect_opacity_maps(&s, &mut referenced);
    assert!(referenced.contains(&hash));
    a.apply(&s, &full_delta(&s), &p);
    a.prepare(&s, &TxDelta::default());
    a.needed(&s, &TxDelta::default(), &p, &mut needed);
    assert_eq!(needed, vec![hash], "a resident block still needs its late map");
    a.delivery = crate::delivery::DeliveryPrefs::default();
    a.delivery.upgrade = true;
    let delta = TxDelta { textures_upserted: vec![5], ..full_delta(&s) };
    a.prepare(&s, &delta);
    a.needed(&s, &delta, &p, &mut needed);
    assert_eq!(needed, vec![Hash([8; 32])]);

    p.provide(&body, &hash, 20, true).unwrap();
    p.textures.insert(Hash([9; 32]), payloads::texture_transcoded("RGBA8", 16, 16, false, &[255; 1024]).unwrap());
    let id = p.textures[&Hash([9; 32])].opacity.as_ref().unwrap().id();
    p.prepare_opacity_maps(&s);
    assert_eq!(p.textures[&Hash([9; 32])].opacity.as_ref().unwrap().id(), id);
    // The bytes of a compressed UASTC transcode are not the source block variant's proof.
    p.textures.insert(Hash([9; 32]), payloads::texture_transcoded("DXT5", 16, 16, false, &[0; 256]).unwrap());
    let v = &mut s.textures.get_mut(&5).unwrap().variants[0];
    v.encoding = VariantEncoding::Uastc;
    v.opacity = None;
    p.prepare_opacity_maps(&s);
    assert!(p.textures[&Hash([9; 32])].opacity.is_none());
}

#[test]
fn viewport_resize_matches_fresh_replay() {
    let store = PayloadStore::default();
    for (deferred, pending) in [(false, false), (true, false), (false, true), (true, true)] {
        let mut s = state_with(vec![
            item(
                1,
                ON_ROOT,
                rect_cmds([0.0, 0.0, 64.0, 32.0], [1.0, 0.0, 0.0, 0.5]),
            ),
            item(
                2,
                ON_ROOT,
                rect_cmds([4.0, 2.0, 32.0, 24.0], [0.0, 1.0, 0.0, 1.0]),
            ),
            item(
                3,
                ON_ROOT,
                rect_cmds([50.0, 8.0, 20.0, 8.0], [0.0, 0.0, 1.0, 1.0]),
            ),
        ]);
        s.items.get_mut(&2).unwrap().clip = true;
        let mut scaled = viewport();
        scaled.width = 31;
        scaled.height = 15;
        scaled.global_xform = [31.0 / 64.0, 0.0, 0.0, 15.0 / 32.0, 0.0, 0.0];
        let mut a = Applier::new(viewport());
        let mut b = Applier::new(scaled);
        for ap in [&mut a, &mut b] {
            ap.set_deferred_cover(deferred);
            ap.set_cover_min_area(0);
            ap.set_cover_tiles_min_hidden(1);
        }
        for seq in 1..=2 {
            let d = if seq == 1 {
                full_delta(&s)
            } else {
                s.items.get_mut(&2).unwrap().xform[4] = 5.0;
                TxDelta {
                    seq,
                    items_upserted: vec![2],
                    ..TxDelta::default()
                }
            };
            a.apply(&s, &d, &store);
            b.apply(&s, &d, &store);
            a.settle_cover();
            b.settle_cover();
            a.list.consumed();
            b.list.consumed();
        }
        let empty = TxDelta::default();
        if pending {
            a.prepare(&s, &empty);
        }
        a.set_viewport(scaled);
        assert!(a.list.dirty.all, "resize must invalidate damage");
        if pending {
            assert!(!a.reapply(&s, &store), "prepared transaction owns the apply");
            a.apply(&s, &empty, &store);
        } else {
            assert!(a.reapply(&s, &store));
        }
        a.settle_cover();
        assert_eq!(a.list.target, b.list.target);
        assert_eq!(a.paint_digest(), b.paint_digest(), "deferred={deferred}");
        assert_eq!(a.list.depth_tiles, b.list.depth_tiles);
        assert_eq!(a.list.depth_draws, b.list.depth_draws);
    }
}

#[path = "loading_placeholder_tests.rs"]
pub(super) mod loading_placeholder_tests;

/// A subtree that left the list through its own modulate alpha (under the 0.007 cut, so the walk
/// never reached it) comes back when a later transaction raises the alpha, also when that
/// transaction changes nothing but modulates (the rows-only path). The shape is a holder with a
/// marker whose four children each carry a shadow child, and every step is compared with an
/// applier that walks at every apply.
#[test]
fn a_subtree_under_the_alpha_cut_returns_when_a_modulate_only_change_raises_it() {
    const HOLDER: Id = 10;
    const MARKER: Id = 20;
    const CORNERS: [Id; 4] = [21, 22, 23, 24];
    const SHADOWS: [Id; 4] = [31, 32, 33, 34];
    let child = |id: Id, parent: Id, x: f32| {
        item(
            id,
            Parent {
                kind: ParentKind::Item,
                id: parent,
            },
            rect_cmds([x, 2.0, 3.0, 3.0], [1.0; 4]),
        )
    };
    let build = |marker_alpha: f32| {
        let mut holder = item(HOLDER, ON_ROOT, rect_cmds([0.0, 20.0, 8.0, 8.0], [1.0; 4]));
        holder.children = vec![MARKER];
        let mut marker = child(MARKER, HOLDER, 0.0);
        marker.modulate[3] = marker_alpha;
        marker.children = CORNERS.to_vec();
        let mut items = vec![holder, marker];
        for (i, (&c, &sh)) in CORNERS.iter().zip(&SHADOWS).enumerate() {
            let mut corner = child(c, MARKER, 10.0 * i as f32 + 8.0);
            corner.children = vec![sh];
            let mut shadow = child(sh, c, 10.0 * i as f32 + 9.0);
            shadow.self_modulate = [0.0, 0.0, 0.0, 0.502];
            items.push(corner);
            items.push(shadow);
        }
        state_with(items)
    };
    let subtree: Vec<Id> = [MARKER].into_iter().chain(CORNERS).chain(SHADOWS).collect();
    // (which id changes alpha, which ids the transaction lists, the alpha steps)
    let cases: [(&str, Id, Vec<Id>, f32, &[f32]); 6] = [
        ("marker, alone", MARKER, vec![MARKER], 1.0, &[0.0, 1.0, 0.0, 1.0]),
        ("marker first hidden", MARKER, vec![MARKER], 0.0, &[1.0, 0.0, 1.0]),
        ("marker with its rows", MARKER, subtree.clone(), 0.0, &[1.0, 0.0, 1.0]),
        ("faint, not zero", MARKER, vec![MARKER], 1.0, &[0.005, 0.5, 0.003, 1.0]),
        ("one corner", CORNERS[2], vec![CORNERS[2]], 1.0, &[0.0, 1.0]),
        ("holder", HOLDER, vec![HOLDER], 1.0, &[0.0, 1.0, 0.0, 1.0]),
    ];
    for (name, target, listed, start, steps) in cases {
        let mut s = build(start);
        let store = PayloadStore::default();
        let mut inc = Applier::new(viewport());
        let mut oracle = Applier::new(viewport());
        oracle.always_walk = true;
        for a in [&mut inc, &mut oracle] {
            a.cover_walk = false;
            let d = full_delta(&s);
            a.prepare(&s, &d);
            a.apply(&s, &d, &store);
            a.list.consumed();
        }
        for &alpha in steps {
            s.items.get_mut(&target).unwrap().modulate[3] = alpha;
            let delta = TxDelta {
                items_upserted: listed.clone(),
                ..TxDelta::default()
            };
            inc.prepare(&s, &delta);
            let st = inc.apply(&s, &delta, &store).clone();
            oracle.prepare(&s, &delta);
            let want = oracle.apply(&s, &delta, &store).emitted_draws;
            assert_eq!(
                st.emitted_draws, want,
                "{name}: alpha {alpha} draws what a full walk draws"
            );
            assert_eq!(
                inc.paint_digest(),
                oracle.paint_digest(),
                "{name}: alpha {alpha} paints what a full walk paints"
            );
            inc.list.consumed();
            oracle.list.consumed();
        }
    }
}

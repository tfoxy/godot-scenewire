//! Production override, bake and cull-stop regressions. Compare assembled data before cover,
//! then exercise the same fixtures with the independent cover walks enabled.
use super::override_tests::{applier, base, full_delta, C1, C2, G, P, Q};
use super::static_cache::{InvalidationReason, StaticReason, StaticState};
use super::*;
use crate::state::*;
use gsw_canvas_draw_list::TextureOp;

pub(super) fn cache(a: &mut Applier, roots: &[Id]) {
    let mut vals = Vec::new();
    for _ in roots {
        vals.extend_from_slice(&[
            1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
        ]);
    }
    a.set_overrides(roots, &vals).unwrap();
}

fn prefix() -> ResolvedState {
    let mut s = base();
    s.items.get_mut(&G).unwrap().commands.list.clear();
    s
}

fn run(s: &ResolvedState, cached: bool, cover: bool, format: Format) -> Applier {
    let mut a = applier();
    a.cover_walk = cover;
    a.list.target.format = format;
    a.viewport.format = format;
    if cached {
        cache(&mut a, &[P]);
    }
    a.apply(s, &full_delta(s), &payloads::PayloadStore::default());
    a
}

/// Buffer offsets change after replacing the prefix; every draw field and referenced vertex
/// (including its item row), binding and scissor must otherwise match.
fn same_draws(
    left: &DrawList,
    lr: std::ops::Range<usize>,
    right: &DrawList,
    rr: std::ops::Range<usize>,
) {
    assert_eq!(lr.len(), rr.len());
    for (li, ri) in lr.zip(rr) {
        let mut l = left.draws[li];
        let mut r = right.draws[ri];
        let lv = &left.indices[l.first_index as usize..(l.first_index + l.index_count) as usize];
        let rv = &right.indices[r.first_index as usize..(r.first_index + r.index_count) as usize];
        assert_eq!(lv, rv, "indexed vertex ids");
        for (&l, &r) in lv.iter().zip(rv) {
            assert_eq!(left.vertices[l as usize], right.vertices[r as usize]);
            assert_eq!(
                left.items[left.vertices[l as usize].item as usize],
                right.items[right.vertices[r as usize].item as usize]
            );
        }
        l.first_index = 0;
        r.first_index = 0;
        assert_eq!(l, r, "draw {li}/{ri}");
    }
    assert_eq!(left.bindings, right.bindings);
}

#[test]
fn static_cache_prefix_bakes_once_and_cull_stops() {
    for format in [Format::Rgba8, Format::Rgb10A2] {
        let s = prefix();
        let live = run(&s, false, false, format);
        let mut a = run(&s, true, false, format);
        assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
        let side = a
            .surfaces
            .as_ref()
            .expect("no-viewports retains static surfaces")
            .passes()
            .next()
            .unwrap()
            .0;
        let mut target = side.target;
        assert_ne!(target.surface, 0);
        target.surface = 0;
        assert_eq!(target, live.list.target);
        assert_eq!(side.vertices, live.list.vertices);
        assert_eq!(side.indices, live.list.indices[..12]);
        same_draws(side, 0..2, &live.list, 0..2);
        same_draws(&a.list, 1..2, &live.list, 2..3);
        assert_eq!(a.list.draws[0].blend, Blend::Disabled as u32);
        assert_eq!(a.list.draws[0].sampler, Sampler::CLAMP);
        assert_eq!(a.list.draws[0].program, BUILTIN_PROGRAM);
        let bake = &a.static_render.bakes[&P];
        let row = a.list.vertices[bake.vstart as usize].item;
        assert_eq!(a.list.items[row as usize].xform, geom::IDENTITY);
        assert_eq!(a.list.items[row as usize].modulate, WHITE);
        assert!(a.list.texture_ops.iter().any(|op| matches!(op, TextureOp::Surface { id, surface } if *id == bake.texture && *surface == side.target.surface)));
        assert!(side.depth_tiles.is_empty() && side.depth_draws.is_empty());
        let root = a.list.clone();
        a.surfaces.as_mut().unwrap().consumed();
        a.list.consumed();
        // Force the cull path, rather than merely reusing the previous assembled table.
        a.force_walk = true;
        a.apply(&s, &TxDelta::default(), &payloads::PayloadStore::default());
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
        assert_eq!(a.list.draws, root.draws);
        assert_eq!(a.list.indices, root.indices);
        assert_eq!(a.list.vertices, root.vertices);
        assert!(!a.attach.iter().any(|a| [C1, C2].contains(&a.item)));
        assert_eq!(
            a.attach.iter().filter(|a| a.item == P && a.synth).count(),
            1
        );
    }
}

#[test]
fn static_cache_non_prefix_is_live_and_unfrozen() {
    let s = base();
    for cover in [false, true] {
        let live = run(&s, false, cover, Format::Rgb10A2);
        let a = run(&s, true, cover, Format::Rgb10A2);
        assert_eq!(
            a.static_cache.stats(P).unwrap().reason,
            Some(StaticReason::NotPrefix)
        );
        assert!(a.frozen.is_empty());
        assert_eq!(format!("{:?}", a.list), format!("{:?}", live.list));
        assert!(a.surfaces.is_none());
    }
}

#[test]
fn static_cache_z_interleaving_reconciles_to_live() {
    let mut s = prefix();
    s.items.get_mut(&C2).unwrap().z_index = 2;
    s.items.get_mut(&Q).unwrap().z_index = 3;
    let mut a = run(&s, true, false, Format::Rgba8);
    a.surfaces.as_mut().unwrap().consumed();
    a.list.consumed();
    s.items.get_mut(&Q).unwrap().z_index = 1;
    a.apply(
        &s,
        &TxDelta {
            items_upserted: vec![Q],
            ..TxDelta::default()
        },
        &payloads::PayloadStore::default(),
    );
    assert_eq!(
        a.static_cache.stats(P).unwrap().reason,
        Some(StaticReason::NotPrefix)
    );
    assert_eq!(
        a.static_cache
            .stats(P)
            .unwrap()
            .last_invalidation
            .unwrap()
            .reason,
        InvalidationReason::AttachInterleaved
    );
    assert!(a.frozen.is_empty());
    assert!(a.static_render.bakes.is_empty());
    let live = run(&s, false, false, Format::Rgba8);
    same_draws(&a.list, 0..3, &live.list, 0..3);
    assert_eq!(a.surfaces.as_ref().unwrap().freed().len(), 1);
}

/// The message that breaks a cached range also changes an item of a viewport: the apply that
/// starts again without the range still brings that change to the viewport's pass.
#[test]
fn a_message_that_releases_a_cached_range_reaches_the_viewports() {
    use super::surface_tests::{canvas, item, on, rect, surface, tex_rect, texture};
    let mut s = prefix();
    s.canvases.insert(2, canvas(2, false, vec![200]));
    s.items.insert(200, item(200, on(2), rect([2.0, 2.0, 8.0, 8.0])));
    s.textures
        .insert(100, texture(100, TextureKind::Viewport, Some(5), None));
    s.viewports.insert(5, surface(5, 0, &[2], [32, 16]));
    s.items.get_mut(&C2).unwrap().z_index = 2;
    let q = s.items.get_mut(&Q).unwrap();
    q.z_index = 3;
    q.commands = tex_rect(100, [300.0, 10.0, 20.0, 20.0]);
    let mut a = run(&s, true, false, Format::Rgba8);
    assert!(a.static_render.bakes.contains_key(&P));
    consume(&mut a);
    s.items.get_mut(&Q).unwrap().z_index = 1;
    s.items.get_mut(&200).unwrap().xform[4] = 7.0;
    a.apply(
        &s,
        &TxDelta {
            items_upserted: vec![Q, 200],
            ..TxDelta::default()
        },
        &payloads::PayloadStore::default(),
    );
    assert!(a.static_render.bakes.is_empty());
    let pass = |a: &Applier| a.surfaces.as_ref().unwrap().applier(5).unwrap().list.items.clone();
    assert_eq!(pass(&a), pass(&run(&s, false, false, Format::Rgba8)));
}

#[test]
fn static_cache_override_removal_releases_surface() {
    let s = prefix();
    let mut a = run(&s, true, false, Format::Rgba8);
    a.surfaces.as_mut().unwrap().consumed();
    a.set_overrides(&[], &[]).unwrap();
    a.apply(&s, &TxDelta::default(), &payloads::PayloadStore::default());
    assert!(a.static_cache.is_empty());
    assert!(a.static_render.bakes.is_empty());
    assert_eq!(a.surfaces.as_ref().unwrap().freed().len(), 1);
    assert_eq!(a.list.draws.len(), 3);
}

#[test]
fn static_cache_id_collision_reallocates_and_rebakes() {
    let mut s = prefix();
    let mut a = run(&s, true, false, Format::Rgba8);
    let id = a.static_render.bakes[&P].texture;
    s.items.insert(
        id,
        super::override_tests::item(id, super::override_tests::in_item(Q), vec![], None),
    );
    a.apply(
        &s,
        &TxDelta {
            items_upserted: vec![id],
            ..TxDelta::default()
        },
        &payloads::PayloadStore::default(),
    );
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 2);
    assert_eq!(
        a.static_cache
            .stats(P)
            .unwrap()
            .last_invalidation
            .unwrap()
            .reason,
        InvalidationReason::IdCollision
    );
    assert_ne!(a.static_render.bakes[&P].texture, id);
}

const CODE: Hash = Hash([0x71; 32]);
fn screen_fixture(own_copy: bool, trailing: bool) -> ResolvedState {
    let mut s = prefix();
    let copy_id = 15;
    let mut copy =
        super::override_tests::item(copy_id, super::override_tests::in_item(P), vec![], None);
    copy.copy_to_backbuffer = Some([0.; 4]);
    copy.draw_index = if trailing { 30 } else { C1 as i64 + 1 };
    s.items.get_mut(&C2).unwrap().draw_index = 20;
    s.items.get_mut(&P).unwrap().children = vec![C1, copy_id, C2];
    s.items.insert(copy_id, copy);
    s.items.get_mut(&Q).unwrap().material = Some(40);
    if own_copy {
        s.items.get_mut(&Q).unwrap().copy_to_backbuffer = Some([0.; 4]);
    }
    s.shaders.insert(
        41,
        Shader {
            id: 41,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            mode: Some(ShaderMode::CanvasItem),
            source: Some(ShaderSource::Payload),
            hash: Some(CODE),
            payload_bytes: 1,
            builtin: None,
            process: None,
            uses: vec![ShaderUse::ScreenTexture],
            default_textures: vec![],
        },
    );
    s.materials.insert(
        40,
        Material {
            id: 40,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            shader: Some(41),
            params: vec![],
        },
    );
    s
}
fn screen_run(s: &ResolvedState, cached: bool, cover: bool) -> Applier {
    let mut a = applier();
    a.cover_walk = cover;
    let mut info = programs::ProgramInfo::from_meta_json(1,
        r#"{"blend":"disabled","lightMode":"unshaded","uniforms":[],"samplers":[{"name":"screen_tex","filter":"nearest","repeat":"disable"}]}"#).unwrap();
    info.screen = Some(false);
    a.set_program(CODE, programs::ProgramEntry::Ready(info));
    let mut store = payloads::PayloadStore::default();
    store.shaders.insert(CODE, "shader_type canvas_item; render_mode blend_disabled; uniform sampler2D screen_tex : hint_screen_texture; void fragment() { COLOR=texture(screen_tex,SCREEN_UV); }".into());
    if cached {
        cache(&mut a, &[P]);
    }
    a.apply(s, &full_delta(s), &store);
    a
}

#[test]
fn static_cache_backbuffer_crossing_refuses_but_own_copy_is_eligible() {
    for cover in [false, true] {
        let s = screen_fixture(false, false);
        let a = screen_run(&s, true, cover);
        let live = screen_run(&s, false, cover);
        assert_eq!(
            a.static_cache.stats(P).unwrap().reason,
            Some(StaticReason::BackbufferCrossing)
        );
        assert!(a.frozen.is_empty());
        assert_eq!(format!("{:?}", a.list), format!("{:?}", live.list));
        let s = screen_fixture(true, false);
        let a = screen_run(&s, true, cover);
        let live = screen_run(&s, false, cover);
        assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
        same_draws(
            &a.list,
            a.list.draws.len() - 1..a.list.draws.len(),
            &live.list,
            live.list.draws.len() - 1..live.list.draws.len(),
        );
        let mut lop = *live.list.screen_ops.last().unwrap();
        let mut rop = *a.list.screen_ops.last().unwrap();
        lop.before = 0;
        rop.before = 0;
        assert_eq!(lop, rop);
    }
}

#[test]
fn static_cache_rechecks_backbuffer_when_reader_becomes_visible() {
    for cover in [false, true] {
        for own_copy in [true, false] {
            let mut s = screen_fixture(own_copy, false);
            s.items.get_mut(&Q).unwrap().visible = false;
            let mut a = screen_run(&s, true, cover);
            assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
            consume(&mut a);
            s.items.get_mut(&Q).unwrap().visible = true;
            let delta = TxDelta {
                items_upserted: vec![Q],
                ..Default::default()
            };
            a.apply(&s, &delta, &PayloadStore::default());
            let stats = a.static_cache.stats(P).unwrap();
            assert_eq!(stats.bakes, 1);
            let live = screen_run(&s, false, cover);
            if own_copy {
                assert_eq!(stats.state, StaticState::Baked);
                same_draws(&a.list, 1..2, &live.list, 2..3);
            } else {
                assert_eq!(stats.reason, Some(StaticReason::BackbufferCrossing));
                assert_eq!(stats.state, StaticState::Live);
                assert!(a.static_render.bakes.is_empty());
                same_draws(&a.list, 0..3, &live.list, 0..3);
                assert_eq!(a.list.screen_ops, live.list.screen_ops);
            }
        }
    }
}

#[test]
fn static_cache_partial_copy_before_reader() {
    check_partial_copy(false, false, false);
}

#[test]
fn static_cache_partial_copy_before_late_reader() {
    check_partial_copy(false, true, false);
}

#[test]
fn static_cache_partial_copy_on_reader() {
    check_partial_copy(true, false, false);
}

#[test]
fn static_cache_partial_copy_on_late_reader() {
    check_partial_copy(true, true, false);
}

#[test]
fn static_cache_partial_copy_in_later_canvas() {
    for late in [false, true] {
        check_partial_copy(false, late, true);
    }
}

fn add_reader_copy(s: &mut ResolvedState, own: bool, later_canvas: bool, rect: [f32; 4]) {
    use super::override_tests::{item, CANVAS};
    let mut parent = s.items[&Q].parent.unwrap();
    if later_canvas {
        let mut canvas = s.canvases[&CANVAS].clone();
        canvas.id = 2;
        canvas.layer = 1;
        canvas.items = vec![Q];
        s.canvases.get_mut(&CANVAS).unwrap().items = vec![G];
        parent.id = canvas.id;
        s.items.get_mut(&Q).unwrap().parent = Some(parent);
        s.canvases.insert(canvas.id, canvas);
    }
    if own {
        s.items.get_mut(&Q).unwrap().copy_to_backbuffer = Some(rect);
    } else {
        let mut copy = item(16, parent, vec![], None);
        copy.draw_index = Q as i64 - 1;
        copy.copy_to_backbuffer = Some(rect);
        let items = &mut s.canvases.get_mut(&parent.id).unwrap().items;
        items.insert(items.len() - 1, copy.id);
        s.items.insert(copy.id, copy);
    }
}

fn check_partial_copy(own: bool, late: bool, later_canvas: bool) {
    for rect in [[0., 0., 8., 4.], [650., 0., 8., 4.]] {
        for cover in [false, true] {
            let mut s = screen_fixture(false, false);
            add_reader_copy(&mut s, own, later_canvas, rect);
            s.items.get_mut(&Q).unwrap().visible = !late;
            let mut a = screen_run(&s, true, cover);
            if late {
                assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
                consume(&mut a);
                s.items.get_mut(&Q).unwrap().visible = true;
                a.apply(
                    &s,
                    &TxDelta {
                        items_upserted: vec![Q],
                        ..Default::default()
                    },
                    &PayloadStore::default(),
                );
            }
            let live = screen_run(&s, false, cover);
            assert_eq!(live.list.screen_ops.len(), 2);
            assert_eq!(live.list.screen_ops[0].region, [0, 0, 640, 360]);
            assert_eq!(
                live.list.screen_ops[1].region,
                if rect[0] == 0. { [0, 0, 8, 4] } else { [0; 4] }
            );
            assert_live_crossing(&a, &live);
        }
    }
}

fn assert_live_crossing(a: &Applier, live: &Applier) {
    let stats = a.static_cache.stats(P).unwrap();
    assert_eq!(
        (stats.state, stats.reason),
        (StaticState::Live, Some(StaticReason::BackbufferCrossing))
    );
    assert!(a.static_render.bakes.is_empty());
    assert_eq!(executed(&a.list, None), executed(&live.list, None));
}

fn frozen_reader(s: &ResolvedState, frozen: Id) -> (Applier, Applier) {
    let mut a = screen_run(s, false, false);
    let mut live = screen_run(s, false, false);
    let freeze = [
        1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 1., 0., 0., 0., 0.,
    ];
    let mut overrides = [freeze, freeze];
    overrides[0][11] = 2.;
    a.set_background_overrides(&[P, frozen], overrides.as_flattened(), &[P])
        .unwrap();
    live.set_overrides(&[frozen], &freeze).unwrap();
    let store = PayloadStore::default();
    a.apply(s, &TxDelta::default(), &store);
    live.apply(s, &TxDelta::default(), &store);
    assert_live_crossing(&a, &live);
    (a, live)
}

#[test]
fn static_cache_background_frozen_reader_keeps_cleared_draws() {
    let mut s = screen_fixture(false, false);
    let (mut a, mut live) = frozen_reader(&s, Q);
    let store = PayloadStore::default();
    let frozen = executed(&live.list, None);
    consume(&mut a);
    consume(&mut live);

    let q = s.items.get_mut(&Q).unwrap();
    q.commands.list.clear();
    q.content_version += 1;
    let delta = TxDelta {
        items_upserted: vec![Q],
        items_commands: vec![Q],
        ..Default::default()
    };
    a.apply(&s, &delta, &store);
    live.apply(&s, &delta, &store);
    assert_eq!(executed(&live.list, None), frozen);
    assert_live_crossing(&a, &live);
}

#[test]
fn static_cache_background_removed_reader_under_frozen_parent() {
    use super::override_tests::{in_item, item, CANVAS};
    const R: Id = 16;
    let mut s = screen_fixture(false, false);
    let parent = s.items[&Q].parent.unwrap();
    s.items.insert(R, item(R, parent, vec![Q], None));
    s.items.get_mut(&Q).unwrap().parent = Some(in_item(R));
    s.canvases.get_mut(&CANVAS).unwrap().items = vec![G, R];
    let (mut a, mut live) = frozen_reader(&s, R);
    let frozen = executed(&live.list, None);
    assert_eq!(live.list.draws.len(), 3);

    s.items.remove(&Q);
    s.items.get_mut(&R).unwrap().children.clear();
    let mut delta = TxDelta {
        items_upserted: vec![R],
        items_removed: vec![Q],
        ..Default::default()
    };
    let store = PayloadStore::default();
    for _ in 0..70 {
        for receiver in [&mut a, &mut live] {
            consume(receiver);
            receiver.apply(&s, &delta, &store);
        }
        assert_eq!(executed(&live.list, None), frozen);
        assert_live_crossing(&a, &live);
        delta = TxDelta::default();
    }
}

#[test]
fn static_cache_partial_copy_at_tail_does_not_replace_hidden_copy() {
    let mut s = screen_fixture(false, false);
    let mut tail = super::override_tests::item(16, super::override_tests::in_item(P), vec![], None);
    tail.draw_index = 30;
    tail.copy_to_backbuffer = Some([0., 0., 8., 4.]);
    s.items.get_mut(&P).unwrap().children.push(tail.id);
    s.items.insert(tail.id, tail);
    s.items.get_mut(&Q).unwrap().material = None;
    let mut a = screen_run(&s, true, false);
    assert_eq!(a.static_render.bakes[&P].tail_ops.len(), 1);
    consume(&mut a);
    s.items.get_mut(&Q).unwrap().material = Some(40);
    a.apply(
        &s,
        &TxDelta {
            items_upserted: vec![Q],
            ..Default::default()
        },
        &PayloadStore::default(),
    );
    assert_live_crossing(&a, &screen_run(&s, false, false));
}

fn grouped_screen_fixture() -> ResolvedState {
    let mut s = screen_fixture(false, false);
    s.items.remove(&15);
    let root = s.items.get_mut(&P).unwrap();
    root.children = vec![C1, C2];
    root.canvas_group = Some(CanvasGroup {
        mode: CanvasGroupMode::Transparent,
        clear_margin: 0.,
        fit_empty: true,
        fit_margin: 0.,
        blur_mipmaps: false,
    });
    s
}

fn check_group_copy(later_canvas: bool, shrink: bool) {
    let mut s = grouped_screen_fixture();
    let partial = [0., 0., 8., 4.];
    let initial = if shrink { [0.; 4] } else { partial };
    add_reader_copy(&mut s, false, later_canvas, initial);
    s.items.get_mut(&Q).unwrap().visible = !shrink;
    let mut a = screen_run(&s, false, false);
    background(&mut a);
    let store = PayloadStore::default();
    a.apply(&s, &TxDelta::default(), &store);
    if shrink {
        assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
        consume(&mut a);
        s.items.get_mut(&16).unwrap().copy_to_backbuffer = Some(partial);
        s.items.get_mut(&Q).unwrap().visible = true;
        a.apply(
            &s,
            &TxDelta {
                items_upserted: vec![16, Q],
                ..Default::default()
            },
            &store,
        );
    }
    let live = screen_run(&s, false, false);
    assert_eq!(live.list.screen_ops[0].kind, ScreenOpKind::Clear);
    assert_eq!(live.list.screen_ops[1].region, [0, 0, 8, 4]);
    assert_live_crossing(&a, &live);
}

#[test]
fn static_cache_background_group_before_partial_copy() {
    check_group_copy(false, false);
}

#[test]
fn static_cache_background_group_before_shrinking_copy() {
    check_group_copy(false, true);
}

#[test]
fn static_cache_background_group_before_later_canvas_copy() {
    check_group_copy(true, false);
}

#[test]
fn static_cache_background_refuses_even_a_readers_own_whole_copy() {
    let s = screen_fixture(true, false);
    let mut a = screen_run(&s, false, false);
    background(&mut a);
    a.apply(&s, &TxDelta::default(), &PayloadStore::default());
    assert_live_crossing(&a, &screen_run(&s, false, false));
}

#[test]
fn static_cache_partial_copy_during_waiting_refresh() {
    check_waiting_copy(screen_fixture(false, false));
}

#[test]
fn static_cache_background_group_during_waiting_refresh() {
    check_waiting_copy(grouped_screen_fixture());
}

fn check_waiting_copy(mut s: ResolvedState) {
    let q = s.items.get_mut(&Q).unwrap();
    q.visible = false;
    q.copy_to_backbuffer = Some([0., 0., 8., 4.]);
    let mut a = screen_run(&s, false, false);
    let mut live = screen_run(&s, false, false);
    background(&mut a);
    a.apply(&s, &TxDelta::default(), &PayloadStore::default());
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
    consume(&mut a);

    // Only the previous picture contains a copy. The replacement needs a texture.
    let (mut textured, _, hash) = payload_fixture(false);
    s.textures = textured.textures;
    let mut child = textured.items.remove(&C1).unwrap();
    child.id = 16;
    s.items.insert(child.id, child);
    s.items.remove(&C1);
    let root = s.items.get_mut(&P).unwrap();
    root.canvas_group = None;
    root.children = vec![16, C2];
    let mut removed = vec![C1];
    if s.items.remove(&15).is_some() {
        removed.push(15);
    }
    a.defer(hash);
    live.defer(hash);
    let delta = TxDelta {
        items_upserted: vec![P, 16],
        items_commands: vec![16],
        items_removed: removed,
        textures_upserted: vec![5],
        ..Default::default()
    };
    let store = PayloadStore::default();
    a.apply(&s, &delta, &store);
    live.apply(&s, &delta, &store);
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Pending);
    assert!(a.static_render.bakes.contains_key(&P));
    consume(&mut a);
    s.items.get_mut(&Q).unwrap().visible = true;
    let show = TxDelta {
        items_upserted: vec![Q],
        ..Default::default()
    };
    a.apply(&s, &show, &store);
    live.apply(&s, &show, &store);
    assert_live_crossing(&a, &live);
}

#[test]
fn static_cache_drawless_copy_at_boundary_stays_after_quad() {
    let s = screen_fixture(false, true);
    let mut a = screen_run(&s, true, false);
    let live = screen_run(&s, false, false);
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
    same_draws(&a.list, 1..2, &live.list, 2..3);
    assert_eq!(a.list.screen_ops[0].before, 1);
    let root = a.list.clone();
    a.force_walk = true;
    a.apply(&s, &TxDelta::default(), &payloads::PayloadStore::default());
    assert_eq!(a.list.draws, root.draws);
    assert_eq!(a.list.screen_ops, root.screen_ops);
}

#[test]
fn static_cache_closed_clip_groups_have_independent_cover_ranges() {
    for mode in [
        CanvasGroupMode::ClipOnly,
        CanvasGroupMode::ClipAndDraw,
        CanvasGroupMode::Transparent,
    ] {
        let mut s = prefix();
        s.items.get_mut(&P).unwrap().canvas_group = Some(CanvasGroup {
            mode,
            clear_margin: 0.,
            fit_empty: true,
            fit_margin: 0.,
            blur_mipmaps: false,
        });
        let mut live = run(&s, false, true, Format::Rgb10A2);
        let mut a = applier();
        a.set_group_merge_check(true);
        cache(&mut a, &[P]);
        a.apply(&s, &full_delta(&s), &payloads::PayloadStore::default());
        assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
        assert_eq!(a.list.draws.len(), 2);
        let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
        same_draws(
            side,
            0..side.draws.len(),
            &live.list,
            0..live.list.draws.len() - 1,
        );
        assert_eq!(side.screen_ops, live.list.screen_ops);
        assert!(side.depth_tiles.is_empty());
        a.force_walk = true;
        a.apply(&s, &TxDelta::default(), &payloads::PayloadStore::default());
        live.force_walk = true;
        live.apply(&s, &TxDelta::default(), &payloads::PayloadStore::default());
        assert_eq!(a.list.draws.len(), 2);
    }
}

#[test]
fn static_cache_copy_preserves_disabled_alpha_and_mix_in_both_formats() {
    use gsw_canvas_draw_list::premultiplies;
    for format in [Format::Rgba8, Format::Rgb10A2] {
        for blend in [BlendMode::Disabled, BlendMode::Mix] {
            let mut s = prefix();
            s.items.get_mut(&C2).unwrap().commands.list.clear();
            s.items.get_mut(&C1).unwrap().commands.list = vec![Command::Rect {
                aa: false,
                rect: [0., 0., 640., 360.],
                color: [1., 0., 0., 1. / 3.],
            }];
            s.items.get_mut(&C1).unwrap().material = Some(40);
            s.shaders.insert(
                41,
                Shader {
                    id: 41,
                    origin: Origin::Created,
                    status: EntryStatus::Ok,
                    reason: None,
                    version: 1,
                    mode: Some(ShaderMode::CanvasItem),
                    source: None,
                    hash: None,
                    payload_bytes: 0,
                    builtin: Some(Builtin {
                        blend_mode: blend,
                        light_mode: LightMode::Unshaded,
                        particles_animation: false,
                    }),
                    process: None,
                    uses: vec![],
                    default_textures: vec![],
                },
            );
            s.materials.insert(
                40,
                Material {
                    id: 40,
                    origin: Origin::Created,
                    status: EntryStatus::Ok,
                    reason: None,
                    version: 1,
                    shader: Some(41),
                    params: vec![],
                },
            );
            let live = run(&s, false, false, format);
            let a = run(&s, true, false, format);
            let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
            same_draws(side, 0..1, &live.list, 0..1);
            let quad = &a.list.draws[0];
            let quad_blend = Blend::from_u32(quad.blend).unwrap();
            assert_eq!(quad_blend, Blend::Disabled);
            assert!(!premultiplies(quad_blend, a.list.target.opaque));
            let v: Vec<_> = a.list.indices[..6]
                .iter()
                .map(|&i| a.list.vertices[i as usize])
                .collect();
            for v in v {
                assert_eq!(v.pos, [v.uv[0] * 640., v.uv[1] * 360.]);
                assert_eq!(v.color, WHITE);
            }
            // One interior pixel of this constant-colour fixture, including target UNORM storage.
            let raw: [f32; 4] = if blend == BlendMode::Disabled {
                [1., 0., 0., 1. / 3.]
            } else {
                [1. / 3., 0., 0., 1.]
            };
            let max: [f32; 4] = if format == Format::Rgba8 {
                [255.; 4]
            } else {
                [1023., 1023., 1023., 3.]
            };
            let bake: [u32; 4] = std::array::from_fn(|i| (raw[i] * max[i]).round() as u32);
            let sampled: [f32; 4] = std::array::from_fn(|i| bake[i] as f32 / max[i]);
            let copied: [u32; 4] = std::array::from_fn(|i| (sampled[i] * max[i]).round() as u32);
            assert_eq!(copied, bake);
            if blend == BlendMode::Disabled {
                assert_eq!(
                    bake,
                    if format == Format::Rgba8 {
                        [255, 0, 0, 85]
                    } else {
                        [1023, 0, 0, 1]
                    }
                );
            }
        }
    }
}

#[test]
fn static_cache_multiple_requests_keep_the_non_prefix_live() {
    let s = prefix();
    let mut a = applier();
    a.cover_walk = false;
    cache(&mut a, &[P, Q]);
    a.apply(&s, &full_delta(&s), &payloads::PayloadStore::default());
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
    assert_eq!(
        a.static_cache.stats(Q).unwrap().reason,
        Some(StaticReason::NotPrefix)
    );
    assert!(!a.frozen.contains_key(&Q));
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 1);
    assert_eq!(a.list.draws.len(), 2);
}

#[test]
fn static_cache_nested_prefix_passes_run_in_dependency_order() {
    let mut s = prefix();
    // Child first in registration's sorted-id order exercises an ancestor baking a child quad.
    let parent = 30;
    let mut it =
        super::override_tests::item(parent, super::override_tests::in_item(G), vec![P], None);
    it.draw_index = P as i64;
    s.items.get_mut(&G).unwrap().children = vec![parent];
    s.items.get_mut(&P).unwrap().parent = Some(super::override_tests::in_item(parent));
    s.items.insert(parent, it);
    let mut a = applier();
    a.cover_walk = false;
    cache(&mut a, &[parent, P]);
    a.apply(&s, &full_delta(&s), &payloads::PayloadStore::default());
    assert_eq!(
        a.static_cache.stats(parent).unwrap().state,
        StaticState::Baked
    );
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
    let passes: Vec<_> = a
        .surfaces
        .as_ref()
        .unwrap()
        .passes()
        .map(|(l, _)| l)
        .collect();
    assert_eq!(passes.len(), 2);
    assert_eq!(
        passes[1].draws[0].texture,
        a.static_render.bakes[&P].texture
    );
    assert_eq!(a.list.draws.len(), 2);
    a.surfaces.as_mut().unwrap().consumed();
    a.force_walk = true;
    a.apply(&s, &TxDelta::default(), &payloads::PayloadStore::default());
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
    assert_eq!(a.static_cache.totals().bakes, 2);
    assert_eq!(a.list.draws.len(), 2);
}

#[test]
fn static_cache_keeps_texture_sampler_scissor_and_global_uploads() {
    let mut s = prefix();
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
            payload_bytes: 1024,
            variants: vec![],
            pending: Default::default(),
            size_override: None,
            viewport: None,
            target: None,
            canvas: None,
        },
    );
    s.items.get_mut(&P).unwrap().clip = true;
    s.items.get_mut(&P).unwrap().custom_rect = true;
    s.items.get_mut(&P).unwrap().custom_rect_rect = [0., 0., 50., 50.];
    s.items.get_mut(&C1).unwrap().texture_filter = Filter::Linear;
    s.items.get_mut(&C1).unwrap().texture_repeat = Repeat::Enabled;
    s.items.get_mut(&C1).unwrap().commands.list = vec![Command::TextureRectRegion {
        tex: Some(5),
        transpose: false,
        clip_uv: false,
        rect: [0., 0., 32., 32.],
        src: [0., 0., 16., 16.],
        modulate: WHITE,
    }];
    let mut store = payloads::PayloadStore::default();
    store.textures.insert(
        hash,
        payloads::TexturePixels {
            width: 16,
            height: 16,
            rgba: vec![255; 1024].into(),
            format: "RGBA8".into(),
            mipmaps: false,
            data_len: 1024,
            encoded_len: 0,
            level0_bytes: 1024,
            lower: Default::default(),
            refetchable: false,
            released: false,
            compressed: None,
            half: None,
            floats: None,
            opacity: None,
        },
    );
    let mut live = applier();
    live.cover_walk = false;
    live.apply(&s, &full_delta(&s), &store);
    let mut a = applier();
    a.cover_walk = false;
    cache(&mut a, &[P]);
    a.apply(&s, &full_delta(&s), &store);
    let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    same_draws(side, 0..2, &live.list, 0..2);
    same_draws(&a.list, 1..2, &live.list, 2..3);
    assert_eq!(side.draws[0].texture, 5);
    assert_eq!(side.draws[0].sampler, Sampler::LINEAR | Sampler::REPEAT);
    assert_ne!(side.draws[0].flags & DRAW_SCISSOR, 0);
    assert!(side.texture_ops.is_empty() && side.texture_bytes.is_empty());
    assert!(a
        .list
        .texture_ops
        .iter()
        .any(|op| matches!(op, TextureOp::Upload { id: 5, .. })));
    assert!(
        a.resident.get(&a.static_render.bakes[&P].texture).is_none(),
        "static quad remains a non-occluder"
    );
}

#[test]
fn static_cache_z_sort_preserves_virtual_order_when_last_walked_first() {
    let mut s = prefix();
    s.items.get_mut(&C1).unwrap().z_index = 1;
    s.items.get_mut(&Q).unwrap().z_index = 2;
    let mut a = run(&s, true, false, Format::Rgb10A2);
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
    let root = a.list.clone();
    a.surfaces.as_mut().unwrap().consumed();
    a.force_walk = true;
    a.apply(&s, &TxDelta::default(), &payloads::PayloadStore::default());
    assert_eq!(a.list.draws, root.draws);
    assert_eq!(a.list.indices, root.indices);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
}

fn consume(a: &mut Applier) {
    a.list.consumed();
    if let Some(set) = a.surfaces.as_mut() {
        set.consumed();
    }
}

fn fresh(s: &ResolvedState, store: &PayloadStore, viewport: Viewport) -> Applier {
    let mut a = Applier::new(viewport);
    a.cover_walk = false;
    cache(&mut a, &[P]);
    let mut d = full_delta(s);
    d.textures_upserted = s.textures.keys().copied().collect();
    d.meshes_upserted = s.meshes.keys().copied().collect();
    a.apply(s, &d, store);
    a
}

/// Compare executed data, independent of slab allocation history and synthetic id allocation.
fn executed(list: &DrawList, alias: Option<u32>) -> String {
    let mut out = String::new();
    let mut target = list.target;
    target.surface = 0;
    out.push_str(&format!("{target:?}"));
    for draw in &list.draws {
        let mut d = *draw;
        if Some(d.texture) == alias {
            d.texture = 0;
        }
        d.first_index = 0;
        out.push_str(&format!("{d:?}"));
        for &i in
            &list.indices[draw.first_index as usize..(draw.first_index + draw.index_count) as usize]
        {
            let mut v = list.vertices[i as usize];
            let row = list.items[v.item as usize];
            v.item = 0;
            out.push_str(&format!("{v:?}{row:?}"));
        }
    }
    out.push_str(&format!(
        "{:?}{:?}{:?}",
        list.bindings, list.screen_ops, list.instanced
    ));
    out
}

fn same_as_fresh(a: &Applier, s: &ResolvedState, store: &PayloadStore) {
    let oracle = fresh(s, store, *a.viewport());
    assert_eq!(
        executed(&a.list, Some(a.static_render.bakes[&P].texture)),
        executed(&oracle.list, Some(oracle.static_render.bakes[&P].texture)),
        "root list"
    );
    let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    let want = oracle.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    assert_eq!(executed(side, None), executed(want, None), "bake list");
}

fn rebaked(a: &Applier, reason: InvalidationReason, s: &ResolvedState, store: &PayloadStore) {
    let stats = a.static_cache.stats(P).unwrap();
    assert_eq!(stats.bakes, 2);
    assert_eq!(stats.state, StaticState::Baked);
    assert_eq!(stats.last_invalidation.unwrap().reason, reason);
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 1);
    same_as_fresh(a, s, store);
}

#[test]
fn static_cache_structure_reconciles_add_remove_reparent_and_order() {
    for change in 0..5 {
        let mut s = prefix();
        let store = PayloadStore::default();
        let mut a = fresh(&s, &store, *applier().viewport());
        consume(&mut a);
        // Held property dirt must be caught up by a structural re-bake in the same apply.
        s.items.get_mut(&C2).unwrap().xform[4] += 9.;
        let mut d = TxDelta {
            items_upserted: vec![C2],
            ..TxDelta::default()
        };
        match change {
            0 => {
                s.items.insert(
                    15,
                    super::override_tests::item(
                        15,
                        super::override_tests::in_item(P),
                        vec![],
                        Some([2., 2., 5., 5.]),
                    ),
                );
                s.items.get_mut(&P).unwrap().children.push(15);
                d.items_upserted.extend([P, 15]);
                d.items_commands.push(15);
            }
            1 => {
                s.items.remove(&C1);
                s.items.get_mut(&P).unwrap().children.retain(|id| *id != C1);
                d.items_removed.push(C1);
                d.items_upserted.push(P);
            }
            2 => {
                s.items.get_mut(&C1).unwrap().draw_index = 99;
                d.items_upserted.push(C1);
            }
            3 => {
                s.items.get_mut(&P).unwrap().children.reverse();
                d.items_upserted.push(P);
            }
            _ => {
                s.items.get_mut(&C1).unwrap().parent = Some(super::override_tests::in_item(C2));
                s.items.get_mut(&C2).unwrap().children.push(C1);
                s.items.get_mut(&P).unwrap().children.retain(|id| *id != C1);
                d.items_upserted.extend([P, C1]);
            }
        }
        a.prepare(&s, &d);
        a.apply(&s, &d, &store);
        rebaked(&a, InvalidationReason::Structure, &s, &store);
    }
}

#[test]
fn static_cache_ancestor_and_canvas_transform_rebake() {
    for canvas in [false, true] {
        let mut s = prefix();
        let store = PayloadStore::default();
        let mut a = fresh(&s, &store, *applier().viewport());
        consume(&mut a);
        let mut d = TxDelta::default();
        if canvas {
            s.canvases
                .get_mut(&super::override_tests::CANVAS)
                .unwrap()
                .xform[4] += 20.;
            d.canvases_upserted.push(super::override_tests::CANVAS);
        } else {
            s.items.get_mut(&G).unwrap().xform[4] += 20.;
            d.items_upserted.push(G);
        }
        a.apply(&s, &d, &store);
        rebaked(&a, InvalidationReason::AncestorEnvironment, &s, &store);
    }
}

#[test]
fn static_cache_target_and_backing_scale_rebake() {
    for scale in [false, true] {
        let s = prefix();
        let store = PayloadStore::default();
        let mut a = fresh(&s, &store, *applier().viewport());
        consume(&mut a);
        let mut vp = *a.viewport();
        if scale {
            vp.global_xform = [1.5, 0., 0., 1.5, 0., 0.];
        } else {
            vp.width += 120;
        }
        a.set_viewport(vp);
        a.apply(&s, &TxDelta::default(), &store);
        rebaked(&a, InvalidationReason::Target, &s, &store);
    }
}

#[test]
fn static_cache_context_restore_and_executor_rebuild_rebake_current_state() {
    for rebuild in [false, true] {
        let mut s = prefix();
        let store = PayloadStore::default();
        let mut a = fresh(&s, &store, *applier().viewport());
        consume(&mut a);
        s.items.get_mut(&C1).unwrap().xform[4] += 17.;
        if rebuild {
            let mut next = applier();
            next.cover_walk = false;
            next.inherit_overrides(&mut a);
            a = next;
        } else {
            a.context_restored(&store);
            // A redraw before the next apply still has a complete target and alias upload.
            assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 1);
            assert!(
                a.surfaces
                    .as_ref()
                    .unwrap()
                    .passes()
                    .next()
                    .unwrap()
                    .0
                    .dirty
                    .all
            );
            assert!(a
                .list
                .texture_ops
                .iter()
                .any(|op| matches!(op, TextureOp::Surface { .. })));
        }
        a.apply(&s, &TxDelta::default(), &store);
        rebaked(
            &a,
            if rebuild {
                InvalidationReason::ExecutorRebuilt
            } else {
                InvalidationReason::ContextRestored
            },
            &s,
            &store,
        );
    }
}

#[test]
fn static_cache_root_removal_releases_surface_registration_and_members() {
    let mut s = prefix();
    let store = PayloadStore::default();
    let mut a = fresh(&s, &store, *applier().viewport());
    let surface = a
        .surfaces
        .as_ref()
        .unwrap()
        .passes()
        .next()
        .unwrap()
        .0
        .target
        .surface;
    consume(&mut a);
    s.items.remove(&P);
    s.items.remove(&C1);
    s.items.remove(&C2);
    s.items.get_mut(&G).unwrap().children.clear();
    a.apply(
        &s,
        &TxDelta {
            items_removed: vec![P, C1, C2],
            items_upserted: vec![G],
            ..TxDelta::default()
        },
        &store,
    );
    assert!(a.static_cache.is_empty());
    assert!(a.static_render.bakes.is_empty());
    assert!(a.frozen.is_empty() && a.frozen_display.is_empty());
    assert!(!a.items.contains_key(&P) && !a.items.contains_key(&C1));
    assert_eq!(a.surfaces.as_ref().unwrap().freed(), &[surface]);
    assert_eq!(a.static_cache.totals().target_texels, 0);
    let live = run(&s, false, false, Format::Rgb10A2);
    assert_eq!(executed(&a.list, None), executed(&live.list, None));
}

#[test]
fn static_cache_member_properties_and_time_stay_held() {
    let mut s = prefix();
    let store = PayloadStore::default();
    let mut a = fresh(&s, &store, *applier().viewport());
    let held = executed(&a.list, Some(a.static_render.bakes[&P].texture));
    consume(&mut a);
    for id in [P, C1, C2] {
        let it = s.items.get_mut(&id).unwrap();
        it.xform[4] += 20.;
        it.modulate = [0.5; 4];
        it.material = Some(123);
    }
    s.shader_time = Some(10.);
    a.apply(
        &s,
        &TxDelta {
            items_upserted: vec![P, C1, C2],
            ..TxDelta::default()
        },
        &store,
    );
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
    assert_eq!(
        executed(&a.list, Some(a.static_render.bakes[&P].texture)),
        held
    );
}

fn payload_fixture(mesh: bool) -> (ResolvedState, PayloadStore, Hash) {
    let (mut s, store, hash) = if mesh {
        super::override_tests::mesh_scene()
    } else {
        super::override_tests::tex_scene()
    };
    s.items.get_mut(&G).unwrap().commands.list.clear();
    (s, store, hash)
}

pub(super) fn background(a: &mut Applier) {
    a.set_background_overrides(
        &[P],
        &[
            1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
        ],
        &[P],
    )
    .unwrap();
}

#[test]
fn static_cache_background_wait_checks_shown_draw_order() {
    check_waiting_order(1, false);
}

#[test]
fn static_cache_background_wait_checks_shown_tree_order_at_equal_z() {
    check_waiting_order(2, true);
}

fn waiting_picture(mut s: ResolvedState, earlier: bool) -> (ResolvedState, Applier, Applier) {
    s.items.get_mut(&C2).unwrap().z_index = 2;
    s.items.get_mut(&Q).unwrap().z_index = 3;
    if earlier {
        s.items.get_mut(&Q).unwrap().draw_index = -1;
        s.canvases
            .get_mut(&super::override_tests::CANVAS)
            .unwrap()
            .items
            .reverse();
    }
    let mut a = applier();
    let mut live = applier();
    background(&mut a);
    let store = PayloadStore::default();
    let mut initial = full_delta(&s);
    initial.canvases_upserted = s.canvases.keys().copied().collect();
    for receiver in [&mut a, &mut live] {
        receiver.cover_walk = false;
        receiver.apply(&s, &initial, &store);
        consume(receiver);
    }
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);

    // Replace the high draw with a low one whose texture is still missing.
    let (mut textured, _, hash) = payload_fixture(false);
    s.textures = textured.textures;
    let mut child = textured.items.remove(&C1).unwrap();
    child.id = 16;
    s.items.insert(child.id, child);
    s.items.remove(&C2);
    s.items.get_mut(&P).unwrap().children[1] = 16;
    let delta = TxDelta {
        items_upserted: vec![P, 16],
        items_commands: vec![16],
        items_removed: vec![C2],
        textures_upserted: vec![5],
        ..Default::default()
    };
    for receiver in [&mut a, &mut live] {
        receiver.defer(hash);
        receiver.apply(&s, &delta, &store);
        consume(receiver);
    }
    assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Pending);
    assert!(a.static_render.bakes.contains_key(&P));
    (s, a, live)
}

fn check_waiting_order(z: i64, earlier: bool) {
    let (mut s, mut a, mut live) = waiting_picture(prefix(), earlier);
    let store = PayloadStore::default();
    s.items.get_mut(&Q).unwrap().z_index = z;
    let moved = TxDelta {
        items_upserted: vec![Q],
        ..Default::default()
    };
    a.apply(&s, &moved, &store);
    live.apply(&s, &moved, &store);
    let stats = a.static_cache.stats(P).unwrap();
    assert_eq!(
        (stats.state, stats.reason),
        (StaticState::Live, Some(StaticReason::NotPrefix))
    );
    assert!(a.static_render.bakes.is_empty());
    assert_eq!(executed(&a.list, None), executed(&live.list, None));
}

#[test]
fn static_cache_background_wait_checks_order_after_canvas_move() {
    use super::override_tests::CANVAS;
    const LOWER: Id = 2;
    for z in [3, 1] {
        let mut s = prefix();
        let mut lower = s.canvases[&CANVAS].clone();
        lower.id = LOWER;
        lower.layer = -1;
        lower.items.clear();
        s.canvases.insert(LOWER, lower);
        let (mut s, mut a, mut live) = waiting_picture(s, false);
        let old = a.static_render.bakes[&P].texture;
        s.canvases.get_mut(&CANVAS).unwrap().items.clear();
        s.canvases.get_mut(&LOWER).unwrap().items = vec![G, Q];
        for id in [G, Q] {
            s.items.get_mut(&id).unwrap().parent.as_mut().unwrap().id = LOWER;
        }
        s.items.get_mut(&Q).unwrap().z_index = z;
        let moved = TxDelta {
            canvases_upserted: vec![CANVAS, LOWER],
            items_upserted: vec![G, Q],
            ..Default::default()
        };
        let store = PayloadStore::default();
        a.apply(&s, &moved, &store);
        live.apply(&s, &moved, &store);
        let stats = a.static_cache.stats(P).unwrap();
        if z == 3 {
            assert_eq!((stats.state, stats.reason), (StaticState::Pending, None));
            assert_eq!(a.list.draws[0].texture, old);
        } else {
            assert_eq!(
                (stats.state, stats.reason),
                (StaticState::Live, Some(StaticReason::NotPrefix))
            );
            assert!(a.static_render.bakes.is_empty());
            assert_eq!(executed(&a.list, None), executed(&live.list, None));
        }
    }
}

#[test]
fn static_cache_background_keeps_complete_quad_until_replacement_arrives() {
    let (mut s, mut store, hash) = payload_fixture(false);
    s.items.get_mut(&C2).unwrap().commands.list.clear();
    let mut a = applier();
    a.cover_walk = false;
    background(&mut a);
    let mut d = full_delta(&s);
    d.textures_upserted.push(5);
    a.apply(&s, &d, &store);
    let old = a.static_render.bakes[&P].texture;
    let surface = a.static_render.bakes[&P].surface;
    let quad = a.list.draws[0];
    assert_eq!(quad.texture, old);
    consume(&mut a);

    let new = 100;
    let mut child = s.items.remove(&C1).unwrap();
    child.id = new;
    s.items.insert(new, child);
    s.items.get_mut(&P).unwrap().children[0] = new;
    let next_hash = Hash([10; 32]);
    let t = s.textures.get_mut(&5).unwrap();
    t.version += 1;
    t.hash = Some(next_hash);
    a.defer(next_hash);
    let mut d = TxDelta {
        items_removed: vec![C1],
        items_upserted: vec![P, new],
        textures_upserted: vec![5],
        ..Default::default()
    };
    let frees = |a: &Applier| {
        a.list
            .texture_ops
            .iter()
            .filter(|op| matches!(op, TextureOp::Free { id } if *id == old))
            .count()
    };
    for _ in 0..=super::static_cache::STATIC_DEFER_FRAMES + 2 {
        a.apply(&s, &d, &store);
        d = TxDelta::default();
        assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Pending);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        assert_eq!(a.static_copy_textures().collect::<Vec<_>>(), [old]);
        assert_eq!(a.list.draws[0], quad);
        assert_eq!(a.list.draws.len(), 2);
        assert_eq!(frees(&a), 0);
        assert!(a.surfaces.as_ref().unwrap().freed().is_empty());
        consume(&mut a);
    }
    store
        .textures
        .insert(next_hash, store.textures[&hash].clone());
    assert!(a.revisit(&s, &store));
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 2);
    assert_eq!(frees(&a), 1);
    let set = a.surfaces.as_ref().unwrap();
    assert_eq!(set.freed(), &[surface]);
    assert_eq!(set.passes().next().unwrap().0.draws[0].texture, 5);
    consume(&mut a);
    a.apply(&s, &TxDelta::default(), &store);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 2);
    assert_eq!(frees(&a), 0);
}

#[test]
fn static_cache_pending_texture_and_mesh_defer_cap_then_arrival_rebakes() {
    for mesh in [false, true] {
        let (s, store, hash) = payload_fixture(mesh);
        let empty = PayloadStore::default();
        let mut a = applier();
        a.cover_walk = false;
        cache(&mut a, &[P]);
        a.defer(hash);
        let mut d = full_delta(&s);
        d.textures_upserted = s.textures.keys().copied().collect();
        let no_delta = TxDelta::default();
        for frame in 0..=super::static_cache::STATIC_DEFER_FRAMES {
            a.apply(&s, if frame == 0 { &d } else { &no_delta }, &empty);
            assert_eq!(
                a.static_cache.stats(P).unwrap().bakes,
                u64::from(frame == super::static_cache::STATIC_DEFER_FRAMES),
                "frame {frame}, mesh {mesh}"
            );
            if frame < super::static_cache::STATIC_DEFER_FRAMES {
                assert!(a.frozen.is_empty());
                assert!(a.surfaces.is_none());
            }
            consume(&mut a);
        }
        assert!(a.revisit(&s, &store));
        rebaked(&a, InvalidationReason::Payload, &s, &store);
    }
}

#[test]
fn static_cache_permanently_missing_texture_and_mesh_bake_then_arrival_rebakes() {
    for mesh in [false, true] {
        let (s, store, _) = payload_fixture(mesh);
        let empty = PayloadStore::default();
        // Not deferred: adapters have classified this unavailable payload as permanent.
        let mut a = fresh(&s, &empty, *applier().viewport());
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        consume(&mut a);
        a.apply(&s, &TxDelta::default(), &store);
        rebaked(&a, InvalidationReason::Payload, &s, &store);
    }
}

#[test]
fn static_cache_texture_and_mesh_payload_resize_rebakes() {
    for mesh in [false, true] {
        let (mut s, mut store, hash) = payload_fixture(mesh);
        let mut a = fresh(&s, &store, *applier().viewport());
        consume(&mut a);
        let mut d = TxDelta::default();
        if mesh {
            let next_hash = Hash([10; 32]);
            let mut geo = store.meshes[&hash].clone();
            geo.positions.push([7., 7.]);
            store.meshes.insert(next_hash, geo);
            let m = s.meshes.get_mut(&5).unwrap();
            m.version += 1;
            m.surfaces[0].hash = Some(next_hash);
            m.surfaces[0].vertex_count += 1;
            d.meshes_upserted.push(5);
        } else {
            let next_hash = Hash([10; 32]);
            let mut px = store.textures[&hash].clone();
            px.width *= 2;
            px.rgba = vec![255; 512].into();
            px.data_len = 512;
            store.textures.insert(next_hash, px);
            let t = s.textures.get_mut(&5).unwrap();
            t.hash = Some(next_hash);
            t.version += 1;
            t.width *= 2;
            d.textures_upserted.push(5);
        }
        a.apply(&s, &d, &store);
        rebaked(&a, InvalidationReason::Payload, &s, &store);
    }
}

#[test]
fn static_cache_explicit_invalidation_reconciles_and_marks_alias_damage() {
    let mut s = prefix();
    let store = PayloadStore::default();
    let mut a = fresh(&s, &store, *applier().viewport());
    consume(&mut a);
    s.items.get_mut(&C1).unwrap().xform[4] += 17.;
    assert!(!a.invalidate_static(999));
    assert!(a.invalidate_static(P));
    a.apply(&s, &TxDelta::default(), &store);
    rebaked(&a, InvalidationReason::Explicit, &s, &store);
    let bake = &a.static_render.bakes[&P];
    assert!(a.list.texture_ops.iter().any(|op| matches!(op, TextureOp::Surface { id, surface } if *id == bake.texture && *surface == bake.surface)));
}

/// A mesh that gets new vertices while a picture holds its item is in the next picture, also when
/// a later message asks for that one. Its counts stay, so the held picture is kept until then.
#[test]
fn static_cache_mesh_changed_while_held_is_in_the_next_picture() {
    let (mut s, mut store, _) = payload_fixture(true);
    let m = s.meshes.get_mut(&5).unwrap();
    m.surfaces[0].hash = None;
    m.surfaces[0].format |= 1 << 25; // two floats a vertex
    let body = |x: f32| -> Vec<u8> {
        let head = [0.0; 10]; // bounds and UV scale
        let points = [0.0, 0.0, x, 0.0, 0.0, 8.0];
        let floats = head.iter().chain(&points).flat_map(|v: &f32| v.to_le_bytes());
        floats.chain([255; 12]).collect()
    };
    let ingest = |s: &ResolvedState, store: &mut PayloadStore, x: f32| {
        let (start, body) = (0, body(x));
        let at = crate::validate::BodyRef { mesh: 5, surface: 0, start, len: body.len() };
        store.dynamic.ingest(s, &[at], &body).unwrap();
    };
    ingest(&s, &mut store, 8.0);
    let mut a = fresh(&s, &store, *applier().viewport());
    consume(&mut a);
    s.meshes.get_mut(&5).unwrap().version += 1;
    ingest(&s, &mut store, 20.0);
    let changed = TxDelta { meshes_upserted: vec![5], ..TxDelta::default() };
    a.apply(&s, &changed, &store);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1, "the picture is held");
    consume(&mut a);
    assert!(a.invalidate_static(P));
    a.apply(&s, &TxDelta::default(), &store);
    rebaked(&a, InvalidationReason::Explicit, &s, &store);
}

#[test]
fn static_cache_pending_payload_arrives_before_cap() {
    for mesh in [false, true] {
        let (s, store, hash) = payload_fixture(mesh);
        let empty = PayloadStore::default();
        let mut a = applier();
        a.cover_walk = false;
        cache(&mut a, &[P]);
        a.defer(hash);
        let mut d = full_delta(&s);
        d.textures_upserted = s.textures.keys().copied().collect();
        a.apply(&s, &d, &empty);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 0);
        a.apply(&s, &TxDelta::default(), &store);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        same_as_fresh(&a, &s, &store);
    }
}

#[test]
fn static_cache_merged_structural_delta_survives_frozen_filtering() {
    let mut s = prefix();
    let store = PayloadStore::default();
    let mut a = fresh(&s, &store, *applier().viewport());
    consume(&mut a);
    s.items.get_mut(&C1).unwrap().draw_index = 25;
    a.prepare(
        &s,
        &TxDelta {
            items_upserted: vec![C1],
            ..TxDelta::default()
        },
    );
    s.items.get_mut(&C2).unwrap().xform[4] += 11.;
    let d = TxDelta {
        items_upserted: vec![C2],
        ..TxDelta::default()
    };
    a.prepare(&s, &d);
    a.apply(&s, &d, &store);
    rebaked(&a, InvalidationReason::Structure, &s, &store);
}

#[test]
fn static_cache_thrash_fallback_releases_and_retries_after_sixty_applies() {
    let mut s = prefix();
    let store = PayloadStore::default();
    let mut a = fresh(&s, &store, *applier().viewport());
    for _ in 0..3 {
        consume(&mut a);
        a.invalidate_static(P);
        a.apply(&s, &TxDelta::default(), &store);
    }
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 4);
    consume(&mut a);
    a.invalidate_static(P);
    a.apply(&s, &TxDelta::default(), &store);
    assert_eq!(
        a.static_cache.stats(P).unwrap().reason,
        Some(StaticReason::Thrash)
    );
    assert!(a.frozen.is_empty());
    assert!(a.static_render.bakes.is_empty());
    assert_eq!(a.surfaces.as_ref().unwrap().freed().len(), 1);
    for frame in 1..=60 {
        consume(&mut a);
        s.items.get_mut(&C1).unwrap().xform[4] += 0.1;
        a.apply(
            &s,
            &TxDelta {
                items_upserted: vec![C1],
                ..TxDelta::default()
            },
            &store,
        );
        if frame < 60 {
            assert_eq!(a.static_cache.stats(P).unwrap().bakes, 4);
            assert!(a.frozen.is_empty());
            let live = run(&s, false, false, Format::Rgb10A2);
            assert_eq!(executed(&a.list, None), executed(&live.list, None));
        }
    }
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 5);
    same_as_fresh(&a, &s, &store);
}

#[test]
fn restore_limit_fits_root_and_static_backing() {
    let s = prefix();
    let store = PayloadStore::default();
    let mut a = applier();
    a.max_texture_side = 8192;
    a.set_viewport(Viewport {
        width: 5120,
        height: 2880,
        global_xform: [8., 0., 0., 8., 0., 0.],
        ..*a.viewport()
    });
    cache(&mut a, &[P]);
    a.apply(&s, &full_delta(&s), &store);
    for (limit, size) in [(8192, [5120, 2880]), (4096, [4096, 2304])] {
        consume(&mut a);
        // The browser can announce the new limit before the restore draw.
        a.max_texture_side = limit;
        assert_eq!(a.restore_for_executor(&store, limit, None), limit == 4096);
        if limit == 4096 {
            assert!(a.reapply(&s, &store));
        }
        assert_eq!([a.list.target.width, a.list.target.height], size);
        let mut passes = a.surfaces.as_ref().unwrap().passes();
        let target = passes.next().unwrap().0.target;
        assert_eq!([target.width, target.height], size);
        assert!(passes.next().is_none());
        assert_eq!(a.viewport().global_xform[0], size[0] as f32 / 640.);
    }
}

#[test]
fn restore_limit_rechecks_static_coverage() {
    let mut s = prefix();
    s.items.get_mut(&C2).unwrap().commands.list.clear();
    let store = super::surface_tests::alpha_edge(&mut s, C1);
    let mut a = applier();
    a.max_texture_side = 16384;
    cache(&mut a, &[P]);
    a.apply(&s, &full_delta(&s), &store);
    let count = |a: &Applier| {
        a.surfaces
            .as_ref()
            .unwrap()
            .passes()
            .next()
            .unwrap()
            .0
            .draws
            .len()
    };
    assert_eq!(count(&a), 1);
    consume(&mut a);
    assert!(!a.restore_for_executor(&store, 4096, None));
    assert_eq!(count(&a), 2);
}

#[test]
fn restore_limit_uses_baked_program_after_slot_reuse() {
    let mut s = prefix();
    let shader = screen_fixture(false, false);
    s.shaders = shader.shaders;
    s.shaders.get_mut(&41).unwrap().uses.clear();
    s.materials = shader.materials;
    s.items.get_mut(&C1).unwrap().material = Some(40);
    s.items.get_mut(&C2).unwrap().commands.list.clear();
    let mut store = PayloadStore::default();
    store.shaders.insert(
        CODE,
        "shader_type canvas_item; uniform float amount; void fragment() { COLOR.r = amount; }".into(),
    );
    let mut a = applier();
    let mut info = programs::ProgramInfo::from_meta_json(
        1,
        r#"{"blend":"mix","lightMode":"unshaded","uniforms":[],"samplers":[]}"#,
    ).unwrap();
    info.uniforms.push(programs::UniformDecl {
        name: "amount".into(),
        glsl_name: None,
        kind: programs::UniformKind::Float,
        components: 1,
        array: None,
        instance: false,
        unset: vec![0.],
        global: None,
    });
    a.set_program(CODE, ProgramEntry::Ready(info.clone()));
    a.max_texture_side = 8192;
    cache(&mut a, &[P]);
    a.apply(&s, &full_delta(&s), &store);
    let bake = |a: &Applier| {
        let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
        assert_eq!(list.draws.len(), 1);
        list.draws[0].program
    };
    let program = bake(&a);
    assert_ne!(program, 0);
    consume(&mut a);

    // A different shader now uses the same slot. Its first uniform multiplies alpha,
    // so applying its proof to the old binding would incorrectly hide the baked draw.
    let replacement = Hash([0x72; 32]);
    info.program = 2;
    info.alpha = Some(gsw_canvas_draw_list::cover::AlphaUniform {
        uniform: 0,
        component: 0,
    });
    a.set_program(replacement, ProgramEntry::Ready(info));
    a.binding_keys[(program - 1) as usize].as_mut().unwrap().hash = replacement;
    assert!(!a.restore_for_executor(&store, 4096, None));
    assert_eq!(bake(&a), program);
}

#[test]
fn restore_limit_preserves_pending_provision_and_merged_changes() {
    for merge in [false, true] {
        let mut s = prefix();
        s.items.get_mut(&Q).unwrap().clip = true;
        let empty = PayloadStore::default();
        let mut a = fresh(&s, &empty, *applier().viewport());
        consume(&mut a);
        let store = super::surface_tests::alpha_edge(&mut s, Q);
        let mut delta = TxDelta {
            items_upserted: vec![Q],
            items_commands: vec![Q],
            textures_upserted: vec![9],
            ..TxDelta::default()
        };
        a.prepare(&s, &delta);
        if merge {
            s.items.get_mut(&Q).unwrap().xform[5] = 20.;
            delta = TxDelta {
                items_upserted: vec![Q],
                ..TxDelta::default()
            };
            a.prepare(&s, &delta);
        }
        assert!(a.restore_for_executor(&empty, 320, None));
        assert!(!a.reapply(&s, &empty));
        assert!(a.prepared);
        assert_eq!(a.merged.is_some(), merge);
        let mut needed = Vec::new();
        a.needed(&s, &delta, &empty, &mut needed);
        assert_eq!(needed, [Hash([91; 32])]);
        assert_eq!(a.list.target.width, 320);
        assert_eq!(
            a.surfaces
                .as_ref()
                .unwrap()
                .passes()
                .next()
                .unwrap()
                .0
                .target
                .width,
            320
        );
        assert_eq!(a.list.draws.len(), 2);
        assert!(a.list.draws.iter().all(|d| d.texture != 9));
        assert_eq!(a.list.items.last().unwrap().xform[0], 0.5);
        // The provision is still outstanding. Pick the visible picture at half scale.
        assert_eq!(a.pick(&s, 155., 10.), Some(Q));
        assert_eq!(a.pick(&s, 310., 20.), None);
        assert_eq!(a.items[&Q].scissor, Some([150., 5., 10., 10.]));
        assert_eq!(a.items[&Q].final_xform[0], 0.5);
        consume(&mut a);
        a.apply(&s, &delta, &store);
        assert!(!a.prepared && a.merged.is_none());
        assert_eq!(a.list.draws.iter().filter(|d| d.texture == 9).count(), 1);
        let draw = a.list.draws.iter().find(|d| d.texture == 9).unwrap();
        let vertex = a.list.indices[draw.first_index as usize];
        let row = a.list.vertices[vertex as usize].item;
        assert_eq!(
            a.list.items[row as usize].xform[5],
            if merge { 10. } else { 0. }
        );
        consume(&mut a);
        a.apply(&s, &TxDelta::default(), &store);
        assert!(a
            .list
            .texture_ops
            .iter()
            .all(|op| !matches!(op, TextureOp::Upload { id: 9, .. })));
    }
}

#[test]
fn static_cache_size_guard_after_bake_is_live_and_unfrozen() {
    let s = prefix();
    let store = PayloadStore::default();
    let mut a = fresh(&s, &store, *applier().viewport());
    consume(&mut a);
    a.max_texture_side = 640;
    let mut vp = *a.viewport();
    vp.width = 641;
    a.set_viewport(vp);
    a.apply(&s, &TxDelta::default(), &store);
    assert_eq!(
        a.static_cache.stats(P).unwrap().reason,
        Some(StaticReason::TooLarge)
    );
    assert!(a.frozen.is_empty() && a.static_render.bakes.is_empty());
    let mut live = Applier::new(vp);
    live.cover_walk = false;
    live.apply(&s, &full_delta(&s), &store);
    assert_eq!(executed(&a.list, None), executed(&live.list, None));
}

#[test]
fn static_cache_nested_explicit_invalidation_refreshes_both_passes() {
    let mut s = prefix();
    let store = PayloadStore::default();
    let mut a = applier();
    a.cover_walk = false;
    // The outer pass samples the inner bake, as in the dependency-order fixture.
    let enclosing = 99;
    let mut g = s.items.remove(&G).unwrap();
    g.id = enclosing;
    s.items.insert(enclosing, g);
    s.items.get_mut(&P).unwrap().parent = Some(super::override_tests::in_item(enclosing));
    s.canvases
        .get_mut(&super::override_tests::CANVAS)
        .unwrap()
        .items[0] = enclosing;
    cache(&mut a, &[enclosing, P]);
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.static_cache.stats(enclosing).unwrap().bakes, 1);
    consume(&mut a);
    s.items.get_mut(&C1).unwrap().xform[4] += 5.;
    a.invalidate_static(P);
    a.apply(&s, &TxDelta::default(), &store);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 2);
    assert_eq!(a.static_cache.stats(enclosing).unwrap().bakes, 2);
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 2);
}

#[test]
fn static_cache_sampler_only_payload_is_watched_while_bound_white() {
    for deferred in [false, true] {
        let (mut s, mut store, hash) = payload_fixture(false);
        let screen = screen_fixture(false, false);
        s.shaders = screen.shaders;
        s.shaders.get_mut(&41).unwrap().uses.clear();
        s.materials = screen.materials;
        s.materials.get_mut(&40).unwrap().params = vec![Param {
            name: "paint".into(),
            ty: VariantType::Rid,
            value: ParamValue::Tex(5),
        }];
        let it = s.items.get_mut(&C1).unwrap();
        it.commands.list = vec![Command::Rect {
            aa: false,
            rect: [0., 0., 20., 20.],
            color: WHITE,
        }];
        it.material = Some(40);
        store.shaders.insert(CODE, "shader_type canvas_item; uniform sampler2D paint; void fragment() { COLOR = texture(paint, UV); }".into());
        let info = programs::ProgramInfo::from_meta_json(1, r#"{"blend":"mix","lightMode":"normal","uniforms":[],"samplers":[{"name":"paint","filter":"nearest","repeat":"disable"}]}"#).unwrap();
        let build = |store: &PayloadStore, defer: bool| {
            let mut a = applier();
            a.cover_walk = false;
            a.set_program(CODE, ProgramEntry::Ready(info.clone()));
            cache(&mut a, &[P]);
            if defer {
                a.defer(hash);
            }
            let mut d = full_delta(&s);
            d.textures_upserted.push(5);
            a.apply(&s, &d, store);
            a
        };
        let mut empty = PayloadStore::default();
        empty.shaders.insert(CODE, store.shaders[&CODE].clone());
        let mut a = build(&empty, deferred);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, u64::from(!deferred));
        consume(&mut a);
        a.apply(&s, &TxDelta::default(), &store);
        assert_eq!(
            a.static_cache.stats(P).unwrap().bakes,
            if deferred { 1 } else { 2 }
        );
        let oracle = build(&store, false);
        assert_eq!(
            executed(&a.list, Some(a.static_render.bakes[&P].texture)),
            executed(&oracle.list, Some(oracle.static_render.bakes[&P].texture))
        );
        assert_eq!(
            executed(
                a.surfaces.as_ref().unwrap().passes().next().unwrap().0,
                None
            ),
            executed(
                oracle.surfaces.as_ref().unwrap().passes().next().unwrap().0,
                None
            )
        );
        assert!(a.compute_frozen_resources().0.contains(&5));
    }
}

#[test]
fn static_cache_unrelated_payload_arrival_does_not_rebake() {
    let s = prefix();
    let mut store = PayloadStore::default();
    let mut a = fresh(&s, &store, *applier().viewport());
    consume(&mut a);
    let hash = Hash([66; 32]);
    a.defer(hash);
    store
        .shaders
        .insert(hash, "shader_type canvas_item;".into());
    a.apply(&s, &TxDelta::default(), &store);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
    assert_eq!(a.stats.relowered, 0);
}

fn hold_mode(a: &mut Applier, mode: f32, visible: bool) {
    a.set_overrides(
        &[P],
        &[
            1.,
            0.,
            0.,
            1.,
            0.,
            0.,
            1.,
            1.,
            1.,
            1.,
            if visible { 1. } else { 0. },
            mode,
            0.,
            0.,
            0.,
            0.,
        ],
    )
    .unwrap();
}

#[test]
fn static_cache_review_enclosing_nonmember_group_stays_live() {
    for mode in [
        CanvasGroupMode::ClipAndDraw,
        CanvasGroupMode::ClipOnly,
        CanvasGroupMode::Transparent,
    ] {
        for cover in [false, true] {
            let mut s = base();
            s.items.get_mut(&G).unwrap().canvas_group = Some(CanvasGroup {
                mode,
                clear_margin: 0.,
                fit_empty: true,
                fit_margin: 0.,
                blur_mipmaps: false,
            });
            let a = run(&s, true, cover, Format::Rgb10A2);
            let live = run(&s, false, cover, Format::Rgb10A2);
            let stats = a.static_cache.stats(P).unwrap();
            assert_eq!(stats.state, StaticState::Live, "{mode:?}");
            assert_eq!(stats.reason, Some(StaticReason::EnclosingGroup));
            assert!(a.frozen.is_empty());
            assert!(a
                .surfaces
                .as_ref()
                .is_none_or(|s| s.passes().next().is_none()));
            assert_eq!(format!("{:?}", a.list), format!("{:?}", live.list));
        }
    }
}

#[test]
fn static_cache_review_restore_child_before_lower_id_parent() {
    let s = prefix();
    let store = PayloadStore::default();
    let mut a = run(&s, true, false, Format::Rgb10A2);
    consume(&mut a);
    // G=10 is registered after its already-baked child P=11.
    cache(&mut a, &[G, P]);
    a.apply(&s, &TxDelta::default(), &store);
    assert_eq!(a.static_cache.stats(G).unwrap().state, StaticState::Baked);
    let inner = a.static_render.bakes[&P].surface;
    let outer = a.static_render.bakes[&G].surface;
    let alias = a.static_render.bakes[&P].texture;
    assert!(a
        .surfaces
        .as_ref()
        .unwrap()
        .passes()
        .any(|(l, _)| l.target.surface == outer && l.draws.iter().any(|d| d.texture == alias)));
    consume(&mut a);
    a.context_restored(&store);
    assert_eq!(
        a.surfaces
            .as_ref()
            .unwrap()
            .passes()
            .map(|(l, _)| l.target.surface)
            .collect::<Vec<_>>(),
        vec![inner, outer]
    );
}

#[test]
fn static_cache_review_frozen_to_cached_live_commands() {
    frozen_to_cached_current_commands(false);
}
#[test]
fn static_cache_review_frozen_to_cached_bake_commands() {
    frozen_to_cached_current_commands(true);
}
fn frozen_to_cached_current_commands(eligible: bool) {
    let mut s = if eligible { prefix() } else { base() };
    let store = PayloadStore::default();
    let mut a = run(&s, false, false, Format::Rgb10A2);
    hold_mode(&mut a, 1., true);
    a.apply(&s, &TxDelta::default(), &store);
    let held = executed(&a.list, None);
    s.items.get_mut(&C1).unwrap().commands.list = vec![Command::Rect {
        aa: false,
        rect: [2., 4., 17., 9.],
        color: [0., 1., 0., 1.],
    }];
    s.items.get_mut(&C1).unwrap().content_version += 1;
    a.apply(
        &s,
        &TxDelta {
            items_upserted: vec![C1],
            items_commands: vec![C1],
            ..TxDelta::default()
        },
        &store,
    );
    assert_eq!(
        executed(&a.list, None),
        held,
        "plain freeze holds the changed commands"
    );
    hold_mode(&mut a, 2., true);
    a.apply(&s, &TxDelta::default(), &store);
    let live = run(&s, false, false, Format::Rgb10A2);
    if eligible {
        let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
        same_draws(side, 0..2, &live.list, 0..2);
    } else {
        assert_eq!(
            a.static_cache.stats(P).unwrap().reason,
            Some(StaticReason::NotPrefix)
        );
        assert!(a.frozen.is_empty());
        assert_eq!(executed(&a.list, None), executed(&live.list, None));
        a.apply(&s, &TxDelta::default(), &store);
        assert_eq!(executed(&a.list, None), executed(&live.list, None));
    }
}

#[test]
fn static_cache_review_plain_frozen_keeps_removed_members() {
    let mut s = prefix();
    let store = PayloadStore::default();
    let mut a = run(&s, false, false, Format::Rgb10A2);
    hold_mode(&mut a, 1., true);
    a.apply(&s, &TxDelta::default(), &store);
    let held = executed(&a.list, None);
    s.items.remove(&C1);
    s.items.get_mut(&P).unwrap().children.retain(|id| *id != C1);
    a.apply(
        &s,
        &TxDelta {
            items_removed: vec![C1],
            items_upserted: vec![P],
            ..TxDelta::default()
        },
        &store,
    );
    a.force_walk = true;
    a.apply(&s, &TxDelta::default(), &store);
    assert!(a.items.contains_key(&C1) && a.frozen.contains_key(&C1));
    assert_eq!(executed(&a.list, None), held);
}

#[test]
fn static_cache_review_override_visibility_apply() {
    override_visibility(false);
}
#[test]
fn static_cache_review_override_visibility_refresh() {
    override_visibility(true);
}
fn override_visibility(refresh: bool) {
    for cover in [false, true] {
        let s = prefix();
        let store = PayloadStore::default();
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        let visible = a.list.draws.clone();
        consume(&mut a);
        for show in [false, true, false, true] {
            hold_mode(&mut a, 2., show);
            if refresh {
                a.refresh_overrides(&s, &store);
            } else {
                a.apply(&s, &TxDelta::default(), &store);
            }
            assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
            assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
            assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
            if show {
                assert_eq!(a.list.draws, visible);
                assert!(a.attach.iter().any(|a| a.item == P && a.synth));
            } else {
                let mut live = applier();
                live.cover_walk = cover;
                hold_mode(&mut live, 0., false);
                live.apply(&s, &full_delta(&s), &store);
                assert_eq!(executed(&a.list, None), executed(&live.list, None));
                let key = |a: &Applier| {
                    let q = a.attach.iter().find(|a| a.item == Q).unwrap();
                    (q.z, q.order)
                };
                assert_eq!(
                    key(&a),
                    key(&live),
                    "hidden prefix reserves no attach order"
                );
            }
        }
    }
}

#[test]
fn static_cache_review_host_visibility_keeps_bake() {
    let mut s = prefix();
    let store = PayloadStore::default();
    let mut a = run(&s, true, false, Format::Rgb10A2);
    for show in [false, true] {
        s.items.get_mut(&P).unwrap().visible = show;
        a.force_walk = true;
        a.apply(
            &s,
            &TxDelta {
                items_upserted: vec![P],
                ..TxDelta::default()
            },
            &store,
        );
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        if show {
            assert_eq!(a.list.draws.len(), 2);
        } else {
            let live = run(&s, false, false, Format::Rgb10A2);
            assert_eq!(executed(&a.list, None), executed(&live.list, None));
        }
    }
}

#[test]
fn static_cache_review_cull_mask_hides_root() {
    cull_mask_changed(false);
}
#[test]
fn static_cache_review_cull_mask_rebakes_mixed_member_layers() {
    cull_mask_changed(true);
}
fn cull_mask_changed(mixed: bool) {
    let mut s = prefix();
    // Check the cache hit itself, without a live ancestor pruning the whole canvas first.
    let parent = s.items.remove(&G).unwrap().parent;
    s.items.get_mut(&P).unwrap().parent = parent;
    s.canvases
        .get_mut(&super::override_tests::CANVAS)
        .unwrap()
        .items = vec![P, Q];
    if mixed {
        s.items.get_mut(&C2).unwrap().visibility_layer = 2;
    }
    let store = PayloadStore::default();
    let mut vp = *applier().viewport();
    vp.cull_mask = 3;
    let mut a = fresh(&s, &store, vp);
    consume(&mut a);
    vp.cull_mask = if mixed { 1 } else { 0 };
    a.set_viewport(vp);
    a.apply(&s, &TxDelta::default(), &store);
    let mut live = Applier::new(vp);
    live.cover_walk = false;
    live.apply(&s, &full_delta(&s), &store);
    if mixed {
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 2);
        let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
        assert_eq!(executed(side, None), executed_prefix(&live.list, 1));
        assert_eq!(
            a.static_cache
                .stats(P)
                .unwrap()
                .last_invalidation
                .unwrap()
                .reason,
            InvalidationReason::Target
        );
    } else {
        assert!(a.list.draws.is_empty());
        assert_eq!(executed(&a.list, None), executed(&live.list, None));
    }
}

fn executed_prefix(list: &DrawList, draws: usize) -> String {
    let mut list = list.clone();
    list.draws.truncate(draws);
    executed(&list, None)
}

/// Assembly compacts each surviving instanced range; compare the data at that range,
/// rather than expecting the offsets to survive removal of a prefix.
fn same_instances(left: &DrawList, ld: usize, right: &DrawList, rd: usize) {
    let l = left
        .instanced
        .iter()
        .find(|i| i.draw as usize == ld)
        .unwrap();
    let r = right
        .instanced
        .iter()
        .find(|i| i.draw as usize == rd)
        .unwrap();
    assert_eq!(l.count, r.count);
    let mut normalized = *l;
    normalized.draw = r.draw;
    normalized.first = r.first;
    assert_eq!(normalized, *r);
    assert_eq!(
        left.instances[l.first as usize..(l.first + l.count) as usize],
        right.instances[r.first as usize..(r.first + r.count) as usize],
        "instances at draw {ld}/{rd}"
    );
}

fn instanced_prefix(nested: bool) -> (ResolvedState, PayloadStore) {
    let (mut s, mut store, _) = super::override_tests::mesh_scene();
    s.items.get_mut(&G).unwrap().commands.list.clear();
    s.items.get_mut(&C2).unwrap().commands.list.clear();
    // With two roots, P bakes first; root 30's subsequent bake must clone a refilled list.
    for (id, x) in [(C1, 17.0), (Q, 217.0)] {
        s.items.get_mut(&id).unwrap().commands.list = vec![
            Command::SetTransform {
                transform: [1., 0., 0., 1., x, 0.],
            },
            Command::Multimesh {
                multimesh: 7,
                tex: None,
            },
        ];
    }
    if nested {
        let mut parent =
            super::override_tests::item(30, super::override_tests::in_item(G), vec![P], None);
        parent.draw_index = P as i64;
        s.items.get_mut(&G).unwrap().children = vec![30];
        s.items.get_mut(&P).unwrap().parent = Some(super::override_tests::in_item(30));
        s.items.insert(30, parent);
        s.items.get_mut(&P).unwrap().children = vec![C1];
        s.items.get_mut(&30).unwrap().children = vec![P, C2];
        s.items.get_mut(&C2).unwrap().parent = Some(super::override_tests::in_item(30));
        // The enclosing bake includes its own surviving MultiMesh, after the child quad.
        s.items.get_mut(&C2).unwrap().commands.list = vec![
            Command::SetTransform {
                transform: [1., 0., 0., 1., 117., 0.],
            },
            Command::Multimesh {
                multimesh: 7,
                tex: None,
            },
        ];
    }
    s.multimeshes.insert(
        7,
        Multimesh {
            id: 7,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            mesh: Some(5),
            format: MultimeshFormat::D2,
            colors: false,
            custom: false,
            instances: 2,
            visible: -1,
            custom_aabb: Some([0., 0., 0., 8., 8., 0.]),
            buffer_sha256: None,
        },
    );
    let floats: [f32; 16] = [
        1., 0., 0., 0., 0., 1., 0., 0., 1., 0., 0., 3., 0., 1., 0., 4.,
    ];
    let bytes: Vec<_> = floats.iter().flat_map(|v| v.to_le_bytes()).collect();
    store.multimeshes.ingest(
        &s,
        &[crate::validate::MmBufferRef {
            multimesh: 7,
            start: 0,
            floats: floats.len(),
        }],
        &bytes,
    );
    (s, store)
}

#[test]
fn static_cache_fix2_instanced_prefix_and_suffix() {
    instanced_bake(false);
}

#[test]
fn static_cache_fix2_two_roots_refill_instances_between_bakes() {
    instanced_bake(true);
}

fn instanced_bake(nested: bool) {
    for cover in [false, true] {
        let (s, store) = instanced_prefix(nested);
        let mut live = applier();
        live.cover_walk = cover;
        live.apply(&s, &full_delta(&s), &store);
        let mut a = applier();
        a.cover_walk = cover;
        cache(&mut a, if nested { &[P, 30] } else { &[P] });
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        if nested {
            assert_eq!(a.static_cache.stats(30).unwrap().bakes, 1);
        }
        let passes: Vec<_> = a.surfaces.as_ref().unwrap().passes().map(|p| p.0).collect();
        assert_eq!(passes.len(), if nested { 2 } else { 1 });
        same_draws(passes[0], 0..1, &live.list, 0..1);
        same_instances(passes[0], 0, &live.list, 0);
        if nested {
            same_draws(passes[1], 1..2, &live.list, 1..2);
            same_instances(passes[1], 1, &live.list, 1);
            assert_eq!(passes[1].instanced[0].first, 0);
        }
        let suffix = if nested { 2 } else { 1 };
        same_draws(&a.list, 1..2, &live.list, suffix..suffix + 1);
        same_instances(&a.list, 1, &live.list, suffix);
        assert_eq!(a.list.instanced[0].first, 0);
    }
}

#[test]
fn static_cache_fix2_clear_then_refresh_reconciles_live_commands() {
    release_refresh(false);
}

#[test]
fn static_cache_fix2_plain_frozen_then_refresh_releases_alias() {
    release_refresh(true);
}

fn release_refresh(frozen: bool) {
    for cover in [false, true] {
        let mut s = prefix();
        let store = PayloadStore::default();
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        let alias = a.static_render.bakes[&P].texture;
        consume(&mut a);
        if !frozen {
            let it = s.items.get_mut(&C1).unwrap();
            it.content_version += 1;
            it.commands.list = vec![Command::Rect {
                rect: [20., 30., 40., 50.],
                color: [0.3, 0.2, 0.1, 1.],
                aa: false,
            }];
            a.apply(
                &s,
                &TxDelta {
                    items_upserted: vec![C1],
                    items_commands: vec![C1],
                    ..Default::default()
                },
                &store,
            );
            consume(&mut a);
        }
        if frozen {
            hold_mode(&mut a, 1., true);
        } else {
            a.set_overrides(&[], &[]).unwrap();
        }
        assert_eq!(a.refresh_overrides(&s, &store), overrides::Refresh::Walked);
        assert!(
            !a.list.draws.iter().any(|d| d.texture == alias),
            "freed alias remains in root draws"
        );
        assert!(a
            .list
            .texture_ops
            .iter()
            .any(|op| matches!(op, TextureOp::Free { id } if *id == alias)));
        let mut live = applier();
        live.cover_walk = cover;
        if frozen {
            hold_mode(&mut live, 1., true);
        }
        live.apply(&s, &full_delta(&s), &store);
        assert_eq!(executed(&a.list, None), executed(&live.list, None));
        assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
        assert_eq!(a.surfaces.as_ref().unwrap().freed().len(), 1);
    }
}

#[test]
fn static_cache_fix2_ancestor_alpha_apply_keeps_bake() {
    ancestor_alpha(false);
}

#[test]
fn static_cache_fix2_ancestor_alpha_refresh_keeps_bake() {
    ancestor_alpha(true);
}

fn ancestor_alpha(refresh: bool) {
    for cover in [false, true] {
        let mut s = prefix();
        s.items.get_mut(&P).unwrap().modulate[3] = 0.5;
        let store = PayloadStore::default();
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        let visible = a.list.draws.clone();
        let alias = a.static_render.bakes[&P].texture;
        consume(&mut a);
        for alpha in [0., 1., 0.01, 1.] {
            let mut live = applier();
            live.cover_walk = cover;
            if refresh {
                let mut ancestor = [
                    1., 0., 0., 1., 0., 0., 1., 1., 1., alpha, 1., 0., 0., 0., 0., 0.,
                ];
                let root = [
                    1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
                ];
                a.set_overrides(&[G, P], &[ancestor, root].concat())
                    .unwrap();
                a.refresh_overrides(&s, &store);
                ancestor[11] = 0.;
                live.set_overrides(&[G], &ancestor).unwrap();
            } else {
                s.items.get_mut(&G).unwrap().modulate[3] = alpha;
                a.apply(
                    &s,
                    &TxDelta {
                        items_upserted: vec![G],
                        ..Default::default()
                    },
                    &store,
                );
            }
            live.apply(&s, &full_delta(&s), &store);
            assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
            assert_eq!(a.static_cache.totals().invalidations, 0);
            assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
            assert_eq!(a.static_render.bakes[&P].texture, alias);
            if alpha * 0.5 < 0.007 {
                assert_eq!(executed(&a.list, None), executed(&live.list, None));
                assert!(!a.attach.iter().any(|a| a.item == P && a.synth));
            } else {
                assert_eq!(a.list.draws, visible);
            }
            consume(&mut a);
        }
    }
}

#[test]
fn static_cache_fix3_refresh_ancestor_override_rebakes() {
    for cover in [false, true] {
        let s = prefix();
        let store = PayloadStore::default();
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        consume(&mut a);
        let ancestor = [
            1., 0., 0., 1., 100., 0., 1., 1., 1., 1., 1., 0., 0., 0., 0., 0.,
        ];
        let root = [
            1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
        ];
        a.set_overrides(&[G, P], &[ancestor, root].concat())
            .unwrap();
        assert_eq!(a.refresh_overrides(&s, &store), overrides::Refresh::Walked);
        let stats = a.static_cache.stats(P).unwrap();
        assert_eq!(stats.bakes, 2);
        assert_eq!(stats.state, StaticState::Baked);
        let invalidation = stats.last_invalidation.unwrap();
        assert_eq!(invalidation.reason, InvalidationReason::AncestorEnvironment);
        assert_eq!(
            invalidation.frame, 1,
            "refresh does not advance the host frame"
        );
        let mut oracle = applier();
        oracle.cover_walk = cover;
        oracle
            .set_overrides(&[G, P], &[ancestor, root].concat())
            .unwrap();
        oracle.apply(&s, &full_delta(&s), &store);
        let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
        let want = oracle.surfaces.as_ref().unwrap().passes().next().unwrap().0;
        assert_eq!(executed(side, None), executed(want, None), "bake list");
        assert_eq!(
            executed(&a.list, Some(a.static_render.bakes[&P].texture)),
            executed(&oracle.list, Some(oracle.static_render.bakes[&P].texture)),
            "root list"
        );
    }
}

#[test]
fn static_cache_fix3_refresh_nonmember_visibility_rechecks_prefix() {
    for cover in [false, true] {
        for interleaved in [false, true] {
            let mut s = prefix();
            s.items.get_mut(&Q).unwrap().z_index = if interleaved { 1 } else { -1 };
            if interleaved {
                s.items.get_mut(&C2).unwrap().z_index = 2;
            }
            let store = PayloadStore::default();
            let root = [
                1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
            ];
            let hidden = [
                1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 0., 0., 0., 0., 0., 0.,
            ];
            let mut a = applier();
            a.cover_walk = cover;
            a.set_overrides(&[P, Q], &[root, hidden].concat()).unwrap();
            a.apply(&s, &full_delta(&s), &store);
            assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
            consume(&mut a);
            // Removing Q's visibility override exposes it before/inside the held range.
            a.set_overrides(&[P], &root).unwrap();
            assert_eq!(a.refresh_overrides(&s, &store), overrides::Refresh::Walked);
            let stats = a.static_cache.stats(P).unwrap();
            assert_eq!(stats.state, StaticState::Live);
            assert_eq!(stats.reason, Some(StaticReason::NotPrefix));
            assert_eq!(stats.bakes, 1);
            let invalidation = stats.last_invalidation.unwrap();
            assert_eq!(invalidation.reason, InvalidationReason::AttachInterleaved);
            assert_eq!(
                invalidation.frame, 1,
                "refresh does not advance the host frame"
            );
            assert!(a.frozen.is_empty(), "ineligible roots run unfrozen");
            let live = run(&s, false, cover, Format::Rgb10A2);
            assert_eq!(executed(&a.list, None), executed(&live.list, None));
            assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
        }
    }
}

#[test]
fn static_cache_fix3_copy_quad_is_not_a_cover() {
    for format in [Format::Rgba8, Format::Rgb10A2] {
        let mut s = prefix();
        s.items.get_mut(&P).unwrap().modulate[3] = 0.5;
        let live = run(&s, false, true, format);
        let mut a = run(&s, true, true, format);
        assert!(a.list.target.opaque);
        assert_eq!(live.stats.covers, 0);
        for _ in 0..2 {
            let texture = a.static_render.bakes[&P].texture;
            assert_eq!(
                a.stats.covers, live.stats.covers,
                "COPY is not a root cover"
            );
            assert_eq!(a.stats.tile_covers, 0, "COPY is not a depth-tile owner");
            let quad = a.list.draws.iter().find(|d| d.texture == texture).unwrap();
            assert_eq!(quad.blend, Blend::Disabled as u32);
            assert_eq!(quad.program, BUILTIN_PROGRAM);
            assert_eq!(quad.sampler, Sampler::CLAMP);
            assert_eq!(
                quad.flags, 0,
                "no executor or wire flag for cover exclusion"
            );
            let facts = super::cover::Facts {
                resident: &a.resident,
                applier: &a,
            };
            let mut walk = gsw_canvas_draw_list::cover::CoverWalk::default();
            walk.run(&a.list, &facts);
            assert_eq!(walk.covers, live.stats.covers, "fresh classification");
            let index = a
                .list
                .draws
                .iter()
                .position(|d| d.texture == texture)
                .unwrap();
            assert_eq!(
                gsw_canvas_draw_list::cover::draw_claim(&a.list, index, &facts, 0),
                None,
                "local cover scan excludes COPY"
            );
            // Put a draw before COPY to exercise tile ownership independently of eligibility.
            let mut probe = a.list.clone();
            probe.draws.swap(0, 1);
            probe.dirty.draws = true;
            let mut tiles = gsw_canvas_draw_list::cover::tiles::TileWalk::default();
            tiles.min_cover_area = 0;
            tiles.min_hidden_px = 1;
            tiles.run(&probe, &facts);
            assert_eq!(tiles.covers, 0, "tile classification excludes COPY");
            assert!(a.cover_recheck());
            consume(&mut a);
            a.force_walk = true;
            a.apply(&s, &TxDelta::default(), &PayloadStore::default());
        }
    }
}

fn environment_apply(a: &mut Applier, s: &ResolvedState, ids: Vec<Id>) {
    consume(a);
    a.apply(
        s,
        &TxDelta {
            items_upserted: ids,
            ..Default::default()
        },
        &PayloadStore::default(),
    );
}

fn environment_live(a: &Applier, s: &ResolvedState, cover: bool, reason: StaticReason) {
    let stats = a.static_cache.stats(P).unwrap();
    assert_eq!(stats.state, StaticState::Live);
    assert_eq!(stats.reason, Some(reason));
    assert_eq!(stats.bakes, 1, "refusal must not bake again");
    assert!(a.frozen.is_empty());
    assert!(a.static_render.bakes.is_empty());
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
    let live = run(s, false, cover, Format::Rgb10A2);
    assert_eq!(executed(&a.list, None), executed(&live.list, None));
}

#[test]
fn static_cache_environment_ancestor_z_breaks_prefix() {
    for cover in [false, true] {
        let mut s = prefix();
        let q = s.items.get_mut(&Q).unwrap();
        q.z_index = 1;
        q.commands.list = vec![Command::Rect {
            aa: false,
            rect: [17., 203., 12., 12.],
            color: [1., 0., 0., 1.],
        }];
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        s.items.get_mut(&G).unwrap().z_index = 2;
        environment_apply(&mut a, &s, vec![G]);
        environment_live(&a, &s, cover, StaticReason::NotPrefix);
    }
}

#[test]
fn static_cache_environment_new_enclosing_group_refuses() {
    for cover in [false, true] {
        for mode in [
            CanvasGroupMode::Transparent,
            CanvasGroupMode::ClipOnly,
            CanvasGroupMode::ClipAndDraw,
        ] {
            let mut s = prefix();
            let mut a = run(&s, true, cover, Format::Rgb10A2);
            s.items.get_mut(&G).unwrap().canvas_group = Some(CanvasGroup {
                mode,
                clear_margin: 0.,
                fit_empty: true,
                fit_margin: 0.,
                blur_mipmaps: false,
            });
            environment_apply(&mut a, &s, vec![G]);
            environment_live(&a, &s, cover, StaticReason::EnclosingGroup);
            assert!(!a.attach.iter().any(|e| e.synth && e.item == P));
        }
    }
}

fn environment_rebake(change: usize) {
    for cover in [false, true] {
        let mut s = prefix();
        if change == 1 {
            for id in [P, C1, C2] {
                s.items.get_mut(&id).unwrap().use_parent_material = true;
            }
        }
        if change == 2 {
            let g = s.items.get_mut(&G).unwrap();
            g.clip = true;
            g.custom_rect = true;
            g.custom_rect_rect = [0., 0., 80., 80.];
        }
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        match change {
            0 => s.items.get_mut(&G).unwrap().modulate = [0.75, 0.625, 0.875, 0.5],
            1 => {
                s.shaders.insert(
                    41,
                    Shader {
                        id: 41,
                        origin: Origin::Created,
                        status: EntryStatus::Ok,
                        reason: None,
                        version: 1,
                        mode: Some(ShaderMode::CanvasItem),
                        source: None,
                        hash: None,
                        payload_bytes: 0,
                        builtin: Some(Builtin {
                            blend_mode: BlendMode::Add,
                            light_mode: LightMode::Unshaded,
                            particles_animation: false,
                        }),
                        process: None,
                        uses: vec![],
                        default_textures: vec![],
                    },
                );
                s.materials.insert(
                    40,
                    Material {
                        id: 40,
                        origin: Origin::Created,
                        status: EntryStatus::Ok,
                        reason: None,
                        version: 1,
                        shader: Some(41),
                        params: vec![],
                    },
                );
                s.items.get_mut(&G).unwrap().material = Some(40);
            }
            2 => s.items.get_mut(&G).unwrap().custom_rect_rect = [0., 0., 20., 20.],
            _ => unreachable!(),
        }
        environment_apply(&mut a, &s, vec![G]);
        let stats = a.static_cache.stats(P).unwrap();
        assert_eq!(stats.bakes, 2);
        assert_eq!(stats.state, StaticState::Baked);
        assert_eq!(
            stats.last_invalidation.unwrap().reason,
            InvalidationReason::AncestorEnvironment
        );
        let oracle = run(&s, true, cover, Format::Rgb10A2);
        let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
        let want = oracle.surfaces.as_ref().unwrap().passes().next().unwrap().0;
        assert_eq!(executed(side, None), executed(want, None), "bake list");
        assert_eq!(
            executed(&a.list, Some(a.static_render.bakes[&P].texture)),
            executed(&oracle.list, Some(oracle.static_render.bakes[&P].texture)),
            "root list"
        );
    }
}

#[test]
fn static_cache_environment_modulate_rebakes() {
    environment_rebake(0);
}
#[test]
fn static_cache_environment_material_rebakes() {
    environment_rebake(1);
}
#[test]
fn static_cache_environment_clip_rebakes() {
    environment_rebake(2);
}

#[test]
fn static_cache_environment_alpha_cut_retains_bake() {
    for cover in [false, true] {
        let mut s = prefix();
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        for alpha in [0., 1.] {
            s.items.get_mut(&G).unwrap().modulate[3] = alpha;
            environment_apply(&mut a, &s, vec![G]);
            assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
            assert_eq!(a.static_cache.totals().invalidations, 0);
            assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
            assert_eq!(a.attach.iter().any(|e| e.item == P && e.synth), alpha != 0.);
        }
    }
}

#[test]
fn static_cache_environment_canvas_and_sampler_inputs_rebake() {
    use super::override_tests::CANVAS;
    for cover in [false, true] {
        for change in 0..6 {
            let mut s = prefix();
            let mut a = run(&s, true, cover, Format::Rgb10A2);
            match change {
                0 => s.default_texture_filter = Filter::Linear,
                1 => s.default_texture_repeat = Repeat::Enabled,
                2 => s.canvases.get_mut(&CANVAS).unwrap().modulate = [0.5, 0.75, 0.875, 1.],
                3 => s.canvases.get_mut(&CANVAS).unwrap().layer = 2,
                4 => s.canvases.get_mut(&CANVAS).unwrap().sublayer = 2,
                5 => s.canvases.get_mut(&CANVAS).unwrap().xform[4] += 5.,
                _ => unreachable!(),
            }
            // Even an apply with no structural delta must validate the inherited inputs.
            environment_apply(&mut a, &s, vec![]);
            assert_eq!(a.static_cache.stats(P).unwrap().bakes, 2, "input {change}");
            let oracle = run(&s, true, cover, Format::Rgb10A2);
            let side = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
            let want = oracle.surfaces.as_ref().unwrap().passes().next().unwrap().0;
            assert_eq!(executed(side, None), executed(want, None), "input {change}");
        }
    }
}

#[test]
fn static_cache_environment_ancestor_copy_refuses() {
    for cover in [false, true] {
        for before_bake in [false, true] {
            let mut s = prefix();
            if before_bake {
                s.items.get_mut(&G).unwrap().copy_to_backbuffer = Some([0.; 4]);
            }
            let mut a = run(&s, true, cover, Format::Rgb10A2);
            if !before_bake {
                s.items.get_mut(&G).unwrap().copy_to_backbuffer = Some([0.; 4]);
                environment_apply(&mut a, &s, vec![G]);
            }
            let stats = a.static_cache.stats(P).unwrap();
            assert_eq!(stats.state, StaticState::Live);
            assert_eq!(
                stats.reason.as_ref().unwrap().as_str(),
                "static-enclosing-group"
            );
            assert_eq!(stats.bakes, u64::from(!before_bake));
            assert!(a.frozen.is_empty());
            assert!(!a.attach.iter().any(|e| e.item == P && e.synth));
            let live = run(&s, false, cover, Format::Rgb10A2);
            assert_eq!(executed(&a.list, None), executed(&live.list, None));
        }
    }
}

#[test]
fn static_cache_environment_sustained_fade_uses_thrash_guard() {
    for cover in [false, true] {
        let mut s = prefix();
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        for alpha in [0.9, 0.8, 0.7, 0.6] {
            s.items.get_mut(&G).unwrap().modulate[3] = alpha;
            environment_apply(&mut a, &s, vec![G]);
        }
        let stats = a.static_cache.stats(P).unwrap();
        assert_eq!(stats.bakes, 4);
        assert_eq!(stats.state, StaticState::Live);
        assert_eq!(stats.reason, Some(StaticReason::Thrash));
        assert!(a.frozen.is_empty());
        let live = run(&s, false, cover, Format::Rgb10A2);
        assert_eq!(executed(&a.list, None), executed(&live.list, None));
    }
}

#[test]
fn static_cache_environment_compares_float_bits() {
    let mut s = prefix();
    s.items.get_mut(&G).unwrap().modulate[0] = 0.;
    let mut a = run(&s, true, false, Format::Rgb10A2);
    s.items.get_mut(&G).unwrap().modulate[0] = -0.;
    environment_apply(&mut a, &s, vec![G]);
    assert_eq!(
        a.static_cache.stats(P).unwrap().bakes,
        2,
        "signed zero differs"
    );
    s.items.get_mut(&G).unwrap().modulate[0] = f32::from_bits(0x7fc00001);
    environment_apply(&mut a, &s, vec![G]);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 3);
    environment_apply(&mut a, &s, vec![]);
    assert_eq!(
        a.static_cache.stats(P).unwrap().bakes,
        3,
        "identical NaN bits match"
    );
}

#[test]
fn static_cache_perf_content_only_does_not_walk() {
    for cover in [false, true] {
        let mut s = prefix();
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        let serial = a.walk_serial;
        s.items.get_mut(&Q).unwrap().commands.list = vec![Command::Rect {
            aa: false,
            rect: [300., 10., 20., 20.],
            color: [0.5, 0.25, 1., 1.],
        }];
        consume(&mut a);
        a.apply(
            &s,
            &TxDelta {
                items_upserted: vec![Q],
                items_commands: vec![Q],
                ..Default::default()
            },
            &PayloadStore::default(),
        );
        assert!(
            !a.stats.structural,
            "content-only apply must retain the attach table"
        );
        assert_eq!(a.walk_serial, serial);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
    }
}

#[test]
fn static_cache_perf_unchanged_refresh_does_not_walk() {
    for cover in [false, true] {
        let s = prefix();
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        consume(&mut a);
        let serial = a.walk_serial;
        let mut vals = vec![
            1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
        ];
        vals.extend_from_slice(&[
            1., 0., 0., 1., 1., 0., 1., 1., 1., 1., 1., 0., 0., 0., 0., 0.,
        ]);
        a.set_overrides(&[P, Q], &vals).unwrap();
        assert_eq!(
            a.refresh_overrides(&s, &PayloadStore::default()),
            overrides::Refresh::Moved
        );
        assert_eq!(a.walk_serial, serial);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    }
}

#[test]
fn static_cache_perf_default_off_refresh_preserves_pending_walk() {
    let s = prefix();
    let mut a = run(&s, false, false, Format::Rgb10A2);
    consume(&mut a);
    let serial = a.walk_serial;
    let mut viewport = *a.viewport();
    viewport.width += 1;
    a.set_viewport(viewport);
    a.set_overrides(
        &[Q],
        &[
            1., 0., 0., 1., 2., 0., 1., 1., 1., 1., 1., 0., 0., 0., 0., 0.,
        ],
    )
    .unwrap();
    assert_eq!(
        a.refresh_overrides(&s, &PayloadStore::default()),
        overrides::Refresh::Moved
    );
    assert_eq!(
        a.walk_serial, serial,
        "default-off refresh leaves force_walk for apply"
    );
    assert!(a.force_walk);
    // With this unclipped fixture, moving the row before replacing the viewport gives
    // the original refresh result, including buffers and dirty ranges.
    let mut oracle = run(&s, false, false, Format::Rgb10A2);
    consume(&mut oracle);
    oracle
        .set_overrides(
            &[Q],
            &[
                1., 0., 0., 1., 2., 0., 1., 1., 1., 1., 1., 0., 0., 0., 0., 0.,
            ],
        )
        .unwrap();
    oracle.refresh_overrides(&s, &PayloadStore::default());
    oracle.set_viewport(viewport);
    assert_eq!(format!("{:?}", a.list), format!("{:?}", oracle.list));
    a.apply(&s, &TxDelta::default(), &PayloadStore::default());
    assert_eq!(a.walk_serial, serial + 1);
}

#[test]
fn static_cache_perf_chain_matches_recursive_cull() {
    use super::override_tests::{item, CANVAS};
    for cover in [false, true] {
        for group in [false, true] {
            let mut s = prefix();
            let h = 30;
            s.items.get_mut(&G).unwrap().children = vec![h];
            s.items.get_mut(&P).unwrap().parent = Some(Parent {
                kind: ParentKind::Item,
                id: h,
            });
            let mut ancestor = item(
                h,
                Parent {
                    kind: ParentKind::Item,
                    id: G,
                },
                vec![P],
                None,
            );
            ancestor.xform = [1.25, 0.125, -0.25, 1.5, 8., 3.];
            ancestor.modulate = [0.75, 0.875, 0.625, 0.9];
            ancestor.z_relative = false;
            ancestor.z_index = -2;
            ancestor.use_parent_material = true;
            ancestor.clip = true;
            ancestor.custom_rect = true;
            ancestor.custom_rect_rect = [-100., -100., 500., 500.];
            s.items.insert(h, ancestor);
            let g = s.items.get_mut(&G).unwrap();
            g.xform = [1.125, 0., 0.25, 0.875, 10., 100.];
            g.modulate = [0.875, 0.5, 0.75, 0.8];
            g.z_index = -4;
            g.material = Some(91);
            g.clip = true;
            g.custom_rect = true;
            g.custom_rect_rect = [-100., -100., 700., 500.];
            if group {
                g.copy_to_backbuffer = Some([0.; 4]);
            }
            s.items.get_mut(&P).unwrap().use_parent_material = true;
            s.items.get_mut(&P).unwrap().z_index = 1;
            s.items.get_mut(&Q).unwrap().z_index = 10;
            let c = s.canvases.get_mut(&CANVAS).unwrap();
            c.xform = [0.875, 0., 0., 1.125, 4., 5.];
            c.modulate = [0.875, 0.75, 0.5, 1.];
            c.layer = -2;
            c.sublayer = 7;
            s.default_texture_filter = Filter::Linear;
            s.default_texture_repeat = Repeat::Enabled;
            let mut a = applier();
            a.cover_walk = cover;
            a.viewport.cull_mask = 3;
            let root = [
                1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
            ];
            let ov = [
                1., 0., 0., 1., 1., 2., 0.75, 0.875, 1., 1., 1., 0., 1., 2., 3., 4.,
            ];
            a.set_overrides(&[P, G], &[root, ov].concat()).unwrap();
            a.apply(&s, &full_delta(&s), &PayloadStore::default());
            let walked = a.static_render.environments[&P];
            assert_eq!(a.static_environment_chain(&s, P), Some(walked));
            assert_ne!(walked.parent_xform, geom::IDENTITY.map(f32::to_bits));
            assert_ne!(walked.parent_modulate, WHITE.map(f32::to_bits));
            assert_eq!(walked.parent_z, -2);
            assert_eq!(walked.material_owner, Some((G, Some(91))));
            assert!(walked.clip.is_some());
            assert_eq!(
                (walked.layer, walked.sublayer, walked.cull_mask),
                (-2, 7, 3)
            );
            assert_eq!(walked.filter, Filter::Linear);
            assert_eq!(walked.repeat, Repeat::Enabled);
            assert_eq!(walked.enclosing_group, group);
            if !group {
                assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
                consume(&mut a);
                let serial = a.walk_serial;
                a.apply(&s, &TxDelta::default(), &PayloadStore::default());
                assert_eq!(a.walk_serial, serial);
                assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
            }
        }
    }
}

#[test]
fn static_cache_perf_equal_ancestor_refresh_does_not_walk_members() {
    for cover in [false, true] {
        let s = prefix();
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        consume(&mut a);
        let serial = a.walk_serial;
        let root = [
            1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
        ];
        let ancestor = [
            1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 0., 0., 0., 0., 0.,
        ];
        a.set_overrides(&[P, G], &[root, ancestor].concat())
            .unwrap();
        assert_eq!(
            a.refresh_overrides(&s, &PayloadStore::default()),
            overrides::Refresh::Moved
        );
        assert_eq!(a.walk_serial, serial);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        assert!(!a.overrides_dirty());
    }
}

#[test]
fn static_cache_perf_ancestor_self_modulate_does_not_walk_members() {
    for cover in [false, true] {
        let mut s = prefix();
        let root = s.items.get_mut(&P).unwrap();
        root.clip = true;
        root.custom_rect = true;
        root.custom_rect_rect = [0., 0., 300., 300.];
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        consume(&mut a);
        let serial = a.walk_serial;
        let draws = a.list.draws.clone();
        // self_modulate changes this drawless ancestor's row, but is not inherited.
        // The row update must stop at the validated bake, whose members were not walked.
        s.items.get_mut(&G).unwrap().self_modulate = [0.5, 0.75, 0.25, 0.5];
        a.apply(
            &s,
            &TxDelta {
                items_upserted: vec![G],
                ..Default::default()
            },
            &PayloadStore::default(),
        );
        assert_eq!(a.walk_serial, serial);
        assert!(!a.stats.structural);
        assert_eq!(a.list.draws, draws);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
        assert_eq!(a.static_cache.totals().invalidations, 0);
        assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
    }
}

/// A suffix item parked off screen at bake time and moved on screen on a later non-walk frame
/// must be un-parked: the bake's prefix splice re-records attach positions for the parking flip.
#[test]
fn static_cache_bake_splice_keeps_parking_flip_positions() {
    let parked = |tx: f32| {
        let mut s = prefix();
        s.items.get_mut(&Q).unwrap().xform[4] = tx;
        s
    };
    for cover in [false, true] {
        // Through apply: the host moves Q back on screen.
        let store = PayloadStore::default();
        let mut a = run(&parked(1000.0), true, cover, Format::Rgb10A2);
        assert!(a.parking, "fixture must exercise parking");
        assert_eq!(a.static_cache.stats(P).unwrap().state, StaticState::Baked);
        consume(&mut a);
        let moved = parked(0.0);
        a.apply(
            &moved,
            &TxDelta {
                items_upserted: vec![Q],
                ..TxDelta::default()
            },
            &store,
        );
        assert_eq!(a.list.draws.len(), 2, "quad plus Q (cover={cover})");
        let oracle = fresh(&moved, &store, *a.viewport());
        assert_eq!(
            executed(&a.list, Some(a.static_render.bakes[&P].texture)),
            executed(&oracle.list, Some(oracle.static_render.bakes[&P].texture)),
            "root list (cover={cover})"
        );

        // Through refresh_overrides: a client translate moves Q back on screen.
        let s = parked(1000.0);
        let mut a = run(&s, true, cover, Format::Rgb10A2);
        consume(&mut a);
        let mut control = run(&s, false, cover, Format::Rgb10A2);
        consume(&mut control);
        let cached = [1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.];
        let shift = [1., 0., 0., 1., -1000., 0., 1., 1., 1., 1., 1., 0., 0., 0., 0., 0.];
        a.set_overrides(&[P, Q], &[cached, shift].concat()).unwrap();
        a.refresh_overrides(&s, &store);
        control.set_overrides(&[Q], &shift).unwrap();
        control.refresh_overrides(&s, &store);
        assert_eq!(a.list.draws.len(), 2, "quad plus Q after refresh (cover={cover})");
        let n = control.list.draws.len();
        same_draws(&a.list, 1..2, &control.list, n - 1..n);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    }
}

fn released_texture_fixture() -> (ResolvedState, PayloadStore, Hash) {
    let (s, mut store, hash) = payload_fixture(false);
    let mut px = payloads::texture_rgba8("RGBA8", 8, 8, &[255; 256]).unwrap();
    px.refetchable = true;
    store.insert(hash, payloads::Decoded::Texture(px));
    (s, store, hash)
}

#[test]
fn static_cache_bakes_and_rebakes_from_root_residency_after_pixel_release() {
    let (s, mut store, hash) = released_texture_fixture();
    let mut a = applier();
    a.cover_walk = false;
    a.apply(&s, &super::override_tests::full_delta_tex(&s), &store);
    consume(&mut a);
    a.uploaded_hashes.clear();
    assert!(store.release_pixels(&hash));
    assert!(!store.has_pixels(&hash));
    cache(&mut a, &[P]);
    a.apply(&s, &TxDelta::default(), &store);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    same_as_fresh(&a, &s, &released_texture_fixture().1);
    assert!(a.uploaded_hashes.is_empty());
    assert!(
        a.surfaces
            .as_ref()
            .unwrap()
            .resident_texture_hashes()
            .next()
            .is_none(),
        "static lists share root residency; they have no applier residents"
    );
    consume(&mut a);
    assert!(a.invalidate_static(P));
    a.apply(&s, &TxDelta::default(), &store);
    rebaked(
        &a,
        InvalidationReason::Explicit,
        &s,
        &released_texture_fixture().1,
    );
    assert!(a.uploaded_hashes.is_empty());
    assert_eq!(a.restore_missing(&store), vec![hash]);
    let arrived = released_texture_fixture().1;
    a.context_restored(&arrived);
    assert!(a.uploaded_hashes.contains(&hash));
    assert!(a
        .surfaces
        .as_ref()
        .unwrap()
        .passes()
        .any(|(l, _)| l.draws.iter().any(|d| d.texture == 5)));
    consume(&mut a);
    a.apply(&s, &TxDelta::default(), &arrived);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 3);
    same_as_fresh(&a, &s, &arrived);
}

#[test]
fn static_cache_released_metadata_defers_bake_until_refetched() {
    let (s, mut store, hash) = released_texture_fixture();
    assert!(store.release_pixels(&hash));
    let mut a = applier();
    a.cover_walk = false;
    cache(&mut a, &[P]);
    let d = super::override_tests::full_delta_tex(&s);
    a.prepare(&s, &d);
    let mut needed = Vec::new();
    a.needed(&s, &d, &store, &mut needed);
    assert_eq!(needed, vec![hash]);
    a.defer(hash);
    a.apply(&s, &d, &store);
    assert_eq!(
        a.static_cache.stats(P).unwrap().bakes,
        0,
        "retained dimensions do not make a released body ready for baking"
    );
    consume(&mut a);
    let arrived = released_texture_fixture().1;
    assert!(a.revisit(&s, &arrived));
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    same_as_fresh(&a, &s, &arrived);
}

#[test]
fn static_cache_released_metadata_arrival_rebakes_after_defer_cap() {
    let (s, mut store, hash) = released_texture_fixture();
    assert!(store.release_pixels(&hash));
    let mut a = applier();
    a.cover_walk = false;
    cache(&mut a, &[P]);
    a.defer(hash);
    let d = super::override_tests::full_delta_tex(&s);
    let no_delta = TxDelta::default();
    for frame in 0..=super::static_cache::STATIC_DEFER_FRAMES {
        a.apply(&s, if frame == 0 { &d } else { &no_delta }, &store);
        consume(&mut a);
    }
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    let arrived = released_texture_fixture().1;
    assert!(a.revisit(&s, &arrived));
    rebaked(&a, InvalidationReason::Payload, &s, &arrived);
}

#[test]
fn static_cache_loading_preview_waits_for_full_pixels_past_defer_cap() {
    let (s, store, hash) = payload_fixture(false);
    let empty = PayloadStore::default();
    let mut a = applier();
    a.loading_placeholder = LoadingPlaceholder::Preview;
    a.cover_walk = false;
    cache(&mut a, &[P]);
    a.defer(hash);
    a.loading_previews.insert((hash, None), std::sync::Arc::new(crate::meta::LoadingPreview {
        hash, region: None, width: 1, height: 1, rgba: vec![255; 4],
    }));
    a.loading_preview_revision += 1;
    let mut d = full_delta(&s);
    d.textures_upserted = s.textures.keys().copied().collect();
    let unchanged = TxDelta::default();
    for frame in 0..=super::static_cache::STATIC_DEFER_FRAMES + 2 {
        a.apply(&s, if frame == 0 { &d } else { &unchanged }, &empty);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 0, "frame {frame}");
        assert!(a.static_render.bakes.is_empty(), "preview must stay live");
        consume(&mut a);
    }
    assert_eq!(a.preview_gpu.len(), 1);
    assert!(a.revisit(&s, &store));
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    assert!(a.preview_gpu.is_empty());
}

fn emitter_scene() -> (ResolvedState, PayloadStore) {
    let (mut s, store) = instanced_prefix(false);
    let mut e = super::particles::pse_tests::emitter(9, 0);
    e.process_material = None;
    e.draw_passes = vec![Some(5)];
    s.particles.insert(9, e);
    s.items.get_mut(&C1).unwrap().commands.list.push(Command::Particles {
        particles: 9,
        tex: None,
    });
    (s, store)
}

/// One picture without the emitter would be kept for good, so its first buffer is waited for,
/// and one that comes after the deadline replaces the picture.
#[test]
fn static_picture_waits_for_the_first_particles_and_takes_late_ones() {
    use super::static_cache::STATIC_DEFER_FRAMES;
    for late in [false, true] {
        let (s, mut store) = emitter_scene();
        let mut a = applier();
        cache(&mut a, &[P]);
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 0, "baked too early");
        a.list.consumed();
        let quiet = if late { STATIC_DEFER_FRAMES + 2 } else { 3 };
        for _ in 0..quiet {
            a.apply(&s, &TxDelta::default(), &store);
            a.list.consumed();
        }
        let before = a.static_cache.stats(P).unwrap().bakes;
        assert_eq!(before, u64::from(late), "deadline");
        store.particles.gpu(9, true, 1);
        for _ in 0..3 {
            a.apply(&s, &TxDelta::default(), &store);
            let set = a.surfaces.as_ref().unwrap();
            for (list, _) in set.passes() {
                assert!(list.particle_ranges.values().any(|r| r.emitter == 9));
            }
            a.list.consumed();
        }
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, before + 1);
        // Later steps do not touch the held picture.
        store.particles.gpu(9, true, 1);
        a.apply(&s, &TxDelta::default(), &store);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, before + 1);
    }
}

/// A program that is refused gives no buffer. A complete picture that is on screen must
/// still be replaced after the deadline.
#[test]
fn static_background_refresh_does_not_wait_for_refused_particles() {
    use super::static_cache::STATIC_DEFER_FRAMES;
    let (s, mut store) = emitter_scene();
    store.particles.gpu(9, true, 1);
    let mut a = applier();
    let row = [
        1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 2., 0., 0., 0., 0.,
    ];
    a.set_background_overrides(&[P], &row, &[P]).unwrap();
    a.apply(&s, &full_delta(&s), &store);
    a.list.consumed();
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    store.particles.gpu(9, false, 0);
    assert!(store.particles.get(9).is_none());
    assert!(a.invalidate_static(P));
    a.apply(&s, &TxDelta::default(), &store);
    a.list.consumed();
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
    assert!(a.static_render.bakes.contains_key(&P), "the old picture stays");
    for _ in 0..STATIC_DEFER_FRAMES + 2 {
        a.apply(&s, &TxDelta::default(), &store);
        a.list.consumed();
    }
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 2);
}

/// A simulation's buffer counts only at the emitter's present `amount`: a picture made between a
/// change of it and the next buffer would keep no emitter. One that cannot draw is not waited for.
#[test]
fn static_picture_waits_for_particles_of_the_present_amount() {
    use super::particles::PT_INSTANCE_FLOATS as N;
    let none = TxDelta::default();
    // The amount changes as the picture is made again, or while the old one is still held.
    for held in [false, true] {
        let (mut s, mut store) = emitter_scene();
        store.particles.set(9, &[1.0; 4 * N]);
        let mut a = applier();
        cache(&mut a, &[P]);
        let mut drawn = Vec::new();
        let mut apply = |a: &mut Applier, s: &ResolvedState, d: &TxDelta, store: &PayloadStore| {
            a.apply(s, d, store);
            if let Some((list, _)) = a.surfaces.as_ref().and_then(|set| set.passes().next()) {
                // Less the four instances of the scene's multimesh.
                drawn.push(list.instances.len() - 4);
            }
            consume(a);
        };
        apply(&mut a, &s, &full_delta(&s), &store);
        s.particles.get_mut(&9).unwrap().amount = 6;
        let changed = TxDelta {
            particles_upserted: vec![9],
            ..TxDelta::default()
        };
        if held {
            store.particles.set(9, &[1.0; 6 * N]);
            apply(&mut a, &s, &changed, &store);
        }
        assert!(a.invalidate_static(P));
        apply(&mut a, &s, if held { &none } else { &changed }, &store);
        store.particles.set(9, &[1.0; 6 * N]);
        for _ in 0..3 {
            apply(&mut a, &s, &none, &store);
        }
        assert_eq!(drawn, [4, 6], "held: {held}");
    }

    for no_mesh in [false, true] {
        let (mut s, store) = emitter_scene();
        let e = s.particles.get_mut(&9).unwrap();
        if no_mesh {
            e.draw_passes.clear();
        } else {
            e.amount = 0;
        }
        let mut a = applier();
        cache(&mut a, &[P]);
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1, "no mesh: {no_mesh}");
    }
}

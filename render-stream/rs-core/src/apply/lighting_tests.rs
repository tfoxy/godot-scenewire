use super::maps_tests::{canvas_texture, image, rect_of};
use super::override_tests::{applier, base, full_delta, CANVAS, Q};
use super::*;
use crate::state::*;

const TEX: Id = 91;
const LIGHT: Id = 50;

pub(super) fn scene() -> (ResolvedState, PayloadStore) {
    let mut s = base();
    let q = s.items.remove(&Q).unwrap();
    s.items.clear();
    s.items.insert(Q, q);
    let canvas = s.canvases.get_mut(&CANVAS).unwrap();
    canvas.items = vec![Q];
    canvas.modulate = [0.25; 4];
    let mut store = PayloadStore::default();
    image(&mut s, &mut store, TEX);
    s.lights.insert(
        LIGHT,
        Light {
            id: LIGHT,
            canvas: CANVAS,
            order: 1,
            blend: LightBlend::Mix,
            item_mask: 1,
            z: [-4, 4],
            layers: [-1, 1],
            texture: TEX,
            floats: [
                1., 0., 0., 1., 310., 20., 1., 0., 0., 1., 1., 1., 1., 0., 0.,
            ],
        },
    );
    (s, store)
}

pub(super) fn receiver(version: u8) -> Applier {
    let mut a = applier();
    a.set_canvas2d(Some(&Canvas2dGrant {
        version,
        mipmap_blend: MipmapBlend::Linear,
        anisotropy: 1,
        mipmap_bias: 0.,
    }));
    a
}

#[test]
fn command_bases_split_only_v3_and_still_merge() {
    let (mut s, store) = scene();
    let it = s.items.get_mut(&Q).unwrap();
    it.self_modulate = [0.5; 4];
    let commands = &mut it.commands.list;
    let first = commands[0].clone();
    for transform in [
        [0., 2., -1., 0., 330., -590.],
        [0., 1., -3., 0., 370., -290.],
    ] {
        commands.push(Command::SetTransform { transform });
        commands.push(first.clone());
    }
    for version in 1..=3 {
        let mut a = receiver(version);
        a.apply(&s, &full_delta(&s), &store);
        let list = &a.list;
        assert_eq!(list.merged_draw_count(), 1);
        assert_eq!(list.items.len(), if version == 3 { 2 } else { 1 });
        if version != 3 {
            assert!(
                list.lights.is_empty()
                    && list.item_lighting.is_empty()
                    && list.draw_lighting.is_empty()
            );
            continue;
        }
        assert_eq!(
            list.vertices.iter().map(|v| v.item).collect::<Vec<_>>(),
            [0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1]
        );
        assert_eq!(list.items[0], list.items[1]);
        assert_eq!(list.items[0].modulate, [0.125; 4]);
        assert_eq!(list.lights[0].texture, TEX);
        assert_eq!(list.item_lighting[1].item_transform, [0., 1., -1., 0.]);
        for row in &list.item_lighting {
            assert_eq!(row.lights, [0]);
            assert_eq!(row.modulate, [0.5; 4]);
            assert_eq!(row.canvas_tint, [0.25; 4]);
        }
    }
}

#[test]
fn light_and_both_maps_are_resident_without_a_custom_shader() {
    let (mut s, mut store) = scene();
    image(&mut s, &mut store, 92);
    image(&mut s, &mut store, 93);
    canvas_texture(&mut s, 94, None, Some(92), [0.4; 4]);
    s.textures
        .get_mut(&94)
        .unwrap()
        .canvas
        .as_mut()
        .unwrap()
        .maps
        .as_mut()
        .unwrap()
        .normal = Some(93);
    let it = s.items.get_mut(&Q).unwrap();
    it.commands = rect_of(94, false);
    it.custom_rect = true;
    it.custom_rect_rect = [300., 10., 20., 20.];
    let mut a = receiver(3);
    a.apply(&s, &full_delta(&s), &store);
    let facts = a.list.draw_lighting[0].unwrap();
    assert_eq!(facts.normal_map, 93);
    assert_eq!(facts.specular_map, 92);
    assert_eq!(facts.specular_shininess, [0.4; 4]);
    assert_eq!(a.list.lights.len(), 1);
}

#[test]
fn light_only_has_no_ordinary_draw_and_unshaded_ignores_tint() {
    let (mut s, store) = scene();
    maps_tests::material(&mut s, 40, Hash([71; 32]));
    s.items.get_mut(&Q).unwrap().material = Some(40);
    for mode in [LightMode::LightOnly, LightMode::Unshaded] {
        s.shaders.get_mut(&41).unwrap().builtin = Some(Builtin {
            blend_mode: BlendMode::Mix,
            light_mode: mode,
            particles_animation: false,
        });
        for version in [2, 3] {
            let mut a = receiver(version);
            a.apply(&s, &maps_tests::scene_delta(&s), &store);
            if mode == LightMode::Unshaded {
                assert_eq!(a.list.items[0].modulate, WHITE);
                assert!(a.list.draw_lighting.iter().all(Option::is_none));
            } else if version == 3 {
                assert_ne!(
                    a.list.draws[0].flags & gsw_canvas_draw_list::DRAW_LIGHT_ONLY,
                    0
                );
                assert!(a.list.draw_lighting[0].is_some());
            } else {
                assert!(a.list.draws.is_empty());
            }
        }
    }
}

#[test]
fn clip_and_draw_lights_owner_and_child_independently_before_unshaded_composition() {
    let (mut s, store) = scene();
    let owner = s.items.get_mut(&Q).unwrap();
    owner.canvas_group = Some(CanvasGroup {
        mode: CanvasGroupMode::ClipAndDraw,
        clear_margin: 1.,
        fit_empty: false,
        fit_margin: 0.,
        blur_mipmaps: false,
    });
    owner.children.push(15);
    s.items.insert(
        15,
        override_tests::item(
            15,
            override_tests::in_item(Q),
            vec![],
            Some([300., 10., 20., 20.]),
        ),
    );
    for (owner, child) in [(1, 0), (0, 1), (1, 1)] {
        s.items.get_mut(&Q).unwrap().light_mask = owner;
        s.items.get_mut(&15).unwrap().light_mask = child;
        let mut a = receiver(3);
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(
            a.list
                .draw_lighting
                .iter()
                .map(Option::is_some)
                .collect::<Vec<_>>(),
            [owner != 0, child != 0, false]
        );
    }
}

#[test]
fn retained_command_rows_follow_light_move_tint_and_mask_without_repacking() {
    let (mut s, store) = scene();
    let it = s.items.get_mut(&Q).unwrap();
    let commands = &mut it.commands.list;
    let first = commands[0].clone();
    commands.push(Command::SetTransform {
        transform: [0., 1., -1., 0., 330., -290.],
    });
    commands.push(first);
    let mut a = receiver(3);
    a.apply(&s, &full_delta(&s), &store);
    let verts = a.list.vertices.clone();
    for i in 0..9 {
        s.seq += 1;
        let mut delta = TxDelta {
            seq: s.seq,
            ..Default::default()
        };
        match i {
            0..=2 => {
                s.lights.get_mut(&LIGHT).unwrap().floats[4] = [311., 500., 310.][i];
                delta.lights_upserted.push(LIGHT);
            }
            3 => {}
            4..=7 => {
                let it = s.items.get_mut(&Q).unwrap();
                match i {
                    4 => it.self_modulate = [0.75; 4],
                    5 => it.xform[4] = 120.,
                    6 => it.xform[4] = 0.,
                    _ => it.light_mask = 0,
                }
                delta.items_upserted.push(Q);
            }
            _ => {
                s.lights.remove(&LIGHT);
                delta.lights_removed.push(LIGHT);
            }
        }
        maps_tests::step(&mut a, &s, &delta, &store);
        let mut fresh = receiver(3);
        fresh.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.list.lights, fresh.list.lights, "change {i}");
        assert_eq!(a.list.item_lighting, fresh.list.item_lighting, "change {i}");
        assert_eq!(a.list.draw_lighting, fresh.list.draw_lighting, "change {i}");
        assert_eq!(a.list.items, fresh.list.items, "change {i}");
        assert_eq!(a.list.vertices, verts);
        assert_eq!(a.list.merged_draw_count(), 1);
        if i < 4 {
            assert_eq!(a.stats.relowered, 0);
            assert!(!a.stats.structural && !a.stats.reassembled);
            assert_eq!(a.stats.rows_written, 0);
        }
        if i == 3 {
            assert!(a.list.dirty.is_clean());
            assert!(a.list.texture_ops.is_empty());
        }
    }
}

#[test]
fn first_light_arrival_revisit_and_rest_keep_the_far_item_out_of_selection() {
    let (mut s, mut store) = scene();
    let mut far = s.items[&Q].clone();
    far.id = 16;
    far.xform[4] = 200.;
    s.items.insert(16, far);
    s.canvases.get_mut(&CANVAS).unwrap().items.push(16);
    let light = s.lights.remove(&LIGHT).unwrap();
    let mut a = receiver(3);
    a.apply(&s, &full_delta(&s), &store);
    assert!(a.list.item_lighting.is_empty());
    let hash = s.textures[&TEX].hash.unwrap();
    let pixels = store.textures.remove(&hash).unwrap();
    s.lights.insert(LIGHT, light);
    let d = TxDelta {
        lights_upserted: vec![LIGHT],
        ..TxDelta::default()
    };
    a.defer(hash);
    maps_tests::step(&mut a, &s, &d, &store);
    assert!(a.list.lights.is_empty());
    assert!(a.texture_named(TEX));
    store.textures.insert(hash, pixels);
    let empty = TxDelta::default();
    a.prepare(&s, &empty);
    assert!(a.absorb_deferred(&s, &store));
    a.apply(&s, &empty, &store);
    assert_eq!(a.list.lights.len(), 1);
    assert_eq!(
        a.list.draw_lighting.iter().filter(|l| l.is_some()).count(),
        1
    );
    let initial = a.light_index.choices;
    maps_tests::step(&mut a, &s, &empty, &store);
    assert_eq!(a.light_index.choices, initial);
    assert!(a.list.dirty.is_clean());
    assert!(a.list.texture_ops.is_empty());
    s.lights.get_mut(&LIGHT).unwrap().floats[4] += 1.;
    maps_tests::step(&mut a, &s, &d, &store);
    assert_eq!(a.light_index.choices, initial + 1);
    assert!(!a.list.dirty.lights.is_empty());
    assert!(a.list.dirty.item_lighting.is_empty());
    assert!(a.list.dirty.vertices.is_empty() && !a.list.dirty.draws);
    assert_eq!(a.restore_unavailable(hash), 1);
    maps_tests::step(&mut a, &s, &empty, &store);
    assert!(a.list.lights.is_empty());
}

#[test]
fn retained_override_reselects_without_a_transaction() {
    let (s, store) = scene();
    let mut a = receiver(3);
    a.apply(&s, &full_delta(&s), &store);
    for dx in [100., 0.] {
        let mut values = [0.; overrides::OVERRIDE_FLOATS];
        values[..6].copy_from_slice(&[1., 0., 0., 1., dx, 0.]);
        values[6..11].fill(1.);
        a.set_overrides(&[Q], &values).unwrap();
        a.refresh_overrides(&s, &store);
        assert_eq!(a.list.draw_lighting[0].is_some(), dx == 0.);
    }
}

#[test]
fn changes_to_z_visibility_canvas_and_layer_match_a_fresh_list() {
    let (mut s, store) = scene();
    let mut a = receiver(3);
    a.apply(&s, &full_delta(&s), &store);
    for step in 0..8 {
        s.seq += 1;
        let mut d = TxDelta {
            seq: s.seq,
            ..Default::default()
        };
        if step < 4 {
            let item = s.items.get_mut(&Q).unwrap();
            match step {
                0 => item.z_index = 5,
                1 => item.z_index = -4,
                2 => item.visible = false,
                _ => item.visible = true,
            }
            d.items_upserted.push(Q);
        } else {
            let canvas = s.canvases.get_mut(&CANVAS).unwrap();
            match step {
                4 => canvas.layer = 2,
                5 => canvas.layer = 1,
                6 => canvas.xform[4] = 32.,
                _ => canvas.modulate = [0.75; 4],
            }
            d.canvases_upserted.push(CANVAS);
        }
        maps_tests::step(&mut a, &s, &d, &store);
        let mut fresh = receiver(3);
        fresh.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.list.lights, fresh.list.lights, "step {step}");
        assert_eq!(
            a.list.item_lighting, fresh.list.item_lighting,
            "step {step}"
        );
        assert_eq!(
            a.list.draw_lighting, fresh.list.draw_lighting,
            "step {step}"
        );
    }
}

#[test]
fn cache_releases_for_near_lights_and_stops_rebaking_consecutive_changes() {
    let (mut s, store) = scene();
    let mut a = receiver(3);
    static_cache_tests::cache(&mut a, &[Q]);
    a.apply(&s, &full_delta(&s), &store);
    let baked = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    assert_eq!(baked.draws.len(), baked.draw_lighting.len());
    assert!(baked.draw_lighting[0].is_some());
    assert_eq!(baked.lights[0].position, [310., 20., 1.]);
    assert_eq!(a.static_cache.stats(Q).unwrap().bakes, 1);
    let mut far = s.lights[&LIGHT].clone();
    far.id = 51;
    far.order = 2;
    far.floats[4] = 500.;
    s.lights.insert(51, far);
    let mut d = TxDelta {
        lights_upserted: vec![51],
        ..TxDelta::default()
    };
    maps_tests::step(&mut a, &s, &d, &store);
    assert_eq!(a.static_cache.stats(Q).unwrap().bakes, 1);
    d.lights_upserted = vec![LIGHT];
    for i in 0..12 {
        d.seq += 1;
        s.seq = d.seq;
        s.lights.get_mut(&LIGHT).unwrap().floats[4] = 311. + (i % 2) as f32;
        maps_tests::step(&mut a, &s, &d, &store);
        if i == 0 {
            assert_eq!(a.static_cache.stats(Q).unwrap().bakes, 2);
        }
    }
    let stats = a.static_cache.stats(Q).unwrap();
    assert!(stats.bakes < 12);
    assert_ne!(stats.state, static_cache::StaticState::Baked);
    assert!(a.list.draw_lighting[0].is_some());
}

#[test]
fn a_light_can_be_the_only_reader_of_a_surface_which_has_its_own_lights() {
    let (fixture, mut store) = scene();
    let mut s = surface_tests::scene();
    s.items.get_mut(&10).unwrap().commands = surface_tests::rect([0., 0., 32., 16.]);
    image(&mut s, &mut store, TEX);
    let mut light = fixture.lights[&LIGHT].clone();
    light.texture = 100;
    light.floats[4] = 6.;
    light.floats[5] = 6.;
    s.lights.insert(LIGHT, light.clone());
    light.id = 51;
    light.canvas = 2;
    light.texture = TEX;
    s.lights.insert(51, light);
    let mut a = receiver(3);
    a.apply(&s, &maps_tests::scene_delta(&s), &store);
    assert_eq!(a.list.lights[0].texture, 100);
    let surface = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    assert_eq!(surface.lights.len(), 1);
    assert_eq!(surface.lights[0].texture, TEX);
    assert_eq!(a.light_id(0, 0), Some(LIGHT));
    assert_eq!(a.light_id(surface.target.surface, 0), Some(51));
    assert_eq!(a.light_id(surface.target.surface, 1), None);
    assert!(surface.draw_lighting[0].is_some());
    maps_tests::step(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
    s.lights.get_mut(&51).unwrap().floats[4] += 1.;
    maps_tests::step(
        &mut a,
        &s,
        &TxDelta {
            lights_upserted: vec![51],
            ..TxDelta::default()
        },
        &store,
    );
    assert_eq!(
        a.surfaces
            .as_ref()
            .unwrap()
            .passes()
            .next()
            .unwrap()
            .0
            .lights[0]
            .position[0],
        7.
    );
}

#[test]
fn cache_releases_when_light_pixels_change_under_the_same_id() {
    let (mut s, mut store) = scene();
    let mut a = receiver(3);
    static_cache_tests::cache(&mut a, &[Q]);
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.static_cache.stats(Q).unwrap().bakes, 1);
    image(&mut s, &mut store, 92);
    let next = s.textures[&92].hash;
    s.textures.get_mut(&TEX).unwrap().hash = next;
    let delta = maps_tests::textures_tx(&mut s, &[TEX]);
    maps_tests::step(&mut a, &s, &delta, &store);
    assert_eq!(a.static_cache.stats(Q).unwrap().bakes, 2);
    assert_eq!(a.resident[&TEX].hash, next);
}

#[test]
fn cached_viewport_light_follows_redraw_resize_and_deactivation() {
    let (fixture, store) = scene();
    let mut s = surface_tests::scene();
    s.items.get_mut(&10).unwrap().commands = surface_tests::rect([0., 0., 32., 16.]);
    let mut light = fixture.lights[&LIGHT].clone();
    light.texture = 100;
    light.floats[4] = 6.;
    light.floats[5] = 6.;
    s.lights.insert(LIGHT, light);
    let mut a = receiver(3);
    static_cache_tests::cache(&mut a, &[10]);
    a.apply(&s, &maps_tests::scene_delta(&s), &store);
    assert_eq!(a.static_cache.stats(10).unwrap().bakes, 1);
    maps_tests::step(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
    s.items.get_mut(&20).unwrap().modulate = [0.8; 4];
    maps_tests::step(
        &mut a,
        &s,
        &TxDelta {
            items_upserted: vec![20],
            ..TxDelta::default()
        },
        &store,
    );
    assert_eq!(a.static_cache.stats(10).unwrap().bakes, 2);
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 2);
    s.viewports.get_mut(&5).unwrap().size = [64, 32];
    let resized = TxDelta::default();
    maps_tests::step(&mut a, &s, &resized, &store);
    assert_eq!(a.list.lights[0].texture_matrix[0], 1. / 64.);
    s.viewports.get_mut(&5).unwrap().active = false;
    maps_tests::step(&mut a, &s, &resized, &store);
    assert!(a
        .surfaces
        .as_ref()
        .unwrap()
        .passes()
        .all(|(list, _)| list.target.surface != 5));
}

#[test]
fn lit_programs_settle_on_a_still_frame_and_refusals_keep_the_fallback() {
    let hash = Hash([71; 32]);
    for builtin in [true, false] {
        for mode in [LightMode::Normal, LightMode::LightOnly] {
            for ready in [true, false] {
                let (mut s, store) = scene();
                let mut a = receiver(3);
                maps_tests::material(&mut s, 40, hash);
                s.items.get_mut(&Q).unwrap().material = Some(40);
                let mut info = maps_tests::info(7, false);
                info.light = mode;
                let only = mode == LightMode::LightOnly;
                if builtin {
                    s.shaders.get_mut(&41).unwrap().builtin = Some(Builtin {
                        blend_mode: BlendMode::Mix,
                        light_mode: mode,
                        particles_animation: false,
                    });
                } else {
                    a.set_program(hash, ProgramEntry::Ready(info.clone()));
                }
                let d = maps_tests::scene_delta(&s);
                a.prepare(&s, &d);
                a.apply(&s, &d, &store);
                let program = |a: &Applier| {
                    let draw = &a.list.draws[0];
                    assert_eq!(
                        draw.flags & gsw_canvas_draw_list::DRAW_LIGHT_ONLY != 0,
                        only
                    );
                    if builtin {
                        if only {
                            a.list.builtin_light_only_program
                        } else {
                            a.list.builtin_lit_program
                        }
                    } else {
                        let binding = &a.list.bindings[(draw.program - 1) as usize];
                        assert_eq!(binding.program, 7);
                        binding.lit_program
                    }
                };
                assert_eq!(program(&a), 0);
                a.list.consumed();
                if builtin {
                    assert!(a.wants_builtin(only));
                    a.set_builtin_lit_program(only, if ready { 8 } else { 0 });
                } else {
                    assert_eq!(
                        a.pending_lit_shaders(&s),
                        vec![(41, hash, ShaderSource::Payload)]
                    );
                    info.program = 8;
                    a.set_lit_program(
                        hash,
                        if ready {
                            ProgramEntry::Ready(info)
                        } else {
                            ProgramEntry::Refused {
                                reason: "gsw-shader-transpile",
                                detail: "driver".into(),
                            }
                        },
                    );
                }
                assert!(a.revisit(&s, &store));
                assert_eq!(program(&a), if ready { 8 } else { 0 });
                assert!(a.pending_lit_shaders(&s).is_empty());
                assert!(!a.wants_builtin(only));
                assert!(!a.revisit(&s, &store));

                // Supersession rebuilds the applier but retains the executor.
                let mut rebuilt = receiver(3);
                rebuilt.inherit_lit_programs(&mut a);
                if let Some(entry) = a.program_entry(&hash) {
                    rebuilt.set_program(hash, entry.clone());
                }
                rebuilt.prepare(&s, &d);
                rebuilt.apply(&s, &d, &store);
                assert_eq!(program(&rebuilt), if ready { 8 } else { 0 });
                assert!(rebuilt.pending_lit_shaders(&s).is_empty());
                assert!(!rebuilt.wants_builtin(only));
            }
        }
    }
}

#[test]
fn a_builtin_link_replaces_a_baked_fallback_without_another_transaction() {
    let (s, store) = scene();
    let mut a = receiver(3);
    static_cache_tests::cache(&mut a, &[Q]);
    a.apply(&s, &full_delta(&s), &store);
    assert!(a.wants_builtin(false));
    a.list.consumed();
    a.surfaces.as_mut().unwrap().consumed();
    a.set_builtin_lit_program(false, 17);
    assert!(a.revisit(&s, &store));
    let baked = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    assert_eq!(baked.builtin_lit_program, 17);
    assert!(baked.draw_lighting[0].is_some());
}

#[test]
fn a_surface_can_request_a_variant_the_root_never_draws() {
    let (fixture, mut store) = scene();
    let mut s = surface_tests::scene();
    image(&mut s, &mut store, TEX);
    let mut light = fixture.lights[&LIGHT].clone();
    light.canvas = 2;
    light.floats[4] = 6.;
    light.floats[5] = 6.;
    s.lights.insert(LIGHT, light);
    let mut a = receiver(3);
    a.apply(&s, &maps_tests::scene_delta(&s), &store);
    assert!(a.list.lights.is_empty());
    assert!(a.wants_builtin(false));
    a.list.consumed();
    a.surfaces.as_mut().unwrap().consumed();
    a.set_builtin_lit_program(false, 17);
    assert!(a.revisit(&s, &store));
    let surface = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    assert_eq!(surface.builtin_lit_program, 17);
    assert!(surface.draw_lighting[0].is_some());
}

fn light_delta() -> TxDelta {
    TxDelta {
        lights_upserted: vec![LIGHT],
        ..Default::default()
    }
}

pub(super) fn surface_light_scene(canvas: Id) -> (ResolvedState, PayloadStore) {
    let (mut fixture, mut store) = scene();
    let mut s = surface_tests::scene();
    image(&mut s, &mut store, TEX);
    let mut light = fixture.lights.remove(&LIGHT).unwrap();
    light.canvas = canvas;
    light.floats[4..6].copy_from_slice(&[6., 6.]);
    s.lights.insert(LIGHT, light);
    (s, store)
}

#[test]
fn covered_lighting_tracks_the_full_table() {
    use surface_tests::{item, on, rect};
    for (canvas, deferred) in [(1, false), (1, true), (2, false)] {
        let (mut s, store) = surface_light_scene(canvas);
        let mut light = s.lights.remove(&LIGHT).unwrap();
        s.viewports.get_mut(&5).unwrap().size = [512, 256];
        let c = s.canvases.get_mut(&canvas).unwrap();
        c.items.clear();
        for (i, x) in [0., 160., 320., 320., 400.].into_iter().enumerate() {
            let id = 30 + i as Id;
            let mut it = item(id, on(canvas), rect([x, 0., 100., 100.]));
            if i == 4 {
                it.self_modulate = [0.; 4];
            }
            c.items.push(id);
            s.items.insert(id, it);
        }
        let mut a = receiver(3);
        a.set_deferred_cover(deferred);
        a.apply(&s, &maps_tests::scene_delta(&s), &store);
        a.settle_cover();
        let picture = |a: &Applier| {
            let list = if canvas == 1 {
                &a.list
            } else {
                a.surfaces.as_ref().unwrap().passes().next().unwrap().0
            };
            (list.draws.clone(), list.draw_lighting.clone())
        };
        assert_eq!(picture(&a).0.len(), 3);
        for x in [6., 166., 290., -1.] {
            let d = if x < 0. {
                s.lights.clear();
                TxDelta {
                    lights_removed: vec![LIGHT],
                    ..Default::default()
                }
            } else {
                light.floats[4] = x;
                s.lights.insert(LIGHT, light.clone());
                light_delta()
            };
            maps_tests::step(&mut a, &s, &d, &store);
            a.settle_cover();
            let mut fresh = receiver(3);
            fresh.apply(&s, &maps_tests::scene_delta(&s), &store);
            assert_eq!(
                picture(&a),
                picture(&fresh),
                "canvas {canvas} deferred {deferred} x {x}"
            );
        }
    }
}

#[test]
fn merged_group_lighting_stays_with_its_draw() {
    let (mut s, store) = scene();
    s.lights.get_mut(&LIGHT).unwrap().floats[12] = 256.;
    let template = s.items.remove(&Q).unwrap();
    s.canvases.get_mut(&CANVAS).unwrap().items = vec![30, 32];
    for id in [30, 32] {
        let mut owner = template.clone();
        owner.id = id;
        owner.light_mask = 0;
        owner.xform[4] = (id - 30) as f32 * 40.;
        owner.children.push(id + 1);
        owner.canvas_group = Some(CanvasGroup {
            mode: CanvasGroupMode::ClipAndDraw,
            clear_margin: 1.,
            fit_empty: false,
            fit_margin: 0.,
            blur_mipmaps: false,
        });
        s.items.insert(id, owner);
        let mut child = template.clone();
        child.id = id + 1;
        child.parent = Some(override_tests::in_item(id));
        s.items.insert(id + 1, child);
    }
    let mut merged = receiver(3);
    let mut plain = receiver(3);
    plain.set_group_merge(false);
    for a in [&mut merged, &mut plain] {
        a.apply(&s, &full_delta(&s), &store);
    }
    assert_eq!(plain.list.draws.len(), 6);
    assert_eq!(plain.list.draw_lighting.iter().flatten().count(), 2);
    for (at, old) in [0, 1, 3, 4, 2, 5].into_iter().enumerate() {
        assert_eq!(
            merged.list.draws[at].first_index,
            plain.list.draws[old].first_index
        );
        assert_eq!(merged.list.draw_lighting[at], plain.list.draw_lighting[old]);
    }
}

#[test]
fn frozen_lighting_holds_the_mask_bounds_and_colour() {
    for remove in [true, false] {
        let (mut s, store) = scene();
        let q = s.items.get_mut(&Q).unwrap();
        q.custom_rect = true;
        q.custom_rect_rect = [350., 10., 20., 20.];
        q.self_modulate = [0.5; 4];
        let mut a = receiver(3);
        a.apply(&s, &full_delta(&s), &store);
        let (ids, vals) = override_tests::frozen_table(Q);
        a.set_overrides(&ids, &vals).unwrap();
        a.refresh_overrides(&s, &store);
        let mut d = TxDelta::default();
        if remove {
            s.items.remove(&Q);
            s.canvases.get_mut(&CANVAS).unwrap().items.clear();
            d.items_removed.push(Q);
            d.canvases_upserted.push(CANVAS);
        } else {
            let q = s.items.get_mut(&Q).unwrap();
            q.light_mask = 0;
            q.self_modulate = [1.; 4];
            d.items_upserted.push(Q);
        }
        maps_tests::step(&mut a, &s, &d, &store);
        for x in [360., 310., 360.] {
            s.lights.get_mut(&LIGHT).unwrap().floats[4] = x;
            maps_tests::step(&mut a, &s, &light_delta(), &store);
            assert_eq!(a.list.draw_lighting[0].is_some(), x == 360.);
            if x == 360. {
                assert!(a.list.item_lighting.iter().any(|r| r.modulate == [0.5; 4]));
            }
        }
        a.set_overrides(&[], &[]).unwrap();
        maps_tests::step(&mut a, &s, &TxDelta::default(), &store);
        assert!(a.list.draw_lighting.iter().all(Option::is_none));
    }
}

#[test]
fn moving_an_unrelated_light_leaves_empty_tables_clean() {
    let (mut s, store) = surface_light_scene(1);
    let mut a = receiver(3);
    a.apply(&s, &maps_tests::scene_delta(&s), &store);
    for x in [7., 5000., 5001.] {
        s.lights.get_mut(&LIGHT).unwrap().floats[4] = x;
        maps_tests::step(&mut a, &s, &light_delta(), &store);
        let set = a.surfaces.as_ref().unwrap();
        assert_eq!(set.passes().count(), 0);
        assert!(set.applier(5).unwrap().list.dirty.is_clean());
        assert_eq!(a.list.dirty.is_clean(), x == 5001.);
    }
}

#[test]
fn normal_only_white_canvas_preserves_its_map_in_v3() {
    let (mut s, mut store) = scene();
    image(&mut s, &mut store, 93);
    canvas_texture(&mut s, 94, None, None, [1.; 4]);
    let it = s.items.get_mut(&Q).unwrap();
    it.commands = rect_of(94, false);
    it.custom_rect = true;
    it.custom_rect_rect = [300., 10., 20., 20.];
    let mut plain = receiver(2);
    plain.apply(&s, &full_delta(&s), &store);
    s.textures
        .get_mut(&94)
        .unwrap()
        .canvas
        .as_mut()
        .unwrap()
        .maps
        .as_mut()
        .unwrap()
        .normal = Some(93);
    let mut old = receiver(2);
    old.apply(&s, &full_delta(&s), &store);
    assert_eq!(old.list.draws, plain.list.draws);
    assert_eq!(old.list.vertices, plain.list.vertices);
    assert_eq!(old.list.texture_ops, plain.list.texture_ops);
    assert_eq!(old.paint_digest(), plain.paint_digest());
    let mut a = receiver(3);
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.list.draw_lighting[0].unwrap().normal_map, 93);
}

#[test]
fn white_map_sampler_follows_light_selection_and_canvas_overrides() {
    let (mut s, mut store) = scene();
    image(&mut s, &mut store, 93);
    canvas_texture(&mut s, 94, None, None, [1.; 4]);
    let canvas = s.textures.get_mut(&94).unwrap().canvas.as_mut().unwrap();
    canvas.maps.as_mut().unwrap().normal = Some(93);
    canvas.filter = Filter::Nearest;
    canvas.repeat = Repeat::Mirror;
    let it = s.items.get_mut(&Q).unwrap();
    it.commands = rect_of(94, true);
    it.xform[4..].copy_from_slice(&[304., 16.]);
    it.texture_filter = Filter::Linear;
    let light = s.lights.remove(&LIGHT).unwrap();
    let mut a = receiver(3);
    a.apply(&s, &full_delta(&s), &store);
    let unlit = a.list.draws.clone();
    assert_eq!(unlit[0].sampler, Sampler::LINEAR | Sampler::REPEAT);
    s.lights.insert(LIGHT, light);
    for version in [1, 2] {
        let mut old = receiver(version);
        old.apply(&s, &full_delta(&s), &store);
        assert_eq!(old.list.draws, unlit);
    }
    maps_tests::step(&mut a, &s, &light_delta(), &store);
    assert_eq!(a.list.draw_lighting[0].unwrap().normal_map, 93);
    assert_eq!(a.list.draws[0].sampler, Sampler::MIRROR);
    s.lights.get_mut(&LIGHT).unwrap().floats[4] = 200.;
    maps_tests::step(&mut a, &s, &light_delta(), &store);
    assert_eq!(a.list.draws, unlit);
    s.lights.get_mut(&LIGHT).unwrap().floats[4] = 310.;
    maps_tests::step(&mut a, &s, &light_delta(), &store);
    assert_eq!(a.list.draws[0].sampler, Sampler::MIRROR);
    s.lights.clear();
    let removed = TxDelta {
        lights_removed: vec![LIGHT],
        ..Default::default()
    };
    maps_tests::step(&mut a, &s, &removed, &store);
    assert_eq!(a.list.draws, unlit);
}

#[test]
fn white_map_sampler_requests_the_normal_maps_mip_levels() {
    let (mut s, mut store) = scene();
    image(&mut s, &mut store, 93);
    let normal = s.textures.get_mut(&93).unwrap();
    normal.mipmaps = true;
    let hash = normal.hash.unwrap();
    let mut pixels = payloads::texture_rgba8("RGBA8", 4, 2, &[128; 32]).unwrap();
    pixels.mipmaps = true;
    store
        .textures
        .insert(hash, pixels.with_lower_levels(&[128; 44]));
    canvas_texture(&mut s, 94, None, None, [1.; 4]);
    let canvas = s.textures.get_mut(&94).unwrap().canvas.as_mut().unwrap();
    canvas.maps.as_mut().unwrap().normal = Some(93);
    canvas.filter = Filter::LinearMipmaps;
    let it = s.items.get_mut(&Q).unwrap();
    it.commands = rect_of(94, false);
    it.xform[4..].copy_from_slice(&[304., 16.]);
    let mut a = receiver(3);
    a.apply(&s, &full_delta(&s), &store);
    assert_ne!(a.list.draws[0].sampler & Sampler::MIPMAP, 0);
    assert_ne!(
        a.list.draws[0].flags & gsw_canvas_draw_list::DRAW_LOWER_LEVELS,
        0
    );
    assert!(a.levels.wanted.contains(&93));
}

#[test]
fn first_light_upload_does_not_rewalk_items() {
    for late in [false, true] {
        let (mut s, mut store) = scene();
        let light = s.lights.remove(&LIGHT).unwrap();
        let mut a = receiver(3);
        a.apply(&s, &full_delta(&s), &store);
        s.lights.insert(LIGHT, light);
        let hash = s.textures[&TEX].hash.unwrap();
        if late {
            let pixels = store.textures.remove(&hash).unwrap();
            a.defer(hash);
            maps_tests::step(&mut a, &s, &light_delta(), &store);
            store.textures.insert(hash, pixels);
            let d = TxDelta::default();
            a.prepare(&s, &d);
            assert!(a.absorb_deferred(&s, &store));
            a.apply(&s, &d, &store);
        } else {
            maps_tests::step(&mut a, &s, &light_delta(), &store);
        }
        assert!(!a.stats.structural, "late {late}");
        assert!(!a.stats.reassembled);
        let mut fresh = receiver(3);
        fresh.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.list.draws, fresh.list.draws);
        assert_eq!(a.list.draw_lighting, fresh.list.draw_lighting);
        assert_eq!(a.list.item_lighting, fresh.list.item_lighting);
        assert_eq!(a.list.lights, fresh.list.lights);
    }
}

#[test]
fn once_surface_relights_only_the_held_picture() {
    for (program, custom) in [(17, false), (0, false), (17, true), (0, true)] {
        let (mut s, store) = surface_light_scene(2);
        let vp = s.viewports.get_mut(&5).unwrap();
        vp.update = ViewportUpdate::Once;
        vp.once_seq = 1;
        let mut a = receiver(3);
        let hash = Hash([71; 32]);
        if custom {
            maps_tests::material(&mut s, 40, hash);
            s.items.get_mut(&20).unwrap().material = Some(40);
            a.set_program(hash, ProgramEntry::Ready(maps_tests::info(7, false)));
        }
        a.apply(&s, &maps_tests::scene_delta(&s), &store);
        let held = a
            .surfaces
            .as_ref()
            .unwrap()
            .passes()
            .next()
            .unwrap()
            .0
            .items
            .clone();
        assert_eq!(a.wants_builtin(false), !custom);
        assert_eq!(a.wants_lit_shaders(), custom);
        s.items.get_mut(&20).unwrap().xform[4] = 15.;
        maps_tests::step(
            &mut a,
            &s,
            &TxDelta {
                items_upserted: vec![20],
                ..Default::default()
            },
            &store,
        );
        assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
        if custom {
            let entry = if program == 0 {
                ProgramEntry::Refused {
                    reason: "gsw-shader-transpile",
                    detail: "driver".into(),
                }
            } else {
                ProgramEntry::Ready(maps_tests::info(program, false))
            };
            a.set_lit_program(hash, entry);
        } else {
            a.set_builtin_lit_program(false, program);
        }
        a.revisit(&s, &store);
        let set = a.surfaces.as_ref().unwrap();
        assert_eq!(set.passes().count(), usize::from(program != 0));
        assert_eq!(set.once_state(5), (1, Some([20].as_slice())));
        if program != 0 {
            let (list, clear) = set.passes().next().unwrap();
            assert!(clear);
            assert_eq!(list.items, held);
            if custom {
                assert_eq!(
                    list.bindings[(list.draws[0].program - 1) as usize].lit_program,
                    program
                );
            } else {
                assert_eq!(list.builtin_lit_program, program);
            }
            assert!(list.draw_lighting[0].is_some());
        }
        maps_tests::step(&mut a, &s, &TxDelta::default(), &store);
        assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
        s.viewports.get_mut(&5).unwrap().once_seq += 1;
        maps_tests::step(&mut a, &s, &TxDelta::default(), &store);
        assert_eq!(a.surfaces.as_ref().unwrap().once_state(5), (2, None));
        assert_ne!(
            a.surfaces
                .as_ref()
                .unwrap()
                .passes()
                .next()
                .unwrap()
                .0
                .items,
            held
        );
    }
}

#[test]
fn swap_equal_viewports_rebinds_and_rebakes_the_light() {
    use surface_tests::{rect, surface, texture};
    let (mut s, store) = surface_light_scene(1);
    s.items.get_mut(&10).unwrap().commands = rect([0., 0., 32., 16.]);
    s.lights.get_mut(&LIGHT).unwrap().texture = 100;
    s.viewports.insert(6, surface(6, 0, &[2], [32, 16]));
    s.textures
        .insert(101, texture(101, TextureKind::Viewport, Some(6), None));
    let mut a = receiver(3);
    static_cache_tests::cache(&mut a, &[10]);
    a.apply(&s, &maps_tests::scene_delta(&s), &store);
    assert_eq!(a.static_cache.stats(10).unwrap().bakes, 1);
    maps_tests::step(&mut a, &s, &TxDelta::default(), &store);
    for (id, vp) in [(100, 6), (101, 5)] {
        let t = s.textures.get_mut(&id).unwrap();
        t.viewport = Some(vp);
        t.version += 1;
    }
    maps_tests::step(
        &mut a,
        &s,
        &TxDelta {
            textures_upserted: vec![100, 101],
            ..Default::default()
        },
        &store,
    );
    assert_eq!(a.surface_aliases[&100], 6);
    assert!(a
        .surfaces
        .as_ref()
        .unwrap()
        .passes()
        .any(|(l, _)| l.target.surface == 6));
    assert_eq!(a.static_cache.stats(10).unwrap().bakes, 2);
}

#[test]
fn cross_canvas_position_and_uv_use_different_transforms() {
    let (mut s, store) = scene();
    s.canvases.get_mut(&CANVAS).unwrap().xform = [0.5, 0., 0., 2., 5., 10.];
    let mut other = surface_tests::canvas(2, true, vec![]);
    other.xform = [2., 0., 0., 0.5, 20., 30.];
    s.canvases.insert(2, other);
    let light = s.lights.get_mut(&LIGHT).unwrap();
    light.canvas = 2;
    light.floats[4..6].copy_from_slice(&[70., 40.]);
    light.floats[11] = 8.;
    let mut a = receiver(3);
    a.apply(&s, &full_delta(&s), &store);
    assert!(a.list.draw_lighting[0].is_some());
    let index = a
        .list
        .item_lighting
        .iter()
        .find_map(|row| row.lights.first())
        .unwrap();
    let light = &a.list.lights[*index as usize];
    assert_eq!(light.position, [40., 90., 10.]);
    assert_eq!(light.texture_matrix, [0.125, 0., 0., 1., -19.5, -49.5]);
}

#[test]
fn a_light_texture_used_by_an_item_still_rewalks_on_arrival() {
    let (mut s, mut store) = scene();
    s.items.get_mut(&Q).unwrap().commands = rect_of(TEX, false);
    let hash = s.textures[&TEX].hash.unwrap();
    let pixels = store.textures.remove(&hash).unwrap();
    let mut a = receiver(3);
    a.defer(hash);
    a.apply(&s, &full_delta(&s), &store);
    store.textures.insert(hash, pixels);
    let d = TxDelta::default();
    a.prepare(&s, &d);
    assert!(a.absorb_deferred(&s, &store));
    a.apply(&s, &d, &store);
    assert!(a.stats.structural);
}

#[test]
fn once_surface_never_replays_over_accumulated_content() {
    let (mut s, store) = surface_light_scene(2);
    let vp = s.viewports.get_mut(&5).unwrap();
    vp.update = ViewportUpdate::Once;
    vp.once_seq = 1;
    vp.clear = ViewportClear::Never;
    let mut a = receiver(3);
    a.apply(&s, &maps_tests::scene_delta(&s), &store);
    assert!(a.wants_builtin(false));
    a.list.consumed();
    a.surfaces.as_mut().unwrap().consumed();
    a.set_builtin_lit_program(false, 17);
    a.revisit(&s, &store);
    assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
}

fn asymmetric_light(s: &mut ResolvedState, store: &mut PayloadStore) {
    // A quarter turn and an offset along local X. The 4x2 image has a single red corner.
    let light = s.lights.get_mut(&LIGHT).unwrap();
    light.floats[..4].copy_from_slice(&[0., 1., -1., 0.]);
    light.floats[13] = 1.;
    let mut pixels = [255; 32];
    pixels[1..3].fill(0);
    store
        .textures
        .get_mut(&s.textures[&TEX].hash.unwrap())
        .unwrap()
        .rgba = pixels.to_vec().into();
}

fn selected_light(list: &DrawList) -> gsw_canvas_draw_list::PointLight {
    assert!(list.draw_lighting[0].is_some());
    let vertex = list.indices[list.draws[0].first_index as usize];
    let row = list.vertices[vertex as usize].item;
    let selected = &list.item_lighting[row as usize].lights;
    assert_eq!(selected.len(), 1);
    list.lights[selected[0] as usize]
}

#[test]
fn transformed_surface_light_uses_both_viewport_and_canvas() {
    let (mut s, mut store) = surface_light_scene(2);
    asymmetric_light(&mut s, &mut store);
    let vp = s.viewports.get_mut(&5).unwrap();
    vp.global_xform = [1., 0., 0., 1., 4., 1.];
    vp.canvas_xforms[0] = [2., 0., 0., 1., 1., 2.];
    let mut a = receiver(3);
    a.apply(&s, &maps_tests::scene_delta(&s), &store);
    let surface = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    let light = selected_light(surface);
    // (6,6) maps to (17,9). The texture spans (19 - 4v, 8 + 4u).
    assert_eq!(light.position, [17., 9., 1.5]);
    assert_eq!(light.texture_matrix, [0., -0.25, 0.25, 0., -2., 4.75]);
}

#[test]
fn transformed_cache_light_stays_in_the_bake_target() {
    let (mut s, mut store) = scene();
    asymmetric_light(&mut s, &mut store);
    s.canvases.get_mut(&CANVAS).unwrap().xform = [1., 0., 0., 2., 5., 3.];
    s.items.get_mut(&Q).unwrap().xform[4..].copy_from_slice(&[-30., 4.]);
    s.lights.get_mut(&LIGHT).unwrap().floats[4..6].copy_from_slice(&[280., 24.]);
    let mut a = receiver(3);
    static_cache_tests::cache(&mut a, &[Q]);
    a.apply(&s, &full_delta(&s), &store);
    let bake = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    let light = selected_light(bake);
    // The item moved the selection bounds. The full-size bake retains the canvas origin.
    // Its light spans (286 - 2v, 49 + 8u).
    assert_eq!(light.position, [285., 51., 1.5]);
    assert_eq!(light.texture_matrix, [0., -0.5, 0.125, 0., -6.125, 143.]);
}

#[test]
fn transparent_group_light_tests_the_grown_owner_for_custom_composition() {
    for custom in [false, true] {
        let (mut s, mut store) = scene();
        let owner = s.items.get_mut(&Q).unwrap();
        owner.canvas_group = Some(CanvasGroup {
            mode: CanvasGroupMode::Transparent,
            clear_margin: 4.,
            fit_empty: false,
            fit_margin: 0.,
            blur_mipmaps: false,
        });
        owner.children.push(15);
        s.items.insert(
            15,
            override_tests::item(
                15,
                override_tests::in_item(Q),
                vec![],
                Some([350., 10., 20., 20.]),
            ),
        );
        let mut a = receiver(3);
        if custom {
            let hash = Hash([71; 32]);
            maps_tests::material(&mut s, 40, hash);
            store.shaders.insert(
                hash,
                "shader_type canvas_item; void light() { LIGHT = LIGHT_COLOR; }".into(),
            );
            s.items.get_mut(&Q).unwrap().material = Some(40);
            a.set_program(hash, ProgramEntry::Ready(maps_tests::info(7, false)));
            a.set_lit_program(hash, ProgramEntry::Ready(maps_tests::info(17, false)));
        }
        // Owner ends at 320, child at 370, grown group at 374. The light is four pixels wide.
        for (x, child, group) in [
            (360., true, true),
            (374., false, true),
            (376., false, false),
        ] {
            s.lights.get_mut(&LIGHT).unwrap().floats[4] = x;
            maps_tests::step(&mut a, &s, &maps_tests::scene_delta(&s), &store);
            let facts = &a.list.draw_lighting;
            assert_eq!(facts.len(), 2);
            assert_eq!(facts[0].is_some(), child);
            assert_eq!(facts[1].is_some(), custom && group);
            if custom && group {
                let slot = a.list.draws[1].program;
                assert_eq!(a.list.bindings[(slot - 1) as usize].lit_program, 17);
            }
        }
    }
}

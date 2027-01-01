//! An honoured once viewport can still be missing part of its picture.
use super::maps_tests::{info, material, scene_delta, step};
use super::override_tests::{applier, mesh_scene, tex_scene, C1};
use super::surface_tests::{canvas, item, on, rect, scene, surface, tex_rect, texture};
use super::*;
use crate::state::*;

const PROGRAM: Hash = Hash([71; 32]);

fn once(depth: Id) -> ResolvedState {
    let mut s = scene();
    for i in 1..depth {
        s.items.get_mut(&(20 + i - 1)).unwrap().commands = tex_rect(100 + i, [0., 0., 32., 16.]);
        s.textures.insert(
            100 + i,
            texture(100 + i, TextureKind::Viewport, Some(5 + i), None),
        );
        s.viewports
            .insert(5 + i, surface(5 + i, 4 + i, &[2 + i], [32, 16]));
        s.canvases.insert(2 + i, canvas(2 + i, false, vec![20 + i]));
        s.items
            .insert(20 + i, item(20 + i, on(2 + i), rect([2., 2., 8., 8.])));
    }
    for id in 5..5 + depth {
        let v = s.viewports.get_mut(&id).unwrap();
        v.update = ViewportUpdate::Once;
        v.once_seq = 1;
    }
    s
}

fn drawn(a: &Applier) -> Vec<(u32, usize)> {
    a.surfaces
        .as_ref()
        .unwrap()
        .passes()
        .map(|(list, _)| (list.target.surface, list.draws.len()))
        .collect()
}

fn consume(a: &mut Applier) {
    a.list.consumed();
    a.surfaces.as_mut().unwrap().consumed();
}

fn late_payload(mesh: bool) {
    let (s, mut store, hash) = if mesh {
        let mut s = once(1);
        let (source, store, hash) = mesh_scene();
        s.items.get_mut(&20).unwrap().commands = source.items[&C1].commands.clone();
        s.meshes = source.meshes;
        (s, store, hash)
    } else {
        textured()
    };
    let mut a = applier();
    a.defer(hash);
    // Another texture in flight should have no effect on this pass.
    let other = Hash([88; 32]);
    let (_, mut extra, h) = tex_scene();
    let mut partial = PayloadStore::default();
    a.defer(other);
    a.apply(&s, &scene_delta(&s), &partial);
    assert_eq!(drawn(&a), [(5, 0)]);
    consume(&mut a);
    partial
        .textures
        .insert(other, extra.textures.remove(&h).unwrap());
    assert!(a.revisit(&s, &partial));
    let unrelated = drawn(&a);
    consume(&mut a);
    store.textures.extend(partial.textures);
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(5, 1)]);
    assert!(
        unrelated.is_empty(),
        "unrelated arrival rendered {unrelated:?}"
    );
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
}

#[test]
fn once_late_texture() {
    late_payload(false);
}

#[test]
fn once_late_mesh() {
    late_payload(true);
}

fn late_program(depth: Id, expected: &[(u32, usize)]) {
    let mut s = once(depth);
    material(&mut s, 40, PROGRAM);
    s.items.get_mut(&(19 + depth)).unwrap().material = Some(40);
    let mut a = applier();
    let store = PayloadStore::default();
    a.mark_linking(PROGRAM);
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a)[0], (expected[0].0, 0));
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
    a.set_program(PROGRAM, ProgramEntry::Ready(info(7, false)));
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), expected);
    let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    assert_ne!(list.draws[0].program, 0);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
}

#[test]
fn once_late_shader_program() {
    late_program(1, &[(5, 1)]);
}

#[test]
fn once_late_chain_redraws_children_first() {
    late_program(3, &[(7, 1), (6, 1), (5, 1)]);
}

#[test]
fn complete_once_draws_once_in_a_hundred_applies_with_other_arrivals() {
    let s = once(1);
    let mut a = applier();
    let mut store = PayloadStore::default();
    a.apply(&s, &scene_delta(&s), &store);
    let mut renders = drawn(&a).len();
    for n in 1..100 {
        consume(&mut a);
        let h = Hash([n; 32]);
        a.defer(h);
        store.shaders.insert(h, String::new());
        assert!(a.revisit(&s, &store));
        renders += drawn(&a).len();
    }
    assert_eq!(renders, 1);
}

fn textured() -> (ResolvedState, PayloadStore, Hash) {
    let mut s = once(1);
    let (source, store, hash) = tex_scene();
    s.textures.insert(5, source.textures[&5].clone());
    s.items.get_mut(&20).unwrap().commands = source.items[&C1].commands.clone();
    (s, store, hash)
}

#[test]
fn once_draws_once_per_missing_input_and_uses_current_rows() {
    let (mut s, full, image) = textured();
    let (mesh, mut store, hash) = mesh_scene();
    s.meshes = mesh.meshes;
    s.items
        .get_mut(&20)
        .unwrap()
        .commands
        .list
        .extend(mesh.items[&C1].commands.list.clone());
    let geometry = store.meshes.remove(&hash).unwrap();
    let mut a = applier();
    a.defer(hash);
    a.defer(image);
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a), [(5, 0)]);
    for _ in 0..5 {
        step(&mut a, &s, &TxDelta::default(), &store);
        assert!(drawn(&a).is_empty());
    }
    // A different body arriving between the two draws cannot make this one due.
    let other = Hash([89; 32]);
    a.defer(other);
    store.shaders.insert(other, String::new());
    assert!(a.revisit(&s, &store));
    assert!(drawn(&a).is_empty());
    store.meshes.insert(hash, geometry);
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(5, 1)]);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
    // Move the retained inputs to a new canvas without another once request.
    s.canvases.insert(3, canvas(3, false, vec![30]));
    s.items
        .insert(30, item(30, on(3), tex_rect(5, [0., 0., 8., 8.])));
    s.viewports.get_mut(&5).unwrap().canvases[0].canvas = 3;
    let d = TxDelta {
        canvases_upserted: vec![3],
        items_upserted: vec![30],
        items_commands: vec![30],
        ..Default::default()
    };
    step(&mut a, &s, &d, &store);
    assert_eq!(drawn(&a), [(5, 0)]);
    store.textures = full.textures;
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(5, 1)]);
    let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    assert_eq!(list.draws[0].texture, 5);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
}

#[test]
fn once_accumulation_is_never_replayed_on_arrival() {
    for mode in [ViewportClear::Never, ViewportClear::NextFrame] {
        let (mut s, store, hash) = textured();
        let vp = s.viewports.get_mut(&5).unwrap();
        vp.clear = mode;
        vp.clear_seq = 1;
        let mut a = applier();
        a.defer(hash);
        a.apply(&s, &scene_delta(&s), &PayloadStore::default());
        assert_eq!(drawn(&a), [(5, 0)]);
        consume(&mut a);
        assert!(a.revisit(&s, &store));
        assert!(drawn(&a).is_empty());
    }
}

#[test]
fn once_refused_program_stops_waiting() {
    let mut s = once(1);
    material(&mut s, 40, PROGRAM);
    s.items.get_mut(&20).unwrap().material = Some(40);
    let store = PayloadStore::default();
    let mut a = applier();
    a.defer(PROGRAM);
    a.apply(&s, &scene_delta(&s), &store);
    consume(&mut a);
    let mut store = store;
    store.shaders.insert(PROGRAM, String::new());
    a.set_program(
        PROGRAM,
        ProgramEntry::Refused {
            reason: "gsw-shader-transpile",
            detail: "driver".into(),
        },
    );
    assert!(a.revisit(&s, &store));
    assert!(drawn(&a).is_empty());
    a.set_program(PROGRAM, ProgramEntry::Ready(info(7, false)));
    assert!(a.revisit(&s, &store));
    assert!(drawn(&a).is_empty());
}

#[test]
fn once_context_restore_keeps_waiting_for_the_link_after_shader_code_arrives() {
    let mut s = once(1);
    material(&mut s, 40, PROGRAM);
    s.items.get_mut(&20).unwrap().material = Some(40);
    let mut store = PayloadStore::default();
    let mut a = applier();
    a.defer(PROGRAM);
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a), [(5, 0)]);
    consume(&mut a);
    store.shaders.insert(PROGRAM, String::new());
    a.mark_linking(PROGRAM);
    assert!(a.revisit(&s, &store));
    assert!(drawn(&a).is_empty());
    a.context_restored(&store);
    assert_eq!(drawn(&a), [(5, 0)]);
    consume(&mut a);
    a.set_program(PROGRAM, ProgramEntry::Ready(info(7, false)));
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(5, 1)]);
}

#[test]
fn once_late_image_does_not_replace_a_freed_or_unsupported_input() {
    for status in [EntryStatus::Freed, EntryStatus::Unsupported] {
        let (mut s, full, hash) = textured();
        let mut a = applier();
        a.defer(hash);
        a.apply(&s, &scene_delta(&s), &PayloadStore::default());
        s.textures.get_mut(&5).unwrap().status = status;
        step(
            &mut a,
            &s,
            &TxDelta {
                textures_upserted: vec![5],
                ..Default::default()
            },
            &PayloadStore::default(),
        );
        assert!(drawn(&a).is_empty());
        assert!(a.revisit(&s, &full));
        assert!(drawn(&a).is_empty());
    }
}

#[test]
fn once_parent_samples_the_child_relight() {
    let (mut source, store) = lighting_tests::surface_light_scene(3);
    let mut s = once(2);
    s.lights = source.lights;
    s.textures.insert(91, source.textures.remove(&91).unwrap());
    let mut a = lighting_tests::receiver(3);
    a.apply(&s, &scene_delta(&s), &store);
    assert!(a.wants_builtin(false));
    assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
    consume(&mut a);
    a.set_builtin_lit_program(false, 17);
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
}

#[test]
fn once_replaces_a_white_diffuse_when_its_image_arrives() {
    let (mut s, mut store, hash) = textured();
    maps_tests::canvas_texture(&mut s, 6, Some(5), None, [1.; 4]);
    s.items.get_mut(&20).unwrap().commands = tex_rect(6, [0., 0., 8., 8.]);
    let mut a = applier();
    a.defer(hash);
    a.apply(&s, &scene_delta(&s), &PayloadStore::default());
    assert_eq!(drawn(&a), [(5, 1)]);
    consume(&mut a);
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(5, 1)]);
    let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    assert_eq!(list.draws[0].texture, 5);
    consume(&mut a);
    let other = Hash([90; 32]);
    a.defer(other);
    store.shaders.insert(other, String::new());
    assert!(a.revisit(&s, &store));
    assert!(drawn(&a).is_empty());
}

#[test]
fn only_a_light_reaching_a_draw_can_repair_a_once_surface() {
    for selected in [false, true] {
        let (mut s, mut store) = lighting_tests::surface_light_scene(2);
        let vp = s.viewports.get_mut(&5).unwrap();
        vp.update = ViewportUpdate::Once;
        vp.once_seq = 1;
        if !selected {
            s.lights.get_mut(&50).unwrap().item_mask = 0;
        }
        let mut a = lighting_tests::receiver(3);
        a.set_builtin_lit_program(false, 17);
        let hash = s.textures[&91].hash.unwrap();
        let pixels = store.textures.remove(&hash).unwrap();
        a.defer(hash);
        a.apply(&s, &scene_delta(&s), &store);
        consume(&mut a);
        store.textures.insert(hash, pixels);
        assert!(a.revisit(&s, &store));
        assert_eq!(drawn(&a).len(), usize::from(selected));
        if selected {
            let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
            assert!(list.draw_lighting[0].is_some());
        }
    }
}

fn mesh_arrival(clip: bool, visible: bool, texture_late: bool) {
    let mut s = once(1);
    let (source, mut store, mesh) = mesh_scene();
    s.meshes = source.meshes;
    s.meshes.get_mut(&5).unwrap().custom_aabb = [0., 0., 0., 8., 8., 1.];
    let it = s.items.get_mut(&20).unwrap();
    it.clip = clip;
    it.visible = visible;
    it.xform[4..].copy_from_slice(&[-4., 2.]);
    it.commands = source.items[&C1].commands.clone();
    let mut initial = PayloadStore::default();
    let mut a = applier();
    if texture_late {
        let (source, full, image) = tex_scene();
        s.textures.insert(5, source.textures[&5].clone());
        let Command::Mesh { tex, .. } = &mut it.commands.list[0] else {
            unreachable!()
        };
        *tex = Some(5);
        initial.meshes = store.meshes;
        store = full;
        a.defer(image);
    } else {
        a.defer(mesh);
    }
    a.apply(&s, &scene_delta(&s), &initial);
    assert_eq!(drawn(&a), [(5, 0)]);
    consume(&mut a);
    store.meshes.extend(initial.meshes);
    assert!(a.revisit(&s, &store));
    if visible {
        assert_eq!(drawn(&a), [(5, 1)]);
    } else {
        assert!(drawn(&a).is_empty());
    }
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
}

#[test]
fn reachable_clipped_mesh() {
    mesh_arrival(true, false, false);
    mesh_arrival(true, true, false);
}

#[test]
fn reachable_present_mesh_with_late_texture() {
    mesh_arrival(false, true, true);
    mesh_arrival(true, true, true);
}

#[test]
fn reachable_fit_empty_program() {
    let mut s = once(1);
    material(&mut s, 40, PROGRAM);
    let owner = s.items.get_mut(&20).unwrap();
    owner.commands = Commands::default();
    owner.material = Some(40);
    owner.children = vec![21];
    owner.canvas_group = Some(CanvasGroup {
        mode: CanvasGroupMode::Transparent,
        clear_margin: 5.,
        fit_empty: true,
        fit_margin: 0.,
        blur_mipmaps: false,
    });
    s.items.insert(
        21,
        item(
            21,
            Parent {
                kind: ParentKind::Item,
                id: 20,
            },
            rect([2., 2., 8., 8.]),
        ),
    );
    let mut a = applier();
    a.mark_linking(PROGRAM);
    let store = PayloadStore::default();
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a), [(5, 1)]);
    consume(&mut a);
    a.set_program(PROGRAM, ProgramEntry::Ready(info(7, false)));
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(5, 2)]);
    assert_ne!(
        a.surfaces
            .as_ref()
            .unwrap()
            .passes()
            .next()
            .unwrap()
            .0
            .draws[1]
            .program,
        0
    );
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
}

fn lit_leaf(depth: Id, custom: bool) -> (ResolvedState, PayloadStore, Applier) {
    let mut s = once(depth);
    let (mut lights, store) = lighting_tests::surface_light_scene(1 + depth);
    s.lights = lights.lights;
    s.textures.insert(91, lights.textures.remove(&91).unwrap());
    let mut a = lighting_tests::receiver(3);
    if custom {
        material(&mut s, 40, PROGRAM);
        s.items.get_mut(&(19 + depth)).unwrap().material = Some(40);
        a.set_program(PROGRAM, ProgramEntry::Ready(info(7, false)));
    }
    (s, store, a)
}

#[test]
fn reachable_light_program_through_updating_children() {
    for depth in [2, 3] {
        for update in [
            ViewportUpdate::Always,
            ViewportUpdate::WhenVisible,
            ViewportUpdate::WhenParentVisible,
        ] {
            for custom in [false, true] {
                let (mut s, store, mut a) = lit_leaf(depth, custom);
                for id in 6..5 + depth {
                    let vp = s.viewports.get_mut(&id).unwrap();
                    vp.update = update;
                    vp.once_seq = 0;
                }
                a.apply(&s, &scene_delta(&s), &store);
                let expected: Vec<_> = (5..5 + depth).rev().map(|id| (id, 1)).collect();
                assert_eq!(drawn(&a), expected);
                consume(&mut a);
                if custom {
                    a.set_lit_program(PROGRAM, ProgramEntry::Ready(info(17, false)));
                } else {
                    a.set_builtin_lit_program(false, 17);
                }
                assert!(a.revisit(&s, &store));
                assert_eq!(drawn(&a), expected, "{depth} {update:?} {custom}");
                let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
                assert_eq!(
                    if custom {
                        list.bindings[0].lit_program
                    } else {
                        list.builtin_lit_program
                    },
                    17
                );
                step(&mut a, &s, &TxDelta::default(), &store);
                assert!(drawn(&a).is_empty());
            }
        }
    }
}

fn late_global(program_first: bool) {
    for depth in [1, 2] {
        for wire in [30, 31, 32] {
            let (mut s, mut store, mut a) = lit_leaf(depth, true);
            maps_tests::image(&mut s, &mut store, 30);
            maps_tests::canvas_texture(&mut s, 31, Some(30), None, [1.; 4]);
            s.textures
                .insert(32, texture(32, TextureKind::Proxy, None, Some(30)));
            s.globals = vec![Param {
                name: "g_map".into(),
                ty: VariantType::Rid,
                value: ParamValue::Tex(wire),
            }];
            s.shaders
                .get_mut(&41)
                .unwrap()
                .uses
                .push(ShaderUse::GlobalUniform);
            let hash = s.textures[&30].hash.unwrap();
            let pixels = store.textures.remove(&hash).unwrap();
            a.defer(hash);
            a.apply(&s, &scene_delta(&s), &store);
            let expected: Vec<_> = (5..5 + depth).rev().map(|id| (id, 1)).collect();
            assert_eq!(drawn(&a), expected);
            let link = |a: &mut Applier| {
                let mut lit = info(17, false);
                lit.samplers.push(programs::SamplerDecl {
                    name: "g_map".into(),
                    glsl_name: None,
                    linear: None,
                    repeat: None,
                    mipmaps: false,
                    anisotropic: false,
                    default: 0,
                    global: true,
                });
                a.set_lit_program(PROGRAM, ProgramEntry::Ready(lit));
            };
            consume(&mut a);
            if program_first {
                link(&mut a);
            } else {
                store.textures.insert(hash, pixels.clone());
            }
            assert!(a.revisit(&s, &store));
            consume(&mut a);
            if program_first {
                store.textures.insert(hash, pixels);
            } else {
                link(&mut a);
            }
            assert!(a.revisit(&s, &store));
            assert_eq!(drawn(&a), expected, "{wire} depth {depth}");
            let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
            let binding = &list.bindings[(list.draws[0].program - 1) as usize];
            assert_eq!(binding.lit_program, 17);
            assert_eq!(binding.samplers[0].texture, 30, "{wire} depth {depth}");
            step(&mut a, &s, &TxDelta::default(), &store);
            assert!(drawn(&a).is_empty());
        }
    }
}

#[test]
fn reachable_global_program_first() {
    late_global(true);
}

#[test]
fn reachable_global_image_first() {
    late_global(false);
}

#[test]
fn reach_uses_visibility_and_mask_even_when_bounds_are_known() {
    for (visible, layer, expected) in [(false, 1, 0), (true, 2, 0), (true, 1, 1)] {
        let (mut s, store, image) = textured();
        s.viewports.get_mut(&5).unwrap().canvas_cull_mask = 1;
        let parent = s.items.get_mut(&20).unwrap();
        parent.commands = Commands::default();
        parent.visible = visible;
        parent.visibility_layer = layer;
        parent.children = vec![21];
        let outside = [100., 0., 8., 8.];
        let mut child = item(
            21,
            Parent {
                kind: ParentKind::Item,
                id: 20,
            },
            tex_rect(5, outside),
        );
        child.custom_rect = true;
        child.custom_rect_rect = outside;
        s.items.insert(21, child);
        let mut a = applier();
        a.defer(image);
        a.apply(&s, &scene_delta(&s), &PayloadStore::default());
        consume(&mut a);
        assert!(a.revisit(&s, &store));
        assert_eq!(drawn(&a).len(), expected);
    }
}

const ASTC: Hash = Hash([42; 32]);

fn astc_receiver(upgrade: bool) -> Applier {
    let mut a = applier();
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,astc,decoded", "etc2,astc").unwrap();
    a.delivery.upgrade = upgrade;
    a
}

fn announce_astc(s: &mut ResolvedState) -> TxDelta {
    let t = s.textures.get_mut(&5).unwrap();
    t.pending = PendingVariants::NONE;
    t.variants.push(TextureVariant {
        encoding: VariantEncoding::Astc,
        opacity: None,
        hash: ASTC,
        payload_bytes: 100,
        format: Some("ASTC_4x4".into()),
        params: Some("astcenc-5.3.0/4x4/ldr-linear/fastest".into()),
    });
    maps_tests::textures_tx(s, &[5])
}

#[test]
fn once_waits_for_an_unannounced_variant() {
    for unrelated in [true, false] {
        let (mut s, _, _) = textured();
        s.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
        let mut a = astc_receiver(false);
        if unrelated {
            a.defer(Hash([88; 32]));
        }
        let mut store = PayloadStore::default();
        a.apply(&s, &scene_delta(&s), &store);
        assert_eq!(drawn(&a), [(5, 0)]);
        assert_eq!(a.deferred_len(), usize::from(unrelated));
        let d = announce_astc(&mut s);
        a.defer(ASTC);
        step(&mut a, &s, &d, &store);
        assert!(drawn(&a).is_empty());
        store.insert(
            ASTC,
            payloads::Decoded::Texture(
                payloads::texture_transcoded("ASTC_4x4", 8, 8, false, &[0; 64]).unwrap(),
            ),
        );
        assert!(a.revisit(&s, &store));
        assert_eq!(a.resident[&5].hash, Some(ASTC));
        assert_eq!(drawn(&a), [(5, 1)], "unrelated={unrelated}");
        step(&mut a, &s, &TxDelta::default(), &store);
        assert!(drawn(&a).is_empty());
    }
}

fn resident_while_hidden(upgrade: bool) {
    let (mut s, store, image) = textured();
    let mut a = astc_receiver(upgrade);
    a.defer(image);
    let empty = PayloadStore::default();
    a.apply(&s, &scene_delta(&s), &empty);
    assert_eq!(drawn(&a), [(5, 0)]);
    let visibility = TxDelta {
        items_upserted: vec![10],
        ..Default::default()
    };
    s.items.get_mut(&10).unwrap().visible = false;
    step(&mut a, &s, &visibility, &empty);
    assert!(a.revisit(&s, &store));
    assert!(drawn(&a).is_empty());
    let d = announce_astc(&mut s);
    if upgrade {
        a.defer(ASTC);
    }
    step(&mut a, &s, &d, &store);
    assert_eq!(a.resident[&5].hash, Some(image));
    s.items.get_mut(&10).unwrap().visible = true;
    step(&mut a, &s, &visibility, &store);
    assert_eq!(drawn(&a), [(5, 1)], "upgrade={upgrade}");
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
}

#[test]
fn once_uses_a_kept_version_after_a_variant_is_announced_while_hidden() {
    resident_while_hidden(false);
}

#[test]
fn once_uses_the_resident_version_during_an_upgrade_while_hidden() {
    resident_while_hidden(true);
}

#[test]
fn once_replaces_the_flipbook_fallback_only_for_the_selected_frame() {
    let (mut s, mut store, image) = textured();
    s.viewports.get_mut(&5).unwrap().once_seq = 0;
    let mut a = applier();
    let frame = |texture| crate::flipbooks::Frame {
        texture,
        source: [0., 0., 4., 2.],
        destination: [0., 0., 16., 8.],
    };
    let book = std::sync::Arc::new(crate::flipbooks::Begin {
        id: 1,
        item: 20,
        command: 0,
        begin_us: 1000,
        fps: 10.,
        looping: false,
        frames: vec![frame(7), frame(6)],
    });
    let hash = |id: Id| Hash([80 + id as u8; 32]);
    for id in [7, 6] {
        let mut t = s.textures[&5].clone();
        t.id = id;
        t.hash = Some(hash(id));
        s.textures.insert(id, t);
    }
    let d = scene_delta(&s);
    a.prepare(&s, &d);
    a.prepare_flipbooks(&s, std::iter::once(&book));
    a.defer_flipbook(hash(7));
    a.defer_flipbook(hash(6));
    a.apply(&s, &d, &store);
    assert!(a.flipbook_picture(&s, 201_000, 500., std::iter::once(&book)));
    s.viewports.get_mut(&5).unwrap().once_seq = 1;
    step(&mut a, &s, &TxDelta::default(), &store);
    let bound = |a: &Applier| {
        a.surfaces
            .as_ref()
            .unwrap()
            .passes()
            .next()
            .unwrap()
            .0
            .draws[0]
            .texture
    };
    assert_eq!(drawn(&a), [(5, 1)]);
    assert_eq!(bound(&a), 5);
    consume(&mut a);
    store
        .textures
        .insert(hash(7), store.textures[&image].clone());
    a.revisit(&s, &store);
    assert!(drawn(&a).is_empty());
    store
        .textures
        .insert(hash(6), store.textures[&image].clone());
    assert!(a.revisit(&s, &store));
    assert!(a.resident.contains_key(&6));
    assert_eq!(drawn(&a), [(5, 1)]);
    assert_eq!(bound(&a), 6);
}

fn redraw_during_link(update: ViewportUpdate, both: bool) {
    let (mut s, store, mut a) = lit_leaf(2, true);
    s.viewports.get_mut(&6).unwrap().update = update;
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
    a.take_lit_request(PROGRAM);
    assert!(!a.wants_lit_shaders());
    let mut d = TxDelta::default();
    for id in 5..=if both { 6 } else { 5 } {
        s.viewports.get_mut(&id).unwrap().once_seq = 2;
        s.items.get_mut(&(id + 15)).unwrap().xform[4] += 1.;
        d.items_upserted.push(id + 15);
    }
    step(&mut a, &s, &d, &store);
    if both {
        assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
    } else {
        assert_eq!(drawn(&a), [(5, 1)]);
    }
    consume(&mut a);
    a.set_lit_program(PROGRAM, ProgramEntry::Ready(info(17, false)));
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
}

#[test]
fn once_parent_redrawn_during_child_link() {
    redraw_during_link(ViewportUpdate::Once, false);
}

#[test]
fn once_parent_redrawn_during_updating_child_link() {
    redraw_during_link(ViewportUpdate::Always, false);
}

#[test]
fn once_parent_and_child_redrawn_during_link() {
    redraw_during_link(ViewportUpdate::Once, true);
}

#[test]
fn once_does_not_repeat_an_unchanged_childs_settled_link() {
    let (mut s, store, mut a) = lit_leaf(2, true);
    s.viewports.get_mut(&6).unwrap().update = ViewportUpdate::Always;
    s.lights.get_mut(&50).unwrap().item_mask = 0;
    a.defer(Hash([88; 32]));
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
    consume(&mut a);
    a.set_lit_program(PROGRAM, ProgramEntry::Ready(info(17, false)));
    a.revisit(&s, &store);
    assert!(drawn(&a).len() <= 1);
    for _ in 0..5 {
        step(&mut a, &s, &TxDelta::default(), &store);
        assert_eq!(drawn(&a), []);
    }
}

#[test]
fn once_unlit_shader_does_not_wait_for_a_link_on_another_canvas() {
    let (mut s, store, mut a) = lit_leaf(2, true);
    s.lights.get_mut(&50).unwrap().canvas = 1;
    a.defer(Hash([88; 32]));
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
    assert!(!a.wants_lit_shaders());
    // Switching rows while the unrelated payload is missing cannot reopen either pass.
    s.viewports.get_mut(&6).unwrap().canvases[0].canvas = 2;
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
    a.set_lit_program(PROGRAM, ProgramEntry::Ready(info(17, false)));
    a.revisit(&s, &store);
    assert_eq!(drawn(&a), []);
}

fn switch_to_kept_inputs(depth: Id, shader: bool) {
    let mut s = once(depth);
    let (source, full, image) = tex_scene();
    let mut store = PayloadStore::default();
    let mut a = applier();
    let leaf = 4 + depth;
    let live = s.items.get_mut(&(19 + depth)).unwrap();
    if shader {
        live.material = Some(40);
        material(&mut s, 40, PROGRAM);
        a.mark_linking(PROGRAM);
    } else {
        live.commands = tex_rect(5, [0., 0., 8., 8.]);
        s.textures.insert(5, source.textures[&5].clone());
        a.defer(image);
    }
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a)[0], (leaf as u32, 0));
    let mut d = TxDelta {
        canvases_upserted: vec![4],
        items_upserted: vec![30],
        items_commands: vec![30],
        ..Default::default()
    };
    s.canvases.insert(4, canvas(4, false, vec![30]));
    s.viewports.get_mut(&leaf).unwrap().canvases[0].canvas = 4;
    let mut kept = item(30, on(4), rect([0., 0., 8., 8.]));
    let replacement = Hash([88; 32]);
    if shader {
        material(&mut s, 1040, PROGRAM);
        kept.material = Some(1040);
        s.shaders.get_mut(&41).unwrap().hash = Some(replacement);
        d.shaders_upserted = vec![41, 1041];
        d.materials_upserted = vec![1040];
    } else {
        let mut t = s.textures[&5].clone();
        t.id = 1005;
        s.textures.insert(1005, t);
        kept.commands = tex_rect(1005, [0., 0., 8., 8.]);
        let live = s.textures.get_mut(&5).unwrap();
        live.version += 1;
        live.hash = Some(replacement);
        d.textures_upserted = vec![5, 1005];
    }
    s.items.insert(30, kept);
    step(&mut a, &s, &d, &store);
    let switched = drawn(&a);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
    if shader {
        a.set_program(PROGRAM, ProgramEntry::Ready(info(7, false)));
    } else {
        store.textures = full.textures;
    }
    assert!(a.revisit(&s, &store));
    let mut expected = vec![(leaf as u32, 1)];
    if depth == 2 {
        expected.push((5, 1));
    }
    assert_eq!(drawn(&a), expected);
    let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
    if shader {
        assert_ne!(list.draws[0].program, 0);
    } else {
        assert_eq!(list.draws[0].texture, 1005);
    }
    expected[0].1 = 0;
    assert_eq!(switched, expected);
    // The same row switch back after completion cannot reopen the picture.
    s.viewports.get_mut(&leaf).unwrap().canvases[0].canvas = 1 + depth;
    step(&mut a, &s, &TxDelta::default(), &store);
    assert!(drawn(&a).is_empty());
}

#[test]
fn once_kept_image() {
    switch_to_kept_inputs(1, false);
}

#[test]
fn once_kept_program() {
    switch_to_kept_inputs(1, true);
}

#[test]
fn once_parent_of_kept_image() {
    switch_to_kept_inputs(2, false);
}

#[test]
fn once_parent_of_kept_program() {
    switch_to_kept_inputs(2, true);
}

/// The draw list does not change when a rectangle's image is still absent, so
/// the new request keeps the old target. It must still wait for the image.
#[test]
fn once_unchanged_request_waits_for_its_own_image() {
    let (full, mut store, hash) = textured();
    let textures = std::mem::take(&mut store.textures);
    let mut s = full.clone();
    s.items.get_mut(&20).unwrap().commands.list.clear();
    let mut a = applier();
    a.defer(hash);
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a), [(5, 0)]);
    consume(&mut a);
    let it = s.items.get_mut(&20).unwrap();
    it.commands = full.items[&20].commands.clone();
    it.content_version += 1;
    s.viewports.get_mut(&5).unwrap().once_seq = 2;
    let d = TxDelta {
        items_upserted: vec![20],
        items_commands: vec![20],
        ..Default::default()
    };
    step(&mut a, &s, &d, &store);
    consume(&mut a);
    store.textures = textures;
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(5, 1)]);
    for _ in 0..5 {
        step(&mut a, &s, &TxDelta::default(), &store);
        assert_eq!(drawn(&a), []);
    }
}

/// A consumer ordered first keeps the previous contents until its next request.
#[test]
fn once_reverse_order_repair_stops_after_one_draw() {
    for light in [false, true] {
        for coalesce in [false, true] {
            let (mut s, store, mut a) = if light {
                lit_leaf(2, true)
            } else {
                let mut s = once(2);
                let mut a = applier();
                Missing::Program.install(&mut s, 21, &mut a);
                (s, PayloadStore::default(), a)
            };
            s.viewports.get_mut(&6).unwrap().parent = Some(0);
            a.apply(&s, &scene_delta(&s), &store);
            assert_eq!(drawn(&a).iter().map(|d| d.0).collect::<Vec<_>>(), [5, 6]);
            if light {
                a.take_lit_request(PROGRAM);
            }
            let d = request_parent(&mut s);
            step(&mut a, &s, &d, &store);
            assert_eq!(drawn(&a), [(5, 1)]);
            consume(&mut a);
            if light {
                a.set_lit_program(PROGRAM, ProgramEntry::Ready(info(17, false)));
            } else {
                a.set_program(PROGRAM, ProgramEntry::Ready(info(7, false)));
            }
            assert!(a.revisit(&s, &store));
            assert_eq!(drawn(&a), [(5, 1), (6, 1)]);
            if coalesce {
                a.apply(&s, &TxDelta::default(), &store);
                assert_eq!(drawn(&a), [(5, 1), (6, 1)]);
            }
            assert_idle(&mut a, &s, &store);
        }
    }
}

/// Two once pictures that sample each other settle after a repair.
#[test]
fn once_feedback_settles_after_a_repair() {
    let mut s = once(2);
    material(&mut s, 40, PROGRAM);
    let back = &mut s.items.get_mut(&21).unwrap().commands.list;
    back.extend(tex_rect(100, [0., 0., 8., 8.]).list);
    s.textures
        .insert(100, texture(100, TextureKind::Viewport, Some(5), None));
    s.items.insert(22, item(22, on(3), rect([1., 1., 4., 4.])));
    s.items.get_mut(&22).unwrap().material = Some(40);
    s.canvases.get_mut(&3).unwrap().items.push(22);
    s.viewports.get_mut(&6).unwrap().parent = Some(0);
    let mut a = applier();
    let store = PayloadStore::default();
    a.mark_linking(PROGRAM);
    a.apply(&s, &scene_delta(&s), &store);
    s.viewports.get_mut(&5).unwrap().once_seq = 2;
    step(&mut a, &s, &TxDelta::default(), &store);
    consume(&mut a);
    a.set_program(PROGRAM, ProgramEntry::Ready(info(7, false)));
    a.revisit(&s, &store);
    for _ in 0..12 {
        step(&mut a, &s, &TxDelta::default(), &store);
    }
    assert_eq!(drawn(&a), []);
}

/// The image of the previous request is no longer this picture's to wait for.
#[test]
fn once_unchanged_request_replaces_the_awaited_image() {
    let (mut s, full, old) = textured();
    let new = Hash([90; 32]);
    let mut other = s.textures[&5].clone();
    (other.id, other.hash) = (9, Some(new));
    s.textures.insert(9, other);
    // The root names both, so either image can arrive after the switch.
    s.items
        .insert(1, item(1, on(1), tex_rect(5, [0., 0., 4., 4.])));
    s.items
        .get_mut(&1)
        .unwrap()
        .commands
        .list
        .extend(tex_rect(9, [4., 0., 4., 4.]).list);
    s.canvases.get_mut(&1).unwrap().items.push(1);
    let mut a = applier();
    a.defer(old);
    a.defer(new);
    let mut store = PayloadStore::default();
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a), [(5, 0)]);
    let it = s.items.get_mut(&20).unwrap();
    it.commands = tex_rect(9, [0., 0., 8., 8.]);
    it.content_version += 1;
    s.viewports.get_mut(&5).unwrap().once_seq = 2;
    let d = TxDelta {
        items_upserted: vec![20],
        items_commands: vec![20],
        ..Default::default()
    };
    step(&mut a, &s, &d, &store);
    consume(&mut a);
    store.textures.insert(old, full.textures[&old].clone());
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), []);
    consume(&mut a);
    store.textures.insert(new, full.textures[&old].clone());
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(5, 1)]);
}

#[derive(Clone, Copy, Debug, PartialEq)]
enum Missing {
    Image,
    Mesh,
    Program,
}

impl Missing {
    fn install(self, s: &mut ResolvedState, id: Id, a: &mut Applier) -> PayloadStore {
        if self == Self::Program {
            material(s, 40, PROGRAM);
            s.items.get_mut(&id).unwrap().material = Some(40);
            a.mark_linking(PROGRAM);
            return PayloadStore::default();
        }
        let (src, store, hash) = if self == Self::Mesh {
            mesh_scene()
        } else {
            tex_scene()
        };
        s.items.get_mut(&id).unwrap().commands = src.items[&C1].commands.clone();
        if self == Self::Mesh {
            s.meshes = src.meshes;
        } else {
            s.textures.insert(5, src.textures[&5].clone());
        }
        a.defer(hash);
        store
    }

    fn deliver(self, a: &mut Applier, s: &ResolvedState, store: &PayloadStore) {
        consume(a);
        if self == Self::Program {
            a.set_program(
                s.shaders[&41].hash.unwrap(),
                ProgramEntry::Ready(info(7, false)),
            );
        }
        assert!(a.revisit(s, store));
    }
}

fn request_parent(s: &mut ResolvedState) -> TxDelta {
    s.viewports.get_mut(&5).unwrap().once_seq += 1;
    s.items.get_mut(&20).unwrap().xform[4] += 1.;
    TxDelta {
        items_upserted: vec![20],
        ..Default::default()
    }
}

fn assert_idle(a: &mut Applier, s: &ResolvedState, store: &PayloadStore) {
    consume(a);
    assert!(!a.revisit(s, store));
    for _ in 0..6 {
        step(a, s, &TxDelta::default(), store);
        assert_eq!(drawn(a), []);
    }
}

#[test]
fn unchanged_updating_child_can_start_waiting() {
    for kind in [Missing::Image, Missing::Mesh] {
        let mut s = once(2);
        let mut a = applier();
        let v = s.viewports.get_mut(&6).unwrap();
        v.update = ViewportUpdate::Always;
        v.once_seq = 0;
        let store = kind.install(&mut s, 21, &mut a);
        let commands = std::mem::take(&mut s.items.get_mut(&21).unwrap().commands.list);
        let empty = PayloadStore::default();
        a.apply(&s, &scene_delta(&s), &empty);
        assert_eq!(drawn(&a), [(6, 0), (5, 1)]);
        let mut d = request_parent(&mut s);
        let it = s.items.get_mut(&21).unwrap();
        it.commands.list = commands;
        it.content_version += 1;
        d.items_upserted.push(21);
        d.items_commands.push(21);
        step(&mut a, &s, &d, &empty);
        assert_eq!(drawn(&a), [(5, 1)]);
        kind.deliver(&mut a, &s, &store);
        assert_eq!(drawn(&a), [(6, 1), (5, 1)], "{kind:?}");
        assert_idle(&mut a, &s, &store);
    }
}

#[test]
fn once_follows_replacement_content() {
    // The last case: the old image was drawn, and stands in when the picture is asked for again.
    for (kind, drawn_before) in [
        (Missing::Image, false),
        (Missing::Mesh, false),
        (Missing::Program, false),
        (Missing::Image, true),
    ] {
        for depth in [1, 2] {
            let mut s = once(depth);
            let mut a = applier();
            let mut store = kind.install(&mut s, 19 + depth, &mut a);
            let empty = PayloadStore::default();
            a.apply(&s, &scene_delta(&s), &empty);
            let mut d = TxDelta::default();
            if drawn_before {
                kind.deliver(&mut a, &s, &store);
                for id in 5..5 + depth {
                    s.viewports.get_mut(&id).unwrap().once_seq += 1;
                }
            }
            let hash = Hash([90; 32]);
            match kind {
                Missing::Image => {
                    let t = s.textures.get_mut(&5).unwrap();
                    t.version += 1;
                    let old = t.hash.replace(hash).unwrap();
                    store.textures.insert(hash, store.textures[&old].clone());
                    d.textures_upserted.push(5);
                    a.defer(hash);
                }
                Missing::Mesh => {
                    let m = s.meshes.get_mut(&5).unwrap();
                    m.version += 1;
                    let old = m.surfaces[0].hash.replace(hash).unwrap();
                    let payload = store.meshes.remove(&old).unwrap();
                    store.meshes.insert(hash, payload);
                    d.meshes_upserted.push(5);
                    a.defer(hash);
                }
                Missing::Program => {
                    s.shaders.get_mut(&41).unwrap().hash = Some(hash);
                    d.shaders_upserted.push(41);
                    a.mark_linking(hash);
                }
            }
            step(&mut a, &s, &d, &empty);
            kind.deliver(&mut a, &s, &store);
            let expected: Vec<_> = (5..5 + depth).rev().map(|id| (id, 1)).collect();
            assert_eq!(drawn(&a), expected, "{kind:?} depth {depth}, drawn before {drawn_before}");
            assert_idle(&mut a, &s, &store);
        }
    }
}

#[test]
fn held_consumer_does_not_prevent_a_source_repair() {
    for kind in [Missing::Image, Missing::Program] {
        for update in [ViewportUpdate::Once, ViewportUpdate::Always] {
            let mut s = once(2);
            let mut a = applier();
            let store = kind.install(&mut s, 21, &mut a);
            let v = s.viewports.get_mut(&6).unwrap();
            v.parent = Some(0);
            v.update = update;
            if update == ViewportUpdate::Always {
                v.once_seq = 0;
            }
            a.apply(&s, &scene_delta(&s), &PayloadStore::default());
            assert_eq!(drawn(&a), [(5, 1), (6, 0)]);
            kind.deliver(&mut a, &s, &store);
            assert_eq!(drawn(&a), [(6, 1)], "{kind:?} {update:?}");
            let d = request_parent(&mut s);
            step(&mut a, &s, &d, &store);
            assert_eq!(drawn(&a), [(5, 1)]);
            assert_idle(&mut a, &s, &store);
        }
    }
}

#[test]
fn once_only_inherits_inputs_still_missing() {
    for case in ["disabled", "parent", "never", "offscreen", "shrink"] {
        for kind in [Missing::Image, Missing::Program] {
            let mut s = once(2);
            let mut a = applier();
            let store = kind.install(&mut s, 21, &mut a);
            let v = s.viewports.get_mut(&6).unwrap();
            if case == "disabled" {
                v.update = ViewportUpdate::Always;
                v.once_seq = 0;
            } else if case == "parent" {
                v.update = ViewportUpdate::WhenParentVisible;
                v.once_seq = 0;
                v.parent = Some(7);
                let mut parent = surface(7, 0, &[4], [32, 16]);
                parent.update = ViewportUpdate::Once;
                parent.once_seq = 1;
                s.viewports.insert(7, parent);
                s.canvases.insert(4, canvas(4, false, vec![]));
                s.textures
                    .insert(107, texture(107, TextureKind::Viewport, Some(7), None));
                s.items
                    .get_mut(&10)
                    .unwrap()
                    .commands
                    .list
                    .extend(tex_rect(107, [0., 0., 8., 8.]).list);
            }
            let empty = PayloadStore::default();
            a.apply(&s, &scene_delta(&s), &empty);
            assert!(drawn(&a).contains(&(6, 0)));
            let d = request_parent(&mut s);
            match case {
                "disabled" => s.viewports.get_mut(&6).unwrap().update = ViewportUpdate::Disabled,
                "never" => s.viewports.get_mut(&6).unwrap().clear = ViewportClear::Never,
                "offscreen" => s.items.get_mut(&20).unwrap().xform[4] = 200.,
                _ => {}
            }
            step(&mut a, &s, &d, &empty);
            if case == "shrink" {
                s.viewports.get_mut(&6).unwrap().size = [1, 1];
            }
            kind.deliver(&mut a, &s, &store);
            let expected = match case {
                "never" | "shrink" => vec![(5, 1)],
                "offscreen" => vec![(5, 0)],
                _ => vec![(6, 1), (5, 1)],
            };
            assert_eq!(drawn(&a), expected, "{case} {kind:?}");
            assert_idle(&mut a, &s, &store);
        }
    }
}

#[test]
fn shrink_discards_a_draw_carried_from_an_earlier_apply() {
    let mut s = once(2);
    let mut a = applier();
    let store = Missing::Image.install(&mut s, 21, &mut a);
    a.apply(&s, &scene_delta(&s), &PayloadStore::default());
    s.viewports.get_mut(&6).unwrap().size = [1, 1];
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(5, 1)]);
    assert_eq!(a.surfaces.as_ref().unwrap().freed(), [6]);
    assert_idle(&mut a, &s, &store);
}

#[test]
fn once_waiting_for_a_sampler_program_does_not_repeat_a_hidden_childs_arrival() {
    let mut s = once(2);
    let mut a = applier();
    let store = Missing::Image.install(&mut s, 21, &mut a);
    Missing::Program.install(&mut s, 20, &mut a);
    let root = &mut s.items.get_mut(&10).unwrap().commands.list;
    root.extend(tex_rect(101, [0., 0., 8., 8.]).list);
    a.apply(&s, &scene_delta(&s), &PayloadStore::default());
    assert_eq!(drawn(&a), [(6, 0), (5, 0)]);
    let mut d = request_parent(&mut s);
    let root = s.items.get_mut(&10).unwrap();
    root.commands.list.pop();
    root.content_version += 1;
    d.items_upserted.push(10);
    d.items_commands.push(10);
    step(&mut a, &s, &d, &PayloadStore::default());
    Missing::Image.deliver(&mut a, &s, &store);
    step(&mut a, &s, &TxDelta::default(), &store);
    assert_eq!(drawn(&a), []);
    Missing::Program.deliver(&mut a, &s, &store);
    assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
    assert_idle(&mut a, &s, &store);
}

#[test]
fn once_lit_global_starts_sampling_an_incomplete_viewport() {
    let (mut s, mut store, mut a) = lit_leaf(1, true);
    s.viewports.insert(6, once(2).viewports[&6].clone());
    s.canvases.insert(3, canvas(3, false, vec![21]));
    s.items
        .insert(21, item(21, on(3), tex_rect(30, [0., 0., 8., 8.])));
    s.textures
        .insert(101, texture(101, TextureKind::Viewport, Some(6), None));
    maps_tests::image(&mut s, &mut store, 30);
    let hash = s.textures[&30].hash.unwrap();
    let pixels = store.textures.remove(&hash).unwrap();
    a.defer(hash);
    s.globals = vec![Param {
        name: "g_map".into(),
        ty: VariantType::Rid,
        value: ParamValue::Tex(101),
    }];
    s.shaders
        .get_mut(&41)
        .unwrap()
        .uses
        .push(ShaderUse::GlobalUniform);
    a.apply(&s, &scene_delta(&s), &store);
    assert_eq!(drawn(&a), [(5, 1)]);
    consume(&mut a);
    let mut lit = info(17, false);
    lit.samplers.push(programs::SamplerDecl {
        name: "g_map".into(),
        glsl_name: None,
        linear: None,
        repeat: None,
        mipmaps: false,
        anisotropic: false,
        default: 0,
        global: true,
    });
    a.set_lit_program(PROGRAM, ProgramEntry::Ready(lit));
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(6, 0), (5, 1)]);
    consume(&mut a);
    store.textures.insert(hash, pixels);
    assert!(a.revisit(&s, &store));
    assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
    assert_idle(&mut a, &s, &store);
}

/// Only a picture drawn as once or disabled can patch a late light into its list.
/// One drawn in another mode, and idle when the light links, draws again.
#[test]
fn an_idle_updating_child_takes_its_late_light() {
    for parent in [false, true] {
        for custom in [false, true] {
            let (mut s, store, mut a) = lit_leaf(2, custom);
            let v = s.viewports.get_mut(&6).unwrap();
            v.once_seq = 0;
            v.update = ViewportUpdate::Always;
            if parent {
                v.update = ViewportUpdate::WhenParentVisible;
                v.parent = Some(7);
                let mut p = surface(7, 0, &[4], [32, 16]);
                p.update = ViewportUpdate::Once;
                p.once_seq = 1;
                s.viewports.insert(7, p);
                s.canvases.insert(4, canvas(4, false, vec![]));
                s.textures
                    .insert(107, texture(107, TextureKind::Viewport, Some(7), None));
                let root = &mut s.items.get_mut(&10).unwrap().commands.list;
                root.extend(tex_rect(107, [0., 0., 8., 8.]).list);
            }
            a.apply(&s, &scene_delta(&s), &store);
            assert!(drawn(&a).starts_with(&[(6, 1), (5, 1)]));
            if !parent {
                s.viewports.get_mut(&6).unwrap().update = ViewportUpdate::Disabled;
            }
            step(&mut a, &s, &TxDelta::default(), &store);
            assert_eq!(drawn(&a), []);
            if custom {
                a.set_lit_program(PROGRAM, ProgramEntry::Ready(info(17, false)));
            } else {
                a.set_builtin_lit_program(false, 17);
            }
            assert!(a.revisit(&s, &store));
            assert_eq!(drawn(&a), [(6, 1), (5, 1)], "{parent} {custom}");
            let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
            let lit = if custom {
                list.bindings[0].lit_program
            } else {
                list.builtin_lit_program
            };
            assert_eq!(lit, 17, "{parent} {custom}");
            assert_idle(&mut a, &s, &store);
        }
    }
}

/// A display tick can put the late light into the held list before an apply sees it.
/// The complete picture then stays as drawn, whatever the state holds since.
#[test]
fn a_light_settled_by_a_tick_does_not_reopen_the_held_picture() {
    use crate::tweens::{components, Begin, Event, Kind, Pose, Record, Step};
    for custom in [false, true] {
        let (mut s, store, mut a) = lit_leaf(1, custom);
        a.apply(&s, &scene_delta(&s), &store);
        assert_eq!(drawn(&a), [(5, 1)]);
        // The item leaves the light after the drawing, and the picture is hidden.
        s.items.get_mut(&20).unwrap().xform[4] = 15.;
        s.items.get_mut(&10).unwrap().modulate[3] = 0.;
        let d = TxDelta {
            items_upserted: vec![10, 20],
            ..Default::default()
        };
        step(&mut a, &s, &d, &store);
        consume(&mut a);
        if custom {
            a.set_lit_program(PROGRAM, ProgramEntry::Ready(info(17, false)));
        } else {
            a.set_builtin_lit_program(false, 17);
        }
        assert!(a.revisit(&s, &store));
        assert_eq!(drawn(&a), []);
        let mut values = [1.; 16];
        for i in [0, 1, 2, 5, 6, 7, 11] {
            values[i] = 0.;
        }
        let fade = Record {
            seq: 1,
            frame: 1,
            time: 0,
            events: vec![Event::Begin(Begin {
                id: 1,
                item: 10,
                order: 1,
                begin: 0,
                end: 100,
                steps: vec![Step {
                    components: components("modulate:a").unwrap(),
                    start: 0,
                    duration: 100,
                    trans: 0,
                    ease: 0,
                    from: None,
                    to: vec![1.],
                }],
            })],
            poses: vec![Pose {
                item: 10,
                kind: Kind::Node2d,
                values,
            }],
        };
        a.tween_tick(&s, &store, 0., Some((0, &[fade])));
        a.tween_tick(&s, &store, 50., None);
        assert_eq!(drawn(&a), [(5, 1)]);
        let list = a.surfaces.as_ref().unwrap().passes().next().unwrap().0;
        assert!(list.draw_lighting[0].is_some());
        assert_idle(&mut a, &s, &store);
    }
}

#[test]
fn leaving_accumulation_clears_and_records_the_pending_light() {
    for clear in [ViewportClear::Never, ViewportClear::NextFrame] {
        let (mut s, store, mut a) = lit_leaf(2, true);
        let v = s.viewports.get_mut(&6).unwrap();
        v.update = ViewportUpdate::Always;
        v.once_seq = 0;
        v.clear = clear;
        a.apply(&s, &scene_delta(&s), &store);
        assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
        s.viewports.get_mut(&6).unwrap().clear = ViewportClear::Always;
        let d = request_parent(&mut s);
        step(&mut a, &s, &d, &store);
        assert_eq!(drawn(&a), [(6, 1), (5, 1)], "{clear:?}");
        assert!(a.surfaces.as_ref().unwrap().passes().next().unwrap().1);
        consume(&mut a);
        a.set_lit_program(PROGRAM, ProgramEntry::Ready(info(17, false)));
        assert!(a.revisit(&s, &store));
        assert_eq!(drawn(&a), [(6, 1), (5, 1)]);
        assert_idle(&mut a, &s, &store);
    }
}

#[test]
fn random_late_pictures_settle() {
    let seeds = std::env::var("RS_ONCE_SEEDS")
        .ok()
        .and_then(|n| n.parse().ok())
        .unwrap_or(32);
    for seed in 1..=seeds {
        let mut x = seed as u64;
        let mut pick = |n: usize| {
            x = x.wrapping_mul(6364136223846793005).wrapping_add(1);
            (x >> 32) as usize % n
        };
        use ViewportUpdate::*;
        let modes = [Once, Always, WhenVisible, WhenParentVisible, Disabled];
        let clears = [
            ViewportClear::Always,
            ViewportClear::Never,
            ViewportClear::NextFrame,
        ];
        let n = 2 + pick(3);
        let mut s = once(n as Id);
        let mut a = applier();
        let (images, pixels, mut image) = tex_scene();
        let (meshes, mut geometry, mesh) = mesh_scene();
        s.textures.insert(5, images.textures[&5].clone());
        s.meshes = meshes.meshes;
        material(&mut s, 40, PROGRAM);
        let commands = [
            tex_rect(5, [0., 0., 8., 8.]),
            meshes.items[&C1].commands.clone(),
        ];
        for i in 0..n as Id {
            // Keep every source reachable even if an intermediate request is held.
            if i > 0 {
                s.items
                    .get_mut(&10)
                    .unwrap()
                    .commands
                    .list
                    .extend(tex_rect(100 + i, [0., 0., 8., 8.]).list);
                s.viewports.get_mut(&(5 + i)).unwrap().update = modes[pick(5)];
            }
            let mut it = item(30 + i, on(2 + i), commands[pick(2)].clone());
            it.material = (pick(2) == 0).then_some(40);
            s.items.insert(30 + i, it);
            s.canvases.get_mut(&(2 + i)).unwrap().items.push(30 + i);
        }
        // Only the outer consumer may accumulate, so every sampled picture is repairable.
        s.viewports.get_mut(&5).unwrap().clear = clears[pick(3)];
        let mut store = PayloadStore::default();
        let mut linked = false;
        let mut incomplete = [false; 5];
        let mut quiet = 0;
        for tick in 0..26 {
            let i = pick(n) as Id;
            let v = s.viewports.get_mut(&(5 + i)).unwrap();
            let it = s.items.get_mut(&(30 + i)).unwrap();
            let mut d = TxDelta::default();
            let action = pick(9);
            if (1..20).contains(&tick) {
                match action {
                    3 => v.once_seq += 1,
                    4 | 5 => {
                        if action == 4 {
                            it.commands = commands[pick(2)].clone();
                            it.material = (pick(2) == 0).then_some(40);
                            it.content_version += 1;
                            d.items_commands.push(it.id);
                        } else {
                            it.xform[4] = 200. - it.xform[4];
                        }
                        d.items_upserted.push(it.id);
                    }
                    6 => {
                        let t = s.textures.get_mut(&5).unwrap();
                        t.version += 1;
                        image = Hash([100 + tick; 32]);
                        t.hash = Some(image);
                        d.textures_upserted.push(5);
                        a.defer(image);
                    }
                    7 => {
                        if i == 0 {
                            v.clear = clears[pick(3)];
                            v.once_seq += 1;
                        } else {
                            v.update = modes[pick(5)];
                        }
                    }
                    _ => {}
                }
            }
            let deliver = |kind| tick == 20 || (tick != 0 && tick < 20 && action == kind);
            if deliver(0) || (tick == 0 && pick(2) == 0) {
                store
                    .textures
                    .insert(image, pixels.textures.values().next().unwrap().clone());
            } else if tick == 0 {
                a.defer(image);
            }
            if deliver(1) || (tick == 0 && pick(2) == 0) {
                store.meshes.extend(geometry.meshes.drain());
            } else if tick == 0 {
                a.defer(mesh);
            }
            if !linked && (deliver(2) || (tick == 0 && pick(2) == 0)) {
                a.set_program(PROGRAM, ProgramEntry::Ready(info(7, false)));
                linked = true;
            } else if tick == 0 {
                a.mark_linking(PROGRAM);
            }
            if tick == 0 {
                d = scene_delta(&s);
            } else {
                consume(&mut a);
            }
            a.prepare(&s, &d);
            a.absorb_deferred(&s, &store);
            a.apply(&s, &d, &store);
            if tick < 20 && pick(3) == 0 {
                a.apply(&s, &TxDelta::default(), &store);
            }
            let draws = drawn(&a);
            // Child first. Each picture has a fixed rectangle (or child sample)
            // and one extra image/mesh draw unless that item moved off screen.
            for &(id, count) in &draws {
                let k = (id - 5) as usize;
                let visible = s.items[&(30 + k as Id)].xform[4] == 0.;
                incomplete[k] = incomplete[k + 1] || count < 1 + usize::from(visible);
            }
            if tick >= 20 {
                if draws.is_empty() {
                    quiet += 1;
                } else {
                    assert_eq!(quiet, 0, "seed {seed} woke at {tick}: {draws:?}");
                }
            }
        }
        assert!(quiet >= 3, "seed {seed} did not settle");
        for (i, missing) in incomplete[..n].iter().enumerate() {
            let v = &s.viewports[&(5 + i as Id)];
            if v.update == Once && v.clear == ViewportClear::Always {
                assert!(!missing, "seed {seed} incomplete viewport {}", v.id);
            }
        }
    }
}

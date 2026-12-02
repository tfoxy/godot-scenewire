use super::*;

pub(in crate::apply) const HASH: Hash = Hash([77; 32]);

fn scene(proxy: bool) -> ResolvedState {
    let mut s = state_with(vec![
        item(1, ON_ROOT, rect_cmds([2., 2., 4., 4.], [1.; 4])),
        item(
            2,
            ON_ROOT,
            Commands {
                list: vec![Command::TextureRectRegion {
                    tex: Some(6),
                    transpose: false,
                    clip_uv: false,
                    rect: [0., 0., 64., 32.],
                    src: [0., 0., 16., 16.],
                    modulate: [1.; 4],
                }],
                ..Commands::default()
            },
        ),
    ]);
    let image = Texture {
        id: 5,
        origin: Origin::Created,
        adopted_content: None,
        kind: TextureKind::Image,
        status: EntryStatus::Ok,
        reason: None,
        version: 1,
        hash: Some(HASH),
        format: Some("RGBA8".into()),
        source_format: None,
        width: 16,
        height: 16,
        mipmaps: false,
        payload_bytes: 1024,
        variants: Vec::new(),
        size_override: None,
        viewport: None,
        target: None,
        canvas: None,
    };
    s.textures.insert(
        6,
        Texture {
            id: 6,
            kind: TextureKind::Canvas,
            hash: None,
            canvas: Some(CanvasTexture {
                diffuse: Some(if proxy { 7 } else { 5 }),
                filter: Filter::Default,
                repeat: Repeat::Default,
            }),
            ..image.clone()
        },
    );
    if proxy {
        s.textures.insert(
            7,
            Texture {
                id: 7,
                kind: TextureKind::Proxy,
                target: Some(5),
                hash: None,
                ..image.clone()
            },
        );
    }
    s.textures.insert(5, image);
    s
}

pub(in crate::apply) fn pixels(store: &mut PayloadStore, alpha: u8) {
    let mut rgba = vec![255; 1024];
    for pixel in rgba.chunks_exact_mut(4) {
        pixel[3] = alpha;
    }
    store.textures.insert(
        HASH,
        payloads::texture_rgba8("RGBA8", 16, 16, &rgba).unwrap(),
    );
}

#[test]
fn loading_none_pending_canvas_never_covers_and_arrival_rechecks_opacity() {
    for proxy in [false, true] {
        for deferred in [false, true] {
            for alpha in [0, 255] {
                let s = scene(proxy);
                let mut store = PayloadStore::default();
                let mut a = Applier::new(viewport());
                a.loading_placeholder = LoadingPlaceholder::None;
                a.set_cover_min_area(0);
                a.set_deferred_cover(deferred);
                a.defer(HASH);
                a.apply(&s, &full_delta(&s), &store);
                a.settle_cover();
                assert_eq!(a.assembled_draws().len(), 1, "pending draw omitted");
                assert_eq!(a.list.draws.len(), 1, "underlying draw remains");
                assert_eq!(a.stats.covered_draws, 0);
                assert!(a.cover_recheck());
                a.list.consumed();
                pixels(&mut store, alpha);
                assert!(a.revisit(&s, &store));
                a.settle_cover();
                assert_eq!(a.assembled_draws().len(), 2);
                assert_eq!(a.stats.covered_draws, u32::from(alpha == 255));
                assert!(a.cover_recheck(), "arrival must forget stale opacity");
                a.list.consumed();
                assert!(!a.revisit(&s, &store));
            }
        }
    }
}

#[test]
fn loading_white_default_and_nonpending_whites_still_draw() {
    let store = PayloadStore::default();
    for case in [
        "pending",
        "unset",
        "freed",
        "unsupported",
        "missing",
        "untextured",
    ] {
        let mut s = scene(false);
        match case {
            "unset" => {
                s.textures
                    .get_mut(&6)
                    .unwrap()
                    .canvas
                    .as_mut()
                    .unwrap()
                    .diffuse = None
            }
            "freed" => s.textures.get_mut(&5).unwrap().status = EntryStatus::Freed,
            "unsupported" => s.textures.get_mut(&5).unwrap().status = EntryStatus::Unsupported,
            "missing" => {
                s.textures.remove(&5);
            }
            "untextured" => {
                s.items.get_mut(&2).unwrap().commands = rect_cmds([0., 0., 64., 32.], [1.; 4])
            }
            _ => {}
        }
        let mut default = Applier::new(viewport());
        assert_eq!(default.loading_placeholder, LoadingPlaceholder::White);
        default.apply(&s, &full_delta(&s), &store);
        let mut white = Applier::new(viewport());
        white.loading_placeholder = LoadingPlaceholder::White;
        white.apply(&s, &full_delta(&s), &store);
        assert_eq!(format!("{:?}", default.list), format!("{:?}", white.list));
        let mut none = Applier::new(viewport());
        none.loading_placeholder = LoadingPlaceholder::None;
        none.apply(&s, &full_delta(&s), &store);
        assert_eq!(
            none.assembled_draws().len(),
            if case == "pending" { 1 } else { 2 },
            "{case}"
        );
    }
}

pub(in crate::apply) fn sampler_scene(texture: Option<Id>, shader_default: bool) -> ResolvedState {
    let mut s = scene(false);
    let it = s.items.get_mut(&2).unwrap();
    it.commands = rect_cmds([0., 0., 64., 32.], [1.; 4]);
    it.material = Some(40);
    s.materials.insert(
        40,
        Material {
            id: 40,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            shader: Some(41),
            params: if shader_default {
                vec![]
            } else {
                texture
                    .map(|id| {
                        vec![Param {
                            name: "art".into(),
                            ty: VariantType::Rid,
                            value: ParamValue::Tex(id),
                        }]
                    })
                    .unwrap_or_default()
            },
        },
    );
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
            hash: Some(Hash([88; 32])),
            payload_bytes: 1,
            builtin: None,
            process: None,
            uses: vec![],
            default_textures: if shader_default {
                vec![DefaultTexture {
                    name: "art".into(),
                    index: 0,
                    tex: texture.unwrap(),
                }]
            } else {
                vec![]
            },
        },
    );
    s
}

pub(in crate::apply) fn sampler_applier(placeholder: LoadingPlaceholder) -> Applier {
    let mut a = Applier::new(viewport());
    a.loading_placeholder = placeholder;
    a.set_cover_min_area(0);
    a.set_program(Hash([88; 32]), ProgramEntry::Ready(ProgramInfo::from_meta_json(1,
        r#"{"blend":"mix","lightMode":"normal","uniforms":[],"samplers":[{"name":"art","default":"black"}]}"#).unwrap()));
    a
}

#[test]
fn loading_none_pending_named_sampler_returns_on_arrival() {
    for shader_default in [false, true] {
        for wire in [5, 6, 7] {
            let mut s = sampler_scene(Some(wire), shader_default);
            s.textures.insert(
                7,
                Texture {
                    id: 7,
                    kind: TextureKind::Proxy,
                    target: Some(5),
                    hash: None,
                    ..s.textures[&5].clone()
                },
            );
            let mut store = PayloadStore::default();
            let mut a = sampler_applier(LoadingPlaceholder::None);
            a.defer(HASH);
            a.apply(&s, &full_delta(&s), &store);
            assert_eq!(a.assembled_draws().len(), 1, "pending sampler {wire}");
            assert_eq!(a.list.draws.len(), 1);
            assert_eq!(a.stats.covered_draws, 0);
            assert!(a.cover_recheck());
            a.list.consumed();
            pixels(&mut store, 255);
            assert!(a.revisit(&s, &store));
            assert_eq!(a.assembled_draws().len(), 2);
            assert_eq!(a.list.bindings[0].samplers[0].texture, 5);
            assert!(a.cover_recheck());
            a.list.consumed();
            assert!(!a.revisit(&s, &store));
        }
    }
}

#[test]
fn loading_none_unset_sampler_hint_and_freed_diffuse_keep_drawing() {
    for wire in [None, Some(5), Some(6)] {
        for placeholder in [LoadingPlaceholder::White, LoadingPlaceholder::None] {
            let mut s = sampler_scene(wire, false);
            s.textures.get_mut(&5).unwrap().status = EntryStatus::Freed;
            let mut a = sampler_applier(placeholder);
            a.apply(&s, &full_delta(&s), &PayloadStore::default());
            assert_eq!(a.assembled_draws().len(), 2);
            let texture = a.list.bindings[0].samplers[0].texture;
            assert_eq!(
                texture,
                if wire.is_none() {
                    gsw_canvas_draw_list::BLACK_TEXTURE
                } else {
                    WHITE_TEXTURE
                }
            );
        }
    }
    let s = sampler_scene(Some(5), false);
    let mut default = sampler_applier(LoadingPlaceholder::White);
    default.apply(&s, &full_delta(&s), &PayloadStore::default());
    assert_eq!(
        default.assembled_draws().len(),
        2,
        "default keeps pending sampler white"
    );
    assert_eq!(default.list.bindings[0].samplers[0].texture, WHITE_TEXTURE);
}

#[test]
fn loading_none_sampler_parameter_changes_do_not_keep_stale_skips() {
    let mut s = sampler_scene(Some(5), false);
    let store = PayloadStore::default();
    let mut a = sampler_applier(LoadingPlaceholder::None);
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.assembled_draws().len(), 1);
    a.list.consumed();
    s.materials.get_mut(&40).unwrap().params.clear();
    let delta = TxDelta {
        materials_upserted: vec![40],
        ..TxDelta::default()
    };
    a.apply(&s, &delta, &store);
    assert_eq!(
        a.assembled_draws().len(),
        2,
        "unset sampler restores its hint"
    );
    assert_eq!(
        a.list.bindings[0].samplers[0].texture,
        gsw_canvas_draw_list::BLACK_TEXTURE
    );
    a.list.consumed();
    s.materials.get_mut(&40).unwrap().params.push(Param {
        name: "art".into(),
        ty: VariantType::Rid,
        value: ParamValue::Tex(5),
    });
    a.apply(&s, &delta, &store);
    assert_eq!(
        a.assembled_draws().len(),
        1,
        "named pending sampler skips again"
    );
    assert!(a.cover_recheck());
}

fn canvas_transition_matches_replay(
    before: impl Fn(&mut ResolvedState),
    after: impl Fn(&mut ResolvedState),
    delta: TxDelta,
    counts: (usize, usize),
) {
    for deferred in [false, true] {
        for scan in [false, true] {
            let mut s = scene(false);
            before(&mut s);
            let store = PayloadStore::default();
            let applier = || {
                let mut a = Applier::new(viewport());
                a.loading_placeholder = LoadingPlaceholder::None;
                a.set_cover_min_area(0);
                a.set_deferred_cover(deferred);
                a.always_scan_dependencies = scan;
                a.defer(HASH);
                a
            };
            let mut incremental = applier();
            incremental.apply(&s, &full_delta(&s), &store);
            incremental.settle_cover();
            assert_eq!(incremental.assembled_draws().len(), counts.0);
            assert_eq!(incremental.stats.covered_draws, u32::from(counts.0 == 2));
            incremental.list.consumed();

            after(&mut s);
            incremental.prepare(&s, &delta);
            incremental.apply(&s, &delta, &store);
            incremental.settle_cover();
            let mut fresh = applier();
            fresh.apply(&s, &full_delta(&s), &store);
            fresh.settle_cover();
            assert_eq!(fresh.assembled_draws().len(), counts.1);
            assert_eq!(fresh.stats.covered_draws, u32::from(counts.1 == 2));
            assert_eq!(
                incremental.assembled_draws(),
                fresh.assembled_draws(),
                "assembled draws: deferred={deferred}, scan={scan}",
            );
            assert_eq!(
                incremental.stats.covered_draws, fresh.stats.covered_draws,
                "covered draws: deferred={deferred}, scan={scan}",
            );
            assert_eq!(incremental.list.draws, fresh.list.draws);
            assert!(incremental.cover_recheck());
        }
    }
}

fn set_diffuse(s: &mut ResolvedState, diffuse: Option<Id>) {
    let texture = s.textures.get_mut(&6).unwrap();
    texture.canvas.as_mut().unwrap().diffuse = diffuse;
    texture.version += 1;
}

#[test]
fn loading_none_canvas_transition_pending_to_unset() {
    canvas_transition_matches_replay(
        |_| {},
        |s| set_diffuse(s, None),
        TxDelta {
            textures_upserted: vec![6],
            ..TxDelta::default()
        },
        (1, 2),
    );
}

#[test]
fn loading_none_canvas_transition_unset_to_pending() {
    canvas_transition_matches_replay(
        |s| set_diffuse(s, None),
        |s| set_diffuse(s, Some(5)),
        TxDelta {
            textures_upserted: vec![6],
            ..TxDelta::default()
        },
        (2, 1),
    );
}

#[test]
fn loading_none_canvas_transition_pending_to_freed_or_removed() {
    canvas_transition_matches_replay(
        |_| {},
        |s| s.textures.get_mut(&5).unwrap().status = EntryStatus::Freed,
        TxDelta {
            textures_upserted: vec![5],
            ..TxDelta::default()
        },
        (1, 2),
    );
    canvas_transition_matches_replay(
        |_| {},
        |s| {
            s.textures.remove(&5);
        },
        TxDelta {
            textures_removed: vec![5],
            ..TxDelta::default()
        },
        (1, 2),
    );
}

#[test]
fn loading_none_canvas_repoint_pending_to_pending_then_arrive() {
    const HASH2: Hash = Hash([89; 32]);
    for placeholder in [LoadingPlaceholder::None, LoadingPlaceholder::White] {
        for proxy in [false, true] {
            for scan in [false, true] {
                for deferred in [false, true] {
                    for alpha in [0, 255] {
                        let mut s = scene(false);
                        if proxy {
                            // A directly named proxy exercises the same dependency repoint.
                            let texture = s.textures.get_mut(&6).unwrap();
                            texture.kind = TextureKind::Proxy;
                            texture.canvas = None;
                            texture.target = Some(5);
                        }
                        let mut image = s.textures[&5].clone();
                        image.id = 8;
                        image.hash = Some(HASH2);
                        s.textures.insert(8, image);
                        let mut store = PayloadStore::default();
                        let applier = || {
                            let mut a = Applier::new(viewport());
                            a.loading_placeholder = placeholder;
                            a.always_scan_dependencies = scan;
                            a.set_cover_min_area(0);
                            a.set_deferred_cover(deferred);
                            a.defer(HASH);
                            a.defer(HASH2);
                            a
                        };
                        let pending_draws = if placeholder == LoadingPlaceholder::None || proxy {
                            1
                        } else {
                            2
                        };
                        let mut incremental = applier();
                        incremental.apply(&s, &full_delta(&s), &store);
                        incremental.settle_cover();
                        assert_eq!(incremental.assembled_draws().len(), pending_draws);
                        incremental.list.consumed();

                        if proxy {
                            let texture = s.textures.get_mut(&6).unwrap();
                            texture.target = Some(8);
                            texture.version += 1;
                        } else {
                            set_diffuse(&mut s, Some(8));
                        }
                        let delta = TxDelta {
                            textures_upserted: vec![6],
                            ..TxDelta::default()
                        };
                        incremental.prepare(&s, &delta);
                        incremental.apply(&s, &delta, &store);
                        incremental.settle_cover();
                        assert_eq!(incremental.assembled_draws().len(), pending_draws);
                        assert_eq!(
                            incremental.stats.covered_draws,
                            u32::from(pending_draws == 2)
                        );
                        incremental.list.consumed();

                        let mut rgba = vec![255; 1024];
                        for pixel in rgba.chunks_exact_mut(4) {
                            pixel[3] = alpha;
                        }
                        store.textures.insert(
                            HASH2,
                            payloads::texture_rgba8("RGBA8", 16, 16, &rgba).unwrap(),
                        );
                        assert!(incremental.revisit(&s, &store));
                        incremental.settle_cover();
                        let mut fresh = applier();
                        fresh.apply(&s, &full_delta(&s), &store);
                        fresh.settle_cover();
                        assert_eq!(
                            fresh.assembled_draws().len(), 2,
                            "fresh: placeholder={placeholder:?}, proxy={proxy}, scan={scan}, deferred={deferred}, alpha={alpha}",
                        );
                        assert_eq!(fresh.stats.covered_draws, u32::from(alpha == 255));
                        assert_eq!(
                            incremental.assembled_draws().len(), 2,
                            "arrival: placeholder={placeholder:?}, proxy={proxy}, scan={scan}, deferred={deferred}, alpha={alpha}",
                        );
                        assert_eq!(incremental.assembled_draws(), fresh.assembled_draws());
                        assert_eq!(incremental.stats.covered_draws, fresh.stats.covered_draws);
                        assert_eq!(incremental.list.draws, fresh.list.draws);
                        assert!(incremental.cover_recheck());
                    }
                }
            }
        }
    }
}

fn override_pose(a: &mut Applier, visible: bool, x: f32) {
    a.set_overrides(
        &[2],
        &[
            1.,
            0.,
            0.,
            1.,
            x,
            0.,
            1.,
            1.,
            1.,
            1.,
            if visible { 1. } else { 0. },
            0.,
            0.,
            0.,
            0.,
            0.,
        ],
    )
    .unwrap();
}

#[test]
fn gate_f1_override_reveal_pending_sampler() {
    for deferred in [false, true] {
        let s = sampler_scene(Some(5), false);
        let mut store = PayloadStore::default();
        let mut a = sampler_applier(LoadingPlaceholder::None);
        a.set_deferred_cover(deferred);
        a.defer(HASH);
        override_pose(&mut a, false, 0.);
        a.apply(&s, &full_delta(&s), &store);
        a.settle_cover();
        assert_eq!(a.assembled_draws().len(), 1);
        assert!(a.binding_keys.is_empty(), "hidden item has no binding");
        a.list.consumed();

        a.set_overrides(&[], &[]).unwrap();
        assert_eq!(a.refresh_overrides(&s, &store), overrides::Refresh::Walked);
        assert_eq!(
            a.assembled_draws().len(),
            1,
            "revealed pending sampler must not draw"
        );
        a.settle_cover();
        assert_eq!(a.assembled_draws().len(), 1);
        assert_eq!(
            a.list.draws.len(),
            1,
            "skipped sampler cannot cover the background"
        );
        assert_eq!(a.stats.covered_draws, 0);
        a.list.consumed();

        pixels(&mut store, 255);
        assert!(a.revisit(&s, &store));
        a.settle_cover();
        assert_eq!(
            a.assembled_draws().len(),
            2,
            "arrival restores revealed draw"
        );
        assert_eq!(a.list.bindings[0].samplers[0].texture, 5);
    }
}

#[test]
fn loading_none_move_attach_refreshes_pending_sampler() {
    for deferred in [false, true] {
        for parked in [false, true] {
            let mut s = sampler_scene(Some(5), false);
            s.items.get_mut(&2).unwrap().xform[4] = if parked { 1000. } else { 0. };
            let mut store = PayloadStore::default();
            pixels(&mut store, 255);
            let mut a = sampler_applier(LoadingPlaceholder::None);
            a.set_deferred_cover(deferred);
            a.apply(&s, &full_delta(&s), &store);
            a.settle_cover();
            assert_eq!(a.assembled_draws().len(), if parked { 1 } else { 2 });
            assert_eq!(a.binding_keys.len(), 1, "parked item already has a binding");
            a.list.consumed();

            store.textures.remove(&HASH);
            assert_eq!(a.restore_unavailable(HASH), 1);
            override_pose(&mut a, true, if parked { -1000. } else { 1. });
            assert_eq!(a.refresh_overrides(&s, &store), overrides::Refresh::Moved);
            assert_eq!(
                a.assembled_draws().len(),
                1,
                "reattached pending sampler must not draw"
            );
            a.settle_cover();
            assert_eq!(a.list.draws.len(), 1);
            assert_eq!(a.stats.covered_draws, 0);
            a.list.consumed();

            pixels(&mut store, 255);
            assert!(a.revisit(&s, &store));
            a.settle_cover();
            assert_eq!(a.assembled_draws().len(), 2);
            assert_eq!(a.list.bindings[0].samplers[0].texture, 5);
        }
    }
}

#[test]
fn loading_none_tween_material_refresh_reassembles_pending_sampler() {
    for deferred in [false, true] {
        let s = sampler_scene(Some(5), false);
        let mut store = PayloadStore::default();
        pixels(&mut store, 255);
        let mut a = sampler_applier(LoadingPlaceholder::None);
        a.set_deferred_cover(deferred);
        a.apply(&s, &full_delta(&s), &store);
        a.settle_cover();
        assert_eq!(a.assembled_draws().len(), 2);
        a.list.consumed();

        store.textures.remove(&HASH);
        assert_eq!(a.restore_unavailable(HASH), 1);
        // Material playback dirties this material even though its sampler is not animated.
        a.refresh_tween_materials(&s, &store, &[40]);
        assert_eq!(
            a.assembled_draws().len(),
            1,
            "material refresh must reassemble pending sampler"
        );
        a.settle_cover();
        assert_eq!(a.list.draws.len(), 1);
        assert_eq!(a.stats.covered_draws, 0);
        a.list.consumed();

        pixels(&mut store, 255);
        assert!(a.revisit(&s, &store));
        a.settle_cover();
        assert_eq!(a.assembled_draws().len(), 2);
        assert_eq!(a.list.bindings[0].samplers[0].texture, 5);
    }
}

#[test]
#[cfg(debug_assertions)]
#[should_panic(expected = "pending sampler bindings must be refreshed before assembly")]
fn loading_none_assembly_requires_refreshed_pending_sampler_slots() {
    let s = sampler_scene(Some(5), false);
    let store = PayloadStore::default();
    let mut a = sampler_applier(LoadingPlaceholder::None);
    override_pose(&mut a, false, 0.);
    a.apply(&s, &full_delta(&s), &store);
    a.set_overrides(&[], &[]).unwrap();
    // Model a future redraw caller that walks but forgets to refresh its new binding.
    a.walk(&s);
    a.assemble(&s);
}

/// Two single-instance multimeshes: item 2's (material 40, sampling image 5) at x = 10 and item 3's
/// (default material) at x = 100 (buffer floats; `Instance::xform` stores them in its own layout). Dropping item 2 shifts item 3's instanced draw to slot 0.
fn multimesh_sampler_scene() -> (ResolvedState, PayloadStore) {
    let mut s = sampler_scene(Some(5), false);
    s.version = 11;
    s.items.get_mut(&2).unwrap().commands = Commands {
        list: vec![Command::Multimesh { multimesh: 1, tex: None }],
        ..Commands::default()
    };
    let mut third = s.items[&2].clone();
    third.id = 3;
    third.draw_index = 3;
    third.material = None;
    third.commands = Commands {
        list: vec![Command::Multimesh { multimesh: 2, tex: None }],
        ..Commands::default()
    };
    s.items.insert(3, third);
    s.canvases.get_mut(&1).unwrap().items.push(3);
    for id in [1, 2] {
        s.multimeshes.insert(id, Multimesh {
            id, origin: Origin::Created, status: EntryStatus::Ok, reason: None, version: 1,
            mesh: Some(1), format: MultimeshFormat::D2, colors: false, custom: false,
            instances: 1, visible: -1, custom_aabb: Some([0.0, 0.0, 0.0, 8.0, 8.0, 0.0]),
            buffer_sha256: None,
        });
    }
    let hash = Hash([42; 32]);
    let aabb = [0.0, 0.0, 0.0, 8.0, 8.0, 0.0];
    s.meshes.insert(1, Mesh {
        id: 1, origin: Origin::Created, adopted_content: None, status: EntryStatus::Ok,
        reason: None, version: 1, custom_aabb: [0.0; 6],
        surfaces: vec![MeshSurface { hash: Some(hash), body_sha256: None, payload_bytes: 0,
            primitive: Primitive::Triangles, format: 1, vertex_count: 3, index_count: 0 }],
    });
    let mut store = PayloadStore::default();
    store.meshes.insert(hash, payloads::MeshGeometry {
        primitive: Primitive::Triangles,
        positions: vec![[0.0, 0.0], [8.0, 0.0], [0.0, 8.0]],
        colors: None, uvs: None, indices: None, aabb, buffers: Default::default(),
        layout: payloads::MeshLayout { primitive: Primitive::Triangles, format: 1, vertex_count: 3,
            index_count: 0, buffer_bytes: [0; 4], aabb_bits: aabb.map(f32::to_bits),
            uv_scale_bits: [0; 4] },
    });
    let floats = [1.0_f32, 0.0, 0.0, 10.0, 0.0, 1.0, 0.0, 0.0,
                  1.0_f32, 0.0, 0.0, 100.0, 0.0, 1.0, 0.0, 0.0];
    let bytes: Vec<_> = floats.iter().flat_map(|v| v.to_le_bytes()).collect();
    store.multimeshes.ingest(&s, &[
        crate::validate::MmBufferRef { multimesh: 1, start: 0, floats: 8 },
        crate::validate::MmBufferRef { multimesh: 2, start: 8, floats: 8 },
    ], &bytes);
    pixels(&mut store, 255);
    (s, store)
}

#[test]
fn loading_none_local_reassembly_rewrites_shifted_instances() {
    // A None-mode re-assembly outside apply (here a material tween refresh) must refill the
    // multimesh instances it re-slots; a stale slot would draw item 3 at item 2's transform.
    for path in ["tween"] {
        let (s, mut store) = multimesh_sampler_scene();
        let mut a = sampler_applier(LoadingPlaceholder::None);
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.list.instanced.len(), 2, "{path}");
        a.list.consumed();
        store.textures.remove(&HASH);
        assert_eq!(a.restore_unavailable(HASH), 1);
        a.refresh_tween_materials(&s, &store, &[40]);
        let xs = |a: &Applier| -> Vec<f32> { a.list.instances.iter().map(|i| i.xform[3]).collect() };
        let refreshed = xs(&a);
        a.list.consumed();
        a.reapply(&s, &store);
        assert_eq!(refreshed, xs(&a), "{path}: local re-assembly must match a reapply");
        assert_eq!(a.list.instanced.len(), 1, "{path}: only item 3 still draws");
    }
}

#[test]
fn loading_white_does_not_track_pending_bindings_or_relower_texture_upserts() {
    for sampler in [false, true] {
        let mut s = if sampler {
            sampler_scene(Some(6), false)
        } else {
            scene(false)
        };
        let store = PayloadStore::default();
        let mut a = sampler_applier(LoadingPlaceholder::White);
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.assembled_draws().len(), 2);
        assert_eq!(a.stats.relowered, 2);
        assert_eq!(a.stats.assembly_skips, 0);
        assert_eq!(a.stats.bindings, u32::from(sampler));
        assert_eq!(a.binding_refreshes, 1);
        assert_eq!(
            a.binding_pending.capacity(),
            0,
            "White must not allocate pending slots"
        );
        a.list.consumed();

        // No resident size changed. Main queues these texture dependencies for a later
        // residency pass instead of inspecting or re-lowering them now.
        for (step, diffuse) in [None, Some(5)].into_iter().enumerate() {
            s.textures
                .get_mut(&6)
                .unwrap()
                .canvas
                .as_mut()
                .unwrap()
                .diffuse = diffuse;
            a.apply(
                &s,
                &TxDelta {
                    textures_upserted: vec![6],
                    ..TxDelta::default()
                },
                &store,
            );
            assert_eq!(a.stats.relowered, 0);
            assert_eq!(a.stats.commands_replayed, 0);
            assert!(a.stats.structural);
            assert_eq!(a.stats.why, Why::MATERIAL);
            assert!(!a.stats.reassembled);
            assert_eq!(a.stats.assembly_skips, 0);
            assert_eq!(a.stats.bindings_changed, 0);
            assert_eq!(a.binding_refreshes, step as u32 + 2);
            assert_eq!(a.stats.emitted_draws, if sampler { 2 } else { 1 });
            assert_eq!(a.stats.covered_draws, u32::from(!sampler));
            assert!(a.deps.pending_tex.contains(&6));
            assert_eq!(a.binding_pending.capacity(), 0);
            a.list.consumed();
        }
        // A local no-op redraw must not refresh a White binding either.
        a.refresh_overrides(&s, &store);
        assert_eq!(
            a.binding_refreshes, 3,
            "White local redraw must not refresh bindings"
        );
        assert!(a.bindings_changed.is_empty());
        assert_eq!(a.binding_pending.capacity(), 0);

        // Exercise the rows-only path too; a clean table returns before that branch.
        override_pose(&mut a, true, 1.);
        assert_eq!(a.refresh_overrides(&s, &store), overrides::Refresh::Moved);
        assert_eq!(
            a.binding_refreshes, 3,
            "White moves must not refresh bindings"
        );
        assert!(a.bindings_changed.is_empty());
        assert_eq!(a.binding_pending.capacity(), 0);
    }
}

#[test]
fn loading_none_released_pixels_refetch_draws_nothing_until_they_return() {
    // HTTP sessions keep a released texture's metadata in the store while its pixels are fetched
    // again (context restore); None mode must treat that as pending on both white paths.
    for sampler in [false, true] {
        let s = if sampler { sampler_scene(Some(5), false) } else { scene(false) };
        let mut store = PayloadStore::default();
        pixels(&mut store, 255);
        store.textures.get_mut(&HASH).unwrap().refetchable = true;
        let mut a = sampler_applier(LoadingPlaceholder::None);
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.assembled_draws().len(), 2, "sampler={sampler}: resident draws");
        a.list.consumed();
        assert!(store.release_pixels(&HASH));
        assert!(store.textures.contains_key(&HASH) && !store.has_pixels(&HASH));
        assert_eq!(a.restore_missing(&store), vec![HASH]);
        assert_eq!(a.restore_unavailable(HASH), 1);
        a.revisit(&s, &store);
        assert_eq!(a.assembled_draws().len(), 1, "sampler={sampler}: refetch pending draws nothing");
        a.list.consumed();
        pixels(&mut store, 255);
        assert!(a.revisit(&s, &store), "sampler={sampler}: arrival revisits");
        assert_eq!(a.assembled_draws().len(), 2, "sampler={sampler}: draw returns with the pixels");
    }
}

#[test]
fn loading_none_second_id_on_released_hash_draws_nothing_until_fetched() {
    for sampler in [false, true] {
        let mut s = if sampler { sampler_scene(Some(5), false) } else { scene(false) };
        let mut store = PayloadStore::default();
        pixels(&mut store, 255);
        store.textures.get_mut(&HASH).unwrap().refetchable = true;
        let mut a = sampler_applier(LoadingPlaceholder::None);
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.assembled_draws().len(), 2);
        a.list.consumed();
        assert!(store.release_pixels(&HASH));
        // A second texture id sharing the released hash; the binding moves to it.
        let mut t8 = s.textures[&5].clone();
        t8.id = 8;
        s.textures.insert(8, t8);
        if sampler {
            s.materials.get_mut(&40).unwrap().params[0].value = ParamValue::Tex(8);
            s.materials.get_mut(&40).unwrap().version = 2;
        } else {
            s.textures.get_mut(&6).unwrap().canvas.as_mut().unwrap().diffuse = Some(8);
            s.textures.get_mut(&6).unwrap().version = 2;
        }
        let delta = TxDelta {
            textures_upserted: if sampler { vec![8] } else { vec![6, 8] },
            materials_upserted: if sampler { vec![40] } else { vec![] },
            ..TxDelta::default()
        };
        a.apply(&s, &delta, &store);
        assert!(!a.resident.contains_key(&8), "sampler={sampler}: id 8 waits for pixels");
        assert_eq!(a.assembled_draws().len(), 1, "sampler={sampler}: pending id 8 draws nothing");
    }
}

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
        pending: Default::default(),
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
                maps: None,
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
fn freeing_pending_texture_keeps_frozen_commands_until_unfreeze() {
    let store = PayloadStore::default();
    let paint = |a: &Applier| {
        a.list
            .draws
            .iter()
            .map(|draw| {
                let vertex = a.list.indices[draw.first_index as usize] as usize;
                (draw.texture, a.list.vertices[vertex].pos[0])
            })
            .collect::<Vec<_>>()
    };
    let background = (WHITE_TEXTURE, 2.);
    for host_moves in [true, false] {
        let mut s = scene(false);
        let commands = |x| {
            vec![Command::TextureRect {
                tex: Some(5),
                tile: false,
                transpose: false,
                rect: [x, 0., 8., 8.],
                modulate: [1.; 4],
            }]
        };
        s.items.get_mut(&2).unwrap().commands.list = commands(16.);
        let mut a = Applier::new(viewport());
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(paint(&a), [background]);
        a.list.consumed();
        a.set_overrides(
            &[2],
            &[
                1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 1., 1., 0., 0., 0., 0.,
            ],
        )
        .unwrap();
        a.refresh_overrides(&s, &store);

        let mut delta = TxDelta::default();
        if host_moves {
            let it = s.items.get_mut(&2).unwrap();
            it.commands.list = commands(32.);
            it.content_version += 1;
            delta.items_upserted.push(2);
            delta.items_commands.push(2);
        }
        a.apply(&s, &delta, &store);
        assert_eq!(paint(&a), [background]);
        a.list.consumed();

        let texture = s.textures.get_mut(&5).unwrap();
        texture.status = EntryStatus::Freed;
        texture.version += 1;
        let delta = TxDelta {
            textures_upserted: vec![5],
            ..TxDelta::default()
        };
        a.apply(&s, &delta, &store);
        let expected = if host_moves {
            vec![background]
        } else {
            vec![background, (WHITE_TEXTURE, 16.)]
        };
        assert_eq!(
            paint(&a),
            expected,
            "free while frozen, host_moves={host_moves}"
        );
        a.list.consumed();

        a.set_overrides(&[], &[]).unwrap();
        a.refresh_overrides(&s, &store);
        a.apply(&s, &TxDelta::default(), &store);
        let x = if host_moves { 32. } else { 16. };
        assert_eq!(paint(&a), [background, (WHITE_TEXTURE, x)]);
    }
}

#[test]
fn loading_texture_repoint_pending_to_pending_then_arrive() {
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
                        assert!(
                            incremental.items[&2].tex_draws.iter().any(|(id, _)| *id == 8),
                            "new target dependency: placeholder={placeholder:?}, proxy={proxy}, scan={scan}",
                        );
                        assert!(incremental.deps.tex[&8].contains(&2));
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
                        assert_eq!(incremental.assembled_draws()[1].texture, 8);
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

pub(in crate::apply) fn override_pose(a: &mut Applier, visible: bool, x: f32) {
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
    a.assemble(&s, &store);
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
        crate::validate::MmBufferRef { multimesh: 2, start: 32, floats: 8 },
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
fn loading_white_reuses_draws_when_texture_edits_add_no_dependency() {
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

        // Both edits keep the draw white and add no dependency to the existing lowering.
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

pub(in crate::apply) fn page_preview(a: &mut Applier, alpha: u8) {
    a.loading_previews.insert((HASH, None), std::sync::Arc::new(crate::meta::LoadingPreview {
        hash: HASH, region: None, width: 2, height: 2,
        rgba: [255, 80, 20, alpha].repeat(4),
    }));
    a.loading_preview_revision += 1;
}

#[test]
fn loading_preview_page_draws_pending_images_and_canvas_diffuse() {
    for (proxy, region) in [(false, false), (false, true), (true, false), (true, true)] {
        let mut s = scene(proxy);
        s.default_texture_filter = Filter::Nearest;
        let mut direct = s.items[&2].clone();
        direct.id = 3;
        if region {
            if let Command::TextureRectRegion { tex, .. } = &mut direct.commands.list[0] {
                *tex = Some(5);
            }
        } else {
            direct.commands.list[0] = Command::TextureRect {
                tex: Some(5), tile: false, transpose: false,
                rect: [0., 0., 64., 32.], modulate: [1.; 4],
            };
        }
        s.items.insert(3, direct);
        s.canvases.get_mut(&1).unwrap().items.push(3);
        let store = PayloadStore::default();
        let mut a = sampler_applier(LoadingPlaceholder::Preview);
        a.defer(HASH);
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.assembled_draws().len(), 1, "no preview means no fallback");
        a.list.consumed();
        page_preview(&mut a, 255);
        assert!(a.revisit(&s, &store));
        assert_eq!(a.assembled_draws().len(), 3, "preview draws direct and diffuse");
        let draws = a.assembled_draws();
        assert_eq!(draws[1].texture, draws[2].texture);
        assert_ne!(draws[1].texture, 5);
        assert_ne!(draws[1].sampler & Sampler::LINEAR, 0);
        assert_eq!(a.list.texture_sizes[&draws[1].texture], [16, 16]);
    }
}

#[test]
fn loading_preview_arrival_replacement_and_drop_invalidate_cover() {
    for deferred in [false, true] {
        for alpha in [0, 255] {
            let s = scene(false);
            let store = PayloadStore::default();
            let mut a = sampler_applier(LoadingPlaceholder::Preview);
            a.set_deferred_cover(deferred);
            a.defer(HASH);
            a.apply(&s, &full_delta(&s), &store);
            assert_eq!(a.assembled_draws().len(), 1);
            a.list.consumed();
            page_preview(&mut a, alpha);
            assert!(a.needs_revisit(&s, &store));
            assert!(a.revisit(&s, &store));
            a.settle_cover();
            assert_eq!(a.assembled_draws().len(), 2);
            assert_eq!(a.stats.covered_draws, u32::from(alpha == 255));
            assert!(a.cover_recheck());
            a.list.consumed();
            page_preview(&mut a, 255 - alpha);
            assert!(a.revisit(&s, &store));
            a.settle_cover();
            assert_eq!(a.stats.covered_draws, u32::from(alpha == 0));
            assert!(a.cover_recheck());
            a.list.consumed();
            // The wire store prunes when the last resolved name and hint leave.
            a.loading_previews.clear();
            a.loading_preview_revision += 1;
            assert!(a.revisit(&s, &store));
            a.settle_cover();
            assert!(a.preview_gpu.is_empty());
            assert_eq!(a.list.draws.len(), 1);
            assert!(a.cover_recheck());
        }
    }
}

#[test]
fn loading_preview_full_payload_wins_and_cpu_record_survives_refetch() {
    for full_first in [false, true] {
        for sampler in [false, true] {
            let s = if sampler { sampler_scene(Some(6), false) } else { scene(true) };
            let mut store = PayloadStore::default();
            let mut a = sampler_applier(LoadingPlaceholder::Preview);
            if full_first { pixels(&mut store, 255); } else { a.defer(HASH); }
            a.apply(&s, &full_delta(&s), &store);
            a.list.consumed();
            page_preview(&mut a, 255);
            a.revisit(&s, &store);
            assert_eq!(a.preview_gpu.len(), usize::from(!full_first));
            if !full_first {
                a.list.consumed();
                pixels(&mut store, 255);
                assert!(a.revisit(&s, &store));
            }
            assert!(a.preview_gpu.is_empty(), "full upload frees preview GPU texture");
            assert!(a.loading_preview(&HASH).is_some(), "CPU preview stays while named");
            let draw = a.assembled_draws().last().unwrap();
            let texture = if sampler { a.list.bindings[0].samplers[0].texture } else { draw.texture };
            assert_eq!(texture, 5, "full_first={full_first} sampler={sampler}");
            a.list.consumed();
            store.textures.get_mut(&HASH).unwrap().refetchable = true;
            assert!(store.release_pixels(&HASH));
            assert_eq!(a.restore_unavailable(HASH), 1);
            assert!(a.revisit(&s, &store));
            assert_eq!(a.assembled_draws().len(), 2);
            assert_eq!(a.preview_gpu.len(), 1, "refetch reuses CPU preview");
            a.list.consumed();
            a.context_restored(&store);
            assert!(a.list.texture_ops.iter().any(|op| op.id() == a.preview_gpu[&(HASH, None, [16, 16])].id));
        }
    }
}

#[test]
fn loading_preview_samplers_resolve_diffuse_and_proxy_and_keep_hint_defaults() {
    for shader_default in [false, true] {
        for wire in [5, 6, 7] {
            let mut s = sampler_scene(Some(wire), shader_default);
            let mut proxy = s.textures[&5].clone();
            proxy.id = 7;
            proxy.kind = TextureKind::Proxy;
            proxy.hash = None;
            proxy.target = Some(5);
            s.textures.insert(7, proxy);
            s.textures.get_mut(&6).unwrap().canvas.as_mut().unwrap().diffuse = Some(7);
            let store = PayloadStore::default();
            let mut a = sampler_applier(LoadingPlaceholder::Preview);
            a.defer(HASH);
            a.apply(&s, &full_delta(&s), &store);
            assert_eq!(a.assembled_draws().len(), 1);
            a.list.consumed();
            page_preview(&mut a, 0);
            assert!(a.revisit(&s, &store));
            assert_eq!(a.assembled_draws().len(), 2);
            let sampler = &a.list.bindings[0].samplers[0];
            assert_eq!(sampler.texture, a.preview_gpu[&(HASH, None, [16, 16])].id);
            assert_ne!(sampler.sampler & Sampler::LINEAR, 0);
        }
    }
    let s = sampler_scene(None, false);
    let store = PayloadStore::default();
    let mut a = sampler_applier(LoadingPlaceholder::Preview);
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.assembled_draws().len(), 2);
    assert_eq!(a.list.bindings[0].samplers[0].texture, gsw_canvas_draw_list::BLACK_TEXTURE);
}

#[test]
fn loading_preview_multimesh_arrival_and_local_redraw_rewrite_instances() {
    for sampler in [false, true] {
        let (mut s, mut store) = multimesh_sampler_scene();
        if !sampler {
            s.items.get_mut(&2).unwrap().material = None;
            s.items.get_mut(&2).unwrap().commands.list[0] = Command::Multimesh { multimesh: 1, tex: Some(6) };
        }
        store.textures.remove(&HASH);
        let mut a = sampler_applier(LoadingPlaceholder::Preview);
        a.defer(HASH);
        a.apply(&s, &full_delta(&s), &store);
        assert_eq!(a.list.instanced.len(), 1);
        a.list.consumed();
        page_preview(&mut a, 255);
        assert!(a.revisit(&s, &store));
        assert_eq!(a.list.instanced.len(), 2);
        assert_eq!(a.list.instances.iter().map(|i| i.xform[3]).collect::<Vec<_>>(), [10., 100.]);
        a.list.consumed();
        override_pose(&mut a, false, 0.);
        a.refresh_overrides(&s, &store);
        assert_eq!(a.list.instanced.len(), 1);
        a.list.consumed();
        override_pose(&mut a, true, 0.);
        a.refresh_overrides(&s, &store);
        assert_eq!(a.list.instanced.len(), 2);
        a.refresh_tween_materials(&s, &store, &[40]);
        assert_eq!(a.list.instances.iter().map(|i| i.xform[3]).collect::<Vec<_>>(), [10., 100.]);
    }
}

#[test]
fn loading_preview_does_not_change_white_or_none_output() {
    let s = scene(true);
    let store = PayloadStore::default();
    for mode in [LoadingPlaceholder::White, LoadingPlaceholder::None] {
        let mut baseline = sampler_applier(mode);
        baseline.defer(HASH);
        baseline.apply(&s, &full_delta(&s), &store);
        let mut previews = sampler_applier(mode);
        previews.defer(HASH);
        page_preview(&mut previews, 255);
        previews.apply(&s, &full_delta(&s), &store);
        assert_eq!(baseline.paint_digest(), previews.paint_digest());
        assert_eq!(format!("{:?}", baseline.list), format!("{:?}", previews.list));
        assert!(previews.preview_gpu.is_empty());
    }
}

#[test]
fn loading_preview_shared_hash_keeps_each_entries_logical_pixel_size() {
    let mut s = scene(false);
    let mut image = s.textures[&5].clone();
    image.id = 8;
    image.size_override = Some([32, 64]);
    s.textures.insert(8, image);
    let mut other = s.items[&2].clone();
    other.id = 3;
    other.draw_index = 3;
    other.commands.list = vec![Command::TextureRect {
        tex: Some(8), tile: false, transpose: false,
        rect: [0., 0., 64., 32.], modulate: [1.; 4],
    }];
    s.items.insert(3, other);
    s.canvases.get_mut(&1).unwrap().items.push(3);
    let store = PayloadStore::default();
    let mut a = sampler_applier(LoadingPlaceholder::Preview);
    a.defer(HASH);
    page_preview(&mut a, 255);
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.loading_previews.len(), 1, "CPU pixels shared");
    assert_eq!(a.preview_gpu.len(), 2, "one GPU logical size per entry");
    for id in [2, 3] {
        let uv: Vec<_> = a.items[&id].lowered.verts.iter().map(|v| v.uv).collect();
        let expected = [[0., 0.], [0., 1.], [1., 1.], [1., 0.]];
        assert_eq!(uv, expected, "page keeps normalized UVs for entry {id}");
    }
    let draws = a.assembled_draws();
    assert_eq!(draws.len(), 3);
    assert_ne!(draws[1].texture, draws[2].texture);
    assert_eq!(a.list.texture_pixel_size(draws[1].texture), [1. / 16., 1. / 16.]);
    assert_eq!(a.list.texture_pixel_size(draws[2].texture), [1. / 32., 1. / 64.]);
}

#[test]
fn loading_preview_cover_includes_the_linear_filter_footprint() {
    let mut s = scene(false);
    // This quad maps the entire destination into the center of a two-texel preview.
    // Its first texel alone is opaque, but every covered sample also touches the second.
    if let Command::TextureRectRegion { src, .. } = &mut s.items.get_mut(&2).unwrap().commands.list[0] {
        *src = [6., 0., 4., 16.];
    }
    let store = PayloadStore::default();
    let mut a = sampler_applier(LoadingPlaceholder::Preview);
    a.defer(HASH);
    a.loading_previews.insert((HASH, None), std::sync::Arc::new(crate::meta::LoadingPreview {
        hash: HASH, region: None, width: 2, height: 1,
        rgba: vec![255, 255, 255, 255, 255, 255, 255, 0],
    }));
    a.loading_preview_revision += 1;
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.assembled_draws().len(), 2);
    assert_eq!(a.stats.covered_draws, 0);
    assert!(a.cover_recheck());
}

fn region_preview(a: &mut Applier, key: crate::meta::PreviewRegion) {
    a.loading_previews.insert((HASH, Some(key)), std::sync::Arc::new(crate::meta::LoadingPreview {
        hash: HASH, region: Some(key), width: 2, height: 2, rgba: vec![255; 16],
    }));
    a.loading_preview_revision += 1;
}

#[test]
fn loading_preview_regions_remap_fractional_flipped_and_edge_sources() {
    for (src, transpose, key) in [
        ([2.25, 3.5, 5.5, 6.25], false, [2, 3, 6, 7]),
        ([2.25, 3.5, -5.5, -6.25], false, [2, 3, 6, 7]),
        ([2.25, 3.5, -5.5, 6.25], true, [2, 3, 6, 7]),
        ([-1.5, 14.5, 5., 4.], false, [0, 14, 4, 2]),
    ] {
        for clip_uv in [false, true] {
            let mut s = scene(true);
            if let Command::TextureRectRegion { src: source, transpose: tr, clip_uv: clip, .. } = &mut s.items.get_mut(&2).unwrap().commands.list[0] {
                *source = src; *tr = transpose; *clip = clip_uv;
            }
            let mut full = PayloadStore::default();
            pixels(&mut full, 255);
            let mut reference = sampler_applier(LoadingPlaceholder::White);
            reference.apply(&s, &full_delta(&s), &full);
            let original = reference.items[&2].lowered.verts.clone();
            let mut a = sampler_applier(LoadingPlaceholder::Preview);
            a.defer(HASH);
            region_preview(&mut a, key);
            a.apply(&s, &full_delta(&s), &PayloadStore::default());
            let actual = &a.items[&2].lowered.verts;
            assert_eq!(actual.len(), original.len(), "{src:?}");
            assert!(!actual.is_empty());
            for (v, baseline) in actual.iter().zip(&original) {
                assert_eq!(v.pos, baseline.pos);
                let expected = [(baseline.uv[0] * 16. - key[0] as f32) / key[2] as f32,
                    (baseline.uv[1] * 16. - key[1] as f32) / key[3] as f32];
                assert_eq!(v.uv, expected, "{src:?}");
            }
            assert!(matches!(a.items[&2].lowered.draws[0].tex, TexRef::Preview { .. }));
        }
    }
}

#[test]
fn loading_preview_region_page_arrival_orders_and_drop_fallback() {
    for region_first in [false, true] {
        let mut s = scene(false);
        if let Command::TextureRectRegion { src, .. } = &mut s.items.get_mut(&2).unwrap().commands.list[0] { *src = [4., 4., 8., 8.]; }
        let empty = PayloadStore::default();
        let mut a = sampler_applier(LoadingPlaceholder::Preview);
        a.defer(HASH);
        a.apply(&s, &full_delta(&s), &empty);
        assert!(a.items[&2].lowered.draws.is_empty());
        if region_first { region_preview(&mut a, [4,4,8,8]); } else { page_preview(&mut a, 255); }
        assert!(a.revisit(&s, &empty));
        if region_first { page_preview(&mut a, 255); } else { region_preview(&mut a, [4,4,8,8]); }
        assert!(a.revisit(&s, &empty));
        assert_eq!(a.items[&2].lowered.verts[0].uv, [0.,0.]);
        assert!(matches!(a.items[&2].lowered.draws[0].tex, TexRef::Preview { .. }));
        a.loading_previews.remove(&(HASH, Some([4,4,8,8])));
        a.loading_preview_revision += 1;
        assert!(a.revisit(&s, &empty));
        assert_eq!(a.items[&2].lowered.verts[0].uv, [0.25,0.25]);
        assert_eq!(a.items[&2].lowered.draws[0].tex, TexRef::Wire(6));
        a.loading_previews.clear(); a.loading_preview_revision += 1;
        assert!(a.revisit(&s, &empty));
        assert!(a.items[&2].lowered.draws.is_empty());
    }
}

#[test]
fn loading_preview_nine_patch_remaps_each_cell_and_prefers_full_pixels() {
    use crate::state::Axis;
    for source in [[2.5, 3.5, 8., 8.], [10.5, 11.5, -8., -8.]] {
        let mut s = scene(false);
        s.items.get_mut(&2).unwrap().commands.list = vec![Command::NinePatch {
            tex: Some(6), rect: [0.,0.,64.,32.], source, margins: [2.;4],
            x_axis: Axis::Tile, y_axis: Axis::TileFit, draw_center: true, modulate:[1.;4],
        }];
        let mut full = PayloadStore::default(); pixels(&mut full,255);
        let mut baseline = sampler_applier(LoadingPlaceholder::White);
        baseline.apply(&s,&full_delta(&s),&full);
        let original = baseline.items[&2].lowered.verts.clone();
        let key = crate::meta::preview_region_key([source[0] as f64,source[1] as f64,
            (source[0]+source[2]) as f64,(source[1]+source[3]) as f64],[16,16]).unwrap();
        let mut a = sampler_applier(LoadingPlaceholder::Preview);a.defer(HASH);
        region_preview(&mut a,key);
        a.apply(&s,&full_delta(&s),&PayloadStore::default());
        assert_eq!(a.items[&2].lowered.verts.len(),original.len());
        for (v, old) in a.items[&2].lowered.verts.iter().zip(&original) {
            assert_eq!(v.uv, [(old.uv[0]*16.-key[0] as f32)/key[2] as f32,
                (old.uv[1]*16.-key[1] as f32)/key[3] as f32]);
        }
        assert!(a.revisit(&s,&full));
        assert_eq!(a.items[&2].lowered.verts,original);
        assert_eq!(a.items[&2].lowered.draws[0].tex,TexRef::Wire(6));
    }
}

#[test]
fn loading_preview_region_outside_entry_logical_size_uses_page() {
    let mut s = scene(false);
    s.textures.get_mut(&5).unwrap().size_override = Some([8,8]);
    if let Command::TextureRectRegion { src, .. } = &mut s.items.get_mut(&2).unwrap().commands.list[0] { *src = [4.,4.,8.,8.]; }
    let mut a = sampler_applier(LoadingPlaceholder::Preview);a.defer(HASH);
    page_preview(&mut a,255);region_preview(&mut a,[4,4,8,8]);
    a.apply(&s,&full_delta(&s),&PayloadStore::default());
    assert_eq!(a.preview_gpu.len(),1);
    assert_eq!(a.items[&2].lowered.draws[0].tex,TexRef::Wire(6));
    assert_eq!(a.items[&2].lowered.verts[0].uv,[0.5,0.5]);
}

#[test]
fn loading_preview_region_cover_follows_region_then_page_then_full_pixels() {
    let mut s = scene(false);
    if let Command::TextureRectRegion { src, .. } = &mut s.items.get_mut(&2).unwrap().commands.list[0] {
        *src = [4., 4., 8., 8.];
    }
    let mut store = PayloadStore::default();
    let mut a = sampler_applier(LoadingPlaceholder::Preview);
    a.defer(HASH);
    page_preview(&mut a, 255);
    region_preview(&mut a, [4, 4, 8, 8]);
    let preview = std::sync::Arc::make_mut(
        a.loading_previews.get_mut(&(HASH, Some([4, 4, 8, 8]))).unwrap(),
    );
    for pixel in preview.rgba.chunks_exact_mut(4) {
        pixel[3] = 0;
    }
    a.apply(&s, &full_delta(&s), &store);
    assert_eq!(a.stats.covered_draws, 0, "transparent region beats opaque page");
    assert!(a.cover_recheck());
    a.list.consumed();
    a.loading_previews.remove(&(HASH, Some([4, 4, 8, 8])));
    a.loading_preview_revision += 1;
    assert!(a.revisit(&s, &store));
    assert_eq!(a.stats.covered_draws, 1, "page opacity applies after region drops");
    assert!(a.cover_recheck());
    a.list.consumed();
    pixels(&mut store, 0);
    assert!(a.revisit(&s, &store));
    assert_eq!(a.stats.covered_draws, 0, "full pixels replace advisory opacity");
    assert!(a.cover_recheck());
}

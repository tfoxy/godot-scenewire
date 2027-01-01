//! Planner unit tests.

use super::*;

pub(super) fn emitter() -> Particles {
    Particles {
        id: 1,
        origin: Origin::Created,
        status: EntryStatus::Ok,
        reason: None,
        version: 1,
        mode: ParticlesMode::D2,
        emitting: true,
        amount: 8,
        one_shot: false,
        fixed_fps: 30,
        interpolate: true,
        fractional_delta: true,
        local: true,
        draw_order: ParticlesDrawOrder::Index,
        transform_align: ParticlesTransformAlign::Disabled,
        trails: false,
        trail_poses: 0,
        seed: 1,
        restarts: 0,
        emits: 0,
        process_requests: 0,
        process_material: None,
        draw_passes: vec![],
        subemitter: None,
        floats: Some(ParticleFloats {
            amount_ratio: 1.0,
            lifetime: 1.0,
            pre_process_time: 0.0,
            explosiveness: 0.0,
            randomness: 0.0,
            speed_scale: 1.0,
            collision_base_size: 1.0,
            trail_length: 0.0,
            interp_to_end: 0.0,
            request_process_time: 0.0,
            custom_aabb: [0.0; 6],
            emission_transform: [0.0; 12],
            emitter_velocity: [0.0; 3],
            trail_poses: vec![],
        }),
    }
}

#[test]
fn particle_trails_skip_invalid_lengths_and_keep_state_baseline() {
    // Each row is (trails enabled, length, emitted calls, skipped calls).
    let cases: &[&[(bool, f32, usize, i64)]] = &[
        &[(false, 0.0, 0, 1), (false, 0.0, 0, 0), (false, 0.3, 1, 0)],
        &[(false, 0.3, 1, 0)],
        &[(true, 0.0, 0, 1), (true, 0.3, 1, 0), (false, 0.3, 1, 0)],
        &[(true, 0.3, 1, 0), (true, 0.0, 0, 1), (true, 0.3, 1, 0)],
        &[(false, 0.00998, 0, 1), (false, 0.01 - 1e-5, 1, 0)],
    ];
    for steps in cases {
        let mut planner = Planner::new();
        let mut state = ResolvedState::empty(render_stream_core::wire::LATEST);
        state.particles.insert(1, emitter());
        let payloads = Payloads {
            provided: &HashMap::new(),
            library: &HashMap::new(),
            dynamic: &DynamicMeshes::default(),
            multimeshes: &MmStore::default(),
            particle_emits: &[],
        };
        for &(trails, length, emitted, skipped) in *steps {
            let e = state.particles.get_mut(&1).unwrap();
            e.trails = trails;
            e.floats.as_mut().unwrap().trail_length = length;
            let mut ops = OpBuf::default();
            let mut counters = Counters::default();
            planner.apply_particles(
                &state,
                &payloads,
                &mut ops,
                &mut counters,
                &BTreeSet::from([1]),
            );
            let expected = [
                Op::ParticlesSetTrails as u32,
                RidRef::Particles(planner.particles[&1].handle).word(),
                trails as u32,
                length.to_bits(),
            ];
            let calls: Vec<_> = ops
                .words
                .windows(4)
                .filter(|w| w[..2] == expected[..2])
                .collect();
            assert_eq!(
                calls.len(),
                emitted,
                "trails={trails}, length={length}, steps={steps:?}",
            );
            if emitted == 1 {
                assert_eq!(calls[0], expected);
            }
            assert_eq!(counters.pt_trails_skipped, skipped);
            let last = planner.particles[&1].last.as_ref().unwrap();
            assert_eq!(last.trails, trails);
            assert_eq!(last.floats.as_ref().unwrap().trail_length, length);
        }
    }
}

mod awaited_astc {
    use super::*;
    use render_stream_core::validate::MmBufferRef;
    use render_stream_core as fixture_core;
    // The shared fixture file is used in part and owned by rs-core.
    #[allow(dead_code, unused_imports, clippy::unnecessary_cast)]
    mod fixture {
        use super::*;
        include!("../../../rs-core/src/apply/ablation_fixture.rs");
        pub fn scene(cmds: Commands) -> ResolvedState {
            state_with(vec![item(10, ON_ROOT, cmds)])
        }

        /// Item 1 draws mesh 1 through a multimesh and item 2 draws it directly.
        pub fn meshes() -> ResolvedState {
            let mut st = clipped_multimesh().0;
            st.items.get_mut(&2).unwrap().commands.list = vec![Command::Mesh {
                mesh: 1,
                tex: None,
                transform: [1., 0., 0., 1., 0., 0.],
                modulate: [1.; 4],
            }];
            st
        }

        pub fn background() -> ResolvedState {
            let rect = rect_cmds([0., 0., 8., 8.], [1.; 4]);
            let mut parent = item(5, ON_ROOT, Commands::default());
            parent.children = vec![10];
            let child = |id, parent| {
                item(
                    id,
                    Parent {
                        kind: ParentKind::Item,
                        id: parent,
                    },
                    rect.clone(),
                )
            };
            let mut root = child(10, 5);
            root.behind = true;
            root.children = vec![11];
            let mut st = state_with(vec![parent, root, child(11, 10), item(20, ON_ROOT, rect)]);
            let (materials, _, _) = synthetic();
            st.shaders = materials.shaders;
            // Keep shader payloads distinct from the mock image variants.
            for id in [1, 2] {
                let shader = st.shaders.get_mut(&id).unwrap();
                shader.hash = None;
                shader.source = None;
            }
            st.materials = materials.materials;
            st
        }
    }

    const DECODED: Hash = Hash([1; 32]);
    const ASTC: Hash = Hash([2; 32]);

    fn grt1(format: &str, data: &[u8]) -> Vec<u8> {
        grt1_sized(format, 8, data)
    }

    fn grt1_sized(format: &str, side: u32, data: &[u8]) -> Vec<u8> {
        image_body(format, side, side, false, data)
    }

    fn image_body(format: &str, w: u32, h: u32, mips: bool, data: &[u8]) -> Vec<u8> {
        let meta = format!(
            r#"{{"type":"texture-2d","format":"{format}","width":{w},"height":{h},"mipmaps":{mips},"data_bytes":{}}}"#,
            data.len()
        );
        let mut out = payload::GRT1_MAGIC.to_vec();
        out.extend((meta.len() as u32).to_le_bytes());
        out.extend(meta.as_bytes());
        out.extend((data.len() as u32).to_le_bytes());
        out.extend(data);
        out
    }

    fn texture(id: Id) -> Texture {
        Texture {
            id,
            origin: Origin::Created,
            adopted_content: None,
            kind: TextureKind::Image,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            hash: Some(DECODED),
            format: Some("RGBA8".into()),
            source_format: None,
            width: 8,
            height: 8,
            mipmaps: false,
            payload_bytes: 256,
            variants: vec![],
            pending: Default::default(),
            size_override: None,
            viewport: None,
            target: None,
            canvas: None,
        }
    }

    /// One item drawing texture 5, directly or through CanvasTexture 6.
    fn scene(through_canvas: bool) -> ResolvedState {
        let mut st = fixture::scene(Commands {
            list: vec![Command::TextureRect {
                tex: Some(if through_canvas { 6 } else { 5 }),
                tile: false,
                transpose: false,
                rect: [0.0, 0.0, 8.0, 8.0],
                modulate: [1.0; 4],
            }],
            ..Commands::default()
        });
        st.textures.insert(5, texture(5));
        if through_canvas {
            let mut t = texture(6);
            t.kind = TextureKind::Canvas;
            (t.hash, t.format) = (None, None);
            t.canvas = Some(CanvasTexture {
                diffuse: Some(5),
                filter: Filter::Default,
                repeat: Repeat::Default,
                maps: None,
            });
            st.textures.insert(6, t);
        }
        st
    }

    fn settle(st: &mut ResolvedState) {
        settle_id(st, 5);
    }

    fn settle_id(st: &mut ResolvedState, id: Id) {
        let t = st.textures.get_mut(&id).unwrap();
        t.pending = PendingVariants::NONE;
        t.variants.push(TextureVariant {
            encoding: VariantEncoding::Astc,
            opacity: None,
            hash: ASTC,
            payload_bytes: grt1("ASTC_4x4", &[0; 64]).len() as i64,
            format: Some("ASTC_4x4".into()),
            params: Some("astcenc-5.3.0/4x4/ldr-linear/fastest".into()),
        });
    }

    fn planner(upgrade: bool) -> Planner {
        let mut p = Planner::new();
        p.delivery = DeliveryPrefs::parse("block,astc,decoded", "etc2,astc").unwrap();
        p.delivery.upgrade = upgrade;
        p
    }

    /// The hashes `needed` names, the texture draws emitted, and the unsupported commands.
    fn apply(p: &mut Planner, st: &ResolvedState) -> (Vec<Hash>, usize, bool) {
        let (needed, ops, reported) = apply_ops(p, st);
        (needed, draws(p, &ops), reported)
    }

    fn draws(p: &Planner, ops: &OpBuf) -> usize {
        let item = RidRef::Item(p.items[&10].handle).word();
        ops.words
            .windows(2)
            .filter(|w| *w == [Op::AddTextureRect as u32, item])
            .count()
    }

    fn apply_ops(p: &mut Planner, st: &ResolvedState) -> (Vec<Hash>, OpBuf, bool) {
        if p.items.is_empty() {
            p.touched.items.extend(st.items.keys());
            p.touched.canvases.insert(1);
        }
        p.touched.textures.extend(st.textures.keys());
        let needed = p.needed(st).hashes;
        let provided = HashMap::from([
            (DECODED, grt1("RGBA8", &[255; 256])),
            (ASTC, grt1("ASTC_4x4", &[0; 64])),
        ]);
        let payloads = Payloads {
            provided: &provided,
            library: &HashMap::new(),
            dynamic: &DynamicMeshes::default(),
            multimeshes: &MmStore::default(),
            particle_emits: &[],
        };
        let mut ops = OpBuf::default();
        let mut stats = Vt::default();
        p.apply(st, &payloads, &mut ops, &mut stats).unwrap();
        let reported = |s: &str| stats.out.windows(s.len()).any(|w| w == s.as_bytes());
        (needed, ops, reported("unsupported-texture") || reported(TEXTURE_AWAITED))
    }

    #[test]
    fn static_background_waits_for_a_channel_and_refreshes_on_late_arrival() {
        use render_stream_core::apply::static_cache::STATIC_DEFER_FRAMES;
        for through_canvas in [false, true] {
            let mut st = scene(through_canvas);
            st.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
            let mut p = planner(false);
            p.enable_test_background();
            let mut ops = OpBuf::default();
            assert_eq!(apply(&mut p, &st), (vec![], 0, false));
            for _ in 0..STATIC_DEFER_FRAMES {
                p.plan_background(&st, &mut ops);
                assert!(ops.words.is_empty());
            }
            p.plan_background(&st, &mut ops);
            let first = p.pending_ticket().unwrap();
            assert!(p.report_background(first, true, &mut ops));
            assert_eq!(ops.words, [ops::BackgroundOp::Show as u32]);

            // Only the texture changed. Its first drawable payload must
            // refresh the image even after the defer limit expired.
            settle(&mut st);
            assert_eq!(apply(&mut p, &st), (vec![ASTC], 1, false));
            ops.clear();
            p.plan_background(&st, &mut ops);
            let refresh = p.pending_ticket().expect("late payload must start a refresh");
            assert!(!ops.words.contains(&(ops::BackgroundOp::Release as u32)));
            let stats: serde_json::Value =
                serde_json::from_str(&p.background.as_ref().unwrap().stats()).unwrap();
            assert_eq!(stats["roots"][0]["last_invalidation"]["reason"], "Payload");
            let handle = p.textures[&5].handle;
            ops.clear();
            assert_eq!(p.uploads_failed(&st, &[(handle, true)], &mut ops), [ASTC]);
            assert_eq!(ops.words.first(), Some(&(ops::BackgroundOp::Cancel as u32)));
            assert!(!p.report_background(refresh, true, &mut ops));
            assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
            ops.clear();
            p.plan_background(&st, &mut ops);
            let fallback = p.pending_ticket().unwrap();
            assert!(p.report_background(fallback, true, &mut ops));
            ops.clear();
            p.plan_background(&st, &mut ops);
            assert!(ops.words.is_empty());
        }
    }

    #[test]
    fn static_background_refused_refresh_waits_for_decoded_fallback() {
        use ops::BackgroundOp;
        for gone in [true, false] {
            let mut st = scene(false);
            let mut p = planner(true);
            p.enable_test_background();
            let mut ops = OpBuf::default();
            assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
            p.plan_background(&st, &mut ops);
            assert!(p.report_background(p.pending_ticket().unwrap(), true, &mut ops));
            assert_eq!(ops.words, [BackgroundOp::Show as u32]);

            st.textures.get_mut(&5).unwrap().version += 1;
            settle(&mut st);
            assert_eq!(apply(&mut p, &st).0, [ASTC]);
            ops.clear();
            p.plan_background(&st, &mut ops);
            let refresh = p.pending_ticket().unwrap();
            assert!(!ops.words.contains(&(BackgroundOp::Release as u32)));
            let handle = p.textures[&5].handle;
            ops.clear();
            assert_eq!(p.uploads_failed(&st, &[(handle, gone)], &mut ops), [ASTC]);
            assert!(!ops.words.contains(&(BackgroundOp::Release as u32)));
            assert!(!ops.words.contains(&(BackgroundOp::Show as u32)));
            assert_eq!(ops.words.first(), Some(&(BackgroundOp::Cancel as u32)));
            assert_eq!(p.private_root(), Some(10));
            assert_eq!(p.pending_ticket(), None);
            assert!(!p.report_background(refresh, true, &mut ops));
            if gone {
                ops.clear();
                p.plan_background(&st, &mut ops);
                assert!(ops.words.is_empty());
            }

            assert_eq!(apply(&mut p, &st).0, [DECODED]);
            ops.clear();
            p.plan_background(&st, &mut ops);
            let bakes = ops
                .words
                .iter()
                .filter(|&&w| w == BackgroundOp::Bake as u32);
            assert_eq!(bakes.count(), 1);
            assert!(!ops.words.contains(&(BackgroundOp::Release as u32)));
            let fallback = p.pending_ticket().unwrap();
            assert_ne!(fallback, refresh);
            assert!(p.report_background(fallback, true, &mut ops));
            assert_eq!(ops.words, [BackgroundOp::Show as u32]);
            ops.clear();
            p.plan_background(&st, &mut ops);
            assert!(ops.words.is_empty());
        }
    }

    #[test]
    fn static_background_refused_first_upload_releases_to_live() {
        let mut st = scene(false);
        settle(&mut st);
        let mut p = planner(false);
        p.enable_test_background();
        apply(&mut p, &st);
        let mut ops = OpBuf::default();
        p.plan_background(&st, &mut ops);
        let first = p.pending_ticket().unwrap();
        let handle = p.textures[&5].handle;
        ops.clear();
        assert_eq!(p.uploads_failed(&st, &[(handle, true)], &mut ops), [ASTC]);
        assert!(ops.words.contains(&(ops::BackgroundOp::Release as u32)));
        assert_eq!(p.private_root(), None);
        assert!(!p.report_background(first, true, &mut ops));
    }

    #[test]
    fn static_background_deferred_refresh_keeps_the_previous_image() {
        let mut st = scene(false);
        let mut p = planner(false);
        p.enable_test_background();
        let mut ops = OpBuf::default();
        assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
        p.plan_background(&st, &mut ops);
        let first = p.pending_ticket().unwrap();
        assert!(p.report_background(first, true, &mut ops));
        let t = st.textures.get_mut(&5).unwrap();
        (t.version, t.hash, t.pending) = (2, Some(Hash([3; 32])), PendingVariants::ASTC);
        assert_eq!(apply(&mut p, &st), (vec![], 0, false));
        // An inherited edit requires a refresh even while a payload is absent.
        st.canvases.get_mut(&1).unwrap().modulate[0] = 0.5;
        p.touched.canvases.insert(1);
        apply(&mut p, &st);
        ops.clear();
        for _ in 0..=render_stream_core::apply::static_cache::STATIC_DEFER_FRAMES {
            p.plan_background(&st, &mut ops);
            assert!(ops.words.is_empty());
            assert!(p.pending_ticket().is_none());
        }
        settle(&mut st);
        assert_eq!(apply(&mut p, &st), (vec![ASTC], 1, false));
        p.plan_background(&st, &mut ops);
        let refresh = p.pending_ticket().unwrap();
        assert!(!ops.words.contains(&(ops::BackgroundOp::Release as u32)));
        assert!(p.report_background(refresh, true, &mut ops));
        assert_eq!(ops.words, [ops::BackgroundOp::Show as u32]);
        ops.clear();
        p.plan_background(&st, &mut ops);
        assert!(ops.words.is_empty());
    }

    fn check_shown_boundary(refused: bool, copy: bool) {
        use ops::BackgroundOp;
        let mut st = fixture::background();
        let mut p = planner(true);
        p.enable_test_background();
        let old = st.items.get_mut(&11).unwrap();
        old.z_index = 2;
        if copy {
            old.copy_to_backbuffer = Some([0.; 4]);
        }
        st.items.get_mut(&20).unwrap().z_index = 3;
        let mut ops = OpBuf::default();
        apply(&mut p, &st);
        p.plan_background(&st, &mut ops);
        assert!(p.report_background(p.pending_ticket().unwrap(), true, &mut ops));

        let mut child = st.items.remove(&11).unwrap();
        child.id = 12;
        child.z_index = 0;
        child.copy_to_backbuffer = None;
        child.commands = scene(false).items.remove(&10).unwrap().commands;
        st.items.insert(12, child);
        st.items.get_mut(&10).unwrap().children = vec![12];
        st.textures.insert(5, texture(5));
        if refused {
            settle(&mut st);
        } else {
            st.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
        }
        p.full_scan = true;
        apply(&mut p, &st);
        ops.clear();
        p.plan_background(&st, &mut ops);
        if refused {
            assert!(p.pending_ticket().is_some());
            let handle = p.textures[&5].handle;
            ops.clear();
            assert_eq!(p.uploads_failed(&st, &[(handle, true)], &mut ops), [ASTC]);
            assert_eq!(ops.words.first(), Some(&(BackgroundOp::Cancel as u32)));
        }
        assert_eq!(p.pending_ticket(), None);
        assert_eq!(p.private_root(), Some(10));
        let foreground = st.items.get_mut(&20).unwrap();
        if copy {
            foreground.material = Some(2);
        } else {
            foreground.z_index = 1;
        }
        ops.clear();
        p.plan_background(&st, &mut ops);
        assert!(ops.words.contains(&(BackgroundOp::Release as u32)));
        assert_eq!(p.private_root(), None);
    }

    #[test]
    fn static_background_wait_keeps_shown_z_boundary() {
        check_shown_boundary(false, false);
    }

    #[test]
    fn static_background_refused_upload_keeps_shown_z_boundary() {
        check_shown_boundary(true, false);
    }

    #[test]
    fn static_background_wait_keeps_shown_copy_boundary() {
        check_shown_boundary(false, true);
    }

    fn ancestor_texture(inherit: bool, parent_inherits: bool) -> ResolvedState {
        let mut st = fixture::background();
        st.textures.insert(5, texture(5));
        if inherit {
            let parent = st.items.get_mut(&5).unwrap();
            parent.material = Some(1);
            parent.use_parent_material = parent_inherits;
            st.items.get_mut(&10).unwrap().use_parent_material = true;
            st.materials.get_mut(&1).unwrap().params.push(Param {
                name: "transitionTex".into(),
                ty: VariantType::Rid,
                value: ParamValue::Tex(5),
            });
        } else {
            st.items.get_mut(&5).unwrap().commands =
                scene(false).items.remove(&10).unwrap().commands;
        }
        st
    }

    fn check_ancestor_texture(inherit: bool, parent_inherits: bool) {
        let mut st = ancestor_texture(inherit, parent_inherits);
        let mut p = planner(true);
        p.enable_test_background();
        let mut ops = OpBuf::default();
        assert_eq!(apply(&mut p, &st).0, [DECODED]);
        p.plan_background(&st, &mut ops);
        assert!(p.report_background(p.pending_ticket().unwrap(), true, &mut ops));
        st.textures.get_mut(&5).unwrap().version += 1;
        settle(&mut st);
        assert_eq!(apply(&mut p, &st).0, [ASTC]);
        ops.clear();
        p.plan_background(&st, &mut ops);
        assert_eq!(p.pending_ticket().is_some(), inherit);
        assert_eq!(p.private_root(), Some(10));
    }

    #[test]
    fn static_background_ignores_ancestor_draw_texture() {
        check_ancestor_texture(false, false);
    }

    #[test]
    fn static_background_tracks_inherited_material_texture_without_canvas2d() {
        check_ancestor_texture(true, false);
        check_ancestor_texture(true, true);
    }

    #[test]
    fn static_background_waits_for_inherited_material_at_canvas() {
        let mut st = ancestor_texture(true, true);
        st.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
        let mut p = planner(false);
        p.enable_test_background();
        let mut ops = OpBuf::default();
        assert!(apply(&mut p, &st).0.is_empty());
        p.plan_background(&st, &mut ops);
        assert!(p.pending_ticket().is_none());
        assert!(ops.words.is_empty());

        settle(&mut st);
        assert_eq!(apply(&mut p, &st).0, [ASTC]);
        p.plan_background(&st, &mut ops);
        assert!(p.pending_ticket().is_some());
    }

    #[test]
    fn an_awaited_image_is_loading_and_its_variant_uploads_once() {
        for through_canvas in [false, true] {
            for upgrade in [false, true] {
                let mut st = scene(through_canvas);
                st.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
                let mut p = planner(upgrade);
                assert_eq!(apply(&mut p, &st), (vec![], 0, false));
                assert!(!p.textures.contains_key(&5));
                settle(&mut st);
                // No item entry changed: the upload itself replays the draw.
                assert_eq!(apply(&mut p, &st), (vec![ASTC], 1, false), "canvas {through_canvas}");
                assert_eq!(p.textures[&5].hash, Some(ASTC));
                assert_eq!(apply(&mut p, &st), (vec![], 0, false));
            }
        }
    }

    #[test]
    fn a_resident_payload_of_the_same_version_stays_while_awaited() {
        for upgrade in [false, true] {
            let mut st = scene(false);
            let mut p = planner(upgrade);
            assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
            let handle = p.textures[&5].handle;
            st.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
            assert_eq!(apply(&mut p, &st), (vec![], 0, false));
            assert_eq!((p.textures[&5].handle, p.textures[&5].hash), (handle, Some(DECODED)));
            settle(&mut st);
            let (needed, _, reported) = apply(&mut p, &st);
            assert_eq!(needed, if upgrade { vec![ASTC] } else { vec![] });
            assert!(!reported);
            assert_eq!(p.textures[&5].handle, handle);
        }
    }

    #[test]
    fn superseded_content_stops_drawing_while_awaited() {
        for through_canvas in [false, true] {
            let mut st = scene(through_canvas);
            let mut p = planner(false);
            assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
            let t = st.textures.get_mut(&5).unwrap();
            (t.version, t.hash, t.pending) = (2, Some(Hash([3; 32])), PendingVariants::ASTC);
            // The item is cleared and replayed without the draw.
            assert_eq!(apply(&mut p, &st), (vec![], 0, false));
            assert!(!p.textures.contains_key(&5));
            assert_eq!(p.items[&10].skipped_tex, [5]);
            settle(&mut st);
            assert_eq!(apply(&mut p, &st), (vec![ASTC], 1, false));
        }
    }

    #[test]
    fn a_refused_variant_needs_the_decoded_payload() {
        let mut st = scene(false);
        settle(&mut st);
        let mut p = planner(false);
        p.delivery.refuse(ASTC);
        assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
    }

    #[test]
    fn an_oversized_image_uploads_its_reduced_variant_at_the_full_logical_size() {
        let sized = |w: usize, h: usize| {
            let data = vec![0u8; 16 * w.div_ceil(4) * h.div_ceil(4)];
            let meta = format!(
                r#"{{"type":"texture-2d","format":"ASTC_4x4","width":{w},"height":{h},"mipmaps":false,"data_bytes":{}}}"#,
                data.len()
            );
            let mut out = payload::GRT1_MAGIC.to_vec();
            out.extend((meta.len() as u32).to_le_bytes());
            out.extend(meta.as_bytes());
            out.extend((data.len() as u32).to_le_bytes());
            out.extend(data);
            out
        };
        const FULL: Hash = Hash([3; 32]);
        let bodies = HashMap::from([(FULL, sized(5380, 16)), (ASTC, sized(4096, 12))]);
        let mut st = scene(false);
        let t = st.textures.get_mut(&5).unwrap();
        (t.width, t.height) = (5380, 16);
        t.variants = [(VariantEncoding::Astc, FULL, ""), (VariantEncoding::Astc4096, ASTC, "/max4096")]
            .map(|(encoding, hash, limit)| TextureVariant {
                encoding,
                opacity: None,
                hash,
                payload_bytes: bodies[&hash].len() as i64,
                format: Some("ASTC_4x4".into()),
                params: Some(format!("astcenc-5.3.0/4x4/ldr-linear/fastest{limit}").into()),
            })
            .into();
        for (max, hash, size) in [(4096, ASTC, (4096, 12)), (8192, FULL, (5380, 16))] {
            let mut p = planner(false);
            let stated = format!("block,astc,astcmax{max},decoded");
            p.delivery = DeliveryPrefs::parse(&stated, "etc2,astc").unwrap();
            p.touched.items.extend(st.items.keys());
            p.touched.canvases.insert(1);
            p.touched.textures.insert(5);
            let needed = p.needed(&st);
            assert_eq!((needed.hashes, needed.variant_hashes), (vec![hash], vec![hash]));
            assert!(p.variant_fits(&st, hash, &bodies[&hash]));
            for (w, h) in [(5380, 16), (4096, 12), (4096, 11), (2690, 8)] {
                assert_eq!(p.variant_fits(&st, hash, &sized(w, h)), (w, h) == size, "{w}x{h}");
            }
            let payloads = Payloads {
                provided: &bodies,
                library: &HashMap::new(),
                dynamic: &DynamicMeshes::default(),
                multimeshes: &MmStore::default(),
                particle_emits: &[],
            };
            let mut ops = OpBuf::default();
            p.apply(&st, &payloads, &mut ops, &mut Vt::default()).unwrap();
            let t = &p.textures[&5];
            assert_eq!((t.width, t.height), (size.0 as i64, size.1 as i64));
            assert_eq!(t.logical, [5380, 16]);
            let resized = ops.words.windows(4).any(|w| {
                w[0] == Op::TextureSetSizeOverride as u32 && w[2..] == [5380, 16]
            });
            assert_eq!(resized, max == 4096, "Godot is told the full size");
            assert_eq!(draws(&p, &ops), 1);
        }
    }

    fn plan_image(p: &mut Planner, st: &ResolvedState, body: Vec<u8>) -> (OpBuf, Vt) {
        p.touched.items.extend(st.items.keys());
        p.touched.canvases.insert(1);
        p.touched.textures.insert(5);
        let provided = HashMap::from([(st.textures[&5].hash.unwrap(), body)]);
        let payloads = Payloads {
            provided: &provided,
            library: &HashMap::new(),
            dynamic: &DynamicMeshes::default(),
            multimeshes: &MmStore::default(),
            particle_emits: &[],
        };
        let mut ops = OpBuf::default();
        let mut stats = Vt::default();
        p.apply(st, &payloads, &mut ops, &mut stats).unwrap();
        (ops, stats)
    }

    fn image_bytes(ops: &OpBuf, op: Op, format: u32, w: u32, h: u32, mips: bool) -> &[u8] {
        let words = ops.words.windows(10).find(|a| {
            a[0] == op as u32 && a[2..8] == [format, w, 0, h, 0, mips as u32]
        }).expect("image operation with expected format, size and mipmaps");
        let at = words[8] as usize;
        &ops.arena[at..at + words[9] as usize]
    }

    #[test]
    fn decoded_limit_reduces_create_and_update_and_rebuilds_mips() {
        for mips in [false, true] {
            let mut st = scene(false);
            st.textures.get_mut(&5).unwrap().mipmaps = mips;
            for limit in [4, 8] {
                let mut p = planner(false);
                p.delivery = DeliveryPrefs::parse(
                    &format!("astc,astcmax{limit},decoded"), "astc",
                ).unwrap();
                for (version, op) in [(1, Op::Texture2dCreate), (2, Op::Texture2dUpdate)] {
                    let t = st.textures.get_mut(&5).unwrap();
                    t.version = version;
                    t.hash = Some(Hash([version as u8; 32]));
                    let red = 60 * version as u8;
                    let mut data = [[red, 0, 0, 255], [0, 0, 255, 0]].concat().repeat(32);
                    if mips {
                        data.extend([99; 4 * (16 + 4 + 1)]);
                    }
                    let (ops, _) = plan_image(&mut p, &st, image_body("RGBA8", 8, 8, mips, &data));
                    let t = &p.textures[&5];
                    assert_eq!(t.logical, [8, 8]);
                    assert_eq!((t.width, t.height), (limit, limit));
                    let bytes = image_bytes(&ops, op, 5, limit as u32, limit as u32, mips);
                    if limit == 8 {
                        assert_eq!(bytes, data);
                    } else {
                        assert_eq!(bytes, [red, 0, 0, 128].repeat(if mips { 21 } else { 16 }));
                        let resized = ops.words.windows(4).any(|w| {
                            w[0] == Op::TextureSetSizeOverride as u32 && w[2..] == [8, 8]
                        });
                        assert_eq!(resized, version == 1);
                    }
                }
            }
        }
    }

    #[test]
    fn an_early_upload_is_the_create_the_apply_would_send() {
        let mut st = scene(false);
        let hash = st.textures[&5].hash.unwrap();
        let body = image_body("RGBA8", 8, 8, false, &[7; 256]);
        let mut plain = planner(false);
        let (created, _) = plan_image(&mut plain, &st, body.clone());
        let mut p = planner(false);
        p.touched.items.extend(st.items.keys());
        p.touched.canvases.insert(1);
        p.touched.textures.insert(5);
        let needed = p.needed(&st);
        assert_eq!(p.uploadable(&st, &needed), [hash]);
        let mut early = OpBuf::default();
        assert!(p.upload(hash, &body, &mut early));
        assert_eq!(early.words[..2], [Op::Texture2dUpload as u32, 0]);
        assert_eq!(
            image_bytes(&early, Op::Texture2dUpload, 5, 8, 8, false),
            image_bytes(&created, Op::Texture2dCreate, 5, 8, 8, false)
        );
        // Once per payload, and never for something that is not an image.
        assert!(!p.upload(hash, &body, &mut OpBuf::default()));
        assert!(!p.upload(Hash([9; 32]), b"not an image", &mut OpBuf::default()));

        let (ops, _) = plan_image(&mut p, &st, body.clone());
        let handle = p.textures[&5].handle;
        assert!(ops.words.windows(3).any(|w| w == [Op::Texture2dAdopt as u32, handle, 0]));
        assert!(ops.arena.is_empty(), "the image is not sent twice");
        assert_eq!(ops.rs_calls, created.rs_calls);
        assert!(p.uploaded.is_empty());
        // What is being drawn is updated by the apply only.
        let t = st.textures.get_mut(&5).unwrap();
        (t.version, t.hash) = (t.version + 1, Some(Hash([8; 32])));
        p.touched.textures.insert(5);
        let needed = p.needed(&st);
        assert_eq!(needed.hashes, [Hash([8; 32])]);
        assert!(p.uploadable(&st, &needed).is_empty());
    }

    #[test]
    fn decoded_limit_rounds_up_level_zero_and_floors_each_mip_side() {
        let mut st = scene(false);
        let t = st.textures.get_mut(&5).unwrap();
        (t.width, t.height, t.mipmaps) = (9, 3, true);
        let mut p = planner(false);
        p.delivery.max_texture_side = Some(5);
        let mut data = [10, 20, 30, 255].repeat(27);
        data.extend([99; 4 * (4 + 2 + 1)]);
        let (ops, _) = plan_image(&mut p, &st, image_body("RGBA8", 9, 3, true, &data));
        assert_eq!(image_bytes(&ops, Op::Texture2dCreate, 5, 5, 2, true),
            [10, 20, 30, 255].repeat(10 + 2 + 1));
        assert_eq!(p.textures[&5].logical, [9, 3]);
    }

    #[test]
    fn decoded_limit_expands_channels_and_filters_only_half_float_mips() {
        for (format, pixel, want) in [
            ("L8", &[33][..], [33, 33, 33, 255]),
            ("LA8", &[33, 44], [33, 33, 33, 44]),
            ("R8", &[33], [33, 0, 0, 255]),
            ("RG8", &[33, 44], [33, 44, 0, 255]),
            ("RGB8", &[33, 44, 55], [33, 44, 55, 255]),
            ("RF", &0.5f32.to_le_bytes(), [128, 0, 0, 255]),
            ("RGF", &0.5f32.to_le_bytes().repeat(2), [128, 128, 0, 255]),
            ("RGBF", &0.5f32.to_le_bytes().repeat(3), [128, 128, 128, 255]),
            ("RGBAF", &0.5f32.to_le_bytes().repeat(4), [128; 4]),
        ] {
            let mut st = scene(false);
            st.textures.get_mut(&5).unwrap().format = Some(format.into());
            let mut p = planner(false);
            p.delivery.max_texture_side = Some(3);
            let (ops, _) = plan_image(&mut p, &st, grt1(format, &pixel.repeat(64)));
            assert_eq!(image_bytes(&ops, Op::Texture2dCreate, 5, 3, 3, false), want.repeat(9), "{format}");
        }
        let mut st = scene(false);
        let t = st.textures.get_mut(&5).unwrap();
        t.format = Some("RH".into());
        t.mipmaps = true;
        let mut p = planner(false);
        p.delivery.max_texture_side = Some(4);
        // Nearest keeps 0 and 4, skipping 1. Each lower mip averages to 2.
        let mut data = [0, 0, 0, 0x3c, 0, 0x44, 0, 0x3c].repeat(16);
        data.extend([0; 42]);
        let (ops, _) = plan_image(&mut p, &st, image_body("RH", 8, 8, true, &data));
        let mut expected = [0, 0, 0, 0, 0, 0, 0, 0x3c, 0, 0x44, 0, 0, 0, 0, 0, 0x3c].repeat(8);
        expected.extend([0, 0x40, 0, 0, 0, 0, 0, 0x3c].repeat(5));
        assert_eq!(image_bytes(&ops, Op::Texture2dCreate, 15, 4, 4, true), expected);
    }

    #[test]
    fn decoded_limit_mip_weights_colour_by_alpha() {
        let mut st = scene(false);
        let t = st.textures.get_mut(&5).unwrap();
        (t.width, t.height, t.mipmaps) = (4, 4, true);
        let mut p = planner(false);
        p.delivery.max_texture_side = Some(2);
        let mut data = [255, 0, 0, 255].repeat(8);
        data.extend([0, 0, 255, 0].repeat(8));
        data.extend([99; 20]);
        let (ops, _) = plan_image(&mut p, &st, image_body("RGBA8", 4, 4, true, &data));
        let bytes = image_bytes(&ops, Op::Texture2dCreate, 5, 2, 2, true);
        assert_eq!(&bytes[16..], &[255, 0, 0, 128]);
    }

    #[test]
    fn another_logical_size_replaces_the_texture() {
        // Godot reads a texture's size once, so neither a kept nor an updated texture can follow.
        for same_body in [true, false] {
            let mut st = scene(false);
            let mut p = planner(false);
            apply(&mut p, &st);
            let t = st.textures.get_mut(&5).unwrap();
            (t.version, t.size_override) = (2, Some([16, 8]));
            if !same_body {
                p.textures.get_mut(&5).unwrap().hash = Some(Hash([9; 32]));
            }
            let tex = RidRef::Texture(p.textures[&5].handle).word();
            let (needed, ops, _) = apply_ops(&mut p, &st);
            assert_eq!(needed, [DECODED], "same body {same_body}");
            let replaced = ops.words.windows(2).position(|w| w == [Op::TextureReplaceWithImage as u32, tex]);
            let sized = ops.words.windows(4)
                .position(|w| w == [Op::TextureSetSizeOverride as u32, tex, 16, 8]);
            assert!(replaced.is_some() && replaced < sized, "same body {same_body}");
            assert_eq!(p.textures[&5].logical, [16, 8]);
            // An unchanged size still updates in place.
            p.textures.get_mut(&5).unwrap().hash = Some(Hash([9; 32]));
            st.textures.get_mut(&5).unwrap().version = 3;
            let (_, ops, _) = apply_ops(&mut p, &st);
            assert!(ops.words.windows(2).any(|w| w == [Op::Texture2dUpdate as u32, tex]));
        }
    }

    #[test]
    fn the_renderer_limit_applies_without_an_astc_offer() {
        let mut st = scene(false);
        let t = st.textures.get_mut(&5).unwrap();
        (t.width, t.height) = (5380, 16);
        t.variants = vec![TextureVariant {
            encoding: VariantEncoding::Block,
            opacity: None,
            hash: ASTC,
            payload_bytes: 100,
            format: Some("ETC2_RGBA8".into()),
            params: None,
        }];
        let h = crate::rsc_new();
        for (side, want) in [(4096, DECODED), (8192, ASTC), (0, ASTC)] {
            crate::rsc_set_max_texture_side(h, side);
            // SAFETY: `h` is live and nothing else holds it.
            let core = unsafe { &mut (*h).core };
            assert!(core.set_delivery("block,uastc,decoded", "etc2"));
            assert_eq!(core.planner.delivery.select(&st.textures[&5]).unwrap().hash, want, "{side}");
            assert_eq!(core.planner.delivery.encodings_text(), "block,uastc,decoded");
        }
        // SAFETY: `h` came from `rsc_new` and is not used again.
        unsafe { crate::rsc_free(h) };
    }

    /// Bind CanvasTexture 6 to `diffuse`, touching no item.
    fn rebind(st: &mut ResolvedState, diffuse: Id) {
        let t = st.textures.get_mut(&6).unwrap();
        t.version += 1;
        t.canvas.as_mut().unwrap().diffuse = Some(diffuse);
    }

    #[test]
    fn rebinding_a_canvas_texture_replays_unchanged_items() {
        let mut st = scene(true);
        st.textures.insert(7, texture(7));
        st.textures.insert(8, texture(8));
        for id in [5, 8] {
            st.textures.get_mut(&id).unwrap().pending = PendingVariants::ASTC;
        }
        let mut p = planner(false);
        assert_eq!(apply(&mut p, &st), (vec![], 0, false));
        assert_eq!(p.items[&10].skipped_tex, [5]);

        // Pending to ready, with the ready image new and then already resident.
        rebind(&mut st, 7);
        assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
        rebind(&mut st, 5);
        assert_eq!(apply(&mut p, &st), (vec![], 0, false), "ready to pending clears the draw");
        assert_eq!(p.items[&10].skipped_tex, [5]);
        rebind(&mut st, 7);
        assert_eq!(apply(&mut p, &st), (vec![], 1, false));

        // Pending to another pending: only the new one's arrival resumes the draw.
        rebind(&mut st, 5);
        apply(&mut p, &st);
        rebind(&mut st, 8);
        assert_eq!(apply(&mut p, &st), (vec![], 0, false));
        assert_eq!(p.items[&10].skipped_tex, [8]);
        settle_id(&mut st, 8);
        assert_eq!(apply(&mut p, &st), (vec![ASTC], 1, false));
        assert_eq!(apply(&mut p, &st), (vec![], 0, false));
    }

    #[test]
    fn one_mismatched_owner_refuses_a_shared_variant() {
        // Texture 7 is undrawn and matches the body. Drawn texture 5 is 4x4 where the body is 8x8,
        // or states another length, mip flag or format.
        let body = grt1("ASTC_4x4", &[0; 64]);
        type Change = fn(&mut Texture);
        let changes: [Change; 4] = [
            |t| (t.width, t.height) = (4, 4),
            |t| t.variants[0].payload_bytes += 16,
            |t| t.mipmaps = true,
            |t| t.variants[0].format = Some("ASTC_8x8".into()),
        ];
        for (i, change) in changes.into_iter().enumerate() {
            let mut st = scene(false);
            st.textures.insert(7, texture(7));
            settle_id(&mut st, 7);
            settle(&mut st);
            let mut p = planner(false);
            assert!(p.variant_fits(&st, ASTC, &body));
            change(st.textures.get_mut(&5).unwrap());
            p.touched.textures.extend(st.textures.keys());
            p.touched.items.insert(10);
            assert_eq!(p.needed(&st).variant_hashes, [ASTC]);
            assert!(!p.variant_fits(&st, ASTC, &body), "change {i}");
            p.delivery.refuse(ASTC);
            assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
        }
    }

    #[test]
    fn a_block_use_of_the_same_hash_does_not_hide_the_astc_one() {
        // Item 10 draws image 5 as a block and item 11 draws image 7 as ASTC.
        let mut st = scene(false);
        let mut second = st.items[&10].clone();
        second.id = 11;
        let Command::TextureRect { tex, .. } = &mut second.commands.list[0] else { panic!() };
        *tex = Some(7);
        st.items.insert(11, second);
        st.canvases.get_mut(&1).unwrap().items.push(11);
        st.textures.insert(7, texture(7));
        settle(&mut st);
        settle_id(&mut st, 7);
        let block = &mut st.textures.get_mut(&5).unwrap().variants[0];
        (block.encoding, block.params) = (VariantEncoding::Block, None);
        (st.textures.get_mut(&7).unwrap().width, st.textures.get_mut(&7).unwrap().height) = (4, 4);
        let mut p = planner(false);
        p.touched.textures.extend(st.textures.keys());
        p.touched.items.extend(st.items.keys());
        let needed = p.needed(&st);
        assert_eq!((needed.hashes, needed.variant_hashes), (vec![ASTC], vec![ASTC]));
        assert!(!p.variant_fits(&st, ASTC, &grt1("ASTC_4x4", &[0; 64])));
        p.delivery.refuse(ASTC);
        assert_eq!(p.needed(&st).hashes, [DECODED]);
        assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
    }

    #[test]
    fn a_refused_creation_stops_drawing_until_the_fallback_uploads() {
        for through_canvas in [false, true] {
            let mut st = scene(through_canvas);
            settle(&mut st);
            let mut p = planner(false);
            assert_eq!(apply(&mut p, &st), (vec![ASTC], 1, false));
            let handle = p.textures[&5].handle;
            let mut ops = OpBuf::default();
            assert_eq!(p.uploads_failed(&st, &[(handle, true)], &mut ops), [ASTC]);
            assert_eq!(draws(&p, &ops), 0);
            let item = RidRef::Item(p.items[&10].handle).word();
            assert!(ops.words.windows(2).any(|w| w == [Op::ItemClear as u32, item]));
            assert!(!p.textures.contains_key(&5));
            // No entry changed.
            assert_eq!(p.needed(&st).hashes, [DECODED], "canvas {through_canvas}");
            assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
            assert_eq!(apply(&mut p, &st), (vec![], 0, false));
        }
    }

    #[test]
    fn a_refused_replacement_keeps_the_texture_it_would_have_replaced() {
        let mut st = scene(false);
        let mut p = planner(true);
        assert_eq!(apply(&mut p, &st), (vec![DECODED], 1, false));
        let handle = p.textures[&5].handle;
        settle(&mut st);
        assert_eq!(apply(&mut p, &st).0, [ASTC]);
        let mut ops = OpBuf::default();
        assert_eq!(p.uploads_failed(&st, &[(handle, false)], &mut ops), [ASTC]);
        assert!(ops.words.is_empty(), "the old texture keeps drawing");
        assert_eq!((p.textures[&5].handle, p.textures[&5].hash), (handle, None));
        let (needed, ops, reported) = apply_ops(&mut p, &st);
        assert_eq!((needed, reported), (vec![DECODED], false));
        let tex = RidRef::Texture(handle).word();
        assert!(ops.words.windows(2).any(|w| w == [Op::TextureReplaceWithImage as u32, tex]));
        assert_eq!((p.textures[&5].handle, p.textures[&5].hash), (handle, Some(DECODED)));
    }

    #[test]
    fn a_refused_decoded_upload_has_no_fallback() {
        let st = scene(false);
        let mut p = planner(false);
        apply(&mut p, &st);
        let handle = p.textures[&5].handle;
        let mut ops = OpBuf::default();
        assert!(p.uploads_failed(&st, &[(handle, true)], &mut ops).is_empty());
        assert_eq!(apply(&mut p, &st), (vec![], 0, false));
    }

    /// An apply of an unchanged or `touched` state by a receiver that holds only `have` and marks
    /// the rest missing. Returns what was needed and the calls.
    fn apply_with(
        p: &mut Planner,
        st: &ResolvedState,
        have: &[(Hash, Vec<u8>)],
    ) -> (Vec<Hash>, OpBuf) {
        apply_with_buffers(p, st, have, &MmStore::default())
    }

    fn apply_with_buffers(
        p: &mut Planner,
        st: &ResolvedState,
        have: &[(Hash, Vec<u8>)],
        multimeshes: &MmStore,
    ) -> (Vec<Hash>, OpBuf) {
        p.omit_missing = true;
        if p.items.is_empty() {
            p.touched.items.extend(st.items.keys());
            p.touched.canvases.insert(1);
            p.touched.textures.extend(st.textures.keys());
            p.touched.meshes.extend(st.meshes.keys());
            p.touched.multimeshes.extend(st.multimeshes.keys());
        }
        let needed = p.needed(st).hashes;
        let provided: HashMap<_, _> = have
            .iter()
            .filter(|(h, _)| needed.contains(h))
            .cloned()
            .collect();
        p.missing
            .extend(needed.iter().filter(|h| !provided.contains_key(h)));
        let payloads = Payloads {
            provided: &provided,
            library: &HashMap::new(),
            dynamic: &DynamicMeshes::default(),
            multimeshes,
            particle_emits: &[],
        };
        let (mut ops, mut stats) = (OpBuf::default(), Vt::default());
        p.apply(st, &payloads, &mut ops, &mut stats).unwrap();
        let reported = ["unsupported-texture", "not-resident"]
            .iter()
            .any(|s| stats.out.windows(s.len()).any(|w| w == s.as_bytes()));
        assert!(!reported, "loading is not unsupported");
        (needed, ops)
    }

    fn called(ops: &OpBuf, op: Op, rid: RidRef) -> bool {
        ops.words.windows(2).any(|w| w == [op as u32, rid.word()])
    }

    #[test]
    fn a_missing_image_is_asked_for_again_and_drawn_on_arrival() {
        for through_canvas in [false, true] {
            let st = scene(through_canvas);
            let mut p = Planner::new();
            // Twice: with the changed entry, then with nothing touched.
            for _ in 0..2 {
                let (needed, ops) = apply_with(&mut p, &st, &[]);
                assert_eq!((needed, draws(&p, &ops)), (vec![DECODED], 0));
                assert_eq!(p.items[&10].skipped_tex, [5]);
            }
            let (needed, ops) = apply_with(&mut p, &st, &[(DECODED, grt1("RGBA8", &[255; 256]))]);
            assert_eq!((needed, draws(&p, &ops)), (vec![DECODED], 1), "canvas {through_canvas}");
            assert!(p.missing.is_empty());
            let (needed, ops) = apply_with(&mut p, &st, &[]);
            assert_eq!((needed, ops.words.len()), (vec![], 0));
        }
    }

    /// The image also changes while nothing draws it: `hidden` takes the draw away meanwhile.
    #[test]
    fn an_image_changed_in_place_draws_its_old_content_until_the_newest_arrives() {
        let body = || grt1("RGBA8", &[255; 256]);
        for (hidden, another_size) in [(false, false), (true, false), (false, true), (true, true)] {
            let mut st = scene(false);
            let mut p = Planner::new();
            apply_with(&mut p, &st, &[(DECODED, body())]);
            let drawn = st.items[&10].commands.clone();
            let show = |p: &mut Planner, st: &mut ResolvedState, commands| {
                let item = st.items.get_mut(&10).unwrap();
                item.commands = commands;
                item.content_version += 1;
                p.touched.items.insert(10);
            };
            if hidden {
                show(&mut p, &mut st, Default::default());
            }
            let newest = Hash([4; 32]);
            for (version, hash) in [(2, Hash([3; 32])), (3, newest)] {
                let t = st.textures.get_mut(&5).unwrap();
                (t.version, t.hash) = (version, Some(hash));
                if another_size {
                    t.width *= 2;
                }
                p.touched.textures.insert(5);
                apply_with(&mut p, &st, &[]);
            }
            show(&mut p, &mut st, drawn);
            let (needed, ops) = apply_with(&mut p, &st, &[(Hash([3; 32]), body())]);
            let label = format!("hidden {hidden}, another size {another_size}");
            assert_eq!((needed, draws(&p, &ops)), (vec![newest], !another_size as usize), "{label}");
            let held = p.textures.get(&5).map(|t| (t.handle, t.hash));
            assert_eq!(held.map(|t| t.1), (!another_size).then_some(Some(DECODED)), "{label}");
            if let Some((handle, _)) = held {
                // The same RID takes the new content, so nothing that draws it is replayed.
                let (_, ops) = apply_with(&mut p, &st, &[(newest, body())]);
                assert!(called(&ops, Op::Texture2dUpdate, RidRef::Texture(handle)), "{label}");
                assert_eq!(p.textures[&5].hash, Some(newest));
            }
        }
    }

    #[test]
    fn a_missing_better_encoding_keeps_the_resident_body() {
        let mut st = scene(false);
        let mut p = planner(true);
        apply_with(&mut p, &st, &[(DECODED, grt1("RGBA8", &[255; 256]))]);
        settle(&mut st);
        p.touched.textures.insert(5);
        let (needed, ops) = apply_with(&mut p, &st, &[]);
        assert_eq!((needed, ops.words.len()), (vec![ASTC], 0));
        apply_with(&mut p, &st, &[(ASTC, grt1("ASTC_4x4", &[0; 64]))]);
        assert_eq!(p.textures[&5].hash, Some(ASTC));
    }

    #[test]
    fn a_missing_variant_refused_later_asks_for_its_fallback() {
        let mut st = scene(false);
        settle(&mut st);
        let mut p = planner(true);
        assert_eq!(apply_with(&mut p, &st, &[]).0, [ASTC]);
        p.refuse_variant(Some(&st), ASTC);
        let (needed, ops) = apply_with(&mut p, &st, &[(DECODED, grt1("RGBA8", &[255; 256]))]);
        assert_eq!((needed, draws(&p, &ops)), (vec![DECODED], 1));
    }

    fn mesh_body(x: f32) -> Vec<u8> {
        let meta = r#"{"type":"mesh-surface","primitive":"triangles","format":1,"vertex_count":3,"index_count":0,"vertex_bytes":24,"attribute_bytes":0,"skin_bytes":0,"index_bytes":0}"#;
        let mut out = payload::GRM1_MAGIC.to_vec();
        out.extend((meta.len() as u32).to_le_bytes());
        out.extend(meta.as_bytes());
        out.extend(
            [0.0f32, 0.0, 0.0, 8.0, 8.0, 0.0, 0.0, 0.0, 0.0, 0.0]
                .map(f32::to_le_bytes)
                .as_flattened(),
        );
        out.extend(
            [0.0, 0.0, x, 0.0, 0.0, 8.0]
                .map(f32::to_le_bytes)
                .as_flattened(),
        );
        out
    }

    /// A game can rebuild a mesh in another format, or free it, without redrawing what names it.
    #[test]
    fn unchanged_items_follow_a_mesh_that_gains_or_loses_its_rid() {
        use EntryStatus::{Freed, Ok, Unsupported};
        let mut st = fixture::meshes();
        let have = [(Hash([42; 32]), mesh_body(1.))];
        let mut p = Planner::new();
        for (step, status) in [Unsupported, Ok, Unsupported, Ok, Freed, Ok]
            .into_iter()
            .enumerate()
        {
            st.meshes.get_mut(&1).unwrap().status = status;
            p.touched.meshes.insert(1);
            let (_, ops) = apply_with(&mut p, &st, &have);
            let [mm, mesh] = [1, 2].map(|id| RidRef::Item(p.items[&id].handle));
            for (item, draw) in [(mm, Op::AddMultimesh), (mesh, Op::AddMesh)] {
                assert_eq!(called(&ops, draw, item), status == Ok, "step {step}");
                // A clip owner that lost its only draw keeps an empty mask.
                let empty = called(&ops, Op::AddSetTransform, item);
                assert_eq!(empty, status != Ok, "step {step}");
            }
            if step > 0 {
                assert!(called(&ops, Op::ItemClear, mesh) && called(&ops, Op::ItemClear, mm));
            }
            assert_eq!(
                apply_with(&mut p, &st, &have).1.words.len(),
                0,
                "step {step}"
            );
        }
    }

    /// A picture taken while the mesh was unsupported lacks it, although its RID and content stay.
    #[test]
    fn static_background_is_drawn_again_when_an_unsupported_mesh_is_back() {
        use EntryStatus::{Ok, Unsupported};
        let mut st = fixture::background();
        let other = fixture::meshes();
        st.meshes = other.meshes;
        st.items.get_mut(&11).unwrap().commands = other.items[&2].commands.clone();
        let have = [(Hash([42; 32]), mesh_body(1.))];
        let mut p = Planner::new();
        p.enable_test_background();
        // The third apply changes what the background inherits.
        for (status, red, drawn) in [
            (Ok, 1., true),
            (Unsupported, 1., false),
            (Unsupported, 0.5, true),
            (Ok, 0.5, true),
        ] {
            st.meshes.get_mut(&1).unwrap().status = status;
            st.canvases.get_mut(&1).unwrap().modulate[0] = red;
            p.touched.meshes.insert(1);
            p.touched.canvases.insert(1);
            let mut ops = apply_with(&mut p, &st, &have).1;
            p.plan_background(&st, &mut ops);
            let ticket = p.pending_ticket();
            assert_eq!(ticket.is_some(), drawn, "{status:?}, red {red}");
            if let Some(t) = ticket {
                assert!(p.report_background(t, true, &mut ops));
            }
        }
    }

    #[test]
    fn a_missing_mesh_is_drawn_on_arrival_directly_and_through_a_multimesh() {
        let mut st = fixture::meshes();
        let mut p = Planner::new();
        let mut buffers = MmStore::default();
        for (version, hash) in [(1, Hash([42; 32])), (2, Hash([43; 32]))] {
            let m = st.meshes.get_mut(&1).unwrap();
            (m.version, m.surfaces[0].hash) = (version, Some(hash));
            p.touched.meshes.insert(1);
            let set_buffer = |p: &Planner, ops: &OpBuf| {
                let to = [
                    Op::MultimeshSetBuffer as u32,
                    RidRef::Multimesh(p.multimeshes[&1].handle).word(),
                ];
                let at = ops.words.windows(2).position(|w| w == to)? + 2;
                let [from, len] = [0, 1].map(|i| ops.words[at + i] as usize);
                Some(ops.arena[from..from + len].to_vec())
            };
            let set_visible = |p: &Planner, ops: &OpBuf| {
                let mm = RidRef::Multimesh(p.multimeshes[&1].handle);
                called(ops, Op::MultimeshSetVisibleInstances, mm)
            };
            let mut newest = [0; 4];
            for change in 0..2 {
                newest = [version as u8, change, 0, 0];
                let buffer = MmBufferRef {
                    multimesh: 1,
                    start: 0,
                    floats: 1,
                };
                buffers.ingest(&st, &[buffer], &newest);
                st.multimeshes.get_mut(&1).unwrap().visible = version + change as i64;
                let (needed, ops) = apply_with_buffers(&mut p, &st, &[], &buffers);
                assert_eq!(needed, [hash]);
                // Godot's GLES3 renderer logs an error for either without a mesh.
                assert_eq!((set_buffer(&p, &ops), set_visible(&p, &ops)), (None, false));
                assert!(
                    !p.meshes.contains_key(&1),
                    "version {version} keeps no old surface"
                );
                let drawn = [(1, Op::AddMultimesh), (2, Op::AddMesh)]
                    .map(|(id, op)| called(&ops, op, RidRef::Item(p.items[&id].handle)));
                assert_eq!(drawn, [false; 2]);
            }
            // Unsupported and back while it is missing: the arrival still replays the draws.
            st.meshes.get_mut(&1).unwrap().status = EntryStatus::Unsupported;
            p.touched.meshes.insert(1);
            apply_with(&mut p, &st, &[]);
            st.meshes.get_mut(&1).unwrap().status = EntryStatus::Ok;
            p.touched.meshes.insert(1);
            let have = [(hash, mesh_body(version as f32))];
            let (_, ops) = apply_with_buffers(&mut p, &st, &have, &buffers);
            assert_eq!(
                (set_buffer(&p, &ops), set_visible(&p, &ops)),
                (Some(newest.to_vec()), true)
            );
            let mesh = RidRef::Mesh(p.meshes[&1].handle).word();
            let mm = RidRef::Multimesh(p.multimeshes[&1].handle).word();
            assert!(ops
                .words
                .windows(3)
                .any(|w| w == [Op::MultimeshSetMesh as u32, mm, mesh]));
            for (id, op, rid) in [(1, Op::AddMultimesh, mm), (2, Op::AddMesh, mesh)] {
                let item = RidRef::Item(p.items[&id].handle);
                assert!(
                    called(&ops, Op::ItemClear, item),
                    "version {version}, item {id}"
                );
                assert!(ops
                    .words
                    .windows(3)
                    .any(|w| w == [op as u32, item.word(), rid]));
            }
            assert!(apply_with(&mut p, &st, &[]).0.is_empty());
        }
        // The multimesh alone changes: to a missing mesh, and back to the resident one.
        let mut other = st.meshes[&1].clone();
        (other.id, other.surfaces[0].hash) = (2, Some(Hash([44; 32])));
        st.meshes.insert(2, other);
        for (mesh, drawn) in [(2, false), (1, true)] {
            st.multimeshes.get_mut(&1).unwrap().mesh = Some(mesh);
            p.touched.multimeshes.insert(1);
            let (_, ops) = apply_with(&mut p, &st, &[]);
            let item = RidRef::Item(p.items[&1].handle);
            assert!(called(&ops, Op::ItemClear, item), "mesh {mesh}");
            assert_eq!(called(&ops, Op::AddMultimesh, item), drawn, "mesh {mesh}");
        }
    }

    #[test]
    fn a_clip_owner_without_its_image_keeps_its_children_behind_an_empty_mask() {
        let mut st = scene(false);
        let mut p = Planner::new();
        let owner = |p: &Planner| RidRef::Item(p.items[&10].handle);
        let (_, ops) = apply_with(&mut p, &st, &[]);
        assert!(
            called(&ops, Op::AddSetTransform, owner(&p)),
            "Godot needs a command to clip"
        );
        // Clipping that starts now replays nothing: the command is there already.
        st.items.get_mut(&10).unwrap().canvas_group = Some(CanvasGroup {
            mode: CanvasGroupMode::ClipOnly,
            clear_margin: 0.0,
            fit_empty: false,
            fit_margin: 0.0,
            blur_mipmaps: false,
        });
        p.touched.items.insert(10);
        let (_, ops) = apply_with(&mut p, &st, &[]);
        assert!(called(&ops, Op::ItemSetCanvasGroupMode, owner(&p)));
        assert!(!called(&ops, Op::ItemClear, owner(&p)));
        let (_, ops) = apply_with(&mut p, &st, &[(DECODED, grt1("RGBA8", &[255; 256]))]);
        assert!(called(&ops, Op::ItemClear, owner(&p)));
        assert!(!called(&ops, Op::AddSetTransform, owner(&p)));
        assert_eq!(draws(&p, &ops), 1);
        // The same without the option, while the image waits for its ASTC variant.
        st = scene(false);
        st.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
        p = planner(true);
        for waits in [true, false] {
            let (_, ops, _) = apply_ops(&mut p, &st);
            assert_eq!(called(&ops, Op::AddSetTransform, owner(&p)), waits);
            assert_eq!(draws(&p, &ops), usize::from(!waits));
            settle(&mut st);
        }
        // And for good, when the image can never be drawn.
        p = planner(true);
        st.textures.get_mut(&5).unwrap().status = EntryStatus::Unsupported;
        let (_, ops, _) = apply_ops(&mut p, &st);
        assert!(called(&ops, Op::AddSetTransform, owner(&p)));
        // Or when its material reads the screen and has no code here.
        st = scene(false);
        let other = fixture::background();
        (st.shaders, st.materials) = (other.shaders, other.materials);
        st.shaders.get_mut(&1).unwrap().uses = vec![ShaderUse::ScreenTexture];
        st.materials.get_mut(&1).unwrap().shader = Some(1);
        st.items.get_mut(&10).unwrap().material = Some(1);
        p = planner(false);
        let (_, ops, _) = apply_ops(&mut p, &st);
        assert!(p.items[&10].screen_skip);
        assert!(called(&ops, Op::AddSetTransform, owner(&p)));
    }
}

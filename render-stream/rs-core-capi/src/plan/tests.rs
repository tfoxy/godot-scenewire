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
    use render_stream_core as fixture_core;
    // The shared fixture file is used in part and owned by rs-core.
    #[allow(dead_code, unused_imports, clippy::unnecessary_cast)]
    mod fixture {
        use super::*;
        include!("../../../rs-core/src/apply/ablation_fixture.rs");
        pub fn scene(cmds: Commands) -> ResolvedState {
            state_with(vec![item(10, ON_ROOT, cmds)])
        }
    }

    const DECODED: Hash = Hash([1; 32]);
    const ASTC: Hash = Hash([2; 32]);

    fn grt1(format: &str, data: &[u8]) -> Vec<u8> {
        grt1_sized(format, 8, data)
    }

    fn grt1_sized(format: &str, side: u32, data: &[u8]) -> Vec<u8> {
        let meta = format!(
            r#"{{"type":"texture-2d","format":"{format}","width":{side},"height":{side},"mipmaps":false,"data_bytes":{}}}"#,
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
            pending_astc: false,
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
        t.pending_astc = false;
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
    fn an_awaited_image_is_loading_and_its_variant_uploads_once() {
        for through_canvas in [false, true] {
            for upgrade in [false, true] {
                let mut st = scene(through_canvas);
                st.textures.get_mut(&5).unwrap().pending_astc = true;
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
            st.textures.get_mut(&5).unwrap().pending_astc = true;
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
            (t.version, t.hash, t.pending_astc) = (2, Some(Hash([3; 32])), true);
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
            st.textures.get_mut(&id).unwrap().pending_astc = true;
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
}

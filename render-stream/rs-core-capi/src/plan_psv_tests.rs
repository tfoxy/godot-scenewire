use super::*;

// Synthetic process code; captured shader source must never enter this fixture.
const CODE: &str = r#"shader_type particles;
uniform bool use_tex_param[2];
uniform bool use_color_ramp = true;
uniform float strength = 1.0;
uniform sampler2D curve;
void process() {
    if (use_tex_param[0]) { COLOR *= texture(curve, vec2(TIME)); }
    emit_subparticle(TRANSFORM, VELOCITY, COLOR, CUSTOM, 0u);
}
"#;

fn state() -> ResolvedState {
    let mut st = ResolvedState::empty(render_stream_core::wire::LATEST);
    st.shader_time = Some(2.0);
    st.shaders.insert(
        10,
        Shader {
            id: 10,
            origin: Origin::Created,
            status: EntryStatus::Ok,
            reason: None,
            version: 1,
            mode: Some(ShaderMode::Particles),
            source: Some(ShaderSource::Withheld),
            hash: Some(Hash([1; 32])),
            payload_bytes: 0,
            builtin: None,
            process: None,
            uses: vec![ShaderUse::Time],
            default_textures: vec![],
        },
    );
    for id in 101..=103 {
        st.materials.insert(
            id,
            Material {
                id,
                origin: Origin::Created,
                status: EntryStatus::Ok,
                reason: None,
                version: 1,
                shader: Some(10),
                params: vec![
                    Param {
                        name: "use_tex_param".into(),
                        ty: VariantType::PackedInt32Array,
                        value: ParamValue::Flat(vec![if id == 102 { 1.0 } else { 0.0 }, 0.0]),
                    },
                    Param {
                        name: "strength".into(),
                        ty: VariantType::Float,
                        value: ParamValue::Scalar(0.5),
                    },
                ],
            },
        );
    }
    st
}

fn reconcile(
    planner: &mut Planner,
    st: &ResolvedState,
    code: &str,
    touched: &Touched,
) -> (OpBuf, Counters) {
    let provided = HashMap::new();
    let library = HashMap::from([(
        st.shaders[&10].hash.unwrap().to_hex(),
        Library::Ok(code.into()),
    )]);
    let dynamic = DynamicMeshes::default();
    let multimeshes = MmStore::default();
    let payloads = Payloads {
        provided: &provided,
        library: &library,
        dynamic: &dynamic,
        multimeshes: &multimeshes,
        particle_emits: &[],
    };
    let mut ops = OpBuf::default();
    let mut c = Counters::default();
    let named = st
        .materials
        .iter()
        .filter(|(_, m)| m.status == EntryStatus::Ok)
        .map(|(id, _)| *id)
        .collect();
    planner.apply_shaders(
        st,
        &payloads,
        &Prepared::default(),
        &mut ops,
        &mut c,
        &mut vec![],
        touched,
        &st.shaders.keys().copied().collect(),
    );
    planner.apply_materials(
        st,
        &mut ops,
        &mut c,
        &named,
        &mut BTreeSet::new(),
        touched,
        &touched.shaders,
        false,
    );
    (ops, c)
}

fn change_material(id: Id) -> Touched {
    let mut touched = Touched::default();
    touched.materials.insert(id);
    touched
}

fn digest(ops: &OpBuf) -> String {
    let mut bytes: Vec<u8> = ops.words.iter().flat_map(|w| w.to_le_bytes()).collect();
    bytes.extend_from_slice(&ops.arena);
    render_stream_core::wire::sha256(&bytes).to_hex()
}

#[test]
fn vulkan_matches_pre_psv_bytes() {
    let mut st = state();
    let mut planner = Planner::new();
    let (first, _) = reconcile(&mut planner, &st, CODE, &Touched::default());
    st.materials.get_mut(&102).unwrap().params[0].value = ParamValue::Flat(vec![0.0, 1.0]);
    let (changed, _) = reconcile(&mut planner, &st, CODE, &change_material(102));
    // Digests include every op word and arena byte, captured from the pre-variant planner.
    assert_eq!(
        digest(&first),
        "206e45e944a2970a117877c812ddd58a4b419afbd43206366e626b9e693673c1"
    );
    assert_eq!(
        digest(&changed),
        "b5cff08bde054dca8293f2fa90440fe42dabf485425b53581ef4c62097fb86b9"
    );
}

// VARIANT TESTS
// Eighteen textures, so that two materials can need more switches than one variant may allow.
// No material reads TIME, so an apply visits only what changed.
const WIDE: &str = r#"shader_type particles;
uniform bool use_tex_param[18];
uniform bool use_color_ramp;
uniform float strength = 1.0;
uniform sampler2D scale_curve;
void process() {
    if (use_tex_param[0]) { COLOR *= texture(scale_curve, vec2(0.5)); }
}
"#;

/// `CODE` with a sampler `ParticleProcessMaterial` declares: a shader that can be shared.
fn shareable() -> String {
    CODE.replace("sampler2D curve", "sampler2D scale_curve")
        .replace("texture(curve", "texture(scale_curve")
}

fn textures(on: std::ops::Range<usize>) -> ParamValue {
    ParamValue::Flat(
        (0..18)
            .map(|i| f64::from(u8::from(on.contains(&i))))
            .collect(),
    )
}

fn set_textures(st: &mut ResolvedState, material: Id, on: std::ops::Range<usize>) {
    st.materials.get_mut(&material).unwrap().params[0].value = textures(on);
}

/// 101 and 103 share a variant; 102 needs more than fits beside them.
fn wide_state() -> ResolvedState {
    let mut st = state();
    st.shaders.get_mut(&10).unwrap().uses.clear();
    set_textures(&mut st, 101, 0..1);
    set_textures(&mut st, 102, 1..14);
    set_textures(&mut st, 103, 0..1);
    st
}

fn gl() -> Planner {
    let mut planner = Planner::new();
    planner.gl_compatibility = true;
    planner
}

#[test]
fn materials_share_one_variant_and_keep_their_switches() {
    let st = state();
    let mut planner = gl();
    let (ops, c) = reconcile(&mut planner, &st, &shareable(), &Touched::default());
    assert_eq!(c.process_variants_created, 1);
    assert_eq!(c.process_variants_resident, 1);
    assert_eq!(planner.process_variants.values().next().unwrap().refs, 3);
    let shaders: BTreeSet<_> = planner.materials.values().map(|m| m.shader).collect();
    assert_eq!(shaders.len(), 1);
    assert_eq!(
        c.param_sets, 9,
        "switches, strength and host time, per material"
    );
    let text = String::from_utf8_lossy(&ops.arena);
    assert!(text.contains(
        "uniform bool use_tex_param[2]; const bool rs_may_use_tex_param[2] = bool[2](true, false);"
    ));
    assert!(text.contains("const bool rs_may_use_color_ramp = true;"));
    assert!(!text.contains("texture(scale_curve, vec2(TIME))"));
    assert!(text.contains(render_stream_core::apply::programs::NO_SUBPARTICLE_FN));
    let (ops, c) = reconcile(&mut planner, &st, &shareable(), &Touched::default());
    assert_eq!(c.process_variants_created, 0);
    assert_eq!(c.process_variants_freed, 0);
    assert!(ops.words.is_empty());
}

#[test]
fn a_shader_with_its_own_samplers_keeps_one_variant_per_set() {
    let mut st = state();
    let mut planner = gl();
    let (ops, c) = reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(c.process_variants_created, 2);
    assert_eq!(
        planner.materials[&101].shader,
        planner.materials[&103].shader
    );
    assert_ne!(
        planner.materials[&101].shader,
        planner.materials[&102].shader
    );
    let text = String::from_utf8_lossy(&ops.arena);
    assert!(text.contains("const bool use_tex_param[2] = bool[2](true, false);"));
    assert!(text.contains("const bool use_tex_param[2] = bool[2](false, false);"));
    assert!(!text.contains("rs_may_"));
    st.materials.get_mut(&102).unwrap().params[0].value = ParamValue::Flat(vec![0.0, 0.0]);
    let (_, c) = reconcile(&mut planner, &st, CODE, &change_material(102));
    assert_eq!(
        (c.process_variants_created, c.process_variants_freed),
        (0, 1)
    );
}

#[test]
fn a_switch_array_that_goes_away_is_sent_with_its_defaults() {
    for nil in [false, true] {
        let mut st = wide_state();
        let mut planner = gl();
        reconcile(&mut planner, &st, WIDE, &Touched::default());
        let shader = planner.materials[&102].shader;
        let params = &mut st.materials.get_mut(&102).unwrap().params;
        if nil {
            params[0].value = ParamValue::Nil;
        } else {
            params.remove(0);
        }
        let (ops, c) = reconcile(&mut planner, &st, WIDE, &change_material(102));
        assert_eq!(
            planner.materials[&102].shader, shader,
            "the variant still fits"
        );
        assert_eq!(c.param_sets, 1);
        let sent = &ops.words[ops.words.len() - 6..];
        assert_eq!(sent[0], Op::MaterialSetParam as u32);
        let value = &ops.arena[sent[4] as usize..(sent[4] + sent[5]) as usize];
        assert!(value.len() > 18 * 4, "an array, not nil: {value:?}");
        assert!(value[value.len() - 18 * 4..].iter().all(|b| *b == 0));
        let (ops, _) = reconcile(&mut planner, &st, WIDE, &change_material(102));
        assert!(ops.words.is_empty(), "sent once");
    }
}

#[test]
fn a_subset_reuses_the_variant_and_a_new_switch_makes_one() {
    let mut st = state();
    let mut planner = gl();
    reconcile(&mut planner, &st, &shareable(), &Touched::default());
    let first = planner.materials[&102].shader;
    // Turning a switch off, or on for another material, only sends the parameter.
    for (id, on) in [(102, 0.0), (103, 1.0)] {
        st.materials.get_mut(&id).unwrap().params[0].value = ParamValue::Flat(vec![on, 0.0]);
        let (_, c) = reconcile(&mut planner, &st, &shareable(), &change_material(id));
        assert_eq!(c.process_variants_created + c.process_variants_freed, 0);
        assert_eq!((c.material_shader_sets, c.param_sets), (0, 1));
    }
    st.materials.get_mut(&102).unwrap().params[0].value = ParamValue::Flat(vec![0.0, 1.0]);
    let (_, c) = reconcile(&mut planner, &st, &shareable(), &change_material(102));
    assert_eq!(
        (c.process_variants_created, c.process_variants_freed),
        (1, 0)
    );
    assert_ne!(planner.materials[&102].shader, first);
    assert_eq!(
        planner.materials[&101].shader, first,
        "a held variant that fits stays"
    );
    // The new one allows what the other materials use, so it serves them too.
    let widest = planner.materials[&102].process_variant.clone().unwrap().1;
    assert_eq!(widest[0].1, [true, true]);
}

#[test]
fn a_variant_never_allows_more_than_the_limit_beyond_what_one_material_needs() {
    let mut planner = gl();
    let (_, c) = reconcile(&mut planner, &wide_state(), WIDE, &Touched::default());
    assert_eq!(c.process_variants_created, 2);
    assert_eq!(
        planner.materials[&101].shader,
        planner.materials[&103].shader
    );
    assert_ne!(
        planner.materials[&101].shader,
        planner.materials[&102].shader
    );
    let mut st = wide_state();
    set_textures(&mut st, 102, 1..17);
    let mut planner = gl();
    reconcile(&mut planner, &st, WIDE, &Touched::default());
    let own = planner.materials[&102].process_variant.clone().unwrap().1;
    assert_eq!(own[0].1.iter().filter(|on| **on).count(), 16);
    assert!(!own[0].1[0]);
}

#[test]
fn a_variant_is_freed_only_after_its_last_reference() {
    let mut st = wide_state();
    let mut planner = gl();
    reconcile(&mut planner, &st, WIDE, &Touched::default());
    let old = planner.materials[&102].shader.unwrap();
    set_textures(&mut st, 102, 0..1);
    let (ops, c) = reconcile(&mut planner, &st, WIDE, &change_material(102));
    assert_eq!(c.process_variants_created, 0);
    assert_eq!(c.process_variants_freed, 1);
    assert_eq!(c.process_variants_resident, -1);
    assert_eq!(c.material_shader_sets, 1);
    assert_eq!(planner.process_variants.len(), 1);
    assert_eq!(planner.process_variants.values().next().unwrap().refs, 3);
    assert_eq!(
        &ops.words[ops.words.len() - 2..],
        &[Op::FreeRid as u32, RidRef::Shader(old).word()]
    );
    set_textures(&mut st, 101, 1..14);
    let (_, c) = reconcile(&mut planner, &st, WIDE, &change_material(101));
    assert_eq!(c.process_variants_created, 1);
    assert_eq!(
        c.process_variants_freed, 0,
        "two materials still use the other"
    );
}

#[test]
fn replacement_invalidates_all_variants_and_dispose_frees_every_rid() {
    let mut st = wide_state();
    let mut planner = gl();
    reconcile(&mut planner, &st, WIDE, &Touched::default());
    let old: BTreeSet<_> = planner
        .process_variants
        .values()
        .map(|v| v.handle)
        .collect();
    st.shaders.get_mut(&10).unwrap().hash = Some(Hash([2; 32]));
    let mut touched = Touched::default();
    touched.shaders.insert(10);
    let (ops, c) = reconcile(&mut planner, &st, &format!("{WIDE}\n// new code"), &touched);
    assert_eq!(c.process_variants_freed, 2);
    assert_eq!(c.process_variants_created, 2);
    assert_eq!(c.process_variants_resident, 0);
    for handle in old {
        assert!(
            ops.words
                .starts_with(&[Op::FreeRid as u32, RidRef::Shader(handle).word()])
                || ops.words[2..].starts_with(&[Op::FreeRid as u32, RidRef::Shader(handle).word()])
        );
        assert!(!planner
            .process_variants
            .values()
            .any(|v| v.handle == handle));
    }
    assert_eq!(
        planner
            .process_variants
            .values()
            .map(|v| v.refs)
            .sum::<usize>(),
        3
    );
    let mut dispose = OpBuf::default();
    let owned = planner.owned_rids();
    assert_eq!(owned, 6, "three materials, base shader, two variants");
    assert_eq!(planner.resident()[3], 3, "base shader and two variants");
    assert_eq!(
        planner.dispose(&mut dispose),
        owned,
        "dispose must free every owned RID"
    );
    assert_eq!(planner.owned_rids(), 0);
    assert_eq!(
        planner.created_rids,
        planner.freed_by_apply + planner.disposed_frees
    );
    assert!(planner.process_variants.is_empty());
    assert_eq!(planner.dispose(&mut OpBuf::default()), 0);
}

#[test]
fn removed_materials_release_references_and_sabotage_restores_uniforms() {
    let mut st = wide_state();
    let mut planner = gl();
    reconcile(&mut planner, &st, WIDE, &Touched::default());
    st.materials.remove(&102);
    let (_, c) = reconcile(&mut planner, &st, WIDE, &change_material(102));
    assert_eq!(c.process_variants_freed, 1);
    assert_eq!(c.process_variants_resident, -1);
    planner.sab = Sabotage::parse("no-process-variants");
    let (_, c) = reconcile(&mut planner, &st, WIDE, &Touched::default());
    assert_eq!(c.process_variants_freed, 1);
    assert_eq!(c.process_variants_resident, -1);
    assert!(planner.process_variants.is_empty());
    for m in planner.materials.values() {
        assert_eq!(m.shader, Some(planner.shaders[&10].handle));
        assert!(m.params.iter().any(|p| &*p.0 == "use_tex_param"));
    }
}

#[test]
fn delta_and_full_scan_emit_identical_variant_streams() {
    let mut st = wide_state();
    let mut delta = gl();
    let mut full = gl();
    full.full_scan = true;
    // The full scan visits every material, the delta one: the choice may not depend on it.
    for (id, on) in [
        (102, 1..14),
        (102, 0..1),
        (101, 14..16),
        (103, 2..9),
        (102, 1..14),
        (101, 0..14),
        (103, 9..18),
        (101, 3..4),
    ] {
        set_textures(&mut st, id, on);
        let (a, _) = reconcile(&mut delta, &st, WIDE, &change_material(id));
        let (b, _) = reconcile(&mut full, &st, WIDE, &change_material(id));
        assert_eq!(a.words, b.words);
        assert_eq!(a.arena, b.arena);
    }
}

#[test]
fn different_base_shaders_never_share_variants() {
    let mut st = state();
    let mut other = st.shaders[&10].clone();
    other.id = 20;
    st.shaders.insert(20, other);
    st.materials.get_mut(&103).unwrap().shader = Some(20);
    let mut planner = gl();
    let (_, c) = reconcile(&mut planner, &st, &shareable(), &Touched::default());
    assert_eq!(c.process_variants_created, 2);
    assert_ne!(
        planner.materials[&101].shader,
        planner.materials[&103].shader
    );
}

#[test]
fn omitted_switch_rebinds_to_default_and_resets_previously_sent_uniform() {
    let mut st = state();
    let mut planner = gl();
    planner.sab = Sabotage::parse("no-process-variants");
    reconcile(&mut planner, &st, CODE, &Touched::default());
    for id in st.materials.keys().copied().collect::<Vec<_>>() {
        st.materials.get_mut(&id).unwrap().params.remove(0);
    }
    planner.sab = Sabotage::default();
    let (_, c) = reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(c.process_variants_created, 1);
    assert_eq!(
        c.param_sets, 3,
        "reset the switch previously sent for each material"
    );
    assert!(planner
        .materials
        .values()
        .all(|m| !m.params.iter().any(|p| &*p.0 == "use_tex_param")));
}

#[test]
fn removed_switch_is_reset_across_code_changes() {
    for supplied in [false, true] {
        let mut st = state();
        st.materials.remove(&102);
        st.materials.remove(&103);
        st.materials.get_mut(&101).unwrap().params = vec![Param {
            name: "use_color_ramp".into(),
            ty: VariantType::Bool,
            value: ParamValue::Scalar(1.0),
        }];
        let mut planner = gl();
        let original =
            "shader_type particles; uniform bool use_color_ramp = !true; void process() {}";
        let (_, c) = reconcile(&mut planner, &st, original, &Touched::default());
        assert!(c.param_sets > 0);
        assert!(planner.materials[&101]
            .params
            .iter()
            .any(|p| &*p.0 == "use_color_ramp"));

        if !supplied {
            st.materials.get_mut(&101).unwrap().params.clear();
        }
        st.shaders.get_mut(&10).unwrap().hash = Some(Hash([2; 32]));
        let mut touched = change_material(101);
        touched.shaders.insert(10);
        let shared =
            "shader_type particles; uniform bool use_color_ramp = false; void process() {}";
        let (second, c) = reconcile(&mut planner, &st, shared, &touched);
        assert_eq!(c.process_variants_created, 1);
        assert_eq!(
            c.param_sets,
            i64::from(!supplied),
            "only a removed switch is reset"
        );
        assert_eq!(
            planner.materials[&101]
                .params
                .iter()
                .any(|p| &*p.0 == "use_color_ramp"),
            supplied
        );

        st.materials.get_mut(&101).unwrap().params.clear();
        st.shaders.get_mut(&10).unwrap().hash = Some(Hash([3; 32]));
        let (third, _) = reconcile(&mut planner, &st, original, &touched);
        let material = RidRef::Material(planner.materials[&101].handle).word();
        let has_reset = [&second, &third].iter().any(|ops| {
            ops.words.windows(6).any(|w| {
                w[0] == Op::MaterialSetParam as u32
                    && w[1] == material
                    && ops.arena.get(w[2] as usize..(w[2] + w[3]) as usize)
                        == Some(b"use_color_ramp".as_slice())
                    && ops.arena.get(w[4] as usize..(w[4] + w[5]) as usize)
                        == Some([crate::vt::T_NIL].as_slice())
            })
        });
        assert!(
            has_reset,
            "a previously sent switch needs a nil reset (supplied={supplied})"
        );
        assert!(planner.process_variants.is_empty());
    }
}

#[test]
fn shader_removal_frees_every_variant() {
    let st = wide_state();
    let mut planner = gl();
    reconcile(&mut planner, &st, WIDE, &Touched::default());
    let mut c = Counters::default();
    planner.free_shader(10, &mut OpBuf::default(), &mut c);
    assert_eq!(c.process_variants_freed, 2);
    assert!(planner.process_variants.is_empty());
    assert!(planner
        .materials
        .values()
        .all(|m| m.process_variant.is_none()));
}

#[test]
fn default_texture_changes_reach_all_existing_variants() {
    let mut st = wide_state();
    st.shaders
        .get_mut(&10)
        .unwrap()
        .default_textures
        .push(DefaultTexture {
            name: "curve".into(),
            index: 0,
            tex: 900,
        });
    let mut planner = gl();
    let (_, c) = reconcile(&mut planner, &st, WIDE, &Touched::default());
    assert_eq!(c.default_texture_sets, 3, "base plus both variants");
    st.shaders.get_mut(&10).unwrap().default_textures.clear();
    let (_, c) = reconcile(&mut planner, &st, WIDE, &Touched::default());
    assert_eq!(c.default_texture_sets, 3, "clear base plus both variants");
    assert_eq!(c.process_variants_created, 0);
}

#[test]
fn gl_op_stream_contains_guard_constants() {
    let mut planner = Planner::new();
    planner.gl_compatibility = true;
    let (ops, _) = reconcile(&mut planner, &state(), &shareable(), &Touched::default());
    let code = String::from_utf8_lossy(&ops.arena);
    assert!(code.contains("const bool rs_may_use_tex_param[2] = bool[2](true, false);"));
    assert!(code.contains("const bool rs_may_use_color_ramp = true;"));
}

#[test]
fn gl_matches_pinned_bytes() {
    let mut st = state();
    let mut planner = gl();
    let (first, _) = reconcile(&mut planner, &st, &shareable(), &Touched::default());
    st.materials.get_mut(&102).unwrap().params[0].value = ParamValue::Flat(vec![0.0, 1.0]);
    let (changed, _) = reconcile(&mut planner, &st, &shareable(), &change_material(102));
    // Every op word and arena byte, shader texts included.
    assert_eq!([digest(&first), digest(&changed)], [
            "144081c7d3895d8e9d991465ea61e56666f0c8211b019d209e5e1942b781037d",
            "5d3d0f69f7eca02a1d66087f00dd068f38fc6efa8e158ea9e4766540309b3649"
        ]);
}

#[test]
fn steady_visits_use_cached_declarations_and_values() {
    for code in [CODE.to_owned(), shareable()] {
        let st = state();
        let mut planner = gl();
        reconcile(&mut planner, &st, &code, &Touched::default());
        // Poison the retained source: only creating a new variant may read/tokenise it.
        // Existing variants must resolve through the cached declarations and values.
        planner.shaders.get_mut(&10).unwrap().process_code =
            Some("uniform bool use_tex_param[UNKNOWN];".into());
        let mut touched = Touched::default();
        touched.materials.extend(st.materials.keys().copied());
        let (ops, c) = reconcile(&mut planner, &st, &code, &touched);
        assert!(
            ops.words.is_empty(),
            "steady visits must not read process code"
        );
        assert_eq!(c.process_variants_created, 0);
        assert_eq!(c.process_variants_freed, 0);
    }
}

/// Local CPU microbenchmark, independent of any renderer or frame pacing.
#[test]
#[ignore = "requires GSW_PSV_REAL_SHADER; reports steady-state CPU cost only"]
fn psv_visit_cost() {
    let bytes = std::fs::read(std::env::var("GSW_PSV_REAL_SHADER").expect("GSW_PSV_REAL_SHADER"))
        .expect("read real shader");
    let code = render_stream_core::payload::decode_shader(&bytes)
        .unwrap()
        .code;
    let st = state();
    let mut planner = gl();
    reconcile(&mut planner, &st, code, &Touched::default());
    let named = st.materials.keys().copied().collect();
    let mut touched = Touched::default();
    touched.materials.extend(st.materials.keys().copied());
    let mut samples = Vec::new();
    for repeat in 0..6 {
        let start = std::time::Instant::now();
        for _ in 0..200 {
            planner.apply_materials(
                std::hint::black_box(&st),
                &mut OpBuf::default(),
                &mut Counters::default(),
                &named,
                &mut BTreeSet::new(),
                &touched,
                &BTreeSet::new(),
                false,
            );
        }
        let us = start.elapsed().as_secs_f64() * 1e6 / (200 * st.materials.len()) as f64;
        if repeat != 0 {
            samples.push(us);
        }
    }
    samples.sort_by(f64::total_cmp);
    println!(
        "psv_visit_cost: {:.3} us/steady-state material visit (median of 5; 600 visits/sample)",
        samples[2]
    );
}

#[test]
fn borrowed_param_comparison_matches_owned_keys_bit_for_bit() {
    let planner = Planner::new();
    let st = ResolvedState::empty(render_stream_core::wire::LATEST);
    let values = [
        ParamValue::Nil,
        ParamValue::Tex(1),
        ParamValue::Tex(2),
        ParamValue::Scalar(0.0),
        ParamValue::Scalar(-0.0),
        ParamValue::Scalar(f64::NAN),
        ParamValue::Scalar(f64::from_bits(f64::NAN.to_bits() + 1)),
        ParamValue::Flat(vec![0.0]),
        ParamValue::Flat(vec![-0.0]),
        ParamValue::Flat(vec![f64::NAN, 1.0]),
        ParamValue::Nested {
            components: 1,
            values: vec![0.0],
        },
        ParamValue::Nested {
            components: 2,
            values: vec![0.0],
        },
    ];
    for ty in [
        VariantType::Float,
        VariantType::PackedFloat64Array,
        VariantType::Rid,
    ] {
        for a in &values {
            for b in &values {
                let p = Param {
                    name: "value".into(),
                    ty,
                    value: a.clone(),
                };
                let q = Param {
                    value: b.clone(),
                    ..p.clone()
                };
                let key = planner.param(&st, &p).1;
                assert_eq!(
                    planner.param_matches(&st, &q, &key),
                    key == planner.param(&st, &q).1
                );
            }
        }
    }
}

pub(super) fn particle_scene() -> ResolvedState {
    let mut st = state();
    let mut emitter = super::tests::emitter();
    emitter.process_material = Some(101);
    emitter.restarts = 1;
    emitter.process_requests = 1;
    st.particles.insert(1, emitter);
    st.canvases.insert(
        1,
        Canvas {
            id: 1,
            origin: Origin::RootQuery,
            root: true,
            attached: true,
            layer: 0,
            sublayer: 0,
            items: vec![200],
            xform: IDENTITY,
            modulate: WHITE,
        },
    );
    let rect = Command::Rect {
        aa: false,
        rect: [1.0, 2.0, 3.0, 4.0],
        color: WHITE,
    };
    st.items.insert(
        200,
        Item {
            id: 200,
            origin: Origin::Created,
            parent: Some(Parent {
                kind: ParentKind::Canvas,
                id: 1,
            }),
            children: vec![],
            visible: true,
            draw_index: 0,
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
            instance_params: vec![],
            canvas_group: None,
            copy_to_backbuffer: None,
            use_identity_transform: false,
            skeleton: None,
            light_mask: 1,
            content_version: 1,
            xform: IDENTITY,
            modulate: WHITE,
            self_modulate: WHITE,
            custom_rect_rect: [0.0; 4],
            commands: Commands {
                list: vec![
                    rect.clone(),
                    Command::Particles {
                        particles: 1,
                        tex: None,
                    },
                    rect,
                ],
                ..Commands::default()
            },
        },
    );
    st
}

#[test]
fn undrawn_particle_items_keeps_emitters_variants_and_other_canvas_ops() {
    let mut st = particle_scene();
    let provided = HashMap::new();
    let library = HashMap::from([(
        st.shaders[&10].hash.unwrap().to_hex(),
        Library::Ok(CODE.into()),
    )]);
    let dynamic = DynamicMeshes::default();
    let multimeshes = MmStore::default();
    let emits = [ParticleEmit::from_wire(1, 1, 31, &[1.0; 23])];
    let payloads = Payloads {
        provided: &provided,
        library: &library,
        dynamic: &dynamic,
        multimeshes: &multimeshes,
        particle_emits: &emits,
    };
    let mut honest = gl();
    let mut sabotaged = gl();
    sabotaged.sab = Sabotage::parse("undrawn-particle-items");
    for planner in [&mut honest, &mut sabotaged] {
        planner.begin_session(&mut OpBuf::default(), WHITE, IDENTITY, 1);
    }
    for round in 0..2 {
        honest.full_scan = true;
        sabotaged.full_scan = true;
        let mut a = OpBuf::default();
        let mut b = OpBuf::default();
        honest
            .apply(&st, &payloads, &mut a, &mut Vt::new())
            .unwrap();
        sabotaged
            .apply(&st, &payloads, &mut b, &mut Vt::new())
            .unwrap();
        assert_eq!(honest.particles.len(), 1);
        assert_eq!(sabotaged.particles.len(), 1);
        assert_eq!(honest.process_variants.len(), 1);
        assert_eq!(sabotaged.process_variants.len(), 1);
        let item = RidRef::Item(honest.items[&200].handle).word();
        let emitter = RidRef::Particles(honest.particles[&1].handle).word();
        let add = [Op::AddParticles as u32, item, emitter, RidRef::None.word()];
        let at = a
            .words
            .windows(4)
            .position(|w| w == add)
            .expect("honest particle draw");
        assert!(
            !b.words.windows(4).any(|w| w == add),
            "undrawn-particle-items must omit AddParticles"
        );
        a.words.drain(at..at + 4);
        // The complete remaining stream includes every emitter setter, restart, process request,
        // emit, shader variant, parameter setter, and canvas command on either side of the draw.
        assert_eq!(
            a.words, b.words,
            "round {round}: only AddParticles may differ"
        );
        assert_eq!(a.arena, b.arena, "round {round}: arena must be identical");
        if round > 0 {
            assert!(b
                .words
                .windows(2)
                .any(|w| w == [Op::ParticlesRestart as u32, emitter]));
            assert!(b.words.windows(3).any(|w| w
                == [
                    Op::ParticlesSetFloat as u32,
                    emitter,
                    ops::PT_FLOAT_REQUEST_PROCESS_TIME
                ]));
        }
        assert!(b
            .words
            .windows(2)
            .any(|w| w == [Op::ParticlesEmit as u32, emitter]));
        if round == 0 {
            assert!(b
                .words
                .windows(2)
                .any(|w| w == [Op::ParticlesCreate as u32, honest.particles[&1].handle]));
        }
        st.items.get_mut(&200).unwrap().content_version += 1;
        let emitter = st.particles.get_mut(&1).unwrap();
        emitter.restarts += 1;
        emitter.process_requests += 1;
        emitter.floats.as_mut().unwrap().speed_scale = 2.0;
    }
}

#[test]
fn material_time_policy_steps_pins_and_preserves_live_precision() {
    use render_stream_core::apply::ShaderTime;
    fn time_bits(planner: &Planner) -> u64 {
        let key = &planner.materials[&101]
            .params
            .iter()
            .find(|(name, _)| name.as_ref() == render_stream_core::apply::programs::HOST_TIME_PARAM)
            .unwrap()
            .1;
        match key {
            ParamKey::Val(VariantType::Float, ParamBits::Nums(nums, _)) => nums[0],
            _ => panic!("TIME must be a float"),
        }
    }
    let mut st = state();
    let mut planner = Planner::new();
    planner.policy.shader_time = ShaderTime::Quantised { hz: 20 };
    st.shader_time = Some(1234.001);
    reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(time_bits(&planner), 1234.0_f64.to_bits());
    st.shader_time = Some(1234.049999);
    let (_, counters) = reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(time_bits(&planner), 1234.0_f64.to_bits());
    assert_eq!(counters.param_sets, 0);
    st.shader_time = Some(1234.051);
    let (_, counters) = reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(time_bits(&planner), 1234.05_f64.to_bits());
    assert_eq!(counters.param_sets, 3);
    planner.policy.shader_time = ShaderTime::Live;
    st.shader_time = Some(1.234567890123);
    reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(time_bits(&planner), st.shader_time.unwrap().to_bits());
    planner.policy.shader_time = ShaderTime::Pinned;
    reconcile(&mut planner, &st, CODE, &Touched::default());
    let pin = time_bits(&planner);
    st.shader_time = Some(7.0);
    reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(time_bits(&planner), pin);
    st.shader_time = None;
    reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(time_bits(&planner), 0.0_f64.to_bits());
    st.shader_time = Some(7.0);
    reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(time_bits(&planner), pin);
    planner.sab.shader_time_frozen = true;
    reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(time_bits(&planner), 0.0_f64.to_bits());
}

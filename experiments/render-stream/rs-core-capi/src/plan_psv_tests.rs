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
    let mut st = ResolvedState::empty(12);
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
        version: 12,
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
fn gl() -> Planner {
    let mut planner = Planner::new();
    planner.gl_compatibility = true;
    planner
}

#[test]
fn two_vectors_share_equal_values_and_skip_folded_params() {
    let st = state();
    let mut planner = gl();
    let (ops, c) = reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(c.process_variants_created, 2);
    assert_eq!(c.process_variants_resident, 2);
    assert_eq!(planner.process_variants.len(), 2);
    assert_eq!(
        planner.materials[&101].shader,
        planner.materials[&103].shader
    );
    assert_ne!(
        planner.materials[&101].shader,
        planner.materials[&102].shader
    );
    assert_eq!(
        planner
            .process_variants
            .values()
            .map(|v| v.refs)
            .sum::<usize>(),
        3
    );
    assert_eq!(c.param_sets, 6, "only strength and host time, per material");
    for material in planner.materials.values() {
        assert!(!material.params.iter().any(|p| &*p.0 == "use_tex_param"));
    }
    let text = String::from_utf8_lossy(&ops.arena);
    assert!(text.contains("const bool use_tex_param[2] = bool[2](true, false);"));
    assert!(text.contains("const bool use_tex_param[2] = bool[2](false, false);"));
    assert!(text.contains("const bool use_color_ramp = true;"));
    assert!(!text.contains("texture(curve, vec2(TIME))"));
    assert!(text.contains(render_stream_core::apply::programs::NO_SUBPARTICLE_FN));
    let (ops, c) = reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(c.process_variants_created, 0);
    assert_eq!(c.process_variants_freed, 0);
    assert!(ops.words.is_empty());
}

#[test]
fn switch_change_rebinds_and_frees_only_after_last_reference() {
    let mut st = state();
    let mut planner = gl();
    reconcile(&mut planner, &st, CODE, &Touched::default());
    let old = planner.materials[&102].shader.unwrap();
    st.materials.get_mut(&102).unwrap().params[0].value = ParamValue::Flat(vec![0.0, 0.0]);
    let (ops, c) = reconcile(&mut planner, &st, CODE, &change_material(102));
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
    st.materials.get_mut(&101).unwrap().params[0].value = ParamValue::Flat(vec![0.0, 1.0]);
    let (_, c) = reconcile(&mut planner, &st, CODE, &change_material(101));
    assert_eq!(c.process_variants_created, 1);
    assert_eq!(
        c.process_variants_freed, 0,
        "two materials still use the old vector"
    );
}

#[test]
fn replacement_invalidates_all_variants_and_dispose_frees_every_rid() {
    let mut st = state();
    let mut planner = gl();
    reconcile(&mut planner, &st, CODE, &Touched::default());
    let old: BTreeSet<_> = planner
        .process_variants
        .values()
        .map(|v| v.handle)
        .collect();
    st.shaders.get_mut(&10).unwrap().hash = Some(Hash([2; 32]));
    let mut touched = Touched::default();
    touched.shaders.insert(10);
    let (ops, c) = reconcile(&mut planner, &st, &format!("{CODE}\n// new code"), &touched);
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
    let mut st = state();
    let mut planner = gl();
    reconcile(&mut planner, &st, CODE, &Touched::default());
    st.materials.remove(&102);
    let (_, c) = reconcile(&mut planner, &st, CODE, &change_material(102));
    assert_eq!(c.process_variants_freed, 1);
    assert_eq!(c.process_variants_resident, -1);
    planner.sab = Sabotage::parse("no-process-variants");
    let (_, c) = reconcile(&mut planner, &st, CODE, &Touched::default());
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
    let mut st = state();
    let mut delta = gl();
    let mut full = gl();
    full.full_scan = true;
    for index in 0..4 {
        st.materials.get_mut(&102).unwrap().params[0].value =
            ParamValue::Flat(vec![(index % 2) as f64, 0.0]);
        let (a, _) = reconcile(&mut delta, &st, CODE, &change_material(102));
        let (b, _) = reconcile(&mut full, &st, CODE, &change_material(102));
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
    let (_, c) = reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(c.process_variants_created, 3);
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
fn folded_switch_clears_previously_sent_uniform_across_code_changes() {
    for supplied_when_folded in [false, true] {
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

        if !supplied_when_folded {
            st.materials.get_mut(&101).unwrap().params.clear();
        }
        st.shaders.get_mut(&10).unwrap().hash = Some(Hash([2; 32]));
        let mut touched = change_material(101);
        touched.shaders.insert(10);
        let folded =
            "shader_type particles; uniform bool use_color_ramp = false; void process() {}";
        let (second, c) = reconcile(&mut planner, &st, folded, &touched);
        assert_eq!(c.process_variants_created, 1);
        assert_eq!(
            c.param_sets, 1,
            "count the nil reset of the previously sent switch"
        );
        assert!(!planner.materials[&101]
            .params
            .iter()
            .any(|p| &*p.0 == "use_color_ramp"));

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
            "a previously sent switch needs a nil reset (supplied={supplied_when_folded})"
        );
        assert!(planner.process_variants.is_empty());
    }
}

#[test]
fn shader_removal_frees_every_variant() {
    let st = state();
    let mut planner = gl();
    reconcile(&mut planner, &st, CODE, &Touched::default());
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
    let mut st = state();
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
    let (_, c) = reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(c.default_texture_sets, 3, "base plus both variants");
    st.shaders.get_mut(&10).unwrap().default_textures.clear();
    let (_, c) = reconcile(&mut planner, &st, CODE, &Touched::default());
    assert_eq!(c.default_texture_sets, 3, "clear base plus both variants");
    assert_eq!(c.process_variants_created, 0);
}

#[test]
fn gl_op_stream_contains_folded_constants() {
    let mut planner = Planner::new();
    planner.gl_compatibility = true;
    let (ops, _) = reconcile(&mut planner, &state(), CODE, &Touched::default());
    let code = String::from_utf8_lossy(&ops.arena);
    assert!(code.contains("const bool use_tex_param[2] = bool[2](true, false);"));
    assert!(code.contains("const bool use_color_ramp = true;"));
}

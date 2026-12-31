use super::*;

fn apply(p: &mut Planner, st: &ResolvedState, time: f64, emits: &[ParticleEmit]) -> Vec<u32> {
    p.particle_time = time;
    let mut ops = OpBuf::default();
    let library = HashMap::from([(
        Hash([1; 32]).to_hex(),
        Library::Ok("shader_type particles; // Synthetic\nvoid process() {}".into()),
    )]);
    let payloads = Payloads {
        provided: &HashMap::new(),
        library: &library,
        dynamic: &DynamicMeshes::default(),
        multimeshes: &MmStore::default(),
        particle_emits: emits,
    };
    p.apply(st, &payloads, &mut ops, &mut Vt::new()).unwrap();
    p.full_scan = false;
    ops.words
}

fn scene(on: bool) -> (Planner, ResolvedState) {
    let mut p = Planner::new();
    p.begin_session(&mut OpBuf::default(), WHITE, IDENTITY, 1);
    p.static_particles = on;
    p.full_scan = true;
    let mut st = psv_tests::particle_scene();
    let e = st.particles.get_mut(&1).unwrap();
    e.restarts = 0;
    st.shaders.clear();
    st.materials.get_mut(&101).unwrap().shader = None;
    (p, st)
}

fn calls(words: &[u32], expected: &[u32]) -> usize {
    words
        .windows(expected.len())
        .filter(|w| *w == expected)
        .count()
}

fn float(rid: u32, field: u32, value: f32) -> [u32; 4] {
    [Op::ParticlesSetFloat as u32, rid, field, value.to_bits()]
}

#[test]
fn static_particles_first_sight_and_setting_changes() {
    let (mut p, mut st) = scene(true);
    let first = apply(&mut p, &st, 0.0, &[]);
    let rid = RidRef::Particles(p.particles[&1].handle).word();
    let restart = [Op::ParticlesRestart as u32, rid];
    assert_eq!(
        calls(&first, &float(rid, ops::PT_FLOAT_PRE_PROCESS_TIME, 1.0)),
        1
    );
    assert_eq!(
        calls(&first, &float(rid, ops::PT_FLOAT_SPEED_SCALE, 0.0)),
        1
    );
    assert_eq!(calls(&first, &restart), 1);
    assert!(apply(&mut p, &st, 10.0, &[]).is_empty());

    let e = st.particles.get_mut(&1).unwrap();
    e.version += 1;
    let f = e.floats.as_mut().unwrap();
    f.emission_transform[9] = 2.0;
    f.emitter_velocity[0] = 3.0;
    let motion = apply(&mut p, &st, 11.0, &[]);
    assert_eq!(
        calls(&motion, &[Op::ParticlesSetEmissionTransform as u32, rid]),
        1
    );
    assert_eq!(
        calls(&motion, &[Op::ParticlesSetEmitterVelocity as u32, rid]),
        1
    );
    assert_eq!(calls(&motion, &restart), 0);

    let f = st.particles.get_mut(&1).unwrap().floats.as_mut().unwrap();
    f.lifetime = 3.0;
    f.speed_scale = 2.0;
    assert_eq!(
        apply(&mut p, &st, 12.0, &[]),
        [
            float(rid, ops::PT_FLOAT_LIFETIME, 3.0).as_slice(),
            &float(rid, ops::PT_FLOAT_PRE_PROCESS_TIME, 3.0),
            &restart,
        ]
        .concat()
    );
    st.particles.get_mut(&1).unwrap().restarts += 1;
    assert_eq!(apply(&mut p, &st, 13.0, &[]), restart);
    st.materials.get_mut(&101).unwrap().version += 1;
    assert_eq!(apply(&mut p, &st, 14.0, &[]), restart);
}

#[test]
fn static_particles_clear_even_with_tiny_preprocess() {
    for wire in [1e-5, 1e-6] {
        let (mut p, mut st) = scene(true);
        let e = st.particles.get_mut(&1).unwrap();
        e.floats.as_mut().unwrap().pre_process_time = wire;
        let held = apply(&mut p, &st, 0.0, &[]);
        let rid = RidRef::Particles(p.particles[&1].handle).word();
        let field = ops::PT_FLOAT_PRE_PROCESS_TIME;
        let setter = held
            .windows(4)
            .find(|w| w[..3] == [Op::ParticlesSetFloat as u32, rid, field])
            .unwrap();
        let sent = f32::from_bits(setter[3]);
        assert!(f64::from(sent) > 0.00001, "sent {sent} for {wire}");
        p.static_particles = false;
        let live = apply(&mut p, &st, 0.1, &[]);
        assert_eq!(calls(&live, &float(rid, field, wire)), 1);
    }
}

#[test]
fn static_particles_restore_emission_before_restart_near_lifetime() {
    for preprocess in [0.0, 0.9999999] {
        let (mut p, mut st) = scene(true);
        let e = st.particles.get_mut(&1).unwrap();
        e.one_shot = true;
        e.fixed_fps = 60;
        e.floats.as_mut().unwrap().pre_process_time = preprocess;
        apply(&mut p, &st, 0.0, &[]);
        let e = st.particles.get_mut(&1).unwrap();
        e.restarts += 1;
        e.floats.as_mut().unwrap().pre_process_time = 0.0;
        let w = apply(&mut p, &st, 0.1, &[]);
        let rid = RidRef::Particles(p.particles[&1].handle).word();
        let restart = [Op::ParticlesRestart as u32, rid];
        let emit = [Op::ParticlesSetBool as u32, rid, ops::PT_BOOL_EMITTING, 1];
        assert_eq!(calls(&w, &restart), 1);
        let before = w.windows(2).position(|op| op == restart).unwrap();
        let expected = usize::from(preprocess > 0.0);
        assert_eq!(calls(&w, &emit), expected);
        assert_eq!(calls(&w[..before], &emit), expected);
    }
}

#[test]
fn static_particles_hold_variable_rate_shaders() {
    for gl in [false, true] {
        for (poses, fps) in [(0, 30), (1, 30), (2, 60)] {
            let (mut p, mut st) = scene(true);
            p.gl_compatibility = gl;
            let e = st.particles.get_mut(&1).unwrap();
            e.fixed_fps = 0;
            e.trails = poses > 0;
            e.trail_poses = poses;
            let f = e.floats.as_mut().unwrap();
            f.trail_length = 0.5;
            f.trail_poses = vec![[0.0; 12]; poses as usize];
            let first = apply(&mut p, &st, 0.0, &[]);
            let rid = RidRef::Particles(p.particles[&1].handle).word();
            let rate = |value| {
                [
                    Op::ParticlesSetInt as u32,
                    rid,
                    ops::PT_INT_FIXED_FPS,
                    value,
                    0,
                ]
            };
            let restart = [Op::ParticlesRestart as u32, rid];
            assert_eq!(calls(&first, &rate(fps)), 1);
            assert!(apply(&mut p, &st, 0.1, &[]).is_empty());
            p.static_particles = false;
            let live = apply(&mut p, &st, 0.2, &[]);
            assert_eq!(calls(&live, &rate(0)), 1);
            assert_eq!(calls(&live, &restart), 1);
            p.static_particles = true;
            let held = apply(&mut p, &st, 0.3, &[]);
            assert_eq!(calls(&held, &rate(fps)), 1);
            assert_eq!(calls(&held, &restart), 1);
        }
    }
}

#[test]
fn static_particles_restore_emission_after_live_emit() {
    let (mut p, mut st) = scene(false);
    apply(&mut p, &st, 0.0, &[]);
    let rid = RidRef::Particles(p.particles[&1].handle).word();
    st.particles.get_mut(&1).unwrap().emits += 1;
    let emit = [ParticleEmit::from_wire(1, 0, 31, &[1.0; 23])];
    let live = apply(&mut p, &st, 0.1, &emit);
    assert_eq!(calls(&live, &[Op::ParticlesEmit as u32, rid]), 1);
    assert!(apply(&mut p, &st, 0.2, &[]).is_empty());
    let emitting = [Op::ParticlesSetBool as u32, rid, ops::PT_BOOL_EMITTING, 1];
    let restart = [Op::ParticlesRestart as u32, rid];
    p.static_particles = true;
    assert_eq!(
        apply(&mut p, &st, 0.3, &[]),
        [
            emitting.as_slice(),
            &float(rid, ops::PT_FLOAT_PRE_PROCESS_TIME, 1.0),
            &float(rid, ops::PT_FLOAT_SPEED_SCALE, 0.0),
            &restart,
        ]
        .concat()
    );
    p.static_particles = false;
    assert_eq!(calls(&apply(&mut p, &st, 0.4, &[]), &emitting), 0);
}

#[test]
fn static_particles_toggle_consumes_requests_and_emits_without_replay() {
    let (mut p, mut st) = scene(false);
    apply(&mut p, &st, 0.0, &[]);
    let rid = RidRef::Particles(p.particles[&1].handle).word();
    let restart = [Op::ParticlesRestart as u32, rid];
    let request = float(rid, ops::PT_FLOAT_REQUEST_PROCESS_TIME, 0.75);
    let emit = [ParticleEmit::from_wire(1, 0, 31, &[1.0; 23])];
    let e = st.particles.get_mut(&1).unwrap();
    e.process_requests += 1;
    e.floats.as_mut().unwrap().request_process_time = 0.75;
    assert_eq!(apply(&mut p, &st, 0.1, &[]), request);
    p.static_particles = true;
    assert_eq!(
        apply(&mut p, &st, 0.2, &[]),
        [
            float(rid, ops::PT_FLOAT_PRE_PROCESS_TIME, 1.0).as_slice(),
            &float(rid, ops::PT_FLOAT_SPEED_SCALE, 0.0),
            &float(rid, ops::PT_FLOAT_REQUEST_PROCESS_TIME, 0.0),
            &restart,
        ]
        .concat()
    );
    let e = st.particles.get_mut(&1).unwrap();
    e.version += 1;
    e.emits += 1;
    e.process_requests += 1;
    e.floats.as_mut().unwrap().request_process_time = 0.5;
    assert!(apply(&mut p, &st, 0.3, &emit).is_empty());
    let f = st.particles.get_mut(&1).unwrap().floats.as_mut().unwrap();
    f.speed_scale = 2.0;
    f.pre_process_time = 100.0;
    assert_eq!(
        apply(&mut p, &st, 0.4, &[]),
        [
            float(rid, ops::PT_FLOAT_PRE_PROCESS_TIME, 2.0).as_slice(),
            &restart,
        ]
        .concat()
    );
    p.static_particles = false;
    assert_eq!(
        apply(&mut p, &st, 0.5, &[]),
        [
            float(rid, ops::PT_FLOAT_PRE_PROCESS_TIME, 100.0).as_slice(),
            &float(rid, ops::PT_FLOAT_SPEED_SCALE, 2.0),
            &restart,
        ]
        .concat()
    );
    let e = st.particles.get_mut(&1).unwrap();
    e.process_requests += 1;
    e.floats.as_mut().unwrap().request_process_time = 0.75;
    let live = apply(&mut p, &st, 0.6, &emit);
    assert_eq!(calls(&live, &request), 1);
    assert_eq!(calls(&live, &[Op::ParticlesEmit as u32, rid]), 1);
}

#[test]
fn static_particles_count_burst_while_shader_is_synthetic() {
    check_synthetic_burst(false, false);
}

#[test]
fn static_particles_restart_burst_while_shader_is_synthetic() {
    check_synthetic_burst(false, true);
}

#[test]
fn static_particles_keep_burst_across_synthetic_interval() {
    check_synthetic_burst(true, false);
}

fn check_synthetic_burst(initially_drawn: bool, restart: bool) {
    let (mut p, _) = scene(true);
    let mut st = psv_tests::particle_scene();
    let e = st.particles.get_mut(&1).unwrap();
    e.one_shot = true;
    e.floats.as_mut().unwrap().explosiveness = 1.0;
    let set_shader = |st: &mut ResolvedState, shader| {
        let m = st.materials.get_mut(&101).unwrap();
        m.shader = shader;
        m.version += 1;
    };
    if initially_drawn {
        set_shader(&mut st, None);
        apply(&mut p, &st, 0.0, &[]);
        assert!(p.particles.contains_key(&1));
        set_shader(&mut st, Some(10));
        p.full_scan = true;
    }
    apply(&mut p, &st, if initially_drawn { 0.5 } else { 0.0 }, &[]);
    assert!(p.synthetic_shaders.contains(&10));
    assert!(!p.particles.contains_key(&1));
    if restart {
        st.particles.get_mut(&1).unwrap().restarts += 1;
        apply(&mut p, &st, 1.5, &[]);
    }
    set_shader(&mut st, None);
    check_first_draw(&mut p, &st, restart);
}

#[test]
fn static_particles_expire_before_first_draw() {
    check_unsupported_parent(false);
}

#[test]
fn static_particles_count_restart_before_first_draw() {
    check_unsupported_parent(true);
}

fn check_unsupported_parent(restart: bool) {
    let (mut p, mut st) = scene(true);
    let e = st.particles.get_mut(&1).unwrap();
    e.one_shot = true;
    e.floats.as_mut().unwrap().explosiveness = 1.0;
    let mut parent = tests::emitter();
    parent.id = 2;
    parent.status = EntryStatus::Unsupported;
    parent.reason = Some("unknown_material");
    parent.subemitter = Some(1);
    st.particles.insert(2, parent);
    let item = st.items.get_mut(&200).unwrap();
    let drawn = item.commands.clone();
    item.commands.list = vec![Command::Particles {
        particles: 2,
        tex: None,
    }];
    apply(&mut p, &st, 0.0, &[]);
    assert!(p.particles.is_empty());
    if restart {
        st.particles.get_mut(&1).unwrap().restarts += 1;
        apply(&mut p, &st, 1.5, &[]);
    }
    let item = st.items.get_mut(&200).unwrap();
    item.commands = drawn;
    item.content_version += 1;
    check_first_draw(&mut p, &st, restart);
}

fn check_first_draw(p: &mut Planner, st: &ResolvedState, restart: bool) {
    p.full_scan = true;
    let ready = apply(p, st, 2.0, &[]);
    let rid = RidRef::Particles(p.particles[&1].handle).word();
    let item = RidRef::Item(p.items[&200].handle).word();
    let add = [Op::AddParticles as u32, item, rid];
    assert_eq!(calls(&ready, &add), usize::from(restart));
    if restart {
        assert!(apply(p, st, 2.499, &[]).is_empty());
        let end = apply(p, st, 2.5, &[]);
        assert_eq!(calls(&end, &[Op::ItemClear as u32, item]), 1);
        assert_eq!(calls(&end, &add), 0);
    }
}

#[test]
fn static_particles_measure_from_emitting_edge_even_when_live() {
    let (mut p, mut st) = scene(false);
    let e = st.particles.get_mut(&1).unwrap();
    e.one_shot = true;
    e.emitting = false;
    apply(&mut p, &st, 0.0, &[]);
    st.particles.get_mut(&1).unwrap().emitting = true;
    apply(&mut p, &st, 10.0, &[]);
    p.static_particles = true;
    let rid = RidRef::Particles(p.particles[&1].handle).word();
    let item = RidRef::Item(p.items[&200].handle).word();
    let clear = [Op::ItemClear as u32, item];
    let on = apply(&mut p, &st, 11.0, &[]);
    assert_eq!(
        calls(
            &on,
            &[Op::ParticlesSetBool as u32, rid, ops::PT_BOOL_EMITTING, 1]
        ),
        1
    );
    assert_eq!(calls(&on, &clear), 0);
    st.particles.get_mut(&1).unwrap().seed += 1;
    let changed = apply(&mut p, &st, 11.5, &[]);
    assert_eq!(calls(&changed, &[Op::ParticlesRestart as u32, rid]), 1);
    assert_eq!(calls(&changed, &clear), 0);
    assert_eq!(calls(&apply(&mut p, &st, 12.0, &[]), &clear), 1);
}

#[test]
fn static_particles_expire_and_restore_retained_draws() {
    for explosiveness in [0.0, 1.0] {
        let (mut p, mut st) = scene(true);
        let e = st.particles.get_mut(&1).unwrap();
        e.one_shot = true;
        e.floats.as_mut().unwrap().explosiveness = explosiveness;
        let first = apply(&mut p, &st, 0.0, &[]);
        let rid = RidRef::Particles(p.particles[&1].handle).word();
        let item = RidRef::Item(p.items[&200].handle).word();
        let add = [Op::AddParticles as u32, item, rid];
        let clear = [Op::ItemClear as u32, item];
        assert_eq!(calls(&first, &add), 1);
        let end = 2.0 - f64::from(explosiveness);
        assert!(apply(&mut p, &st, end - 0.001, &[]).is_empty());
        let expired = apply(&mut p, &st, end, &[]);
        assert_eq!(calls(&expired, &clear), 1);
        assert_eq!(calls(&expired, &[Op::AddRect as u32, item]), 2);
        assert_eq!(calls(&expired, &add), 0);
        assert!(apply(&mut p, &st, 2.9, &[]).is_empty());
        st.particles.get_mut(&1).unwrap().restarts += 1;
        let restarted = apply(&mut p, &st, 3.0, &[]);
        assert_eq!(calls(&restarted, &[Op::ParticlesRestart as u32, rid]), 1);
        assert_eq!(calls(&restarted, &add), 1);
        assert!(apply(&mut p, &st, 3.0 + end - 0.001, &[]).is_empty());
        assert_eq!(calls(&apply(&mut p, &st, 3.0 + end, &[]), &clear), 1);
        p.static_particles = false;
        assert_eq!(calls(&apply(&mut p, &st, 10.0, &[]), &add), 1);
    }
}

#[test]
fn process_shader_without_hash_is_skipped_until_code_arrives() {
    let (mut p, _) = scene(false);
    let mut st = psv_tests::particle_scene();
    let original = st.shaders[&10].clone();
    let library = HashMap::from([(
        Hash([1; 32]).to_hex(),
        Library::Ok("shader_type particles; void process() {}".into()),
    )]);
    let payloads = Payloads {
        provided: &HashMap::new(),
        library: &library,
        dynamic: &DynamicMeshes::default(),
        multimeshes: &MmStore::default(),
        particle_emits: &[],
    };
    for (i, available) in [false, true, false].into_iter().enumerate() {
        let mut shader = original.clone();
        shader.version += i as i64;
        if !available {
            shader.mode = None;
            shader.source = None;
            shader.hash = None;
            shader.builtin = None;
            shader.payload_bytes = 0;
        }
        st.shaders.insert(10, shader);
        let mut stats = Vt::new();
        let mut ops = OpBuf::default();
        p.apply(&st, &payloads, &mut ops, &mut stats).unwrap();
        assert_eq!(p.particles.contains_key(&1), available);
        let skipped = b"synthetic_skipped";
        assert_eq!(
            stats.out.windows(skipped.len()).any(|w| w == skipped),
            !available
        );
        if i == 2 {
            assert!(ops.words.contains(&(Op::FreeRid as u32)));
        }
    }
}

#[test]
fn process_shader_requires_resident_code() {
    let (mut p, _) = scene(false);
    let st = psv_tests::particle_scene();
    let mut ops = OpBuf::default();
    let mut observed = Vec::new();
    for available in [false, true] {
        let mut library = HashMap::new();
        if available {
            library.insert(
                Hash([1; 32]).to_hex(),
                Library::Ok("shader_type particles; void process() {}".into()),
            );
        }
        let payloads = Payloads {
            provided: &HashMap::new(),
            library: &library,
            dynamic: &DynamicMeshes::default(),
            multimeshes: &MmStore::default(),
            particle_emits: &[],
        };
        p.apply(&st, &payloads, &mut ops, &mut Vt::new()).unwrap();
        observed.push(p.particles.contains_key(&1));
    }
    assert_eq!(observed, [false, true]);
}

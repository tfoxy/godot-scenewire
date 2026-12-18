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

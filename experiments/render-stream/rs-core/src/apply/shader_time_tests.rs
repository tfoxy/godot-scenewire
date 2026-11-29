use super::*;

fn applier() -> Applier {
    Applier::new(Viewport {
        width: 64,
        height: 32,
        clear: [0.0; 4],
        global_xform: geom::IDENTITY,
        cull_mask: u32::MAX,
        format: gsw_canvas_draw_list::Format::Rgb10A2,
    })
}

#[test]
fn quantised_policy_applies_steps_before_float_narrowing() {
    let mut a = applier();
    a.policy.shader_time = ShaderTime::Quantised { hz: 20 };
    let mut state = ResolvedState::empty(10);
    let payloads = PayloadStore::default();
    for (t, q) in [
        (1.001, 1.0_f32),
        (1.049999, 1.0),
        (1.05, 1.05),
        (1234.049999, 1234.0),
    ] {
        state.shader_time = Some(t);
        a.apply(&state, &TxDelta::default(), &payloads);
        assert_eq!(a.list.shader_time.to_bits(), q.to_bits());
    }
    a.policy.shader_time = ShaderTime::Live;
    a.apply(&state, &TxDelta::default(), &payloads);
    assert_eq!(
        a.list.shader_time.to_bits(),
        (1234.049999_f64 as f32).to_bits()
    );
}

#[test]
fn pinned_policy_captures_first_available_time_and_freeze_has_priority() {
    let mut a = applier();
    a.policy.shader_time = ShaderTime::Pinned;
    let mut state = ResolvedState::empty(10);
    let payloads = PayloadStore::default();
    a.apply(&state, &TxDelta::default(), &payloads);
    assert_eq!(a.pinned_shader_time, None);
    state.shader_time = Some(1.234567890123);
    a.apply(&state, &TxDelta::default(), &payloads);
    let pin = a.list.shader_time;
    state.shader_time = Some(7.0);
    assert!(a.reapply(&state, &payloads));
    assert_eq!(a.list.shader_time.to_bits(), pin.to_bits());
    a.sabotage.shader_time_frozen = true;
    a.apply(&state, &TxDelta::default(), &payloads);
    assert_eq!(a.list.shader_time, 0.0);
}

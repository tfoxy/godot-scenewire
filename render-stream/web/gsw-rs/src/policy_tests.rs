//! Render policy parsing and setter tests.

use super::*;

#[test]
fn policy_json_defaults_steps_and_errors() {
    let off = parse_policy("{}").unwrap();
    assert_eq!(off.shader_time, ShaderTime::Live);
    assert_eq!(off.damage, DamagePreset::Off);
    assert_eq!(off.caps, ExecCaps::DAMAGE);
    let p =
        parse_policy(r#"{ "shader_time": {"quantised": 20}, "damage": "stepped" }"#).unwrap();
    assert_eq!(p.shader_time, ShaderTime::Quantised { hz: 20 });
    assert_eq!(p.damage, DamagePreset::Stepped);
    assert_eq!(
        parse_policy(r#"{"shader_time":{"quantised":0}}"#)
            .unwrap()
            .shader_time,
        ShaderTime::Live
    );
    assert_eq!(
        parse_policy(r#"{"shader_time":"pinned"}"#)
            .unwrap()
            .shader_time,
        ShaderTime::Pinned
    );
    for json in [
        r#"{"caps":1}"#,
        r#"{"unknown":0}"#,
        r#"{"damage":"sttaic"}"#,
        r#"{"shader_time":{"quantised":65536}}"#,
        r#"{"shader_time":{"quantised":-1}}"#,
        r#"{"shader_time":{"quantised":20.5}}"#,
        r#"{"shader_time":{"quantised":020}}"#,
        r#"{"shader_time":{"quantised":20,"extra":0}}"#,
        r#"{"damage":"off","damage":"static"}"#,
        r#"{"damage":"off",}"#,
        r#"{"shader_time":true}"#,
        r#"{"shader_time":{"quantised":20}"#,
    ] {
        assert!(parse_policy(json).is_err(), "accepted {json}");
    }
}

#[test]
fn nested_policy_and_legacy_damage_share_state() {
    let p =
        parse_policy_options(r#"{"damage_redraw":true,"policy":{"damage":"off"}}"#).unwrap();
    assert_eq!(p.damage, DamagePreset::Off);
    let p = parse_policy_options(r#"{"damage_redraw":true}"#).unwrap();
    assert_eq!(p.damage, DamagePreset::Static);
    assert!(parse_policy_options(r#"{"policy":{"extra":true}}"#).is_err());
}

#[wasm_bindgen]
pub fn regression_policy_json() {
    policy_json_defaults_steps_and_errors();
}

#[wasm_bindgen]
pub fn regression_policy_options() {
    nested_policy_and_legacy_damage_share_state();
}

#[wasm_bindgen]
pub fn item_respecification_reaches_executor(canvas: JsValue) {
    let mut g = GswRs::new(canvas, "{}").unwrap();
    assert!(!g.opts.exec.respecify_items);

    g.set_respecify_items(true);
    assert_eq!(g.prepare_executor(), 0, "{}", g.error);
    assert!(g.executor.as_ref().unwrap().options().respecify_items);

    g.set_respecify_items(false);
    assert!(!g.executor.as_ref().unwrap().options().respecify_items);
    g.set_respecify_items(true);
    assert!(g.executor.as_ref().unwrap().options().respecify_items);
}

#[wasm_bindgen]
pub fn damage_limits_reach_executor(canvas: JsValue) {
    let mut g = GswRs::new(canvas, r#"{"policy":{"damage":"stepped"}}"#).unwrap();
    g.set_damage_limits(Some(2), None, Some(f32::INFINITY)).unwrap();
    assert_eq!(g.prepare_executor(), 0, "{}", g.error);
    let limits = g.executor.as_ref().unwrap().options().damage_limits.unwrap();
    assert_eq!(limits.regions_max, Some(2));
    assert_eq!(limits.calls_max, Some(f32::INFINITY));

    g.set_damage_limits(None, Some(0.3), None).unwrap();
    let options = g.executor.as_ref().unwrap().options();
    assert_eq!(options.damage_limits.unwrap().area_max, Some(0.3));
    assert_eq!(options.damage_preset, DamagePreset::Stepped);
    g.set_damage_redraw(false);
    g.set_damage_redraw(true);
    let options = g.executor.as_ref().unwrap().options();
    assert_eq!(options.damage_limits.unwrap().area_max, Some(0.3));
    g.set_damage_limits(None, None, None).unwrap();
    assert_eq!(g.executor.as_ref().unwrap().options().damage_limits, None);
}

#[test]
fn damage_limits_setter_validates_clears_and_survives_policy_changes() {
    let mut g = GswRs::new_without_canvas("{}").unwrap();
    assert_eq!(g.opts.exec.damage_limits, None);
    g.set_damage_limits(Some(1), Some(0.25), Some(f32::INFINITY)).unwrap();
    let set = g.opts.exec.damage_limits;
    assert_eq!(
        set,
        Some(PlanLimits {
            regions_max: Some(1),
            area_max: Some(0.25),
            calls_max: Some(f32::INFINITY),
        })
    );
    for (regions, area, calls) in [
        (Some(0), None, None),
        (Some(65), None, None),
        (None, Some(0.0), None),
        (None, Some(f32::NAN), None),
        (None, Some(f32::INFINITY), None),
        (None, None, Some(-1.0)),
        (None, None, Some(f32::NAN)),
    ] {
        assert!(g.set_damage_limits(regions, area, calls).is_err());
        assert_eq!(g.opts.exec.damage_limits, set);
    }
    g.set_damage_redraw(true);
    g.set_policy(r#"{"damage":"stepped"}"#).unwrap();
    assert_eq!(g.opts.exec.damage_preset, DamagePreset::Stepped);
    assert_eq!(g.opts.exec.damage_limits, set);
    g.set_damage_limits(None, None, None).unwrap();
    assert_eq!(g.opts.exec.damage_limits, None);
}

#[wasm_bindgen]
pub fn regression_policy_shims_and_atomic_setter() {
    let mut g =
        GswRs::new_without_canvas(r#"{"policy":{"shader_time":"pinned","damage":"static"}}"#)
            .unwrap();
    assert_eq!(g.opts.policy.shader_time, ShaderTime::Pinned);
    assert!(g.opts.exec.damage);
    assert_eq!(g.policy_caps(), ExecCaps::DAMAGE);
    g.applier = Some(Applier::new(Viewport {
        width: 64,
        height: 32,
        clear: [0.0; 4],
        global_xform: geom::IDENTITY,
        cull_mask: u32::MAX,
        format: Format::Rgba8,
    }));
    g.pinned_shader_time = Some(3.5);
    g.set_static_shaders(false);
    assert_eq!(g.opts.policy.shader_time, ShaderTime::Live);
    assert_eq!(g.pinned_shader_time, None);
    g.set_static_shaders(true);
    assert_eq!(g.opts.policy.shader_time, ShaderTime::Pinned);
    assert_eq!(
        g.applier.as_ref().unwrap().policy.shader_time,
        ShaderTime::Pinned
    );
    g.set_damage_redraw(false);
    assert_eq!(g.opts.policy.damage, DamagePreset::Off);
    g.set_policy(r#"{"shader_time":{"quantised":20},"damage":"stepped"}"#)
        .unwrap();
    assert_eq!(g.opts.policy.shader_time, ShaderTime::Quantised { hz: 20 });
    assert_eq!(g.opts.policy.damage, DamagePreset::Stepped);
    assert_eq!(g.applier.as_ref().unwrap().policy, g.opts.policy);
    assert!(g.opts.exec.damage);
    assert_eq!(g.opts.exec.damage_preset, DamagePreset::Stepped);
    let saved = g.opts.policy;
    assert!(g.set_policy(r#"{"unknown":1}"#).is_err());
    assert_eq!(g.opts.policy, saved);
    g.set_policy("{}").unwrap();
    assert_eq!(g.opts.policy.shader_time, ShaderTime::Live);
    assert_eq!(g.opts.policy.damage, DamagePreset::Off);
    assert!(!g.opts.exec.damage);
    assert_eq!(g.opts.exec.damage_preset, DamagePreset::Off);
}

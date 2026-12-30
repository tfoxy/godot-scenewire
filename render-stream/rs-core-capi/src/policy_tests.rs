use super::*;
use render_stream_core::apply::{DamagePreset, RenderPolicy, ShaderTime};

#[test]
fn static_particles_and_shader_time_toggle_independently() {
    unsafe {
        let h = rsc_new();
        assert!(!(*h).core.planner.static_particles);
        assert_eq!(rsc_set_static_particles(h, 1), 1);
        let pinned = RscPolicy {
            shader_time: 1,
            shader_time_hz: 0,
            damage: 0,
        };
        assert_eq!(rsc_set_policy(h, &pinned, 12), 1);
        assert!((*h).core.planner.static_particles);
        assert_eq!(rsc_set_static_particles(h, 0), 1);
        assert!(!(*h).core.planner.static_particles);
        assert_eq!((*h).core.planner.policy.shader_time, ShaderTime::Pinned);
        rsc_free(h);
    }
}

#[test]
fn policy_size_versioning_and_atomic_errors() {
    unsafe {
        let h = rsc_new();
        let full = RscPolicy {
            shader_time: 2,
            shader_time_hz: 20,
            damage: 2,
        };
        assert_eq!(rsc_policy_caps(h), 0);
        assert_eq!(rsc_set_policy(h, &full, 12), 1);
        assert_eq!(
            (*h).core.planner.policy.shader_time,
            ShaderTime::Quantised { hz: 20 }
        );
        assert_eq!((*h).core.planner.policy.damage, DamagePreset::Stepped);
        // Only four readable bytes: the missing frequency and damage fields must be off.
        let short = 2_u32;
        assert_eq!(rsc_set_policy(h, (&short as *const u32).cast(), 4), 1);
        assert_eq!((*h).core.planner.policy, RenderPolicy::default());
        assert_eq!(rsc_set_policy(h, &full, 3), 1);
        assert_eq!((*h).core.planner.policy, RenderPolicy::default());
        assert_eq!(rsc_set_policy(h, &full, 7), 1);
        assert_eq!((*h).core.planner.policy, RenderPolicy::default());
        assert_eq!(rsc_set_policy(h, &full, 8), 1);
        assert_eq!((*h).core.planner.policy.damage, DamagePreset::Off);
        let saved = (*h).core.planner.policy;
        let invalid = RscPolicy { damage: 42, ..full };
        assert_eq!(rsc_set_policy(h, &invalid, 12), 0);
        assert_eq!((*h).core.planner.policy, saved);
        let invalid_hz = RscPolicy {
            shader_time_hz: 65536,
            ..full
        };
        assert_eq!(rsc_set_policy(h, &invalid_hz, 12), 0);
        assert_eq!((*h).core.planner.policy, saved);
        assert_eq!(rsc_set_policy(h, std::ptr::null(), 4), 0);
        let extended = [2_u32, 20, 2, u32::MAX];
        assert_eq!(rsc_set_policy(h, extended.as_ptr().cast(), 16), 1);
        assert_eq!(
            (*h).core.planner.policy.shader_time,
            ShaderTime::Quantised { hz: 20 }
        );
        assert_eq!(rsc_policy_caps(h), 0);
        assert_eq!(rsc_set_policy(h, std::ptr::null(), 0), 1);
        assert_eq!((*h).core.planner.policy, RenderPolicy::default());
        rsc_free(h);
    }
}

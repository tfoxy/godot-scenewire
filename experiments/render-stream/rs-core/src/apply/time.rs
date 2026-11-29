//! Shared shader TIME selection on the host's f64 time base.

use super::ShaderTime;

/// Select TIME before an executor narrows it to its uniform precision. Callers own the pin so
/// rebuilding an applier can retain it. A missing TIME returns zero without changing that pin.
/// Zero Hz is Live. Diagnostic freezing takes priority over every policy.
#[inline]
pub fn shader_time_policy(
    time: Option<f64>,
    policy: ShaderTime,
    pinned: Option<f64>,
    frozen: bool,
) -> f64 {
    if frozen {
        return 0.0;
    }
    let Some(time) = time else {
        return 0.0;
    };
    match policy {
        ShaderTime::Quantised { hz } if hz != 0 => {
            let hz = f64::from(hz);
            (time * hz).floor() / hz
        }
        // Live preserves the legacy per-applier pin override as well.
        _ => pinned.unwrap_or(time),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn quantised_is_a_host_time_step_function() {
        for (t, q) in [
            (0.0, 0.0),
            (0.049999, 0.0),
            (0.05, 0.05),
            (0.099999, 0.05),
            (0.1, 0.1),
            (-0.001, -0.05),
            (1234.049999, 1234.0),
        ] {
            assert_eq!(
                shader_time_policy(Some(t), ShaderTime::Quantised { hz: 20 }, None, false),
                q
            );
        }
        // Narrowing before quantisation would put this value in the next bucket.
        assert_eq!(1234.049999_f64 as f32, 1234.05_f32);
    }

    #[test]
    fn live_pin_zero_hz_missing_time_and_freeze() {
        for t in [-0.0_f64, 1.234567890123, 1e20] {
            assert_eq!(
                shader_time_policy(Some(t), ShaderTime::Live, None, false).to_bits(),
                t.to_bits()
            );
            assert_eq!(
                shader_time_policy(Some(t), ShaderTime::Quantised { hz: 0 }, None, false).to_bits(),
                t.to_bits()
            );
        }
        assert_eq!(
            shader_time_policy(Some(7.0), ShaderTime::Pinned, Some(3.5), false),
            3.5
        );
        assert_eq!(
            shader_time_policy(None, ShaderTime::Pinned, Some(3.5), false),
            0.0
        );
        assert_eq!(
            shader_time_policy(None, ShaderTime::Live, Some(3.5), false),
            0.0
        );
        assert_eq!(
            shader_time_policy(Some(7.0), ShaderTime::Quantised { hz: 20 }, Some(3.5), true),
            0.0
        );
        assert_eq!(
            shader_time_policy(Some(7.0), ShaderTime::Pinned, Some(3.5), true),
            0.0
        );
    }
}

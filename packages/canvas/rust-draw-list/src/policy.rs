//! Portable, opt-in rendering choices. Executor capabilities are declared, never requested.

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum ShaderTime {
    #[default]
    Live,
    Pinned,
    /// Host-time steps per second. Zero is treated as Live.
    Quantised {
        hz: u16,
    },
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum DamagePreset {
    #[default]
    Off,
    Static,
    Stepped,
}

/// Executor-declared capability bits. Reserved bits must stay clear until implemented.
pub struct ExecCaps;
impl ExecCaps {
    pub const DAMAGE: u32 = 1;
    /// Reserved for rendering classes into separate targets.
    pub const TARGET_CLASS: u32 = 2;
    /// Reserved for scaled target copies.
    pub const SCALED_COPY: u32 = 4;
    /// Reserved for retained draw-run caches.
    pub const RUN_CACHE: u32 = 8;
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct RenderPolicy {
    pub shader_time: ShaderTime,
    pub damage: DamagePreset,
    /// Read-only declaration by the executor; callers cannot enable capabilities.
    pub caps: u32,
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn defaults_are_off_and_capabilities_do_not_overlap() {
        let p = RenderPolicy::default();
        assert_eq!(p.shader_time, ShaderTime::Live);
        assert_eq!(p.damage, DamagePreset::Off);
        assert_eq!(p.caps, 0);
        assert_eq!(
            ExecCaps::DAMAGE | ExecCaps::TARGET_CLASS | ExecCaps::SCALED_COPY | ExecCaps::RUN_CACHE,
            15
        );
    }
}

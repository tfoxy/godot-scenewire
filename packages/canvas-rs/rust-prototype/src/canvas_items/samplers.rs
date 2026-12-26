//! Which sampler object a draw binds, and what a mipmap one is set to. GL-free, so the choice is
//! testable off wasm32; `gl.rs` makes and binds the objects.

use super::gl_enum;
use gsw_canvas_draw_list::Sampler;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum SamplerChoice {
    /// One of the six level-0 samplers ([`plain_index`]), made with the executor's objects.
    Plain(usize),
    /// The mipmap sampler of these sampler bits, made when a draw first needs it.
    Levels(u32),
}

/// What a mipmap sampler is set to; `wrap` holds for both axes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct SamplerParams {
    pub(crate) wrap: u32,
    pub(crate) min_filter: u32,
    pub(crate) mag_filter: u32,
}

/// Wrap 0 clamp, 1 repeat, 2 mirror (anything else clamps).
fn wrap_index(bits: u32) -> usize {
    match (bits & Sampler::WRAP_MASK) >> Sampler::WRAP_SHIFT {
        1 => 1,
        2 => 2,
        _ => 0,
    }
}

/// The level-0 sampler of `bits`' wrap and filter: `wrap · 2 + linear`.
pub(crate) fn plain_index(bits: u32) -> usize {
    wrap_index(bits) * 2 + (bits & Sampler::LINEAR) as usize
}

/// The sampler of a draw with sampler `bits` over a texture that does or does not hold levels
/// below level 0. A mipmap filter over level 0 alone would leave the texture incomplete (black)
/// and Godot filters such a texture plainly, so it takes the level-0 sampler until its levels are
/// up. A draw without [`Sampler::MIPMAP`] always does.
pub(crate) fn sampler_choice(bits: u32, has_levels: bool) -> SamplerChoice {
    if bits & Sampler::MIPMAP != 0 && has_levels {
        SamplerChoice::Levels(bits & (Sampler::LINEAR | Sampler::WRAP_MASK | Sampler::LEVELS))
    } else {
        SamplerChoice::Plain(plain_index(bits))
    }
}

/// The mipmap sampler of `bits`: [`Sampler::LINEAR`] filters within a level,
/// [`Sampler::MIPMAP_LINEAR`] between the two nearest; magnification keeps the plain filter.
pub(crate) fn level_params(bits: u32) -> SamplerParams {
    let linear = bits & Sampler::LINEAR != 0;
    let blend = bits & Sampler::MIPMAP_LINEAR != 0;
    SamplerParams {
        wrap: [
            gl_enum::CLAMP_TO_EDGE,
            gl_enum::REPEAT,
            gl_enum::MIRRORED_REPEAT,
        ][wrap_index(bits)],
        min_filter: match (linear, blend) {
            (false, false) => gl_enum::NEAREST_MIPMAP_NEAREST,
            (false, true) => gl_enum::NEAREST_MIPMAP_LINEAR,
            (true, false) => gl_enum::LINEAR_MIPMAP_NEAREST,
            (true, true) => gl_enum::LINEAR_MIPMAP_LINEAR,
        },
        mag_filter: if linear {
            gl_enum::LINEAR
        } else {
            gl_enum::NEAREST
        },
    }
}

/// The anisotropy to set on the sampler of `bits`, on a device whose limit is `limit` (1 without
/// the extension): the smaller of the two. None: the parameter is left alone.
pub(crate) fn anisotropy(bits: u32, limit: f32) -> Option<f32> {
    let log2 = (bits & Sampler::ANISOTROPY_MASK) >> Sampler::ANISOTROPY_SHIFT;
    let set = ((1u32 << log2) as f32).min(limit);
    (set > 1.0).then_some(set)
}

#[cfg(test)]
mod tests {
    use super::*;

    const WRAPS: [u32; 3] = [Sampler::CLAMP, Sampler::REPEAT, Sampler::MIRROR];

    /// Every sampler the six Godot canvas filters and three repeats can name.
    fn all_bits() -> Vec<u32> {
        let levels = [
            0,
            Sampler::MIPMAP,
            Sampler::MIPMAP | Sampler::MIPMAP_LINEAR,
            Sampler::MIPMAP | Sampler::MIPMAP_LINEAR | (4 << Sampler::ANISOTROPY_SHIFT),
        ];
        let mut bits = Vec::new();
        for wrap in WRAPS {
            for filter in [0, Sampler::LINEAR] {
                bits.extend(levels.map(|l| wrap | filter | l));
            }
        }
        bits
    }

    #[test]
    fn a_texture_with_level_0_alone_takes_the_plain_sampler_of_its_wrap_and_filter() {
        for bits in all_bits() {
            let plain = bits & (Sampler::LINEAR | Sampler::WRAP_MASK);
            assert_eq!(
                sampler_choice(bits, false),
                SamplerChoice::Plain(plain_index(plain)),
                "{bits}"
            );
        }
        assert_eq!(plain_index(Sampler::CLAMP), 0);
        assert_eq!(plain_index(Sampler::REPEAT | Sampler::LINEAR), 3);
        assert_eq!(plain_index(Sampler::MIRROR), 4);
        // Wrap 3 is no wrap mode: it clamps.
        assert_eq!(plain_index(Sampler::WRAP_MASK | Sampler::LINEAR), 1);
    }

    #[test]
    fn a_texture_with_levels_takes_a_mipmap_sampler_only_for_a_mipmap_filter() {
        for bits in all_bits() {
            let expected = if bits & Sampler::MIPMAP != 0 {
                SamplerChoice::Levels(bits)
            } else {
                SamplerChoice::Plain(plain_index(bits))
            };
            assert_eq!(sampler_choice(bits, true), expected, "{bits}");
        }
        // Bits no sampler object depends on name no second object.
        assert_eq!(
            sampler_choice(Sampler::MIPMAP | 1 << 20, true),
            SamplerChoice::Levels(Sampler::MIPMAP)
        );
    }

    #[test]
    fn a_mipmap_sampler_filters_within_and_between_levels_as_its_bits_say() {
        use gl_enum as gl;
        let cases = [
            (0, false, gl::NEAREST_MIPMAP_NEAREST, gl::NEAREST),
            (0, true, gl::NEAREST_MIPMAP_LINEAR, gl::NEAREST),
            (
                Sampler::LINEAR,
                false,
                gl::LINEAR_MIPMAP_NEAREST,
                gl::LINEAR,
            ),
            (Sampler::LINEAR, true, gl::LINEAR_MIPMAP_LINEAR, gl::LINEAR),
        ];
        let wraps = [gl::CLAMP_TO_EDGE, gl::REPEAT, gl::MIRRORED_REPEAT];
        for (wrap, wrap_mode) in WRAPS.into_iter().zip(wraps) {
            for (filter, blend, min_filter, mag_filter) in cases {
                let blend = if blend { Sampler::MIPMAP_LINEAR } else { 0 };
                assert_eq!(
                    level_params(wrap | filter | Sampler::MIPMAP | blend),
                    SamplerParams {
                        wrap: wrap_mode,
                        min_filter,
                        mag_filter
                    },
                );
            }
        }
    }

    #[test]
    fn anisotropy_is_the_smaller_of_the_wanted_value_and_the_devices_limit() {
        let wanted = |log2: u32| Sampler::MIPMAP | (log2 << Sampler::ANISOTROPY_SHIFT);
        assert_eq!(anisotropy(wanted(0), 16.0), None);
        assert_eq!(anisotropy(wanted(2), 16.0), Some(4.0));
        assert_eq!(anisotropy(wanted(4), 16.0), Some(16.0));
        assert_eq!(anisotropy(wanted(4), 8.0), Some(8.0));
        // Without the extension.
        assert_eq!(anisotropy(wanted(4), 1.0), None);
    }
}

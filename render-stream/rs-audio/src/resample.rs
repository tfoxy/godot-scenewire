//! Brings a decoded sample to the output rate, once, when it is loaded: a sinc filter under a
//! Blackman window. A voice at pitch 1 then copies frames. Each output frame depends on the
//! input alone, so a sample can be converted in slices.

use std::f64::consts::PI;
use std::ops::Range;
use std::sync::OnceLock;

/// Zero crossings of the sinc on each side of an output frame.
const ZEROS: usize = 16;
/// Table entries between two zero crossings; the kernel is linear between them.
const STEPS: usize = 512;
/// The cutoff, as a part of the lower of the two Nyquist frequencies. Below 1, so that the
/// filter's slope does not fold back into the band.
const CUTOFF: f64 = 0.9;

/// The frames that `frames` frames at `from` Hz become at `to` Hz: the whole ones that fit, as
/// a WebAudio decode gives, and at least one.
pub(crate) fn resampled_frames(frames: usize, from: u32, to: u32) -> usize {
    ((frames as u64 * u64::from(to) / u64::from(from)) as usize).max(1)
}

/// The kernel from its centre outwards, one entry past the last zero crossing.
fn kernel() -> Vec<f64> {
    (0..=ZEROS * STEPS + 1)
        .map(|at| {
            let x = (at as f64 / STEPS as f64).min(ZEROS as f64);
            let sinc = if at == 0 {
                1.0
            } else {
                (PI * x).sin() / (PI * x)
            };
            let w = PI * x / ZEROS as f64;
            sinc * (0.42 + 0.5 * w.cos() + 0.08 * (2.0 * w).cos())
        })
        .collect()
}

/// A sample's size and rates, for converting it.
#[derive(Debug, Clone, Copy)]
pub(crate) struct Source {
    pub frames: usize,
    /// 1 or 2.
    pub channels: usize,
    pub from: u32,
    pub to: u32,
}

/// How far the filter reaches, in input frames to each side, and its zero crossings per input
/// frame: it narrows when the rate goes down.
fn reach(from: u32, to: u32) -> (f64, f64) {
    let cutoff = CUTOFF * (f64::from(to) / f64::from(from)).min(1.0);
    (ZEROS as f64 / cutoff, cutoff)
}

/// The input frames, counted from the first, that the output frames before `end` read.
pub(crate) fn input_frames(end: usize, source: Source) -> usize {
    let Source {
        frames, from, to, ..
    } = source;
    if from == to || end == 0 {
        return end.min(frames);
    }
    let last = (end - 1) as f64 * f64::from(from) / f64::from(to);
    ((last + reach(from, to).0).floor() as usize + 1).min(frames)
}

/// The output frames that can be made while `arrived` input frames are here and more follow:
/// those whose filter reads none past them.
pub(crate) fn makeable_frames(arrived: usize, from: u32, to: u32) -> usize {
    if from == to {
        return arrived;
    }
    let source = Source {
        frames: usize::MAX,
        channels: 1,
        from,
        to,
    };
    let past = (arrived as f64 - reach(from, to).0).max(0.0);
    let mut end = (past * f64::from(to) / f64::from(from)).ceil() as usize + 1;
    while end > 0 && input_frames(end, source) > arrived {
        end -= 1;
    }
    end
}

/// Appends the output frames `range` of `source`, interleaved, to `out`. `sample` reads an
/// input frame's channel. Past the sample's ends there is silence.
pub(crate) fn resample_into(
    out: &mut Vec<i16>,
    range: Range<usize>,
    source: Source,
    sample: impl Fn(usize, usize) -> i16,
) {
    let Source {
        frames,
        channels,
        from,
        to,
    } = source;
    if from == to {
        for n in range {
            out.extend((0..channels).map(|channel| sample(n, channel)));
        }
        return;
    }
    static TABLE: OnceLock<Vec<f64>> = OnceLock::new();
    let table = TABLE.get_or_init(kernel);
    let (half, cutoff) = reach(from, to);
    for n in range {
        let centre = n as f64 * f64::from(from) / f64::from(to);
        let (mut sum, mut weights) = ([0.0; 2], 0.0);
        for i in (centre - half).ceil() as i64..=(centre + half).floor() as i64 {
            let at = (i as f64 - centre).abs() * cutoff * STEPS as f64;
            let low = (at as usize).min(ZEROS * STEPS);
            let weight = table[low] + (table[low + 1] - table[low]) * (at - low as f64);
            // The silent frames weigh too, or an end would be louder than it is.
            weights += weight;
            let Some(i) = usize::try_from(i).ok().filter(|i| *i < frames) else {
                continue;
            };
            for (channel, sum) in sum.iter_mut().take(channels).enumerate() {
                *sum += weight * f64::from(sample(i, channel));
            }
        }
        out.extend(
            sum.iter()
                .take(channels)
                .map(|sum| (sum / weights).round().clamp(-32768.0, 32767.0) as i16),
        );
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Interleaved `pcm` of 1 or 2 channels at `from` Hz, at `to` Hz.
    fn resample(pcm: &[i16], channels: usize, from: u32, to: u32) -> Vec<i16> {
        let source = Source {
            frames: pcm.len() / channels,
            channels,
            from,
            to,
        };
        let length = if from == to {
            source.frames
        } else {
            resampled_frames(source.frames, from, to)
        };
        let mut out = Vec::with_capacity(length * channels);
        resample_into(&mut out, 0..length, source, |i, channel| {
            pcm[i * channels + channel]
        });
        out
    }

    fn sine(hz: f64, rate: u32, frames: usize) -> Vec<i16> {
        (0..frames)
            .map(|n| (16384.0 * (2.0 * PI * hz * n as f64 / f64::from(rate)).sin()).round() as i16)
            .collect()
    }

    /// The tone's level over the difference from the ideal one, away from the ends.
    fn tone_db(hz: f64, from: u32, to: u32) -> f64 {
        let out = resample(&sine(hz, from, from as usize / 10), 1, from, to);
        let ideal = sine(hz, to, out.len());
        let (mut signal, mut difference) = (0.0, 0.0);
        for (got, want) in out.iter().zip(&ideal).skip(100).take(out.len() - 200) {
            signal += f64::from(*want).powi(2);
            difference += f64::from(*got - *want).powi(2);
        }
        10.0 * (signal / difference).log10()
    }

    #[test]
    fn a_tone_stays_a_tone_at_the_other_rate() {
        for (from, to) in [
            (22_050, 48_000),
            (22_050, 44_100),
            (44_100, 48_000),
            (48_000, 44_100),
            (96_000, 44_100),
        ] {
            for hz in [220.0, 1000.0, 4000.0] {
                let db = tone_db(hz, from, to);
                assert!(db > 60.0, "{hz} Hz, {from} to {to}: {db:.1} dB");
            }
        }
    }

    /// Above the new Nyquist frequency nothing may fold back.
    #[test]
    fn a_tone_the_output_rate_cannot_hold_is_filtered_away() {
        let out = resample(&sine(30_000.0, 96_000, 9600), 1, 96_000, 44_100);
        let peak = out[100..out.len() - 100]
            .iter()
            .map(|x| x.unsigned_abs())
            .max();
        assert!(peak < Some(40), "{peak:?}");
    }

    #[test]
    fn frames_made_of_a_part_are_those_of_the_whole() {
        for (from, to) in [(44_100, 48_000), (96_000, 8000), (8000, 96_000)] {
            let pcm = sine(440.0, from, 4000);
            let whole = resample(&pcm, 1, from, to);
            let mut last = 0;
            for arrived in [0, 1, 17, 500, 1999, 4000] {
                let end = makeable_frames(arrived, from, to);
                assert!(end >= last && end <= whole.len(), "{from} {to} {arrived}");
                last = end;
                let source = Source {
                    frames: arrived,
                    channels: 1,
                    from,
                    to,
                };
                let mut out = Vec::new();
                resample_into(&mut out, 0..end, source, |i, _| pcm[i]);
                assert!(out == whole[..end], "{from} {to} {arrived}");
            }
        }
    }

    #[test]
    fn lengths_and_equal_rates() {
        assert_eq!(resampled_frames(1102, 8000, 44_100), 6074);
        assert_eq!(resampled_frames(882, 44_100, 48_000), 960);
        assert_eq!(resampled_frames(1, 48_000, 44_100), 1);
        let pcm = [1, -2, 3, -4];
        assert_eq!(resample(&pcm, 2, 48_000, 48_000), pcm);
        assert_eq!(resample(&pcm, 2, 24_000, 48_000).len(), 8);
    }
}

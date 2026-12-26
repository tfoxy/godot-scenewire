//! A WAV asset on its way to the PCM the mixer plays, a slice at a time, so that no caller is
//! held for longer than one slice takes.

use crate::resample::{input_frames, resample_into, resampled_frames, Source};
use crate::sample_cache::Decoded;
use crate::wav::{parse_wav, Layout};
use crate::{ProtocolError, Sha256Hex};

/// The most output frames one slice makes.
pub const SAMPLE_SLICE_FRAMES: usize = 4096;

pub(crate) struct Conversion {
    pub hash: Sha256Hex,
    bytes: Vec<u8>,
    layout: Layout,
    rate: u32,
    /// The frames the sample has at the output rate, and how many are made.
    pub frames: usize,
    done: usize,
    /// The input decoded so far: as far as the frames made have read.
    input: Vec<i16>,
    out: Vec<i16>,
}

impl Conversion {
    /// Reads the header and keeps the bytes; no sample is decoded here.
    pub fn new(hash: Sha256Hex, bytes: &[u8], rate: u32) -> Result<Self, ProtocolError> {
        let layout = parse_wav(bytes)?;
        Ok(Self {
            hash,
            bytes: bytes.to_vec(),
            layout,
            rate,
            frames: resampled_frames(layout.frames, layout.rate, rate),
            done: 0,
            input: Vec::new(),
            out: Vec::new(),
        })
    }

    /// Makes up to `most` further frames. True once all are made.
    pub fn step(&mut self, most: usize) -> bool {
        let channels = self.layout.kept();
        let layout = self.layout;
        if self.done == 0 {
            // Room for all of it at once, so that no slice moves what is there.
            self.input.reserve_exact(layout.frames * channels);
            self.out.reserve_exact(self.frames * channels);
        }
        let end = self.done + most.min(self.frames - self.done);
        let source = Source {
            frames: layout.frames,
            channels,
            from: layout.rate,
            to: self.rate,
        };
        for frame in self.input.len() / channels..input_frames(end, source) {
            let bytes = &self.bytes;
            let samples = (0..channels).map(|channel| layout.sample(bytes, frame, channel));
            self.input.extend(samples);
        }
        let input = &self.input;
        resample_into(&mut self.out, self.done..end, source, |frame, channel| {
            input[frame * channels + channel]
        });
        self.done = end;
        end == self.frames
    }

    /// The sample as the mixer plays it, once [`Conversion::step`] has said it is made.
    pub fn finish(self) -> Decoded {
        Decoded {
            channels: self.layout.kept() as u8,
            pcm: self.out.into(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::Hex;

    fn wav(rate: u32, channels: u16, frames: usize) -> Vec<u8> {
        let data = frames * usize::from(channels) * 2;
        let mut out = b"RIFF".to_vec();
        out.extend_from_slice(&(36 + data as u32).to_le_bytes());
        out.extend_from_slice(b"WAVEfmt ");
        out.extend_from_slice(&16u32.to_le_bytes());
        out.extend_from_slice(&1u16.to_le_bytes());
        out.extend_from_slice(&channels.to_le_bytes());
        out.extend_from_slice(&rate.to_le_bytes());
        out.extend_from_slice(&[0; 6]);
        out.extend_from_slice(&16u16.to_le_bytes());
        out.extend_from_slice(b"data");
        out.extend_from_slice(&(data as u32).to_le_bytes());
        // Noise, so that a frame out of place shows.
        let mut value = 12_345u32;
        for _ in 0..frames * usize::from(channels) {
            value = value.wrapping_mul(1_103_515_245).wrapping_add(12_345);
            out.extend_from_slice(&((value >> 16) as i16).to_le_bytes());
        }
        out
    }

    fn converted(bytes: &[u8], rate: u32, most: usize) -> (Vec<i16>, usize) {
        let mut conversion = Conversion::new(Hex([0; 32]), bytes, rate).expect("wav");
        let mut slices = 1;
        while !conversion.step(most) {
            slices += 1;
        }
        let frames = conversion.frames;
        let decoded = conversion.finish();
        assert_eq!(decoded.pcm.len(), frames * usize::from(decoded.channels));
        (decoded.pcm.to_vec(), slices)
    }

    #[test]
    fn slices_make_what_one_go_makes() {
        for (from, to) in [
            (44_100, 48_000),
            (48_000, 44_100),
            (22_050, 48_000),
            (96_000, 44_100),
            (48_000, 48_000),
        ] {
            for channels in [1, 2, 3] {
                let bytes = wav(from, channels, 20_000);
                let (whole, one) = converted(&bytes, to, usize::MAX);
                assert_eq!(one, 1);
                let frames = whole.len() / usize::from(channels.min(2));
                for most in [SAMPLE_SLICE_FRAMES, 4095, 1000, 1] {
                    // One frame at a time is slow: once is enough to show it.
                    if most == 1 && (from, channels) != (44_100, 2) {
                        continue;
                    }
                    let (sliced, slices) = converted(&bytes, to, most);
                    assert_eq!(slices, frames.div_ceil(most), "{from} {to} {channels}");
                    assert!(sliced == whole, "{from} {to} {channels} by {most}");
                }
            }
        }
    }

    #[test]
    fn equal_rates_copy_the_file() {
        let bytes = wav(48_000, 2, 5000);
        let (pcm, _) = converted(&bytes, 48_000, SAMPLE_SLICE_FRAMES);
        assert_eq!(pcm, crate::decode_wav(&bytes).expect("wav").pcm);
    }
}

//! A sample asset on its way to the PCM the mixer plays, a slice at a time, so that no caller
//! is held for longer than one slice takes. The asset may still be arriving: what of it is here
//! is converted, and published for the voices that play it meanwhile.

use std::sync::Arc;

use crate::arriving::Arriving;
use crate::decode::{Bounds, Decoder, Progress};
use crate::resample::{input_frames, makeable_frames, resample_into, resampled_frames, Source};
use crate::sample_cache::Decoded;
use crate::wav::{parse_wav, parse_wav_start, Layout};
use crate::{require, ProtocolError, SampleCodec, Sha256Hex};

/// The most output frames one slice makes.
pub const SAMPLE_SLICE_FRAMES: usize = 4096;
/// The most frames or packets one slice of decoding takes, for a file that makes little of them.
const SLICE_STEPS: usize = 64;
/// The most bytes and frames reserved ahead: a message may claim any size and length.
const RESERVE_MAX: usize = 1 << 21;

/// Where the frames at the file's own rate come from.
enum Input {
    Wav {
        /// Once the header is here.
        layout: Option<Layout>,
        /// As far as the frames made have read.
        samples: Vec<i16>,
    },
    Coded {
        decoder: Decoder,
        rate: u32,
        ended: bool,
    },
}

/// What one [`Conversion::step`] came to.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Step {
    /// More is to be done with what is here.
    Working,
    /// Nothing is to be done until more of the asset arrives.
    Starved,
    /// Every frame is made.
    Made,
}

pub(crate) struct Conversion {
    pub hash: Sha256Hex,
    /// The asset as far as it has arrived.
    bytes: Vec<u8>,
    /// The size the `sample` message announced, which the asset has to have.
    announced: u64,
    /// No more of it follows.
    whole: bool,
    starved: bool,
    input: Input,
    /// What the `sample` message says of the file.
    bounds: Bounds,
    /// The output rate.
    rate: u32,
    done: usize,
    out: Vec<i16>,
    /// Made when the first frames are and more are to come.
    arriving: Option<Arc<Arriving>>,
}

impl Conversion {
    /// `announced` is the size in bytes the `sample` message gave the asset.
    pub fn new(
        hash: Sha256Hex,
        codec: SampleCodec,
        bounds: Bounds,
        announced: u64,
        rate: u32,
    ) -> Self {
        let input = match Decoder::new(codec, bounds) {
            Some(decoder) => Input::Coded {
                decoder,
                // The decoder refuses a file of any other rate.
                rate: bounds.rate as u32,
                ended: false,
            },
            None => Input::Wav {
                layout: None,
                samples: Vec::new(),
            },
        };
        let reserve = usize::try_from(announced).unwrap_or(RESERVE_MAX);
        Self {
            hash,
            bytes: Vec::with_capacity(reserve.min(RESERVE_MAX)),
            announced,
            whole: false,
            starved: true,
            input,
            bounds,
            rate,
            done: 0,
            out: Vec::new(),
            arriving: None,
        }
    }

    /// The asset's next bytes.
    pub fn push(&mut self, bytes: &[u8]) {
        if self.whole {
            return;
        }
        // One byte past the announced size says enough.
        let keep = usize::try_from(self.announced.saturating_add(1))
            .unwrap_or(usize::MAX)
            .saturating_sub(self.bytes.len());
        self.bytes
            .extend_from_slice(&bytes[..bytes.len().min(keep)]);
        self.starved = false;
    }

    /// The asset has arrived. An error says that it is not the WAV that was announced; a coded
    /// one says that at its next [`Conversion::step`].
    pub fn end(&mut self) -> Result<(), ProtocolError> {
        self.whole = true;
        self.starved = false;
        if let Input::Wav { layout, .. } = &mut self.input {
            require(self.bytes.len() as u64 == self.announced, "sample-bytes")?;
            let found = parse_wav(&self.bytes)?;
            holds(&found, &self.bounds)?;
            *layout = Some(found);
        }
        Ok(())
    }

    /// Whether no more of the asset follows.
    pub fn whole(&self) -> bool {
        self.whole
    }

    /// Whether [`Conversion::step`] has work to do with what is here.
    pub fn has_work(&self) -> bool {
        !self.starved
    }

    /// The output frames made.
    pub fn made(&self) -> usize {
        self.done
    }

    /// The frames made, for a voice to play while the rest arrives.
    pub fn arriving(&self) -> Option<&Arc<Arriving>> {
        self.arriving.as_ref()
    }

    /// Decodes or makes up to about `most` further frames. An error says that the file cannot
    /// be played.
    pub fn step(&mut self, most: usize) -> Result<Step, ProtocolError> {
        let whole = self.whole;
        let length = self.bytes.len() as u64;
        require(
            length == self.announced || !whole && length < self.announced,
            "sample-bytes",
        )?;
        let (channels, frames, from, last) = match &mut self.input {
            Input::Wav { layout, .. } => {
                if layout.is_none() {
                    if let Some(found) = parse_wav_start(&self.bytes)? {
                        holds(&found, &self.bounds)?;
                        *layout = Some(found);
                    }
                }
                let Some(layout) = layout else {
                    self.starved = true;
                    return Ok(Step::Starved);
                };
                (
                    layout.kept(),
                    layout.arrived(&self.bytes),
                    layout.rate,
                    whole,
                )
            }
            Input::Coded {
                decoder,
                rate,
                ended,
            } => {
                let from = decoder.frames();
                // Decodes when what is decoded does not fill a slice.
                if !*ended && makeable_frames(from, *rate, self.rate) < self.done + most {
                    // Set once the decoder has nothing more to take until something changes.
                    let mut stopped = false;
                    for _ in 0..SLICE_STEPS {
                        match decoder.step(&self.bytes, whole)? {
                            Progress::Decoded => {}
                            Progress::Starved if !whole => {
                                stopped = true;
                                break;
                            }
                            // A file that is all here starves nothing.
                            Progress::Starved | Progress::Ended => {
                                *ended = true;
                                break;
                            }
                        }
                        if decoder.frames() - from >= most {
                            break;
                        }
                    }
                    // A slice's worth of steps may make nothing and leave more to take.
                    if !stopped || decoder.frames() > from {
                        return Ok(Step::Working);
                    }
                }
                (decoder.channels(), decoder.frames(), *rate, *ended && whole)
            }
        };
        let total = last.then(|| resampled_frames(frames, from, self.rate));
        let makeable = total.unwrap_or_else(|| makeable_frames(frames, from, self.rate));
        let end = self.done + most.min(makeable.saturating_sub(self.done));
        if end == self.done && total != Some(end) {
            self.starved = true;
            return Ok(Step::Starved);
        }
        let source = Source {
            frames,
            channels,
            from,
            to: self.rate,
        };
        if self.done == 0 {
            // Room for all of it at once, so that no slice moves what is there.
            let frames =
                total.unwrap_or_else(|| self.announced_frames(from, self.rate).min(RESERVE_MAX));
            self.out.reserve_exact(frames * channels);
        }
        let input: &[i16] = match &mut self.input {
            Input::Wav { layout, samples } => {
                if let Some(layout) = layout {
                    if self.done == 0 && whole {
                        samples.reserve_exact(layout.frames * channels);
                    }
                    for frame in samples.len() / channels..input_frames(end, source) {
                        let bytes = &self.bytes;
                        let next =
                            (0..channels).map(|channel| layout.sample(bytes, frame, channel));
                        samples.extend(next);
                    }
                }
                samples
            }
            Input::Coded { decoder, .. } => decoder.pcm(),
        };
        resample_into(&mut self.out, self.done..end, source, |frame, channel| {
            input[frame * channels + channel]
        });
        self.done = end;
        let made = total == Some(end);
        if !made && self.arriving.is_none() {
            self.arriving = self.room(channels, from).map(Arc::new);
        }
        if let Some(arriving) = &self.arriving {
            arriving.publish(&self.out, made);
        }
        Ok(if made { Step::Made } else { Step::Working })
    }

    /// The frames at `to` Hz that the announced length and a second more come to.
    fn announced_frames(&self, from: u32, to: u32) -> usize {
        let most = self.bounds.most_frames(from);
        resampled_frames(most.min(u32::MAX as usize), from, to)
    }

    /// The buffer for the voices that play the sample as it arrives, which the announced
    /// length bounds.
    fn room(&self, channels: usize, from: u32) -> Option<Arriving> {
        Arriving::new(channels, self.announced_frames(from, self.rate))
    }

    /// The sample as the mixer plays it, once [`Conversion::step`] has said it is made.
    pub fn finish(mut self) -> Decoded {
        let channels = match &self.input {
            Input::Wav { layout, .. } => layout.map_or(1, |layout| layout.kept()),
            Input::Coded { decoder, .. } => decoder.channels(),
        };
        // What was reserved for a length the file did not come to.
        self.out.shrink_to_fit();
        Decoded {
            channels: channels as u8,
            pcm: self.out.into(),
        }
    }
}

/// Whether a WAV's header says what the `sample` message said of it.
fn holds(layout: &Layout, bounds: &Bounds) -> Result<(), ProtocolError> {
    require(f64::from(layout.rate) == bounds.rate, "sample-rate")?;
    require(
        layout.channels == usize::from(bounds.channels),
        "sample-channels",
    )?;
    require(
        layout.frames <= bounds.most_frames(layout.rate),
        "sample-length",
    )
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

    /// A conversion to `rate` of the WAV `bytes`, announced as it is.
    fn conversion(bytes: &[u8], rate: u32) -> Conversion {
        let layout = parse_wav(bytes).expect("wav");
        let bounds = Bounds {
            rate: f64::from(layout.rate),
            channels: layout.channels as u8,
            length_ms: layout.frames as f64 * 1000.0 / f64::from(layout.rate),
        };
        let announced = bytes.len() as u64;
        Conversion::new(Hex([0; 32]), SampleCodec::Wav, bounds, announced, rate)
    }

    fn converted(bytes: &[u8], rate: u32, most: usize) -> (Vec<i16>, usize) {
        let mut conversion = conversion(bytes, rate);
        conversion.push(bytes);
        conversion.end().expect("wav");
        let mut slices = 1;
        while conversion.step(most).expect("step") != Step::Made {
            slices += 1;
        }
        let frames = conversion.done;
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
    fn pieces_make_what_the_whole_file_makes() {
        for (from, to) in [(44_100, 48_000), (48_000, 48_000)] {
            let bytes = wav(from, 2, 5000);
            let (want, _) = converted(&bytes, to, SAMPLE_SLICE_FRAMES);
            for piece in [1, 700] {
                let mut conversion = conversion(&bytes, to);
                for part in bytes.chunks(piece) {
                    conversion.push(part);
                    while conversion.has_work() {
                        assert_ne!(conversion.step(SAMPLE_SLICE_FRAMES), Ok(Step::Made));
                    }
                }
                let arriving = conversion.arriving().expect("published").clone();
                let (published, whole) = arriving.state();
                assert!(published > 4900 && !whole, "{published}");
                assert!((0..published * 2).all(|at| arriving.get(at) == want[at]));
                conversion.end().expect("wav");
                while conversion.step(SAMPLE_SLICE_FRAMES) != Ok(Step::Made) {}
                assert_eq!(arriving.state(), (want.len() / 2, true));
                assert!(
                    conversion.finish().pcm[..] == want[..],
                    "{from} {to} {piece}"
                );
            }
        }
    }

    /// Pages of no packet make nothing, however many: the file is still read to its end.
    #[test]
    fn a_whole_file_that_makes_nothing_for_many_slices_is_refused() {
        let mut page = b"OggS".to_vec();
        page.resize(27, 0);
        let bytes = page.repeat(3 * SLICE_STEPS);
        let bounds = Bounds {
            rate: 48_000.0,
            channels: 1,
            length_ms: 100.0,
        };
        let announced = bytes.len() as u64;
        let codec = SampleCodec::OggVorbis;
        let mut conversion = Conversion::new(Hex([0; 32]), codec, bounds, announced, 48_000);
        conversion.push(&bytes);
        conversion.end().expect("a coded file says at its steps");
        let mut slices = 0;
        let refused = loop {
            match conversion.step(SAMPLE_SLICE_FRAMES) {
                Ok(Step::Working) => slices += 1,
                other => break other,
            }
        };
        assert_eq!(refused, Err(ProtocolError("sample-vorbis")));
        assert_eq!(slices, 3);
    }

    #[test]
    fn equal_rates_copy_the_file() {
        let bytes = wav(48_000, 2, 5000);
        let (pcm, _) = converted(&bytes, 48_000, SAMPLE_SLICE_FRAMES);
        assert_eq!(pcm, crate::decode_wav(&bytes).expect("wav").pcm);
    }
}

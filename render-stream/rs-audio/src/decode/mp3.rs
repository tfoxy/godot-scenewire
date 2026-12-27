//! MPEG Layer III as `mp3dec_ex_read_frame` reads it for Godot, fed a frame at a time.

use nanomp3::{id3v2_len, strip_trailing_tags, DecodeError, VbrTag, MAX_SAMPLES_PER_FRAME};

use super::{Pcm, Progress};
use crate::{require, ProtocolError};

/// The decoder's own delay, which the delay and padding a LAME tag names leave out.
const DECODER_DELAY: i64 = 528 + 1;

#[derive(Default)]
pub(super) struct Mp3 {
    decoder: nanomp3::Decoder,
    /// The bytes of the file taken.
    at: usize,
    /// Set by the first frame.
    stream: Option<Stream>,
}

struct Stream {
    rate: u32,
    channels: usize,
    /// The frames of the encoder's and decoder's delay still to be dropped.
    skip: usize,
    /// The frames the file holds after the trim, where a tag says.
    frames: Option<u64>,
}

/// The length in bytes and in samples per channel of the Layer III frame that `header` starts.
fn frame_size(header: &[u8]) -> Option<(usize, usize)> {
    const KBPS_1: [u32; 15] = [
        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320,
    ];
    const KBPS_2: [u32; 15] = [0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160];
    let [first, second, third, ..] = *header else {
        return None;
    };
    let version = second >> 3 & 3;
    // 1 is reserved; a layer field of 1 is Layer III.
    if first != 0xff || second & 0xe0 != 0xe0 || version == 1 || second >> 1 & 3 != 1 {
        return None;
    }
    let (table, samples) = if version == 3 {
        (&KBPS_1, 1152)
    } else {
        (&KBPS_2, 576)
    };
    // 0 is the free format, whose length no header says.
    let kbps = *table
        .get(usize::from(third >> 4))
        .filter(|kbps| **kbps > 0)?;
    let rate = *[44_100u32, 48_000, 32_000].get(usize::from(third >> 2 & 3))?;
    let rate = match version {
        3 => rate,
        2 => rate / 2,
        _ => rate / 4,
    };
    let bytes = samples as u32 / 8 * kbps * 1000 / rate + u32::from(third >> 1 & 1);
    Some((bytes as usize, samples))
}

impl Mp3 {
    pub(super) fn step(
        &mut self,
        data: &[u8],
        whole: bool,
        pcm: &mut Pcm,
    ) -> Result<Progress, ProtocolError> {
        let data = if whole {
            strip_trailing_tags(data)
        } else {
            data
        };
        let starved = if whole {
            Progress::Ended
        } else {
            Progress::Starved
        };
        if self.stream.is_none() && self.at == 0 {
            if data.len() < 10 && !whole {
                return Ok(Progress::Starved);
            }
            let tag = id3v2_len(data);
            if tag > data.len() {
                return Ok(starved);
            }
            self.at = tag;
        }
        let rest = data.get(self.at..).unwrap_or(&[]);
        let size = frame_size(rest);
        // A frame cut to its own length is decoded without a look at what follows it, so it
        // need not wait for the next. Anything else is searched once the whole file is here.
        let input = match size {
            Some((bytes, _)) if !whole => match rest.get(..bytes) {
                Some(frame) => frame,
                None => return Ok(Progress::Starved),
            },
            _ if !whole => return Ok(Progress::Starved),
            _ => rest,
        };
        if input.is_empty() {
            return Ok(Progress::Ended);
        }
        if self.stream.is_none() && size.is_none() {
            // Junk before the first frame, which decides what the first frame is.
            if let Some(first) = nanomp3::frames(input).next().filter(|f| f.offset > 0) {
                self.at += first.offset;
                return Ok(Progress::Decoded);
            }
        }
        // The first frame may carry the stream's length in place of audio.
        if self.stream.is_none() {
            let tag = size
                .and_then(|(bytes, _)| input.get(..bytes))
                .and_then(VbrTag::parse);
            if let (Some(tag), Some((bytes, samples))) = (tag, size) {
                self.at += bytes;
                self.stream = Some(Stream::tagged(&tag, samples));
                return Ok(Progress::Decoded);
            }
        }
        let mut out = [0.0f32; MAX_SAMPLES_PER_FRAME];
        let (used, result) = self.decoder.decode(input, &mut out);
        let start = self.at;
        self.at += used;
        let frame = match &result {
            Ok(frame) => frame,
            // No frame is left: before the first one this is junk to be passed over.
            Err(DecodeError::NoFrame) => {
                return Ok(
                    if used == 0 || self.stream.as_ref().is_some_and(Stream::read) {
                        Progress::Ended
                    } else {
                        Progress::Decoded
                    },
                );
            }
            Err(error) => match error.frame_info() {
                Some(frame) => frame,
                None => return Ok(Progress::Ended),
            },
        };
        let channels = usize::from(frame.channels.num());
        let stream = self.stream.get_or_insert_with(Stream::untagged);
        if stream.rate == 0 {
            pcm.format(frame.sample_rate, channels)?;
            stream.rate = frame.sample_rate;
            stream.channels = channels;
        }
        // Godot stops at a change of rate or channels.
        if frame.sample_rate != stream.rate || channels != stream.channels {
            require(pcm.frames() > 0, "sample-format")?;
            return Ok(Progress::Ended);
        }
        let made = result.map_or(0, |frame| frame.samples_produced);
        if made == 0 {
            // A frame the bit reservoir cannot fill still counts against the delay.
            let lost = frame_size(data.get(start..).unwrap_or(&[])).map_or(0, |(_, n)| n);
            stream.skip = stream.skip.saturating_sub(lost);
            return Ok(Progress::Decoded);
        }
        let skip = stream.skip.min(made);
        stream.skip -= skip;
        let left = stream
            .frames
            .map_or(u64::MAX, |all| all.saturating_sub(pcm.frames() as u64));
        let take = (made - skip).min(usize::try_from(left).unwrap_or(usize::MAX));
        for &sample in &out[skip * channels..(skip + take) * channels] {
            pcm.push(sample);
        }
        let done = stream.frames.is_some_and(|all| pcm.frames() as u64 >= all);
        Ok(if done {
            Progress::Ended
        } else {
            Progress::Decoded
        })
    }
}

impl Stream {
    fn untagged() -> Self {
        Self {
            rate: 0,
            channels: 0,
            skip: 0,
            frames: None,
        }
    }

    /// Whether a frame of audio has been read.
    fn read(&self) -> bool {
        self.rate != 0
    }

    /// As `mp3dec_load_index` reads a Xing or Info frame, of `samples` samples a frame.
    fn tagged(tag: &VbrTag, samples: usize) -> Self {
        let mut stream = Self::untagged();
        let Some(frames) = tag.frames else {
            return stream;
        };
        let (delay, padding) = tag
            .encoder_delay_padding
            .map_or((0, 0), |(delay, padding)| {
                (
                    i64::from(delay) + DECODER_DELAY,
                    i64::from(padding) - DECODER_DELAY,
                )
            });
        let mut all = samples as i64 * i64::from(frames);
        if all >= delay {
            all -= delay;
        }
        if padding > 0 && all >= padding {
            all -= padding;
        }
        stream.skip = delay as usize;
        // A length of nothing is read as no length at all.
        stream.frames = (all > 0).then_some(all as u64);
        stream
    }
}

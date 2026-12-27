//! An MP3 or Ogg Vorbis file to PCM16 at its own rate, one frame or packet at a time.
//!
//! Loop points are positions on the timeline of Godot's decoder, so both formats are cut where
//! Godot 4.5.1 cuts them: MP3 as its `minimp3_ex` trims the delay and padding a LAME tag names,
//! Ogg Vorbis as `libvorbis` trims to the pages' granule positions. The file is the host's and is
//! not trusted: the `sample` message bounds what it may decode to.

mod mp3;
mod vorbis;

use crate::{require, ProtocolError, SampleCodec};

/// What the `sample` message says of its file.
#[derive(Debug, Clone, Copy)]
pub(crate) struct Bounds {
    pub rate: f64,
    pub channels: u8,
    pub length_ms: f64,
}

impl Bounds {
    /// The most frames a file of `rate` Hz may hold: the announced length and a second more.
    pub fn most_frames(&self, rate: u32) -> usize {
        let length = (self.length_ms / 1000.0 * f64::from(rate)).ceil();
        (length as usize).saturating_add(rate as usize)
    }
}

/// The most frames reserved ahead: a message may claim any length.
const RESERVE_FRAMES: usize = 1 << 21;

/// The frames a file has decoded to.
struct Pcm {
    bounds: Bounds,
    /// 1 or 2: of more channels the first two are kept, as Godot plays them.
    channels: usize,
    /// Interleaved.
    samples: Vec<i16>,
    /// The most frames the file may make: its announced length and a second more.
    most: usize,
}

impl Pcm {
    /// Takes the file's own format, which has to be the announced one.
    fn format(&mut self, rate: u32, channels: usize) -> Result<(), ProtocolError> {
        require(f64::from(rate) == self.bounds.rate, "sample-rate")?;
        require(
            channels == usize::from(self.bounds.channels),
            "sample-channels",
        )?;
        self.channels = channels.min(2);
        self.most = self.bounds.most_frames(rate);
        self.samples
            .reserve(self.most.min(RESERVE_FRAMES) * self.channels);
        Ok(())
    }

    fn frames(&self) -> usize {
        self.samples.len().checked_div(self.channels).unwrap_or(0)
    }

    fn push(&mut self, sample: f32) {
        // `as` saturates.
        self.samples.push((sample * 32768.0).round() as i16);
    }

    /// Whether the file has made all it may. What is over is dropped.
    fn full(&mut self) -> bool {
        let full = self.channels > 0 && self.frames() >= self.most;
        if full {
            self.samples.truncate(self.most * self.channels);
        }
        full
    }
}

/// What one [`Decoder::step`] did.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum Progress {
    /// It took a unit of the file; more may be left.
    Decoded,
    /// The file as far as it has arrived holds no further whole unit.
    Starved,
    /// Every frame is made.
    Ended,
}

enum Format {
    Mp3(Box<mp3::Mp3>),
    Vorbis(Box<vorbis::Vorbis>),
}

pub(crate) struct Decoder {
    format: Format,
    pcm: Pcm,
}

impl Decoder {
    /// `None` for [`SampleCodec::Wav`], which needs no decoder.
    pub fn new(codec: SampleCodec, bounds: Bounds) -> Option<Self> {
        let format = match codec {
            SampleCodec::Mp3 => Format::Mp3(Box::default()),
            SampleCodec::OggVorbis => Format::Vorbis(Box::default()),
            SampleCodec::Wav => return None,
        };
        let pcm = Pcm {
            bounds,
            channels: 0,
            samples: Vec::new(),
            most: 0,
        };
        Some(Self { format, pcm })
    }

    /// Decodes at most one MP3 frame or Vorbis packet. `data` is the file from its start, as far
    /// as it has arrived, and `whole` says that no more follows. An error means the file is not
    /// one this can play; a damaged frame or packet within it is passed over.
    pub fn step(&mut self, data: &[u8], whole: bool) -> Result<Progress, ProtocolError> {
        if self.pcm.full() {
            return Ok(Progress::Ended);
        }
        let progress = match &mut self.format {
            Format::Mp3(mp3) => mp3.step(data, whole, &mut self.pcm)?,
            Format::Vorbis(vorbis) => vorbis.step(data, whole, &mut self.pcm)?,
        };
        if progress == Progress::Ended {
            require(self.pcm.frames() > 0, "sample-empty")?;
        }
        self.pcm.full();
        Ok(progress)
    }

    /// 1 or 2; 0 until the file's header is read.
    pub fn channels(&self) -> usize {
        self.pcm.channels
    }

    /// The frames made so far. Those made earlier do not change.
    pub fn frames(&self) -> usize {
        self.pcm.frames()
    }

    /// Interleaved.
    pub fn pcm(&self) -> &[i16] {
        &self.pcm.samples
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // `tests/data/godot_decode.gd` says how these are made.
    const MP3: &[u8] = include_bytes!("../tests/data/sweep.mp3");
    const OGG: &[u8] = include_bytes!("../tests/data/sweep.ogg");
    const MP3_GODOT: &[u8] = include_bytes!("../tests/data/sweep.mp3.godot");
    const OGG_GODOT: &[u8] = include_bytes!("../tests/data/sweep.ogg.godot");
    const FILES: [(SampleCodec, &[u8], u8, &[u8]); 2] = [
        (SampleCodec::Mp3, MP3, 1, MP3_GODOT),
        (SampleCodec::OggVorbis, OGG, 2, OGG_GODOT),
    ];
    /// Both files' length: 0.3 s at 44100 Hz.
    const FRAMES: usize = 13_230;
    /// The reference loops from 0.1 s.
    const LOOP_FROM: usize = 4410;

    fn decoder(codec: SampleCodec, channels: u8, length_ms: f64) -> Decoder {
        let bounds = Bounds {
            rate: 44_100.0,
            channels,
            length_ms,
        };
        Decoder::new(codec, bounds).expect("a coded sample")
    }

    /// Decodes a file that is all here.
    fn finish(decoder: &mut Decoder, data: &[u8]) -> Result<(), ProtocolError> {
        for _ in 0..=data.len() {
            if decoder.step(data, true)? == Progress::Ended {
                return Ok(());
            }
        }
        panic!("the decoder does not end");
    }

    fn whole(codec: SampleCodec, data: &[u8], channels: u8) -> Result<Decoder, ProtocolError> {
        let mut decoder = decoder(codec, channels, 300.0);
        finish(&mut decoder, data).map(|()| decoder)
    }

    /// An Ogg whose one codebook has 16,777,215 entries of 65,535 dimensions. `lewton` would
    /// reserve a float for each before it reads one, and the process would end.
    #[test]
    fn a_codebook_that_would_exhaust_memory_is_refused() {
        const HEX: &str = "\
            4f676753000200000000000000000000000000000000629f9e31011e01766f72626973000000000244ac\
            0000000000000077010000000000b8014f676753000000000000000000000000000001000000b20148a7\
            02102503766f7262697300000000000000000105766f7262697300424356ffffffffffc1ffff7f000000\
            0000000000000000000000000000";
        let file: Vec<u8> = (0..HEX.len())
            .step_by(2)
            .map(|at| u8::from_str_radix(&HEX[at..at + 2], 16).expect("hex"))
            .collect();
        let refused = whole(SampleCodec::OggVorbis, &file, 2).map(|_| ());
        assert_eq!(refused, Err(ProtocolError("sample-vorbis")));
    }

    #[test]
    fn five_seconds_of_vorbis_decode() {
        const FILE: &[u8] = include_bytes!("../tests/data/five_seconds.ogg");
        let mut decoder = decoder(SampleCodec::OggVorbis, 2, 5000.0);
        finish(&mut decoder, FILE).expect("decodes");
        assert_eq!((decoder.channels(), decoder.frames()), (2, 5 * 44_100));
    }

    #[test]
    fn length_start_and_loop_point_are_godots() {
        for (codec, data, channels, godot) in FILES {
            let decoder = whole(codec, data, channels).expect("decodes");
            assert_eq!(decoder.frames(), FRAMES, "{codec:?}");
            let channels = usize::from(channels);
            assert_eq!(decoder.channels(), channels);
            let godot: Vec<i16> = godot
                .chunks_exact(2)
                .map(|x| i16::from_le_bytes([x[0], x[1]]))
                .collect();
            let written = godot.len() / channels;
            assert!(written > FRAMES);
            for frame in 0..written {
                // Past its end the file is heard again from the loop point.
                let ours = if frame < FRAMES {
                    frame
                } else {
                    LOOP_FROM + frame - FRAMES
                };
                for channel in 0..channels {
                    let got = i32::from(decoder.pcm()[ours * channels + channel]);
                    let want = i32::from(godot[frame * channels + channel]);
                    assert!(
                        (got - want).abs() <= 2,
                        "{codec:?} frame {frame} channel {channel}: {got}, Godot {want}"
                    );
                }
            }
        }
    }

    #[test]
    fn pieces_make_what_the_whole_file_makes() {
        for (codec, data, channels, _) in FILES {
            let want = whole(codec, data, channels).expect("decodes");
            for piece in [1, 7, 1000] {
                let mut decoder = decoder(codec, channels, 300.0);
                let mut here = 0;
                while here < data.len() {
                    here = data.len().min(here + piece);
                    while decoder.step(&data[..here], false).expect("decodes") == Progress::Decoded
                    {
                    }
                }
                finish(&mut decoder, data).expect("decodes");
                assert!(decoder.pcm() == want.pcm(), "{codec:?} by {piece}");
            }
        }
    }

    #[test]
    fn a_truncated_file_makes_no_more_than_its_start() {
        for (codec, data, channels, _) in FILES {
            let full = whole(codec, data, channels).expect("decodes");
            for length in (0..data.len()).step_by(13) {
                match whole(codec, &data[..length], channels) {
                    Ok(cut) => assert!(cut.frames() <= full.frames(), "{codec:?} {length}"),
                    Err(ProtocolError(rule)) => assert!(rule.starts_with("sample-"), "{rule}"),
                }
            }
            assert!(whole(codec, &data[..3], channels).is_err());
        }
    }

    #[test]
    fn a_damaged_file_decodes_or_is_refused() {
        let mut value = 12_345u32;
        let mut next = move |below: usize| {
            value = value.wrapping_mul(1_103_515_245).wrapping_add(12_345);
            (value >> 8) as usize % below
        };
        for (codec, data, channels, _) in FILES {
            for round in 0..2000 {
                let mut damaged = data.to_vec();
                // Early rounds hit the headers.
                let reach = if round < 500 { 200 } else { data.len() };
                for _ in 0..1 + next(8) {
                    damaged[next(reach)] ^= 1 << next(8);
                }
                if let Ok(decoder) = whole(codec, &damaged, channels) {
                    // The announced length and a second more.
                    assert!(decoder.frames() <= FRAMES + 44_100, "{codec:?} {round}");
                }
            }
            assert!(whole(codec, &[0; 4000], channels).is_err(), "{codec:?}");
        }
    }

    #[test]
    fn a_file_that_is_not_what_was_announced_is_refused() {
        for (codec, data, channels, _) in FILES {
            let refused = whole(codec, data, 3 - channels).err();
            assert_eq!(refused, Some(ProtocolError("sample-channels")));
            let bounds = Bounds {
                rate: 48_000.0,
                channels,
                length_ms: 300.0,
            };
            let mut decoder = Decoder::new(codec, bounds).expect("a coded sample");
            let refused = finish(&mut decoder, data).err();
            assert_eq!(refused, Some(ProtocolError("sample-rate")));
        }
    }

    #[test]
    fn what_is_past_the_announced_length_and_a_second_is_dropped() {
        // The audio frames, after the one that carries the length, many times over.
        let start = nanomp3::frames(MP3).nth(1).expect("audio").offset;
        let mut long = Vec::new();
        for _ in 0..8 {
            long.extend_from_slice(&MP3[start..]);
        }
        let mut decoder = decoder(SampleCodec::Mp3, 1, 100.0);
        finish(&mut decoder, &long).expect("decodes");
        assert_eq!(decoder.frames(), 4410 + 44_100);
    }

    #[test]
    fn a_wav_needs_no_decoder() {
        let bounds = Bounds {
            rate: 44_100.0,
            channels: 1,
            length_ms: 1.0,
        };
        assert!(Decoder::new(SampleCodec::Wav, bounds).is_none());
    }
}

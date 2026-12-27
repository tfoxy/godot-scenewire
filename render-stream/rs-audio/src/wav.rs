//! RIFF/WAVE with 16-bit PCM, the sample format every host can serve.

use crate::{require, ProtocolError};

const PCM: u16 = 1;
/// A `fmt ` chunk that names its format in a GUID, whose first two bytes are the format code.
const EXTENSIBLE: u16 = 0xfffe;
/// The rates WebAudio gives a buffer. The lower one also bounds how much larger a sample can
/// grow on its way to the output rate.
const RATE_MIN: u32 = 3000;
const RATE_MAX: u32 = 768_000;

/// A decoded sample at its own rate. Of more than two channels, the first two are kept: the
/// others never reach a stereo output.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Wav {
    pub rate: u32,
    /// 1 or 2.
    pub channels: u8,
    /// Interleaved.
    pub pcm: Vec<i16>,
}

impl Wav {
    pub fn frames(&self) -> usize {
        self.pcm.len() / usize::from(self.channels)
    }
}

fn u16_at(bytes: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([bytes[at], bytes[at + 1]])
}

fn u32_at(bytes: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([bytes[at], bytes[at + 1], bytes[at + 2], bytes[at + 3]])
}

/// Where a WAV's samples lie, as its header says.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct Layout {
    pub rate: u32,
    /// The channels the file holds, of which [`Layout::kept`] are read.
    pub channels: usize,
    /// The offset of the first sample.
    data: usize,
    /// Whole frames, at least one.
    pub frames: usize,
}

impl Layout {
    /// 1 or 2.
    pub fn kept(&self) -> usize {
        self.channels.min(2)
    }

    /// The sample of a kept `channel` in frame `frame`, from the bytes [`parse_wav`] read.
    pub fn sample(&self, bytes: &[u8], frame: usize, channel: usize) -> i16 {
        let at = self.data + 2 * (frame * self.channels + channel);
        i16::from_le_bytes([bytes[at], bytes[at + 1]])
    }

    /// The whole frames that `bytes`, the file as far as it is here, holds.
    pub fn arrived(&self, bytes: &[u8]) -> usize {
        (bytes.len().saturating_sub(self.data) / (2 * self.channels)).min(self.frames)
    }
}

/// Reads the header alone. A WAV this accepts decodes.
pub(crate) fn parse_wav(bytes: &[u8]) -> Result<Layout, ProtocolError> {
    read_header(bytes, true)?.ok_or(ProtocolError("wav-data"))
}

/// The header of a file of which `bytes` is the start: `None` while it is not all here. The
/// frames are those the `data` chunk declares, of which [`Layout::arrived`] counts what is here.
pub(crate) fn parse_wav_start(bytes: &[u8]) -> Result<Option<Layout>, ProtocolError> {
    read_header(bytes, false)
}

fn read_header(bytes: &[u8], whole: bool) -> Result<Option<Layout>, ProtocolError> {
    if bytes.len() < 12 && !whole {
        return Ok(None);
    }
    require(
        bytes.len() >= 12 && &bytes[..4] == b"RIFF" && &bytes[8..12] == b"WAVE",
        "wav-riff",
    )?;
    let mut format = None;
    let mut rest = &bytes[12..];
    while rest.len() >= 8 {
        let size = u32_at(rest, 4) as usize;
        let body = rest[8..].get(..size);
        let data = &rest[..4] == b"data";
        let body = match body {
            Some(body) => body,
            None if whole => return Err(ProtocolError("wav-chunk")),
            // The samples themselves need not be here.
            None if data => &[],
            None => return Ok(None),
        };
        match &rest[..4] {
            b"fmt " => {
                require(body.len() >= 16, "wav-format")?;
                let code = match u16_at(body, 0) {
                    EXTENSIBLE if body.len() >= 40 => u16_at(body, 24),
                    code => code,
                };
                let channels = usize::from(u16_at(body, 2));
                let rate = u32_at(body, 4);
                require(code == PCM && u16_at(body, 14) == 16, "wav-format")?;
                require(channels > 0, "wav-channels")?;
                require((RATE_MIN..=RATE_MAX).contains(&rate), "wav-rate")?;
                format = Some((channels, rate));
            }
            b"data" => {
                let (channels, rate) = format.ok_or(ProtocolError("wav-format"))?;
                let frames = size / (2 * channels);
                require(frames > 0, "wav-empty")?;
                return Ok(Some(Layout {
                    rate,
                    channels,
                    data: bytes.len() - rest.len() + 8,
                    frames,
                }));
            }
            _ => {}
        }
        // Chunks are padded to an even length.
        rest = rest.get(8 + size + (size & 1)..).unwrap_or(&[]);
    }
    if whole {
        Err(ProtocolError("wav-data"))
    } else {
        Ok(None)
    }
}

pub fn decode_wav(bytes: &[u8]) -> Result<Wav, ProtocolError> {
    let layout = parse_wav(bytes)?;
    let kept = layout.kept();
    let pcm = (0..layout.frames)
        .flat_map(|frame| (0..kept).map(move |channel| layout.sample(bytes, frame, channel)))
        .collect();
    Ok(Wav {
        rate: layout.rate,
        channels: kept as u8,
        pcm,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    fn chunk(id: &[u8; 4], body: &[u8]) -> Vec<u8> {
        let mut out = id.to_vec();
        out.extend_from_slice(&(body.len() as u32).to_le_bytes());
        out.extend_from_slice(body);
        out.resize(out.len() + (body.len() & 1), 0);
        out
    }

    fn format(code: u16, channels: u16, rate: u32, bits: u16) -> Vec<u8> {
        let mut body = Vec::new();
        for value in [code, channels] {
            body.extend_from_slice(&value.to_le_bytes());
        }
        body.extend_from_slice(&rate.to_le_bytes());
        body.extend_from_slice(&[0; 6]);
        body.extend_from_slice(&bits.to_le_bytes());
        chunk(b"fmt ", &body)
    }

    fn riff(chunks: &[Vec<u8>]) -> Vec<u8> {
        let body = chunks.concat();
        let mut out = chunk(b"RIFF", &[]);
        out[4..8].copy_from_slice(&(4 + body.len() as u32).to_le_bytes());
        out.extend_from_slice(b"WAVE");
        out.extend_from_slice(&body);
        out
    }

    fn data(samples: &[i16]) -> Vec<u8> {
        let bytes: Vec<u8> = samples.iter().flat_map(|x| x.to_le_bytes()).collect();
        chunk(b"data", &bytes)
    }

    #[test]
    fn reads_pcm16_past_other_chunks_and_keeps_two_channels() {
        let odd = chunk(b"LIST", &[1, 2, 3]);
        let wav = decode_wav(&riff(&[
            odd,
            format(PCM, 3, 8000, 16),
            data(&[1, 2, 3, 4, 5, 6]),
        ]))
        .unwrap();
        assert_eq!((wav.rate, wav.channels), (8000, 2));
        assert_eq!(wav.pcm, [1, 2, 4, 5]);

        let mut extensible = vec![0u8; 40];
        extensible[..16].copy_from_slice(&format(EXTENSIBLE, 1, 8000, 16)[8..]);
        extensible[24] = PCM as u8;
        let wav = decode_wav(&riff(&[chunk(b"fmt ", &extensible), data(&[7])])).unwrap();
        assert_eq!(wav.pcm, [7]);
    }

    #[test]
    fn the_header_is_read_once_it_is_here_and_the_frames_as_they_come() {
        let file = riff(&[format(PCM, 2, 8000, 16), data(&[1, 2, 3, 4, 5, 6])]);
        let header = file.len() - 12;
        for length in 0..header {
            assert_eq!(parse_wav_start(&file[..length]), Ok(None), "{length}");
        }
        for length in header..=file.len() {
            let layout = parse_wav_start(&file[..length]).unwrap().expect("header");
            assert_eq!(layout.frames, 3);
            assert_eq!(layout.arrived(&file[..length]), (length - header) / 4);
        }
        assert_eq!(
            parse_wav_start(b"RIFX00000000"),
            Err(ProtocolError("wav-riff"))
        );
    }

    #[test]
    fn refuses_what_it_cannot_play() {
        let good = format(PCM, 1, 48_000, 16);
        let sound = data(&[1]);
        let whole = riff(&[good.clone(), sound.clone()]);
        assert!(decode_wav(&whole).is_ok());
        let mut not_riff = whole.clone();
        not_riff[0] = b'X';
        let mut not_wave = whole.clone();
        not_wave[8] = b'X';
        let short_format = chunk(b"fmt ", &[0; 14]);
        for (bytes, rule) in [
            (not_riff, "wav-riff"),
            (not_wave, "wav-riff"),
            (whole[..11].to_vec(), "wav-riff"),
            (whole[..whole.len() - 1].to_vec(), "wav-chunk"),
            (riff(&[short_format, sound.clone()]), "wav-format"),
            (
                riff(&[format(3, 1, 48_000, 16), sound.clone()]),
                "wav-format",
            ),
            (
                riff(&[format(PCM, 1, 48_000, 8), sound.clone()]),
                "wav-format",
            ),
            (riff(&[sound.clone(), good.clone()]), "wav-format"),
            (
                riff(&[format(PCM, 0, 48_000, 16), sound.clone()]),
                "wav-channels",
            ),
            (riff(&[format(PCM, 1, 0, 16), sound.clone()]), "wav-rate"),
            (
                riff(&[format(PCM, 1, RATE_MIN - 1, 16), sound.clone()]),
                "wav-rate",
            ),
            (riff(&[format(PCM, 1, RATE_MAX + 1, 16), sound]), "wav-rate"),
            (riff(&[good.clone(), data(&[])]), "wav-empty"),
            (riff(&[format(PCM, 2, 48_000, 16), data(&[1])]), "wav-empty"),
            (riff(&[good]), "wav-data"),
        ] {
            assert_eq!(decode_wav(&bytes), Err(ProtocolError(rule)), "{rule}");
        }
    }
}

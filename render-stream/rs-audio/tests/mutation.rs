//! Seeded mutation of accepted inputs: no input makes a decoder panic, and what a binary
//! decoder accepts encodes back to the same bytes.

mod common;
#[path = "common/samples.rs"]
mod samples;

use common::{error_text, host_texts, ready_text, unhex, vectors, KEY};
use render_stream_audio::*;
use samples::SampleDef;

/// xorshift64*: reproducible inputs without a dependency.
struct Rng(u64);

impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 >> 12;
        self.0 ^= self.0 << 25;
        self.0 ^= self.0 >> 27;
        self.0.wrapping_mul(0x2545_f491_4f6c_dd1d)
    }

    fn below(&mut self, n: usize) -> usize {
        (self.next() % n.max(1) as u64) as usize
    }

    /// One to four edits: flip, overwrite, truncate, insert, delete or duplicate a span.
    fn mutate(&mut self, seed: &[u8], alphabet: &[u8]) -> Vec<u8> {
        let mut bytes = seed.to_vec();
        for _ in 0..1 + self.below(4) {
            let at = self.below(bytes.len() + 1);
            let byte = match self.below(2) {
                0 => alphabet[self.below(alphabet.len())],
                _ => self.next() as u8,
            };
            match self.below(6) {
                0 if at < bytes.len() => bytes[at] ^= 1 << self.below(8),
                1 if at < bytes.len() => bytes[at] = byte,
                2 => bytes.truncate(at),
                3 => bytes.insert(at, byte),
                4 if at < bytes.len() => {
                    bytes.remove(at);
                }
                _ => {
                    let end = at + self.below((bytes.len() - at).min(64) + 1);
                    let span = bytes[at..end].to_vec();
                    bytes.splice(at..at, span);
                }
            }
        }
        bytes
    }
}

const ROUNDS: usize = 4000;
const JSON_ALPHABET: &[u8] = b"{}[]\":,.-+eE0123456789 nulltrue\\u";

#[test]
fn blocks_and_prefixes() {
    let mut rng = Rng(0x6773_772d_6175_6431);
    let context = BlockContext::default();
    let seeds: Vec<Vec<u8>> = ["blocks", "prefixes"]
        .iter()
        .flat_map(|section| vectors(section))
        .map(|v| unhex(v["hex"].as_str().unwrap()))
        .collect();
    let (mut blocks, mut prefixes) = (0, 0);
    for seed in &seeds {
        for _ in 0..ROUNDS / 4 {
            let bytes = rng.mutate(seed, &[0, 1, 2, 3, 4, 0x47, 0x41, 0xff]);
            if let Ok(block) = decode_block(&bytes, &context) {
                let again = encode_block(&block.header, block.payload, &context);
                assert_eq!(again.as_deref(), Ok(bytes.as_slice()));
                blocks += 1;
            }
            if let Ok(prefix) = decode_prefix(&bytes) {
                assert_eq!(encode_prefix(&prefix).as_deref(), Ok(bytes.as_slice()));
                prefixes += 1;
            }
        }
    }
    // The mutations reach past the refusals.
    assert!(blocks > 0 && prefixes > 0);
}

#[test]
fn texts() {
    let mut rng = Rng(0x6773_772d_6175_6432);
    let seeds: Vec<String> = host_texts()
        .into_iter()
        .map(|(_, text)| text)
        .chain([ready_text(), error_text()])
        .map(|text| text.to_string())
        .collect();
    let decode = |text: &str| {
        let host = decode_host_text(text).is_ok();
        let handshake = decode_handshake(text).is_ok();
        let error = decode_error(text).is_ok();
        host || handshake || error
    };
    let mut accepted = 0;
    for seed in &seeds {
        for end in 0..=seed.len() {
            decode(&seed[..end]);
        }
        for _ in 0..ROUNDS {
            let bytes = rng.mutate(seed.as_bytes(), JSON_ALPHABET);
            accepted += usize::from(decode(&String::from_utf8_lossy(&bytes)));
        }
    }
    assert!(accepted > 0);
}

#[test]
fn keys() {
    let mut rng = Rng(0x6773_772d_6175_6433);
    for _ in 0..ROUNDS {
        let bytes = rng.mutate(KEY.as_bytes(), b"|=, \t:/");
        let path = String::from_utf8_lossy(&bytes);
        let value = f32::from_bits(rng.next() as u32);
        if let Ok(key) = canonical_key(&path, &[(&path, value), ("v", value)]) {
            key_id(&key).unwrap();
        }
        let _ = key_id(&path);
        match float_r(value) {
            Ok(text) => assert_eq!(text.parse::<f32>().map(f32::to_bits), Ok(value.to_bits())),
            Err(_) => assert!(!value.is_finite()),
        }
    }
}

/// An asset is a host's bytes too: decoding it, and converting and looping what decodes, never
/// panics.
#[test]
fn wav_assets() {
    let mut rng = Rng(0x6773_772d_6175_6434);
    let pcm: Vec<i16> = (0..120).map(|n| n * 270).collect();
    let mut extra = samples::wav(22_050, 2, &pcm);
    extra.splice(12..12, *b"LIST\x03\x00\x00\x00abc\x00");
    let seeds = [
        samples::wav(48_000, 1, &pcm),
        samples::wav(3_000, 3, &pcm),
        extra,
    ];
    let (mut control, mut mix) = mixer(48_000);
    let looped = SampleDef::new(1).looping("pingpong", 3, 30);
    let mut out = [0.0f32; 256];
    let (mut decoded, mut played) = (0, 0);
    for seed in &seeds {
        for round in 0..ROUNDS / 2 {
            let bytes = rng.mutate(seed, b"RIFFWAVEfmt data\x00\x01\x02\x10\xfe\xff");
            let Ok(wav) = decode_wav(&bytes) else {
                continue;
            };
            decoded += 1;
            assert!((1..=2).contains(&wav.channels));
            assert!(wav.frames() > 0 && wav.pcm.len() == wav.frames() * usize::from(wav.channels));
            // A sample of its own each time: the registration asks for the asset again.
            if round % 8 == 0 {
                control.reset();
                let mut def = SampleDef::new(looped.id + decoded);
                (def.mode, def.begin, def.end) = (looped.mode, looped.begin, looped.end);
                samples::register(&mut control, &def, &bytes);
                samples::Voice::new(1, def.id).start(&mut control, 0);
                let loaded = control.sample_data(samples::hash(def.id), &bytes);
                while control.convert_sample(0.0) {}
                played += usize::from(loaded.is_ok());
                mix.render(&mut out);
                control.pump();
            }
        }
    }
    assert!(decoded > 0 && played > 0);
}

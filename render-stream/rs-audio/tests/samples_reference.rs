//! The shared sample script through the Rust mixer, against what the web client's sample engine
//! played (packages/render-stream-client/test/audio-sample-reference.test.ts writes the
//! reference). `--nocapture` prints each case's difference.

use std::collections::{HashMap, HashSet};

use render_stream_audio::{
    decode_host_text, mixer, Control, HostEvent, HostText, Render, Sha256Hex, NEW_SAMPLE_HOLD_MS,
};
use serde_json::Value;

const FIXTURES: &str = concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/../../packages/render-stream-client/test/fixtures/audio-samples"
);
const QUANTUM: usize = 128;
/// With the reference's own rounding of half a PCM16 step, at most 1e-4 from the web client.
const TOLERANCE: f64 = 8e-5;
/// How far below the web client's signal the difference has to stay.
const SIGNAL_TO_DIFFERENCE_DB: f64 = 50.0;
/// A step this large between two frames is a start, a stop, a loop point or a gain change; the
/// smooth fixtures move far less.
const JUMP: f64 = 0.02;
/// Frames around a jump that the level comparison leaves out. A resampled sample rings around
/// its ends, each resampler in its own way; where the jumps lie is compared by itself.
const AROUND_JUMP: usize = 64;

fn read(name: &str) -> Vec<u8> {
    std::fs::read(format!("{FIXTURES}/{name}")).unwrap_or_else(|e| panic!("{name}: {e}"))
}

fn int(value: &Value, name: &str) -> u64 {
    value[name].as_u64().unwrap_or_else(|| panic!("{name}"))
}

struct Run<'a> {
    case: &'a Value,
    control: Control,
    render: Render,
    rate: u32,
    delivered: HashSet<Sha256Hex>,
    wanted: HashSet<Sha256Hex>,
}

impl Run<'_> {
    fn fixture(&self, hash: Sha256Hex) -> Vec<u8> {
        let name = self.case["hashes"][hash.to_string()]
            .as_str()
            .expect("hash");
        read(&format!("{name}.wav"))
    }

    /// Answers every fetch whose data the script has delivered.
    fn fetch(&mut self, now_ms: f64) {
        while let Some(fetch) = self.control.take_fetch() {
            self.wanted.insert(fetch.hash);
        }
        let ready: Vec<Sha256Hex> = self.wanted.intersection(&self.delivered).copied().collect();
        for hash in ready {
            self.wanted.remove(&hash);
            let bytes = self.fixture(hash);
            self.control.sample_data(hash, &bytes).expect("sample data");
            while self.control.convert_sample(now_ms) {}
        }
    }

    fn apply(&mut self, step: &Value, now_ms: f64) {
        if let Some(name) = step["data"].as_str() {
            let hashes = self.case["hashes"].as_object().expect("hashes");
            let hash = hashes
                .iter()
                .find(|(_, v)| v.as_str() == Some(name))
                .map(|(hash, _)| Sha256Hex::parse(hash).expect("hash"))
                .expect("fixture");
            self.delivered.insert(hash);
            // The web engine holds no voice back for the routes after a snapshot. A session
            // lets go at the next other message about sound, as an FMOD one right after it.
            self.control.end_snapshot(now_ms);
        } else {
            let text = step["text"].to_string();
            let HostText::Event { at, event } = decode_host_text(&text).expect("host text") else {
                panic!("not an event: {text}");
            };
            match &event {
                HostEvent::AudioState { godot, .. } => {
                    self.control
                        .godot_snapshot(godot.as_ref().expect("godot"), at.t, now_ms)
                }
                // Nor does it wait for a route that may follow a new sample's voice.
                event @ HostEvent::Sample(_) => {
                    let registered_ms = now_ms - NEW_SAMPLE_HOLD_MS;
                    self.control.godot_event(event, at.t, registered_ms)
                }
                event => self.control.godot_event(event, at.t, now_ms),
            }
            .unwrap_or_else(|e| panic!("{e}: {text}"));
        }
        self.fetch(now_ms);
    }

    fn play(mut self) -> Vec<f32> {
        let steps = self.case["steps"].as_array().expect("steps");
        let rate = u64::from(self.rate);
        let quantum_at = |ms: u64| (ms * rate / (1000 * QUANTUM as u64)) as usize;
        let quanta = quantum_at(int(self.case, "duration_ms"));
        let mut out = vec![0.0f32; quanta * QUANTUM * 2];
        let mut next = 0;
        for (q, quantum) in out.chunks_exact_mut(QUANTUM * 2).enumerate() {
            // The identity clock: a message's `t` is its output time, as in the web run.
            let now_ms = (q * QUANTUM) as f64 * 1000.0 / f64::from(self.rate);
            while next < steps.len() && quantum_at(int(&steps[next], "ms")) <= q {
                self.apply(&steps[next], now_ms);
                next += 1;
            }
            self.control.pump();
            self.render.render(quantum);
        }
        assert_eq!(next, steps.len());
        assert_eq!(self.control.counters().sample_voices_refused, 0);
        out
    }
}

/// The frames where either channel jumps: of each run of large steps, the largest, since a
/// resampler's ringing puts smaller ones on both sides of a discontinuity.
fn jumps(pcm: &[f64]) -> Vec<usize> {
    let mut jumps: Vec<(usize, f64)> = Vec::new();
    let mut last = None;
    let mut before = [0.0; 2];
    for (frame, now) in pcm.chunks_exact(2).enumerate() {
        let step: f64 = (now[0] - before[0]).abs().max((now[1] - before[1]).abs());
        if step > JUMP {
            match jumps.last_mut() {
                Some(jump) if last.is_some_and(|last| frame - last <= AROUND_JUMP / 2) => {
                    if step > jump.1 {
                        *jump = (frame, step);
                    }
                }
                _ => jumps.push((frame, step)),
            }
            last = Some(frame);
        }
        before = [now[0], now[1]];
    }
    jumps.into_iter().map(|(frame, _)| frame).collect()
}

/// The first and last frames that are not silent. The mixer's idle level counts as silence.
fn ends(pcm: &[f64]) -> [usize; 2] {
    let loud = |frame: &[f64]| frame.iter().any(|x| x.abs() > 1e-4);
    let first = pcm.chunks_exact(2).position(loud).expect("sound");
    let last = pcm.chunks_exact(2).rposition(loud).expect("sound");
    [first, last]
}

/// The reference's signal over the difference from it, in dB, leaving out the frames near
/// `edges`.
fn signal_to_difference(got: &[f64], want: &[f64], edges: &[usize]) -> f64 {
    let (mut signal, mut difference) = (0.0, 0.0);
    for (at, (got, want)) in got.iter().zip(want).enumerate() {
        if edges
            .iter()
            .any(|edge| edge.abs_diff(at / 2) <= AROUND_JUMP)
        {
            continue;
        }
        signal += want * want;
        difference += (got - want) * (got - want);
    }
    assert!(signal > 0.0, "nothing to compare");
    10.0 * (signal / difference).log10()
}

#[test]
fn plays_what_the_web_sample_engine_plays() {
    let script: Value = serde_json::from_slice(&read("script.json")).expect("script.json");
    let mut failures = Vec::new();
    for case in script["cases"].as_array().expect("cases") {
        let name = case["name"].as_str().expect("name");
        let rate = int(case, "rate") as u32;
        let (control, render) = mixer(rate);
        let run = Run {
            case,
            control,
            render,
            rate,
            delivered: HashSet::new(),
            wanted: HashSet::new(),
        };
        let got: Vec<f64> = run.play().into_iter().map(f64::from).collect();
        let want: Vec<f64> = read(&format!("{name}.s16le"))
            .chunks_exact(2)
            .map(|b| f64::from(i16::from_le_bytes([b[0], b[1]])) / 32768.0)
            .collect();
        assert_eq!(got.len(), want.len(), "{name} length");

        let (worst, at) = got
            .iter()
            .zip(&want)
            .enumerate()
            .map(|(at, (got, want))| ((got - want).abs(), at))
            .fold(
                (0.0, 0),
                |worst, next| {
                    if next.0 > worst.0 {
                        next
                    } else {
                        worst
                    }
                },
            );
        let whole = signal_to_difference(&got, &want, &[]);
        println!(
            "{name}: largest difference {worst:.6} at frame {}, {whole:.1} dB below the signal",
            at / 2
        );
        match case["compare"].as_str().expect("compare") {
            "exact" => {
                if worst > TOLERANCE {
                    failures.push(format!("{name}: {worst} apart at frame {}", at / 2));
                }
            }
            // Noise: any offset of a frame shows as a difference as large as the signal.
            "noise" => {
                if whole < SIGNAL_TO_DIFFERENCE_DB {
                    failures.push(format!("{name}: {whole:.1} dB"));
                }
            }
            "smooth" => {
                let (ours, theirs) = (jumps(&got), jumps(&want));
                let aligned = ours.len() == theirs.len()
                    && ours.iter().zip(&theirs).all(|(a, b)| a.abs_diff(*b) <= 1);
                let between = signal_to_difference(&got, &want, &theirs);
                println!(
                    "{name}: {} jumps within 1 frame: {aligned}; {between:.1} dB away from them",
                    theirs.len()
                );
                if !aligned {
                    failures.push(format!("{name}: jumps {ours:?}, web {theirs:?}"));
                }
                if between < SIGNAL_TO_DIFFERENCE_DB {
                    failures.push(format!("{name}: {between:.1} dB"));
                }
            }
            // A sine at pitch 1: only the resampling to the output rate differs.
            "tone" => {
                let theirs = ends(&want);
                let aligned = ends(&got)
                    .iter()
                    .zip(theirs)
                    .all(|(a, b)| a.abs_diff(b) <= AROUND_JUMP / 2);
                let between = signal_to_difference(&got, &want, &theirs);
                println!("{name}: ends aligned: {aligned}; {between:.1} dB away from them");
                if !aligned || between < SIGNAL_TO_DIFFERENCE_DB {
                    failures.push(format!("{name}: {between:.1} dB, aligned {aligned}"));
                }
            }
            other => panic!("unknown comparison {other}"),
        }
    }
    assert!(failures.is_empty(), "{}", failures.join("\n"));
}

/// Both runs have to hear something for the comparison to mean anything.
#[test]
fn every_reference_is_audible() {
    let script: Value = serde_json::from_slice(&read("script.json")).expect("script.json");
    let mut levels = HashMap::new();
    for case in script["cases"].as_array().expect("cases") {
        let name = case["name"].as_str().expect("name");
        let peak = read(&format!("{name}.s16le"))
            .chunks_exact(2)
            .map(|b| i16::from_le_bytes([b[0], b[1]]).unsigned_abs())
            .max()
            .unwrap_or(0);
        levels.insert(name, peak);
        assert!((1000..32767).contains(&peak), "{name} peaks at {peak}");
    }
    assert_eq!(levels.len(), 11);
}

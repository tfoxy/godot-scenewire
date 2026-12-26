//! The shared mixer script through the Rust mixer, against what the web client's `MixerCore`
//! played (packages/render-stream-client/test/audio-mixer.test.ts writes the reference).

#[path = "common/drive.rs"]
mod drive;

use std::collections::HashMap;

use drive::{cue, lane, lane_block, take_block, LaneBlock, TakeBlock, QUANTUM, TAKE_HASH};
use render_stream_audio::{key_id, mixer, Bankset, Control, CueKind, Gains, OutputStamp, Render};
use serde_json::Value;

const FIXTURES: &str = concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/../../packages/render-stream-client/test/fixtures/audio-mixer"
);
/// With the reference's own rounding of half a PCM16 step, at most 1e-4 from `MixerCore`.
const TOLERANCE: f64 = 8e-5;

fn script() -> Value {
    let text = std::fs::read_to_string(format!("{FIXTURES}/script.json")).expect("script.json");
    serde_json::from_str(&text).expect("script.json is JSON")
}

fn number(value: &Value, name: &str) -> f64 {
    value[name].as_f64().unwrap_or_else(|| panic!("{name}"))
}

fn int(value: &Value, name: &str) -> u64 {
    value[name].as_u64().unwrap_or_else(|| panic!("{name}"))
}

fn text<'a>(value: &'a Value, name: &str) -> &'a str {
    value[name].as_str().unwrap_or_else(|| panic!("{name}"))
}

fn flag(value: &Value, name: &str) -> bool {
    value[name].as_bool().unwrap_or(false)
}

/// Frame `n` of the script's source `name`.
fn signal(script: &Value, name: &str) -> impl Fn(usize) -> [i16; 2] {
    let step = |at: usize| script["signal"][name][at].as_u64().expect("signal");
    let (left, right) = (step(0), step(1));
    move |n| {
        let wave = |step: u64| 1500 + (n as u64 * step % 3000) as i16;
        [wave(left), -(wave(right) >> 1)]
    }
}

struct Run<'a> {
    script: &'a Value,
    control: Control,
    render: Render,
    /// Open take streams: their key and the frames received.
    open: HashMap<u64, (String, usize)>,
}

impl Run<'_> {
    fn cues(&self, key: &str, step: &Value) -> Vec<render_stream_audio::Cue> {
        step["cues"]
            .as_array()
            .expect("cues")
            .iter()
            .map(|v| {
                cue(
                    key,
                    text(v, "group"),
                    number(v, "volume"),
                    number(v, "pitch"),
                )
            })
            .collect()
    }

    fn apply(&mut self, step: &Value) {
        match text(step, "op") {
            "clock-reset" => self
                .control
                .clock()
                .reset(int(step, "capture_us"), number(step, "received_ms")),
            "clock-request" => self.control.clock().request(number(step, "c")),
            "clock-reply" => {
                self.control.clock().reply(
                    number(step, "c"),
                    int(step, "h"),
                    number(step, "received_ms"),
                );
            }
            "stamp" => self.control.set_output_stamp(Some(OutputStamp {
                output_s: step["output_s"].as_f64().unwrap_or(0.0),
                time_ms: step["time_ms"].as_f64().unwrap_or(0.0),
            })),
            "groups" => {
                let gains: Gains = step["gains"]
                    .as_object()
                    .expect("gains")
                    .iter()
                    .map(|(name, gain)| (name.clone(), gain.as_f64().expect("gain")))
                    .collect();
                self.control.groups(&gains, flag(step, "snapshot"));
            }
            "gate" => {
                let mut gate = cue("gate", text(step, "group"), 1.0, 1.0);
                let key = text(step, "key");
                if !key.is_empty() {
                    gate.key_id = key_id(key).expect("key");
                }
                gate.kind = match text(step, "kind") {
                    "loop-start" => CueKind::LoopStart,
                    "loop-stop" => CueKind::LoopStop,
                    "loop-stop-all" => CueKind::LoopStopAll,
                    other => panic!("gate kind {other}"),
                };
                self.control.gate(&gate);
            }
            "take-start" => {
                let key = text(step, "key").to_owned();
                let stream = int(step, "stream");
                let cues = self.cues(&key, step);
                self.control
                    .take_start(
                        stream as u32,
                        key_id(&key).expect("key"),
                        int(step, "frames") as u32,
                        &cues,
                    )
                    .expect("take start");
                self.open.insert(stream, (key, 0));
            }
            "take-block" => {
                let (key, received) = self.open.get_mut(&int(step, "stream")).expect("stream");
                let first = *received;
                let frames = int(step, "frames") as u16;
                *received += usize::from(frames);
                let source = signal(self.script, key);
                let block = TakeBlock {
                    stream: int(step, "stream") as u32,
                    index: int(step, "block") as u32,
                    frames,
                    last: flag(step, "last"),
                    silent: flag(step, "silent"),
                };
                take_block(&mut self.control, &block, |n| source(first + n));
            }
            "take-ready" => {
                let stream = int(step, "stream");
                let key = self.open[&stream].0.clone();
                let finished = self
                    .control
                    .take_ready(stream as u32, key_id(&key).expect("key"), TAKE_HASH)
                    .expect("take ready");
                assert!(finished.kept);
                let take = finished.take.expect("take");
                for cue in self.cues(&key, step) {
                    self.control.play(&take, &cue);
                }
            }
            "take-abort" => self.control.take_abort(int(step, "stream") as u32),
            "cue" => {
                let cue = cue(
                    text(step, "key"),
                    text(step, "group"),
                    number(step, "volume"),
                    number(step, "pitch"),
                );
                assert!(self.control.play_held(&cue), "take held");
            }
            "lane-block" => {
                let id = int(step, "lane") as u8;
                let group = self.script["lanes"]
                    .as_array()
                    .expect("lanes")
                    .iter()
                    .find(|l| l["id"] == id)
                    .map(|l| text(l, "group"))
                    .expect("lane");
                let block = LaneBlock {
                    lane: id,
                    stream: int(step, "stream") as u32,
                    index: int(step, "block") as u32,
                    gap: flag(step, "gap"),
                    due_us: (1_000_000.0 + number(step, "due_ms") * 1000.0).round() as u64,
                };
                let source = signal(self.script, &format!("lane{id}"));
                let first = block.index as usize * 512;
                lane_block(
                    &mut self.control,
                    &block,
                    &lane(id, group),
                    number(step, "ms"),
                    |n| source(first + n),
                );
            }
            "lane-stop" => self.control.lane_stop(int(step, "lane") as u8),
            "reset" => {
                self.open.clear();
                self.control.reset();
            }
            other => panic!("unknown op {other}"),
        }
    }
}

#[test]
fn plays_what_the_web_mixer_plays() {
    let script = script();
    let steps = script["steps"].as_array().expect("steps");
    for rate in script["rates"].as_array().expect("rates") {
        let rate = rate.as_u64().expect("rate") as u32;
        let (mut control, render) = mixer(rate);
        control.use_bankset(Bankset::parse(text(&script, "bankset")).expect("bankset"));
        let mut run = Run {
            script: &script,
            control,
            render,
            open: HashMap::new(),
        };
        let quantum_at = |ms: u64| (ms * u64::from(rate) / (1000 * QUANTUM as u64)) as usize;
        let quanta = quantum_at(int(&script, "duration_ms"));
        let mut out = vec![0.0f32; quanta * QUANTUM * 2];
        let mut next = 0;
        let mut leads = Vec::new();
        for (q, quantum) in out.chunks_exact_mut(QUANTUM * 2).enumerate() {
            while next < steps.len() && quantum_at(int(&steps[next], "ms")) <= q {
                run.apply(&steps[next]);
                next += 1;
            }
            run.render.render(quantum);
            let lead = run.control.counters().lane_lead_us;
            if leads.last() != Some(&lead) {
                leads.push(lead);
            }
        }
        assert_eq!(next, steps.len());

        let path = format!("{FIXTURES}/reference-{rate}.s16le");
        let reference = std::fs::read(path).expect("reference");
        assert_eq!(reference.len(), out.len() * 2, "{rate} Hz length");
        let mut worst = (0.0f64, 0);
        for (at, (got, want)) in out.iter().zip(reference.chunks_exact(2)).enumerate() {
            assert!(got.is_finite(), "{rate} Hz sample {at} is {got}");
            let want = i16::from_le_bytes([want[0], want[1]]);
            let difference = (f64::from(*got) - f64::from(want) / 32768.0).abs();
            if difference > worst.0 {
                worst = (difference, at);
            }
        }
        assert!(
            worst.0 <= TOLERANCE,
            "{rate} Hz: {} apart at frame {} channel {} ({} ms)",
            worst.0,
            worst.1 / 2,
            worst.1 % 2,
            worst.1 as u64 / 2 * 1000 / u64::from(rate),
        );

        let counters = run.control.counters();
        assert_eq!(
            counters.lane_blocks_late,
            int(&script["expect"], "lane_drops")
        );
        assert_eq!(counters.lane_blocks_over_limit, 0);
        assert_eq!(counters.voices_refused, 0);
        // The lead was raised twice, and came back down with a new epoch and after the reset.
        let raises = leads.windows(2).filter(|w| w[1] > w[0]).count() as u64;
        assert_eq!(raises, int(&script["expect"], "lane_leads"), "{leads:?}");
        assert_eq!((leads[0], *leads.last().expect("lead")), (60_000, 60_000));
    }
}

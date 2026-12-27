//! Sample voices through the two sides of the mixer, with the levels they must reach derived
//! here rather than taken from another player.

#[path = "common/drive.rs"]
mod drive;
#[path = "common/samples.rs"]
mod samples;

use drive::{cue, hold_take, render, QUANTUM};
use render_stream_audio::{
    mixer, Control, Render, Sha256Hex, SAMPLE_EVENTS_MAX, SAMPLE_VOICES_MAX,
};
use samples::{hash, load, register, wav, SampleDef, Voice};
use serde_json::json;

const RATE: u32 = 48_000;
/// What the mixer puts out while nothing plays.
const IDLE: f64 = 1e-5;

/// A sample whose frame `n` holds `n`, so that a level names the position it was read at.
fn ramp(frames: i16) -> Vec<i16> {
    (0..frames).collect()
}

fn level(value: f64) -> f64 {
    value / 32768.0
}

/// The left channel.
fn left(mix: &mut Render, frames: usize) -> Vec<f64> {
    render(mix, frames)
        .chunks_exact(2)
        .map(|frame| f64::from(frame[0]))
        .collect()
}

#[track_caller]
fn assert_levels(got: &[f64], from: usize, to: usize, want: impl Fn(usize) -> f64) {
    for (frame, got) in got.iter().enumerate().take(to).skip(from) {
        let want = want(frame);
        assert!(
            (got - want).abs() < 1e-7,
            "frame {frame}: {got}, not {want}"
        );
    }
}

/// Capture time of output frame `frame`; a whole number of microseconds at these frames.
fn at(frame: u64) -> u64 {
    frame * 1_000_000 / u64::from(RATE)
}

#[test]
fn at_pitch_one_a_sample_at_the_output_rate_is_copied() {
    let (mut control, mut mix) = mixer(RATE);
    load(&mut control, &SampleDef::new(1), RATE, 1, &ramp(300));
    Voice::new(1, 1).start(&mut control, 0);
    let got = left(&mut mix, 384);
    assert_levels(&got, 0, 300, |n| level(n as f64));
    // Ended: a one-shot is not heard past its last frame.
    assert_levels(&got, 300, 384, |_| 0.0);
}

#[test]
fn a_sample_is_converted_to_the_output_rate_when_it_loads() {
    let (mut control, mut mix) = mixer(RATE);
    let flat = vec![8192; 100];
    load(&mut control, &SampleDef::new(1), 24_000, 1, &flat);
    assert_eq!(control.sample_bytes(), 200 * 2);
    Voice::new(1, 1).start(&mut control, 0);
    // Twice the frames; the middle of a level stays that level.
    let got = left(&mut mix, 256);
    assert_levels(&got, 60, 140, |_| 0.25);
    assert_levels(&got, 200, 256, |_| 0.0);
}

/// Commands keep their distance from their voice's start, `A + (t - t_start)`, and take hold
/// at the first frame at or after that time.
#[test]
fn commands_take_effect_at_their_own_frames() {
    let (mut control, mut mix) = mixer(RATE);
    load(&mut control, &SampleDef::new(1), RATE, 1, &[16384; 2000]);
    let start = at(960);
    // Handled on the fourth quantum, so the voice starts at frame 384.
    render(&mut mix, 3 * QUANTUM);
    Voice::new(1, 1).start(&mut control, start);
    // Each a little past a frame: 48.48 frames after the start takes hold on frame 49.
    samples::voice_volumes(&mut control, start + 1_010, 1, &[(0, 0.5)]);
    samples::pause(&mut control, start + 2_010, 1, true);
    samples::pause(&mut control, start + 4_010, 1, false);
    samples::stop(&mut control, start + 5_010, 1);
    let got = left(&mut mix, 3 * QUANTUM);
    assert_levels(&got, 0, 49, |_| 0.5);
    assert_levels(&got, 49, 97, |_| 0.25);
    assert_levels(&got, 97, 128, |_| 0.0);
    // The second quantum starts paused, so the idle level is under what resumes inside it.
    assert_levels(&got, 128, 193, |_| IDLE_AS_F32);
    assert_levels(&got, 193, 241, |_| f64::from((0.25 + IDLE) as f32));
    assert_levels(&got, 241, 256, |_| IDLE_AS_F32);
    assert_levels(&got, 256, 384, |_| IDLE_AS_F32);
}

/// [`IDLE`] as the mixer's f32 output holds it.
const IDLE_AS_F32: f64 = IDLE as f32 as f64;

/// A voice resumed inside a quantum plays at its own pitch from that frame, from where it was
/// paused.
#[test]
fn a_voice_resumes_inside_a_quantum_at_its_pitch() {
    let (mut control, mut mix) = mixer(RATE);
    load(&mut control, &SampleDef::new(1), RATE, 1, &ramp(2000));
    Voice {
        pitch: 1.5,
        ..Voice::new(1, 1)
    }
    .start(&mut control, 0);
    samples::pause(&mut control, 2_000, 1, true);
    samples::pause(&mut control, 5_000, 1, false);
    let got = left(&mut mix, 4 * QUANTUM);
    // Frame 96 pauses at position 1.5 * 96 = 144; frame 240 is 112 into the second quantum,
    // which starts paused and so carries the idle level.
    let resumed = |n: usize| level(144.0 + 1.5 * (n - 240) as f64);
    assert_levels(&got, 0, 96, |n| level(1.5 * n as f64));
    assert_levels(&got, 96, 128, |_| 0.0);
    assert_levels(&got, 128, 240, |_| IDLE_AS_F32);
    assert_levels(&got, 240, 256, |n| f64::from((resumed(n) + IDLE) as f32));
    assert_levels(&got, 256, 512, resumed);
}

#[test]
fn a_late_loop_starts_further_on_and_a_late_one_shot_from_its_beginning() {
    let (mut control, mut mix) = mixer(RATE);
    let looped = SampleDef::new(1).looping("forward", 0, 0);
    load(&mut control, &looped, RATE, 1, &ramp(2000));
    load(&mut control, &SampleDef::new(2), RATE, 1, &ramp(2000));
    // Both starts were sent at capture time 0 and are handled 8 ms later, on frame 384.
    render(&mut mix, 3 * QUANTUM);
    let offset = |voice, sample| Voice {
        offset_s: 0.01,
        ..Voice::new(voice, sample)
    };
    offset(1, 1).start_at(&mut control, 0, 8.0);
    // The loop: 480 frames of offset and 384 of lateness.
    assert_levels(&left(&mut mix, QUANTUM), 0, 128, |n| {
        level((864 + n) as f64)
    });
    samples::stop(&mut control, 0, 1);
    render(&mut mix, QUANTUM);
    offset(2, 2).start_at(&mut control, 0, 8.0 + 256.0 / 48.0);
    assert_levels(&left(&mut mix, QUANTUM), 0, 128, |n| level(n as f64));
}

#[test]
fn sample_voices_have_a_limit_of_their_own() {
    let (mut control, mut mix) = mixer(RATE);
    load(&mut control, &SampleDef::new(1), RATE, 1, &[64; 1000]);
    assert!(hold_take(&mut control, 1, "take", 1000, 3200));
    for voice in 1..=SAMPLE_VOICES_MAX as u32 + 1 {
        Voice::new(voice, 1).start(&mut control, 0);
    }
    assert!(control.play_held(&cue("take", "sfx", 1.0, 1.0)));
    let got = left(&mut mix, QUANTUM);
    // The 64 sample voices and the take; the 65th sample voice is left out.
    let want = level(64.0 * 64.0 + 3200.0);
    assert!((got[0] - want).abs() < 1e-7, "{}", got[0]);
    assert_eq!(control.counters().sample_voices_refused, 1);
    assert_eq!(control.counters().voices_refused, 0);
}

/// A flood of scheduled commands stops the voice it is for, and nothing else.
#[test]
fn a_full_command_pool_stops_the_voice_and_counts_it_once() {
    let (mut control, mut mix) = mixer(RATE);
    load(&mut control, &SampleDef::new(1), RATE, 1, &[320; 30_000]);
    assert!(hold_take(&mut control, 1, "take", 4096, 3200));
    for voice in [1, 2] {
        Voice::new(voice, 1).start(&mut control, 0);
    }
    for n in 0..SAMPLE_EVENTS_MAX as u64 {
        samples::pitch(&mut control, 60_000_000 + n, 1, 1.0);
    }
    render(&mut mix, QUANTUM);
    control.pump();
    assert_eq!(control.counters().sample_events_in_use, SAMPLE_EVENTS_MAX);
    assert_eq!(control.counters().sample_voices_stopped, 0);

    // The second voice finds no place: it stops, however far off the command was.
    for n in 0..5 {
        samples::pitch(&mut control, 60_000_000 + n, 2, 2.0);
    }
    assert!(control.play_held(&cue("take", "sfx", 1.0, 1.0)));
    let got = left(&mut mix, QUANTUM);
    assert!((got[0] - level(320.0 + 3200.0)).abs() < 1e-7, "{}", got[0]);
    let counters = control.counters();
    assert_eq!(counters.sample_voices_stopped, 1);
    assert_eq!(counters.commands_pending, 0);

    // The first voice's own flood ends it and gives the pool back.
    samples::stop(&mut control, 0, 1);
    render(&mut mix, QUANTUM);
    control.pump();
    assert_eq!(control.counters().sample_voices_stopped, 2);
    assert_eq!(control.counters().sample_events_in_use, 0);
    assert!(!control.needs_snapshot());
}

/// Plays `sample` once and lets it end.
fn play_out(control: &mut Control, mix: &mut Render, voice: u32, sample: u32) {
    Voice::new(voice, sample).start(control, 0);
    while let Some(fetch) = control.take_fetch() {
        assert_eq!(fetch.hash, hash(sample));
        samples::deliver(control, fetch.hash, &wav(RATE, 1, &[100; 256]));
    }
    render(mix, 4 * QUANTUM);
    control.pump();
}

#[test]
fn a_sample_not_to_be_stored_is_freed_after_its_last_voice() {
    let (mut control, mut mix) = mixer(RATE);
    let mut unstored = SampleDef::new(1);
    unstored.store = false;
    let asset = wav(RATE, 1, &[100; 256]);
    register(&mut control, &unstored, &asset);
    // Nothing fetches it before a voice asks.
    assert_eq!(control.take_fetch(), None);
    play_out(&mut control, &mut mix, 1, 1);
    assert_eq!(control.sample_bytes(), 0);
    // So the next voice asks again.
    play_out(&mut control, &mut mix, 2, 1);
    assert_eq!(control.sample_bytes(), 0);

    // One to be stored is not fetched ahead of a voice either.
    register(&mut control, &SampleDef::new(2), &asset);
    assert_eq!(control.take_fetch(), None);
    Voice::new(3, 2).start(&mut control, 0);
    let wanted = control.take_fetch().map(|fetch| (fetch.hash, fetch.store));
    assert_eq!(wanted, Some((hash(2), true)));
}

#[test]
fn a_route_follows_its_bus_when_indices_shift() {
    let (mut control, mut mix) = mixer(RATE);
    load(&mut control, &SampleDef::new(1), RATE, 1, &[3200; 4000]);
    samples::bus(&mut control, "count", 0, Some(json!(3)));
    samples::bus(&mut control, "volume_db", 1, Some(json!(-20)));
    Voice {
        bus: 1,
        ..Voice::new(1, 1)
    }
    .start(&mut control, 0);
    let quiet = level(320.0);
    let heard = |mix: &mut Render| left(mix, QUANTUM)[0];
    assert!((heard(&mut mix) - quiet).abs() < 1e-7);
    // Bus 1 moves to index 2, and another is put before it.
    samples::bus(&mut control, "move", 1, Some(json!(-1)));
    samples::bus(&mut control, "add", 1, None);
    assert!((heard(&mut mix) - quiet).abs() < 1e-7);
    // Index 3 is now the voice's bus.
    samples::bus(&mut control, "mute", 3, Some(json!(true)));
    assert_eq!(heard(&mut mix), 0.0);
    // Without its bus the voice plays through Master.
    samples::bus(&mut control, "remove", 3, None);
    assert!((heard(&mut mix) - level(3200.0)).abs() < 1e-7);
}

/// Neither stops anything else: the sample's voices are silent, and counted.
#[test]
fn a_bad_asset_or_loop_is_silent() {
    let (mut control, mut mix) = mixer(RATE);
    register(&mut control, &SampleDef::new(1), b"RIFF");
    Voice::new(1, 1).start(&mut control, 0);
    assert!(control.sample_data(hash(1), b"RIFF").is_err());
    assert!(!control.converting());
    Voice::new(2, 1).start(&mut control, 0);
    assert_eq!(control.counters().samples_unplayable, 1);
    assert_eq!(control.counters().sample_voices_silent, 2);

    let empty_loop = SampleDef::new(2).looping("forward", 90, 10);
    let asset = wav(RATE, 1, &ramp(100));
    register(&mut control, &empty_loop, &asset);
    Voice::new(3, 2).start(&mut control, 0);
    samples::deliver(&mut control, hash(2), &asset);
    assert_eq!(control.counters().sample_voices_silent, 3);
    // What the host still says about a silent voice is ignored.
    samples::pause(&mut control, 0, 3, true);
    samples::stop(&mut control, 0, 3);
    let heard = left(&mut mix, QUANTUM);
    assert!(heard.iter().all(|level| level.abs() <= IDLE), "{heard:?}");
    assert!(!control.needs_snapshot());
}

#[test]
fn a_drop_keeps_a_voice_whose_wav_is_on_its_way() {
    let (mut control, mut mix) = mixer(RATE);
    let asset = wav(RATE, 1, &[3200; 1000]);
    register(&mut control, &SampleDef::new(1), &asset);
    Voice::new(1, 1).start(&mut control, 0);
    samples::stop(&mut control, at(200), 1);
    samples::send(&mut control, "sample-drop", at(200), json!({"id": 1}));
    samples::deliver(&mut control, hash(1), &asset);
    let got = left(&mut mix, 3 * QUANTUM);
    assert_levels(&got, 0, 200, |_| level(3200.0));
    assert!(got[200..].iter().all(|level| level.abs() <= IDLE));
    assert_eq!(control.counters().sample_voices_silent, 0);
}

/// Voice 1 of a ramp that has yet to be fetched, started at time 0 with its route at zero.
fn silent_voice(mode: &'static str) -> (Control, Render) {
    let (mut control, mix) = mixer(RATE);
    let asset = wav(RATE, 1, &ramp(2000));
    register(&mut control, &SampleDef::new(1).looping(mode, 0, 0), &asset);
    Voice {
        volume: 0.0,
        ..Voice::new(1, 1)
    }
    .start(&mut control, 0);
    assert_eq!(control.take_fetch(), None);
    (control, mix)
}

/// [`samples::deliver`] of the ramp, at `now_ms`.
fn arrive(control: &mut Control, now_ms: f64) {
    let fetch = control.take_fetch().expect("a fetch");
    control
        .sample_data(fetch.hash, &wav(RATE, 1, &ramp(2000)))
        .expect("sample data");
    while control.convert_sample(now_ms) {}
}

#[test]
fn a_silent_loop_that_is_raised_joins_at_its_position() {
    let (mut control, mut mix) = silent_voice("forward");
    render(&mut mix, 3 * QUANTUM);
    samples::voice_volumes(&mut control, at(384), 1, &[(0, 1.0)]);
    arrive(&mut control, 8.0);
    assert_levels(&left(&mut mix, QUANTUM), 0, 128, |n| {
        level((384 + n) as f64)
    });
}

#[test]
fn a_silent_voice_raised_into_two_buses_takes_both_routes_from_its_start() {
    let (mut control, mut mix) = silent_voice("forward");
    samples::bus(&mut control, "count", 0, Some(json!(2)));
    samples::voice_volumes(&mut control, 0, 1, &[(0, 0.5), (1, 0.25)]);
    arrive(&mut control, 0.0);
    assert_levels(&left(&mut mix, QUANTUM), 0, 128, |n| level(n as f64 * 0.75));
}

#[test]
fn a_silent_one_shot_is_left_out_once_it_began_over_250_ms_before() {
    let (mut control, mut mix) = silent_voice("disabled");
    samples::voice_volumes(&mut control, 250_000, 1, &[(0, 1.0)]);
    // From its beginning, however late.
    arrive(&mut control, 250.0);
    assert_levels(&left(&mut mix, QUANTUM), 0, 128, |n| level(n as f64));

    let (mut control, _mix) = silent_voice("disabled");
    samples::voice_volumes(&mut control, 251_000, 1, &[(0, 1.0)]);
    assert_eq!(control.take_fetch(), None);
    assert_eq!(control.counters().sample_voices_silent, 0);
}

/// Its commands stay timed from its start, not from the message that made it audible.
#[test]
fn a_one_shot_raised_later_is_stopped_as_long_after_its_start() {
    let (mut control, mut mix) = silent_voice("disabled");
    samples::voice_volumes(&mut control, at(4800), 1, &[(0, 1.0)]);
    samples::stop(&mut control, at(4896), 1);
    arrive(&mut control, 100.0);
    assert_levels(&left(&mut mix, 3 * QUANTUM), 0, 384, |n| level(n as f64));
}

#[test]
fn a_silent_voice_that_stops_asks_for_nothing() {
    let (mut control, _mix) = silent_voice("forward");
    samples::stop(&mut control, at(200), 1);
    samples::voice_volumes(&mut control, at(300), 1, &[(0, 1.0)]);
    assert_eq!(control.take_fetch(), None);
}

#[test]
fn a_volume_of_zero_holds_a_voice_back_until_it_is_raised() {
    let (mut control, _mix) = mixer(RATE);
    let volume = control.volume();
    volume.set(0.0);
    let asset = wav(RATE, 1, &ramp(2000));
    register(
        &mut control,
        &SampleDef::new(1).looping("forward", 0, 0),
        &asset,
    );
    Voice::new(1, 1).start(&mut control, 0);
    control.wake_voices(50.0);
    assert_eq!(control.take_fetch(), None);
    // From the first time it was found, 0, not from the latest.
    assert_eq!(control.voices_due_ms(), Some(100.0));
    volume.set(0.5);
    control.wake_voices(100.0);
    assert_eq!(control.take_fetch().map(|fetch| fetch.hash), Some(hash(1)));
    assert_eq!(control.voices_due_ms(), None);
}

/// 0.3 s of mono at [`MP3_RATE`], and what Godot plays of it.
const MP3: &[u8] = include_bytes!("data/sweep.mp3");
const MP3_GODOT: &[u8] = include_bytes!("data/sweep.mp3.godot");
const MP3_RATE: u32 = 44_100;

/// The hash of the WAV variant of the MP3 sample.
fn wav_hash() -> Sha256Hex {
    hash(2)
}

/// The WAV variant of the MP3 sample.
fn wav_variant() -> Vec<u8> {
    wav(MP3_RATE, 1, &ramp(300))
}

/// Sample 1, [`MP3`] announced as `bytes` long, with a WAV variant announced as `wav` long or
/// without one, and a voice of it that has asked for the original.
fn mp3_voice(bytes: usize, wav: Option<usize>) -> (Control, Render) {
    let (mut control, mix) = mixer(MP3_RATE);
    let mut variants = vec![json!({"codec": "mp3", "hash": hash(1).to_string(), "bytes": bytes})];
    if let Some(bytes) = wav {
        variants.push(json!({"codec": "wav", "hash": wav_hash().to_string(), "bytes": bytes}));
    }
    samples::send_at(
        &mut control,
        "sample",
        0,
        samples::REGISTERED_MS,
        json!({"id": 1, "variants": variants, "channels": 1, "rate": MP3_RATE, "length_ms": 300,
            "loop": {"mode": "disabled", "begin": 0, "end": 0}, "store": true}),
    );
    Voice::new(1, 1).start(&mut control, 0);
    assert_eq!(control.take_fetch().map(|fetch| fetch.hash), Some(hash(1)));
    (control, mix)
}

/// The next voice of a sample that was given up is silent too, and asks for nothing.
#[track_caller]
fn assert_given_up(control: &mut Control) {
    assert!(!control.converting());
    assert_eq!(control.take_fetch(), None);
    assert_eq!(control.counters().samples_unplayable, 1);
    assert_eq!(control.counters().sample_voices_silent, 1);
    Voice::new(2, 1).start(control, 0);
    assert_eq!(control.take_fetch(), None);
    assert_eq!(control.counters().sample_voices_silent, 2);
}

#[test]
fn an_mp3_plays_as_godot_plays_it() {
    let (mut control, mut mix) = mp3_voice(MP3.len(), Some(wav_variant().len()));
    samples::deliver(&mut control, hash(1), MP3);
    let godot: Vec<i16> = MP3_GODOT
        .chunks_exact(2)
        .map(|x| i16::from_le_bytes([x[0], x[1]]))
        .collect();
    let got = left(&mut mix, 13_230);
    for (frame, (got, want)) in got.iter().zip(&godot).enumerate() {
        let want = level(f64::from(*want));
        assert!(
            (got - want).abs() <= level(2.0) + 1e-7,
            "frame {frame}: {got}, Godot {want}"
        );
    }
    assert_eq!(control.take_fetch(), None);
}

#[test]
fn an_original_that_does_not_decode_falls_back_to_the_wav() {
    let (mut control, mut mix) = mp3_voice(400, Some(wav_variant().len()));
    samples::deliver(&mut control, hash(1), &[0; 400]);
    assert_eq!(
        control.take_fetch().map(|fetch| fetch.hash),
        Some(wav_hash())
    );
    samples::deliver(&mut control, wav_hash(), &wav_variant());
    assert_levels(&left(&mut mix, QUANTUM), 0, 128, |n| level(n as f64));
    assert_eq!(control.counters().samples_unplayable, 0);
    assert_eq!(control.counters().sample_voices_silent, 0);
    // The WAV is the sample's from now on.
    Voice::new(2, 1).start(&mut control, 0);
    assert_eq!(control.take_fetch(), None);
}

#[test]
fn an_original_without_a_wav_that_does_not_decode_is_silent() {
    let (mut control, _mix) = mp3_voice(400, None);
    samples::deliver(&mut control, hash(1), &[0; 400]);
    assert_given_up(&mut control);
}

#[test]
fn a_wav_fallback_that_fails_is_silent() {
    let (mut control, _mix) = mp3_voice(400, Some(4));
    samples::deliver(&mut control, hash(1), &[0; 400]);
    assert_eq!(
        control.take_fetch().map(|fetch| fetch.hash),
        Some(wav_hash())
    );
    assert!(control.sample_data(wav_hash(), b"RIFF").is_err());
    assert_given_up(&mut control);
}

#[test]
fn a_body_longer_than_announced_is_not_played() {
    let (mut control, _mix) = mp3_voice(MP3.len() - 1, None);
    samples::deliver(&mut control, hash(1), MP3);
    assert_given_up(&mut control);
}

#[test]
fn a_body_shorter_than_announced_is_not_played() {
    let (mut control, _mix) = mp3_voice(MP3.len() + 1, None);
    samples::deliver(&mut control, hash(1), MP3);
    assert_given_up(&mut control);
}

/// The registration bounds what a WAV is, as it bounds a coded file.
#[test]
fn a_wav_that_is_not_as_announced_is_refused() {
    let asset = wav(RATE, 1, &[100; 48_100]);
    // (channels, rate, length_ms, bytes over the asset's)
    let cases = [
        ("channels", 2, RATE, 1003, 0),
        ("rate", 1, 44_100, 1003, 0),
        // The announced length and a second more come to fewer frames than it has.
        ("length", 1, RATE, 1, 0),
        ("shorter", 1, RATE, 1003, 1),
        ("longer", 1, RATE, 1003, -1),
    ];
    for (what, channels, rate, length_ms, over) in cases {
        let (mut control, _mix) = mixer(RATE);
        let bytes = asset.len() as i64 + over;
        samples::send_at(
            &mut control,
            "sample",
            0,
            samples::REGISTERED_MS,
            json!({"id": 1,
                "variants": [{"codec": "wav", "hash": hash(1).to_string(), "bytes": bytes}],
                "channels": channels, "rate": rate, "length_ms": length_ms,
                "loop": {"mode": "disabled", "begin": 0, "end": 0}, "store": true}),
        );
        Voice::new(1, 1).start(&mut control, 0);
        assert!(control.sample_data(hash(1), &asset).is_err(), "{what}");
        assert_eq!(control.sample_bytes(), 0, "{what}");
        assert_eq!(control.counters().samples_unplayable, 1, "{what}");
        assert_eq!(control.counters().sample_voices_silent, 1, "{what}");
    }
}

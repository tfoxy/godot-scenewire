//! `Render::render` neither allocates nor frees, also with each limit reached. A test binary
//! of its own, because it replaces the allocator.

#[path = "common/drive.rs"]
mod drive;
#[path = "common/samples.rs"]
mod samples;

use std::alloc::{GlobalAlloc, Layout, System};
use std::cell::Cell;

use drive::{cue, hold_take, lane, lane_block, take_block, LaneBlock, TakeBlock, QUANTUM};
use render_stream_audio::{
    key_id, mixer, Control, CueKind, Gains, Render, LANE_BLOCKS_MAX, LANE_REPORTS_MAX,
    RETURN_SLOTS_MAX, SAMPLE_EVENTS_MAX, SAMPLE_VOICES_MAX, VOICES_MAX,
};
use samples::{SampleDef, Voice};
use serde_json::json;

thread_local! {
    static ARMED: Cell<bool> = const { Cell::new(false) };
    static CALLS: Cell<u64> = const { Cell::new(0) };
}

struct Counting;

fn note() {
    if ARMED.try_with(Cell::get).unwrap_or(false) {
        CALLS.with(|calls| calls.set(calls.get() + 1));
    }
}

// SAFETY: every call is passed to the system allocator unchanged.
unsafe impl GlobalAlloc for Counting {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        note();
        System.alloc(layout)
    }

    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        note();
        System.alloc_zeroed(layout)
    }

    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, size: usize) -> *mut u8 {
        note();
        System.realloc(ptr, layout, size)
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        note();
        System.dealloc(ptr, layout)
    }
}

#[global_allocator]
static ALLOCATOR: Counting = Counting;

/// The allocator calls `work` made on this thread.
fn calls_of(work: impl FnOnce()) -> u64 {
    CALLS.with(|calls| calls.set(0));
    ARMED.with(|armed| armed.set(true));
    work();
    ARMED.with(|armed| armed.set(false));
    CALLS.with(Cell::get)
}

/// Renders `quanta` quanta, one call each, and fails on any allocator call.
fn render_clean(render: &mut Render, quanta: usize) {
    let mut out = [0.0f32; QUANTUM * 2];
    let calls = calls_of(|| {
        for _ in 0..quanta {
            render.render(&mut out);
        }
    });
    assert_eq!(calls, 0, "render called the allocator");
}

#[test]
fn the_allocator_check_sees_allocations_and_frees() {
    let calls = calls_of(|| drop(std::hint::black_box(vec![0u8; 32])));
    assert_eq!(calls, 2);
}

/// The queue and every voice full.
#[test]
fn more_plays_than_the_queue_and_the_voices_hold() {
    let (mut control, mut render) = mixer(48_000);
    assert!(hold_take(&mut control, 1, "take", 300, 1000));
    let played = 3000;
    for _ in 0..played {
        assert!(control.play_held(&cue("take", "sfx", 1.0, 1.0)));
    }
    let counters = control.counters();
    assert_eq!(counters.slots_in_use, RETURN_SLOTS_MAX);
    assert_eq!(counters.commands_pending, played - RETURN_SLOTS_MAX);
    render_clean(&mut render, 1);
    assert_eq!(
        control.counters().voices_refused,
        (RETURN_SLOTS_MAX - VOICES_MAX) as u64
    );
    while control.counters().commands_pending > 0 {
        control.pump();
        render_clean(&mut render, 1);
    }
    render_clean(&mut render, 8);
    control.pump();
    assert_eq!(control.counters().slots_in_use, 0);
}

/// Every return slot held by the render side, and all of them returned by one call.
#[test]
fn every_return_slot_in_use() {
    let (mut control, mut render) = mixer(48_000);
    let blocks = RETURN_SLOTS_MAX as u32 + 200;
    let key = key_id("long").expect("key");
    control
        .take_start(1, key, blocks * 256, &[cue("long", "sfx", 0.5, 1.0)])
        .expect("take start");
    for index in 0..blocks {
        let block = TakeBlock {
            stream: 1,
            index,
            frames: 256,
            last: index + 1 == blocks,
            silent: false,
        };
        take_block(&mut control, &block, |_| [100, -100]);
    }
    render_clean(&mut render, 1);
    control.pump();
    render_clean(&mut render, 1);
    control.pump();
    assert_eq!(control.counters().slots_in_use, RETURN_SLOTS_MAX);
    assert!(control.counters().commands_pending > 0);
    // Blocks finish, their slots come back and the backlog moves up.
    let before = control.counters().commands_pending;
    for _ in 0..40 {
        render_clean(&mut render, 1);
        control.pump();
    }
    assert!(control.counters().commands_pending < before);

    render_clean(&mut render, 1);
    control.pump();
    assert_eq!(control.counters().slots_in_use, RETURN_SLOTS_MAX);
    control.reset();
    render_clean(&mut render, 1);
    control.pump();
    assert_eq!(control.counters().slots_in_use, 0);
}

/// Lanes full, gains and gates changing, and a new epoch that finds commands still queued.
#[test]
fn full_lanes_and_a_new_epoch() {
    let (mut control, mut render) = mixer(44_100);
    let far = |index: u32| 200_000 + u64::from(index) * 10_667;
    let extra = 6;
    for id in 1..=15u8 {
        for index in 0..(LANE_BLOCKS_MAX + extra) as u32 {
            let block = LaneBlock {
                lane: id,
                stream: 1,
                index,
                gap: false,
                due_us: far(index),
            };
            lane_block(&mut control, &block, &lane(id, "music"), 0.0, |_| {
                [500, 500]
            });
        }
    }
    render_clean(&mut render, 1);
    assert_eq!(
        control.counters().lane_blocks_over_limit,
        (15 * extra) as u64
    );
    let mut gains = Gains::new();
    gains.insert("music".into(), 0.5);
    control.groups(&gains, true);
    let mut stop = cue("loop", "music", 1.0, 1.0);
    stop.kind = CueKind::LoopStop;
    control.gate(&stop);
    control.lane_stop(15);
    render_clean(&mut render, 200);

    // A newer lane epoch replaces what lane 1 holds.
    let newer = LaneBlock {
        lane: 1,
        stream: 2,
        index: 0,
        gap: false,
        due_us: 900_000,
    };
    lane_block(&mut control, &newer, &lane(1, "music"), 0.0, |_| [500, 500]);
    render_clean(&mut render, 1);

    // Left in the queue when the epoch changes: every kind of command.
    assert!(hold_take(&mut control, 2, "take", 100, 1));
    control.play_held(&cue("take", "sfx", 1.0, 1.0));
    control
        .take_start(
            3,
            key_id("cold").expect("key"),
            512,
            &[cue("cold", "sfx", 1.0, 1.0)],
        )
        .expect("take start");
    let block = TakeBlock {
        stream: 3,
        index: 0,
        frames: 256,
        last: false,
        silent: true,
    };
    take_block(&mut control, &block, |_| [0, 0]);
    control.take_abort(3);
    control.lane_stop(2);
    control.groups(&gains, false);
    lane_block(&mut control, &newer, &lane(1, "music"), 0.0, |_| [1, 1]);
    // The new epoch reaches the render side before it has read any of them.
    control.reset();
    render_clean(&mut render, 4);
    control.pump();
    assert_eq!(control.counters().slots_in_use, 0);
}

/// Lane reports with nobody reading them, and the app's gain on its way somewhere.
#[test]
fn a_full_report_queue_and_a_moving_gain() {
    let (mut control, mut render) = mixer(48_000);
    let volume = control.volume();
    render_clean(&mut render, 400);
    control.clock().reset(1_000_000, 0.0);
    for index in 0..LANE_REPORTS_MAX as u32 + 100 {
        // Too late to play, so each is reported at once.
        let block = LaneBlock {
            lane: 1,
            stream: 1,
            index,
            gap: false,
            due_us: 0,
        };
        lane_block(&mut control, &block, &lane(1, "music"), 0.0, |_| [500, 500]);
        if index % 256 == 0 {
            volume.set(f64::from(index / 256 % 2));
            render_clean(&mut render, 3);
            control.pump();
        }
    }
    render_clean(&mut render, 100);
    assert_eq!(control.counters().lane_reports_lost, 100);
}

/// A call of any length, the odd last sample included.
#[test]
fn a_long_call_and_an_odd_length() {
    let (mut control, mut render) = mixer(48_000);
    assert!(hold_take(&mut control, 1, "take", 1000, 1000));
    control.play_held(&cue("take", "sfx", 1.0, 1.0));
    let mut out = vec![1.0f32; 2001];
    assert_eq!(calls_of(|| render.render(&mut out)), 0);
    assert_eq!(out[2000], 0.0);
}

/// Stereo samples of each loop mode, and one that ends.
fn load_samples(control: &mut Control) {
    let pcm: Vec<i16> = (0..2000).map(|n| (n % 100) * 50).collect();
    for def in [
        SampleDef::new(1).looping("forward", 10, 700),
        SampleDef::new(2).looping("backward", 10, 700),
        SampleDef::new(3).looping("pingpong", 10, 700),
        SampleDef::new(4),
    ] {
        samples::load(control, &def, 48_000, 2, &pcm);
    }
}

fn start_voice(control: &mut Control, voice: u32, sample: u32) {
    Voice {
        pitch: 1.3,
        ..Voice::new(voice, sample)
    }
    .start(control, 0);
}

/// Every sample voice playing, one more refused, and every kind of command reaching them.
#[test]
fn every_sample_voice_and_every_command() {
    let (mut control, mut render) = mixer(48_000);
    load_samples(&mut control);
    samples::bus(&mut control, "add", -1, None);
    let voices = SAMPLE_VOICES_MAX as u32 + 6;
    for voice in 1..=voices {
        start_voice(&mut control, voice, 1 + voice % 3);
    }
    render_clean(&mut render, 1);
    assert_eq!(control.counters().sample_voices_refused, 6);

    for voice in 1..=voices {
        // Some inside a quantum and some a few quanta on.
        let t_us = u64::from(voice) * 150;
        samples::voice_volumes(&mut control, t_us, voice, &[(0, 0.01), (1, 0.01)]);
        samples::pitch(&mut control, t_us + 100, voice, 0.7);
        samples::pause(&mut control, t_us + 200, voice, true);
        samples::pause(&mut control, t_us + 5_000, voice, false);
        samples::voice_volumes(&mut control, t_us + 6_000, voice, &[(0, 0.02)]);
    }
    render_clean(&mut render, 2);
    samples::bus(&mut control, "add", -1, None);
    samples::bus(&mut control, "solo", 0, Some(json!(true)));
    render_clean(&mut render, 2);
    samples::bus(&mut control, "volume_db", 0, Some(json!(-6)));
    samples::bus(&mut control, "remove", 1, None);
    render_clean(&mut render, 100);
    control.pump();

    // One-shots that end on their own, and stops.
    for voice in 1..=voices {
        samples::stop(&mut control, 1_000 + u64::from(voice) * 100, voice);
    }
    render_clean(&mut render, 20);
    control.pump();
    assert_eq!(control.counters().sample_events_in_use, 0);
    for voice in voices + 1..=voices + 8 {
        start_voice(&mut control, voice, 4);
    }
    render_clean(&mut render, 40);
    control.pump();
    // Only the bus table is still held.
    assert_eq!(control.counters().slots_in_use, 1);
}

/// The command pool full, so a voice is stopped, and everything in it returned at once.
#[test]
fn the_sample_command_pool_full_and_a_new_epoch() {
    let (mut control, mut render) = mixer(48_000);
    load_samples(&mut control);
    for voice in 1..=3 {
        start_voice(&mut control, voice, 1);
    }
    for n in 0..SAMPLE_EVENTS_MAX as u64 / 2 {
        samples::pitch(&mut control, 60_000_000 + n, 1, 1.0);
        samples::voice_volumes(&mut control, 60_000_000 + n, 2, &[(0, 0.5)]);
    }
    render_clean(&mut render, 1);
    control.pump();
    assert_eq!(control.counters().sample_events_in_use, SAMPLE_EVENTS_MAX);
    // No place left: the voice the command is for stops, and its own commands come back.
    samples::voice_volumes(&mut control, 0, 2, &[(0, 0.5)]);
    render_clean(&mut render, 1);
    control.pump();
    assert_eq!(control.counters().sample_voices_stopped, 1);
    assert_eq!(
        control.counters().sample_events_in_use,
        SAMPLE_EVENTS_MAX / 2
    );

    // Left in the queue when the epoch changes: every kind of sample command.
    start_voice(&mut control, 10, 2);
    samples::pitch(&mut control, 1_000, 10, 2.0);
    samples::voice_volumes(&mut control, 2_000, 10, &[(0, 0.5)]);
    samples::pause(&mut control, 3_000, 3, true);
    samples::stop(&mut control, 4_000, 3);
    samples::bus(&mut control, "add", -1, None);
    control.reset();
    render_clean(&mut render, 4);
    control.pump();
    assert_eq!(control.counters().sample_events_in_use, 0);
    assert_eq!(control.counters().slots_in_use, 0);
}

/// Voices on samples that are still arriving: they start, reach the end of what is here, go on
/// into chunks made since, learn the file's end, and are dropped, by stopping and by a new
/// epoch.
#[test]
fn voices_on_samples_that_arrive() {
    let (mut control, mut render) = mixer(48_000);
    let pcm: Vec<i16> = (0..40_000u32).map(|n| (n % 100 * 50) as i16).collect();
    let bytes = samples::wav(48_000, 1, &pcm);
    let file = samples::File {
        codec: "wav",
        bytes: &bytes,
        channels: 1,
        rate: 48_000,
        length_ms: 40_000.0 / 48.0,
    };
    let loops = [
        ("disabled", 0.0, 0.0),
        ("forward", 0.0, 0.0),
        ("pingpong", 100.0, 3000.0),
    ];
    for (id, looping) in (1..).zip(loops) {
        samples::register_file(&mut control, id, &file, looping, id != 1);
        start_voice(&mut control, id, id);
    }
    let mut sent = [0; 3];
    // Each piece reaches past a chunk of the buffer, and the voices past the piece.
    for to in [10_000, 30_000, 60_000, bytes.len()] {
        for (id, sent) in (1..).zip(&mut sent) {
            samples::pieces(&mut control, samples::hash(id), &bytes, sent, to, 0.0);
        }
        render_clean(&mut render, 200);
        control.pump();
    }
    assert!(control.counters().sample_underruns >= 3);
    samples::stop(&mut control, 0, 2);
    render_clean(&mut render, 4);
    control.reset();
    render_clean(&mut render, 4);
    control.pump();
    assert_eq!(control.counters().slots_in_use, 0);

    // A new epoch while a voice waits for a piece.
    samples::register_file(&mut control, 4, &file, ("disabled", 0.0, 0.0), true);
    start_voice(&mut control, 4, 4);
    let mut sent = 0;
    samples::pieces(
        &mut control,
        samples::hash(4),
        &bytes,
        &mut sent,
        20_000,
        0.0,
    );
    render_clean(&mut render, 200);
    control.reset();
    render_clean(&mut render, 4);
    control.pump();
    assert_eq!(control.counters().slots_in_use, 0);
}

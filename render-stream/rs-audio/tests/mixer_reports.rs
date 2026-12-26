//! The app's one output gain, and what the mixer reports of each lane block.

#[path = "common/drive.rs"]
mod drive;

use drive::{cue, hold_take, lane, lane_block, render, LaneBlock, QUANTUM};
use render_stream_audio::{mixer, Control, LaneOutcome, Render, LANE_BLOCKS_MAX, LANE_REPORTS_MAX};

const RATE: f64 = 48_000.0;
const IDLE: f32 = 1e-5;

/// A mixer playing one long take of a constant value.
fn playing(volume: Option<f64>) -> (Control, Render) {
    let (mut control, render) = mixer(48_000);
    if let Some(volume) = volume {
        control.volume().set(volume);
    }
    assert!(hold_take(&mut control, 1, "event:/long", 48_000, 16_000));
    assert!(control.play_held(&cue("event:/long", "SFX", 1.0, 1.0)));
    (control, render)
}

#[test]
fn a_gain_set_before_the_first_block_holds_from_its_start() {
    let (_control, mut whole) = playing(None);
    let (_control, mut half) = playing(Some(0.5));
    let whole = render(&mut whole, 2048);
    let half = render(&mut half, 2048);
    assert!(whole.iter().any(|sample| *sample > 0.4));
    for (whole, half) in whole.iter().zip(&half) {
        assert_eq!(*half, whole * 0.5);
    }
}

/// The gain moves as a group's does: a 15 ms time constant, one step a frame.
#[test]
fn the_gain_moves_to_the_one_set_and_muting_stops_nothing() {
    let (_control, mut reference) = playing(None);
    let (control, mut muted) = playing(None);
    let volume = control.volume();
    let mut expected = render(&mut reference, 4096);
    let mut out = render(&mut muted, QUANTUM);
    assert_eq!(out, expected[..QUANTUM * 2]);
    // Any thread may set it.
    std::thread::spawn(move || volume.set(0.0))
        .join()
        .expect("set");
    out = render(&mut muted, 4096 - QUANTUM);
    let alpha = 1.0 - (-1.0 / (0.015 * RATE)).exp();
    let mut gain = 1.0f64;
    for (frame, expected) in out.chunks(2).zip(expected[QUANTUM * 2..].chunks(2)) {
        gain -= gain * alpha;
        assert_eq!(frame[0], expected[0] * gain as f32);
    }
    assert!(gain < 0.01);

    // Back up, and the take is where it would have been.
    control.volume().set(1.0);
    render(&mut muted, 24_000);
    render(&mut reference, 24_000);
    out = render(&mut muted, QUANTUM);
    expected = render(&mut reference, QUANTUM);
    assert_eq!(out, expected);
    assert!(out[0] > 0.4);
}

#[test]
fn the_gain_is_clamped_and_leaves_the_idle_level() {
    let (control, mut idle) = mixer(48_000);
    let volume = control.volume();
    for (set, got) in [(2.0, 1.0), (-1.0, 0.0), (f64::NAN, 0.0), (0.25, 0.25)] {
        volume.set(set);
        assert_eq!(volume.get(), got, "{set}");
    }
    volume.set(0.0);
    assert!(render(&mut idle, 4096).iter().all(|sample| *sample == IDLE));
}

fn send(control: &mut Control, epoch: u32, index: u32, due_us: u64) {
    let block = LaneBlock {
        lane: 1,
        stream: epoch,
        index,
        gap: false,
        due_us,
    };
    lane_block(control, &block, &lane(1, "Music"), 0.0, |_| [8000, 8000]);
}

/// What was reported since the last look, by epoch and block.
fn reports(control: &mut Control) -> Vec<(u32, u32, LaneOutcome)> {
    let mut out = Vec::new();
    control.lane_reports(&mut out);
    assert!(out.iter().all(|report| report.lane == 1));
    let mut out: Vec<_> = out
        .iter()
        .map(|report| (report.epoch, report.block, report.outcome))
        .collect();
    out.sort_by_key(|(epoch, block, _)| (*epoch, *block));
    out
}

#[test]
fn a_block_that_plays_is_reported_when_it_has() {
    let (mut control, mut output) = mixer(48_000);
    send(&mut control, 1, 0, 0);
    // Due, and the 60 ms lead, are still ahead.
    render(&mut output, 2048);
    assert_eq!(reports(&mut control), []);
    render(&mut output, 2048);
    assert_eq!(reports(&mut control), [(1, 0, LaneOutcome::Played)]);
    render(&mut output, 2048);
    assert_eq!(reports(&mut control), [], "once");
}

#[test]
fn late_and_dropped_blocks_are_told_apart() {
    let (mut control, mut output) = mixer(48_000);
    render(&mut output, 48_000);
    // The capture time 0 is now; a second ago is too late for any lead.
    control.clock().reset(1_000_000, 0.0);
    send(&mut control, 1, 0, 0);
    send(&mut control, 1, 1, 1_000_000);
    // A repeat, and a block of an older epoch.
    send(&mut control, 1, 1, 1_000_000);
    send(&mut control, 0, 5, 1_000_000);
    render(&mut output, 48_000);
    assert_eq!(
        reports(&mut control),
        [
            (0, 5, LaneOutcome::Dropped),
            (1, 0, LaneOutcome::Late),
            (1, 1, LaneOutcome::Dropped),
            (1, 1, LaneOutcome::Played),
        ]
    );
}

#[test]
fn what_never_starts_is_dropped() {
    // A full lane.
    let (mut control, mut output) = mixer(48_000);
    let blocks = LANE_BLOCKS_MAX as u32;
    for index in 0..=blocks {
        send(
            &mut control,
            1,
            index,
            1_000_000 + u64::from(index) * 10_667,
        );
    }
    render(&mut output, QUANTUM);
    assert_eq!(reports(&mut control), [(1, blocks, LaneOutcome::Dropped)]);
    // A stopped lane drops what waits, and a new epoch what the old one had waiting.
    control.lane_stop(1);
    render(&mut output, QUANTUM);
    assert_eq!(reports(&mut control).len(), LANE_BLOCKS_MAX);
    send(&mut control, 2, 0, 1_000_000);
    send(&mut control, 3, 0, 1_000_000);
    render(&mut output, QUANTUM);
    assert_eq!(reports(&mut control), [(2, 0, LaneOutcome::Dropped)]);
    // A reset drops what the render side holds and what has not reached it.
    send(&mut control, 3, 1, 1_010_667);
    control.reset();
    render(&mut output, QUANTUM);
    assert_eq!(
        reports(&mut control),
        [(3, 0, LaneOutcome::Dropped), (3, 1, LaneOutcome::Dropped),]
    );
    assert_eq!(control.counters().lane_reports_lost, 0);
}

/// A block cut off after it began has played.
#[test]
fn a_block_stopped_while_it_plays_has_played() {
    let (mut control, mut output) = mixer(48_000);
    send(&mut control, 1, 0, 0);
    // 60 ms is 2880 frames; the block is 512.
    render(&mut output, 3000);
    control.lane_stop(1);
    render(&mut output, QUANTUM);
    assert_eq!(reports(&mut control), [(1, 0, LaneOutcome::Played)]);
}

#[test]
fn reports_nothing_reads_are_counted_as_lost() {
    let (mut control, mut output) = mixer(48_000);
    render(&mut output, 48_000);
    control.clock().reset(1_000_000, 0.0);
    for index in 0..LANE_REPORTS_MAX as u32 + 10 {
        send(&mut control, 1, index, 0);
        if index % 512 == 0 {
            render(&mut output, QUANTUM);
            control.pump();
        }
    }
    render(&mut output, QUANTUM);
    assert_eq!(control.counters().lane_reports_lost, 10);
    assert_eq!(reports(&mut control).len(), LANE_REPORTS_MAX);
}

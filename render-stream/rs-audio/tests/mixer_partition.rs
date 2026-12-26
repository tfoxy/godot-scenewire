//! The output does not depend on how many frames a `render` call asks for: a device may ask
//! for any number, not only whole quanta.

#[path = "common/drive.rs"]
mod drive;
#[path = "common/samples.rs"]
mod samples;

use drive::{cue, hold_take, lane, lane_block, render, LaneBlock};
use render_stream_audio::{mixer, Control, Render};
use samples::{load, pitch, SampleDef, Voice};

const RATE: u32 = 48_000;
/// A multiple of every chunk size below, so that each run's calls end there; it lies inside a
/// quantum of 128.
const CHANGE_AT: usize = 4800;
const AFTER: usize = 1024;
const CHUNKS: [usize; 4] = [64, 96, 100, 480];

fn render_in(mix: &mut Render, frames: usize, chunk: usize, out: &mut Vec<f32>) {
    let mut left = frames;
    while left > 0 {
        let now = left.min(chunk);
        left -= now;
        out.extend(render(mix, now));
    }
}

/// `setup`, [`CHANGE_AT`] frames, `change`, [`AFTER`] frames, in calls of `chunk` frames.
fn run(chunk: usize, setup: fn(&mut Control), change: fn(&mut Control)) -> Vec<f32> {
    let (mut control, mut mix) = mixer(RATE);
    setup(&mut control);
    let mut out = Vec::new();
    render_in(&mut mix, CHANGE_AT, chunk, &mut out);
    change(&mut control);
    render_in(&mut mix, AFTER, chunk, &mut out);
    out
}

#[track_caller]
fn assert_the_same_in_every_chunking(setup: fn(&mut Control), change: fn(&mut Control)) {
    let whole = run(usize::MAX, setup, change);
    assert!(
        whole.iter().any(|sample| sample.abs() > 0.01),
        "something is heard"
    );
    for chunk in CHUNKS {
        let cut = run(chunk, setup, change);
        assert_eq!(cut.len(), whole.len());
        let (at, largest) = cut
            .iter()
            .zip(&whole)
            .map(|(a, b)| (a - b).abs())
            .enumerate()
            .fold(
                (0, 0.0f32),
                |most, next| {
                    if next.1 > most.1 {
                        next
                    } else {
                        most
                    }
                },
            );
        assert!(
            largest <= 1e-4,
            "calls of {chunk}: {largest} at frame {}",
            at / 2
        );
    }
}

fn play_take(control: &mut Control) {
    assert!(hold_take(control, 1, "event:/a", 8192, 8000));
    assert!(control.play_held(&cue("event:/a", "SFX", 1.0, 1.0)));
}

fn shut_sfx(control: &mut Control) {
    control.groups(&[("SFX".to_owned(), 0.0)].into_iter().collect(), false);
}

#[test]
fn a_takes_gain_change() {
    assert_the_same_in_every_chunking(play_take, shut_sfx);
    // From the first call on, too.
    assert_the_same_in_every_chunking(
        |control| {
            play_take(control);
            shut_sfx(control);
        },
        |_| {},
    );
}

#[test]
fn a_lanes_gain_change() {
    assert_the_same_in_every_chunking(
        |control| {
            // Twelve blocks due from the start: they sound from the lane's lead on.
            for index in 0..12u32 {
                let block = LaneBlock {
                    lane: 1,
                    stream: 1,
                    index,
                    gap: false,
                    due_us: u64::from(index) * 512 * 1_000_000 / u64::from(RATE),
                };
                lane_block(control, &block, &lane(1, "Music"), 0.0, |_| [8000, 8000]);
            }
        },
        |control| {
            control.groups(&[("Music".to_owned(), 0.25)].into_iter().collect(), false);
        },
    );
}

#[test]
fn a_samples_pitch_change() {
    fn start(control: &mut Control) {
        let ramp: Vec<i16> = (0..20_000).collect();
        load(control, &SampleDef::new(1), RATE, 1, &ramp);
        Voice::new(1, 1).start(control, 0);
    }
    // Due inside the first quantum, so it holds from the next one.
    assert_the_same_in_every_chunking(
        |control| {
            start(control);
            pitch(control, 1000, 1, 2.0);
        },
        |_| {},
    );
    // Told of inside a quantum, long after its time.
    assert_the_same_in_every_chunking(start, |control| pitch(control, 1000, 1, 2.0));
}

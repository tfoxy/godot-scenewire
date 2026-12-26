//! How long one slice of a sample's conversion holds its thread, and all of them together.
//! A measurement with no limit to meet, so it is left out of a plain run:
//! `cargo test --release --test sample_cost -- --ignored --nocapture`.

#![cfg(all(target_os = "linux", target_pointer_width = "64"))]

#[path = "common/samples.rs"]
mod samples;

use render_stream_audio::{mixer, SAMPLE_SLICE_FRAMES};
use samples::{hash, register, wav, SampleDef};

#[repr(C)]
struct Timespec {
    seconds: i64,
    nanoseconds: i64,
}

extern "C" {
    fn clock_gettime(clock: i32, time: *mut Timespec) -> i32;
}

/// This thread's time on a CPU in ms, which a busy machine moves far less than the clock on
/// the wall.
fn cpu_ms() -> f64 {
    const CLOCK_THREAD_CPUTIME_ID: i32 = 3;
    let mut time = Timespec {
        seconds: 0,
        nanoseconds: 0,
    };
    // SAFETY: the clock writes one `timespec`, which `time` has the layout of here.
    let failed = unsafe { clock_gettime(CLOCK_THREAD_CPUTIME_ID, &mut time) };
    assert_eq!(failed, 0);
    time.seconds as f64 * 1e3 + time.nanoseconds as f64 / 1e6
}

fn summary(what: &str, mut took: Vec<f64>) {
    took.sort_by(f64::total_cmp);
    println!(
        "{what}, CPU time of {}: median {:.3} ms, min {:.3} ms, max {:.3} ms",
        took.len(),
        took[took.len() / 2],
        took[0],
        took[took.len() - 1],
    );
}

/// Five seconds of stereo, converted for another output rate.
#[test]
#[ignore = "a measurement, not a check"]
fn converting_five_seconds() {
    for (from, to) in [(44_100u32, 48_000u32), (96_000, 44_100)] {
        let pcm: Vec<i16> = (0..5 * from * 2)
            .map(|n| (((u64::from(n) * 7919) % 65_536) as i64 - 32_768) as i16)
            .collect();
        let bytes = wav(from, 2, &pcm);
        let (mut header, mut slices, mut whole) = (Vec::new(), Vec::new(), Vec::new());
        for _ in 0..21 {
            let (mut control, _render) = mixer(to);
            register(&mut control, &SampleDef::new(1));
            let started = cpu_ms();
            control.sample_data(hash(1), &bytes).expect("sample");
            header.push(cpu_ms() - started);
            let converting = cpu_ms();
            loop {
                let before = cpu_ms();
                let more = control.convert_sample(0.0);
                slices.push(cpu_ms() - before);
                if !more {
                    break;
                }
            }
            whole.push(cpu_ms() - converting);
            assert_eq!(control.sample_bytes(), 5 * to as usize * 4);
        }
        println!("5 s stereo, {from} to {to} Hz, slices of {SAMPLE_SLICE_FRAMES} frames:");
        summary("  sample_data", header);
        summary("  one slice", slices);
        summary("  all slices", whole);
    }
}

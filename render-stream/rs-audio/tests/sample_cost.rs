//! How long one slice of a sample's conversion holds its thread, and all of them together, for
//! voices of a WAV, an MP3 and an Ogg Vorbis file, with the file handed on whole and in pieces.
//! A measurement with no limit to meet, so it is left out of a plain run:
//! `cargo test --release --test sample_cost -- --ignored --nocapture`.

#![cfg(all(target_os = "linux", target_pointer_width = "64"))]

#[path = "common/samples.rs"]
mod samples;

use render_stream_audio::{mixer, Control, SAMPLE_SLICE_FRAMES};
use samples::{hash, pieces, register_file, wav, File, Voice};

/// What a connection reads of a body at a time, or about that.
const PIECE: usize = 8 * 1024;
const RUNS: usize = 21;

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

/// The bytes of the sample kept once the file is converted.
fn holds(control: &Control, decoded: usize) -> usize {
    let held = control.sample_bytes();
    assert!(
        held.abs_diff(decoded) <= decoded / 50,
        "{held} of {decoded}"
    );
    held
}

/// A voice of `file` on a mixer at `to` Hz: what each call costs, with the file handed on whole
/// and then in pieces as a connection reads it.
fn measure(what: &str, file: &File, to: u32) {
    let (mut header, mut slices, mut whole) = (Vec::new(), Vec::new(), Vec::new());
    let (mut calls, mut arriving) = (Vec::new(), Vec::new());
    let decoded = 5 * to as usize * 4;
    let mut held = Vec::new();
    for _ in 0..RUNS {
        let (mut control, _render) = mixer(to);
        register_file(&mut control, 1, file, ("disabled", 0.0, 0.0), true);
        // Only a voice makes the mixer ask.
        Voice::new(1, 1).start(&mut control, 0);
        let started = cpu_ms();
        control.sample_data(hash(1), file.bytes).expect("sample");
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
        held.push(holds(&control, decoded));

        let (mut control, _render) = mixer(to);
        register_file(&mut control, 1, file, ("disabled", 0.0, 0.0), true);
        Voice::new(1, 1).start(&mut control, 0);
        let (mut sent, began) = (0, cpu_ms());
        while sent < file.bytes.len() {
            let before = cpu_ms();
            let to = sent + PIECE;
            pieces(&mut control, hash(1), file.bytes, &mut sent, to, 0.0);
            calls.push(cpu_ms() - before);
        }
        arriving.push(cpu_ms() - began);
        held.push(holds(&control, decoded));
    }
    println!(
        "{what}, {} Hz to {to} Hz, {} bytes, slices of {SAMPLE_SLICE_FRAMES} frames:",
        file.rate,
        file.bytes.len()
    );
    summary("  sample_data", header);
    summary("  one slice", slices);
    summary("  all slices", whole);
    summary("  one piece of 8 KiB and its conversion", calls);
    summary("  all pieces", arriving);
    held.sort_unstable();
    println!(
        "  kept: {} bytes of {decoded} decoded",
        held[held.len() - 1]
    );
}

/// Five seconds of stereo, decoded and converted for another output rate.
#[test]
#[ignore = "a measurement, not a check"]
fn converting_five_seconds() {
    for (from, to) in [(44_100u32, 48_000u32), (96_000, 44_100)] {
        let pcm: Vec<i16> = (0..5 * from * 2)
            .map(|n| (((u64::from(n) * 7919) % 65_536) as i64 - 32_768) as i16)
            .collect();
        let bytes = wav(from, 2, &pcm);
        measure(
            "WAV",
            &File {
                codec: "wav",
                bytes: &bytes,
                channels: 2,
                rate: from,
                length_ms: 5000.0,
            },
            to,
        );
    }
    // Two chirps and a tone, encoded by ffmpeg: libmp3lame at 64 kbit/s and libvorbis at q 2.
    for (codec, what, bytes) in [
        ("mp3", "MP3", &include_bytes!("data/five_seconds.mp3")[..]),
        (
            "ogg-vorbis",
            "Ogg Vorbis",
            &include_bytes!("data/five_seconds.ogg")[..],
        ),
    ] {
        measure(
            what,
            &File {
                codec,
                bytes,
                channels: 2,
                rate: 44_100,
                length_ms: 5000.0,
            },
            48_000,
        );
    }
}

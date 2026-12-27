//! Voices that play a sample while its file arrives: the same audio as from the whole file,
//! silence where a piece is late, and no start before what the voice reads is here.

#[path = "common/samples.rs"]
mod samples;

use render_stream_audio::{mixer, Control, FetchFailure, Render};
use samples::{hash, pieces, register_file, register_file_of, wav, File, Voice};

const QUANTUM: usize = 128;
const RATE: u32 = 48_000;
/// The bytes of a mono WAV of this many frames.
const fn wav_bytes(frames: usize) -> usize {
    44 + 2 * frames
}

/// Half a second of mono at the output rate whose frame `n` is `n + 1`: every frame heard says
/// where it is from, and none is silence.
fn ramp() -> Vec<u8> {
    let pcm: Vec<i16> = (0..24_000).map(|n| n + 1).collect();
    wav(RATE, 1, &pcm)
}

fn ramp_file(bytes: &[u8]) -> File<'_> {
    File {
        codec: "wav",
        bytes,
        channels: 1,
        rate: RATE,
        length_ms: 500.0,
    }
}

/// The left channel of the next `frames` frames.
fn left(mix: &mut Render, frames: usize) -> Vec<f32> {
    let mut out = vec![0.0f32; 2 * frames];
    for quantum in out.chunks_mut(2 * QUANTUM) {
        mix.render(quantum);
    }
    out.into_iter().step_by(2).collect()
}

/// Nothing sounds: exactly zero in a quantum that began with a voice playing, and the level the
/// mixer holds an output open with in one that began with none.
fn silent(level: &f32) -> bool {
    *level == 0.0 || *level == 1e-5
}

/// The ramp's frame heard as `level`, or none for silence. A voice that goes on within a
/// quantum has that level under it, which rounds away.
fn frame_of(level: f32) -> Option<usize> {
    ((level * 32768.0).round() as usize).checked_sub(1)
}

/// `heard` is the ramp from frame `from` on for as long as it sounds, then silence. Returns the
/// frame after the last heard.
#[track_caller]
fn ramp_from(heard: &[f32], from: usize) -> usize {
    let sounding = heard.iter().position(silent).unwrap_or(heard.len());
    for (n, x) in heard[..sounding].iter().enumerate() {
        assert_eq!(frame_of(*x), Some(from + n), "frame {n} of this part");
    }
    assert!(
        heard[sounding..].iter().all(silent),
        "heard again after silence"
    );
    from + sounding
}

/// The ramp registered as sample 1 and a voice of it, which has asked for the file.
fn ramp_voice(
    bytes: &[u8],
    looping: (&str, f64, f64),
    store: bool,
    offset_s: f64,
) -> (Control, Render) {
    let (mut control, mix) = mixer(RATE);
    register_file(&mut control, 1, &ramp_file(bytes), looping, store);
    let voice = Voice {
        offset_s,
        ..Voice::new(1, 1)
    };
    voice.start(&mut control, 0);
    assert_eq!(control.take_fetch().map(|fetch| fetch.hash), Some(hash(1)));
    (control, mix)
}

const ONCE: (&str, f64, f64) = ("disabled", 0.0, 0.0);

#[test]
fn a_late_piece_is_silence_and_then_the_voice_goes_on_where_it_was() {
    let bytes = ramp();
    let (mut control, mut mix) = ramp_voice(&bytes, ONCE, true, 0.0);
    let mut sent = 0;
    pieces(
        &mut control,
        hash(1),
        &bytes,
        &mut sent,
        wav_bytes(4800),
        0.0,
    );
    let first = ramp_from(&left(&mut mix, 9600), 0);
    assert!((2880..=4800).contains(&first), "stopped at {first}");
    // One gap, however many quanta it lasts.
    assert_eq!(control.counters().sample_underruns, 1);

    pieces(
        &mut control,
        hash(1),
        &bytes,
        &mut sent,
        wav_bytes(9600),
        0.0,
    );
    let second = ramp_from(&left(&mut mix, 9600), first);
    assert!(
        (first + 4000..=9600).contains(&second),
        "stopped at {second}"
    );
    assert_eq!(control.counters().sample_underruns, 2);

    pieces(&mut control, hash(1), &bytes, &mut sent, bytes.len(), 0.0);
    assert_eq!(ramp_from(&left(&mut mix, 24_000), second), 24_000);
    assert_eq!(control.counters().sample_underruns, 2);
    assert_eq!(control.counters().sample_voices_silent, 0);
}

/// A file that turns out to be another than announced ends its voices at once, also one whose
/// stop is still ahead of it.
#[test]
fn a_failed_file_silences_a_voice_that_has_yet_to_reach_its_stop() {
    let bytes = ramp();
    let (mut control, mut mix) = ramp_voice(&bytes, ONCE, true, 0.0);
    pieces(
        &mut control,
        hash(1),
        &bytes,
        &mut 0,
        wav_bytes(12_000),
        0.0,
    );
    assert!(!left(&mut mix, QUANTUM).iter().any(silent));
    samples::stop(&mut control, 210_000, 1);
    assert!(!left(&mut mix, QUANTUM).iter().any(silent));
    control.sample_failed(hash(1), FetchFailure::Gone, 0.0);
    assert!(left(&mut mix, QUANTUM).iter().all(silent));
    // The host had stopped the voice, so none went silent for the failure.
    assert_eq!(control.counters().sample_voices_silent, 0);
}

#[test]
fn a_loop_joined_at_its_position_waits_until_that_is_here() {
    let bytes = ramp();
    let looping = ("forward", 0.0, 0.0);
    let (mut control, mut mix) = ramp_voice(&bytes, looping, true, 0.2);
    let mut sent = 0;
    let mut rendered = 0;
    let ms = |rendered: usize| rendered as f64 * 1000.0 / f64::from(RATE);
    // The voice is 9600 frames in and needs 60 ms from there: 12 480 and what has passed.
    for frames in [4800, 11_000] {
        let to = wav_bytes(frames);
        pieces(&mut control, hash(1), &bytes, &mut sent, to, ms(rendered));
        assert!(left(&mut mix, QUANTUM).iter().all(silent));
        rendered += QUANTUM;
    }
    pieces(
        &mut control,
        hash(1),
        &bytes,
        &mut sent,
        wav_bytes(14_000),
        ms(rendered),
    );
    let heard = left(&mut mix, 2 * QUANTUM);
    let joined = heard.iter().find_map(|x| frame_of(*x)).expect("sounds");
    let want = 9600 + rendered;
    assert!(
        joined.abs_diff(want) <= 2 * QUANTUM,
        "joined at {joined}, not {want}"
    );
    assert_eq!(control.counters().sample_underruns, 0);
}

#[test]
fn a_loop_that_has_run_past_its_end_joins_before_that_end_is_here() {
    let bytes = ramp();
    let looping = ("forward", 0.0, 12_000.0);
    // 0.6 s into a quarter of a second of loop: two rounds and 4800 frames.
    let (mut control, mut mix) = ramp_voice(&bytes, looping, true, 0.6);
    let mut sent = 0;
    let to = wav_bytes(9600);
    pieces(&mut control, hash(1), &bytes, &mut sent, to, 0.0);
    assert_eq!(ramp_from(&left(&mut mix, QUANTUM), 4800), 4800 + QUANTUM);
    assert_eq!(control.counters().sample_underruns, 0);

    // The end arrives, and the loop goes round it.
    pieces(&mut control, hash(1), &bytes, &mut sent, bytes.len(), 0.0);
    for (n, x) in left(&mut mix, 9600).iter().enumerate() {
        let want = (4800 + QUANTUM + n) % 12_000;
        assert_eq!(frame_of(*x), Some(want), "frame {n}");
    }
}

#[test]
fn a_backward_loop_waits_for_the_whole_file() {
    let bytes = ramp();
    let looping = ("backward", 0.0, 0.0);
    let (mut control, mut mix) = ramp_voice(&bytes, looping, true, 0.0);
    let mut sent = 0;
    pieces(
        &mut control,
        hash(1),
        &bytes,
        &mut sent,
        bytes.len() - 2,
        0.0,
    );
    assert!(left(&mut mix, 1024).iter().all(silent));
    assert_eq!(control.counters().sample_underruns, 0);
    pieces(&mut control, hash(1), &bytes, &mut sent, bytes.len(), 0.0);
    for (n, x) in left(&mut mix, 1024).iter().enumerate() {
        assert_eq!(frame_of(*x), Some(23_999 - n), "frame {n}");
    }
}

#[test]
fn a_second_voice_plays_what_is_arriving_for_the_first() {
    let bytes = ramp();
    let (mut control, mut mix) = ramp_voice(&bytes, ONCE, true, 0.0);
    let mut sent = 0;
    pieces(
        &mut control,
        hash(1),
        &bytes,
        &mut sent,
        wav_bytes(9600),
        0.0,
    );
    Voice::new(2, 1).start(&mut control, 0);
    while control.convert_sample(0.0) {}
    assert_eq!(control.take_fetch(), None);
    let both = left(&mut mix, 2048);
    for (n, x) in both.iter().enumerate() {
        assert_eq!((x * 32768.0).round() as usize, 2 * (n + 1), "frame {n}");
    }
    pieces(&mut control, hash(1), &bytes, &mut sent, bytes.len(), 0.0);
    let rest = left(&mut mix, 8192);
    assert_eq!((rest[8191] * 32768.0).round() as usize, 2 * (2048 + 8192));
    assert_eq!(control.take_fetch(), None);
}

#[test]
fn a_sample_not_to_be_stored_plays_on_and_is_fetched_again_afterwards() {
    let bytes = ramp();
    let (mut control, mut mix) = ramp_voice(&bytes, ONCE, false, 0.0);
    let mut sent = 0;
    pieces(
        &mut control,
        hash(1),
        &bytes,
        &mut sent,
        wav_bytes(9600),
        0.0,
    );
    let first = ramp_from(&left(&mut mix, 2048), 0);
    pieces(&mut control, hash(1), &bytes, &mut sent, bytes.len(), 0.0);
    assert_eq!(ramp_from(&left(&mut mix, 24_000), first), 24_000);
    control.pump();
    Voice::new(2, 1).start(&mut control, 0);
    assert_eq!(control.take_fetch().map(|fetch| fetch.hash), Some(hash(1)));
}

/// Brings the whole of `file`, the asset of sample 1, into the cache before a voice of it
/// waits: a voice of a second sample of that asset, whose loop no sample holds, asks for it and
/// is given up once it is here.
fn cache_first(control: &mut Control, file: &File) {
    // The end comes to frame 0 in either unit, a WAV's frames or seconds.
    register_file_of(control, 2, 1, file, ("forward", 1e9, 1e-6), true);
    Voice::new(2, 2).start(control, 0);
    assert_eq!(control.take_fetch().map(|fetch| fetch.hash), Some(hash(1)));
    control.sample_data(hash(1), file.bytes).expect("sample");
    while control.convert_sample(0.0) {}
}

/// What a voice plays of `file` when its bytes arrive `piece` at a time, each as the voice
/// comes near the end of what it had. None: all of it is converted before the voice starts.
/// The first `head` bytes hold no audio; the rest is taken to be evenly spread.
fn played(
    file: &File,
    head: usize,
    looping: (&str, f64, f64),
    output: u32,
    piece: Option<usize>,
) -> Vec<f32> {
    let (mut control, mut mix) = mixer(output);
    register_file(&mut control, 1, file, looping, true);
    if piece.is_none() {
        cache_first(&mut control, file);
    }
    Voice::new(1, 1).start(&mut control, 0);
    let fetch = control.take_fetch().map(|fetch| fetch.hash);
    assert_eq!(fetch, piece.map(|_| hash(1)));
    let frames = (file.length_ms / 1000.0 * f64::from(output)) as usize;
    // How far ahead of the voice the bytes are kept: more than a page of the Ogg file holds.
    let lead = output as usize / 5;
    let audio = file.bytes.len() - head;
    let mut sent = 0;
    let mut out = Vec::new();
    while out.len() < 3 * frames {
        if let Some(piece) = piece {
            let need = head + (audio * (out.len() + lead)).div_ceil(frames);
            let need = need.min(file.bytes.len());
            while sent < need {
                let to = need.min(sent + piece);
                pieces(&mut control, hash(1), file.bytes, &mut sent, to, 0.0);
            }
            if out.is_empty() {
                assert!(sent < file.bytes.len(), "the voice starts on a part");
            }
        }
        out.extend(left(&mut mix, QUANTUM));
    }
    assert_eq!(
        control.counters().sample_underruns,
        0,
        "pieces of {piece:?}"
    );
    // The voice that brought the file in first is the only one given up.
    let given_up = u64::from(piece.is_none());
    assert_eq!(control.counters().sample_voices_silent, given_up);
    out
}

/// Pieces of one byte, of a packet's size and the whole file beforehand give the same audio.
#[track_caller]
fn same_in_pieces(file: &File, head: usize, loops: [(&str, f64, f64); 3], output: u32) {
    for looping in loops {
        let whole = played(file, head, looping, output, None);
        assert!(whole.iter().any(|x| x.abs() > 0.01), "{looping:?}: silent");
        for piece in [1, 700] {
            let got = played(file, head, looping, output, Some(piece));
            let differs = got.iter().zip(&whole).position(|(a, b)| a != b);
            assert_eq!(
                differs, None,
                "{} {looping:?} in pieces of {piece}: the first frame that differs",
                file.codec
            );
            assert_eq!(got.len(), whole.len());
        }
    }
}

#[test]
fn a_wav_plays_the_same_in_pieces() {
    let pcm: Vec<i16> = (0..12_000)
        .flat_map(|n| [(n % 200) * 100 - 10_000, (n % 77) * 200])
        .collect();
    let bytes = wav(44_100, 2, &pcm);
    let file = File {
        codec: "wav",
        bytes: &bytes,
        channels: 2,
        rate: 44_100,
        length_ms: 12_000.0 * 1000.0 / 44_100.0,
    };
    let loops = [ONCE, ("forward", 2000.0, 9000.0), ("pingpong", 0.0, 0.0)];
    same_in_pieces(&file, 44, loops, RATE);
}

#[test]
fn an_mp3_plays_the_same_in_pieces() {
    let file = File {
        codec: "mp3",
        bytes: include_bytes!("data/sweep.mp3"),
        channels: 1,
        rate: 44_100,
        length_ms: 300.0,
    };
    let loops = [ONCE, ("forward", 0.05, 0.2), ("pingpong", 0.0, 0.0)];
    // An ID3 tag comes first.
    same_in_pieces(&file, 45, loops, 44_100);
}

#[test]
fn an_ogg_vorbis_plays_the_same_in_pieces() {
    let file = File {
        codec: "ogg-vorbis",
        bytes: include_bytes!("data/sweep.ogg"),
        channels: 2,
        rate: 44_100,
        length_ms: 334.0,
    };
    let loops = [ONCE, ("forward", 0.05, 0.2), ("pingpong", 0.0, 0.0)];
    // Three header packets come first, two pages of them.
    same_in_pieces(&file, 3945, loops, RATE);
}

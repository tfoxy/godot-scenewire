//! The mixer's limits and counters, the take store's, and the clock.

#[path = "common/drive.rs"]
mod drive;

use drive::{
    cue, hold_take, lane, lane_block, render, stream_take, stream_take_with, take_block, LaneBlock,
    TakeBlock, QUANTUM, TAKE_HASH,
};
use render_stream_audio::{
    decode_block, encode_block, key_id, mixer, Bankset, BlockContext, BlockHeader, BlockKind,
    ClockEstimator, Control, Gains, Hex, OutputStamp, ProtocolError, COMMAND_QUEUE_MAX,
    LANE_BLOCKS_MAX, PENDING_MAX, TAKES_MAX, TAKES_MAX_BYTES, TAKES_RECEIVING_MAX_BYTES,
    VOICES_MAX,
};

const RATE: u32 = 48_000;
const IDLE: f32 = 1e-5;

fn level(value: i16) -> f32 {
    f32::from(value) / 32768.0
}

#[test]
fn both_sides_move_between_threads() {
    fn movable<T: Send>() {}
    movable::<Control>();
    movable::<render_stream_audio::Render>();
}

#[test]
fn idle_output_is_not_quite_silence() {
    let (mut control, mut mix) = mixer(RATE);
    assert!(render(&mut mix, QUANTUM).iter().all(|x| *x == IDLE));
    assert!(hold_take(&mut control, 1, "take", 64, 1000));
    control.play_held(&cue("take", "sfx", 1.0, 1.0));
    let out = render(&mut mix, 2 * QUANTUM);
    assert_eq!(out[..128], vec![level(1000); 128]);
    assert!(out[128..2 * QUANTUM].iter().all(|x| *x == 0.0));
    assert!(out[2 * QUANTUM..].iter().all(|x| *x == IDLE));
}

#[test]
fn a_voice_over_the_limit_is_not_started() {
    let (mut control, mut mix) = mixer(RATE);
    assert!(hold_take(&mut control, 1, "take", 512, 100));
    let mut muted = Gains::new();
    muted.insert("ui".into(), 0.0);
    control.groups(&muted, true);
    // A muted one-shot takes no voice and is not a refusal.
    control.play_held(&cue("take", "ui", 1.0, 1.0));
    for _ in 0..VOICES_MAX + 3 {
        control.play_held(&cue("take", "sfx", 1.0, 1.0));
    }
    let out = render(&mut mix, QUANTUM);
    assert_eq!(out[0], VOICES_MAX as f32 * level(100));
    assert_eq!(control.counters().voices_refused, 3);
    // A take stream's voice is refused the same way.
    control
        .take_start(
            2,
            key_id("cold").expect("key"),
            64,
            &[cue("cold", "sfx", 1.0, 1.0)],
        )
        .expect("take start");
    render(&mut mix, QUANTUM);
    assert_eq!(control.counters().voices_refused, 4);
}

#[test]
fn a_lane_block_over_the_limit_is_dropped() {
    let (mut control, mut mix) = mixer(RATE);
    for index in 0..LANE_BLOCKS_MAX as u32 + 2 {
        let block = LaneBlock {
            lane: 1,
            stream: 1,
            index,
            gap: false,
            due_us: 100_000 + u64::from(index) * 10_667,
        };
        lane_block(&mut control, &block, &lane(1, "music"), 0.0, |_| [1, 1]);
    }
    render(&mut mix, QUANTUM);
    let counters = control.counters();
    assert_eq!(counters.lane_blocks_over_limit, 2);
    assert_eq!(counters.lane_blocks_late, 0);
    control.pump();
    assert_eq!(control.counters().slots_in_use, LANE_BLOCKS_MAX);
}

#[test]
fn a_backlog_past_the_limit_starts_a_new_epoch() {
    let (mut control, mut mix) = mixer(RATE);
    assert!(hold_take(&mut control, 1, "take", 4096, 1000));
    let mut half = Gains::new();
    half.insert("sfx".into(), 0.5);
    control.groups(&half, true);
    control.play_held(&cue("take", "sfx", 1.0, 1.0));
    for _ in 2..COMMAND_QUEUE_MAX + PENDING_MAX {
        control.lane_stop(1);
    }
    assert_eq!(control.counters().commands_pending, PENDING_MAX);
    assert_eq!(control.counters().overflow_epochs, 0);
    assert!(!control.needs_snapshot());
    control.lane_stop(1);
    let counters = control.counters();
    assert_eq!(counters.overflow_epochs, 1);
    // Only the gains and the buses are waiting, to be sent again.
    assert_eq!(counters.commands_pending, 2);
    assert!(control.needs_snapshot());

    // The render side drops the old epoch's backlog, the voice in it included.
    assert!(render(&mut mix, QUANTUM).iter().all(|x| *x == IDLE));
    control.pump();
    assert_eq!(control.counters().commands_pending, 0);
    control.play_held(&cue("take", "sfx", 1.0, 1.0));
    assert_eq!(render(&mut mix, QUANTUM)[0], level(1000) * 0.5);
    control.pump();
    // The gains, the buses and the take that plays.
    assert_eq!(control.counters().slots_in_use, 3);
    // The flag stays until the session is replaced.
    assert!(control.needs_snapshot());
    control.reset();
    assert!(!control.needs_snapshot());
}

#[test]
fn an_overflow_inside_take_start_leaves_no_voice_behind() {
    let (mut control, mut mix) = mixer(RATE);
    assert!(hold_take(&mut control, 1, "take", 64, 100));
    for _ in 0..COMMAND_QUEUE_MAX + PENDING_MAX {
        control.lane_stop(1);
    }
    let cold = cue("cold", "sfx", 1.0, 1.0);
    control
        .take_start(2, cold.key_id, 64, &[cold.clone(), cold.clone()])
        .expect("take start");
    assert_eq!(control.counters().overflow_epochs, 1);
    render(&mut mix, QUANTUM);
    control.pump();
    for _ in 0..VOICES_MAX {
        control.play_held(&cue("take", "sfx", 1.0, 1.0));
    }
    render(&mut mix, QUANTUM);
    assert_eq!(control.counters().voices_refused, 0);
}

/// Cue a take that is not held, stream it, and report whether it was heard and kept.
fn cue_cold(
    control: &mut Control,
    mix: &mut render_stream_audio::Render,
    stream: u32,
    key: &str,
) -> (bool, bool) {
    let cue = cue(key, "sfx", 1.0, 1.0);
    let id = key_id(key).expect("key");
    assert!(!control.play_held(&cue));
    control
        .take_start(stream, id, 480, std::slice::from_ref(&cue))
        .expect("take start");
    stream_take(control, stream, 480, 2000);
    let heard = render(mix, 2400).contains(&level(2000));
    let kept = control
        .take_ready(stream, id, TAKE_HASH)
        .expect("take ready")
        .kept;
    (heard, kept)
}

#[test]
fn a_take_past_the_count_limit_plays_again_at_its_next_cue() {
    let (mut control, mut mix) = mixer(RATE);
    for n in 0..TAKES_MAX as u32 {
        assert!(hold_take(&mut control, n + 1, &format!("take{n}"), 1, 1));
    }
    let extra = key_id("extra").expect("key");
    for stream in [90_000, 90_001] {
        assert_eq!(
            cue_cold(&mut control, &mut mix, stream, "extra"),
            (true, false)
        );
        assert!(!control.takes().ids().contains(&extra));
    }
    assert_eq!(control.takes().len(), TAKES_MAX);
    assert_eq!(control.counters().takes_not_kept, 2);
}

#[test]
fn a_take_past_the_byte_limit_is_not_kept() {
    let (mut control, mut mix) = mixer(RATE);
    let frames = (TAKES_MAX_BYTES / 4) as u32;
    assert!(hold_take(&mut control, 1, "all", frames, 1));
    assert_eq!(control.takes().bytes(), TAKES_MAX_BYTES);
    assert_eq!(cue_cold(&mut control, &mut mix, 2, "more"), (true, false));
    assert_eq!(cue_cold(&mut control, &mut mix, 3, "more"), (true, false));
    assert_eq!(control.takes().ids(), [key_id("all").expect("key")]);
    // The same take sent again replaces itself.
    assert!(hold_take(&mut control, 4, "all", frames, 2));
    assert_eq!(control.takes().bytes(), TAKES_MAX_BYTES);
}

#[test]
fn a_take_past_the_receiving_limit_plays_but_is_not_kept() {
    let (mut control, mut mix) = mixer(RATE);
    // Two takes that each fit the store, and together pass the limit while arriving.
    let frames = (TAKES_RECEIVING_MAX_BYTES / 4) as u32 / 4 * 3;
    let (first, second) = (
        key_id("first").expect("key"),
        key_id("second").expect("key"),
    );
    control.take_start(1, first, frames, &[]).expect("start");
    control
        .take_start(2, second, frames, &[cue("second", "sfx", 1.0, 1.0)])
        .expect("start");
    stream_take(&mut control, 1, frames, 1);
    assert_eq!(control.takes().receiving_bytes(), frames as usize * 4);
    render(&mut mix, QUANTUM);
    control.pump();
    // Its blocks go to a voice, so the mixer has to play on while they arrive: half as fast,
    // which leaves a backlog short of the limit and most of the take still to play.
    stream_take_with(&mut control, 2, frames, 2000, |_| {
        render(&mut mix, 1024);
    });
    assert_eq!(control.counters().overflow_epochs, 0);
    // The take that grew past the limit let its frames go; the other keeps its own.
    assert_eq!(control.takes().receiving_bytes(), frames as usize * 4);
    assert!(render(&mut mix, 2400).contains(&level(2000)));

    let dropped = control.take_ready(2, second, TAKE_HASH).expect("ready");
    assert_eq!((dropped.take, dropped.kept), (None, false));
    let held = control.take_ready(1, first, TAKE_HASH).expect("ready");
    assert!(held.kept);
    assert_eq!(held.take.expect("take").frames(), frames as usize);
    assert_eq!(control.takes().receiving_bytes(), 0);
    assert_eq!(control.takes().ids(), [first]);
    assert_eq!(control.counters().takes_not_kept, 1);
}

/// Streams given up, by one or all at once, take their bytes off the count.
#[test]
fn an_abandoned_take_no_longer_counts_as_received() {
    let (mut control, _mix) = mixer(RATE);
    let id = key_id("take").expect("key");
    for stream in [1, 2] {
        control.take_start(stream, id, 4000, &[]).expect("start");
        let block = TakeBlock {
            stream,
            index: 0,
            frames: 2000,
            last: false,
            silent: true,
        };
        take_block(&mut control, &block, |_| [0, 0]);
    }
    assert_eq!(control.takes().receiving_bytes(), 16_000);
    control.take_abort(1);
    assert_eq!(control.takes().receiving_bytes(), 8_000);
    control.reset();
    assert_eq!(control.takes().receiving_bytes(), 0);
}

#[test]
fn takes_last_as_long_as_their_bank_set() {
    let (mut control, _mix) = mixer(RATE);
    let bank = |byte| -> Bankset { Hex([byte; 16]) };
    control.use_bankset(bank(1));
    assert!(hold_take(&mut control, 1, "take", 8, 1));
    control.reset();
    control.use_bankset(bank(1));
    assert_eq!(control.takes().len(), 1);
    control.use_bankset(bank(2));
    assert!(control.takes().is_empty());
    assert_eq!(control.takes().bytes(), 0);
}

fn refused<T>(rule: &'static str) -> Result<T, ProtocolError> {
    Err(ProtocolError(rule))
}

#[test]
fn a_take_that_breaks_the_protocol_is_refused() {
    let (mut control, _mix) = mixer(RATE);
    let id = key_id("take").expect("key");
    let send = |control: &mut Control, stream, index, flags, frames: u16| {
        let header = BlockHeader {
            kind: BlockKind::Take,
            flags,
            lane: 0,
            stream,
            block: index,
            frames,
            made_us: 0,
            due_us: 0,
            sent_us: 0,
        };
        let payload = vec![0; usize::from(frames) * 4];
        let bytes = encode_block(&header, &payload, &BlockContext::default()).expect("block");
        let block = decode_block(&bytes, &BlockContext::default()).expect("block");
        control.take_block(&block)
    };
    control.take_start(1, id, 8, &[]).expect("take start");
    assert_eq!(
        control.take_start(1, id, 8, &[]),
        refused("take-stream-open")
    );
    assert_eq!(send(&mut control, 2, 0, 1, 4), refused("take-unknown"));
    assert_eq!(send(&mut control, 1, 1, 0, 4), refused("take-order"));
    assert_eq!(send(&mut control, 1, 0, 0, 4), refused("take-first"));
    assert_eq!(send(&mut control, 1, 0, 9, 4), refused("take-gap"));
    assert_eq!(send(&mut control, 1, 0, 1, 9), refused("take-length"));
    assert_eq!(send(&mut control, 1, 0, 3, 4), refused("take-last"));
    assert_eq!(send(&mut control, 1, 0, 1, 8), refused("take-last"));
    assert_eq!(send(&mut control, 1, 0, 1, 4), Ok(()));
    assert_eq!(
        control.take_ready(1, id, TAKE_HASH).map(|f| f.kept),
        refused("take-ready")
    );
    // A later block may not pass the count `take-start` announced either.
    assert_eq!(send(&mut control, 1, 1, 0, 5), refused("take-length"));
    assert_eq!(send(&mut control, 1, 1, 2, 4), Ok(()));
    assert_eq!(send(&mut control, 1, 2, 0, 4), refused("take-ended"));
    let other = key_id("other").expect("key");
    assert_eq!(
        control.take_ready(1, other, TAKE_HASH).map(|f| f.kept),
        refused("take-ready")
    );
    assert_eq!(
        control.take_ready(1, id, TAKE_HASH).map(|f| f.kept),
        Ok(true)
    );
    // An aborted or reset stream is gone.
    control.take_start(3, id, 8, &[]).expect("take start");
    control.take_abort(3);
    assert_eq!(send(&mut control, 3, 0, 1, 4), refused("take-unknown"));
    control.take_start(4, id, 8, &[]).expect("take start");
    control.reset();
    assert_eq!(send(&mut control, 4, 0, 1, 4), refused("take-unknown"));
}

#[test]
fn an_aborted_stream_with_no_block_frees_its_voice() {
    let (mut control, mut mix) = mixer(RATE);
    let id = key_id("take").expect("key");
    for stream in 1..=VOICES_MAX as u32 + 1 {
        control
            .take_start(stream, id, 8, &[cue("take", "sfx", 1.0, 1.0)])
            .expect("take start");
        control.take_abort(stream);
    }
    render(&mut mix, QUANTUM);
    assert_eq!(control.counters().voices_refused, 0);
    // A silent block plays as zeros, not as idle output.
    control
        .take_start(500, id, 480, &[cue("take", "sfx", 1.0, 1.0)])
        .expect("take start");
    let block = TakeBlock {
        stream: 500,
        index: 0,
        frames: 480,
        last: true,
        silent: true,
    };
    take_block(&mut control, &block, |_| [9, 9]);
    assert!(render(&mut mix, QUANTUM).iter().all(|x| *x == 0.0));
}

#[test]
fn the_clock_keeps_the_exchange_with_the_smallest_round_trip() {
    let mut clock = ClockEstimator::default();
    clock.reset(5_000_000, 1000.0);
    assert_eq!(clock.offset_ms(), 4000.0);
    assert_eq!(clock.rtt_ms(), None);
    assert!(!clock.reply(1.0, 0, 2.0), "no such request");
    clock.request(10.0);
    assert!(clock.reply(10.0, 5_015_000, 20.0));
    assert!(!clock.reply(10.0, 5_015_000, 20.0), "answered");
    clock.request(30.0);
    assert!(!clock.reply(30.0, 5_015_000, 29.0), "before it was sent");
    clock.request(40.0);
    assert!(clock.reply(40.0, 9_000_000, 90.0), "a slower one");
    assert_eq!((clock.offset_ms(), clock.rtt_ms()), (5000.0, Some(10.0)));

    let stamp = OutputStamp {
        output_s: 2.0,
        time_ms: 100.0,
    };
    let at = |stamp| clock.output_time(5_300_000, stamp, 7.0, 250.0);
    assert_eq!(at(Some(stamp)), 2.2);
    assert_eq!(at(None), 7.05);
    let unstarted = OutputStamp {
        output_s: 0.0,
        time_ms: 0.0,
    };
    assert_eq!(at(Some(unstarted)), 7.05);
}

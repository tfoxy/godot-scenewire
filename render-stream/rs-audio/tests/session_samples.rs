//! A session and the samples it fetches: what a failed load costs, and the conversion that
//! goes on a slice at a wake, both beside a music lane that must not notice.

#[path = "common/session.rs"]
mod common;
#[path = "common/samples.rs"]
mod samples;

use common::{fmod, lane_block, Client, BANK, HASH, RATE};
use render_stream_audio::{End, LaneOutcome, LaneReport, SAMPLE_SLICE_FRAMES};
use samples::wav;
use serde_json::{json, Value};

/// The level of the lane's blocks and of the samples here; a voice beside the music doubles it.
const LEVEL: f32 = 8000.0 / 32768.0;
/// The frames of a lane block, and their length.
const BLOCK: usize = 512;
const BLOCK_MS: f64 = BLOCK as f64 * 1000.0 / RATE as f64;

/// Music on lane 1: a block and its length of audio at a time, so that the session is at work
/// all along. The blocks play after the lane's lead.
#[derive(Default)]
struct Music {
    block: u32,
}

impl Music {
    /// Plays `blocks` blocks and returns the lowest and highest level of the left channel.
    fn play(&mut self, client: &mut Client, blocks: u32) -> (f32, f32) {
        let (mut low, mut high) = (f32::MAX, f32::MIN);
        for _ in 0..blocks {
            client.lane_block(1, 1, self.block);
            self.block += 1;
            let mut out = [0.0f32; 2 * BLOCK];
            client.render.render(&mut out);
            for frame in out.chunks_exact(2) {
                (low, high) = (low.min(frame[0]), high.max(frame[0]));
            }
            client.advance(client.now + BLOCK_MS);
        }
        (low, high)
    }

    /// The music is under way, past its lead.
    fn started(client: &mut Client) -> Self {
        let mut music = Self::default();
        music.play(client, 20);
        music
    }

    /// Nothing but the music sounds, without a gap.
    #[track_caller]
    fn alone(&mut self, client: &mut Client, blocks: u32) {
        assert_heard(self.play(client, blocks), 1.0);
    }

    /// One voice sounds beside it, and no more.
    #[track_caller]
    fn and_a_voice(&mut self, client: &mut Client) {
        self.play(client, 4);
        assert_heard(self.play(client, 20), 2.0);
    }
}

#[track_caller]
fn assert_heard((low, high): (f32, f32), levels: f32) {
    let want = LEVEL * levels;
    assert!(
        (low - want).abs() < 1e-3 && (high - want).abs() < 1e-3,
        "heard {low} to {high}, not {want}"
    );
}

fn hash(n: u8) -> String {
    format!("{n:02x}{}", &HASH[2..])
}

/// Registers sample `id`, a forward loop over all of its asset [`hash`] of `id`.
fn register(client: &mut Client, id: u8, store: bool) {
    client.event(
        "sample",
        json!({"id": id, "variants": [{"codec": "wav", "hash": hash(id), "bytes": 4044}],
            "channels": 2, "rate": 48000, "length_ms": 100.0,
            "loop": {"mode": "forward", "begin": 0, "end": 0}, "store": store}),
    );
}

fn start(client: &mut Client, voice: u32, sample: u8) {
    client.event(
        "start",
        json!({"voice": voice, "sample": sample, "bus": 0, "offset_s": 0, "pitch": 1,
            "volumes": [1, 1, 0, 0, 0, 0, 0, 0]}),
    );
}

fn stop(client: &mut Client, voice: u32) {
    client.event("stop", json!({"voice": voice, "reason": "stop"}));
}

/// A short asset at the output rate.
fn tone() -> Vec<u8> {
    wav(RATE, 2, &[8000; 2000])
}

/// `seconds` of stereo at 44100 Hz, which is `seconds * 48000` frames of output.
fn long(seconds: usize) -> Vec<u8> {
    wav(44_100, 2, &vec![8000; seconds * 44_100 * 2])
}

fn slices(seconds: usize) -> usize {
    (seconds * RATE as usize).div_ceil(SAMPLE_SLICE_FRAMES)
}

/// The bytes of `seconds` of stereo output.
fn held(seconds: usize) -> usize {
    seconds * RATE as usize * 4
}

/// (samples given up, fetches failed, voices silent)
fn counted(client: &Client) -> (u64, u64, u64) {
    let counters = client.session.counters();
    (
        counters.samples_unplayable,
        counters.sample_fetches_failed,
        counters.sample_voices_silent,
    )
}

#[test]
fn a_sample_that_is_not_to_be_had_stays_silent_and_the_music_goes_on() {
    let mut not_riff = tone();
    not_riff[0] = b'X';
    let mut too_slow = tone();
    too_slow[24..28].copy_from_slice(&2999u32.to_le_bytes());
    let cut = tone()[..100].to_vec();
    for (status, coding, body) in [
        (200, 0, not_riff),
        (200, 0, too_slow),
        (200, 0, cut),
        (200, 0, Vec::new()),
        (200, 1, tone()),
        (400, 0, Vec::new()),
        (401, 0, Vec::new()),
        (404, 0, Vec::new()),
        (403, 0, Vec::new()),
        (500, 0, tone()),
    ] {
        let case = format!("{status} coding {coding}, {} bytes", body.len());
        let mut client = Client::started();
        let mut music = Music::started(&mut client);
        register(&mut client, 1, true);
        start(&mut client, 1, 1);
        music.alone(&mut client, 5);
        client.reply(0, status, coding, &body);
        assert_eq!(counted(&client), (1, 0, 1), "{case}");
        music.alone(&mut client, 5);
        // Neither a later voice nor a new registration asks again.
        client.advance(client.now + 2000.0);
        register(&mut client, 1, true);
        start(&mut client, 2, 1);
        stop(&mut client, 1);
        stop(&mut client, 2);
        music.alone(&mut client, 10);
        assert_eq!(client.wire.gets.len(), 1, "{case}");
        assert_eq!(counted(&client), (1, 0, 2), "{case}");
        assert_eq!(client.session.sample_bytes(), 0, "{case}");
        client.assert_open();
    }
}

#[test]
fn a_loop_the_sample_cannot_hold_costs_its_voice_alone() {
    let mut client = Client::started();
    let mut music = Music::started(&mut client);
    client.event(
        "sample",
        json!({"id": 1, "variants": [{"codec": "wav", "hash": hash(1), "bytes": 4044}],
            "channels": 2, "rate": 48000, "length_ms": 100.0,
            "loop": {"mode": "forward", "begin": 900, "end": 10}, "store": true}),
    );
    start(&mut client, 1, 1);
    client.answer(0, 200, &tone());
    assert_eq!(counted(&client), (0, 0, 1));
    // The same asset under a registration it can hold.
    client.event(
        "sample",
        json!({"id": 2, "variants": [{"codec": "wav", "hash": hash(1), "bytes": 4044}],
            "channels": 2, "rate": 48000, "length_ms": 100.0,
            "loop": {"mode": "forward", "begin": 0, "end": 0}, "store": true}),
    );
    start(&mut client, 2, 2);
    music.and_a_voice(&mut client);
    client.assert_open();
}

/// The try after a passing failure: the sample's next voice, a second or more later.
#[track_caller]
fn asks_again_at_a_later_voice(client: &mut Client, music: &mut Music, failed_at_ms: f64) {
    // A voice before then is silent at once; it neither asks nor waits.
    client.advance(failed_at_ms + 999.0);
    start(client, 2, 1);
    assert_eq!(client.wire.gets.len(), 1);
    assert_eq!(counted(client), (0, 1, 2));
    client.advance(failed_at_ms + 1000.0);
    // Neither time nor a registration asks.
    register(client, 1, true);
    assert_eq!(client.wire.gets.len(), 1);
    start(client, 3, 1);
    assert_eq!(client.wire.gets.len(), 2);
    music.alone(client, 10);
    client.answer(1, 200, &tone());
    // The two silent voices stay silent.
    music.and_a_voice(client);
    stop(client, 1);
    stop(client, 2);
    music.and_a_voice(client);
    stop(client, 3);
    // Its commands keep their distance from its start, which the fetch put late.
    music.play(client, 30);
    music.alone(client, 10);
    assert_eq!(counted(client), (0, 1, 2));
    client.assert_open();
}

#[test]
fn a_503_silences_the_voice_and_a_later_one_asks_again() {
    let mut client = Client::started();
    let mut music = Music::started(&mut client);
    register(&mut client, 1, true);
    start(&mut client, 1, 1);
    music.alone(&mut client, 5);
    client.reply(0, 503, 0, &[]);
    assert_eq!(counted(&client), (0, 1, 1));
    let failed_at_ms = client.now;
    music.alone(&mut client, 5);
    asks_again_at_a_later_voice(&mut client, &mut music, failed_at_ms);
}

#[test]
fn a_request_with_no_reply_silences_the_voice_once_the_connection_has_had_its_say() {
    let mut client = Client::started();
    let mut music = Music::started(&mut client);
    register(&mut client, 1, true);
    start(&mut client, 1, 1);
    client.no_reply(0);
    let lost_at_ms = client.now;
    client.advance(lost_at_ms + 499.0);
    assert_eq!(counted(&client), (0, 0, 0));
    client.advance(lost_at_ms + 500.0);
    assert_eq!(counted(&client), (0, 1, 1));
    music.alone(&mut client, 5);
    asks_again_at_a_later_voice(&mut client, &mut music, lost_at_ms + 500.0);
}

/// A request that gets no reply because the connection is going is that close's business.
#[test]
fn a_request_with_no_reply_is_not_counted_when_the_connection_ends() {
    let mut client = Client::started();
    register(&mut client, 1, true);
    client.no_reply(0);
    client.advance(client.now + 100.0);
    let info = client.closed(End::Closed {
        code: 1006,
        reason: "connection lost",
    });
    assert!(info.reconnect_ms.is_some());
    client.advance(client.now + 1000.0);
    assert_eq!(counted(&client), (0, 0, 0));
}

#[test]
fn a_new_connection_asks_for_a_sample_the_last_one_gave_up() {
    let mut client = Client::started();
    register(&mut client, 1, true);
    client.reply(0, 404, 0, &[]);
    client.closed(End::NoAnswer);
    client.start();
    register(&mut client, 1, true);
    start(&mut client, 1, 1);
    assert_eq!(client.wire.gets.len(), 2);
}

#[test]
fn a_voice_waits_for_the_last_slice_of_its_sample() {
    let mut client = Client::started();
    let mut music = Music::started(&mut client);
    register(&mut client, 1, true);
    start(&mut client, 1, 1);
    client.reply(0, 200, 0, &long(1));
    for slice in 0..slices(1) {
        // The next wake is wanted at once while work is left, and nothing is held or heard.
        assert_eq!(client.wake, Some(client.now), "slice {slice}");
        assert_eq!(client.session.sample_bytes(), 0);
        client.wake_now();
    }
    assert_eq!(client.session.sample_bytes(), held(1));
    assert!(client.wake > Some(client.now), "no work is left");
    music.and_a_voice(&mut client);
    client.assert_open();
}

#[test]
fn a_lane_block_between_slices_is_not_held_back() {
    let mut client = Client::started();
    register(&mut client, 1, true);
    start(&mut client, 1, 1);
    client.reply(0, 200, 0, &long(2));
    client.wake_now();
    // Handled between two slices, the block is with the mixer at once and plays on time.
    let block = lane_block(1, 1, 0, client.now);
    client.wake = client
        .session
        .lane_block(&mut client.wire, client.now, 1, &block);
    assert_eq!(client.wake, Some(client.now));
    assert!(client.play(100), "the block plays while the sample waits");
    assert_eq!(client.session.sample_bytes(), 0);
    let mut reports = Vec::new();
    client.session.lane_reports(&mut reports);
    let played = LaneReport {
        lane: 1,
        epoch: 1,
        block: 0,
        outcome: LaneOutcome::Played,
    };
    assert_eq!(reports, [played]);
    // A cue's take goes through between slices too.
    client.cue("event:/between", "oneshot");
    client.take("event:/between", 1, 960);
    assert!(client.play(20));
    assert_eq!(client.session.sample_bytes(), 0);
    client.assert_open();
}

/// Wakes until the samples held are `bytes`, and returns how many wakes that took.
fn wakes_until(client: &mut Client, bytes: usize) -> usize {
    let mut wakes = 0;
    while client.session.sample_bytes() != bytes {
        assert_eq!(client.wake, Some(client.now));
        client.wake_now();
        wakes += 1;
    }
    wakes
}

#[test]
fn samples_convert_as_voices_wait_for_them_and_then_as_they_arrived() {
    let mut client = Client::started();
    for id in 1..=4 {
        register(&mut client, id, true);
    }
    assert_eq!(client.wire.gets.len(), 4);
    // Nothing waits for any of them yet: 1, the first to arrive, is begun.
    for id in [1, 2] {
        client.reply(id - 1, 200, 0, &long(1));
    }
    client.wake_now();
    // Then voices wait, first for 4 and then for 2, while 3 and 4 have yet to arrive.
    start(&mut client, 1, 4);
    start(&mut client, 2, 2);
    assert_eq!(wakes_until(&mut client, held(1)), slices(1), "2 is whole");
    client.reply(2, 200, 0, &long(2));
    client.reply(3, 200, 0, &long(3));
    // 4's voice waited first of those left, though 4 arrived last.
    assert_eq!(wakes_until(&mut client, held(4)), slices(3), "4");
    // Then by arrival: 1 has one slice behind it, and 3 is last.
    assert_eq!(wakes_until(&mut client, held(5)), slices(1) - 1, "1");
    assert_eq!(wakes_until(&mut client, held(7)), slices(2), "3");
    assert!(client.wake > Some(client.now));
    client.assert_open();
}

#[test]
fn a_session_that_ends_drops_a_half_converted_sample() {
    type Ending = fn(&mut Client);
    let endings: [(&str, Ending); 2] = [
        ("the connection is lost", |client| {
            client.closed(End::NoAnswer);
        }),
        ("the host breaks the protocol", |client| {
            client.snapshot(Value::Null, fmod(BANK));
            assert_eq!(client.wake, None);
            client.closed(End::Closed {
                code: 1000,
                reason: "audio-protocol",
            });
        }),
    ];
    for (why, end) in endings {
        let mut client = Client::started();
        register(&mut client, 1, true);
        start(&mut client, 1, 1);
        client.reply(0, 200, 0, &long(2));
        client.wake_now();
        end(&mut client);
        client.wake_now();
        assert_eq!(client.wake, None, "{why}");
        assert_eq!(client.session.sample_bytes(), 0, "{why}");
        assert!(!client.play(100), "{why}");

        client.wire.closes.clear();
        client.start();
        assert!(
            client.wake > Some(client.now),
            "{why}: work of the last connection is left"
        );
        register(&mut client, 1, true);
        start(&mut client, 1, 1);
        assert_eq!(client.wire.gets.len(), 2, "{why}");
        client.answer(1, 200, &long(2));
        assert_eq!(client.session.sample_bytes(), held(2), "{why}");
        assert!(client.play(100), "{why}");
    }

    // The owner ends it.
    let mut client = Client::started();
    register(&mut client, 1, true);
    client.reply(0, 200, 0, &long(2));
    client.wake_now();
    client.session.close(&mut client.wire);
    client.wake_now();
    assert_eq!(client.wake, None);
    assert_eq!(client.session.sample_bytes(), 0);
}

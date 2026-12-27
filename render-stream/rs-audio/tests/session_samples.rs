//! A session and the samples it fetches: what a failed load costs, and the conversion that
//! goes on a slice at a wake, both beside a music lane that must not notice.

#[path = "common/session.rs"]
mod common;
#[path = "common/samples.rs"]
mod samples;

use common::{digest, fmod, lane_block, Client, BANK, RATE};
use render_stream_audio::{
    decode_wav, End, LaneOutcome, LaneReport, NEW_SAMPLE_HOLD_MS, SAMPLE_SLICE_FRAMES,
};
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

/// Registers sample `id`, a forward loop over all of [`tone`].
fn register(client: &mut Client, id: u8, store: bool) {
    register_asset(client, id, store, &tone());
}

/// Registers sample `id`, a forward loop over all of `asset`.
fn register_asset(client: &mut Client, id: u8, store: bool, asset: &[u8]) {
    register_looping(client, id, "forward", store, asset);
}

/// An asset that is no WAV is announced as [`tone`].
fn register_looping(client: &mut Client, id: u8, mode: &str, store: bool, asset: &[u8]) {
    let (of, bytes) = match decode_wav(asset) {
        Ok(_) => (asset.to_vec(), asset.len()),
        Err(_) => (tone(), tone().len()),
    };
    let (channels, rate, length_ms) = samples::described(&of);
    client.event(
        "sample",
        json!({"id": id, "variants": [{"codec": "wav", "hash": digest(asset), "bytes": bytes}],
            "channels": channels, "rate": rate, "length_ms": length_ms,
            "loop": {"mode": mode, "begin": 0, "end": 0}, "store": store}),
    );
}

/// `asset` told apart from its equals by `n`, in a chunk past the samples that nothing reads.
fn tagged(n: u8, mut asset: Vec<u8>) -> Vec<u8> {
    asset.extend_from_slice(b"tag \x02\0\0\0");
    asset.extend_from_slice(&[n, 0]);
    asset
}

/// [`start_at_once`], later than the wait for a new sample's route.
fn start(client: &mut Client, voice: u32, sample: u8) {
    client.now += NEW_SAMPLE_HOLD_MS;
    start_at_once(client, voice, sample);
}

/// Starts a voice with no time passed since what was last sent.
fn start_at_once(client: &mut Client, voice: u32, sample: u8) {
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
        register_asset(&mut client, 1, true, &body);
        start(&mut client, 1, 1);
        music.alone(&mut client, 5);
        client.reply(0, status, coding, &body);
        assert_eq!(counted(&client), (1, 0, 1), "{case}");
        music.alone(&mut client, 5);
        // Neither a later voice nor a new registration asks again.
        client.advance(client.now + 2000.0);
        register_asset(&mut client, 1, true, &body);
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
        json!({"id": 1, "variants": [{"codec": "wav", "hash": digest(&tone()), "bytes": 4044}],
            "channels": 2, "rate": 48000, "length_ms": 100.0,
            "loop": {"mode": "forward", "begin": 900, "end": 10}, "store": true}),
    );
    start(&mut client, 1, 1);
    client.answer(0, 200, &tone());
    assert_eq!(counted(&client), (0, 0, 1));
    // The same asset under a registration it can hold.
    client.event(
        "sample",
        json!({"id": 2, "variants": [{"codec": "wav", "hash": digest(&tone()), "bytes": 4044}],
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
    start_at_once(client, 2, 1);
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
    start(&mut client, 1, 1);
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
    start(&mut client, 1, 1);
    client.reply(0, 404, 0, &[]);
    client.closed(End::NoAnswer);
    client.start();
    register(&mut client, 1, true);
    start(&mut client, 1, 1);
    assert_eq!(client.wire.gets.len(), 2);
}

#[test]
fn a_registration_fetches_nothing_and_a_stored_sample_is_fetched_once() {
    let mut client = Client::started();
    let mut music = Music::started(&mut client);
    register(&mut client, 1, true);
    music.alone(&mut client, 5);
    assert_eq!(client.wire.gets.len(), 0);
    start(&mut client, 1, 1);
    client.answer(0, 200, &tone());
    music.and_a_voice(&mut client);
    stop(&mut client, 1);
    music.play(&mut client, 4);
    start(&mut client, 2, 1);
    music.and_a_voice(&mut client);
    assert_eq!(client.wire.gets.len(), 1);
}

/// A route into Master with `gain` into both front channels.
fn route(gain: u8) -> Value {
    json!({"voice": 1, "buses": [{"bus": 0, "v": [gain, gain, 0, 0, 0, 0, 0, 0]}]})
}

/// A new connection whose snapshot holds voice 1 of sample 1, a loop, its route as loud as
/// the start's volumes say until a `voice-volumes` corrects it.
fn rejoin(client: &mut Client) {
    let asked = client.wire.gets.len();
    client.closed(End::NoAnswer);
    client.open();
    client.ready();
    client.snapshot(
        json!({"buses": [], "voices": [{"voice": 1, "sample": 1, "bus": 0, "offset_s": 0,
            "pitch": 1, "volumes": [1, 1, 0, 0, 0, 0, 0, 0], "position_s": 0.05,
            "paused": false}]}),
        fmod(BANK),
    );
    register(client, 1, true);
    assert_eq!(client.wire.gets.len(), asked);
}

#[test]
fn a_reconnects_voice_corrected_to_silence_asks_for_nothing() {
    let mut client = Client::started();
    rejoin(&mut client);
    client.event("voice-volumes", route(0));
    client.advance(client.now + 1000.0);
    assert_eq!(client.wire.gets.len(), 0);
    // Raised while it still runs.
    client.event("voice-volumes", route(1));
    assert_eq!(client.wire.gets.len(), 1);
}

/// A sample that is stored waits for its route like one that is not.
#[test]
fn a_reconnects_voice_of_a_stored_sample_is_not_heard_before_its_route() {
    for gain in [0, 1] {
        let mut client = Client::started();
        register(&mut client, 1, true);
        start(&mut client, 1, 1);
        client.answer(0, 200, &tone());
        assert!(client.play(100));
        rejoin(&mut client);
        assert!(!client.play(100), "before the route, {gain}");
        client.event("voice-volumes", route(gain));
        client.event("groups", json!({"gains": {}, "snapshot": false}));
        assert_eq!(client.play(100), gain == 1, "after the route, {gain}");
    }
}

/// A snapshot's one-shot has run from where it started in its file, not from the file's start.
#[test]
fn a_snapshots_one_shot_is_as_old_as_it_has_played() {
    for (position_s, asked) in [(0.52, 1), (0.8, 0)] {
        let mut client = Client::started();
        client.closed(End::NoAnswer);
        client.open();
        client.ready();
        client.snapshot(
            json!({"buses": [], "voices": [{"voice": 1, "sample": 1, "bus": 0, "offset_s": 0.5,
                "pitch": 1, "volumes": [0, 0, 0, 0, 0, 0, 0, 0], "position_s": position_s,
                "paused": false}]}),
            fmod(BANK),
        );
        register_looping(&mut client, 1, "disabled", true, &tone());
        client.advance(client.now + 110.0);
        client.event("voice-volumes", route(1));
        assert_eq!(client.wire.gets.len(), asked, "{position_s}");
    }
}

#[test]
fn a_snapshots_voice_asks_100_ms_on() {
    let mut client = Client::started();
    rejoin(&mut client);
    let from_ms = client.now;
    client.advance(from_ms + 99.0);
    assert_eq!(client.wire.gets.len(), 0);
    client.advance(from_ms + 100.0);
    assert_eq!(client.wire.gets.len(), 1);
}

#[test]
fn a_snapshots_voice_asks_at_the_first_other_message_about_sound() {
    let mut client = Client::started();
    rejoin(&mut client);
    // A clock reply says nothing of sound: the routes may still follow it.
    client.text(&json!({"type": "clock", "c": client.now, "h": 0}));
    assert_eq!(client.wire.gets.len(), 0);
    client.event("voice-volumes", route(1));
    assert_eq!(client.wire.gets.len(), 0);
    client.event("groups", json!({"gains": {}, "snapshot": false}));
    assert_eq!(client.wire.gets.len(), 1);
}

#[test]
fn a_volume_raised_from_zero_is_found_without_a_message() {
    let mut client = Client::started();
    let volume = client.session.volume();
    volume.set(0.0);
    register(&mut client, 1, true);
    start(&mut client, 1, 1);
    client.advance(client.now + 500.0);
    assert_eq!(client.wire.gets.len(), 0);
    volume.set(1.0);
    client.advance(client.now + 100.0);
    assert_eq!(client.wire.gets.len(), 1);
}

#[test]
fn a_volume_raised_from_zero_is_found_while_blocks_arrive() {
    let mut client = Client::started();
    let mut music = Music::started(&mut client);
    // Past the first clock probes: each of their wakes would look at the voice too.
    music.play(&mut client, 40);
    assert!(
        client.wake > Some(client.now + 1000.0),
        "another timer is due"
    );
    let volume = client.session.volume();
    volume.set(0.0);
    // A one-shot, which is left out once it began over 250 ms before.
    register_looping(&mut client, 1, "disabled", true, &tone());
    start(&mut client, 1, 1);
    music.play(&mut client, 2);
    volume.set(1.0);
    // A block every 10.7 ms replaces the wake each time.
    music.play(&mut client, 12);
    assert_eq!(client.wire.gets.len(), 1);
}

/// A running voice that a first connection's snapshot leaves out follows it: its `sample`, its
/// `start` and, with the route it really has, its `voice-volumes`.
#[test]
fn a_new_samples_voice_waits_10_ms_for_its_route() {
    for gain in [0, 1] {
        let mut client = Client::started();
        register(&mut client, 1, true);
        start_at_once(&mut client, 1, 1);
        client.event("voice-volumes", route(gain));
        let from_ms = client.now;
        client.advance(from_ms + 9.0);
        assert_eq!(client.wire.gets.len(), 0, "{gain}");
        client.advance(from_ms + 10.0);
        assert_eq!(client.wire.gets.len(), usize::from(gain), "{gain}");
        client.advance(from_ms + 1000.0);
        client.event("voice-volumes", route(1));
        assert_eq!(client.wire.gets.len(), 1, "{gain}");
    }
}

#[test]
fn a_new_samples_voice_asks_at_the_first_message_of_another_kind() {
    for (kind, members) in [
        ("groups", json!({"gains": {}, "snapshot": false})),
        ("stop", json!({"voice": 9, "reason": "stop"})),
    ] {
        let mut client = Client::started();
        register(&mut client, 1, true);
        start_at_once(&mut client, 1, 1);
        client.event("pause", json!({"voice": 1, "paused": false}));
        client.event("pitch", json!({"voice": 1, "pitch": 1}));
        assert_eq!(client.wire.gets.len(), 0, "{kind}");
        client.event(kind, members);
        assert_eq!(client.wire.gets.len(), 1, "{kind}");
    }
}

#[test]
fn a_voice_of_an_older_registration_asks_at_once() {
    let mut client = Client::started();
    register(&mut client, 1, true);
    client.advance(client.now + 11.0);
    start_at_once(&mut client, 1, 1);
    assert_eq!(client.wire.gets.len(), 1);
}

/// Registers sample 1, a loop, as the MP3 `mp3` with the WAV `of` beside it.
fn register_mp3(client: &mut Client, mp3: &[u8], of: &[u8]) {
    let (channels, rate, length_ms) = samples::described(of);
    client.event(
        "sample",
        json!({"id": 1, "variants": [
                {"codec": "mp3", "hash": digest(mp3), "bytes": mp3.len()},
                {"codec": "wav", "hash": digest(of), "bytes": of.len()}],
            "channels": channels, "rate": rate, "length_ms": length_ms,
            "loop": {"mode": "forward", "begin": 0, "end": 0}, "store": true}),
    );
}

/// What silences the voice whose MP3 is on its way.
#[derive(Debug, Clone, Copy, PartialEq)]
enum Silenced {
    Volume,
    Route,
    VolumeThenStopped,
}

#[test]
fn a_silent_voice_does_not_fetch_the_wav_fallback() {
    let broken = [0; 400];
    // A second of which the second half is heard.
    let half = [vec![0; RATE as usize], vec![8000; RATE as usize]].concat();
    let of = wav(RATE, 2, &half);
    for how in [
        Silenced::Volume,
        Silenced::Route,
        Silenced::VolumeThenStopped,
    ] {
        let mut client = Client::started();
        let volume = client.session.volume();
        register_mp3(&mut client, &broken, &of);
        start(&mut client, 1, 1);
        let started_ms = client.now;
        assert_eq!(client.wire.gets.len(), 1, "{how:?}");
        match how {
            Silenced::Route => client.event("voice-volumes", route(0)),
            _ => volume.set(0.0),
        }
        if how == Silenced::VolumeThenStopped {
            stop(&mut client, 1);
        }
        client.answer(0, 200, &broken);
        // Raised 0.6 s into the loop, in the half that is heard.
        client.advance(started_ms + 600.0);
        assert_eq!(client.wire.gets.len(), 1, "{how:?}");
        match how {
            Silenced::Route => client.event("voice-volumes", route(1)),
            _ => volume.set(1.0),
        }
        client.advance(client.now + 100.0);
        if how == Silenced::VolumeThenStopped {
            assert_eq!(client.wire.gets.len(), 1, "{how:?}");
            continue;
        }
        assert_eq!(client.wire.gets.len(), 2, "{how:?}");
        client.answer(1, 200, &of);
        assert!(client.play(100), "not at its position, {how:?}");
    }
}

/// The volume is looked at every 100 ms, and once more before a one-shot is too old.
#[test]
fn a_one_shot_made_audible_within_250_ms_is_fetched() {
    for (raised_ms, asked) in [(220.0, 1), (240.0, 1), (260.0, 0)] {
        let mut client = Client::started();
        let volume = client.session.volume();
        register_looping(&mut client, 1, "disabled", true, &tone());
        client.advance(1000.0);
        volume.set(0.0);
        start_at_once(&mut client, 1, 1);
        client.advance(1000.0 + raised_ms);
        volume.set(1.0);
        client.advance(1500.0);
        assert_eq!(client.wire.gets.len(), asked, "{raised_ms}");
    }
}

#[test]
fn a_voice_waits_for_the_last_slice_of_its_sample() {
    let mut client = Client::started();
    let mut music = Music::started(&mut client);
    register_asset(&mut client, 1, true, &long(1));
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
    register_asset(&mut client, 1, true, &long(2));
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
fn samples_convert_in_the_order_their_voices_wait_for_them() {
    let mut client = Client::started();
    let asset = |id| tagged(id, long([1, 1, 2, 3][usize::from(id) - 1]));
    // Voices wait for 4, 2, 1 and 3, and so are the requests made.
    // A backward loop reads the far end first, so its voice waits for the whole sample.
    for (voice, id) in [(1, 4), (2, 2), (3, 1), (4, 3)] {
        register_looping(&mut client, id, "backward", true, &asset(id));
        start(&mut client, voice, id);
    }
    assert_eq!(client.wire.gets.len(), 4);
    // 1 arrives alone and is begun.
    client.reply(2, 200, 0, &asset(1));
    client.wake_now();
    // 2's voice waited before 1's.
    client.reply(1, 200, 0, &asset(2));
    assert_eq!(wakes_until(&mut client, held(1)), slices(1), "2 is whole");
    client.reply(3, 200, 0, &asset(3));
    client.reply(0, 200, 0, &asset(4));
    // 4's voice waited first of those left, though 4 arrived last.
    assert_eq!(wakes_until(&mut client, held(4)), slices(3), "4");
    // 1 has one slice behind it, and 3 is last.
    assert_eq!(wakes_until(&mut client, held(5)), slices(1) - 1, "1");
    assert_eq!(wakes_until(&mut client, held(7)), slices(2), "3");
    assert!(client.wake > Some(client.now));
    client.assert_open();
}

/// A voice that plays a sample as it arrives no longer waits for it: of those, the one with
/// the least made of it goes first, so they take turns.
#[test]
fn samples_that_play_as_they_arrive_take_turns() {
    let mut client = Client::started();
    let asset = |id| tagged(id, long(1));
    for id in [1, 2] {
        register_asset(&mut client, id, true, &asset(id));
        start(&mut client, u32::from(id), id);
    }
    client.reply(0, 200, 0, &asset(1));
    client.wake_now();
    client.reply(1, 200, 0, &asset(2));
    // Neither is whole before the other is all but whole.
    let turns = 2 * slices(1) - 2;
    assert_eq!(wakes_until(&mut client, held(1)), turns, "the first");
    assert_eq!(wakes_until(&mut client, held(2)), 1, "the second");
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
        register_asset(&mut client, 1, true, &long(2));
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
        register_asset(&mut client, 1, true, &long(2));
        start(&mut client, 1, 1);
        assert_eq!(client.wire.gets.len(), 2, "{why}");
        client.answer(1, 200, &long(2));
        assert_eq!(client.session.sample_bytes(), held(2), "{why}");
        assert!(client.play(100), "{why}");
    }

    // The owner ends it.
    let mut client = Client::started();
    register_asset(&mut client, 1, true, &long(2));
    start(&mut client, 1, 1);
    client.reply(0, 200, 0, &long(2));
    client.wake_now();
    client.session.close(&mut client.wire);
    client.wake_now();
    assert_eq!(client.wake, None);
    assert_eq!(client.session.sample_bytes(), 0);
}

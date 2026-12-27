//! A session's handshake and timers, its takes and lanes in every order they arrive in, and
//! its samples. The expected behaviour is the web client's
//! (packages/render-stream-client/src/audio/session.ts).

#[path = "common/samples.rs"]
mod samples;
#[path = "common/session.rs"]
mod session;

use render_stream_audio::{
    ConfigError, End, LaneOutcome, Render, Session, SessionConfig, Volume, EARLY_MEDIA_MAX_BYTES,
};
use samples::wav;
use serde_json::{json, Value};
use session::{
    config, digest, fmod, id_of, take_block, Client, BANK, CREDENTIAL, HASH, KEY, OTHER_BANK, RATE,
    VIEW_TOKEN,
};

/// A take long enough to be heard.
const FRAMES: u16 = 2048;

#[test]
fn a_session_can_move_to_another_thread() {
    fn send<T: Send>() {}
    send::<Session>();
    send::<Render>();
    send::<Volume>();
}

#[test]
fn a_configuration_that_cannot_open_is_refused() {
    let refused = |credential: &str, view_token: &str| {
        let config = SessionConfig {
            credential: credential.into(),
            view_token: view_token.into(),
            ..SessionConfig::default()
        };
        Session::new(RATE, config).map(|_| ()).err()
    };
    let same = ConfigError("the credential is the view token");
    assert_eq!(refused(VIEW_TOKEN, VIEW_TOKEN), Some(same));
    assert!(refused("", "").is_some());
    assert!(refused("", VIEW_TOKEN).is_some());
    // A host that wants no view token.
    assert_eq!(refused(CREDENTIAL, ""), None);
    let labelled = SessionConfig {
        client: Some("not a label".into()),
        ..config()
    };
    assert!(Session::new(RATE, labelled).is_err());
}

#[test]
fn the_hello_goes_first_and_nothing_else_before_the_ready() {
    let mut client = Client::new();
    client.open();
    let sent = client.sent();
    assert_eq!(sent.len(), 1);
    assert_eq!(sent[0]["type"], "track-hello");
    assert_eq!(sent[0]["credential"], CREDENTIAL);
    assert_eq!(sent[0]["client"], "test");
    assert_eq!(
        sent[0]["audio"]["sample_codecs"],
        json!(["ogg-vorbis", "mp3", "wav"])
    );
    assert_eq!(sent[0]["audio"].get("credit_bytes"), None);
    assert_eq!(client.wake, Some(10_000.0));
    client.advance(9_999.0);
    assert_eq!(client.sent(), Vec::<Value>::new());
}

/// Handshake, clock probes, keepalive and idle limit with no traffic but the handshake.
#[test]
fn a_silent_session_probes_keeps_alive_and_ends_idle() {
    let mut client = Client::new();
    client.keepalive_ms = 2000;
    client.open();
    client.ready();
    client.sent();
    // The first probe went with the ready's handling, then seven more 50 ms apart.
    let mut at = Vec::new();
    for ms in (0..=400).step_by(10) {
        client.advance(f64::from(ms));
        at.extend(client.sent_of("clock").iter().map(|text| text["c"].clone()));
    }
    let apart: Vec<Value> = (1..8).map(|n| json!(f64::from(n) * 50.0)).collect();
    assert_eq!(at, apart);
    // Then one every 5 s, and an empty keepalive after 2 s with nothing else to send.
    client.advance(2349.0);
    assert_eq!(client.sent(), Vec::<Value>::new());
    client.advance(2350.0);
    assert_eq!(client.sent(), [Value::Null]);
    client.advance(4350.0);
    assert_eq!(client.sent(), [Value::Null]);
    client.advance(5350.0);
    assert_eq!(client.sent(), [json!({"type": "clock", "c": 5350.0})]);
    // Nothing has arrived since the ready.
    client.advance(5999.0);
    client.assert_open();
    client.advance(6000.0);
    client.assert_closing("track-idle");
    let info = client.closed(End::Closed {
        code: 1000,
        reason: "track-idle",
    });
    assert_eq!((info.code, info.reason.as_str()), (1001, "track-idle"));
    assert!(info.opened && info.reconnect_ms.is_some());
}

#[test]
fn a_keepalive_from_the_host_holds_the_idle_limit_off() {
    let mut client = Client::new();
    client.keepalive_ms = 1000;
    client.open();
    client.ready();
    for ms in [2500.0, 5000.0, 7500.0] {
        client.advance(ms);
        client.raw("");
    }
    client.advance(10_000.0);
    client.assert_open();
    client.advance(10_500.0);
    client.assert_closing("track-idle");
}

#[test]
fn a_ready_that_does_not_come_ends_the_session() {
    let mut client = Client::new();
    client.open();
    client.advance(10_000.0);
    client.assert_closing("track-ready-timeout");
    let info = client.closed(End::NoAnswer);
    assert_eq!((info.code, info.opened), (1001, false));
    assert!(info.reconnect_ms.is_some());

    // A refusal whose close never follows gives its own reason.
    client.wire.closes.clear();
    client.open();
    client.text(&json!({"type": "track-error", "reason": "track-unauthorized", "detail": "no"}));
    client.advance(client.now + 10_000.0);
    client.assert_closing("track-unauthorized");
    let info = client.closed(End::NoAnswer);
    assert_eq!(info.detail.as_deref(), Some("no"));
    assert_eq!((info.code, info.reconnect_ms), (1008, None));
}

#[test]
fn the_client_texts_keep_to_the_hosts_rate() {
    let mut client = Client::new();
    client.rate = (2.0, 1.0);
    client.open();
    client.ready();
    client.snapshot(Value::Null, fmod(BANK));
    client.sent();
    // The burst went on the first probe; the rest follow two a second.
    client.advance(499.0);
    assert_eq!(client.sent(), Vec::<Value>::new());
    client.advance(500.0);
    let have = client.sent();
    assert_eq!(have.len(), 1);
    assert_eq!(have[0]["type"], "have");
    client.advance(1000.0);
    assert_eq!(client.sent()[0]["type"], "lanes");
    client.advance(1500.0);
    // A clock's `c` is when it is sent.
    assert_eq!(client.sent(), [json!({"type": "clock", "c": 1500.0})]);
}

#[test]
fn the_snapshot_is_followed_by_have_and_lanes() {
    let mut client = Client::new();
    client.open();
    client.ready();
    client.sent();
    client.snapshot(
        Value::Null,
        json!({"bankset": BANK, "groups": {"SFX": 0}, "lanes": []}),
    );
    assert_eq!(
        client.sent(),
        [
            json!({"type": "have", "bankset": BANK, "key_ids": [], "reset": true}),
            json!({"type": "lanes", "ids": [1]}),
        ]
    );
    // A group that can be heard again is wanted again, and only a change is said.
    client.event("groups", json!({"gains": {"SFX": 0.5}, "snapshot": false}));
    assert_eq!(client.sent(), [json!({"type": "lanes", "ids": [1, 2]})]);
    client.event(
        "groups",
        json!({"gains": {"Music": 0.5}, "snapshot": false}),
    );
    assert_eq!(client.sent(), Vec::<Value>::new());
    client.event("groups", json!({"gains": {"Music": 0}, "snapshot": true}));
    assert_eq!(client.sent(), [json!({"type": "lanes", "ids": [2]})]);
    client.event("groups", json!({"gains": {"Music": 0}, "snapshot": false}));
    client.event("groups", json!({"gains": {"SFX": 0}, "snapshot": false}));
    assert_eq!(client.sent(), [json!({"type": "lanes", "ids": []})]);
}

#[test]
fn a_clock_reply_moves_the_lanes_timing() {
    // The host says its clock is 20 ms further on than the ready put it: blocks are due
    // that much sooner.
    for (ahead_ms, outcome) in [(0.0, LaneOutcome::Played), (200.0, LaneOutcome::Late)] {
        let mut client = Client::started();
        client.now = 10.0;
        let h = ((5.0 + 1000.0 + ahead_ms) * 1000.0) as u64;
        client.text(&json!({"type": "clock", "c": 0.0, "h": h}));
        client.lane_block(1, 1, 0);
        client.play(400);
        assert_eq!(reports(&mut client), [(1, 1, 0, outcome)], "{ahead_ms}");
    }
}

fn reports(client: &mut Client) -> Vec<(u8, u32, u32, LaneOutcome)> {
    let mut out = Vec::new();
    client.session.lane_reports(&mut out);
    out.iter()
        .map(|r| (r.lane, r.epoch, r.block, r.outcome))
        .collect()
}

#[test]
fn a_cue_before_the_take_starts_and_one_after_both_play() {
    let mut client = Client::started();
    client.cue(KEY, "oneshot");
    client.take_start(KEY, 3, u32::from(FRAMES));
    client.take_block(KEY, 3, 0, FRAMES, true);
    assert!(client.play(100), "the cue's voice plays the blocks");
    assert!(!client.play(100));
    client.take_ready(KEY, 3);
    assert!(!client.play(100), "and only once");

    let mut client = Client::started();
    client.take_start(KEY, 3, u32::from(FRAMES));
    client.cue(KEY, "oneshot");
    client.take_block(KEY, 3, 0, FRAMES, true);
    assert!(!client.play(100), "it waits for the whole take");
    client.take_ready(KEY, 3);
    assert!(client.play(100));
}

/// A take's blocks come on a stream of their own, in no order with the texts.
#[test]
fn a_block_before_or_after_the_snapshot_and_the_take_start_plays() {
    for blocks_after in 0..3 {
        let mut client = Client::new();
        client.open();
        client.ready();
        for step in 0..3 {
            if step == blocks_after {
                client.take_block(KEY, 3, 0, 1024, false);
                client.take_block(KEY, 3, 1, 1024, true);
            }
            match step {
                0 => client.snapshot(Value::Null, fmod(BANK)),
                1 => {
                    client.cue(KEY, "oneshot");
                    client.take_start(KEY, 3, u32::from(FRAMES));
                }
                _ => {}
            }
        }
        client.sent();
        assert!(client.play(100), "blocks after step {blocks_after}");
        client.take_ready(KEY, 3);
        assert_eq!(listed(&mut client), [id_of(KEY).to_string()]);
        client.assert_open();
    }
}

#[test]
fn a_take_ready_before_or_after_the_last_block_finishes_the_take() {
    for ready_first in [true, false] {
        let mut client = Client::started();
        client.sent();
        client.take_start(KEY, 3, u32::from(FRAMES));
        client.take_block(KEY, 3, 0, 1024, false);
        if ready_first {
            client.take_ready(KEY, 3);
            assert_eq!(listed(&mut client), Vec::<String>::new());
        }
        client.take_block(KEY, 3, 1, 1024, true);
        client.wake = client
            .session
            .take_end(&mut client.wire, client.now, id_of(KEY).0);
        if !ready_first {
            client.take_ready(KEY, 3);
        }
        assert_eq!(
            listed(&mut client),
            [id_of(KEY).to_string()],
            "{ready_first}"
        );
        client.cue(KEY, "oneshot");
        assert!(client.play(100), "a held take plays at once");
        client.assert_open();
    }
}

/// The ids listed by the `have` texts sent since the last look.
fn listed(client: &mut Client) -> Vec<String> {
    client
        .sent_of("have")
        .iter()
        .flat_map(|have| have["key_ids"].as_array().expect("key_ids").clone())
        .map(|id| id.as_str().expect("id").to_owned())
        .collect()
}

#[test]
fn an_unavailable_take_is_dropped_on_either_side_of_its_reset() {
    for reset_first in [true, false] {
        let mut client = Client::started();
        client.sent();
        client.cue(KEY, "oneshot");
        client.take_start(KEY, 3, u32::from(FRAMES));
        client.take_block(KEY, 3, 0, 1024, false);
        if reset_first {
            client.abandon(KEY);
            client.take_unavailable(KEY);
        } else {
            client.take_unavailable(KEY);
            client.abandon(KEY);
        }
        // What was on its way, and a late ready, mean nothing now.
        client.take_block(KEY, 3, 1, 1024, true);
        client.take_ready(KEY, 3);
        client.assert_open();
        assert_eq!(listed(&mut client), Vec::<String>::new());
        // The key can be sent again.
        client.play(200);
        client.cue(KEY, "oneshot");
        client.take(KEY, 4, FRAMES);
        assert!(client.play(100), "reset first: {reset_first}");
        assert_eq!(listed(&mut client), [id_of(KEY).to_string()]);
    }
}

/// The milliseconds of the next `ms` in which anything is heard.
fn heard_ms(client: &mut Client, ms: u32) -> u32 {
    (0..ms).map(|_| u32::from(client.play(1))).sum()
}

/// The host resets a take as it sends `take-unavailable`, on a stream of its own, so the reset
/// may also arrive after the texts that send the key again.
#[test]
fn a_reset_that_trails_the_next_takes_start_leaves_it_alone() {
    let mut client = Client::started();
    client.sent();
    client.cue(KEY, "oneshot");
    client.take_start(KEY, 3, 2048);
    client.take_block(KEY, 3, 0, 1024, false);
    client.take_unavailable(KEY);
    assert!(client.play(100), "what had arrived plays out");
    client.cue(KEY, "oneshot");
    client.take_start(KEY, 4, 2048);
    client.abandon(KEY);
    client.take_block(KEY, 4, 0, 2048, true);
    client.take_ready(KEY, 4);
    // 2048 frames are 42.7 ms.
    assert!((42..=44).contains(&heard_ms(&mut client, 100)));
    assert_eq!(listed(&mut client), [id_of(KEY).to_string()]);
    client.assert_open();
}

/// The next take's blocks may overtake every text that leads up to it.
#[test]
fn a_late_take_unavailable_leaves_the_next_takes_early_blocks() {
    for early in [1, 2] {
        let mut client = Client::started();
        client.sent();
        client.cue(KEY, "oneshot");
        client.take_start(KEY, 3, 2048);
        client.take_block(KEY, 3, 0, 1024, false);
        client.abandon(KEY);
        assert!(client.play(100), "what had arrived plays out");
        client.take_block(KEY, 4, 0, 1024, false);
        if early == 2 {
            client.take_block(KEY, 4, 1, 1024, true);
        }
        client.take_unavailable(KEY);
        client.cue(KEY, "oneshot");
        client.take_start(KEY, 4, 2048);
        if early == 1 {
            client.take_block(KEY, 4, 1, 1024, true);
        }
        client.take_ready(KEY, 4);
        client.assert_open();
        assert!(
            (42..=44).contains(&heard_ms(&mut client, 100)),
            "early: {early}"
        );
        assert_eq!(listed(&mut client), [id_of(KEY).to_string()]);
    }
}

#[test]
fn a_reset_before_the_take_start_keeps_what_had_arrived() {
    for reset_first in [true, false] {
        let mut client = Client::started();
        client.cue(KEY, "oneshot");
        client.take_block(KEY, 3, 0, 1024, false);
        if reset_first {
            client.abandon(KEY);
            client.take_start(KEY, 3, u32::from(FRAMES));
        } else {
            client.take_start(KEY, 3, u32::from(FRAMES));
            client.abandon(KEY);
        }
        client.take_unavailable(KEY);
        // The voice that has the block plays it out, whichever came first.
        assert!(client.play(100), "reset first: {reset_first}");
        client.assert_open();
    }
}

#[test]
fn a_lane_block_before_or_after_the_snapshot_plays() {
    for early in [true, false] {
        let mut client = Client::new();
        client.open();
        client.ready();
        if early {
            client.lane_block(1, 1, 0);
        }
        client.snapshot(Value::Null, fmod(BANK));
        if !early {
            client.lane_block(1, 1, 0);
        }
        assert!(client.play(200), "early: {early}");
        assert_eq!(reports(&mut client), [(1, 1, 0, LaneOutcome::Played)]);
        client.assert_open();
    }
}

#[test]
fn a_lane_that_is_not_wanted_drops_its_blocks() {
    let mut client = Client::started();
    client.event("groups", json!({"gains": {"Music": 0}, "snapshot": false}));
    client.lane_block(1, 1, 0);
    assert!(!client.play(200));
    assert_eq!(reports(&mut client), [(1, 1, 0, LaneOutcome::Dropped)]);
}

/// The host turning a lane off stops what waits of it.
#[test]
fn a_lane_the_host_turns_off_stops() {
    let mut client = Client::started();
    client.lane_block(1, 1, 0);
    client.event(
        "lanes",
        json!({"lanes": [{"id": 1, "name": "music", "group": "Music", "state": "off"}]}),
    );
    assert!(!client.play(200));
    assert_eq!(reports(&mut client), [(1, 1, 0, LaneOutcome::Dropped)]);
}

#[test]
fn a_new_snapshot_lists_the_takes_in_messages_of_a_hundred() {
    let mut client = Client::started();
    let keys: Vec<String> = (0..150).map(|n| format!("event:/take/{n}")).collect();
    for (n, key) in keys.iter().enumerate() {
        client.take(key, n as u32 + 1, 8);
    }
    client.play(10);
    client.closed(End::Closed {
        code: 1001,
        reason: "audio-stalled",
    });
    client.sent();
    client.start();
    let have = client.sent_of("have");
    assert_eq!(have.len(), 2);
    let ids = |at: usize| have[at]["key_ids"].as_array().expect("ids").len();
    assert_eq!((ids(0), &have[0]["reset"]), (100, &json!(true)));
    assert_eq!((ids(1), &have[1]["reset"]), (50, &json!(false)));
    // A held take plays with no take-start.
    client.cue(&keys[7], "oneshot");
    assert!(client.play(100));

    // Another bank set keeps none of them.
    client.closed(End::Closed {
        code: 1001,
        reason: "audio-stalled",
    });
    client.sent();
    client.open();
    client.ready();
    client.snapshot(Value::Null, fmod(OTHER_BANK));
    assert_eq!(
        client.sent_of("have"),
        [json!({"type": "have", "bankset": OTHER_BANK, "key_ids": [], "reset": true})]
    );
}

#[test]
fn a_take_there_is_no_room_for_plays_is_not_listed_and_comes_again() {
    let mut client = Client::new();
    // Every take's `have` goes out at once.
    client.rate = (1e9, 1e9);
    client.start();
    for n in 0..4096u32 {
        client.take(&format!("event:/take/{n}"), n + 1, 1);
    }
    client.play(10);
    client.sent();
    for stream in [5000, 5001] {
        // The first cue's take is not kept, so the next cue waits for the host again.
        client.cue(KEY, "oneshot");
        assert!(!client.play(20), "nothing held for stream {stream}");
        client.take(KEY, stream, FRAMES);
        assert!(client.play(100), "stream {stream}");
        assert_eq!(listed(&mut client), Vec::<String>::new());
    }
    assert_eq!(client.session.counters().takes_not_kept, 2);
    client.assert_open();
}

fn sample_text(client: &mut Client, id: u32, store: bool) {
    client.event(
        "sample",
        json!({"id": id, "variants": [{"codec": "wav", "hash": digest(&tone()), "bytes": 4044}],
            "channels": 2, "rate": 48000, "length_ms": 100.0,
            "loop": {"mode": "forward", "begin": 0, "end": 0}, "store": store}),
    );
}

/// [`sample_text`], and then later than the wait for a new sample's route.
fn sample_ahead(client: &mut Client, id: u32, store: bool) {
    sample_text(client, id, store);
    client.now += render_stream_audio::NEW_SAMPLE_HOLD_MS;
}

fn voice(voice: u32) -> Value {
    json!({"voice": voice, "sample": 1, "bus": 0, "offset_s": 0, "pitch": 1,
        "volumes": [1, 1, 0, 0, 0, 0, 0, 0]})
}

fn tone() -> Vec<u8> {
    wav(48_000, 2, &[8000; 2000])
}

#[test]
fn a_snapshot_with_voices_playing_fetches_their_samples_and_starts_them() {
    let mut client = Client::new();
    client.open();
    client.ready();
    let mut playing = voice(1);
    playing["position_s"] = json!(0.005);
    playing["paused"] = json!(false);
    client.snapshot(json!({"buses": [], "voices": [playing]}), Value::Null);
    // The snapshot names its samples before registering them.
    assert_eq!(client.wire.gets, []);
    sample_text(&mut client, 1, true);
    // And its routes may still follow.
    assert_eq!(client.wire.gets, []);
    client.advance(client.now + 100.0);
    let get = (
        1,
        format!("/resources/sha256/{}", digest(&tone())),
        VIEW_TOKEN.to_owned(),
    );
    assert_eq!(client.wire.gets, [get]);
    assert!(!client.play(20), "nothing to play yet");
    client.answer(0, 200, &tone());
    assert!(client.play(100));
    client.event("stop", json!({"voice": 1, "reason": "stop"}));
    // A command keeps its distance from the start, which came 100 ms late.
    client.play(120);
    assert!(!client.play(20));
    client.assert_open();
}

#[test]
fn a_voice_stopped_before_its_sample_arrives_is_not_heard_past_the_stop() {
    for answer_first in [true, false] {
        let mut client = Client::started();
        sample_ahead(&mut client, 1, true);
        client.event("start", voice(1));
        if answer_first {
            client.answer(0, 200, &tone());
            client.event("stop", json!({"voice": 1, "reason": "stop"}));
        } else {
            client.event("stop", json!({"voice": 1, "reason": "stop"}));
            client.answer(0, 200, &tone());
        }
        client.play(20);
        assert!(!client.play(100), "answer first: {answer_first}");
        client.assert_open();
    }
}

#[test]
fn a_sample_not_to_be_stored_goes_after_its_last_voice() {
    let mut client = Client::started();
    sample_ahead(&mut client, 1, false);
    assert_eq!(client.wire.gets, [], "it loads only for a voice");
    client.event("start", voice(1));
    client.event("start", voice(2));
    client.answer(0, 200, &tone());
    assert!(client.play(50));
    let held = client.session.sample_bytes();
    assert!(held > 0);
    client.event("stop", json!({"voice": 1, "reason": "stop"}));
    client.play(50);
    client.wake_now();
    assert_eq!(
        client.session.sample_bytes(),
        held,
        "a voice still plays it"
    );
    client.event("stop", json!({"voice": 2, "reason": "stop"}));
    client.play(50);
    client.wake_now();
    assert_eq!(client.session.sample_bytes(), 0);
    client.assert_open();
}

#[test]
fn an_answer_nothing_waits_for_is_ignored() {
    let mut client = Client::started();
    sample_ahead(&mut client, 1, true);
    client.event("start", voice(1));
    client.closed(End::NoAnswer);
    client.start();
    client.answer(0, 404, &[]);
    client.assert_open();
}

#[test]
fn what_breaks_the_protocol_ends_the_session() {
    type Break = fn(&mut Client);
    let cases: [(&str, Break); 9] = [
        ("an event before the snapshot", |client| {
            client.event("groups", json!({"gains": {}, "snapshot": true}));
        }),
        ("a second snapshot", |client| {
            client.snapshot(Value::Null, Value::Null);
            client.snapshot(Value::Null, Value::Null);
        }),
        ("a text that is not one", |client| client.raw("{}")),
        ("a take of another bank set", |client| {
            client.snapshot(Value::Null, fmod(OTHER_BANK));
            client.take_start(KEY, 1, 8);
        }),
        ("a cue with no bank set", |client| {
            client.snapshot(Value::Null, Value::Null);
            client.cue(KEY, "oneshot");
        }),
        ("a take-ready of no take", |client| {
            client.snapshot(Value::Null, fmod(BANK));
            client.take_ready(KEY, 1);
        }),
        ("a block that is not one", |client| {
            client.snapshot(Value::Null, fmod(BANK));
            client.wake = client
                .session
                .lane_block(&mut client.wire, client.now, 1, &[0; 48]);
        }),
        ("a take block on a lane's stream", |client| {
            client.snapshot(Value::Null, fmod(BANK));
            let block = take_block(1, 0, 8, true);
            client.wake = client
                .session
                .lane_block(&mut client.wire, client.now, 1, &block);
        }),
        ("a sample variant of no sample", |client| {
            client.snapshot(Value::Null, fmod(BANK));
            client.event(
                "sample-variant",
                json!({"id": 9, "codec": "wav", "hash": HASH, "bytes": 1}),
            );
        }),
    ];
    for (what, break_it) in cases {
        let mut client = Client::new();
        client.open();
        client.ready();
        break_it(&mut client);
        assert_eq!(
            client.wire.closes,
            [(1000, "audio-protocol".to_owned())],
            "{what}"
        );
        // Nothing more is taken once the close is asked for.
        client.sent();
        client.take_block(KEY, 1, 0, 8, true);
        client.raw("{}");
        assert_eq!(client.wire.closes.len(), 1, "{what}");
        assert_eq!(client.sent(), Vec::<Value>::new(), "{what}");
    }
}

#[test]
fn early_media_past_four_megabytes_ends_the_session() {
    assert_eq!(EARLY_MEDIA_MAX_BYTES, 4 << 20);
    let block = take_block(1, 0, 2048, false);
    let fits = (4 << 20) / block.len();
    for extra in [0, 1] {
        let mut client = Client::started();
        for _ in 0..fits + extra {
            client.wake =
                client
                    .session
                    .take_block(&mut client.wire, client.now, id_of(KEY).0, &block);
        }
        assert_eq!(client.wire.closes.len(), extra);
    }
    // What a take-start takes up stops counting.
    let mut client = Client::started();
    for round in 0..3u32 {
        let key = format!("event:/early/{round}");
        let frames = 2048 * (fits as u32 / 2);
        for index in 0..fits as u32 / 2 {
            client.take_block(&key, round + 1, index, 2048, index + 1 == fits as u32 / 2);
        }
        client.take_start(&key, round + 1, frames);
    }
    client.assert_open();
}

/// The host's token bucket over the client's texts, full at `track-ready`: it closes the
/// track on a text that finds less than one token.
struct Bucket {
    tokens: f64,
    at_ms: f64,
    keepalives: u32,
}

impl Bucket {
    const PER_MS: f64 = 2.0 / 1000.0;
    const BURST: f64 = 4.0;

    fn take_what_was_sent(&mut self, client: &mut Client) {
        for text in std::mem::take(&mut client.wire.sent) {
            let refill = (client.now - self.at_ms) * Self::PER_MS;
            self.tokens = (self.tokens + refill).min(Self::BURST);
            self.at_ms = client.now;
            assert!(
                self.tokens >= 1.0 - 1e-9,
                "a send at {} ms finds {} of a token",
                client.now,
                self.tokens
            );
            self.tokens -= 1.0;
            self.keepalives += u32::from(text.is_empty());
        }
    }
}

#[test]
fn the_keepalive_keeps_to_the_hosts_rate() {
    let mut client = Client::new();
    client.rate = (2.0, Bucket::BURST);
    client.keepalive_ms = 300;
    client.open();
    // The hello is not counted: the bucket starts with the ready.
    client.wire.sent.clear();
    let mut bucket = Bucket {
        tokens: Bucket::BURST,
        at_ms: client.now,
        keepalives: 0,
    };
    client.ready();
    bucket.take_what_was_sent(&mut client);
    client.snapshot(Value::Null, fmod(BANK));
    bucket.take_what_was_sent(&mut client);
    // The first three seconds go to the clock probes; keepalives follow them.
    let mut host_next_ms = 300.0;
    while client.now < 6000.0 {
        let wake = client.wake.expect("a wake");
        assert!(wake > client.now, "a wake at {wake}, now {}", client.now);
        if wake <= host_next_ms {
            client.now = wake;
            client.wake_now();
        } else {
            client.now = host_next_ms;
            host_next_ms += 300.0;
            client.raw("");
        }
        bucket.take_what_was_sent(&mut client);
    }
    assert!(bucket.keepalives >= 4, "{}", bucket.keepalives);
    client.assert_open();
}

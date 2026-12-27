//! What each way a connection ends means for the next one: the web client's rules
//! (packages/render-stream-client/src/track.ts and audio/session.ts), the spec's two tables of
//! reasons, and the session's own limit on reconnecting for a new snapshot.

#[path = "common/session.rs"]
mod session;

use render_stream_audio::{CloseInfo, End};
use serde_json::{json, Value};
use session::{fmod, Client, BANK, HASH, KEY};

fn closed_by_host(code: u16, reason: &str) -> CloseInfo {
    let mut client = Client::started();
    client.closed(End::Closed { code, reason })
}

/// Whether a delay is a first retry's: 250 ms, jittered by a fifth.
fn first_retry(info: &CloseInfo) -> bool {
    info.reconnect_ms
        .is_some_and(|ms| (200.0..=300.0).contains(&ms))
}

#[test]
fn every_close_reason_reconnects_as_the_web_client_does() {
    let retried = [
        (1001, "audio-stalled"),
        (1001, "track-idle"),
        (1001, "stream-ended"),
        (1002, "track-hello-timeout"),
        (1013, "track-no-receiver"),
        (1013, "track-receiver-gone"),
        (1000, "track-closed"),
        (1006, ""),
        (1006, "connection lost"),
        (1001, "uplink-stalled: 3000 ms"),
        (1011, "something-new"),
    ];
    for (code, reason) in retried {
        let info = closed_by_host(code, reason);
        assert!(first_retry(&info), "{code} {reason}: {info:?}");
        assert_eq!((info.code, info.reason.as_str()), (code, reason));
        assert!(info.opened);
    }
    let last = [
        (1002, "audio-protocol"),
        (1002, "track-protocol"),
        (1007, "track-utf8"),
        (1008, "track-kind-refused"),
        (1008, "track-unauthorized"),
        (1008, "track-format-refused"),
        (4000, "track-closed"),
        (4001, "something-new"),
        (1002, "something-new"),
        (1003, ""),
        (1009, "message-too-large"),
    ];
    for (code, reason) in last {
        let info = closed_by_host(code, reason);
        assert_eq!(info.reconnect_ms, None, "{code} {reason}");
    }
    // These two wait at least a second.
    for (code, reason) in [(1013, "audio-overflow"), (1008, "track-rate")] {
        let info = closed_by_host(code, reason);
        assert_eq!(info.reconnect_ms, Some(1000.0), "{reason}");
        assert_eq!(info.reason, reason);
    }
}

#[test]
fn a_refused_or_failed_connect_reconnects_by_its_status() {
    for (end, retried) in [
        (End::Refused(503), true),
        (End::Refused(429), true),
        (End::Refused(400), false),
        (End::Refused(403), false),
        (End::Refused(404), false),
        (End::NoAnswer, true),
        (End::Fault("tls"), true),
    ] {
        // These never open.
        let mut client = Client::new();
        let info = client.closed(end);
        assert_eq!(info.reconnect_ms.is_some(), retried, "{end:?}");
        assert_eq!((info.code, info.opened), (1006, false), "{end:?}");
    }
}

#[test]
fn the_delay_doubles_until_a_session_opens() {
    let mut client = Client::new();
    let mut delays = Vec::new();
    for _ in 0..8 {
        delays.push(client.closed(End::NoAnswer).reconnect_ms.expect("retried"));
    }
    for (delay, base) in delays
        .iter()
        .zip([250.0, 500.0, 1000.0, 2000.0, 4000.0, 5000.0, 5000.0, 5000.0])
    {
        assert!((base * 0.8..=base * 1.2).contains(delay), "{delays:?}");
    }
    client.open();
    client.ready();
    let info = client.closed(End::Closed {
        code: 1006,
        reason: "",
    });
    assert!(first_retry(&info), "{info:?}");
}

#[test]
fn the_hosts_track_error_names_a_close_that_has_no_reason() {
    for (reason_in_close, detail) in [("", Some("busy")), ("track-closed", None)] {
        for ready in [true, false] {
            let mut client = Client::new();
            client.open();
            if ready {
                client.ready();
            }
            // As the host writes it: after the ready only a text that begins so is one.
            client.raw(r#"{"type":"track-error","reason":"track-no-receiver","detail":"busy"}"#);
            client.assert_open();
            let info = client.closed(End::Closed {
                code: 1000,
                reason: reason_in_close,
            });
            let expected = if reason_in_close.is_empty() {
                "track-no-receiver"
            } else {
                reason_in_close
            };
            assert_eq!(info.reason, expected);
            assert_eq!(info.detail.as_deref(), detail);
            assert!(info.reconnect_ms.is_some());
        }
    }
}

#[test]
fn the_owners_close_is_final() {
    let mut client = Client::started();
    client.event(
        "sample",
        json!({"id": 1, "variants": [{"codec": "wav", "hash": HASH, "bytes": 44}],
            "channels": 2, "rate": 48000, "length_ms": 1.0,
            "loop": {"mode": "disabled", "begin": 0, "end": 0}, "store": true}),
    );
    // Later than the wait for a new sample's route.
    client.now += render_stream_audio::NEW_SAMPLE_HOLD_MS;
    client.event(
        "start",
        json!({"voice": 1, "sample": 1, "bus": 0, "offset_s": 0, "pitch": 1,
            "volumes": [1, 1, 0, 0, 0, 0, 0, 0]}),
    );
    client.lane_block(1, 1, 0);
    client.session.close(&mut client.wire);
    assert_eq!(client.wire.closes, [(1000, "client-close".to_owned())]);
    assert_eq!(client.wire.cancelled, [1], "the open request is given up");
    assert!(!client.play(200), "playback stops at once");
    let info = client.closed(End::Closed {
        code: 1000,
        reason: "client-close",
    });
    assert_eq!(
        (info.reason.as_str(), info.reconnect_ms),
        ("client-close", None)
    );
    // A connection made all the same is closed.
    client.open();
    assert_eq!(client.wire.closes.len(), 2);
    assert_eq!(client.wake, None);

    // Between connections, or with a close already asked for, it still ends the retries.
    let mut client = Client::new();
    client.session.close(&mut client.wire);
    assert_eq!(client.closed(End::NoAnswer).reconnect_ms, None);
    let mut client = Client::started();
    client.advance(60_000.0);
    client.assert_closing("track-idle");
    client.session.close(&mut client.wire);
    assert_eq!(client.wire.closes.len(), 1);
    let info = client.closed(End::NoAnswer);
    assert_eq!(
        (info.reason.as_str(), info.reconnect_ms),
        ("track-idle", None)
    );
}

/// Commands pile up while nothing renders, until the mixer drops them: only a new snapshot
/// puts the playback right.
fn flood(client: &mut Client) {
    for n in 0..8000 {
        if !client.wire.closes.is_empty() {
            return;
        }
        client.event(
            "groups",
            json!({"gains": {"SFX": f64::from(n % 2)}, "snapshot": false}),
        );
    }
    panic!("the backlog never overflowed");
}

#[test]
fn a_mixer_that_lost_commands_reconnects_at_once_three_times_a_minute() {
    let mut client = Client::new();
    client.rate = (1e9, 1e9);
    let mut delays = Vec::new();
    for _ in 0..5 {
        client.start();
        flood(&mut client);
        client.assert_closing("audio-resync");
        let info = client.closed(End::Closed {
            code: 1000,
            reason: "audio-resync",
        });
        assert_eq!(info.reason, "audio-resync");
        delays.push(info.reconnect_ms);
        client.wire.closes.clear();
        client.now += 1000.0;
    }
    let at_once = Some(0.0);
    let later = Some(20_000.0);
    assert_eq!(delays, [at_once, at_once, at_once, later, later]);
    assert!(client.session.counters().overflow_epochs >= 5);
    // The new session plays, with room in the mixer again.
    client.play(10);
    client.now += 60_000.0;
    client.start();
    client.play(10);
    client.lane_block(1, 1, 0);
    assert!(client.play(200));
    client.assert_open();
}

/// The takes held are offered again, and a cue plays from them with nothing from the host.
#[test]
fn a_reconnect_keeps_the_takes() {
    let mut client = Client::started();
    client.take(KEY, 1, 2048);
    client.cue("event:/never/sent", "oneshot");
    client.lane_block(1, 1, 0);
    let info = client.closed(End::Closed {
        code: 1006,
        reason: "",
    });
    assert!(info.reconnect_ms.is_some());
    assert!(!client.play(200), "the old connection's playback stopped");
    client.sent();
    client.open();
    client.ready();
    client.snapshot(Value::Null, fmod(BANK));
    let id = session::id_of(KEY).to_string();
    assert_eq!(
        client.sent_of("have"),
        [json!({"type": "have", "bankset": BANK, "key_ids": [id], "reset": true})]
    );
    client.cue(KEY, "oneshot");
    assert!(client.play(100));
}

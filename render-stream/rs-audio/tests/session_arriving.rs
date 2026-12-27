//! A session and a sample it plays while the body arrives: the ways that body can end.

#[path = "common/session.rs"]
mod common;
#[path = "common/samples.rs"]
mod samples;

use common::{digest, Client, RATE};
use render_stream_audio::End;
use samples::wav;
use serde_json::json;

/// A second of a level that is heard.
fn asset() -> Vec<u8> {
    wav(RATE, 1, &[8000; 48_000])
}

fn start(client: &mut Client, voice: u32) {
    client.event(
        "start",
        json!({"voice": voice, "sample": 1, "bus": 0, "offset_s": 0, "pitch": 1,
            "volumes": [1, 1, 0, 0, 0, 0, 0, 0]}),
    );
}

/// A voice of a looping sample named `hash`, playing the first 200 ms of [`asset`], which are
/// all that have come. Returns the request's id.
fn playing(client: &mut Client, hash: &str) -> u64 {
    client.event(
        "sample",
        json!({"id": 1, "variants": [{"codec": "wav", "hash": hash, "bytes": 96_044}],
            "channels": 1, "rate": RATE, "length_ms": 1000.0,
            "loop": {"mode": "forward", "begin": 0, "end": 0}, "store": true}),
    );
    // Later than the wait for a new sample's route.
    client.advance(client.now + 10.0);
    start(client, 1);
    let id = client.wire.gets[0].0;
    client.wake = client
        .session
        .resource_head(&mut client.wire, client.now, id, 200, 0);
    piece(client, id, 0..44 + 19_200);
    assert!(client.play(100), "silent while the rest arrives");
    id
}

fn piece(client: &mut Client, id: u64, range: std::ops::Range<usize>) {
    let bytes = &asset()[range];
    client.wake = client
        .session
        .resource_piece(&mut client.wire, client.now, id, bytes);
    client.advance(client.now);
}

fn end(client: &mut Client, id: u64, result: Result<(), &str>) {
    client.wake = client
        .session
        .resource_end(&mut client.wire, client.now, id, result);
    client.advance(client.now);
}

/// Plays on past what may still be in the output, then listens.
fn silent(client: &mut Client) -> bool {
    client.play(20);
    !client.play(500)
}

/// A body that is known to have failed is not played on while the connection has its say.
#[test]
fn a_body_that_ends_short_ends_its_voices_at_once() {
    for closes in [false, true] {
        let mut client = Client::started();
        let id = playing(&mut client, &digest(&asset()));
        end(&mut client, id, Err("short"));
        let lost_at_ms = client.now;
        // What the output still holds.
        client.play(20);
        assert!(!client.play(80), "the voice goes on");
        client.advance(client.now);
        start(&mut client, 2);
        assert!(!client.play(300), "a later voice plays what failed");
        client.advance(lost_at_ms + 499.0);
        assert_eq!(client.session.counters().sample_fetches_failed, 0);
        if closes {
            client.closed(End::Closed {
                code: 1006,
                reason: "connection lost",
            });
        }
        client.advance(lost_at_ms + 1000.0);
        let failed = client.session.counters().sample_fetches_failed;
        assert_eq!(failed, u64::from(!closes));
        assert!(!client.play(300));
        assert_eq!(client.wire.gets.len(), 1);
    }
}

#[test]
fn a_body_with_its_digest_is_kept() {
    let mut client = Client::started();
    let id = playing(&mut client, &digest(&asset()));
    piece(&mut client, id, 44 + 19_200..asset().len());
    end(&mut client, id, Ok(()));
    assert!(client.play(1500), "the loop goes on");
    start(&mut client, 2);
    assert_eq!(client.wire.gets.len(), 1);
    let counters = client.session.counters();
    assert_eq!(counters.samples_unplayable, 0);
    assert_eq!(counters.sample_voices_silent, 0);
    assert_eq!(client.session.sample_bytes(), 48_000 * 2);
    client.assert_open();
}

#[test]
fn a_body_with_another_digest_ends_its_voice_and_is_not_kept() {
    let mut client = Client::started();
    let id = playing(&mut client, &digest(b"another file"));
    piece(&mut client, id, 44 + 19_200..asset().len());
    end(&mut client, id, Ok(()));
    assert!(silent(&mut client), "the voice plays on");
    assert_eq!(client.session.sample_bytes(), 0);
    let counters = client.session.counters();
    assert_eq!(counters.samples_unplayable, 1);
    assert_eq!(counters.sample_voices_silent, 1);
    // Given up: the host would send the same again.
    client.advance(client.now + 2000.0);
    start(&mut client, 2);
    assert_eq!(client.wire.gets.len(), 1);
    client.assert_open();
}

#[test]
fn a_body_that_stops_ends_its_voice_and_a_later_voice_asks_again() {
    let mut client = Client::started();
    let id = playing(&mut client, &digest(&asset()));
    end(&mut client, id, Err("stream reset"));
    // The connection has a moment to end before the sample is blamed.
    client.advance(client.now + 600.0);
    assert!(silent(&mut client), "the voice plays on");
    assert_eq!(client.session.sample_bytes(), 0);
    let counters = client.session.counters();
    assert_eq!(counters.sample_fetches_failed, 1);
    assert_eq!(counters.samples_unplayable, 0);
    assert_eq!(counters.sample_voices_silent, 1);
    client.advance(client.now + 1000.0);
    start(&mut client, 2);
    assert_eq!(client.wire.gets.len(), 2);
    client.assert_open();
}

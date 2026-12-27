//! A session over a WebSocket: takes and lanes as one stream of binary messages, in order with
//! the texts, and take-block credit. The expected behaviour is the web client's
//! (packages/render-stream-client/src/audio/session.ts).

#[path = "common/session.rs"]
mod session;

use render_stream_audio::{End, LaneOutcome, SessionConfig, BLOCK_HEADER_BYTES, CREDIT_BYTES};
use serde_json::{json, Value};
use session::{config, fmod, id_of, lane_block, take_block, Client, BANK, KEY};

const OTHER_KEY: &str = "event:/test/ui/back";
/// A block of this many frames is a message of 8240 bytes, two of which pass the step of
/// 16384 that calls for an `ack`.
const FRAMES: u16 = 2048;

fn websocket() -> SessionConfig {
    SessionConfig {
        websocket: true,
        ..config()
    }
}

fn started() -> Client {
    let mut client = Client::with(websocket());
    client.start();
    client.sent();
    client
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

/// The byte counts of the `ack` texts sent since the last look.
fn acked(client: &mut Client) -> Vec<u64> {
    client
        .sent_of("ack")
        .iter()
        .map(|ack| ack["bytes"].as_u64().expect("bytes"))
        .collect()
}

#[test]
fn takes_and_lanes_are_told_apart_by_their_headers() {
    let mut client = started();
    client.cue(KEY, "oneshot");
    client.take_start(KEY, 3, 2048);
    client.take_start(OTHER_KEY, 4, 1536);
    // Two takes and a lane, interleaved. Each take is whole only if it gets its own blocks.
    client.binary(&take_block(4, 0, 1024, false));
    client.binary(&take_block(3, 0, 1024, false));
    client.binary(&lane_block(1, 1, 0, client.now));
    client.binary(&take_block(4, 1, 512, true));
    client.binary(&take_block(3, 1, 1024, true));
    client.take_ready(OTHER_KEY, 4);
    assert_eq!(listed(&mut client), [id_of(OTHER_KEY).to_string()]);
    client.take_ready(KEY, 3);
    assert_eq!(listed(&mut client), [id_of(KEY).to_string()]);
    assert!(client.play(200), "the cue and the lane");
    let mut reports = Vec::new();
    client.session.lane_reports(&mut reports);
    let reports: Vec<_> = reports
        .iter()
        .map(|r| (r.lane, r.epoch, r.block, r.outcome))
        .collect();
    assert_eq!(reports, [(1, 1, 0, LaneOutcome::Played)]);
    client.assert_open();
}

#[test]
fn the_blocks_of_an_abandoned_take_are_ignored() {
    let mut client = started();
    client.cue(KEY, "oneshot");
    client.take_start(KEY, 3, 2048);
    client.binary(&take_block(3, 0, 1024, false));
    client.take_unavailable(KEY);
    client.binary(&take_block(3, 1, 1024, true));
    client.take_ready(KEY, 3);
    client.assert_open();
    assert_eq!(listed(&mut client), Vec::<String>::new());
    // The key comes again as another stream.
    client.play(200);
    client.cue(KEY, "oneshot");
    client.take_start(KEY, 4, 2048);
    client.binary(&take_block(4, 0, 2048, true));
    client.take_ready(KEY, 4);
    assert!(client.play(100));
    assert_eq!(listed(&mut client), [id_of(KEY).to_string()]);
    client.assert_open();
}

#[test]
fn a_message_out_of_its_place_ends_the_session() {
    type Break = fn(&mut Client);
    let cases: [(&str, Break); 7] = [
        ("a block of an unknown stream", |client| {
            client.take_start(KEY, 3, 2048);
            client.binary(&take_block(4, 0, 2048, true));
        }),
        ("a block of a take that has finished", |client| {
            client.take_start(KEY, 3, 8);
            client.binary(&take_block(3, 0, 8, true));
            client.take_ready(KEY, 3);
            client.binary(&take_block(3, 1, 8, true));
        }),
        ("a block of neither kind", |client| {
            client.take_start(KEY, 3, 8);
            let mut block = take_block(3, 0, 8, true);
            block[3] = 3;
            client.binary(&block);
        }),
        ("a take's block marked as a lane's", |client| {
            client.take_start(KEY, 3, 8);
            let mut block = take_block(3, 0, 8, true);
            block[3] = 2;
            client.binary(&block);
        }),
        ("a lane that was not announced", |client| {
            client.binary(&lane_block(5, 1, 0, 0.0));
        }),
        ("a message shorter than a header", |client| {
            client.binary(&[0; BLOCK_HEADER_BYTES - 1]);
        }),
        ("a take-ready ahead of the last block", |client| {
            client.take_start(KEY, 3, 2048);
            client.binary(&take_block(3, 0, 1024, false));
            client.take_ready(KEY, 3);
        }),
    ];
    for (what, break_it) in cases {
        let mut client = started();
        break_it(&mut client);
        assert_eq!(
            client.wire.closes,
            [(1000, "audio-protocol".to_owned())],
            "{what}"
        );
    }
}

/// The texts and blocks come in the host's order, so nothing waits for a text.
#[test]
fn a_block_ahead_of_the_ready_or_the_snapshot_ends_the_session() {
    let blocks = [take_block(3, 0, 8, true), lane_block(1, 1, 0, 0.0)];
    for block in &blocks {
        for ready in [false, true] {
            let mut client = Client::with(websocket());
            client.open();
            if ready {
                client.ready();
            }
            client.binary(block);
            assert_eq!(
                client.wire.closes,
                [(1000, "audio-protocol".to_owned())],
                "after the ready: {ready}"
            );
        }
    }
}

/// The script of the web client's session: its hello, then an `ack` of every take byte
/// handled once 16384 more of them have been, each take block counted whole.
#[test]
fn credit_is_armed_and_every_step_of_take_bytes_acknowledged() {
    let mut client = Client::with(websocket());
    client.open();
    let sent = client.sent();
    assert_eq!(CREDIT_BYTES, 65_536);
    assert_eq!(sent[0]["audio"]["credit_bytes"], json!(CREDIT_BYTES));
    client.ready();
    client.snapshot(Value::Null, fmod(BANK));
    client.sent();

    client.take_start(KEY, 3, 6 * u32::from(FRAMES));
    client.binary(&take_block(3, 0, FRAMES, false));
    assert_eq!(acked(&mut client), [0u64; 0]);
    // Lane blocks take no credit.
    client.binary(&lane_block(1, 1, 0, client.now));
    assert_eq!(acked(&mut client), [0u64; 0]);
    client.binary(&take_block(3, 1, FRAMES, false));
    assert_eq!(client.sent(), [json!({"type": "ack", "bytes": 16_480})]);
    client.binary(&take_block(3, 2, FRAMES, false));
    assert_eq!(acked(&mut client), [0u64; 0]);
    // The blocks of an abandoned take are handled too: the host sent them.
    client.take_unavailable(KEY);
    client.binary(&take_block(3, 3, FRAMES, false));
    assert_eq!(acked(&mut client), [32_960]);
    // Exactly a step is enough: four messages of 4096 bytes.
    let small = 1012;
    client.take_start(OTHER_KEY, 4, 4 * u32::from(small));
    for index in 0..4 {
        assert_eq!(acked(&mut client), [0u64; 0]);
        client.binary(&take_block(4, index, small, index == 3));
    }
    assert_eq!(acked(&mut client), [32_960 + 16_384]);
    client.assert_open();
}

#[test]
fn credit_counts_from_zero_on_each_connection() {
    let mut client = started();
    client.take_start(KEY, 3, 3 * u32::from(FRAMES));
    for index in 0..3 {
        client.binary(&take_block(3, index, FRAMES, index == 2));
    }
    assert_eq!(acked(&mut client), [16_480]);
    let info = client.closed(End::Closed {
        code: 1001,
        reason: "stream-ended",
    });
    assert!(info.reconnect_ms.is_some());
    client.start();
    client.sent();
    // Neither the 8240 bytes left over nor the 16480 acknowledged carry on.
    client.take_start(KEY, 4, 2 * u32::from(FRAMES));
    client.binary(&take_block(4, 0, FRAMES, false));
    assert_eq!(acked(&mut client), [0u64; 0]);
    client.binary(&take_block(4, 1, FRAMES, true));
    assert_eq!(acked(&mut client), [16_480]);
    client.assert_open();
}

#[test]
fn no_credit_is_armed_or_acknowledged_over_webtransport() {
    let mut client = Client::new();
    client.open();
    assert_eq!(client.sent()[0]["audio"].get("credit_bytes"), None);
    client.ready();
    client.snapshot(Value::Null, fmod(BANK));
    client.take_start(KEY, 3, 4 * u32::from(FRAMES));
    for index in 0..4 {
        client.take_block(KEY, 3, index, FRAMES, index == 3);
    }
    client.take_ready(KEY, 3);
    assert_eq!(acked(&mut client), [0u64; 0]);
    client.assert_open();
}

//! Inputs shared by the tests: the golden vectors and one accepted text of every type.
//! Each test binary uses its own part.
#![allow(dead_code)]

use serde_json::{json, Value};

pub fn vectors(section: &str) -> Vec<Value> {
    let path = concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/../protocol/audio-vectors.json"
    );
    let file = std::fs::read_to_string(path).expect("audio-vectors.json");
    let mut file: Value = serde_json::from_str(&file).expect("audio-vectors.json is JSON");
    match file[section].take() {
        Value::Array(list) => list,
        other => panic!("{section} is not a list: {other}"),
    }
}

pub fn unhex(hex: &str) -> Vec<u8> {
    (0..hex.len())
        .step_by(2)
        .map(|at| u8::from_str_radix(&hex[at..at + 2], 16).expect("hex"))
        .collect()
}

pub const ID: &str = "000102030405060708090a0b0c0d0e0f";
pub const HASH: &str = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
pub const KEY: &str = "event:/test/ui/click";
pub const KEY_ID: &str = "a45188e25a7ee76a3da464bcbe8af9b7";

fn start_members() -> Value {
    json!({"voice": 1, "sample": 2, "bus": 0, "offset_s": 0.5, "pitch": 1,
        "volumes": [1, 1, 0, 0, 0, 0, 0, 0]})
}

pub fn event(kind: &str, members: Value) -> Value {
    let mut text = json!({"type": kind, "t": 10, "s": 20});
    let Value::Object(members) = members else {
        panic!("members are an object");
    };
    text.as_object_mut().unwrap().extend(members);
    text
}

/// One accepted text for every host message type.
pub fn host_texts() -> Vec<(&'static str, Value)> {
    let lanes = json!([{"id": 1, "name": "music", "group": "Music"}]);
    let mut voice = start_members();
    voice["position_s"] = json!(1.5);
    voice["paused"] = json!(false);
    let mut texts = vec![
        ("clock", json!({"type": "clock", "c": 12.5, "h": 99})),
        (
            "audio-state",
            json!({"godot": {
                    "buses": [{"name": "Master", "volume_db": -3.5, "send": -1,
                        "solo": false, "mute": true}],
                    "voices": [voice]},
                "fmod": {"bankset": ID, "groups": {"Music": 0.5}, "lanes": lanes}}),
        ),
        ("groups", json!({"gains": {"SFX": 1.5}, "snapshot": true})),
        (
            "cue",
            json!({"key_id": KEY_ID, "key": KEY, "kind": "oneshot", "group": "SFX",
                "pitch": 1, "volume": 0}),
        ),
        (
            "take-start",
            json!({"key_id": ID, "stream": 3, "frames": 4096, "bankset": ID}),
        ),
        (
            "take-ready",
            json!({"key_id": ID, "stream": 3, "hash": HASH}),
        ),
        (
            "take-unavailable",
            json!({"key_id": ID, "reason": "fmod-off"}),
        ),
        (
            "lanes",
            json!({"lanes": [{"id": 15, "name": "a", "group": "b", "state": "off"}]}),
        ),
        (
            "sample",
            json!({"id": 1, "variants": [{"codec": "wav", "hash": HASH, "bytes": 44}],
                "channels": 2, "rate": 44100, "length_ms": 10.5,
                "loop": {"mode": "forward", "begin": 0, "end": 100}, "store": true}),
        ),
        (
            "sample-variant",
            json!({"id": 1, "codec": "mp3", "hash": HASH, "bytes": 1}),
        ),
        ("sample-drop", json!({"id": u32::MAX})),
        ("start", start_members()),
        ("stop", json!({"voice": 1, "reason": "end"})),
        ("pause", json!({"voice": 1, "paused": true})),
        ("pitch", json!({"voice": 1, "pitch": 0.5})),
        (
            "voice-volumes",
            json!({"voice": 1, "buses": [{"bus": 1, "v": [0, 1, 2, 3, 4, 5, 6, 7]}]}),
        ),
        ("bus", json!({"op": "count", "bus": 0, "value": 2})),
    ];
    for (kind, members) in &mut texts {
        if *kind != "clock" {
            *members = event(kind, members.take());
        }
    }
    texts
}

pub fn ready_text() -> Value {
    json!({"type": "track-ready", "protocol": "render-stream-audio/1", "source": 1,
        "kind": "audio", "format": "gsw-audio/1", "down_format": null,
        "keepalive_ms": 5000, "max_message_bytes": 65536,
        "rate": {"messages_per_second": 20, "burst": 40},
        "audio": {"clock_us": 123, "rate": 48000, "lane_block_frames": 512,
            "codec": "pcm16", "godot": true, "fmod": false,
            "lanes": [{"id": 1, "name": "music", "group": "Music"}]}})
}

pub fn error_text() -> Value {
    json!({"type": "track-error", "reason": "track-unauthorized", "detail": "expired"})
}

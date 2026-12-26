//! Texts and the handshake, which have no golden vectors: one accepted and at least one
//! refused case for every message type and every rule of the spec.

mod common;

use common::{error_text, event, host_texts, ready_text, HASH, ID, KEY, KEY_ID};
use render_stream_audio::*;
use serde_json::{json, Value};

/// `base` with the member at `pointer` replaced, or removed for `None`.
fn changed(base: &Value, pointer: &str, value: Option<Value>) -> String {
    let mut text = base.clone();
    let (parent, member) = pointer.rsplit_once('/').unwrap();
    let parent = text
        .pointer_mut(parent)
        .unwrap_or_else(|| panic!("{pointer}"));
    match (parent, value) {
        (Value::Object(object), Some(value)) => {
            object.insert(member.to_owned(), value);
        }
        (Value::Object(object), None) => {
            object.remove(member).unwrap_or_else(|| panic!("{pointer}"));
        }
        (Value::Array(list), Some(value)) => list[member.parse::<usize>().unwrap()] = value,
        _ => panic!("cannot change {pointer}"),
    }
    text.to_string()
}

fn host(kind: &str) -> Value {
    host_texts()
        .into_iter()
        .find(|(name, _)| *name == kind)
        .unwrap()
        .1
}

fn parsed(text: &Value) -> HostEvent {
    match decode_host_text(&text.to_string()) {
        Ok(HostText::Event { at, event }) => {
            assert_eq!(at, Stamp { t: 10, s: 20 });
            event
        }
        other => panic!("{text}: {other:?}"),
    }
}

fn id() -> KeyId {
    KeyId::parse(ID).unwrap()
}

/// `(message type, member to change, its new value or removal, the broken rule)`.
type Refusal = (&'static str, &'static str, Option<Value>, &'static str);

fn refusals() -> Vec<Refusal> {
    let lane = |id: Value| json!({"id": id, "name": "a", "group": "b", "state": "on"});
    let sixteen: Vec<Value> = (1..=16).map(|id| lane(json!(id))).collect();
    let long_key = "a".repeat(KEY_MAX_BYTES + 1);
    let none = || None::<Value>;
    let to = |v: Value| Some(v);
    let mut all: Vec<Refusal> = vec![
        ("clock", "/type", none(), "type"),
        ("clock", "/type", to(json!(1)), "type"),
        ("clock", "/type", to(json!("hello")), "t"),
        ("clock", "/c", to(json!(-1)), "c"),
        ("clock", "/c", to(json!("1")), "c"),
        ("clock", "/h", to(json!(1.5)), "h"),
        ("clock", "/h", none(), "h"),
        ("groups", "/type", to(json!("hello")), "type"),
        ("groups", "/type", to(json!("track-error")), "type"),
        // Every text from a seat event carries `t` and `s`, safe integers from 0.
        ("groups", "/t", none(), "t"),
        ("groups", "/t", to(json!(-1)), "t"),
        ("groups", "/s", to(json!(9_007_199_254_740_992_u64)), "s"),
        ("groups", "/s", to(json!("20")), "s"),
        ("audio-state", "/godot", none(), "godot"),
        ("audio-state", "/godot", to(json!([])), "godot"),
        ("audio-state", "/godot/buses", none(), "buses"),
        ("audio-state", "/godot/voices", to(json!({})), "voices"),
        ("audio-state", "/godot/buses/0", to(json!(1)), "buses"),
        ("audio-state", "/godot/buses/0/name", to(json!(1)), "name"),
        (
            "audio-state",
            "/godot/buses/0/volume_db",
            to(json!(null)),
            "volume_db",
        ),
        ("audio-state", "/godot/buses/0/send", to(json!(-2)), "send"),
        ("audio-state", "/godot/buses/0/solo", to(json!(0)), "solo"),
        ("audio-state", "/godot/buses/0/mute", none(), "mute"),
        ("audio-state", "/godot/voices/0", to(json!(null)), "voices"),
        (
            "audio-state",
            "/godot/voices/0/voice",
            to(json!(0)),
            "voice",
        ),
        (
            "audio-state",
            "/godot/voices/0/position_s",
            to(json!(-0.5)),
            "position_s",
        ),
        ("audio-state", "/godot/voices/0/paused", none(), "paused"),
        ("audio-state", "/fmod", none(), "fmod"),
        ("audio-state", "/fmod/bankset", to(json!("00")), "bankset"),
        ("audio-state", "/fmod/groups", to(json!([])), "groups"),
        ("audio-state", "/fmod/groups/Music", to(json!(-1)), "groups"),
        ("audio-state", "/fmod/lanes", none(), "lanes"),
        ("groups", "/gains", none(), "gains"),
        ("groups", "/gains/SFX", to(json!("1")), "gains"),
        ("groups", "/snapshot", to(json!("true")), "snapshot"),
        ("cue", "/key_id", to(json!(ID)), "key_id"),
        ("cue", "/key_id", to(json!(KEY_ID.to_uppercase())), "key_id"),
        ("cue", "/key", to(json!("event:/other")), "key_id"),
        ("cue", "/key", to(json!("")), "key-length"),
        ("cue", "/key", to(json!(long_key)), "key-length"),
        ("cue", "/key", none(), "key"),
        ("cue", "/kind", to(json!("loop")), "kind"),
        ("cue", "/group", to(json!(null)), "group"),
        ("cue", "/pitch", to(json!(0)), "pitch"),
        ("cue", "/volume", to(json!(-1)), "volume"),
        ("take-start", "/key_id", to(json!("0")), "key_id"),
        ("take-start", "/bankset", none(), "bankset"),
        ("take-start", "/stream", to(json!(0)), "stream"),
        (
            "take-start",
            "/stream",
            to(json!(4_294_967_296_u64)),
            "stream",
        ),
        ("take-start", "/frames", to(json!(0)), "frames"),
        ("take-ready", "/key_id", none(), "key_id"),
        ("take-ready", "/stream", to(json!(0)), "stream"),
        ("take-ready", "/hash", to(json!(ID)), "hash"),
        ("take-unavailable", "/key_id", to(json!(1)), "key_id"),
        // Any string is a reason; anything else is not.
        ("take-unavailable", "/reason", to(json!(1)), "reason"),
        ("take-unavailable", "/reason", none(), "reason"),
        ("lanes", "/lanes", to(json!({})), "lanes"),
        ("lanes", "/lanes", to(json!(sixteen)), "lanes"),
        (
            "lanes",
            "/lanes",
            to(json!([lane(json!(1)), lane(json!(1))])),
            "id",
        ),
        ("lanes", "/lanes/0/id", to(json!(0)), "id"),
        ("lanes", "/lanes/0/id", to(json!(16)), "id"),
        ("lanes", "/lanes/0/id", to(json!(1.5)), "id"),
        ("lanes", "/lanes/0/name", to(json!(1)), "name"),
        ("lanes", "/lanes/0/group", none(), "group"),
        ("lanes", "/lanes/0/state", to(json!("paused")), "state"),
        ("sample", "/id", to(json!(0)), "id"),
        ("sample", "/variants", none(), "variants"),
        ("sample", "/variants/0", to(json!("wav")), "variants"),
        ("sample", "/variants/0/codec", to(json!("opus")), "codec"),
        ("sample", "/variants/0/hash", to(json!("x")), "hash"),
        ("sample", "/variants/0/bytes", to(json!(0)), "bytes"),
        ("sample", "/channels", to(json!(0)), "channels"),
        ("sample", "/channels", to(json!(9)), "channels"),
        ("sample", "/rate", to(json!(0)), "rate"),
        ("sample", "/length_ms", to(json!(-1)), "length_ms"),
        ("sample", "/loop", none(), "loop"),
        ("sample", "/loop/mode", to(json!("loop")), "mode"),
        ("sample", "/loop/begin", to(json!(-1)), "begin"),
        ("sample", "/loop/end", none(), "end"),
        ("sample", "/store", to(json!(1)), "store"),
        ("sample-variant", "/id", none(), "id"),
        ("sample-variant", "/codec", to(json!("flac")), "codec"),
        ("sample-variant", "/hash", none(), "hash"),
        ("sample-variant", "/bytes", to(json!(0.5)), "bytes"),
        ("sample-drop", "/id", to(json!(4_294_967_296_u64)), "id"),
        ("stop", "/voice", to(json!(0)), "voice"),
        ("stop", "/reason", to(json!("done")), "reason"),
        ("pause", "/voice", none(), "voice"),
        ("pause", "/paused", to(json!("no")), "paused"),
        ("pitch", "/voice", to(json!(-1)), "voice"),
        ("pitch", "/pitch", to(json!(0)), "pitch"),
        ("voice-volumes", "/voice", to(json!(0)), "voice"),
        ("voice-volumes", "/buses", none(), "buses"),
        ("voice-volumes", "/buses/0", to(json!([])), "buses"),
        ("voice-volumes", "/buses/0/bus", to(json!(-2)), "bus"),
        ("voice-volumes", "/buses/0/v", to(json!([1])), "v"),
        ("voice-volumes", "/buses/0/v/3", to(json!("1")), "v"),
        ("bus", "/bus", to(json!(1.5)), "bus"),
        ("bus", "/bus", to(json!(1)), "bus"),
        ("bus", "/op", to(json!("rename")), "op"),
        ("bus", "/op", none(), "op"),
        ("bus", "/value", to(json!(0)), "value"),
        ("bus", "/value", none(), "value"),
    ];
    // The members a `start` shares with a snapshot voice.
    for (member, value, rule) in [
        ("/voice", json!(0), "voice"),
        ("/sample", json!(0), "sample"),
        ("/bus", json!(-2), "bus"),
        ("/offset_s", json!(-1), "offset_s"),
        ("/pitch", json!(0), "pitch"),
        ("/volumes", json!([0, 0, 0, 0, 0, 0, 0]), "volumes"),
        ("/volumes", json!([0, 0, 0, 0, 0, 0, 0, 0, 0]), "volumes"),
    ] {
        all.push(("start", member, Some(value), rule));
    }
    all
}

#[test]
fn every_host_type_is_accepted_and_refused() {
    let refusals = refusals();
    for (kind, text) in host_texts() {
        let got = decode_host_text(&text.to_string());
        assert!(got.is_ok(), "{kind}: {got:?}");
        assert!(
            refusals.iter().any(|r| r.0 == kind),
            "no refusal for {kind}"
        );
    }
    for (kind, pointer, value, rule) in refusals {
        let text = changed(&host(kind), pointer, value);
        assert_eq!(
            decode_host_text(&text).map_err(|e| e.0),
            Err(rule),
            "{kind} {pointer}: {text}"
        );
    }
}

#[test]
fn a_host_text_is_one_bounded_json_object() {
    let refused = |text: &str, rule: &str| {
        assert_eq!(
            decode_host_text(text).map_err(|e| e.0),
            Err(rule),
            "{text:.80}"
        );
    };
    refused("", "json");
    refused("{\"type\":\"clock\",\"c\":1,\"h\":1", "json");
    refused("{\"type\":\"clock\",\"c\":1,\"h\":1}x", "json");
    refused("{\"type\":\"clock\",\"c\":1e999,\"h\":1}", "json");
    refused("\u{feff}{}", "json");
    refused("[]", "object");
    refused("null", "object");
    refused(&"[".repeat(1000), "json");
    let text = |length: usize| {
        let mut text = host("take-unavailable").to_string();
        text.push_str(&" ".repeat(length - text.len()));
        text
    };
    assert!(decode_host_text(&text(HOST_TEXT_MAX_BYTES)).is_ok());
    refused(&text(HOST_TEXT_MAX_BYTES + 1), "text-length");
}

/// The web client reads members in any order, ignores unknown ones, takes any spelling of an
/// integer and any string as a `take-unavailable` reason.
#[test]
fn follows_the_web_client_where_the_spec_is_stricter() {
    let text = format!(
        "{{\"reason\":\"a new reason\",\"extra\":[{{}}],\"s\":2e1,\"key_id\":\"{ID}\",\
         \"t\":10.0,\"type\":\"take-unavailable\"}}"
    );
    assert_eq!(
        decode_host_text(&text),
        Ok(HostText::Event {
            at: Stamp { t: 10, s: 20 },
            event: HostEvent::TakeUnavailable {
                key_id: id(),
                reason: "a new reason".into(),
            },
        })
    );
    for reason in ["refused-not-oneshot", "link-down", ""] {
        let event = parsed(&event(
            "take-unavailable",
            json!({"key_id": ID, "reason": reason}),
        ));
        assert_eq!(
            event,
            HostEvent::TakeUnavailable {
                key_id: id(),
                reason: reason.into()
            }
        );
    }
}

#[test]
fn decoded_members() {
    assert_eq!(
        decode_host_text(&host("clock").to_string()),
        Ok(HostText::Clock { c: 12.5, h: 99 })
    );
    let start = Start {
        voice: 1,
        sample: 2,
        bus: 0,
        offset_s: 0.5,
        pitch: 1.0,
        volumes: [1.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0],
    };
    assert_eq!(parsed(&host("start")), HostEvent::Start(start));
    let lane = Lane {
        id: 1,
        name: "music".into(),
        group: "Music".into(),
    };
    assert_eq!(
        parsed(&host("audio-state")),
        HostEvent::AudioState {
            godot: Some(GodotState {
                buses: vec![BusState {
                    name: "Master".into(),
                    volume_db: -3.5,
                    send: -1,
                    solo: false,
                    mute: true,
                }],
                voices: vec![SnapshotVoice {
                    start,
                    position_s: 1.5,
                    paused: false
                }],
            }),
            fmod: Some(FmodState {
                bankset: id(),
                groups: Gains::from([("Music".into(), 0.5)]),
                lanes: vec![lane],
            }),
        }
    );
    assert_eq!(
        parsed(&event("audio-state", json!({"godot": null, "fmod": null}))),
        HostEvent::AudioState {
            godot: None,
            fmod: None
        }
    );
    let cue = |kind, key: &str, key_id| Cue {
        key_id,
        key: key.into(),
        kind,
        group: "SFX".into(),
        pitch: 1.0,
        volume: 0.0,
    };
    let key_id = KeyId::parse(KEY_ID).unwrap();
    assert_eq!(
        parsed(&host("cue")),
        HostEvent::Cue(cue(CueKind::Oneshot, KEY, key_id))
    );
    for (name, kind) in [
        ("loop-start", CueKind::LoopStart),
        ("loop-stop", CueKind::LoopStop),
        ("loop-stop-all", CueKind::LoopStopAll),
    ] {
        let mut text = host("cue");
        text["kind"] = json!(name);
        assert_eq!(parsed(&text), HostEvent::Cue(cue(kind, KEY, key_id)));
    }
    // Only `loop-stop-all` may name no key.
    let mut text = host("cue");
    text["key"] = json!("");
    text["key_id"] = json!(ID);
    text["kind"] = json!("loop-stop-all");
    assert_eq!(
        parsed(&text),
        HostEvent::Cue(cue(CueKind::LoopStopAll, "", id()))
    );

    assert_eq!(
        parsed(&host("sample")),
        HostEvent::Sample(Sample {
            id: 1,
            variants: vec![SampleVariant {
                codec: SampleCodec::Wav,
                hash: Sha256Hex::parse(HASH).unwrap(),
                bytes: 44,
            }],
            channels: 2,
            rate: 44_100.0,
            length_ms: 10.5,
            looping: SampleLoop {
                mode: LoopMode::Forward,
                begin: 0.0,
                end: 100.0
            },
            store: true,
        })
    );
    for (op, bus, value, want) in [
        ("count", 0, Some(json!(3)), BusOp::Count(3)),
        ("add", -1, None, BusOp::Add),
        ("remove", 1, None, BusOp::Remove),
        ("move", 1, Some(json!(-1)), BusOp::Move(-1)),
        ("send", 1, Some(json!(0)), BusOp::Send(0)),
        (
            "volume_db",
            1,
            Some(json!(-3.40282347e38)),
            BusOp::VolumeDb(-3.40282347e38),
        ),
        ("solo", 1, Some(json!(true)), BusOp::Solo(true)),
        ("mute", 1, Some(json!(false)), BusOp::Mute(false)),
    ] {
        let mut members = json!({"op": op, "bus": bus});
        if let Some(value) = value {
            members["value"] = value;
        }
        assert_eq!(
            parsed(&event("bus", members)),
            HostEvent::Bus { bus, op: want }
        );
    }
    // Every op that has a value checks its type.
    for op in ["move", "send", "volume_db", "solo", "mute"] {
        let text = event("bus", json!({"op": op, "bus": 1, "value": null}));
        assert_eq!(
            decode_host_text(&text.to_string()).map_err(|e| e.0),
            Err("value"),
            "{op}"
        );
    }
}

#[test]
fn ready_is_accepted_and_refused() {
    let want = TrackReady {
        source: 1,
        keepalive_ms: 5000,
        max_message_bytes: 65_536,
        rate: Rate {
            messages_per_second: 20.0,
            burst: 40.0,
        },
        audio: AudioReady {
            clock_us: 123,
            godot: true,
            fmod: false,
            lanes: vec![Lane {
                id: 1,
                name: "music".into(),
                group: "Music".into(),
            }],
        },
    };
    assert_eq!(
        decode_handshake(&ready_text().to_string()),
        Ok(Handshake::Ready(want))
    );
    for (pointer, value, rule) in [
        ("/type", Some(json!("track-go")), "type"),
        ("/type", None, "type"),
        (
            "/protocol",
            Some(json!("render-stream-track/1")),
            "protocol",
        ),
        ("/kind", Some(json!("video")), "kind"),
        ("/format", Some(json!("gsw-audio/2")), "format"),
        ("/down_format", Some(json!("gsw-audio/1")), "down_format"),
        ("/down_format", None, "down_format"),
        ("/source", Some(json!(0)), "source"),
        ("/keepalive_ms", Some(json!(0.5)), "keepalive_ms"),
        ("/max_message_bytes", None, "max_message_bytes"),
        ("/rate", Some(json!(null)), "rate"),
        (
            "/rate/messages_per_second",
            Some(json!(0)),
            "messages_per_second",
        ),
        ("/rate/burst", None, "burst"),
        ("/audio", None, "audio"),
        ("/audio/clock_us", Some(json!(-1)), "clock_us"),
        ("/audio/rate", Some(json!(44_100)), "rate"),
        (
            "/audio/lane_block_frames",
            Some(json!(256)),
            "lane_block_frames",
        ),
        ("/audio/codec", Some(json!("opus")), "codec"),
        ("/audio/godot", Some(json!(1)), "godot"),
        ("/audio/fmod", None, "fmod"),
        ("/audio/lanes", None, "lanes"),
        ("/audio/lanes/0/id", Some(json!(16)), "id"),
    ] {
        let text = changed(&ready_text(), pointer, value);
        assert_eq!(
            decode_handshake(&text).map_err(|e| e.0),
            Err(rule),
            "{text}"
        );
    }
}

#[test]
fn errors_are_accepted_and_refused() {
    let want = |detail: Option<&str>| TrackError {
        reason: "track-unauthorized".into(),
        detail: detail.map(str::to_owned),
    };
    let text = error_text().to_string();
    assert_eq!(decode_error(&text), Ok(want(Some("expired"))));
    assert_eq!(
        decode_handshake(&text),
        Ok(Handshake::Error(want(Some("expired"))))
    );
    for detail in [None, Some(json!(""))] {
        let text = changed(&error_text(), "/detail", detail);
        assert_eq!(decode_error(&text), Ok(want(None)));
        assert_eq!(decode_handshake(&text), Ok(Handshake::Error(want(None))));
    }
    // Before the ready a detail of another type is ignored, after it refused.
    let text = changed(&error_text(), "/detail", Some(json!(1)));
    assert_eq!(decode_handshake(&text), Ok(Handshake::Error(want(None))));
    assert_eq!(decode_error(&text).map_err(|e| e.0), Err("detail"));
    for (pointer, value, rule) in [
        ("/reason", None, "reason"),
        ("/reason", Some(json!(1)), "reason"),
        ("/type", None, "type"),
    ] {
        let text = changed(&error_text(), pointer, value);
        assert_eq!(decode_error(&text).map_err(|e| e.0), Err(rule), "{text}");
        assert_eq!(
            decode_handshake(&text).map_err(|e| e.0),
            Err(rule),
            "{text}"
        );
    }
    let ready = ready_text().to_string();
    assert_eq!(decode_error(&ready).map_err(|e| e.0), Err("type"));
}

#[test]
fn client_texts() {
    let ids: Vec<KeyId> = vec![id(); HAVE_MAX_IDS + 1];
    for (text, want) in [
        (
            ClientText::Ack { bytes: 16_480 },
            r#"{"type":"ack","bytes":16480}"#,
        ),
        (
            ClientText::Ack {
                bytes: (1 << 53) - 1,
            },
            r#"{"type":"ack","bytes":9007199254740991}"#,
        ),
        (
            ClientText::Clock { c: 1234.5 },
            r#"{"type":"clock","c":1234.5}"#,
        ),
        (
            ClientText::Lanes { ids: &[1, 15] },
            r#"{"type":"lanes","ids":[1,15]}"#,
        ),
        (
            ClientText::Lanes { ids: &[] },
            r#"{"type":"lanes","ids":[]}"#,
        ),
        (
            ClientText::Have {
                bankset: id(),
                key_ids: &ids[..1],
                reset: true,
            },
            r#"{"type":"have","bankset":"000102030405060708090a0b0c0d0e0f","key_ids":["000102030405060708090a0b0c0d0e0f"],"reset":true}"#,
        ),
    ] {
        assert_eq!(text.encode().as_deref(), Ok(want));
    }
    let full = ClientText::Have {
        bankset: id(),
        key_ids: &ids[..HAVE_MAX_IDS],
        reset: false,
    };
    assert!(full.encode().unwrap().len() <= CLIENT_TEXT_MAX_BYTES);
    for (text, rule) in [
        (ClientText::Ack { bytes: 1 << 53 }, "bytes"),
        (ClientText::Clock { c: -1.0 }, "c"),
        (ClientText::Clock { c: f64::NAN }, "c"),
        (ClientText::Clock { c: f64::INFINITY }, "c"),
        (ClientText::Lanes { ids: &[0] }, "ids"),
        (ClientText::Lanes { ids: &[16] }, "ids"),
        (ClientText::Lanes { ids: &[2, 2] }, "ids"),
        (
            ClientText::Have {
                bankset: id(),
                key_ids: &ids,
                reset: false,
            },
            "key_ids",
        ),
    ] {
        assert_eq!(text.encode().map_err(|e| e.0), Err(rule), "{text:?}");
    }
    assert_eq!(KEEPALIVE_TEXT, "");
}

#[test]
fn hello() {
    let base = Hello {
        credential: "token",
        client: None,
        view: None,
        sample_codecs: &[SampleCodec::Wav],
        credit: false,
    };
    let plain = concat!(
        r#"{"type":"track-hello","protocol":"render-stream-audio/1","kind":"audio","#,
        r#""formats":["gsw-audio/1"],"down_formats":[],"credential":"token","#,
        r#""audio":{"codecs":["pcm16"],"sample_codecs":["wav"]}}"#
    );
    assert_eq!(base.encode().as_deref(), Ok(plain));
    let full = Hello {
        client: Some("test-native:1.0_a"),
        view: Some(View {
            stream_id: id(),
            connection: 1,
        }),
        sample_codecs: &[SampleCodec::OggVorbis, SampleCodec::Mp3, SampleCodec::Wav],
        credit: true,
        ..base
    };
    let want = concat!(
        r#"{"type":"track-hello","protocol":"render-stream-audio/1","kind":"audio","#,
        r#""formats":["gsw-audio/1"],"down_formats":[],"credential":"token","#,
        r#""client":"test-native:1.0_a","#,
        r#""view":{"stream_id":"000102030405060708090a0b0c0d0e0f","connection":1},"#,
        r#""audio":{"codecs":["pcm16"],"sample_codecs":["ogg-vorbis","mp3","wav"],"#,
        r#""credit_bytes":65536}}"#
    );
    assert_eq!(full.encode().as_deref(), Ok(want));

    let long = "a".repeat(CLIENT_TEXT_MAX_BYTES);
    let label = "a".repeat(65);
    for (hello, rule) in [
        (
            Hello {
                credential: "",
                ..base
            },
            "credential",
        ),
        (
            Hello {
                credential: &long,
                ..base
            },
            "text-length",
        ),
        (
            Hello {
                client: Some("a b"),
                ..base
            },
            "client",
        ),
        (
            Hello {
                client: Some(&label),
                ..base
            },
            "client",
        ),
        (
            Hello {
                view: Some(View {
                    stream_id: id(),
                    connection: 0,
                }),
                ..base
            },
            "view",
        ),
    ] {
        assert_eq!(hello.encode().map_err(|e| e.0), Err(rule), "{hello:?}");
    }
}

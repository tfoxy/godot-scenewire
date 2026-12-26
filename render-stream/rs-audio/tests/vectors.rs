//! Every `keys`, `blocks` and `prefixes` vector of render-stream/protocol/audio-vectors.json.
//! `links` are host to seat and are not this crate's.

mod common;

use common::{unhex, vectors};
use render_stream_audio::{
    canonical_key, decode_block, decode_prefix, encode_block, encode_prefix, key_id, BlockContext,
    BlockKind, MediaPrefix, ProtocolError,
};
use serde_json::Value;

fn text<'a>(value: &'a Value, member: &str) -> &'a str {
    value[member]
        .as_str()
        .unwrap_or_else(|| panic!("{member}: {value}"))
}

fn int(value: &Value) -> u64 {
    value
        .as_u64()
        .or_else(|| value.as_str()?.parse().ok())
        .unwrap_or_else(|| panic!("not an integer: {value}"))
}

#[test]
fn keys() {
    let (mut valid, mut refused) = (0, 0);
    for v in vectors("keys") {
        let name = text(&v, "name");
        let params: Vec<(&str, f32)> = v["params"]
            .as_array()
            .unwrap()
            .iter()
            .map(|p| {
                let bits = u32::from_str_radix(text(p, "bits"), 16).unwrap();
                (text(p, "name"), f32::from_bits(bits))
            })
            .collect();
        let got = canonical_key(text(&v, "path"), &params);
        if v["valid"].as_bool().unwrap() {
            let key = got.unwrap_or_else(|e| panic!("{name}: {e}"));
            assert_eq!(key, text(&v, "canonical"), "{name}");
            assert_eq!(
                key_id(&key).unwrap().to_string(),
                text(&v, "key_id"),
                "{name}"
            );
            valid += 1;
        } else {
            let rule = match text(&v, "rule") {
                "key-bytes" => "key-length",
                rule => rule,
            };
            assert_eq!(got.map_err(|e| e.0), Err(rule), "{name}");
            refused += 1;
        }
    }
    println!("keys: {valid} valid, {refused} refused");
    assert!(valid > 0 && refused > 0);
}

fn block_rule(vector: &str) -> &str {
    match vector {
        "magic-0" | "magic-1" => "magic",
        "codec-reserved" | "codec-unknown" => "codec",
        "take-stream-zero" => "take-stream",
        "frames-zero" | "take-frames-over" => "take-frames",
        "lane-zero" | "lane-over" => "lane",
        "silent-with-payload" | "short-payload" | "extra-payload" | "silent-missing-flag" => {
            "payload-length"
        }
        rule => rule,
    }
}

#[test]
fn blocks() {
    let (mut valid, mut refused) = (0, 0);
    for v in vectors("blocks") {
        let name = text(&v, "name");
        let bytes = unhex(text(&v, "hex"));
        let lanes = v["lanes"].as_array().unwrap().iter().map(|l| int(l) as u8);
        let context = BlockContext::new(lanes, int(&v["lane_block_frames"]) as u16);
        let got = decode_block(&bytes, &context);
        if !v["valid"].as_bool().unwrap() {
            let rule = block_rule(text(&v, "rule"));
            assert_eq!(got.map_err(|e| e.0), Err(rule), "{name}");
            refused += 1;
            continue;
        }
        let block = got.unwrap_or_else(|e: ProtocolError| panic!("{name}: {e}"));
        let h = &v["header"];
        let header = block.header;
        let kind = match header.kind {
            BlockKind::Take => 1,
            BlockKind::Lane => 2,
        };
        let got = [
            kind,
            header.flags.into(),
            header.lane.into(),
            header.stream.into(),
            header.block.into(),
            header.frames.into(),
            header.made_us,
            header.due_us,
            header.sent_us,
        ];
        let want = [
            "kind", "flags", "lane", "stream", "block", "frames", "made_us", "due_us", "sent_us",
        ]
        .map(|member| int(&h[member]));
        assert_eq!(got, want, "{name}");
        assert_eq!(
            [int(&h["codec"]), int(&h["channels"]), int(&h["rate"])],
            [0, 2, 48_000]
        );
        assert_eq!(block.payload, unhex(text(&v, "payload")), "{name}");
        assert_eq!(
            encode_block(&header, block.payload, &context).unwrap(),
            bytes,
            "{name}"
        );
        valid += 1;
    }
    println!("blocks: {valid} valid, {refused} refused");
    assert!(valid > 0 && refused > 0);
}

#[test]
fn prefixes() {
    let (mut valid, mut refused) = (0, 0);
    for v in vectors("prefixes") {
        let name = text(&v, "name");
        let bytes = unhex(text(&v, "hex"));
        let got = decode_prefix(&bytes);
        if !v["valid"].as_bool().unwrap() {
            assert!(got.is_err(), "{name}: {got:?}");
            refused += 1;
            continue;
        }
        let prefix = got.unwrap_or_else(|e| panic!("{name}: {e}"));
        match prefix {
            MediaPrefix::Take { key_id } => {
                assert_eq!(int(&v["kind"]), 2, "{name}");
                assert_eq!(key_id.to_string(), text(&v, "key_id"), "{name}");
            }
            MediaPrefix::Lane { lane } => {
                assert_eq!(int(&v["kind"]), 3, "{name}");
                assert_eq!(u64::from(lane), int(&v["lane"]), "{name}");
            }
        }
        assert_eq!(encode_prefix(&prefix).unwrap(), bytes, "{name}");
        valid += 1;
    }
    println!("prefixes: {valid} valid, {refused} refused");
    assert!(valid > 0 && refused > 0);
}

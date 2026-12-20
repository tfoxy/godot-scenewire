use super::*;
use crate::{
    meta::{self, DecodeBufs, Decoded, TxMeta},
    validate::{Accepted, Options, Validator},
    wire,
};
use serde_json::Value as J;
use std::collections::BTreeMap;
use std::path::PathBuf;

fn protocol() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol")
}

fn vectors() -> J {
    serde_json::from_slice(&std::fs::read(protocol().join("input-echo-vectors.json")).unwrap())
        .unwrap()
}

/// A zero-block live record carrying `meta`.
fn record(meta: &str) -> Vec<u8> {
    let mut out = Vec::new();
    out.extend_from_slice(&((8 + meta.len()) as u32).to_le_bytes());
    out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    out.extend_from_slice(meta.as_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    out
}

fn decode(meta: &str) -> Result<Decoded, wire::Error> {
    let rec = record(meta);
    meta::decode_record(&rec, 0, wire::LATEST, &mut DecodeBufs::default(), &mut TxMeta::default())
}

fn opt_i64(v: &J) -> Option<i64> {
    v.as_i64()
}


fn ids(v: &J) -> Vec<i64> {
    v.as_array().unwrap().iter().map(|x| x.as_i64().unwrap()).collect()
}

/// Runs the shared matcher replay (`tests/input_echo_replay.json`), which the native and browser
/// receivers replay through their own APIs.
#[test]
fn replay_vectors() {
    let path = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("tests/input_echo_replay.json");
    let doc: J = serde_json::from_slice(&std::fs::read(path).unwrap()).unwrap();
    let cases = doc["cases"].as_array().unwrap();
    // The receivers' parity tests replay this file: it must keep every required case.
    let names: Vec<&str> = cases.iter().map(|c| c["name"].as_str().unwrap()).collect();
    for needed in [
        "run 0", "no grant", "refused gap", "basis", "stale run", "folded", "resync drop",
        "run change clears", "two viewers",
    ] {
        assert!(names.iter().any(|n| n.contains(needed)), "replay lacks a {needed} case");
    }
    for case in cases {
        let name = case["name"].as_str().unwrap();
        let mut viewers: BTreeMap<String, Matcher> = BTreeMap::new();
        for (i, step) in case["steps"].as_array().unwrap().iter().enumerate() {
            let at = format!("{name} step {i}");
            let viewer = step["viewer"].as_str().unwrap_or("a").to_string();
            let m = viewers.entry(viewer).or_default();
            match step["op"].as_str().unwrap() {
                "session" => {
                    let control = m.begin_session(
                        step["stream_id"].as_str().unwrap(),
                        step["granted"].as_bool().unwrap(),
                    );
                    assert_eq!(control.as_deref(), step["control"].as_str(), "{at}");
                }
                "run" => {
                    let control = m.set_run(step["run"].as_i64().unwrap());
                    assert_eq!(control.as_deref(), step["control"].as_str(), "{at}");
                }
                "take_control" => {
                    assert_eq!(m.take_control().as_deref(), step["control"].as_str(), "{at}");
                }
                "ready" => {
                    let ready = Ready {
                        stream_id: step["stream_id"].as_str().unwrap().as_bytes().try_into().unwrap(),
                        run: step["run"].as_i64().unwrap(),
                    };
                    assert_eq!(m.on_ready(&ready), step["ok"].as_bool().unwrap(), "{at}");
                }
                "mint" => {
                    let seq = m.mint(step["tap_us"].as_i64().unwrap(), opt_i64(&step["send_us"]));
                    assert_eq!(seq, opt_i64(&step["seq"]), "{at}");
                }
                "echo" => m.on_transaction(&Record {
                    seq_txn: step["seq_txn"].as_i64().unwrap(),
                    frame: step["frame"].as_i64().unwrap(),
                    run: step["run"].as_i64().unwrap(),
                    ids: ids(&step["ids"]),
                    verified_ids: ids(&step["verified_ids"]),
                }),
                "drop" => m.drop_transaction(step["seq_txn"].as_i64().unwrap()),
                "present" => {
                    let mut out = Vec::new();
                    m.presented(
                        step["through"].as_i64().unwrap(),
                        step["present_us"].as_i64().unwrap(),
                        &mut out,
                    );
                    let got: Vec<J> = out.iter().map(sample_json).collect();
                    assert_eq!(J::Array(got), step["samples"], "{at}");
                }
                "capacity" => {
                    assert_eq!(m.capacity() as i64, step["capacity"].as_i64().unwrap(), "{at}");
                }
                other => panic!("{at}: unknown op {other}"),
            }
        }
    }
}

/// The same replay through [`call`], step by step as the native and browser tests drive it.
#[test]
fn replay_vectors_through_call() {
    let path = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("tests/input_echo_replay.json");
    let doc: J = serde_json::from_slice(&std::fs::read(path).unwrap()).unwrap();
    for case in doc["cases"].as_array().unwrap() {
        let mut viewers: BTreeMap<String, Matcher> = BTreeMap::new();
        for (i, step) in case["steps"].as_array().unwrap().iter().enumerate() {
            let at = format!("{} step {i}", case["name"]);
            let m = viewers.entry(step["viewer"].as_str().unwrap_or("a").into()).or_default();
            let op = step["op"].as_str().unwrap();
            let input = if op == "capacity" { r#"{"op":"state"}"#.to_string() } else { step.to_string() };
            let got: J = serde_json::from_str(&call(m, input.as_bytes())).unwrap();
            assert!(got.get("error").is_none(), "{at}: {got}");
            match op {
                "session" | "run" | "take_control" => {
                    assert_eq!(got["control"], step["control"], "{at}")
                }
                "ready" => assert_eq!(got["ok"], step["ok"], "{at}"),
                "mint" => assert_eq!(got["tag"].get("seq").unwrap_or(&J::Null), &step["seq"], "{at}"),
                "present" => assert_eq!(got["samples"], step["samples"], "{at}"),
                "capacity" => assert_eq!(got["capacity"], step["capacity"], "{at}"),
                _ => assert_eq!(got, serde_json::json!({}), "{at}"),
            }
        }
    }
    let mut m = Matcher::default();
    assert!(call(&mut m, br#"{"op":"run","run":2.0}"#).contains("control"));
    assert!(call(&mut m, br#"{"op":"run","run":2.5}"#).contains("error"));
    assert!(call(&mut m, b"{\"op\":\"mint\"}").contains("error"));
    assert!(call(&mut m, b"[]").contains("error"));
}

#[test]
fn end_clears_taps_and_preserves_the_requested_run() {
    let mut m = Matcher::default();
    let id = "0123456789abcdef0123456789abcdef";
    m.begin_session(id, true);
    m.set_run(1);
    assert!(m.on_ready(&Ready { stream_id: id.as_bytes().try_into().unwrap(), run: 1 }));
    assert_eq!(m.mint(1000, None), Some(1));
    assert_eq!(call(&mut m, br#"{"op":"end"}"#), "{}");
    assert_eq!(m.mint(2000, None), None);
    assert_eq!(m.capacity(), 0);
    assert_eq!(m.stream_id(), None);
    assert!(!m.granted());
    assert_eq!(m.run(), 1);
    assert!(m.begin_session(id, true).is_some());
    assert_eq!(m.mint(3000, None), None);
}

#[test]
fn controls_match_the_contract_vectors() {
    let v = vectors();
    let id: [u8; 32] = v["control"]["stream_id"].as_str().unwrap().as_bytes().try_into().unwrap();
    assert_eq!(control(&id, 1), serde_json::to_string(&v["control"]).unwrap());
    assert_eq!(control(&id, 0), serde_json::to_string(&v["stop"]).unwrap());
}

#[test]
fn ready_and_echo_vectors_decode() {
    let v = vectors();
    let Decoded::InputEchoReady(ready) = decode(&serde_json::to_string(&v["ready"]).unwrap()).unwrap()
    else {
        panic!("ready");
    };
    assert_eq!(&ready.stream_id, b"0123456789abcdef0123456789abcdef");
    assert_eq!(ready.run, 1);
    let Decoded::InputEcho(echo) = decode(&serde_json::to_string(&v["echo"]).unwrap()).unwrap()
    else {
        panic!("echo");
    };
    assert_eq!(
        *echo,
        Record { seq_txn: 12, frame: 42, run: 1, ids: vec![1, 3], verified_ids: vec![3] }
    );
}

#[test]
fn malformed_records_are_refused() {
    let sid = "0123456789abcdef0123456789abcdef";
    let bad_ready = [
        format!(r#"{{"type":"input_echo_ready","run":1,"stream_id":"{sid}","blocks":[]}}"#),
        format!(r#"{{"type":"input_echo_ready","stream_id":"{sid}","run":0,"blocks":[]}}"#),
        format!(r#"{{"type":"input_echo_ready","stream_id":"{}","run":1,"blocks":[]}}"#, sid.to_uppercase()),
        r#"{"type":"input_echo_ready","stream_id":"0123","run":1,"blocks":[]}"#.to_string(),
        format!(r#"{{"type":"input_echo_ready","stream_id":"{sid}","run":9007199254740992,"blocks":[]}}"#),
        format!(r#"{{"type":"input_echo_ready","stream_id":"{sid}","run":1,"blocks":[1]}}"#),
    ];
    for meta in bad_ready {
        assert_eq!(decode(&meta).err().map(|e| e.code), Some("meta-schema"), "{meta}");
    }
    let many: Vec<String> = (1..=65).map(|n| n.to_string()).collect();
    let bad_echo = [
        r#"{"type":"input_echo","frame":42,"seq_txn":12,"run":1,"ids":[1],"verified_ids":[],"blocks":[]}"#.to_string(),
        r#"{"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[],"verified_ids":[],"blocks":[]}"#.to_string(),
        r#"{"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[1,1],"verified_ids":[],"blocks":[]}"#.to_string(),
        r#"{"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[0],"verified_ids":[],"blocks":[]}"#.to_string(),
        r#"{"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[1],"verified_ids":[2],"blocks":[]}"#.to_string(),
        r#"{"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[1,2],"verified_ids":[2,2],"blocks":[]}"#.to_string(),
        r#"{"type":"input_echo","seq_txn":12,"frame":42,"run":0,"ids":[1],"verified_ids":[],"blocks":[]}"#.to_string(),
        r#"{"type":"input_echo","seq_txn":0,"frame":42,"run":1,"ids":[1],"verified_ids":[],"blocks":[]}"#.to_string(),
        r#"{"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[1.5],"verified_ids":[],"blocks":[]}"#.to_string(),
        format!(r#"{{"type":"input_echo","seq_txn":12,"frame":42,"run":1,"ids":[{}],"verified_ids":[],"blocks":[]}}"#, many.join(",")),
    ];
    for meta in bad_echo {
        assert_eq!(decode(&meta).err().map(|e| e.code), Some("meta-schema"), "{meta}");
    }
    let most: Vec<String> = (1..=64).map(|n| n.to_string()).collect();
    let meta = format!(
        r#"{{"type":"input_echo","seq_txn":12,"frame":0,"run":9007199254740991,"ids":[{0}],"verified_ids":[{0}],"blocks":[]}}"#,
        most.join(",")
    );
    assert!(matches!(decode(&meta), Ok(Decoded::InputEcho(_))));
}

/// `golden` with the session's `input_echo` grant (when `grant`), its records split out, and the
/// end record dropped (a live stream has none).
fn stream(golden: &str, grant: bool) -> (Vec<u8>, Vec<Vec<u8>>) {
    let data = std::fs::read(protocol().join("golden-24").join(golden)).unwrap();
    let spans = wire::split_records(&data, 24).unwrap();
    let mut records: Vec<Vec<u8>> = spans.iter().map(|s| s.bytes(&data).to_vec()).collect();
    let session = &records[0];
    let frame = wire::frame(session, 0).unwrap();
    let mut meta = String::from_utf8(frame.meta.to_vec()).unwrap();
    if grant {
        let at = ["\"loading_previews\"", "\"client_flipbooks\"", "\"blocks\""]
            .iter()
            .find_map(|k| meta.rfind(k))
            .unwrap();
        meta.insert_str(at, "\"input_echo\":true,");
    }
    let body = &session[frame.body..];
    let mut out = Vec::new();
    out.extend_from_slice(&((4 + meta.len() + body.len()) as u32).to_le_bytes());
    out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    out.extend_from_slice(meta.as_bytes());
    out.extend_from_slice(body);
    records[0] = out.clone();
    records.remove(0);
    records.retain(|r| !wire::frame(r, 0).unwrap().meta.starts_with(b"{\"type\":\"end\""));
    (out, records)
}

fn tx_frame(rec: &[u8]) -> (i64, i64) {
    let meta: J = serde_json::from_slice(wire::frame(rec, 0).unwrap().meta).unwrap();
    (meta["seq"].as_i64().unwrap(), meta["frame"].as_i64().unwrap())
}

fn echo(seq_txn: i64, frame: i64, run: i64, ids: &str, verified: &str) -> Vec<u8> {
    record(&format!(
        r#"{{"type":"input_echo","seq_txn":{seq_txn},"frame":{frame},"run":{run},"ids":[{ids}],"verified_ids":[{verified}],"blocks":[]}}"#
    ))
}

const SID: &str = "0123456789abcdef0123456789abcdef";

fn ready(run: i64) -> Vec<u8> {
    record(&format!(r#"{{"type":"input_echo_ready","stream_id":"{SID}","run":{run},"blocks":[]}}"#))
}

#[test]
fn validator_associates_echo_records_with_their_transaction() {
    let (session, recs) = stream("rate-window2.rs24", true);
    let mut v = Validator::new(&session, 0, Options::new(24)).unwrap();
    assert!(v.session().input_echo);
    assert_eq!(v.accept(&ready(1), 0).unwrap(), Accepted::InputEchoReady { run: 1 });
    assert_eq!(v.input_echo_ready().map(|r| r.run), Some(1));
    let (s1, f1) = tx_frame(&recs[0]);
    assert_eq!(v.accept(&echo(s1, f1, 1, "1,3", "3"), 0).unwrap(), Accepted::InputEcho);
    assert!(v.input_echo().is_none());
    assert_eq!(v.accept(&recs[0], 0).unwrap(), Accepted::Transaction);
    let got = v.input_echo().unwrap();
    assert_eq!((got.seq_txn, got.ids.as_slice(), got.verified_ids.as_slice()), (s1, &[1, 3][..], &[3][..]));
    // A transaction without a record exposes none.
    assert_eq!(v.accept(&recs[1], 0).unwrap(), Accepted::Transaction);
    assert!(v.input_echo().is_none());
    // A record for another transaction is refused and changes nothing.
    let (s3, f3) = tx_frame(&recs[2]);
    v.accept(&echo(s3 + 1, f3, 1, "4", ""), 0).unwrap();
    assert_eq!(v.accept(&recs[2], 0).unwrap_err().code, "input-echo-association");
    let mut v = Validator::new(&session, 0, Options::new(24)).unwrap();
    v.accept(&recs[0], 0).unwrap();
    v.accept(&recs[1], 0).unwrap();
    v.accept(&echo(s3, f3 + 1, 1, "4", ""), 0).unwrap();
    assert_eq!(v.accept(&recs[2], 0).unwrap_err().code, "input-echo-association");
}

#[test]
fn echo_records_follow_the_associated_order() {
    let (session, recs) = stream("rate-window2.rs24", true);
    let (s1, f1) = tx_frame(&recs[0]);
    // A ready, resource or second echo record cannot interpose.
    for interposed in [ready(1), echo(s1, f1, 1, "2", "")] {
        let mut v = Validator::new(&session, 0, Options::new(24)).unwrap();
        v.accept(&echo(s1, f1, 1, "1", ""), 0).unwrap();
        assert_eq!(v.accept(&interposed, 0).unwrap_err().code, "input-echo-association");
    }
    // An orphan at the end of input.
    let mut v = Validator::new(&session, 0, Options::new(24)).unwrap();
    v.accept(&echo(s1, f1, 1, "1", ""), 0).unwrap();
    assert_eq!(v.finish().unwrap_err().code, "input-echo-association");
    // A transport skip discards the pending record with the other auxiliaries.
    v.transport_skip();
    assert!(v.finish().is_err_and(|e| e.code == "recording-incomplete"));

    // With flip-books: the echo record comes first, never after a flip-book record.
    let (session, recs) = stream("flipbook.rs24", true);
    let (s1, f1) = tx_frame(&recs[1]);
    let mut v = Validator::new(&session, 0, Options::new(24)).unwrap();
    assert_eq!(v.accept(&echo(s1, f1, 1, "1", ""), 0).unwrap(), Accepted::InputEcho);
    assert_eq!(v.accept(&recs[0], 0).unwrap(), Accepted::Flipbook);
    assert_eq!(v.accept(&recs[1], 0).unwrap(), Accepted::Transaction);
    assert_eq!(v.input_echo().map(|r| r.seq_txn), Some(s1));
    assert!(v.flipbook_record().is_some());
    let mut v = Validator::new(&session, 0, Options::new(24)).unwrap();
    v.accept(&recs[0], 0).unwrap();
    // The pending flip-book's own rule refuses the interposed record first.
    assert_eq!(
        v.accept(&echo(s1, f1, 1, "1", ""), 0).unwrap_err().code,
        "flipbook-association"
    );
}

#[test]
fn ungranted_sessions_refuse_echo_records() {
    let (session, recs) = stream("rate-window2.rs24", false);
    let mut v = Validator::new(&session, 0, Options::new(24)).unwrap();
    assert!(!v.session().input_echo);
    let (s1, f1) = tx_frame(&recs[0]);
    for rec in [ready(1), echo(s1, f1, 1, "1", "")] {
        let e = v.accept(&rec, 0).unwrap_err();
        assert_eq!((e.code, e.detail.as_str()), ("meta-schema", "input_echo without grant"));
    }
    assert_eq!(v.accept(&recs[0], 0).unwrap(), Accepted::Transaction);
}

#[test]
fn session_grant_must_be_true() {
    let (session, _) = stream("rate-window2.rs24", true);
    let frame = wire::frame(&session, 0).unwrap();
    let meta = std::str::from_utf8(frame.meta).unwrap().replace("\"input_echo\":true", "\"input_echo\":false");
    let body = &session[frame.body..];
    let mut out = Vec::new();
    out.extend_from_slice(&((4 + meta.len() + body.len()) as u32).to_le_bytes());
    out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    out.extend_from_slice(meta.as_bytes());
    out.extend_from_slice(body);
    assert_eq!(Validator::new(&out, 0, Options::new(24)).err().unwrap().code, "meta-schema");
}

#[test]
fn run_zero_allocates_nothing() {
    let mut m = Matcher::default();
    assert_eq!(m.begin_session(SID, true), None);
    assert_eq!(m.set_run(0), None);
    assert_eq!(m.mint(1, None), None);
    m.on_transaction(&Record { seq_txn: 1, frame: 1, run: 1, ids: vec![1], verified_ids: vec![] });
    let mut out = Vec::new();
    m.presented(1, 2, &mut out);
    assert!(out.is_empty() && out.capacity() == 0);
    assert_eq!(m.capacity(), 0);
    // A run that tagged taps frees its storage when it closes.
    m.set_run(1);
    m.on_ready(&Ready { stream_id: SID.as_bytes().try_into().unwrap(), run: 1 });
    assert_eq!(m.mint(10, None), Some(1));
    assert!(m.capacity() > 0);
    m.set_run(0);
    assert_eq!(m.capacity(), 0);
}

#[test]
fn outstanding_taps_are_bounded() {
    let mut m = Matcher::default();
    m.begin_session(SID, true);
    m.set_run(1);
    m.on_ready(&Ready { stream_id: SID.as_bytes().try_into().unwrap(), run: 1 });
    for n in 0..100 {
        assert_eq!(m.mint(n, None), Some(n + 1));
    }
    m.on_transaction(&Record { seq_txn: 9, frame: 9, run: 1, ids: vec![1, 36, 37, 100], verified_ids: vec![] });
    let mut out = Vec::new();
    m.presented(9, 200, &mut out);
    assert_eq!(out.iter().map(|s| s.seq).collect::<Vec<_>>(), [37, 100]);
    // Out-of-order or foreign registrations are refused.
    assert!(!m.register(1, 50, 300, None));
    assert!(!m.register(2, 101, 300, None));
    assert!(m.register(1, 105, 300, Some(310)));
}

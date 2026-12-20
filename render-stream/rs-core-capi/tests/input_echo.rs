//! Input echo through the native core: the session grant, ready and echo records fed to the
//! matcher by `Core::accept`, and the JSON operations the receiver calls.
use render_stream_core::wire;
use rs_core_capi::core::{Core, KIND_INPUT_ECHO, KIND_SESSION, KIND_TRANSACTION};
use serde_json::{json, Value as J};

const SID: &str = "0123456789abcdef0123456789abcdef";

fn record(meta: &str) -> Vec<u8> {
    let mut out = Vec::new();
    out.extend_from_slice(&((8 + meta.len()) as u32).to_le_bytes());
    out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    out.extend_from_slice(meta.as_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    out
}

/// rate-window2's session (stream ID replaced by `stream_id`, input echo granted when `grant`)
/// and its transactions.
fn stream(stream_id: &str, grant: bool) -> (Vec<u8>, Vec<Vec<u8>>) {
    let data = std::fs::read(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/../protocol/golden-24/rate-window2.rs24"
    ))
    .unwrap();
    let spans = wire::split_records(&data, 24).unwrap();
    let session = spans[0].bytes(&data);
    let frame = wire::frame(session, 0).unwrap();
    let mut meta = String::from_utf8(frame.meta.to_vec()).unwrap();
    let old: J = serde_json::from_slice(frame.meta).unwrap();
    meta = meta.replace(old["stream"]["stream_id"].as_str().unwrap(), stream_id);
    if grant {
        let at = meta.rfind("\"blocks\"").unwrap();
        meta.insert_str(at, "\"input_echo\":true,");
    }
    let body = &session[frame.body..];
    let mut out = data[..wire::MAGIC_LEN].to_vec();
    out.extend_from_slice(&((4 + meta.len() + body.len()) as u32).to_le_bytes());
    out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    out.extend_from_slice(meta.as_bytes());
    out.extend_from_slice(body);
    let txs = spans[1..4].iter().map(|s| s.bytes(&data).to_vec()).collect();
    (out, txs)
}

fn op(core: &mut Core, input: J) -> J {
    core.input_echo(input.to_string().as_bytes());
    serde_json::from_slice(&core.text).unwrap()
}

fn tx_frame(rec: &[u8]) -> (i64, i64) {
    let meta: J = serde_json::from_slice(wire::frame(rec, 0).unwrap().meta).unwrap();
    (meta["seq"].as_i64().unwrap(), meta["frame"].as_i64().unwrap())
}

#[test]
fn records_feed_the_matcher() {
    let (session, txs) = stream(SID, true);
    let mut core = Core::default();
    assert_eq!(core.session(&session, wire::MAGIC_LEN, 24), KIND_SESSION);
    assert_eq!(op(&mut core, json!({"op":"take_control"})), json!({"control": null}));
    let control = op(&mut core, json!({"op":"run","run":1}));
    assert_eq!(control["control"], format!(r#"{{"type":"input_echo","stream_id":"{SID}","run":1}}"#));
    assert_eq!(op(&mut core, json!({"op":"mint","tap_us":10,"send_us":null})), json!({"tag": null}));

    let ready = record(&format!(r#"{{"type":"input_echo_ready","stream_id":"{SID}","run":1,"blocks":[]}}"#));
    assert_eq!(core.accept(&ready, 0), KIND_INPUT_ECHO);
    let tag = op(&mut core, json!({"op":"mint","tap_us":1000,"send_us":1100}));
    assert_eq!(tag["tag"], json!({"stream_id": SID, "run": 1, "seq": 1}));
    op(&mut core, json!({"op":"mint","tap_us":2000,"send_us":null}));

    let (s1, f1) = tx_frame(&txs[0]);
    let echo = record(&format!(
        r#"{{"type":"input_echo","seq_txn":{s1},"frame":{f1},"run":1,"ids":[1,2],"verified_ids":[2]}}"#
    ).replace("]}", "],\"blocks\":[]}"));
    assert_eq!(core.accept(&echo, 0), KIND_INPUT_ECHO);
    assert_eq!(core.accept(&txs[0], 0), KIND_TRANSACTION);
    assert_eq!(op(&mut core, json!({"op":"state"}))["pending"], 2);
    let samples = op(&mut core, json!({"op":"present","through":s1,"present_us":9000}));
    assert_eq!(
        samples["samples"],
        json!([
            {"run":1,"seq":1,"tap_us":1000,"send_us":1100,"present_us":9000,"basis":"estimate"},
            {"run":1,"seq":2,"tap_us":2000,"send_us":null,"present_us":9000,"basis":"presented"},
        ])
    );

    // A reconnect with the run still active owes the new stream its control.
    let other = "fedcba9876543210fedcba9876543210";
    let (session2, _) = stream(other, true);
    assert_eq!(core.session(&session2, wire::MAGIC_LEN, 24), KIND_SESSION);
    assert_eq!(
        op(&mut core, json!({"op":"take_control"}))["control"],
        format!(r#"{{"type":"input_echo","stream_id":"{other}","run":1}}"#)
    );
    assert_eq!(op(&mut core, json!({"op":"take_control"})), json!({"control": null}));
    let state = op(&mut core, json!({"op":"state"}));
    assert_eq!((state["ready"].as_bool(), state["capacity"].as_i64()), (Some(false), Some(0)));
}

#[test]
fn ungranted_sessions_send_nothing() {
    let (session, txs) = stream(SID, false);
    let mut core = Core::default();
    core.session(&session, wire::MAGIC_LEN, 24);
    assert_eq!(op(&mut core, json!({"op":"run","run":1})), json!({"control": null}));
    let ready = record(&format!(r#"{{"type":"input_echo_ready","stream_id":"{SID}","run":1,"blocks":[]}}"#));
    assert_eq!(core.accept(&ready, 0), rs_core_capi::core::KIND_ERROR);
    assert_eq!(core.accept(&txs[0], 0), KIND_TRANSACTION);
    assert_eq!(op(&mut core, json!({"op":"mint","tap_us":1,"send_us":null})), json!({"tag": null}));
    assert_eq!(core.input_echo(b"{\"op\":\"nope\"}"), 0);
}

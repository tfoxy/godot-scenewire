//! The `canvas2d` grant (render-stream.md "Canvas 2D") against golden-24/canvas2d, through the
//! transaction fast path and the general parser.

use render_stream_core::canon;
use render_stream_core::goldens::{deep_equal, exact_blocks};
use render_stream_core::validate::{Accepted, DigestPolicy, Options, Validator};
use render_stream_core::wire::{self, Error};
use serde_json::{json, Value};
use std::path::PathBuf;

fn dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/golden-24/canvas2d")
}

fn entries(group: &str) -> Vec<Value> {
    let index: Value =
        serde_json::from_slice(&std::fs::read(dir().join("index.json")).unwrap()).unwrap();
    index[group].as_array().unwrap().clone()
}

fn read(file: &Value) -> Vec<u8> {
    std::fs::read(dir().join(file.as_str().unwrap())).unwrap()
}

fn options() -> Options {
    Options {
        digest: DigestPolicy::Deferred,
        ..Options::new(24)
    }
}

/// Every accepted transaction in its resolved form, or the first error.
fn resolve(data: &[u8], general: bool) -> Result<Vec<Value>, Error> {
    let records = wire::split_records(data, 24)?;
    let mut v = Validator::new(records[0].bytes(data), records[0].offset, options())?;
    v.set_general_parser(general);
    let mut transactions = Vec::new();
    for r in &records[1..] {
        if v.accept(r.bytes(data), r.offset)? == Accepted::Transaction {
            let st = v.state();
            let mut bytes = Vec::new();
            canon::write_state(&mut bytes, st);
            let state: Value = serde_json::from_slice(&bytes).unwrap();
            transactions.push(json!({"seq": st.seq, "frame": st.frame, "state": state}));
        }
    }
    v.finish()?;
    Ok(transactions)
}

#[test]
fn valid_recordings_resolve_to_their_companions_on_both_paths() {
    let valid = entries("valid");
    assert_eq!(valid.len(), 4);
    for entry in valid {
        let file = entry["file"].as_str().unwrap();
        let data = read(&entry["file"]);
        let expected: Value = serde_json::from_slice(&read(&entry["resolved"]["file"])).unwrap();
        for general in [false, true] {
            let transactions = resolve(&data, general).unwrap_or_else(|e| panic!("{file}: {e}"));
            let resolved =
                json!({"schema": "render-stream-24-resolved/1", "transactions": transactions});
            assert!(
                deep_equal(&resolved, &expected),
                "{file}, general {general}"
            );
        }
        let decoded = canon::decoded_recording(&data, 24).unwrap();
        let text = read(&entry["decoded"]["file"]);
        let mut expected: Value = serde_json::from_slice(&text).unwrap();
        exact_blocks(&mut expected, &text).unwrap();
        assert!(deep_equal(&decoded, &expected), "{file} decoded");
    }
}

#[test]
fn invalid_recordings_report_their_code_on_both_paths() {
    let invalid = entries("invalid");
    assert!(invalid.len() >= 62);
    let mut wrong = Vec::new();
    for entry in invalid {
        let data = read(&entry["file"]);
        let want = entry["error"].as_str().unwrap();
        for general in [false, true] {
            let got = resolve(&data, general).err();
            if got.as_ref().map(|e| e.code) != Some(want) {
                let got = got.map(|e| e.to_string());
                wrong.push(format!(
                    "{} general {general}: want {want}, got {got:?}",
                    entry["file"]
                ));
            }
        }
    }
    assert!(wrong.is_empty(), "{}", wrong.join("\n"));
}

#[test]
fn a_consumer_that_does_not_take_the_grant_refuses_the_session() {
    for entry in entries("valid") {
        let data = read(&entry["file"]);
        let first = &wire::split_records(&data, 24).unwrap()[0];
        let session = first.bytes(&data);
        let refusing = Options {
            canvas2d: false,
            ..options()
        };
        let code = |r: Result<Validator, Error>| r.err().map(|e| e.code);
        assert_eq!(
            code(Validator::new(session, first.offset, refusing)),
            Some("canvas2d-grant")
        );
        assert_eq!(
            code(Validator::new_rigid3d(session, first.offset, options())),
            Some("canvas2d-grant")
        );
        assert_eq!(code(Validator::new(session, first.offset, options())), None);
    }
}

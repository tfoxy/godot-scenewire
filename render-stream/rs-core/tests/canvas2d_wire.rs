//! The `canvas2d` grant (render-stream.md "Canvas 2D") against the golden-24/canvas2d recordings,
//! through the transaction fast path and the general parser.

use render_stream_core::canon;
use render_stream_core::goldens::{deep_equal, exact_blocks};
use render_stream_core::motion::{Change, MotionParams};
use render_stream_core::validate::{Accepted, DigestPolicy, Options, Validator};
use render_stream_core::wire::{self, Error};
use serde_json::{json, Value};
use std::path::PathBuf;

fn dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/golden-24")
}

fn entries(group: &str) -> Vec<Value> {
    let index: Value =
        serde_json::from_slice(&std::fs::read(dir().join("index.json")).unwrap()).unwrap();
    let of_this_grant = |e: &&Value| e["file"].as_str().unwrap().starts_with("canvas2d/");
    let all = index[group].as_array().unwrap();
    all.iter().filter(of_this_grant).cloned().collect()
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
    assert_eq!(valid.len(), 14);
    check_valid(valid);
}

fn check_valid(valid: Vec<Value>) {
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
        let text = read(&entry["decoded"]["file"]);
        let mut expected: Value = serde_json::from_slice(&text).unwrap();
        exact_blocks(&mut expected, &text).unwrap();
        for fast in [false, true] {
            let decoded = canon::decoded_recording_with(&data, 24, fast).unwrap();
            assert!(deep_equal(&decoded, &expected), "{file} decoded, fast {fast}");
        }
    }
}

#[test]
fn invalid_recordings_report_their_code_on_both_paths() {
    let invalid = entries("invalid");
    assert!(invalid.len() >= 123);
    check_invalid(invalid);
}

fn check_invalid(invalid: Vec<Value>) {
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

/// The same map and shading changes are legal once the version is raised.
#[test]
fn an_equal_version_change_is_accepted_at_a_raised_version() {
    for name in ["map-large-id", "shading-negative-zero"] {
        let file = format!("canvas2d/invalid/{name}-equal-version.rs24");
        let mut data = std::fs::read(dir().join(file)).unwrap();
        let records = wire::split_records(&data, 24).unwrap();
        // The patch is the third record, and its one texture entry is at version 1.
        let patch = &records[2];
        let key = br#""version":1"#;
        let at = data[patch.offset..]
            .windows(key.len())
            .position(|w| w == key)
            .unwrap();
        data[patch.offset + at + key.len() - 1] = b'2';
        for general in [false, true] {
            let transactions = resolve(&data, general).unwrap_or_else(|e| panic!("{name}: {e}"));
            assert_eq!(transactions.len(), 2, "{name}");
        }
    }
}

#[test]
fn a_consumer_that_does_not_take_the_grant_refuses_the_session() {
    for entry in entries("valid") {
        let data = read(&entry["file"]);
        let first = &wire::split_records(&data, 24).unwrap()[0];
        let session = first.bytes(&data);
        let refusing = Options {
            canvas2d: Some(0),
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
        assert_eq!(
            code(Validator::new_rigid3d_materials(
                session,
                first.offset,
                options()
            )),
            Some("canvas2d-grant")
        );
        assert_eq!(code(Validator::new(session, first.offset, options())), None);
    }
}

/// `record` with its metadata edited and each `(from, to)` value replaced once in its blocks.
fn edited(record: &[u8], edit: impl FnOnce(&mut Value), values: &[(f64, f64)]) -> Vec<u8> {
    let meta_len = u32::from_le_bytes(record[4..8].try_into().unwrap()) as usize;
    let mut meta: Value = serde_json::from_slice(&record[8..8 + meta_len]).unwrap();
    edit(&mut meta);
    let meta = serde_json::to_vec(&meta).unwrap();
    let mut blocks = record[8 + meta_len..].to_vec();
    for (from, to) in values {
        let from = from.to_le_bytes();
        let at = blocks.windows(8).position(|w| w == from).unwrap();
        blocks[at..at + 8].copy_from_slice(&to.to_le_bytes());
    }
    let mut out = ((4 + meta.len() + blocks.len()) as u32)
        .to_le_bytes()
        .to_vec();
    out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    out.extend_from_slice(&meta);
    out.extend_from_slice(&blocks);
    out
}

/// The second patch of canvas2d-small sends `g_float` = 2 and the root view. It is replayed as a
/// third patch, as it is or edited.
#[test]
fn the_root_view_and_globals_are_a_resource_change_only_when_a_value_differs() {
    let data = std::fs::read(dir().join("canvas2d/canvas2d-small.rs24")).unwrap();
    let records = wire::split_records(&data, 24).unwrap();
    type Edit = fn(&mut Value);
    let keep: Edit = |_| {};
    let cases: [(&str, Edit, &[(f64, f64)], u32); 7] = [
        ("the same root view and global", keep, &[], 0),
        (
            "mask",
            |m| m["root_view"]["canvas_cull_mask"] = json!(1),
            &[],
            Change::RESOURCE,
        ),
        ("clear colour", keep, &[(0.25, 0.75)], Change::RESOURCE),
        (
            "snap flag",
            |m| {
                m["root_view"]["snap_2d"] = json!([true, false]);
                m["unsupported"] = json!([{
                    "op": "viewport_set_snap_2d_transforms_to_pixel",
                    "item": null,
                    "reason": "snap-2d",
                }]);
            },
            &[],
            Change::RESOURCE,
        ),
        ("global value", keep, &[(2.0, 3.0)], Change::RESOURCE),
        (
            "added global",
            |m| {
                let added = json!({"name": "g_zz", "type": "rid", "n": 1, "tex": 12, "f": 1});
                m["globals"].as_array_mut().unwrap().push(added);
            },
            &[],
            Change::RESOURCE,
        ),
        (
            "removed global",
            |m| {
                // `removed_globals` goes just before `root_view`.
                let old = std::mem::take(m.as_object_mut().unwrap());
                for (key, value) in old {
                    if key == "root_view" {
                        m["removed_globals"] = json!(["g_mat2"]);
                    }
                    m[key.as_str()] = value;
                }
            },
            &[],
            Change::RESOURCE,
        ),
    ];
    for (name, edit, values, want) in cases {
        let mut v = Validator::new(records[0].bytes(&data), records[0].offset, options()).unwrap();
        v.set_motion(Some(MotionParams {
            global: [1.0, 0.0, 0.0, 1.0, 0.0, 0.0],
            size: [360.0, 640.0],
        }));
        for r in &records[1..3] {
            v.accept(r.bytes(&data), r.offset).unwrap();
        }
        let third = edited(
            records[2].bytes(&data),
            |m| {
                m["seq"] = json!(3);
                m["frame"] = json!(3);
                m["base_seq"] = json!(2);
                edit(m);
            },
            values,
        );
        v.accept(&third, records[3].offset)
            .unwrap_or_else(|e| panic!("{name}: {e}"));
        assert_eq!(v.motion().unwrap().changes, want, "{name}");
    }
}

#[test]
fn skeleton_patch_uses_fast_parser() {
    use render_stream_core::meta::{decode_record, DecodeBufs, TxMeta};
    let data = read(&json!("canvas2d/skeletons.rs24"));
    let records = wire::split_records(&data, 24).unwrap();
    for seq in [2, 6, 7, 8] {
        let mut bufs = DecodeBufs::default();
        let mut tx = TxMeta::default();
        let patch = &records[seq];
        decode_record(patch.bytes(&data), patch.offset, 24, &mut bufs, &mut tx).unwrap();
        // Only the general path allocates JSON document buffers.
        assert!(bufs.json.is_none(), "patch {seq} fell back");
    }
}

#[test]
fn damaged_pose_resyncs_at_next_full() {
    let data = read(&json!("canvas2d/skeletons.rs24"));
    let records = wire::split_records(&data, 24).unwrap();
    for general in [false, true] {
        let new = || {
            let mut v = Validator::new(records[0].bytes(&data), records[0].offset, options()).unwrap();
            v.set_general_parser(general);
            v
        };
        let (mut good, mut recovering) = (new(), new());
        for (seq, r) in records.iter().enumerate().take(11).skip(1) {
            if seq == 3 {
                // Flip the first literal in the last block, preserving the zero-run framing.
                let mut bad = r.bytes(&data).to_vec();
                let mut bufs = render_stream_core::meta::DecodeBufs::default();
                let mut tx = render_stream_core::meta::TxMeta::default();
                render_stream_core::meta::decode_record(&bad, r.offset, 24, &mut bufs, &mut tx).unwrap();
                let pos = bufs.blocks[tx.skeleton_f32.unwrap()].start;
                assert_eq!(&bad[pos..pos + 3], &[10, 1, 255]);
                bad[pos + 2] ^= 1;
                let err = recovering.accept(&bad, r.offset).err().unwrap();
                assert_eq!(err.code, "predict-check");
                assert_eq!(recovering.state().seq, 2);
                assert_eq!(recovering.prediction_history().h1(), good.prediction_history().h1());
                assert_eq!(recovering.prediction_history().h2(), good.prediction_history().h2());
                recovering.transport_skip();
            }
            good.accept(r.bytes(&data), r.offset).unwrap();
            if (3..9).contains(&seq) {
                continue;
            }
            recovering.accept(r.bytes(&data), r.offset).unwrap();
            let snapshot = |v: &Validator| {
                let mut out = Vec::new();
                canon::write_state(&mut out, v.state());
                out
            };
            assert_eq!(snapshot(&recovering), snapshot(&good));
        }
        assert_eq!(recovering.state().seq, 10);
    }
}

#[test]
fn a_light_only_patch_uses_fast_parser() {
    use render_stream_core::meta::{decode_record, DecodeBufs, TxMeta};
    let data = read(&json!("canvas2d/lights.rs24"));
    let records = wire::split_records(&data, 24).unwrap();
    let mut bufs = DecodeBufs::default();
    let mut tx = TxMeta::default();
    let patch = &records[2];
    decode_record(patch.bytes(&data), patch.offset, 24, &mut bufs, &mut tx).unwrap();
    assert!(bufs.json.is_none(), "light-only patch fell back");
    assert!(tx.items.is_empty());
    assert_eq!(tx.lights.len(), 1);
}

#[test]
fn damaged_light_resyncs_at_next_full() {
    let data = read(&json!("canvas2d/lights.rs24"));
    let records = wire::split_records(&data, 24).unwrap();
    for general in [false, true] {
        let new = || {
            let mut v = Validator::new(records[0].bytes(&data), records[0].offset, options()).unwrap();
            v.set_general_parser(general);
            v
        };
        let (mut good, mut recovering) = (new(), new());
        for (seq, r) in records.iter().enumerate().take(13).skip(1) {
            if seq == 3 {
                let mut bad = r.bytes(&data).to_vec();
                let mut bufs = render_stream_core::meta::DecodeBufs::default();
                let mut tx = render_stream_core::meta::TxMeta::default();
                render_stream_core::meta::decode_record(&bad, r.offset, 24, &mut bufs, &mut tx).unwrap();
                let pos = bufs.blocks[tx.light_f32.unwrap()].start;
                // Both run and literal lengths in this 60-byte block fit one byte.
                assert!(bad[pos + 1] > 0 && bad[pos + 1] < 128);
                bad[pos + 2] ^= 1;
                let err = recovering.accept(&bad, r.offset).err().unwrap();
                assert_eq!(err.code, "predict-check");
                assert_eq!(recovering.state().seq, 2);
                assert_eq!(recovering.prediction_history().h1(), good.prediction_history().h1());
                assert_eq!(recovering.prediction_history().h2(), good.prediction_history().h2());
                recovering.transport_skip();
            }
            good.accept(r.bytes(&data), r.offset).unwrap();
            if (3..11).contains(&seq) { continue; }
            recovering.accept(r.bytes(&data), r.offset).unwrap();
            let snapshot = |v: &Validator| {
                let mut out = Vec::new();
                canon::write_state(&mut out, v.state());
                out
            };
            assert_eq!(snapshot(&recovering), snapshot(&good));
        }
        assert_eq!(recovering.state().seq, 12);
    }
}

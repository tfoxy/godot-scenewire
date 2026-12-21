//! Validator regression tests.

use super::*;
use std::path::PathBuf;

fn protocol_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol")
}

/// Every entry `TxDelta` does not name is unchanged; every named one is where it says.
fn check_delta(prev: &ResolvedState, next: &ResolvedState, d: &TxDelta) {
    fn side<T: PartialEq + std::fmt::Debug>(
        what: &str,
        prev: &crate::state::IdTable<T>,
        next: &crate::state::IdTable<T>,
        up: &[Id],
        rm: &[Id],
    ) {
        assert!(
            up.windows(2).all(|w| w[0] < w[1]),
            "{what} upserted ascending"
        );
        assert!(
            rm.windows(2).all(|w| w[0] < w[1]),
            "{what} removed ascending"
        );
        for id in rm {
            assert!(
                prev.contains_key(id) && !next.contains_key(id),
                "{what} {id} removed"
            );
        }
        for id in up {
            assert!(next.contains_key(id), "{what} {id} upserted");
        }
        for (id, v) in next {
            if up.binary_search(id).is_err() {
                assert_eq!(prev.get(id), Some(v), "{what} {id} unchanged");
            }
        }
        for id in prev.keys() {
            if rm.binary_search(id).is_err() {
                assert!(next.contains_key(id), "{what} {id} kept");
            }
        }
    }
    side(
        "canvas",
        &prev.canvases,
        &next.canvases,
        &d.canvases_upserted,
        &d.canvases_removed,
    );
    side(
        "item",
        &prev.items,
        &next.items,
        &d.items_upserted,
        &d.items_removed,
    );
    side(
        "texture",
        &prev.textures,
        &next.textures,
        &d.textures_upserted,
        &d.textures_removed,
    );
    side(
        "mesh",
        &prev.meshes,
        &next.meshes,
        &d.meshes_upserted,
        &d.meshes_removed,
    );
    side(
        "shader",
        &prev.shaders,
        &next.shaders,
        &d.shaders_upserted,
        &d.shaders_removed,
    );
    side(
        "material",
        &prev.materials,
        &next.materials,
        &d.materials_upserted,
        &d.materials_removed,
    );
    side(
        "multimesh",
        &prev.multimeshes,
        &next.multimeshes,
        &d.multimeshes_upserted,
        &d.multimeshes_removed,
    );
    side(
        "particles",
        &prev.particles,
        &next.particles,
        &d.particles_upserted,
        &d.particles_removed,
    );
    for id in &d.items_upserted {
        if d.items_commands.binary_search(id).is_err() {
            assert_eq!(
                prev.items[id].commands, next.items[id].commands,
                "item {id} commands kept"
            );
        }
    }
    assert_eq!(
        d.defaults_changed,
        (prev.default_texture_filter, prev.default_texture_repeat)
            != (next.default_texture_filter, next.default_texture_repeat)
    );
}

fn run_with_delta_check(data: &[u8], version: u8) -> usize {
    let records = wire::split_records(data, version).unwrap();
    let mut v = Validator::new(
        records[0].bytes(data),
        records[0].offset,
        Options::new(version),
    )
    .unwrap();
    let mut prev = v.state().clone();
    let mut n = 0;
    for r in &records[1..] {
        if v.accept(r.bytes(data), r.offset).unwrap() == Accepted::Transaction {
            check_delta(&prev, v.state(), v.delta());
            prev = v.state().clone();
            n += 1;
        }
    }
    v.finish().unwrap();
    n
}

#[test]
fn parameters_only_keeps_wire_validation_and_materials_across_patches() {
    for name in ["scene-patch", "scene-inline", "draw-inline", "params"] {
        let data = std::fs::read(protocol_dir().join(format!("golden-24/{name}.rs24"))).unwrap();
        let spans = wire::split_records(&data, 24).unwrap();
        let new = || Validator::new(spans[0].bytes(&data), 8, Options::new(24)).unwrap();
        let mut original = new();
        let mut local = new().parameters_only();
        let mut seen = 0;
        for span in &spans[1..] {
            let record = span.bytes(&data);
            let accepted = original.accept(record, span.offset).unwrap();
            assert_eq!(local.accept(record, span.offset).unwrap(), accepted);
            if accepted != Accepted::Transaction {
                continue;
            }
            assert_eq!(local.names_len(), original.names_len());
            assert_eq!(local.state().materials, original.state().materials);
            for (&id, s) in original.state().shaders.iter() {
                let mut expected = s.clone();
                assert_eq!(
                    local.state().withheld_shaders.contains(&id),
                    s.source == Some(ShaderSource::Withheld),
                );
                expected.source = None;
                expected.hash = None;
                expected.payload_bytes = 0;
                assert_eq!(local.state().shaders[&id], expected);
                seen += usize::from(s.hash.is_some());
            }
            assert!(local.accept(&[], span.offset).is_err());
            assert!(local.state().shaders.values().all(|s| s.hash.is_none()));
        }
        local.finish().unwrap();
        assert!(seen > 0, "{name}");
    }
}

#[test]
fn goldens_pass() {
    let dir = protocol_dir();
    let read = |rel: &str| std::fs::read(dir.join(rel)).ok();
    let checks = crate::goldens::run_all(&read, None, crate::goldens::GoldenOptions::default());
    let failed: Vec<_> = checks
        .iter()
        .filter(|c| !c.ok)
        .map(|c| format!("{} ({})", c.name, c.detail))
        .collect();
    assert!(checks.len() > 500, "{} checks", checks.len());
    assert!(failed.is_empty(), "{failed:#?}");
}

#[test]
fn skip_payload_hash_sabotage_is_caught() {
    let dir = protocol_dir();
    let read = |rel: &str| std::fs::read(dir.join(rel)).ok();
    let opts = crate::goldens::GoldenOptions {
        verify_payload_hashes: false,
        ..Default::default()
    };
    let checks = crate::goldens::run_all(&read, Some(24), opts);
    let failed: Vec<_> = checks
        .iter()
        .filter(|c| !c.ok)
        .map(|c| c.name.as_str())
        .collect();
    assert!(failed.iter().any(|name| name.contains("invalid/resource-hash.rs24")), "{failed:?}");
}

#[test]
fn delta_names_every_change_in_the_goldens() {
    let dir = protocol_dir();
    for file in ["draw-patch", "scene-patch", "scene-full", "scene-inline"] {
        let data = std::fs::read(dir.join(format!("golden-24/{file}.rs24"))).unwrap();
        assert!(run_with_delta_check(&data, 24) > 0);
    }
}

/// The gate 7 bench inputs, when present (build artifacts, not in the repository).
#[test]
fn delta_names_every_change_in_real_recordings() {
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .join("../../artifacts/render-stream/gate7/g7x/inputs");
    for p in [
        "pace/capture/recording-patch.rs2",
        "scene/capture/recording-patch.rs2",
        "hd/capture/recording-patch.rs2",
    ] {
        let Ok(data) = std::fs::read(root.join(p)) else {
            continue;
        };
        let v = wire::version_of_magic(&data).unwrap();
        assert!(run_with_delta_check(&data, v) > 0);
    }
}

/// Replaces a record's meta text, keeping its blocks.
fn with_meta(rec: &[u8], meta: &str) -> Vec<u8> {
    let meta_len = wire::le_u32(rec, 4) as usize;
    let rest = &rec[8 + meta_len..];
    let mut out = Vec::new();
    out.extend_from_slice(&((4 + meta.len() + rest.len()) as u32).to_le_bytes());
    out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    out.extend_from_slice(meta.as_bytes());
    out.extend_from_slice(rest);
    out
}

fn meta_of(rec: &[u8]) -> &str {
    let meta_len = wire::le_u32(rec, 4) as usize;
    std::str::from_utf8(&rec[8..8 + meta_len]).unwrap()
}

#[test]
fn failed_accept_leaves_state_untouched() {
    // Before every transaction of the /24 draw patch and full streams, try a copy with a broken
    // unsupported list (rejected after apply, so the rollback runs): the stream must then
    // resolve exactly as the clean one.
    for f in ["patch", "full"] {
        let data = std::fs::read(protocol_dir().join(format!("golden-24/draw-{f}.rs24"))).unwrap();
        let records = wire::split_records(&data, 24).unwrap();
        let resolve = |broken_at: Option<usize>| -> Vec<String> {
            let mut v = Validator::new(records[0].bytes(&data), 8, Options::new(24)).unwrap();
            let mut out = Vec::new();
            for (i, r) in records.iter().enumerate().skip(1) {
                let rec = r.bytes(&data);
                if Some(i) == broken_at {
                    let broken = meta_of(rec).replacen(
                        "\"unsupported\":[",
                        "\"unsupported\":[{\"op\":\"x\",\"item\":1,\"reason\":\"draw-index-tie\"},",
                        1,
                    );
                    let err = v.accept(&with_meta(rec, &broken), r.offset).unwrap_err();
                    assert_eq!(err.code, "unsupported-mismatch", "{err}");
                }
                if v.accept(rec, r.offset).unwrap() == Accepted::Transaction {
                    out.push(crate::canon::transaction_json(v.state()));
                }
            }
            out
        };
        let clean = resolve(None);
        for (target, r) in records.iter().enumerate().skip(1) {
            if meta_of(r.bytes(&data)).starts_with("{\"type\":\"transaction\"") {
                assert_eq!(
                    resolve(Some(target)),
                    clean,
                    "{f}: rejected copy before record {target}"
                );
            }
        }
    }
}

#[test]
fn parent_cycle_is_reported() {
    let data = std::fs::read(protocol_dir().join("golden-24/draw-full.rs24")).unwrap();
    let records = wire::split_records(&data, 24).unwrap();
    let mut v = Validator::new(records[0].bytes(&data), 8, Options::new(24)).unwrap();
    let rec = records[1].bytes(&data);
    let mut meta: serde_json::Value = serde_json::from_str(meta_of(rec)).unwrap();
    // Two items under canvases become each other's parent and child.
    let pair: Vec<(u64, u64)> = meta["items"]
        .as_array()
        .unwrap()
        .iter()
        .filter(|it| it["parent"]["kind"] == "canvas")
        .map(|it| {
            (
                it["id"].as_u64().unwrap(),
                it["parent"]["id"].as_u64().unwrap(),
            )
        })
        .take(2)
        .collect();
    assert_eq!(pair.len(), 2, "two items under canvases");
    let ((x, cx), (p, cp)) = (pair[0], pair[1]);
    for it in meta["items"].as_array_mut().unwrap() {
        if it["id"] == x {
            it["parent"] = serde_json::json!({"kind": "item", "id": p});
            it["children"].as_array_mut().unwrap().push(p.into());
        }
        if it["id"] == p {
            it["parent"] = serde_json::json!({"kind": "item", "id": x});
            it["children"].as_array_mut().unwrap().push(x.into());
        }
    }
    for c in meta["canvases"].as_array_mut().unwrap() {
        if c["id"] == cx || c["id"] == cp {
            c["items"]
                .as_array_mut()
                .unwrap()
                .retain(|i| *i != x && *i != p);
        }
    }
    let err = v
        .accept(&with_meta(rec, &meta.to_string()), records[1].offset)
        .unwrap_err();
    assert_eq!(err.code, "parent-cycle", "{err}");
}

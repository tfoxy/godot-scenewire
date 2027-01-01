use crate::validate::{validate_recording, Accepted, Options, Validator};
use crate::wire;
use std::path::PathBuf;

fn golden(rel: &str) -> Vec<u8> {
    let base = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol");
    std::fs::read(base.join(rel)).unwrap_or_else(|e| panic!("{rel}: {e}"))
}

/// `data` with `rec` inserted as record `at` (the end record's bytes_total following).
fn insert(data: &[u8], at: usize, rec: &[u8]) -> Vec<u8> {
    let spans = wire::split_records(data, 24).unwrap();
    let mut out = wire::magic(24).to_vec();
    for (i, span) in spans.iter().enumerate() {
        if i == at {
            out.extend_from_slice(rec);
        }
        if i + 1 == spans.len() {
            crate::predict::fix_end(span.bytes(data), &[rec.len()], &[], &mut out);
        } else {
            out.extend_from_slice(span.bytes(data));
        }
    }
    out
}

fn record(meta: &str) -> Vec<u8> {
    let mut out = Vec::new();
    crate::predict::make_record(&mut out, &[meta.as_bytes()], &0u32.to_le_bytes());
    out
}

/// The record index of transaction `seq`.
fn tx_index(data: &[u8], seq: i64) -> usize {
    let spans = wire::split_records(data, 24).unwrap();
    let needle = format!("{{\"type\":\"transaction\",\"seq\":{seq},");
    spans
        .iter()
        .position(|s| {
            let r = s.bytes(data);
            r[8..].starts_with(needle.as_bytes())
        })
        .unwrap()
}

/// `hint-meta` reaches entries a transaction does not carry: a hint made after seq 13 that
/// disagrees with texture 5 (which seq 13 set and patch seq 14 leaves alone) fails seq 14.
#[test]
fn a_fresh_hint_is_checked_against_the_whole_state() {
    let hints = golden("golden-24/hints.rs24");
    let c = "010fa78f5252bba55d7f689e94974819078dbe444ca78233993e50f709184047";
    let hint = |w: u32| {
        record(&format!(
            "{{\"type\":\"resource_hint\",\"hash\":\"{c}\",\"kind\":\"texture\",\"format\":\"LA8\",\"source_format\":null,\"width\":{w},\"height\":4,\"mipmaps\":false,\"payload_bytes\":137,\"variants\":[],\"path\":null,\"cause\":\"create\",\"priority\":9,\"blocks\":[]}}"
        ))
    };
    let at = tx_index(&hints, 14);
    let good = insert(&hints, at, &hint(4));
    validate_recording(&good, Options::new(24)).expect("an agreeing hint is valid");
    let bad = insert(&hints, at, &hint(5));
    let got = crate::goldens::first_failure(&bad, Options::new(24)).expect("fails");
    assert_eq!((got.0.code, got.2), ("hint-meta", Some(14)), "{}", got.0);
    // Unhinted again before seq 14, it is not checked.
    let unhint = record(&format!(
        "{{\"type\":\"resource_unhint\",\"hash\":\"{c}\",\"blocks\":[]}}"
    ));
    let gone = insert(&bad, at + 1, &unhint);
    validate_recording(&gone, Options::new(24)).expect("unhinted before the transaction");
}

#[test]
fn uastc_hint_opacity_must_agree_with_the_transaction() {
    let data = golden("golden-24/uastc-opacity.rs24");
    let spans = wire::split_records(&data, 24).unwrap();
    let session = spans[0];
    let resource = spans[1];
    let tx = spans[2];
    let tx_bytes = tx.bytes(&data);
    let meta_len = wire::le_u32(tx_bytes, 4) as usize;
    let meta: serde_json::Value = serde_json::from_slice(&tx_bytes[8..8 + meta_len]).unwrap();
    let texture = &meta["textures"][0];
    assert_eq!(texture["variants"][0]["encoding"], "uastc");
    assert!(texture["variants"][0]["opacity"].is_object());
    let mut hint = serde_json::json!({
        "type": "resource_hint",
        "hash": texture["hash"],
        "kind": "texture",
        "format": texture["format"],
        "source_format": texture["source_format"],
        "width": texture["width"],
        "height": texture["height"],
        "mipmaps": texture["mipmaps"],
        "payload_bytes": texture["payload_bytes"],
        "variants": texture["variants"],
        "path": null,
        "cause": "warm",
        "priority": 0,
        "blocks": [],
    });
    let accept = |hint: &serde_json::Value| {
        let mut validator =
            Validator::new(session.bytes(&data), session.offset, Options::new(24)).unwrap();
        let record = record(&hint.to_string());
        assert!(matches!(
            validator.accept(&record, resource.offset).unwrap(),
            Accepted::ResourceHint { .. }
        ));
        validator
            .accept(resource.bytes(&data), resource.offset + record.len())
            .unwrap();
        validator.accept(tx_bytes, tx.offset + record.len())
    };
    assert!(matches!(accept(&hint).unwrap(), Accepted::Transaction));
    hint["variants"][0]
        .as_object_mut()
        .unwrap()
        .shift_remove("opacity");
    let Err(error) = accept(&hint) else {
        panic!("a UASTC hint without the transaction's opacity reference was accepted");
    };
    assert_eq!(error.code, "hint-meta", "{error}");
}

/// A hint can advertise the compressed body before the transaction's pending variant resolves.
#[test]
fn hint_selection_waits_for_pending_variant() {
    use crate::delivery::DeliveryPrefs;
    let pending = golden("golden-24/astc-pending-ready.rs24");
    let hinted = golden("golden-24/astc-hinted.rs24");
    let spans = wire::split_records(&pending, 24).unwrap();
    let hint_spans = wire::split_records(&hinted, 24).unwrap();
    let mut validator = Validator::new(spans[0].bytes(&pending), 8, Options::new(24)).unwrap();
    let mut hint: serde_json::Value = serde_json::from_slice(
        wire::frame(hint_spans[1].bytes(&hinted), 0).unwrap().meta,
    )
    .unwrap();
    hint["variants"][0]
        .as_object_mut()
        .unwrap()
        .shift_remove("opacity");
    let Accepted::ResourceHint { hash } = validator
        .accept(&record(&hint.to_string()), hint_spans[1].offset)
        .unwrap()
    else {
        panic!("expected hint")
    };
    let variant = validator.hint(&hash).unwrap().variants[0].hash;
    let mut delivery = DeliveryPrefs::parse("astc,decoded", "astc").unwrap();
    delivery.astc_session = true;
    let selected = Some((variant, "astc", 369));
    assert_eq!(validator.hint_select(&hash, &delivery), selected);
    validator
        .accept(spans[1].bytes(&pending), spans[1].offset)
        .unwrap();
    assert_eq!(validator.hint_select(&hash, &delivery), None);
    validator
        .accept(spans[2].bytes(&pending), spans[2].offset)
        .unwrap();
    assert_eq!(validator.hint_select(&hash, &delivery), selected);
}

use crate::{goldens, validate::{Options, Validator}, wire};
use crate::apply::{Applier, Viewport};
use std::path::PathBuf;

fn recording(name: &str) -> Vec<u8> {
    std::fs::read(PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/golden-21").join(name)).unwrap()
}

#[test]
fn preview_goldens() {
    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol");
    let read = |path: &str| std::fs::read(root.join(path)).ok();
    let checks = goldens::run_golden(21, &read, Default::default());
    let failed: Vec<_> = checks.iter().filter(|c| !c.ok).collect();
    assert!(failed.is_empty(), "{failed:?}");
}

#[test]
fn preview_store_replaces_and_prunes_without_drawing() {
    let data = recording("replacement.rs21");
    let spans = wire::split_records(&data, 21).unwrap();
    let mut v = Validator::new(spans[0].bytes(&data), 8, Options::new(21)).unwrap();
    let mut a = Applier::new(Viewport { width: 16, height: 16, clear: [0.;4], global_xform: [1.,0.,0.,1.,0.,0.], cull_mask: u32::MAX, format: gsw_canvas_draw_list::Format::Rgba8 });
    for span in &spans[1..4] {
        let accepted = v.accept(span.bytes(&data), span.offset).unwrap();
        a.accept_loading_previews(&v, accepted);
    }
    let p = v.loading_preview().unwrap();
    assert_eq!(a.loading_preview(&p.hash).unwrap().rgba, [9,8,7,6]);
    assert_eq!(a.loading_preview_revision(), 2);
    assert!(a.list.draws.is_empty());
}

fn repack(record: &[u8], change: impl FnOnce(&mut serde_json::Value)) -> Vec<u8> {
    let n = wire::le_u32(record, 4) as usize;
    let mut meta: serde_json::Value = serde_json::from_slice(&record[8..8+n]).unwrap();
    change(&mut meta);
    let text = meta.to_string();
    let mut out = Vec::new();
    crate::predict::make_record(&mut out, &[text.as_bytes()], &record[8+n..]);
    out
}

#[test]
fn preview_lifetime_tracks_hints_and_decoded_images() {
    let data = recording("hinted.rs21");
    let spans = wire::split_records(&data, 21).unwrap();
    let mut v = Validator::new(spans[0].bytes(&data), 8, Options::new(21)).unwrap();
    let mut a = Applier::new(Viewport { width:16, height:16, clear:[0.;4], global_xform:[1.,0.,0.,1.,0.,0.], cull_mask:u32::MAX, format:gsw_canvas_draw_list::Format::Rgba8 });
    for span in &spans[1..3] {
        let accepted = v.accept(span.bytes(&data), span.offset).unwrap();
        a.accept_loading_previews(&v, accepted);
    }
    let hash = v.loading_preview().unwrap().hash;
    assert!(a.loading_preview(&hash).is_some(), "hint alone retains preview");
    let tx = spans[3].bytes(&data);
    let accepted = v.accept(tx, 0).unwrap();
    a.accept_loading_previews(&v, accepted);
    let unhint = format!("{{\"type\":\"resource_unhint\",\"hash\":\"{}\",\"blocks\":[]}}", hash.to_hex());
    let mut rec = Vec::new();
    crate::predict::make_record(&mut rec, &[unhint.as_bytes()], &[0,0,0,0]);
    let accepted = v.accept(&rec, 0).unwrap();
    a.accept_loading_previews(&v, accepted);
    assert!(a.loading_preview(&hash).is_some(), "resolved image retains preview after unhint");
    let tx2 = repack(tx, |m| {
        m["seq"] = 2.into(); m["frame"] = 2.into();
        for t in m["textures"].as_array_mut().unwrap() {
            if t["hash"] == hash.to_hex() { t["hash"] = "ab".repeat(32).into(); t["version"] = 2.into(); }
        }
    });
    let accepted = v.accept(&tx2, 0).unwrap();
    a.accept_loading_previews(&v, accepted);
    assert!(a.loading_preview(&hash).is_none(), "last decoded name removed");
    assert_eq!(a.loading_preview_revision(), 2);
}

#[test]
fn preview_without_grant_and_failures_leave_state_unchanged() {
    let data = recording("one.rs21");
    let spans = wire::split_records(&data, 21).unwrap();
    let mut v = Validator::new(spans[0].bytes(&data), 8, Options::new(21)).unwrap();
    v.accept(spans[1].bytes(&data), 0).unwrap();
    let preview = spans[2].bytes(&data);
    let bad = repack(preview, |m| m["hash"] = "ab".repeat(32).into());
    assert_eq!(v.accept(&bad, 0).unwrap_err().code, "preview-unknown");
    assert!(v.loading_preview().is_none());
    v.accept(preview, 0).unwrap();
    assert_eq!(v.loading_preview().unwrap().rgba, [1,2,3,4]);
    assert_eq!(v.state().seq, 1);
}

#[test]
fn region_key_orders_rounds_and_clamps_logical_pixels() {
    use crate::meta::preview_region_key as key;
    assert_eq!(key([1.2,2.7,4.1,6.2], [10,10]), Some([1,2,4,5]));
    assert_eq!(key([4.1,6.2,1.2,2.7], [10,10]), Some([1,2,4,5]));
    assert_eq!(key([-1.2,8.1,11.5,12.], [10,10]), Some([0,8,10,2]));
    assert_eq!(key([9.,9.,10.,10.], [10,10]), Some([9,9,1,1]));
    assert_eq!(key([10.,0.,11.,1.], [10,10]), None);
    assert_eq!(key([0.,0.,f64::NAN,1.], [10,10]), None);
}

#[test]
fn page_and_region_previews_have_independent_keys_and_revisions() {
    let data = recording("one.rs21");
    let spans = wire::split_records(&data, 21).unwrap();
    let mut v = Validator::new(spans[0].bytes(&data), 8, Options::new(21)).unwrap();
    let mut a = Applier::new(Viewport { width:16, height:16, clear:[0.;4], global_xform:[1.,0.,0.,1.,0.,0.], cull_mask:u32::MAX, format:gsw_canvas_draw_list::Format::Rgba8 });
    for span in &spans[1..3] {
        let accepted = v.accept(span.bytes(&data), span.offset).unwrap();
        a.accept_loading_previews(&v, accepted);
    }
    let hash = v.loading_preview().unwrap().hash;
    let region = repack(spans[2].bytes(&data), |m| m["region"] = serde_json::json!([0,0,1,1]));
    let accepted = v.accept(&region, 0).unwrap();
    a.accept_loading_previews(&v, accepted);
    assert!(a.loading_preview(&hash).is_some());
    assert!(a.loading_preview_region(&hash, Some([0,0,1,1])).is_some());
    assert_eq!(a.loading_preview_revision(), 2);
    let oversized = repack(&region, |m| m["region"] = serde_json::json!([99999,0,1,1]));
    assert_eq!(v.accept(&oversized, 0).unwrap_err().code, "preview-region");
    assert_eq!(a.loading_preview_revision(), 2);
    let mut replacement = region.clone();
    *replacement.last_mut().unwrap() = 99;
    let accepted = v.accept(&replacement, 0).unwrap();
    a.accept_loading_previews(&v, accepted);
    assert_eq!(a.loading_preview_region(&hash, Some([0,0,1,1])).unwrap().rgba, [1,2,3,99]);
    assert_eq!(a.loading_preview(&hash).unwrap().rgba, [1,2,3,4]);
    assert_eq!(a.loading_preview_revision(), 3);
    let removed = repack(spans[1].bytes(&data), |m| {
        m["seq"] = 2.into(); m["frame"] = 2.into();
        for t in m["textures"].as_array_mut().unwrap() {
            if t["hash"] == hash.to_hex() { t["hash"] = "ab".repeat(32).into(); t["version"] = 2.into(); }
        }
    });
    let accepted = v.accept(&removed, 0).unwrap();
    a.accept_loading_previews(&v, accepted);
    assert!(a.loading_preview(&hash).is_none());
    assert!(a.loading_preview_region(&hash, Some([0,0,1,1])).is_none());
    assert_eq!(a.loading_preview_revision(), 4);
}

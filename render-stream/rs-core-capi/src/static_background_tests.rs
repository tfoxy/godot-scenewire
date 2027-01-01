use super::*;
use crate::core::{KIND_ITEM_META, KIND_SESSION, KIND_TRANSACTION};
use crate::ops;
use render_stream_core::{item_meta::STATIC_BACKGROUND_GROUP, wire};
use serde_json::{json, Value};

fn metadata(fields: bool, group: Option<&str>) -> Vec<u8> {
    let mut row = "1".to_string();
    let fields = if fields {
        row.push_str(r#","123",0"#);
        r#"["instance_id","mouse_filter"]"#
    } else {
        "[]"
    };
    let groups = group.map_or("[]".into(), |g| {
        row.push_str(",1");
        format!(r#"["{g}"]"#)
    });
    let json = format!(
        r#"{{"type":"item_meta","form":"full","grant":{{"fields":{fields},"groups":{groups},"meta_keys":[]}},"strings_from":0,"strings":[],"items":[[{row}]],"blocks":[]}}"#
    );
    let mut record = Vec::new();
    record.extend((json.len() as u32 + 8).to_le_bytes());
    record.extend((json.len() as u32).to_le_bytes());
    record.extend(json.as_bytes());
    record.extend(0u32.to_le_bytes());
    record
}

fn draw_ticket(c: &Core) -> Option<u64> {
    let w = &c.ops.words;
    let n = w.len();
    (n >= 27 && w[n - 27] == ops::BackgroundOp::Bake as u32)
        .then(|| u64::from(w[n - 2]) | (u64::from(w[n - 1]) << 32))
}

fn draw(c: &mut Core) -> bool {
    assert!(!c.ops.words.ends_with(&[ops::BackgroundOp::Show as u32]));
    let Some(ticket) = draw_ticket(c) else {
        return false;
    };
    assert!(c.planner.report_background(ticket, true, &mut c.ops));
    c.ops.words == [ops::BackgroundOp::Show as u32]
}

#[test]
fn static_background_replays_unrelated_metadata_without_movement() {
    let data = include_bytes!("../../protocol/golden-24/item-meta.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    assert_eq!(spans.len(), 40);
    for enabled in [false, true] {
        let mut c = Core::new();
        assert!(c.set_static_background(enabled));
        assert_eq!(c.session(data, spans[0].offset, 24), KIND_SESSION);
        c.begin_session();
        for (i, span) in spans.iter().enumerate().skip(1) {
            let kind = c.accept(data, span.offset);
            assert_ne!(
                kind,
                crate::core::KIND_ERROR,
                "enabled={enabled}, record {i}"
            );
            if kind == KIND_TRANSACTION {
                // The recording supplies the metadata, without the external image store.
                let stats: Value =
                    serde_json::from_str(&c.planner.background.as_ref().unwrap().stats()).unwrap();
                assert_eq!(stats["background"]["markedRoots"], json!([]));
            }
        }
    }
}

#[test]
fn static_background_with_movement_negotiates_only_the_standard_group() {
    let data = include_bytes!("../../protocol/golden-24/rate-window2.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    for (movement, fields, group) in [
        (true, true, Some(STATIC_BACKGROUND_GROUP)),
        (true, true, None),
        (true, false, Some(STATIC_BACKGROUND_GROUP)),
        (false, false, Some(STATIC_BACKGROUND_GROUP)),
    ] {
        let mut c = Core::new();
        if movement {
            c.movement_request("enable");
        }
        assert!(c.set_static_background(false));
        assert_eq!(c.session(data, spans[0].offset, 24), KIND_SESSION);
        c.begin_session();
        assert_eq!(c.accept(&metadata(fields, group), 0), KIND_ITEM_META);
        assert_eq!(c.accept(data, spans[1].offset), KIND_TRANSACTION);
        c.apply().unwrap();
        assert!(!draw(&mut c));
        assert!(c.set_static_background(true));
        c.apply().unwrap();
        assert_eq!(draw(&mut c), group.is_some());
        let stats: Value =
            serde_json::from_str(&c.planner.background.as_ref().unwrap().stats()).unwrap();
        assert_eq!(
            stats["background"]["markedRoots"],
            if group.is_some() {
                json!([1])
            } else {
                json!([])
            }
        );
        if movement && fields {
            c.movement_request(r#"{"op":"roots","ids":["123"]}"#);
            let roots: Value = serde_json::from_slice(&c.text).unwrap();
            let request = json!({"op":"replace","frame":1,"rows":[{"instanceId":"123","root":"1",
                "itemGeneration":roots[0]["itemGeneration"],"handle":"1","generation":1,"flags":3,
                "bounds":[0,0,4,4],"pose":[1,0,0,1,0,0],"drawn":[1,0,0,1,5,0],"raised":false,"order":0}]});
            assert!(c.movement_request(&request.to_string()));
            assert_eq!(c.text, b"true");
            assert_eq!(
                c.ops.words.contains(&(ops::BackgroundOp::Release as u32)),
                group.is_some()
            );
            c.apply().unwrap();
            assert!(!draw(&mut c));
            c.movement_request(r#"{"op":"clear"}"#);
            c.apply().unwrap();
            assert_eq!(draw(&mut c), group.is_some());
        }
        assert!(c.set_static_background(false));
        assert_eq!(
            c.ops.words.contains(&(ops::BackgroundOp::Release as u32)),
            group.is_some()
        );
        c.apply().unwrap();
        assert!(!draw(&mut c));
    }
}

#[test]
fn static_background_c_api_reports_only_the_current_draw() {
    let data = include_bytes!("../../protocol/golden-24/rate-window2.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    unsafe {
        let h = rsc_new();
        assert_eq!(rsc_set_static_background(h, 1), 1);
        let c = &mut (*h).core;
        assert_eq!(c.session(data, spans[0].offset, 24), KIND_SESSION);
        c.begin_session();
        assert_eq!(
            c.accept(&metadata(false, Some(STATIC_BACKGROUND_GROUP)), 0),
            KIND_ITEM_META
        );
        assert_eq!(c.accept(data, spans[1].offset), KIND_TRANSACTION);
        c.apply().unwrap();
        let t = draw_ticket(c).unwrap();
        assert_eq!(rsc_background_drawn(h, t, 0), 1);
        assert!((*h)
            .core
            .ops
            .words
            .contains(&(ops::BackgroundOp::Release as u32)));
        (*h).core.apply().unwrap();
        let next = draw_ticket(&(*h).core).unwrap();
        assert_eq!(rsc_background_drawn(h, t, 1), 0);
        assert_eq!(rsc_set_static_background(h, 0), 1);
        assert_eq!(rsc_background_drawn(h, next, 1), 0);
        assert_eq!(rsc_set_static_background(h, 1), 1);
        (*h).core.apply().unwrap();
        let last = draw_ticket(&(*h).core).unwrap();
        assert_eq!(rsc_background_drawn(h, last, 1), 1);
        assert_eq!((*h).core.ops.words, [ops::BackgroundOp::Show as u32]);
        assert_eq!(rsc_background_drawn(h, last, 1), 0);
        rsc_free(h);
    }
}

#[test]
fn static_background_c_api_requires_pre_session_opt_in() {
    let data = include_bytes!("../../protocol/golden-24/rate-window2.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    unsafe {
        let h = rsc_new();
        assert_eq!(rsc_static_background_stats(h), 0);
        let c = &mut (*h).core;
        c.movement_request("enable");
        assert_eq!(c.session(data, spans[0].offset, 24), KIND_SESSION);
        assert_eq!(
            c.accept(&metadata(true, Some(STATIC_BACKGROUND_GROUP)), 0),
            0
        );
        assert_eq!(rsc_set_static_background(h, 1), 0);
        rsc_free(h);

        // Omitting needs parameters-only playback, and neither option joins the other.
        let h = rsc_new();
        assert_eq!(rsc_enable_omit_missing(h), 0);
        assert_eq!(rsc_enable_parameters_only(h), 1);
        assert_eq!(rsc_enable_omit_missing(h), 1);
        assert_eq!(rsc_set_static_background(h, 1), 0);
        assert_eq!(rsc_mark_missing(h, b"nohash".as_ptr(), 6), 0);
        rsc_free(h);

        let h = rsc_new();
        assert_eq!(rsc_set_static_background(h, 0), 1);
        assert_eq!(rsc_enable_parameters_only(h), 1);
        assert_eq!(rsc_enable_omit_missing(h), 0);
        rsc_free(h);

        let h = rsc_new();
        assert_eq!(rsc_set_static_background(h, 0), 1);
        assert_eq!(rsc_static_background_stats(h), 1);
        let c = &mut (*h).core;
        assert_eq!(c.session(data, spans[0].offset, 24), KIND_SESSION);
        assert_eq!(c.accept(&metadata(false, Some("other")), 0), KIND_ITEM_META);
        let stats: Value =
            serde_json::from_str(&c.planner.background.as_ref().unwrap().stats()).unwrap();
        assert_eq!(stats["background"]["markedRoots"], json!([]));
        rsc_free(h);
    }
}

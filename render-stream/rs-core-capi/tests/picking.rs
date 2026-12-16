//! Native GUI queries share the web's tree picker without a second per-frame applier.
use gsw_canvas_draw_list::Format;
use render_stream_core::apply::overrides::{PickOrder, HIT_IGNORE, HIT_INPUT};
use render_stream_core::apply::{Applier, Viewport};
use render_stream_core::validate::{Options, Validator};
use render_stream_core::wire;
use rs_core_capi::*;

fn fixture() -> (Vec<u8>, Vec<u8>) {
    let data = std::fs::read(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/../protocol/golden-24/draw-full.rs24"
    ))
    .unwrap();
    let spans = wire::split_records(&data, 24).unwrap();
    let session = spans[0].bytes(&data).to_vec();
    let rec = spans[1].bytes(&data);
    let frame = wire::frame(rec, 0).unwrap();
    let mut meta: serde_json::Value = serde_json::from_slice(frame.meta).unwrap();
    let items = meta["items"].as_array_mut().unwrap();
    for (i, item) in items.iter_mut().enumerate() {
        item["visible"] = (i < 3).into();
        item["custom_rect"] = true.into();
        item["clip"] = (i == 0).into();
        item["parent"] = if i == 1 {
            serde_json::json!({"kind":"item", "id":1})
        } else {
            serde_json::json!({"kind":"canvas", "id":1})
        };
        item["children"] = if i == 0 {
            serde_json::json!([2])
        } else {
            serde_json::json!([])
        };
    }
    meta["canvases"][0]["items"] = serde_json::json!([1, 3, 4, 5]);
    let mut body = rec[frame.body..].to_vec();
    // item_f32 is block 0: count, byte length, then 18 floats per item.
    for i in 0..3 {
        let values: [f32; 18] = [
            1.,
            0.,
            0.,
            1.,
            if i == 1 { 80. } else { 0. },
            0.,
            1.,
            1.,
            1.,
            1.,
            1.,
            1.,
            1.,
            1.,
            0.,
            0.,
            100.,
            100.,
        ];
        for (j, value) in values.iter().enumerate() {
            let at = 8 + 4 * (18 * i + j);
            body[at..at + 4].copy_from_slice(&value.to_le_bytes());
        }
    }
    let meta = serde_json::to_vec(&meta).unwrap();
    let mut tx = Vec::new();
    tx.extend_from_slice(&((4 + meta.len() + body.len()) as u32).to_le_bytes());
    tx.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    tx.extend_from_slice(&meta);
    tx.extend_from_slice(&body);
    (session, tx)
}

#[test]
fn capi_tree_queries_match_applier_on_clipped_grid() {
    let (session, tx) = fixture();
    let mut validator = Validator::new(&session, 0, Options::new(24)).unwrap();
    validator.accept(&tx, 0).unwrap();
    let mut applier = Applier::new(Viewport {
        width: 640,
        height: 360,
        clear: [0.; 4],
        global_xform: [1., 0., 0., 1., 0., 0.],
        cull_mask: u32::MAX,
        format: Format::Rgba8,
    });
    let ids = [1, 2, 3];
    let filters = [HIT_INPUT, HIT_INPUT, HIT_IGNORE];
    applier.set_hit_filters(&ids, &filters).unwrap();
    applier.set_pick_order(PickOrder::Tree);
    unsafe {
        let h = rsc_new();
        assert_eq!(rsc_session(h, session.as_ptr(), session.len(), 0, 24), 4);
        assert_eq!(rsc_accept(h, tx.as_ptr(), tx.len(), 0), 2);
        assert_eq!(rsc_pick(h, 10., 10.), -1, "no filters means no hit");
        let mut out = [0.; 3];
        assert!(rsc_to_game(h, 10., 10., out.as_mut_ptr()));
        assert_eq!(out, [-1., 10., 10.]);
        assert_eq!(rsc_set_hit_filters(h, ids.as_ptr(), filters.as_ptr(), 3), 1);
        let mut hits = 0;
        let mut empty = 0;
        for y in (-10..=120).step_by(10) {
            for x in (-10..=200).step_by(10) {
                let (x, y) = (x as f32, y as f32);
                let expected = applier
                    .pick_tree(validator.state(), x, y)
                    .map_or(-1, i64::from);
                assert_eq!(rsc_pick(h, x, y), expected, "{x},{y}");
                let (id, p) = applier.to_game(validator.state(), x, y).unwrap();
                assert!(rsc_to_game(h, x, y, out.as_mut_ptr()));
                assert_eq!(out, [id.map_or(-1., f64::from), p[0] as f64, p[1] as f64]);
                if expected < 0 {
                    empty += 1;
                } else {
                    hits += 1;
                }
            }
        }
        assert!(hits > 0 && empty > 0);
        eprintln!("native pick grid: {hits} hits, {empty} empty points");
        assert_eq!(
            rsc_pick(h, 90., 10.),
            2,
            "child before IGNORE decoration and parent"
        );
        assert_eq!(rsc_pick(h, 110., 10.), -1, "child clipped by parent");
        assert_eq!(
            rsc_set_hit_filters(h, ids.as_ptr(), [0, 1, 2].as_ptr(), 3),
            0
        );
        assert_eq!(rsc_pick(h, 90., 10.), 2, "invalid table is atomic");
        assert_eq!(
            rsc_set_hit_filters(h, std::ptr::null(), std::ptr::null(), 0),
            1
        );
        assert_eq!(rsc_pick(h, 90., 10.), -1);
        assert_eq!(
            rsc_set_hit_filters(h, std::ptr::null(), filters.as_ptr(), 3),
            0
        );
        assert!(!rsc_to_game(h, 0., 0., std::ptr::null_mut()));
        rsc_free(h);
    }
}

#[test]
fn native_metadata_filters_commit_with_transaction() {
    use render_stream_core::apply::overrides::PickSource;
    use render_stream_core::validate::Accepted;
    let path = concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/../protocol/golden-24/item-meta.rs24"
    );
    let data = std::fs::read(path).unwrap();
    let spans = wire::split_records(&data, 24).unwrap();
    let mut reference = Validator::new(spans[0].bytes(&data), 0, Options::new(24)).unwrap();
    let mut native = rs_core_capi::core::Core::new();
    assert_eq!(native.session(&data, spans[0].offset, 24), 4);
    let mut checked = 0;
    let mut inputs = 0;
    let mut ignored = 0;
    let mut held = 0;
    for span in &spans[1..] {
        let before: Vec<_> = (1..=30).map(|id| native.hit_filter(id)).collect();
        let accepted = reference.accept(span.bytes(&data), span.offset).unwrap();
        assert_ne!(native.accept(&data, span.offset), 0);
        if matches!(accepted, Accepted::Transaction) {
            for id in reference.state().items.keys() {
                assert_eq!(
                    native.hit_filter(*id),
                    render_stream_core::client::hit_filter(reference.item_meta(), *id)
                );
                match native.hit_filter(*id) {
                    Some(HIT_INPUT) => inputs += 1,
                    Some(HIT_IGNORE) => ignored += 1,
                    _ => {}
                }
                checked += 1;
            }
        } else if matches!(accepted, Accepted::ItemMeta) {
            assert_eq!(
                (1..=30).map(|id| native.hit_filter(id)).collect::<Vec<_>>(),
                before,
                "metadata is held until its transaction"
            );
            held += 1;
        }
    }
    assert!(checked > 0 && inputs > 0 && ignored > 0 && held > 0);
}

#[test]
fn capi_pick_snapshot_borrows_the_cached_tree_buffers() {
    use render_stream_core::apply::pick_snapshot::PickSnapshot;
    use rs_core_capi::core::Core;
    use std::mem::MaybeUninit;

    let (session, tx) = fixture();
    let ids = [1, 2, 3];
    let filters = [HIT_INPUT, HIT_INPUT, HIT_IGNORE];
    let mut native = Core::new();
    assert_eq!(native.session(&session, 0, 24), 4);
    assert_eq!(native.accept(&tx, 0), 2);
    native.set_hit_filters(&ids, &filters).unwrap();
    let expected = PickSnapshot::build_tree(&native, native.state().unwrap());
    let (words, floats) = expected.buffers();
    assert!(!floats.is_empty());
    for [x, y] in [[90., 10.], [110., 10.]] {
        assert_eq!(
            expected.at(x, y).map(|(id, [gx, gy])| {
                [id.map_or(-1., f64::from), f64::from(gx), f64::from(gy)]
            }),
            native.to_game(x, y)
        );
    }

    unsafe {
        let h = rsc_new();
        assert_eq!(rsc_session(h, session.as_ptr(), session.len(), 0, 24), 4);
        assert_eq!(rsc_accept(h, tx.as_ptr(), tx.len(), 0), 2);
        assert_eq!(rsc_set_hit_filters(h, ids.as_ptr(), filters.as_ptr(), 3), 1);
        assert!(!rsc_pick_snapshot(h, std::ptr::null_mut()));
        let mut result = MaybeUninit::<RscPickSnapshot>::uninit();
        assert!(rsc_pick_snapshot(h, result.as_mut_ptr()));
        let mut result = result.assume_init();
        assert!(!result.unchanged);
        assert_eq!(
            std::slice::from_raw_parts(result.u32_ptr, result.u32_len),
            words
        );
        assert_eq!(
            std::slice::from_raw_parts(result.f32_ptr, result.f32_len),
            floats
        );

        let ptr = result.u32_ptr;
        assert!(rsc_pick_snapshot(h, &mut result));
        assert!(result.unchanged);
        assert_eq!(result.u32_ptr, ptr);

        assert_eq!(rsc_set_hit_filters(h, ids.as_ptr(), filters.as_ptr(), 0), 1);
        assert!(rsc_pick_snapshot(h, &mut result));
        assert!(!result.unchanged);
        assert_eq!(rsc_pick(h, 90., 10.), -1);
        native.set_hit_filters(&[], &[]).unwrap();
        let (empty, _) = native.pick_snapshot();
        let (words, floats) = empty.buffers();
        assert_eq!(
            std::slice::from_raw_parts(result.u32_ptr, result.u32_len),
            words
        );
        assert_eq!(
            std::slice::from_raw_parts(result.f32_ptr, result.f32_len),
            floats
        );
        rsc_free(h);
    }
}

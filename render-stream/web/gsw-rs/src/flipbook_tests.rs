use super::*;

fn receiver(data: &[u8]) -> GswRs {
    std::panic::set_hook(Box::new(|p| {
        web_sys::console::error_1(&p.to_string().into())
    }));
    let mut g = GswRs::new_without_canvas("{}").unwrap();
    g.data = data.to_vec();
    g.framed_stream = true;
    g.spans = wire::split_records(data, 24).unwrap();
    let session = g.spans[0];
    let validator = Validator::new(session.bytes(data), session.offset, Options::new(24)).unwrap();
    let vp = Viewport {
        width: 640,
        height: 360,
        clear: [0.; 4],
        global_xform: geom::IDENTITY,
        cull_mask: u32::MAX,
        format: Format::Rgba8,
    };
    g.viewport = Some(vp);
    g.validator = Some(validator);
    g.applier = Some(Applier::new(vp));
    g
}

fn apply(g: &mut GswRs) {
    for hash in g.needed.clone() {
        assert_eq!(g.defer_payload(&hash.to_hex()), 0, "{}", g.error());
    }
    assert_eq!(g.apply(), 0, "{}", g.error());
}

#[test]
#[wasm_bindgen]
pub fn regression_flipbook_samples_only_the_applied_picture_and_honors_cancel() {
    use render_stream_core::apply::payloads::{texture_rgba8, Decoded};

    // Exercise the transposed region with the same sampled frames.
    let source = include_bytes!("../../../protocol/golden-24/flipbook.rs24");
    let spans = wire::split_records(source, 24).unwrap();
    let full = spans[2];
    let record = full.bytes(source);
    let frame = wire::frame(record, full.offset).unwrap();
    let meta = std::str::from_utf8(frame.meta).unwrap();
    let command = r#""transpose":false,"clip_uv":true"#;
    assert!(meta.contains(command));
    let transposed = meta.replacen(command, r#""transpose":true,"clip_uv":true"#, 1);
    let body = &record[frame.body..];
    let mut data = source[..full.offset].to_vec();
    data.extend_from_slice(&((4 + transposed.len() + body.len()) as u32).to_le_bytes());
    data.extend_from_slice(&(transposed.len() as u32).to_le_bytes());
    data.extend_from_slice(transposed.as_bytes());
    data.extend_from_slice(body);
    // Replay through cancellation. The end record accounts for the original bytes.
    data.extend_from_slice(&source[full.offset + full.byte_length..spans.last().unwrap().offset]);
    let mut g = receiver(&data);
    assert_eq!(g.accept(1), ACCEPT_FLIPBOOK);
    assert_eq!(g.flipbook_tick(10_000., true), 0);
    assert!(
        matches!(g.accept(2), ACCEPT_TRANSACTION | ACCEPT_NEEDS_PAYLOADS),
        "{}",
        g.error()
    );
    assert_eq!(g.flipbook_tick(10_000., true), 0);
    for id in [1, 2] {
        let hash = g.validator.as_ref().unwrap().state().textures[&id]
            .hash
            .unwrap();
        let pixels = texture_rgba8("RGBA8", 16, 16, &[255; 1024]).unwrap();
        g.payloads.insert(hash, Decoded::Texture(pixels));
    }
    apply(&mut g);

    fn positions(g: &GswRs) -> Vec<[f32; 2]> {
        g.applier
            .as_ref()
            .unwrap()
            .lowered_items()
            .into_iter()
            .find(|(id, _)| *id == 2)
            .unwrap()
            .1
            .verts
            .iter()
            .map(|vertex| vertex.pos)
            .collect()
    }

    assert_eq!(g.flipbook_tick(10_000., true), 7);
    assert!(positions(&g).contains(&[16., 16.]));
    assert_eq!(g.flipbook_tick(89_099., false), 6);
    assert!(positions(&g).contains(&[16., 16.]));
    assert_eq!(g.flipbook_tick(89_100., false), 7);
    assert!(positions(&g).contains(&[-2.5, 5.]));
    // The captured transpose still swaps the wire destination's width and height.
    assert!(positions(&g).contains(&[9.5, 14.]));
    assert_eq!(g.flipbook_tick(89_101., false), 6);
    assert!(matches!(
        g.accept(3),
        ACCEPT_TRANSACTION | ACCEPT_NEEDS_PAYLOADS
    ));
    apply(&mut g);
    assert_eq!(g.accept(4), ACCEPT_FLIPBOOK);
    assert!(matches!(
        g.accept(5),
        ACCEPT_TRANSACTION | ACCEPT_NEEDS_PAYLOADS
    ));
    assert_eq!(g.flipbook_tick(190_000., false), 6);
    apply(&mut g);
    assert_eq!(g.flipbook_tick(190_000., true), 1);
    assert_eq!(g.flipbook_tick(390_000., false), 0);
}

#[test]
#[wasm_bindgen]
pub fn regression_flipbook_ungranted_picture_never_schedules_a_tick() {
    let mut g = receiver(include_bytes!(
        "../../../protocol/golden-24/preview-p16-r0.rs24"
    ));
    assert!(matches!(
        g.accept(1),
        ACCEPT_TRANSACTION | ACCEPT_NEEDS_PAYLOADS
    ));
    assert_eq!(g.needed_flipbook_count(), 0);
    apply(&mut g);
    assert_eq!(g.flipbook_tick(10_000., true), 0);
}

#[test]
#[wasm_bindgen]
pub fn regression_flipbook_payload_redraw_requires_a_selected_or_captured_texture() {
    use render_stream_core::apply::payloads::{texture_rgba8, Decoded};

    let data = include_bytes!("../../../protocol/golden-24/flipbook.rs24");
    let captured =
        Hash::from_hex("e65a0caf1a46175e39e501f3000016c9b56958648fda140874f93c9fcbd03fa9").unwrap();
    let supplemental =
        Hash::from_hex("2caeb3ac168881aa04708631b7cc1427c452c1a0393d096451a9eef6841bc740").unwrap();
    for (hash, select_second, redraw) in [
        (supplemental, false, 0),
        (supplemental, true, 1),
        (captured, false, 1),
    ] {
        let mut g = receiver(data);
        assert_eq!(g.accept(1), ACCEPT_FLIPBOOK);
        assert_eq!(g.accept(2), ACCEPT_NEEDS_PAYLOADS, "{}", g.error());
        assert_eq!(g.needed_flipbook_count(), 1);
        assert_eq!(g.needed.last(), Some(&supplemental));
        apply(&mut g);
        assert_eq!(g.flipbook_tick(10_000., true), 7);
        if select_second {
            assert_eq!(g.flipbook_tick(89_100., false), 7);
        }
        let pixels = texture_rgba8("RGBA8", 16, 16, &[255; 1024]).unwrap();
        g.payloads.insert(hash, Decoded::Texture(pixels));
        assert_eq!(
            g.revisit(),
            redraw,
            "payload {hash:?}, second selected: {select_second}"
        );
        assert_eq!(
            g.revisit(),
            0,
            "a completed payload only requests one redraw"
        );
        if redraw == 0 {
            assert_eq!(g.flipbook_tick(89_100., false), 7);
            assert!(g.payloads.has_body(&hash));
        }
    }
}


#[test]
#[wasm_bindgen]
pub fn regression_movement_deferred_payload_bounds_survive_revisit() {
    use render_stream_core::apply::{
        movement::Movement,
        payloads::{texture_rgba8, Decoded},
        LoadingPlaceholder,
    };

    let data = include_bytes!("../../../protocol/golden-24/item-meta.rs24");
    let mut g = receiver(data);
    g.movement = Some(Box::default());
    g.applier.as_mut().unwrap().loading_placeholder = LoadingPlaceholder::None;
    assert_eq!(g.accept(1), ACCEPT_ITEM_META);
    assert_eq!(g.accept(2), ACCEPT_NEEDS_PAYLOADS, "{}", g.error());
    let hash = g.validator.as_ref().unwrap().state().textures[&1].hash.unwrap();
    apply(&mut g);

    // Item 2 uses texture 1, but the next transaction upserts only item 1.
    let query = r#"{"op":"bounds","ids":["30002000006"]}"#;
    let before = g.movement_request(query);
    assert_eq!(before, "[]");
    let pixels = texture_rgba8("RGBA8", 16, 16, &[255; 1024]).unwrap();
    g.payloads.insert(hash, Decoded::Texture(pixels));
    assert_eq!(g.revisit(), 1);
    assert_eq!(g.revisit(), 0);
    assert_eq!(g.movement_request(query), before, "revisit preserves capture timing");

    assert!(
        matches!(g.accept(3), ACCEPT_TRANSACTION | ACCEPT_NEEDS_PAYLOADS),
        "{}",
        g.error()
    );
    let delta = g.validator.as_ref().unwrap().delta();
    assert_eq!(delta.items_upserted, [1]);
    assert!(delta.textures_upserted.is_empty());
    apply(&mut g);
    let after = g.movement_request(query);

    let v = g.validator.as_ref().unwrap();
    let mut full = Movement::default();
    full.observe(v.state(), v.delta(), v.item_meta(), None, v.session());
    full.applied();
    full.capture_web_bounds(
        v.state(),
        v.flipbook_begins().map(|b| b.item),
        g.applier.as_mut().unwrap(),
    );
    let expected = full.request(query);
    assert_ne!(expected, before, "arrived payload supplies geometry");
    assert_eq!(after, expected);
}

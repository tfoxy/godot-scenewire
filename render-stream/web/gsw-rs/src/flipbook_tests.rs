use super::*;

fn receiver(data: &[u8]) -> GswRs {
    std::panic::set_hook(Box::new(|p| {
        web_sys::console::error_1(&p.to_string().into())
    }));
    let mut g = GswRs::new_without_canvas("{}").unwrap();
    g.data = data.to_vec();
    g.version = 22;
    g.spans = wire::split_records(data, g.version).unwrap();
    let session = g.spans[0];
    let validator = Validator::new(session.bytes(data), session.offset, Options::new(22)).unwrap();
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

    let mut g = receiver(include_bytes!(
        "../../../protocol/golden-22/begin-cancel.rs22"
    ));
    assert_eq!(g.accept(1), ACCEPT_FLIPBOOK);
    assert_eq!(g.flipbook_tick(10_000., true), 0);
    assert!(matches!(
        g.accept(2),
        ACCEPT_TRANSACTION | ACCEPT_NEEDS_PAYLOADS
    ));
    assert_eq!(g.flipbook_tick(10_000., true), 0);
    let hash = g.validator.as_ref().unwrap().state().textures[&1]
        .hash
        .unwrap();
    let pixels = texture_rgba8("RGBA8", 16, 16, &[255; 1024]).unwrap();
    g.payloads.insert(hash, Decoded::Texture(pixels));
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
    assert_eq!(g.accept(3), ACCEPT_FLIPBOOK);
    assert!(matches!(
        g.accept(4),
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
        "../../../protocol/golden-22/no-request.rs22"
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

    let mut data = include_bytes!("../../../protocol/golden-22/begin-cancel.rs22").to_vec();
    let captured =
        Hash::from_hex("e65a0caf1a46175e39e501f3000016c9b56958648fda140874f93c9fcbd03fa9").unwrap();
    let supplemental = Hash([0x11; 32]);
    // Give texture 2 its own payload so the captured commands only use texture 1.
    let hex = captured.to_hex();
    let offset = data
        .windows(hex.len())
        .enumerate()
        .filter(|(_, bytes)| *bytes == hex.as_bytes())
        .nth(1)
        .unwrap()
        .0;
    data[offset..offset + hex.len()].copy_from_slice(supplemental.to_hex().as_bytes());

    for (hash, select_second, redraw) in [
        (supplemental, false, 0),
        (supplemental, true, 1),
        (captured, false, 1),
    ] {
        let mut g = receiver(&data);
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

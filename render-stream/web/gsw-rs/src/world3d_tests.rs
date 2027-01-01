//! The rigid3d module on real records, without a GL context.

use super::*;

/// The recorded version 3 session with `limit` as its payload limit, and the pictures of a texture
/// that the world names and the HUD draws.
fn receiver(limit: &str) -> (GswRs, Vec<Vec<u8>>) {
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    let grants = include_bytes!("../../../rs-core/test/rigid3d/v3/v3-grants.rs24").as_slice();
    let drawn = include_bytes!("../../../rs-core/test/rigid3d/v3/drawn.rs24").as_slice();
    let records = |data: &[u8]| -> Vec<Vec<u8>> {
        let spans = wire::split_records(data, 24).unwrap();
        spans.iter().map(|s| s.bytes(data).to_vec()).collect()
    };
    let session = records(grants).swap_remove(0);
    let frame = wire::frame(&session, 0).unwrap();
    let meta = std::str::from_utf8(frame.meta).unwrap();
    let meta = meta.replace(r#""max_payload_bytes":16777216"#, &format!(r#""max_payload_bytes":{limit}"#));
    let blocks = &session[frame.body..];
    let mut data = ((4 + meta.len() + blocks.len()) as u32).to_le_bytes().to_vec();
    data.extend((meta.len() as u32).to_le_bytes());
    data.extend([meta.as_bytes(), blocks].concat());
    let options = r#"{"live_protocol":24,"shaderMode":"parametersOnly","rigid3d":3}"#;
    let mut g = GswRs::new_without_canvas(options).unwrap();
    g.spans = vec![RecordSpan { offset: 0, byte_length: data.len() }];
    g.data = data;
    g.live = true;
    g.validator = Some(g.session_validator().unwrap());
    g.applier = Some(Applier::new(Viewport {
        width: 640, height: 360, clear: [0., 0., 0., 1.],
        global_xform: geom::IDENTITY, cull_mask: u32::MAX, format: Format::Rgba8,
    }));
    (g, records(drawn).split_off(1))
}

fn accept(g: &mut GswRs, record: &[u8]) -> i32 {
    g.rx(record.len());
    g.rx[..record.len()].copy_from_slice(record);
    g.live_accept(record.len())
}

fn stream(g: &mut GswRs, body: &[u8]) -> (i32, String) {
    let name = wire::sha256(body).to_hex();
    let id = g.stream_begin(&name, 0) as u32;
    g.streams.get_mut(&id).unwrap().write(body);
    (g.stream_finish(id), name)
}

#[test]
#[wasm_bindgen]
pub fn world3d_credit_limit_and_applied_world() {
    let plate = include_bytes!("../../../rs-core/test/rigid3d/v3/plate.grg1").as_slice();
    let texture = include_bytes!("../../../rs-core/test/rigid3d/v3/texture.grt1").as_slice();
    let (mut g, pictures) = receiver("16777216");
    assert_eq!(accept(&mut g, &pictures[0]), ACCEPT_NEEDS_PAYLOADS, "{}", g.error());
    assert_eq!(g.needed_kinds, [0, 5], "the texture once, then the mesh");
    for held in [false, true] {
        g.predict_await_full = held;
        assert_eq!(accept(&mut g, &pictures[1]), -1);
        assert!(g.error().starts_with("rigid3d-credit-overrun"), "{}", g.error());
        assert_eq!(g.validator.as_ref().unwrap().state().seq, 1);
    }
    g.predict_await_full = false;
    assert_eq!(g.defer_payload(&wire::sha256(texture).to_hex()), 0, "{}", g.error());
    assert_eq!(stream(&mut g, plate).0, 0, "{}", g.error());
    assert_eq!([g.provide_staged(), g.apply()], [0, 0], "{}", g.error());

    // The next picture leaves the texture to the HUD; the drawn world still names it.
    g.rigid3d_submitted();
    assert!(accept(&mut g, &pictures[1]) >= 0, "{}", g.error());
    let (code, name) = stream(&mut g, texture);
    assert_eq!([code, g.restore_take(&name)], [0, 0], "{}", g.error());
    assert!(g.payloads.has_pixels(&wire::sha256(texture)), "the body reached the 2D store");
    assert_eq!([g.revisit(), g.revisit()], [1, 0], "and the applied world, which is drawn again");

    // The next connection holds what the drawn picture named; a cold one holds nothing.
    for (keep, needed) in [(true, &[][..]), (false, &[0, 5][..])] {
        assert_eq!(g.live_reset(keep), 0);
        let (fresh, _) = receiver("16777216");
        (g.data, g.spans) = (fresh.data, fresh.spans);
        (g.validator, g.applier) = (fresh.validator, fresh.applier);
        assert!(accept(&mut g, &pictures[0]) >= 0, "{}", g.error());
        assert_eq!(g.needed_kinds, needed);
    }
    let (mut g, _) = receiver("1000");
    assert_eq!(stream(&mut g, plate).0, 0, "{}", g.error());
    assert_eq!(stream(&mut g, texture).0, -1);
    assert!(g.error().starts_with("resource-invalid"), "{}", g.error());
}

/// The drawn picture shares a texture between HUD and world, and its HUD pixels were released after
/// the upload. A context loss fetches it again while a picture that names it nowhere waits. A body
/// that went to the world alone would leave the HUD without its pixels after the restore.
#[test]
#[wasm_bindgen]
pub fn world3d_a_texture_lost_with_the_context_returns_to_hud_and_world() {
    let plate = include_bytes!("../../../rs-core/test/rigid3d/v3/plate.grg1").as_slice();
    let texture = include_bytes!("../../../rs-core/test/rigid3d/v3/texture.grt1").as_slice();
    let hash = wire::sha256(texture);
    let (mut g, pictures) = receiver("16777216");
    assert_eq!(accept(&mut g, &pictures[0]), ACCEPT_NEEDS_PAYLOADS, "{}", g.error());
    for body in [texture, plate] {
        assert_eq!(stream(&mut g, body).0, 0, "{}", g.error());
        assert_eq!(g.provide_staged(), 0, "{}", g.error());
    }
    assert_eq!(g.apply(), 0, "{}", g.error());
    assert!(g.payloads.release_pixels(&hash));
    // The world drops the texture with the second picture, and the third is drawn without it.
    for picture in &pictures[1..3] {
        g.rigid3d_submitted();
        assert!(accept(&mut g, picture) >= 0, "{}", g.error());
        if g.needed_count() > 0 {
            assert_eq!(g.defer_payload(&hash.to_hex()), 0, "{}", g.error());
        }
        assert_eq!(g.apply(), 0, "{}", g.error());
    }
    g.rigid3d_submitted();
    assert!(accept(&mut g, &pictures[3]) >= 0, "{}", g.error());
    let tables = &g.validator.as_ref().unwrap().state().textures;
    assert!(tables.values().all(|t| t.hash != Some(hash)), "the newest tables do not name it");

    assert_eq!(g.restore_missing(), hash.to_hex());
    let (code, name) = stream(&mut g, texture);
    assert_eq!([code, g.restore_take(&name)], [0, 0], "{}", g.error());
    assert!(g.payloads.has_pixels(&hash), "the HUD has its pixels again");
    assert!(g.world3d.take_due(), "the drawn world has the texture");
}

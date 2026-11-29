use super::*;
use wasm_bindgen::JsCast;

fn receiver(on: bool) -> (GswRs, Hash, Vec<u8>) {
    receiver_with_inline_max(on, 0)
}

fn receiver_with_inline_max(on: bool, inline_max: u32) -> (GswRs, Hash, Vec<u8>) {
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    let mut g = GswRs::new(JsValue::NULL.unchecked_into(), "{}").unwrap();
    g.version = 20;
    g.set_opacity_maps(on);
    let data = include_bytes!("../../../protocol/golden-20/inline-opacity.rs20");
    let spans = wire::split_records(data, 20).unwrap();
    let record = spans[0].bytes(data);
    let frame = wire::frame(record, spans[0].offset).unwrap();
    let mut meta = std::str::from_utf8(frame.meta).unwrap().replace(
        "\"inline_max_bytes\":0", &format!("\"inline_max_bytes\":{inline_max}"));
    if inline_max > 0 {
        meta = meta.replace("\"delivery\":\"out-of-band\"", "\"delivery\":\"mixed\"");
    }
    let body = &record[frame.body..];
    let mut session = ((4 + meta.len() + body.len()) as u32).to_le_bytes().to_vec();
    session.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    session.extend_from_slice(meta.as_bytes());
    session.extend_from_slice(body);
    let mut v = Validator::new(&session, spans[0].offset, Options::new(20)).unwrap();
    // Keep the session open while testing switches between accepted records.
    for span in &spans[1..spans.len() - 1] {
        v.accept(span.bytes(data), span.offset + session.len() - record.len()).unwrap();
    }
    let map = v.state().textures.values().flat_map(|t| &t.variants)
        .find_map(|v| v.opacity.map(|(h, _)| h)).unwrap();
    let body = v.inline_payload(&map).unwrap().to_vec();
    let mut a = Applier::new(Viewport {
        width: 640, height: 360, clear: [0.; 4], global_xform: geom::IDENTITY,
        cull_mask: u32::MAX, format: Format::Rgba8,
    });
    a.delivery = render_stream_core::delivery::DeliveryPrefs::parse("block,decoded", "s3tc").unwrap();
    a.prepare(v.state(), v.delta());
    g.validator = Some(v);
    g.applier = Some(a);
    (g, map, body)
}

#[test]
#[wasm_bindgen]
pub fn regression_opacity_maps_fetch_kind_is_opt_in() {
    let (mut off, _, _) = receiver(false);
    assert!(off.compute_needed() >= 0);
    assert!(!off.needed_kinds.contains(&4));
    let (mut on, map, _) = receiver(true);
    assert!(on.compute_needed() >= 0);
    let i = on.needed.iter().position(|h| *h == map).unwrap();
    assert_eq!(on.needed_kinds[i], 4);
}

#[test]
#[wasm_bindgen]
pub fn regression_opacity_maps_staging_and_streams_obey_switch() {
    for on in [false, true] {
        let (mut g, map, body) = receiver(on);
        g.payload_buf = body.clone();
        assert_eq!(g.stage_payload(body.len(), &map.to_hex()), 0);
        if on {
            let staged = g.stage.take(&map).unwrap();
            g.payloads.insert(map, staged.decoded);
            assert!(g.payloads.has(&map));
            g.set_opacity_maps(false);
            assert!(!g.payloads.has(&map));
        } else {
            assert_eq!(g.stage.len(), 0);
            // Disabled maps do not hash or decode even an unsolicited malformed body.
            g.payload_buf = render_stream_core::payload::GOM1_MAGIC.to_vec();
            assert_eq!(g.stage_payload(8, &Hash([0; 32]).to_hex()), 0);
            assert_eq!(g.stage.len(), 0);
        }
        g.set_opacity_maps(on);
        let mut stream = render_stream_core::apply::payloads::PayloadStream::new(map, 20, true, body.len());
        stream.write(&body);
        g.streams.insert(77, stream);
        assert_eq!(g.stream_finish(77), 0);
        assert_eq!(g.stage.len(), usize::from(on));
    }
}

#[test]
#[wasm_bindgen]
pub fn regression_opacity_maps_toggle_does_not_fetch_carried_body() {
    use render_stream_core::apply::payloads::{texture_block_level0, texture_transcoded};
    for initially_on in [false, true] {
        let (mut g, map, body) = receiver_with_inline_max(initially_on, 18);
        assert_eq!(body.len(), 18);
        let v = g.validator.as_ref().unwrap();
        assert!(v.session().resources.inline_max_bytes >= body.len() as i64);
        assert_eq!(v.inline_payload(&map).unwrap(), body);
        assert_eq!(v.check_fetch(&map).unwrap_err().code, "inline-fetch-zero");
        g.payloads.provide(&body, &map, 20, true).unwrap();
        assert_eq!(g.payloads.has(&map), initially_on);

        let t = v.state().textures.values().find(|t| {
            t.variants.iter().any(|v| v.opacity.is_some_and(|(h, _)| h == map))
        }).unwrap();
        let variant = &t.variants[0];
        let block = variant.hash;
        let (w, h) = (t.width as u32, t.height as u32);
        let pixels = texture_block_level0(variant.format.as_deref().unwrap(), w, h,
            &vec![0; (w.div_ceil(4) * h.div_ceil(4) * 16) as usize]).unwrap().unwrap();
        g.payloads.textures.insert(block, pixels);
        assert!(g.compute_needed() >= 0);
        let other = g.needed.clone();
        assert!(!other.is_empty());
        assert!(!other.contains(&map));

        g.set_opacity_maps(false);
        assert!(!g.payloads.has(&map));
        g.set_opacity_maps(true);
        assert!(g.compute_needed() >= 0);
        assert!(!g.needed.contains(&map), "a carried map must never become a fetch");
        assert!(!g.needed_kinds.contains(&4));
        assert_eq!(g.needed, other, "non-map requests must stay unchanged");
        let v = g.validator.as_ref().unwrap();
        assert!(g.needed.iter().all(|hash| v.check_fetch(hash).is_ok()));
        for hash in &g.needed {
            let t = v.state().textures.values().find(|t| t.hash == Some(*hash)).unwrap();
            let (w, h) = (t.width as u32, t.height as u32);
            let pixels = texture_transcoded("RGBA8", w, h, false,
                &vec![255; (w * h * 4) as usize]).unwrap();
            g.payloads.textures.insert(*hash, pixels);
        }
        assert!(g.compute_needed() >= 0);
        assert!(g.needed.is_empty());
        assert!(!g.needed_kinds.contains(&4));
        let missing = g.payloads.opacity_map_missing;
        assert!(g.apply() >= 0, "{}", g.error);
        assert!(g.payloads.textures[&block].opacity.is_none());
        assert!(g.payloads.opacity_map_missing > missing);
    }
}

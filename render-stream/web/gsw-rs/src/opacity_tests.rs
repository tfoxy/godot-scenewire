use super::*;

fn receiver(on: bool) -> (GswRs, Hash, Vec<u8>) {
    receiver_with_inline_max(on, 0)
}

fn receiver_with_inline_max(on: bool, inline_max: u32) -> (GswRs, Hash, Vec<u8>) {
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    let mut g = GswRs::new_without_canvas("{}").unwrap();
    g.framed_stream = true;
    g.set_opacity_maps(on);
    let data = include_bytes!("../../../protocol/golden-24/block-opacity.rs24");
    let spans = wire::split_records(data, 24).unwrap();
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
    let mut v = Validator::new(&session, spans[0].offset, Options::new(24)).unwrap();
    // Stop at the first transaction that selects the block variant. Delivery of
    // the sidecar is optional in the out-of-band leg and inline in the mixed leg.
    for index in [1, 3, 4] {
        if index == 3 && inline_max == 0 {
            continue;
        }
        let span = spans[index];
        v.accept(span.bytes(data), span.offset).unwrap();
    }
    let map = v.state().textures.values().flat_map(|t| &t.variants)
        .find_map(|v| v.opacity.map(|(h, _)| h)).unwrap();
    let body = include_bytes!(
        "../../../protocol/golden-24/sha256/5abd2cefb9f1d2ddd8953685784baa825074975933883052c6e71f54b2e15ca4.gom1"
    ).to_vec();
    assert_eq!(wire::sha256(&body), map);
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
        let mut stream = render_stream_core::apply::payloads::PayloadStream::new(map, 24, true, body.len());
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
        g.payloads.provide(&body, &map, 24, true).unwrap();
        assert_eq!(g.payloads.has(&map), initially_on);

        let t = v.state().textures.values().find(|t| {
            t.variants.iter().any(|v| v.opacity.is_some_and(|(h, _)| h == map))
        }).unwrap();
        let variant = &t.variants[0];
        let block = variant.hash;
        let (w, h) = (t.width as u32, t.height as u32);
        let pixels = texture_block_level0(variant.format.as_deref().unwrap(), w, h,
            &vec![0; (w.div_ceil(4) * h.div_ceil(4) * 16) as usize]).unwrap().unwrap();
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
        g.payloads.textures.insert(block, pixels);
        assert!(g.compute_needed() >= 0);
        let v = g.validator.as_ref().unwrap();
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

#[test]
#[wasm_bindgen]
pub fn regression_parameters_only() {
    assert!(!GswRs::new_without_canvas("{}").unwrap().parameters_only());
    assert!(parse_options(r#"{"shaderMode":"unknown"}"#).is_err());
    let options = r#"{"live_protocol":24,"shaderMode":"parametersOnly"}"#;
    for data in [
        include_bytes!("../../../protocol/golden-24/draw-inline.rs24").as_slice(),
        include_bytes!("../../../protocol/golden-24/params.rs24").as_slice(),
    ] {
        for warm in [false, true] {
            let mut g = GswRs::new_without_canvas(options).unwrap();
            assert!(g.parameters_only());
            let code = include_bytes!(
                "../../../protocol/golden-24/sha256/2cddecf7b1807011d26b84efe026b9df11696cac8ee15cea238f4f90030d225b.grp"
            );
            let hash = wire::sha256(code);
            // A shader response to a different request must still report a mismatch.
            let other = Hash([0; 32]);
            g.payload_buf = code.to_vec();
            assert_eq!(g.stage_payload(code.len(), &other.to_hex()), -1);
            assert!(g.error().contains("resource-hash"));
            let mut mismatch = PayloadStream::new(other, 24, true, code.len());
            mismatch.write(code);
            g.streams.insert(76, mismatch);
            assert_eq!(g.stream_finish(76), -1);
            assert!(g.error().contains("resource-hash"));
            assert!(!g.stage.has(&other));
            g.payload_buf = code.to_vec();
            assert_eq!(g.stage_payload(code.len(), &hash.to_hex()), 0);
            let mut stream = PayloadStream::with_digest(hash, 24, hash, code.len());
            stream.write(code);
            g.streams.insert(77, stream);
            assert_eq!(g.stream_finish(77), 0);
            assert!(!g.stage.has(&hash));
            g.data = data.to_vec();
            let count = g.load(data.len());
            assert!(count > 1);
            g.validator = Some(g.session_validator().unwrap());
            let vp = Viewport {
                width: 640, height: 360, clear: [0.; 4], global_xform: geom::IDENTITY,
                cull_mask: u32::MAX, format: Format::Rgba8,
            };
            g.viewport = Some(vp);
            g.applier = Some(Applier::new(vp));
            let mut applied = 0;
            for i in 1..count as usize {
                let result = g.accept(i);
                assert!(result >= 0, "{}", g.error());
                if result == ACCEPT_RESOURCE {
                    assert!(g.payloads.shaders.is_empty());
                }
                if result != ACCEPT_TRANSACTION && result != ACCEPT_NEEDS_PAYLOADS {
                    continue;
                }
                assert!(!g.needed_kinds.contains(&2));
                if warm {
                    // Simulate a pre-existing library/cache entry, bypassing normal insertion.
                    for hash in [
                        "2c874800cd97ba181708fd009b2ec9ab5c49e666c285a39427cf5f8ccf761310",
                        "2cddecf7b1807011d26b84efe026b9df11696cac8ee15cea238f4f90030d225b",
                    ] {
                        g.payloads.shaders.insert(Hash::from_hex(hash).unwrap(), "shader_type canvas_item;".into());
                    }
                }
                assert_eq!(g.pending_shaders(), 0);
                assert!(g.pending_code(0).is_none());
                assert!(g.apply() >= 0, "{}", g.error());
                assert_eq!(g.applier.as_ref().unwrap().material_counts.shader_code_sets, 0);
                g.payloads.shaders.clear();
                applied += 1;
            }
            assert!(applied > 0);
        }
    }
}

#[test]
#[wasm_bindgen]
pub fn protocol20_options_session_and_apply() {
    assert!(parse_options(r#"{"live_protocol":24}"#).unwrap().live_configured);
    for version in [11, 23, 25, 280] {
        let options = format!(r#"{{"live_protocol":{version}}}"#);
        assert!(parse_options(&options).is_err(), "{options}");
    }
    let mut receiver = GswRs::new_without_canvas(r#"{"live_protocol":24}"#).unwrap();
    for version in [11.0, 23.0, 25.0, 280.0] {
        assert_eq!(receiver.live_session(0, version), -1);
        assert!(receiver.error().starts_with("live-version:"));
    }
    receiver.rx = b"GRSN\r\n\x1a\n".to_vec();
    assert_eq!(receiver.live_session(receiver.rx.len(), 24.0), -1);
    assert!(receiver.error().starts_with("bad-magic:"));
    let data = include_bytes!("../../../protocol/golden-24/block-opacity.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
    let mut a = Applier::new(Viewport {
        width: 640, height: 360, clear: [0.; 4], global_xform: geom::IDENTITY,
        cull_mask: u32::MAX, format: Format::Rgba8,
    });
    let mut transactions = 0;
    for span in &spans[1..] {
        if v.accept(span.bytes(data), span.offset).unwrap() == Accepted::Transaction {
            a.prepare(v.state(), v.delta());
            a.apply(v.state(), v.delta(), &PayloadStore::default());
            assert!(v.state().textures.values().all(|texture| texture.variants.is_empty()));
            transactions += 1;
            break;
        }
    }
    assert_eq!(transactions, 1);
}

#[wasm_bindgen]
pub fn protocol15_and_24_open_live_sessions(canvas: JsValue) {
    for data in [
        include_bytes!("../../../protocol/golden-24/scene-full.rs24").as_slice(),
        include_bytes!("../../../protocol/golden-24/uastc-opacity.rs24").as_slice(),
    ] {
        let spans = wire::split_records(data, 24).unwrap();
        let mut g = GswRs::new(canvas.clone(), r#"{"live_protocol":24}"#).unwrap();
        g.rx = data[..spans[1].offset].to_vec();
        assert_eq!(g.live_session(g.rx.len(), 24.0), 0, "{}", g.error());
    }
}

#[test]
#[wasm_bindgen]
pub fn protocol21_preview_request_requires_grant_and_retains_record() {
    let request = r#"{"live_protocol":24,"loading_previews":{"page":64,"region":32}}"#;
    let options = parse_options(request).unwrap();
    assert!(options.live_configured);
    assert_eq!(options.loading_previews, Some(render_stream_core::meta::PreviewGrant { page:64, region:32 }));
    let data = include_bytes!("../../../protocol/golden-24/preview-p64-r32.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut g = GswRs::new_without_canvas(request).unwrap();
    g.framed_stream = true;
    g.live = true;
    // Feed accepted records directly: no executor or GL is needed for advisory storage.
    g.validator = Some(Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap());
    g.applier = Some(Applier::new(Viewport {
        width:640, height:360, clear:[0.;4], global_xform:geom::IDENTITY,
        cull_mask:u32::MAX, format:Format::Rgba8,
    }));
    g.rx = spans[1].bytes(data).to_vec();
    assert!(g.live_accept(g.rx.len()) >= 0, "{}", g.error());
    g.rx = spans[2].bytes(data).to_vec();
    assert_eq!(g.live_accept(g.rx.len()), ACCEPT_LOADING_PREVIEW);
    let p = g.validator.as_ref().unwrap().loading_preview().unwrap();
    assert_eq!(g.applier.as_ref().unwrap().loading_preview(&p.hash).unwrap().rgba, [1,2,3,4]);
    g.rx = spans[5].bytes(data).to_vec();
    assert_eq!(g.live_accept(g.rx.len()), ACCEPT_LOADING_PREVIEW);
    let p = g.validator.as_ref().unwrap().loading_preview().unwrap();
    assert!(p.region.is_some());
    assert_eq!(g.applier.as_ref().unwrap().loading_preview_region(&p.hash,p.region).unwrap().rgba, [1,2,3,4]);
}

/// A live session holds the `canvas2d` grant only when the hello offered it; a recording accepts
/// it by its session record.
#[test]
#[wasm_bindgen]
pub fn canvas2d_grant_needs_the_offer_on_a_live_session() {
    let data = include_bytes!("../../../protocol/golden-24/canvas2d/canvas2d-small.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let session = &data[..spans[1].offset];
    let mut g = GswRs::new_without_canvas(r#"{"live_protocol":24}"#).unwrap();
    g.rx = session.to_vec();
    assert_eq!(g.live_session(g.rx.len(), 24.0), -1);
    assert!(g.error().starts_with("canvas2d-grant:"), "{}", g.error());
    g.spans = vec![spans[0]];
    let prefix = br#""canvas2d":{"version":"#;
    let at = session.windows(prefix.len()).position(|w| w == prefix).unwrap() + prefix.len();
    for version in [1, 2, 3] {
        g.data = session.to_vec();
        g.data[at] = b'0' + version;
        g.live = true;
        for offered in [0, 1, 2, 3] {
            g.set_canvas2d_offer(offered);
            let result = g.session_validator();
            if offered == version && version <= 2 {
                assert_eq!(result.unwrap().session().canvas2d.unwrap().version, version);
            } else {
                assert!(result.is_err_and(|e| e.starts_with("canvas2d-grant:")));
            }
        }
        g.live = false;
        let result = g.session_validator();
        if version <= 2 {
            assert_eq!(result.unwrap().session().canvas2d.unwrap().version, version);
        } else {
            assert!(result.is_err_and(|e| e.starts_with("canvas2d-grant:")));
        }
    }
}

/// Every golden of the grant passes the browser core: the session, each record, and an apply of
/// each transaction, which takes its root view.
#[test]
#[wasm_bindgen]
pub fn canvas2d_goldens_pass_the_browser_core() {
    let goldens: [&[u8]; 5] = [
        include_bytes!("../../../protocol/golden-24/canvas2d/canvas2d.rs24"),
        include_bytes!("../../../protocol/golden-24/canvas2d/canvas2d-inline.rs24"),
        include_bytes!("../../../protocol/golden-24/canvas2d/canvas2d-input-echo.rs24"),
        include_bytes!("../../../protocol/golden-24/canvas2d/canvas2d-limits.rs24"),
        include_bytes!("../../../protocol/golden-24/canvas2d/canvas2d-small.rs24"),
    ];
    for (n, data) in goldens.iter().enumerate() {
        let spans = wire::split_records(data, 24).unwrap();
        let mut g = GswRs::new_without_canvas(r#"{"live_protocol":24}"#).unwrap();
        g.live = true;
        g.set_canvas2d_offer(1);
        g.data = data[..spans[1].offset].to_vec();
        g.spans = vec![spans[0]];
        g.validator = Some(g.session_validator().unwrap());
        g.applier = Some(Applier::new(Viewport {
            width: 640, height: 360, clear: [0.; 4], global_xform: geom::IDENTITY,
            cull_mask: u32::MAX, format: Format::Rgba8,
        }));
        let mut drawn = 0;
        for span in &spans[1..] {
            g.rx = span.bytes(data).to_vec();
            let code = g.live_accept(g.rx.len());
            assert!(code >= 0, "golden {n}: {}", g.error());
            if code != ACCEPT_TRANSACTION && code != ACCEPT_NEEDS_PAYLOADS {
                continue;
            }
            let v = g.validator.as_ref().unwrap();
            let a = g.applier.as_mut().unwrap();
            a.apply(v.state(), v.delta(), &g.payloads);
            a.list.consumed();
            g.transaction_pending = false;
            let view = v.state().root_view.expect("every granted transaction has one");
            assert_eq!(a.viewport().cull_mask, view.canvas_cull_mask, "golden {n}");
            assert_eq!(a.list.target.clear, view.clear_color, "golden {n}");
            drawn += a.assembled_draws().len();
        }
        // Only the first two have drawing commands.
        assert_eq!(drawn > 0, n < 2, "golden {n}: {drawn} draws");
    }
}

#[test]
#[wasm_bindgen]
pub fn a_grant_change_drops_links_in_progress() {
    let mut g = GswRs::new_without_canvas(r#"{"live_protocol":24}"#).unwrap();
    let info = ProgramInfo::from_meta_json(
        1,
        r#"{"blend":"mix","lightMode":"normal","uniforms":[],"samplers":[]}"#,
    )
    .unwrap();
    for (before, after) in [(false, true), (true, false)] {
        g.translate_for(before);
        g.linking = vec![(1, Hash([1; 32]), info.clone())];
        g.translate_for(before);
        assert_eq!(g.linking.len(), 1, "the same grant keeps them");
        g.translate_for(after);
        assert!(g.linking.is_empty(), "{before} to {after}");
    }
}

#[test]
#[wasm_bindgen]
pub fn protocol21_preview_grant_checks_run_before_gl() {
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    let request = r#"{"live_protocol":24,"loading_previews":{"page":64,"region":32}}"#;
    let granted = include_bytes!("../../../protocol/golden-24/preview-p16-r16.rs24").as_slice();
    let different = include_bytes!("../../../protocol/golden-24/preview-p16-r0.rs24").as_slice();
    let absent = include_bytes!("../../../protocol/golden-24/invalid/preview-ungranted.rs24").as_slice();
    for (data, options) in [
        (absent, request), (different, request), (granted, r#"{"live_protocol":24}"#),
    ] {
        let spans = wire::split_records(data, 24).unwrap();
        let mut g = GswRs::new_without_canvas(options).unwrap();
        g.rx = data[..spans[1].offset].to_vec();
        assert_eq!(g.live_session(g.rx.len(), 24.0), -1);
        assert!(g.error().starts_with("meta-schema: loading_previews"), "{}", g.error());
    }
    for bad in ["true", "null", r#"{"region":32,"page":64}"#, r#"{"page":8,"region":32}"#,
        r#"{"page":64,"region":64}"#, r#"{"page":64,"region":32,"extra":0}"#] {
        assert!(parse_options(&format!("{{\"loading_previews\":{bad}}}")).is_err());
    }
}


fn preview_receiver() -> (GswRs, Vec<u8>, Vec<u8>, Hash) {
    std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
    let request = r#"{"live_protocol":24,"loading_previews":{"page":64,"region":32}}"#;
    let data = include_bytes!("../../../protocol/golden-24/preview-p64-r32.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut g = GswRs::new_without_canvas(request).unwrap();
    g.framed_stream = true;
    g.live = true;
    g.validator = Some(Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap());
    let vp = Viewport {
        width: 640, height: 360, clear: [0.; 4], global_xform: geom::IDENTITY,
        cull_mask: u32::MAX, format: Format::Rgba8,
    };
    g.viewport = Some(vp);
    g.applier = Some(Applier::new(vp));
    let tx = spans[1].bytes(data).to_vec();
    let preview = spans[2].bytes(data).to_vec();
    g.rx = tx.clone();
    assert!(g.live_accept(g.rx.len()) >= 0, "{}", g.error());
    g.rx = preview.clone();
    assert_eq!(g.live_accept(g.rx.len()), ACCEPT_LOADING_PREVIEW);
    let hash = g.validator.as_ref().unwrap().loading_preview().unwrap().hash;
    (g, tx, preview, hash)
}

fn preview_repack(record: &[u8], change: impl FnOnce(String) -> String) -> Vec<u8> {
    let n = wire::le_u32(record, 4) as usize;
    let meta = change(std::str::from_utf8(&record[8..8 + n]).unwrap().to_owned());
    let body = &record[8 + n..];
    let mut out = ((4 + meta.len() + body.len()) as u32).to_le_bytes().to_vec();
    out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    out.extend_from_slice(meta.as_bytes());
    out.extend_from_slice(body);
    out
}

fn preview_recovery(predict_failure: bool) {
    let (mut g, tx, preview, hash) = preview_receiver();
    let lost_hash = Hash([0xab; 32]);
    let lost = preview_repack(&tx, |m| m.replace(&hash.to_hex(), &lost_hash.to_hex())
        .replace("\"seq\":1", "\"seq\":2").replace("\"frame\":1", "\"frame\":2")
        .replace("\"version\":1", "\"version\":2"));
    if predict_failure {
        g.rx = preview_repack(&lost, |m| m.replace("ef46db3751d8e999", "0000000000000000"));
        assert_eq!(g.live_accept(g.rx.len()), -1);
        assert!(g.error().starts_with("predict-check:"), "{}", g.error());
        assert!(g.predict_await_full);
        assert!(!g.validator.as_ref().unwrap().skipping());
    } else {
        // The transport never handed this transaction to the validator.
        g.transport_skip();
        assert!(g.validator.as_ref().unwrap().skipping());
    }
    assert!(!g.validator.as_ref().unwrap().preview_named(&lost_hash));
    let advisory = preview_repack(&preview, |m| m.replace(&hash.to_hex(), &lost_hash.to_hex()));
    g.rx = advisory.clone();
    assert_eq!(g.live_accept(g.rx.len()), ACCEPT_HELD, "{}", g.error());
    assert!(g.applier.as_ref().unwrap().loading_preview(&lost_hash).is_none());
    // The shell reports the coding resync after the already-buffered advisory record.
    if predict_failure { g.transport_skip(); }
    g.rx = preview_repack(&lost, |m| m.replace("\"seq\":2", "\"seq\":3")
        .replace("\"frame\":2", "\"frame\":3"));
    assert!(g.live_accept(g.rx.len()) >= 0, "{}", g.error());
    assert_eq!(g.validator.as_ref().unwrap().state().seq, 3);
    assert!(!g.predict_await_full);
    assert!(!g.validator.as_ref().unwrap().skipping());
    g.rx = advisory;
    assert_eq!(g.live_accept(g.rx.len()), ACCEPT_LOADING_PREVIEW, "{}", g.error());
    assert_eq!(g.applier.as_ref().unwrap().loading_preview(&lost_hash).unwrap().rgba, [1, 2, 3, 4]);
    // Strict unknown-hash validation resumes after the full.
    g.rx = preview_repack(&preview, |m| m.replace(&hash.to_hex(), &Hash([0xcd; 32]).to_hex()));
    assert_eq!(g.live_accept(g.rx.len()), -1);
    assert!(g.error().starts_with("preview-unknown:"), "{}", g.error());
}

#[test]
#[wasm_bindgen]
pub fn regression_loading_preview_after_transport_skip() {
    preview_recovery(false);
}

#[test]
#[wasm_bindgen]
pub fn regression_loading_preview_after_predict_failure() {
    preview_recovery(true);
}

#[test]
#[wasm_bindgen]
pub fn regression_loading_previews_survive_rebuild_and_prune() {
    for reupload in [false, true] {
        let (mut g, tx, preview, hash) = preview_receiver();
        g.opts.rebuild_reupload = reupload;
        g.rx = preview_repack(&preview, |m| m.replace("\"region\":null", "\"region\":[0,0,1,1]"));
        assert_eq!(g.live_accept(g.rx.len()), ACCEPT_LOADING_PREVIEW);
        let revision = g.applier.as_ref().unwrap().loading_preview_revision();
        assert!(g.live_rebuild() >= 0, "{}", g.error());
        let a = g.applier.as_ref().unwrap();
        assert_eq!(a.loading_preview(&hash).unwrap().rgba, [1, 2, 3, 4]);
        assert_eq!(a.loading_preview_region(&hash, Some([0, 0, 1, 1])).unwrap().rgba, [1, 2, 3, 4]);
        assert!(a.loading_preview_revision() >= revision);
        let removed = preview_repack(&tx, |m| m.replace(&hash.to_hex(), &Hash([0xab; 32]).to_hex())
            .replace("\"seq\":1", "\"seq\":2").replace("\"frame\":1", "\"frame\":2")
            .replace("\"version\":1", "\"version\":2"));
        // Rebuild must prune against the current validator even if the old applier was stale.
        g.validator.as_mut().unwrap().accept(&removed, 0).unwrap();
        assert!(g.live_rebuild() >= 0, "{}", g.error());
        let a = g.applier.as_ref().unwrap();
        assert!(a.loading_preview(&hash).is_none());
        assert!(a.loading_preview_region(&hash, Some([0, 0, 1, 1])).is_none());
        assert!(a.loading_preview_revision() > revision);
    }
}

#[test]
fn restore_takes_the_executor_limit_before_replaying_the_frame() {
    let (mut g, _, _, _) = preview_receiver();
    g.applier.as_mut().unwrap().max_texture_side = 8192;
    for limit in [4096, 8192] {
        g.restore_executor(limit);
        assert_eq!(g.applier.as_ref().unwrap().max_texture_side, 4096);
    }
}

#[test]
#[wasm_bindgen]
pub fn regression_a_resync_keeps_the_smallest_texture_limit() {
    let (mut g, _, _, _) = preview_receiver();
    let limit = |g: &GswRs| g.applier.as_ref().unwrap().delivery.max_texture_side;
    g.set_max_texture_side(4096);
    assert_eq!(limit(&g), Some(4096));
    // The context came back with a larger limit: the running session stated the smaller one.
    g.set_max_texture_side(8192);
    assert_eq!(limit(&g), Some(4096));
    assert_eq!(g.applier.as_ref().unwrap().max_texture_side, 8192);
    assert!(g.live_rebuild() >= 0, "{}", g.error());
    assert_eq!(limit(&g), Some(4096));
    assert_eq!(g.opts.max_texture_side, Some(8192), "the next session's");
    g.set_max_texture_side(2048);
    assert_eq!(limit(&g), Some(2048));
}

#[test]
#[wasm_bindgen]
pub fn regression_restore_limit_synchronizes_backing_and_presentation() {
    let (mut g, _, _, _) = preview_receiver();
    g.presentation_viewport = g.viewport;
    g.presentation.target = [640, 360];
    for (limit, size, scale) in [(8192, [640, 360], 1.), (320, [320, 180], 0.5)] {
        g.set_max_texture_side(limit);
        assert_eq!(g.resync_executor(), 0);
        let a = g.applier.as_ref().unwrap();
        assert_eq!([a.list.target.width, a.list.target.height], size);
        assert_eq!(g.presentation.target, size);
        assert_eq!(g.backing_ratio(), [scale, scale]);
        assert_eq!(g.presentation_viewport.unwrap().width, 640);
        assert!(g.backing_info().contains(&format!("\"backing_w\":{}", size[0])));
    }
}

fn large_presentation() -> GswRs {
    let (mut g, _, _, _) = preview_receiver();
    let vp = Viewport { width: 5120, height: 2880, ..g.viewport.unwrap() };
    g.presentation_viewport = Some(vp);
    g.presentation.target = [vp.width, vp.height];
    g.viewport = Some(vp);
    let a = g.applier.as_mut().unwrap();
    a.set_viewport(vp);
    a.max_texture_side = 8192;
    g
}

fn assert_backing(g: &GswRs, size: [u32; 2]) {
    let a = g.applier.as_ref().unwrap();
    assert_eq!(g.presentation.target, size);
    assert_eq!([a.list.target.width, a.list.target.height], size);
    let p = g.presentation_viewport.unwrap();
    assert_eq!([p.width, p.height], [5120, 2880]);
    let ratio = g.backing_ratio();
    assert_eq!(presentation_xform(a.viewport().global_xform, ratio).map(|v| v as f32), geom::IDENTITY);
}

#[test]
#[wasm_bindgen]
pub fn regression_scale_change_after_restore_respects_device_limit() {
    let mut g = large_presentation();
    g.restore_executor(4096);
    assert_backing(&g, [4096, 2304]);
    g.set_backing_scale(0.9).unwrap();
    assert_backing(&g, [4096, 2304]);
    g.set_backing_scale(0.5).unwrap();
    assert_backing(&g, [2560, 1440]);
    for limit in [4096, 8192] {
        g.restore_executor(limit);
        assert_backing(&g, [2560, 1440]);
        assert_eq!(g.opts.backing, Some(0.5));
    }
}

#[test]
#[wasm_bindgen]
pub fn regression_reconnect_uses_requested_backing_scale() {
    let mut g = large_presentation();
    g.restore_executor(4096);
    let next = Viewport { width: 1920, height: 1080, ..g.presentation_viewport.unwrap() };
    assert_eq!(g.live_reset(true), 0);
    let viewport = g.session_backing(next, 4096);
    assert_eq!([viewport.width, viewport.height], [1920, 1080]);
    assert_eq!(viewport.global_xform, next.global_xform);
    let large = Viewport { width: 5120, height: 2880, ..next };
    let viewport = g.session_backing(large, 4096);
    assert_eq!([viewport.width, viewport.height], [4096, 2304]);
    assert_eq!(g.presentation_viewport.unwrap().width, 5120);
    assert_eq!(g.presentation.target, [4096, 2304]);
}

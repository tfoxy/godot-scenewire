use super::*;
use render_stream_core as fixture_core;
include!("../../../rs-core/src/apply/ablation_fixture.rs");

#[test]
#[wasm_bindgen]
pub fn regression_release_hint_metadata_does_not_hold_base_or_selected_variant() {
    std::panic::set_hook(Box::new(|info| {
        web_sys::console::error_1(&JsValue::from_str(&info.to_string()));
    }));
    let data = include_bytes!("../../../protocol/golden-24/hints.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
    for span in &spans[1..=10] {
        v.accept(span.bytes(data), span.offset).unwrap();
    }
    let hint = v.hints().find(|h| !h.variants.is_empty()).unwrap();
    let base = hint.hash;
    let variant = hint.variants[0].hash;
    // Construction retains the canvas without using it; hint queries need no GPU.
    let mut g = GswRs::new_without_canvas("{}").unwrap();
    let mut a = Applier::new(viewport());
    a.delivery.encodings = vec!["block".into(), "decoded".into()];
    a.delivery.gpu_formats = vec!["s3tc".into()];
    assert_eq!(a.delivery.select_hint(hint).unwrap().0, variant);
    g.validator = Some(v);
    g.applier = Some(a);
    for hashes in [vec![base], vec![variant], vec![base, variant]] {
        g.payloads = PayloadStore::default();
        for h in hashes {
            let mut px = fixture_core::apply::payloads::texture_rgba8(
                "RGBA8", 8, 8, &[255; 256],
            ).unwrap();
            px.refetchable = true;
            g.payloads.insert(h, fixture_core::apply::payloads::Decoded::Texture(px));
            assert_eq!(g.hint_state(&base.to_hex()), 1, "pixels are held before release");
            assert!(g.payloads.release_pixels(&h));
            assert!(g.payloads.has(&h));
            assert!(!g.payloads.has_body(&h));
        }
        assert_eq!(g.hint_state(&base.to_hex()), 0,
            "released metadata must leave the unnamed hint eligible for prefetch");
        assert!(g.hint_select(&base.to_hex()).contains(&variant.to_hex()),
            "the selected prefetch candidate must remain available");
    }
}

fn pending() -> (ReleaseQueue, PayloadStore, Applier, Hash) {
    let mut store = PayloadStore::default();
    let hash = Hash([42; 32]);
    let mut px = fixture_core::apply::payloads::texture_rgba8(
        "RGBA8",
        1025,
        1027,
        &vec![255; 4 * 1025 * 1027],
    )
    .unwrap();
    px.refetchable = true;
    store.insert(hash, fixture_core::apply::payloads::Decoded::Texture(px));
    let mut a = Applier::new(viewport());
    a.uploaded_hashes.insert(hash);
    let mut queue = ReleaseQueue::new();
    queue_uploaded(&mut queue, &mut store, &mut a, None, true);
    assert_eq!(queue.len(), 1);
    (queue, store, a, hash)
}

fn transcode_scene(
    format: &str,
    width: u32,
    height: u32,
    data: &[u8],
) -> (ResolvedState, Applier, PayloadStore, Hash) {
    let (mut state, mut a, mut store) = synthetic();
    let hash = Hash([42; 32]);
    let tex = state.textures.get_mut(&5).unwrap();
    tex.width = i64::from(width);
    tex.height = i64::from(height);
    tex.mipmaps = true;
    tex.variants.push(TextureVariant {
        encoding: VariantEncoding::Uastc,
        hash,
        opacity: None,
        payload_bytes: 256,
        format: None,
        params: None,
    });
    a.delivery.encodings = vec!["uastc".into(), "decoded".into()];
    let mut px =
        fixture_core::apply::payloads::texture_transcoded(format, width, height, true, data)
            .unwrap();
    px.refetchable = true;
    store.insert(hash, Decoded::Texture(px));
    a.apply(&state, &full_delta(&state), &store);
    (state, a, store, hash)
}

fn name_second_texture(state: &mut ResolvedState) -> TxDelta {
    let mut tex = state.textures[&5].clone();
    tex.id = 6;
    state.textures.insert(6, tex);
    let Command::TextureRect { tex, .. } = &mut state.items.get_mut(&9).unwrap().commands.list[0]
    else {
        panic!("fixture needs a textured item");
    };
    *tex = Some(6);
    TxDelta {
        textures_upserted: vec![6],
        items_upserted: vec![9],
        items_commands: vec![9],
        ..Default::default()
    }
}

fn restore_with_prepared_upload(initial_upload_drawn: bool, still_named: bool) {
    let (mut state, mut a, mut store, hash) = transcode_scene("ETC2_RGBA8", 16, 16, &[0; 368]);
    let mut q = ReleaseQueue::new();
    if initial_upload_drawn {
        let restored = store.textures[&hash].clone();
        a.list.consumed();
        queue_uploaded(&mut q, &mut store, &mut a, None, true);
        assert_eq!(a.restore_missing(&store), vec![hash]);
        // The KTX2 restore stages its pixels before the second transaction is accepted.
        store.insert(hash, Decoded::Texture(restored));
    } else {
        // The first apply queued an upload that the lost context never drew.
        assert!(a.restore_missing(&store).is_empty());
    }
    let original_state = state.clone();
    let delta = name_second_texture(&mut state);
    a.prepare(&state, &delta);
    let mut needed = Vec::new();
    a.needed(&state, &delta, &store, &mut needed);
    assert!(
        needed.is_empty(),
        "the accepted transaction already has the pixels"
    );
    restore_applier(&mut q, &mut a, &store, 0, None);
    a.list.consumed();
    queue_uploaded(&mut q, &mut store, &mut a, Some(&state), true);

    if still_named {
        a.apply(&state, &delta, &store);
        assert!(
            a.list.texture_ops.iter().any(|op| match *op {
                gsw_canvas_draw_list::TextureOp::UploadCompressed {
                    id: 6, bytes, len, ..
                } => a.list.texture_data(bytes, len as usize) == Some(&[0; 256][..]),
                _ => false,
            }),
            "the second texture must upload the shared transcode"
        );
    } else {
        assert!(
            store.has_pixels(&hash),
            "the prepared transaction could still upload the hash"
        );
        let delta = full_delta(&original_state);
        a.prepare(&original_state, &delta);
        a.apply(&original_state, &delta, &store);
        assert!(
            a.account.uploads.is_empty(),
            "the superseding state keeps the original texture"
        );
    }
    a.list.consumed();
    let accepted = if still_named { &state } else { &original_state };
    queue_uploaded(&mut q, &mut store, &mut a, Some(accepted), true);
    assert!(
        !store.has_pixels(&hash),
        "the next draw can release the transcode"
    );
}

#[test]
#[wasm_bindgen]
pub fn regression_release_restore_transcode_arrived_before_accept() {
    restore_with_prepared_upload(true, true);
}

#[test]
#[wasm_bindgen]
pub fn regression_release_restore_transcode_applied_before_loss() {
    restore_with_prepared_upload(false, true);
}

#[test]
#[wasm_bindgen]
pub fn regression_release_restore_transcode_if_the_pending_upload_is_superseded() {
    restore_with_prepared_upload(true, false);
}

#[test]
#[wasm_bindgen]
pub fn regression_release_restore_transcode_needed_by_prepared_flipbook() {
    use fixture_core::apply::lower::TexRef;
    use fixture_core::flipbooks::{Begin, Frame};
    use std::sync::Arc;

    let (mut state, mut a, mut store, hash) = transcode_scene("ETC2_RGBA8", 16, 16, &[0; 368]);
    let restored = store.textures[&hash].clone();
    let mut q = ReleaseQueue::new();
    a.list.consumed();
    queue_uploaded(&mut q, &mut store, &mut a, None, true);
    assert_eq!(a.restore_missing(&store), vec![hash]);
    store.insert(hash, Decoded::Texture(restored));

    let mut texture = state.textures[&5].clone();
    texture.id = 6;
    state.textures.insert(6, texture);
    let begin = Arc::new(Begin {
        id: 1,
        item: 9,
        command: 0,
        begin_us: 1000,
        fps: 10.,
        looping: false,
        frames: vec![Frame {
            texture: 6,
            source: [0., 0., 16., 16.],
            destination: [0., 0., 64., 32.],
        }],
    });
    let delta = TxDelta {
        textures_upserted: vec![6],
        ..Default::default()
    };
    a.prepare(&state, &delta);
    assert!(!a.texture_named(6));
    a.prepare_flipbooks(&state, std::iter::once(&begin));
    let mut needed = Vec::new();
    a.needed(&state, &delta, &store, &mut needed);
    a.append_flipbook_payloads(&state, &store, &mut needed);
    assert!(needed.is_empty());

    restore_applier(&mut q, &mut a, &store, 0, None);
    a.list.consumed();
    queue_uploaded(&mut q, &mut store, &mut a, Some(&state), true);

    a.apply(&state, &delta, &store);
    assert!(
        a.account
            .uploads
            .iter()
            .any(|upload| upload.id == 6 && upload.hash == Some(hash)),
        "the prepared flip-book texture must upload the shared transcode"
    );
    a.list.consumed();
    queue_uploaded(&mut q, &mut store, &mut a, Some(&state), true);
    assert!(
        !store.has_pixels(&hash),
        "the upload draw releases the transcode"
    );

    assert!(a.flipbook_picture(&state, 1000, 0., std::iter::once(&begin)));
    assert!(a.reapply(&state, &store));
    let items = a.lowered_items();
    let (_, item) = items.iter().find(|(id, _)| *id == 9).unwrap();
    assert_eq!(item.draws[0].tex, TexRef::Wire(6));
}

#[test]
#[wasm_bindgen]
pub fn regression_release_rgba_transcode_drains_after_the_prepared_upload() {
    let (mut state, mut a, mut store, hash) =
        transcode_scene("RGBA8", 1025, 1027, &vec![255; 4 * 1025 * 1027]);
    a.list.consumed();
    let mut q = ReleaseQueue::new();
    queue_uploaded(&mut q, &mut store, &mut a, None, true);
    assert_eq!(q.len(), 1);

    let delta = name_second_texture(&mut state);
    a.prepare(&state, &delta);
    let mut needed = Vec::new();
    a.needed(&state, &delta, &store, &mut needed);
    assert!(needed.is_empty());
    assert_eq!(
        drain_releases(&mut q, &mut store, &a, Some(&state), true, u64::MAX),
        1
    );
    a.apply(&state, &delta, &store);
    assert!(a
        .account
        .uploads
        .iter()
        .any(|upload| upload.id == 6 && upload.hash == Some(hash)));

    a.list.consumed();
    queue_uploaded(&mut q, &mut store, &mut a, None, true);
    drain_releases(&mut q, &mut store, &a, None, true, u64::MAX);
    assert!(!store.has_pixels(&hash));
}

#[test]
#[wasm_bindgen]
pub fn regression_release_uploaded_pixels_wait_for_slices_and_queue_deduplicates() {
    let (mut q, mut store, mut a, h) = pending();
    let weak = std::sync::Arc::downgrade(&store.textures[&h].rgba);
    a.uploaded_hashes.insert(h);
    queue_uploaded(&mut q, &mut store, &mut a, None, true);
    assert_eq!(q.len(), 1);
    assert_eq!(
        drain_releases(&mut q, &mut store, &a, None, true, OPACITY_RESOLVE_SLICE_PX),
        1
    );
    assert!(store.has_pixels(&h));
    assert!(weak.upgrade().is_some());
    let mut steps = 1;
    while drain_releases(&mut q, &mut store, &a, None, true, OPACITY_RESOLVE_SLICE_PX) > 0 {
        steps += 1;
        assert!(steps < 10);
    }
    assert!(steps > 1);
    assert!(!store.has_pixels(&h));
    assert!(weak.upgrade().is_none());
}

#[test]
#[wasm_bindgen]
pub fn regression_release_changed_revision_eviction_disabled_and_sabotage_discard_pending() {
    for case in 0..5 {
        let (mut q, mut store, mut a, h) = pending();
        drain_releases(&mut q, &mut store, &a, None, true, 1024);
        match case {
            0 => {
                let mut px = fixture_core::apply::payloads::texture_rgba8(
                    "RGBA8",
                    65,
                    67,
                    &vec![255; 4 * 65 * 67],
                )
                .unwrap();
                px.refetchable = true;
                store.insert(h, fixture_core::apply::payloads::Decoded::Texture(px));
            }
            1 => {
                store.release(&h);
            }
            2 => {}
            3 => a.sabotage.reupload = true,
            _ => {
                store.release_pixels(&h);
            }
        }
        assert_eq!(
            drain_releases(&mut q, &mut store, &a, None, case != 2, u64::MAX),
            0
        );
        if case == 0 || case == 2 || case == 3 {
            assert!(store.has_pixels(&h));
        }
    }
}

#[test]
#[wasm_bindgen]
pub fn regression_release_uploaded_new_revision_replaces_stale_cursor() {
    let (mut q, mut store, mut a, h) = pending();
    drain_releases(&mut q, &mut store, &a, None, true, 1024);
    let old_id = q[0].1;
    let mut px =
        fixture_core::apply::payloads::texture_rgba8("RGBA8", 65, 67, &vec![255; 4 * 65 * 67])
            .unwrap();
    px.refetchable = true;
    store.insert(h, fixture_core::apply::payloads::Decoded::Texture(px));
    a.uploaded_hashes.insert(h);
    queue_uploaded(&mut q, &mut store, &mut a, None, true);
    assert_eq!(q.len(), 1);
    assert_ne!(q[0].1, old_id);
    assert_eq!(q[0].2, 0);
    assert_eq!(drain_releases(&mut q, &mut store, &a, None, true, u64::MAX), 0);
    assert!(!store.has_pixels(&h));
}

#[test]
#[wasm_bindgen]
pub fn regression_release_completed_or_absent_opacity_releases_immediately() {
    for opacity in [false, true] {
        let (mut q, mut store, mut a, h) = pending();
        q.clear();
        if opacity {
            store.textures[&h].opacity.as_ref().unwrap().resolve_all();
        } else {
            store.textures.get_mut(&h).unwrap().opacity = None;
        }
        a.uploaded_hashes.insert(h);
        queue_uploaded(&mut q, &mut store, &mut a, None, true);
        assert!(q.is_empty());
        assert!(!store.has_pixels(&h));
    }
}

#[test]
#[wasm_bindgen]
pub fn regression_release_hash_that_becomes_surface_resident_keeps_pixels() {
    use fixture_core::state::*;
    let (mut q, mut store, mut a, h) = pending();
    drain_releases(&mut q, &mut store, &a, None, true, 1024);
    let (mut state, _, _) = synthetic();
    let mut tex = state.textures[&5].clone();
    tex.hash = Some(h);
    state.textures.insert(5, tex);
    // A real surface pass over the fixture's textured canvas becomes resident mid-drain.
    let data = include_bytes!("../../../protocol/golden-24/viewports.rs24");
    let spans = wire::split_records(data, 24).unwrap();
    let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(24)).unwrap();
    v.accept(spans[1].bytes(data), spans[1].offset).unwrap();
    let mut surface = v.state().viewports.values().next().unwrap().clone();
    surface.active = true;
    surface.parent = Some(0);
    surface.update = ViewportUpdate::Always;
    surface.canvases = vec![ViewportCanvas {
        canvas: 1,
        layer: 0,
        sublayer: 0,
    }];
    surface.canvas_xforms = vec![geom::IDENTITY];
    let mut target = v
        .state()
        .textures
        .values()
        .find(|t| t.viewport == Some(surface.id))
        .unwrap()
        .clone();
    target.id = 900;
    state.textures.insert(900, target);
    state
        .items
        .get_mut(&9)
        .unwrap()
        .commands
        .list
        .push(Command::TextureRect {
            tex: Some(900),
            tile: false,
            transpose: false,
            rect: [0.0, 0.0, 16.0, 16.0],
            modulate: [1.0; 4],
        });
    state.viewports.insert(surface.id, surface);
    a.apply(&state, &full_delta(&state), &store);
    assert!(
        surface_resident(&a, &h),
        "fixture must upload into a surface"
    );
    assert_eq!(drain_releases(&mut q, &mut store, &a, None, true, u64::MAX), 0);
    assert!(store.has_pixels(&h));
}

#[test]
#[wasm_bindgen]
pub fn regression_release_restore_mid_drain_requeues_same_paint() {
    let (state, mut a, mut store) = synthetic();
    let h = state.textures[&5].hash.unwrap();
    let mut px = fixture_core::apply::payloads::texture_rgba8(
        "RGBA8",
        1025,
        1027,
        &vec![255; 4 * 1025 * 1027],
    )
    .unwrap();
    px.refetchable = true;
    store.insert(h, fixture_core::apply::payloads::Decoded::Texture(px));
    a.apply(&state, &full_delta(&state), &store);
    let want = a.paint_digest();
    a.list.consumed();
    let mut q = ReleaseQueue::new();
    queue_uploaded(&mut q, &mut store, &mut a, None, true);
    assert_eq!(drain_releases(&mut q, &mut store, &a, None, true, 1024), 1);
    assert!(store.has_pixels(&h));
    restore_applier(&mut q, &mut a, &store, 0, None);
    assert!(q.is_empty());
    assert!(a.uploaded_hashes.contains(&h));
    assert_eq!(a.paint_digest(), want);
    a.list.consumed();
    queue_uploaded(&mut q, &mut store, &mut a, None, true);
    while drain_releases(&mut q, &mut store, &a, None, true, OPACITY_RESOLVE_SLICE_PX) > 0 {}
    assert!(!store.has_pixels(&h));
    assert_eq!(a.paint_digest(), want);
}

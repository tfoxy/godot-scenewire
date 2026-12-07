use super::override_tests::{applier, full_delta_tex, tex_scene};
use super::*;
use crate::state::*;

fn scene() -> (ResolvedState, PayloadStore, Hash) {
    let (s, mut store, h) = tex_scene();
    let mut px = payloads::texture_rgba8("RGBA8", 8, 8, &[255; 256]).unwrap();
    px.refetchable = true;
    store.insert(h, payloads::Decoded::Texture(px));
    (s, store, h)
}

#[test]
fn successful_upload_releases_pixels_after_consumption() {
    let (s, mut store, h) = scene();
    let weak = std::sync::Arc::downgrade(&store.textures[&h].rgba);
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    assert!(a.uploaded_hashes.contains(&h));
    assert!(store.release_pixels(&h));
    assert!(weak.upgrade().is_some(), "upload still owns pixels");
    a.list.consumed();
    assert!(weak.upgrade().is_none());
    assert_eq!(store.total_bytes(), 0);
    assert!(store.has(&h) && !store.has_pixels(&h));
    assert_eq!(store.textures[&h].level0_bytes, 256);
    assert!(!store.release_pixels(&h));
}

#[test]
fn same_hash_and_size_override_need_and_upload_nothing() {
    let (mut s, mut store, h) = scene();
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    a.list.consumed();
    a.uploaded_hashes.clear();
    store.release_pixels(&h);
    for size in [None, Some([32, 16])] {
        s.textures.get_mut(&5).unwrap().size_override = size;
        let d = TxDelta {
            textures_upserted: vec![5],
            ..Default::default()
        };
        a.prepare(&s, &d);
        let mut needed = Vec::new();
        a.needed(&s, &d, &store, &mut needed);
        assert!(needed.is_empty());
        a.apply(&s, &d, &store);
        assert!(a.uploaded_hashes.is_empty());
        a.list.consumed();
    }
}

#[test]
fn switch_back_shared_id_and_reset_need_released_hash() {
    let (mut s, mut store, h) = scene();
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    a.list.consumed();
    store.release_pixels(&h);
    // Another id sharing a released payload needs its own GPU upload.
    let mut t = s.textures[&5].clone();
    t.id = 6;
    s.textures.insert(6, t);
    s.items
        .get_mut(&super::override_tests::C1)
        .unwrap()
        .commands
        .list
        .push(Command::TextureRectRegion {
            tex: Some(6),
            transpose: false,
            clip_uv: false,
            rect: [40.0, 0.0, 8.0, 8.0],
            src: [0.0, 0.0, 8.0, 8.0],
            modulate: [1.0; 4],
        });
    let d = full_delta_tex(&s);
    a.prepare(&s, &d);
    let mut needed = Vec::new();
    a.needed(&s, &d, &store, &mut needed);
    assert_eq!(needed, vec![h]);
    // Switching the original id away and back also needs the released hash.
    let other = Hash([8; 32]);
    s.textures.get_mut(&5).unwrap().hash = Some(other);
    a.defer(other);
    a.apply(&s, &d, &store);
    s.textures.get_mut(&5).unwrap().hash = Some(h);
    a.prepare(&s, &d);
    a.needed(&s, &d, &store, &mut needed);
    assert_eq!(needed, vec![h]);
    // live_reset(keep_payloads) constructs a fresh applier with the retained store.
    let mut fresh = applier();
    fresh.prepare(&s, &d);
    fresh.needed(&s, &d, &store, &mut needed);
    assert_eq!(needed, vec![h]);
}

#[test]
fn restore_refetch_and_inherited_residency_match_unreleased_paint() {
    let (s, mut store, h) = scene();
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    let want = a.paint_digest();
    a.list.consumed();
    a.uploaded_hashes.clear();
    store.release_pixels(&h);
    assert_eq!(a.restore_missing(&store), vec![h]);
    a.context_restored(&store);
    assert!(a.uploaded_hashes.is_empty());
    assert!(a.list.texture_ops.is_empty());
    let (_, fetched, _) = scene();
    store.insert(h, payloads::Decoded::Texture(fetched.textures[&h].clone()));
    a.context_restored(&store);
    assert!(a.uploaded_hashes.contains(&h));
    assert_eq!(a.paint_digest(), want);
    a.list.consumed();
    a.uploaded_hashes.clear();
    store.release_pixels(&h);
    let mut rebuilt = applier();
    rebuilt.inherit_residency(a);
    let d = full_delta_tex(&s);
    rebuilt.prepare(&s, &d);
    let mut needed = Vec::new();
    rebuilt.needed(&s, &d, &store, &mut needed);
    assert!(needed.is_empty());
    rebuilt.apply(&s, &d, &store);
    assert!(rebuilt.uploaded_hashes.is_empty());
    assert_eq!(rebuilt.paint_digest(), want);
}

#[test]
fn inline_carried_and_curves_keep_pixels() {
    let (_, mut store, h) = scene();
    store.textures.get_mut(&h).unwrap().refetchable = false;
    assert!(
        !store.release_pixels(&h),
        "inline/carried have no HTTP provenance"
    );
    store.textures.get_mut(&h).unwrap().refetchable = true;
    store.textures.get_mut(&h).unwrap().height = 4;
    assert!(!store.release_pixels(&h));
    store.textures.get_mut(&h).unwrap().height = 8;
    store.textures.get_mut(&h).unwrap().floats = Some(vec![1.0; 256]);
    assert!(!store.release_pixels(&h));
}

#[test]
fn block_and_half_release_keep_upload_size() {
    for mut px in [
        payloads::texture_block_level0("DXT5", 8, 8, &[0; 64])
            .unwrap()
            .unwrap(),
        payloads::texture_rgba16f("RGBAH", 8, 8, &[0; 512])
            .unwrap()
            .unwrap(),
    ] {
        px.refetchable = true;
        let size = px.held_bytes();
        let h = Hash([1; 32]);
        let mut store = PayloadStore::default();
        store.insert(h, payloads::Decoded::Texture(px));
        assert!(store.release_pixels(&h));
        assert_eq!(store.textures[&h].level0_bytes, size);
        assert_eq!(store.total_bytes(), 0);
    }
}

#[test]
fn a_released_variant_waits_for_pixels_and_never_draws_the_previous_variant() {
    let (mut s, mut store, h) = scene();
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    let want = a.paint_digest();
    let draws = a.list.draws.len();
    a.list.consumed();
    store.release_pixels(&h);
    let other = Hash([9; 32]);
    store.insert(
        other,
        payloads::Decoded::Texture(
            payloads::texture_block_level0("DXT5", 8, 8, &[127; 64])
                .unwrap()
                .unwrap(),
        ),
    );
    s.textures
        .get_mut(&5)
        .unwrap()
        .variants
        .push(TextureVariant {
            encoding: VariantEncoding::Block,
            hash: other,
            opacity: None,
            payload_bytes: 64,
            format: Some("DXT5".into()),
            params: None,
        });
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,decoded", "s3tc").unwrap();
    a.delivery.upgrade = true;
    let d = TxDelta {
        textures_upserted: vec![5],
        ..Default::default()
    };
    a.apply(&s, &d, &store);
    a.list.consumed();
    a.delivery = crate::delivery::DeliveryPrefs::default();
    a.delivery.upgrade = true;
    a.defer(h);
    a.apply(&s, &d, &store);
    assert_eq!(a.list.draws.len(), draws - 1);
    assert!(!a.resident.contains_key(&5));
    let (_, fetched, _) = scene();
    store.insert(h, payloads::Decoded::Texture(fetched.textures[&h].clone()));
    assert!(a.revisit(&s, &store));
    assert_eq!(a.paint_digest(), want);
}

#[test]
fn kept_released_payload_needs_no_preferred_variant() {
    let (mut s, mut store, h) = scene();
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    let want = a.paint_digest();
    a.list.consumed();
    a.uploaded_hashes.clear();
    store.release_pixels(&h);
    s.textures
        .get_mut(&5)
        .unwrap()
        .variants
        .push(TextureVariant {
            encoding: VariantEncoding::Block,
            hash: Hash([9; 32]),
            opacity: None,
            payload_bytes: 64,
            format: Some("DXT5".into()),
            params: None,
        });
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,decoded", "s3tc").unwrap();
    let d = TxDelta {
        textures_upserted: vec![5],
        ..Default::default()
    };
    a.prepare(&s, &d);
    let mut needed = Vec::new();
    a.needed(&s, &d, &store, &mut needed);
    assert!(needed.is_empty());
    a.apply(&s, &d, &store);
    assert!(a.uploaded_hashes.is_empty());
    assert_eq!(a.paint_digest(), want);
}

#[test]
fn restore_mid_opacity_drain_preserves_paint_and_pixels() {
    let (s, mut store, h) = scene();
    let mut px = payloads::texture_rgba8("RGBA8", 1025, 1027,
        &vec![255; 4 * 1025 * 1027]).unwrap();
    px.refetchable = true;
    store.insert(h, payloads::Decoded::Texture(px));
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    let want = a.paint_digest();
    a.list.consumed();
    let o = store.textures[&h].opacity.as_ref().unwrap().clone();
    let mut cursor = 0;
    assert!(!o.resolve_some(&mut cursor, 1024).1);
    assert!(store.has_pixels(&h));
    assert!(a.restore_missing(&store).is_empty());
    a.context_restored(&store);
    assert!(a.uploaded_hashes.contains(&h));
    assert_eq!(a.paint_digest(), want);
    a.list.consumed();
    while !o.resolve_some(&mut cursor, 262_144).1 {}
    assert!(store.release_pixels(&h));
    assert_eq!(a.paint_digest(), want);
}

// Match GswRs::apply: prepare and absorb run before sync_textures, including when the
// HTTP fetch was just deferred. Retained metadata must not settle that fetch.
fn apply_waiting(a: &mut Applier, s: &ResolvedState, d: &TxDelta, store: &PayloadStore, h: Hash) {
    a.defer(h);
    a.prepare(s, d);
    assert!(
        !a.absorb_deferred(s, store),
        "released metadata is not an arrived body"
    );
    a.apply(s, d, store);
    assert!(a.is_deferred(&h));
    assert!(!a.needs_revisit(s, store));
    assert!(!a.revisit(s, store));
}

fn refetch(a: &mut Applier, s: &ResolvedState, store: &mut PayloadStore, h: Hash, want: Hash) {
    let (_, fetched, _) = scene();
    store.insert(h, payloads::Decoded::Texture(fetched.textures[&h].clone()));
    assert!(a.needs_revisit(s, store));
    assert!(a.revisit(s, store));
    assert!(!a.is_deferred(&h));
    assert_eq!(a.paint_digest(), want);
}

#[test]
fn deferred_refetch_for_second_id_survives_production_apply_order() {
    let (mut s, mut store, h) = scene();
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    a.list.consumed();
    let mut t = s.textures[&5].clone();
    t.id = 6;
    s.textures.insert(6, t);
    s.items
        .get_mut(&super::override_tests::C1)
        .unwrap()
        .commands
        .list
        .push(Command::TextureRect {
            tex: Some(6),
            tile: false,
            transpose: false,
            rect: [40.0, 0.0, 8.0, 8.0],
            modulate: [1.0; 4],
        });
    s.items
        .get_mut(&super::override_tests::C1)
        .unwrap()
        .content_version += 1;
    let d = full_delta_tex(&s);
    let mut control = applier();
    control.apply(&s, &d, &store);
    assert!(store.release_pixels(&h));
    apply_waiting(&mut a, &s, &d, &store, h);
    assert!(a.resident.contains_key(&5));
    assert!(!a.resident.contains_key(&6));
    assert_eq!(a.list.draws.len() + 1, control.list.draws.len());
    refetch(&mut a, &s, &mut store, h, control.paint_digest());
}

#[test]
fn deferred_refetch_for_variant_switch_frees_old_variant_in_production_order() {
    let (mut s, mut store, h) = scene();
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    let want = a.paint_digest();
    let draws = a.list.draws.len();
    a.list.consumed();
    assert!(store.release_pixels(&h));
    let other = Hash([9; 32]);
    store.insert(
        other,
        payloads::Decoded::Texture(
            payloads::texture_block_level0("DXT5", 8, 8, &[127; 64])
                .unwrap()
                .unwrap(),
        ),
    );
    s.textures
        .get_mut(&5)
        .unwrap()
        .variants
        .push(TextureVariant {
            encoding: VariantEncoding::Block,
            hash: other,
            opacity: None,
            payload_bytes: 64,
            format: Some("DXT5".into()),
            params: None,
        });
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,decoded", "s3tc").unwrap();
    a.delivery.upgrade = true;
    let d = TxDelta {
        textures_upserted: vec![5],
        ..Default::default()
    };
    a.prepare(&s, &d);
    a.absorb_deferred(&s, &store);
    a.apply(&s, &d, &store);
    assert_eq!(a.resident[&5].hash, Some(other));
    a.list.consumed();
    a.delivery = crate::delivery::DeliveryPrefs::default();
    a.delivery.upgrade = true;
    apply_waiting(&mut a, &s, &d, &store, h);
    assert!(!a.resident.contains_key(&5));
    assert!(a
        .list
        .texture_ops
        .contains(&gsw_canvas_draw_list::TextureOp::Free { id: 5 }));
    assert_eq!(a.list.draws.len(), draws - 1);
    refetch(&mut a, &s, &mut store, h, want);
}

#[test]
fn deferred_refetch_after_keep_payloads_reset_survives_production_apply_order() {
    let (s, mut store, h) = scene();
    let mut control = applier();
    let d = full_delta_tex(&s);
    control.apply(&s, &d, &store);
    let want = control.paint_digest();
    let draws = control.list.draws.len();
    control.list.consumed();
    assert!(store.release_pixels(&h));
    let mut rebuilt = applier();
    apply_waiting(&mut rebuilt, &s, &d, &store, h);
    assert!(!rebuilt.resident.contains_key(&5));
    assert_eq!(rebuilt.list.draws.len(), draws - 1);
    refetch(&mut rebuilt, &s, &mut store, h, want);
}

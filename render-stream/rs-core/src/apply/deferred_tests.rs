//! A live client's deferred payloads (`Applier::defer`): the transaction applies without them,
//! what draws them is skipped unless the texture's old image, of the same size and format, can
//! stand in. Once they reach the store, a revisit or the next transaction's apply draws them.

use super::override_tests::{applier, full_delta, full_delta_tex, mesh_scene, tex_scene, C1, C2};
use super::*;
use crate::state::*;

fn oracle(s: &ResolvedState, d: &TxDelta, store: &PayloadStore) -> (Hash, usize) {
    let mut a = applier();
    a.apply(s, d, store);
    (a.paint_digest(), a.list.draws.len())
}

fn pixels(seed: u8) -> payloads::TexturePixels {
    payloads::TexturePixels {
        width: 8,
        height: 8,
        rgba: vec![seed; 256].into(),
        format: "RGBA8".into(),
        mipmaps: false,
        data_len: 256,
        encoded_len: 0,
        refetchable: false,
        released: false,
        level0_bytes: (256) as u64,
        lower: Default::default(),
        compressed: None,
        half: None,
        floats: None,
        opacity: None,
    }
}

#[test]
fn a_deferred_texture_is_not_drawn_then_a_revisit_draws_it() {
    let (s, full, h) = tex_scene();
    let d = full_delta_tex(&s);
    let (want, want_draws) = oracle(&s, &d, &full);
    let empty = PayloadStore::default();
    let mut b = applier();
    b.prepare(&s, &d);
    let mut needed = Vec::new();
    b.needed(&s, &d, &empty, &mut needed);
    assert_eq!(needed, vec![h], "the texture's payload is the needed set");
    b.defer(h);
    b.apply(&s, &d, &empty);
    assert!(b.is_deferred(&h));
    assert_eq!(
        b.list.draws.len(),
        want_draws - 1,
        "the item drawing the texture was drawn"
    );
    assert!(
        !b.referenced_payload_hashes().contains(&h),
        "the deferred texture is resident"
    );
    // Nothing arrived: no revisit.
    assert!(!b.revisit(&s, &empty));
    // The payload arrives with no transaction: the revisit draws what the oracle draws.
    assert!(
        b.revisit(&s, &full),
        "the arrived payload was not revisited"
    );
    assert!(!b.is_deferred(&h) && b.deferred_len() == 0);
    assert_eq!(
        b.paint_digest(),
        want,
        "the revisit does not draw the state"
    );
    assert!(
        !b.revisit(&s, &full),
        "a second revisit had something to do"
    );
}

/// Gives texture 5 new content that is still in flight.
fn defer_update(a: &mut Applier, state: &mut ResolvedState, store: &PayloadStore, hash: Hash) {
    let t = state.textures.get_mut(&5).unwrap();
    t.version += 1;
    t.hash = Some(hash);
    let delta = TxDelta {
        seq: t.version,
        textures_upserted: vec![5],
        ..TxDelta::default()
    };
    a.prepare(state, &delta);
    let mut needed = Vec::new();
    a.needed(state, &delta, store, &mut needed);
    assert_eq!(needed, [hash]);
    a.defer(hash);
    a.apply(state, &delta, store);
}

#[test]
fn a_deferred_update_draws_the_old_image_until_the_newest_arrives() {
    let (mut s, mut store, old) = tex_scene();
    let mut b = applier();
    b.apply(&s, &full_delta_tex(&s), &store);
    let shown = b.list.draws.len();
    let [second, newest] = [Hash([8; 32]), Hash([9; 32])];
    for hash in [second, newest] {
        defer_update(&mut b, &mut s, &store, hash);
        assert_eq!((b.list.draws.len(), b.resident[&5].hash), (shown, Some(old)));
    }
    store.textures.insert(second, pixels(30));
    b.revisit(&s, &store);
    assert_eq!(b.resident[&5].hash, Some(old), "content that is no longer current was drawn");
    store.textures.insert(newest, pixels(40));
    assert!(b.revisit(&s, &store));
    assert_eq!(b.resident[&5].hash, Some(newest));
    assert_eq!(b.paint_digest(), oracle(&s, &full_delta_tex(&s), &store).0);
}

#[test]
fn a_deferred_update_of_another_shape_or_session_frees_the_old_image() {
    for case in ["size", "format", "session"] {
        let (mut s, store, _) = tex_scene();
        let mut b = applier();
        b.apply(&s, &full_delta_tex(&s), &store);
        let shown = b.list.draws.len();
        let t = s.textures.get_mut(&5).unwrap();
        match case {
            "size" => t.width *= 2,
            "format" => t.format = Some("RGB8".into()),
            // The next session can give the id to another image.
            _ => {
                let old = std::mem::replace(&mut b, applier());
                b.inherit_session_residency(old);
                t.hash = Some(Hash([8; 32]));
                b.defer(Hash([8; 32]));
                b.apply(&s, &full_delta_tex(&s), &store);
            }
        }
        if case != "session" {
            defer_update(&mut b, &mut s, &store, Hash([8; 32]));
        }
        assert!(!b.resident.contains_key(&5), "{case}");
        assert_eq!(b.list.draws.len(), shown - 1, "{case}");
    }
}

#[test]
fn a_deferred_mesh_is_not_drawn_then_a_revisit_draws_it() {
    let (s, full, h) = mesh_scene();
    let d = full_delta(&s);
    let (want, want_draws) = oracle(&s, &d, &full);
    let empty = PayloadStore::default();
    let mut b = applier();
    b.defer(h);
    b.apply(&s, &d, &empty);
    assert_eq!(
        b.list.draws.len(),
        want_draws - 1,
        "the item drawing the mesh was drawn"
    );
    assert!(b.revisit(&s, &full));
    assert_eq!(b.paint_digest(), want, "the revisit does not draw the mesh");
}

#[test]
fn the_next_transaction_absorbs_an_arrived_payload() {
    let (mut s, full, h) = tex_scene();
    let empty = PayloadStore::default();
    let mut b = applier();
    b.defer(h);
    b.apply(&s, &full_delta_tex(&s), &empty);
    // The next transaction moves another item; the payload arrived meanwhile.
    s.items.get_mut(&C2).unwrap().xform[4] += 20.0;
    let d = TxDelta {
        seq: 2,
        items_upserted: vec![C2],
        ..TxDelta::default()
    };
    b.prepare(&s, &d);
    assert!(
        !b.revisit(&s, &full),
        "a revisit ran over a prepared transaction"
    );
    assert!(b.absorb_deferred(&s, &full));
    b.apply(&s, &d, &full);
    let (want, _) = oracle(&s, &full_delta_tex(&s), &full);
    assert_eq!(
        b.paint_digest(),
        want,
        "the transaction's apply did not draw the arrived texture"
    );
    // C1 draws the texture: the item itself was never upserted again.
    assert!(b.items.contains_key(&C1));
}

fn add_uastc(state: &mut ResolvedState) -> Hash {
    let uastc = Hash([42; 32]);
    let texture = state.textures.get_mut(&5).unwrap();
    texture.variants.push(TextureVariant {
        encoding: VariantEncoding::Uastc,
        opacity: None,
        hash: uastc,
        payload_bytes: 100,
        format: None,
        params: None,
    });
    uastc
}

fn uastc_scene() -> (ResolvedState, PayloadStore, Hash, Hash) {
    let (mut state, store, decoded) = tex_scene();
    let uastc = add_uastc(&mut state);
    (state, store, decoded, uastc)
}

fn upgrade_applier() -> Applier {
    let mut a = applier();
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,uastc,decoded", "etc2,astc").unwrap();
    a.delivery.upgrade = true;
    a
}

fn defer_upgrade(a: &mut Applier, state: &ResolvedState, store: &PayloadStore, uastc: Hash) {
    let delta = TxDelta {
        seq: 2,
        textures_upserted: vec![5],
        ..TxDelta::default()
    };
    a.prepare(state, &delta);
    let mut needed = Vec::new();
    a.needed(state, &delta, store, &mut needed);
    assert_eq!(needed, [uastc]);
    a.defer(uastc);
    a.apply(state, &delta, store);
}

fn arrive_uastc(store: &mut PayloadStore, uastc: Hash) {
    let blocks = [0; 64];
    let pixels = payloads::texture_transcoded("ASTC_4x4", 8, 8, false, &blocks).unwrap();
    store.insert(uastc, payloads::Decoded::Texture(pixels));
}

#[test]
fn deferred_uastc_upgrade_keeps_drawing_until_the_variant_arrives() {
    let (mut state, mut store, decoded) = tex_scene();
    let mut a = upgrade_applier();
    a.apply(&state, &full_delta_tex(&state), &store);
    let draws = a.list.draws.len();
    let uastc = add_uastc(&mut state);
    defer_upgrade(&mut a, &state, &store, uastc);

    assert_eq!(a.list.draws.len(), draws);
    assert_eq!(a.resident[&5].hash, Some(decoded));
    assert_eq!(a.stats.texture_frees, 0);
    arrive_uastc(&mut store, uastc);
    assert!(a.revisit(&state, &store));
    assert_eq!(a.list.draws.len(), draws);
    assert_eq!(a.resident[&5].hash, Some(uastc));
    assert!(!a.referenced_payload_hashes().contains(&decoded));
}

#[test]
fn deferred_uastc_upgrade_keeps_drawing_in_a_surface() {
    let (textures, mut store, decoded) = tex_scene();
    let mut state = super::surface_tests::scene();
    state.textures.insert(5, textures.textures[&5].clone());
    state.items.get_mut(&20).unwrap().commands = textures.items[&C1].commands.clone();
    let mut a = upgrade_applier();
    a.stream_version = 16;
    a.apply(&state, &full_delta_tex(&state), &store);
    let pass = a.surfaces.as_ref().unwrap().applier(5).unwrap();
    let draws = pass.list.draws.len();
    assert!(draws > 0);
    let uastc = add_uastc(&mut state);
    defer_upgrade(&mut a, &state, &store, uastc);

    let pass = a.surfaces.as_ref().unwrap().applier(5).unwrap();
    assert_eq!(pass.list.draws.len(), draws);
    assert_eq!(pass.resident[&5].hash, Some(decoded));
    assert_eq!(a.stats.texture_frees, 0);
    // Re-lower the surface item while the upgrade is still in flight.
    let item = state.items.get_mut(&20).unwrap();
    item.content_version += 1;
    let Command::TextureRectRegion { rect, .. } = &mut item.commands.list[0] else {
        unreachable!();
    };
    rect[0] += 1.0;
    let delta = TxDelta {
        seq: 3,
        items_upserted: vec![20],
        items_commands: vec![20],
        ..TxDelta::default()
    };
    a.apply(&state, &delta, &store);
    let pass = a.surfaces.as_ref().unwrap().applier(5).unwrap();
    assert_eq!(pass.list.draws.len(), draws);

    arrive_uastc(&mut store, uastc);
    assert!(a.revisit(&state, &store));
    let pass = a.surfaces.as_ref().unwrap().applier(5).unwrap();
    assert_eq!(pass.list.draws.len(), draws);
    assert_eq!(pass.resident[&5].hash, Some(uastc));
}

#[test]
fn refused_uastc_requests_no_replacement_for_resident_decoded_pixels() {
    let (mut state, mut store, decoded) = tex_scene();
    let decoded_pixels = store.textures.remove(&decoded).unwrap();
    store.insert(
        decoded,
        payloads::Decoded::Texture(payloads::TexturePixels {
            refetchable: true,
            ..decoded_pixels
        }),
    );
    let mut a = upgrade_applier();
    a.apply(&state, &full_delta_tex(&state), &store);
    let draws = a.list.draws.len();
    assert!(store.release_pixels(&decoded));
    let uastc = add_uastc(&mut state);
    defer_upgrade(&mut a, &state, &store, uastc);

    assert_eq!(a.kept.get(&5), Some(&decoded));
    assert!(a.refuse_transcode(&state, uastc).is_empty());
    assert!(a.reapply(&state, &store));
    assert_eq!(a.list.draws.len(), draws);
    assert_eq!(a.resident[&5].hash, Some(decoded));
    assert!(!a.kept.contains_key(&5));
    assert_eq!(a.deferred_len(), 0);
}

#[test]
fn refused_uastc_requests_no_replacement_until_the_texture_is_named() {
    let (mut state, _, decoded, uastc) = uastc_scene();
    let commands = std::mem::take(&mut state.items.get_mut(&C1).unwrap().commands);
    let mut a = upgrade_applier();
    let store = PayloadStore::default();
    a.apply(&state, &full_delta_tex(&state), &store);
    assert!(!a.texture_named(5));
    assert!(a.refuse_transcode(&state, uastc).is_empty());
    assert_eq!(a.deferred_len(), 0);

    state.items.get_mut(&C1).unwrap().commands = commands;
    let delta = TxDelta {
        seq: 2,
        items_upserted: vec![C1],
        items_commands: vec![C1],
        ..TxDelta::default()
    };
    a.prepare(&state, &delta);
    let mut needed = Vec::new();
    a.needed(&state, &delta, &store, &mut needed);
    assert_eq!(needed, [decoded]);
}

#[test]
fn transcode_failure_replaces_the_current_deferred_texture() {
    let (state, store, decoded, uastc) = uastc_scene();
    let mut a = applier();
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,uastc,decoded", "astc").unwrap();
    a.defer(uastc);
    a.apply(&state, &full_delta_tex(&state), &PayloadStore::default());

    assert_eq!(a.refuse_transcode(&state, uastc), vec![decoded]);
    assert!(!a.is_deferred(&uastc));
    assert!(a.is_deferred(&decoded));
    assert!(a.revisit(&state, &store));
    assert!(a.referenced_payload_hashes().contains(&decoded));
}

#[test]
fn late_transcode_failure_of_a_superseded_texture_fetches_nothing() {
    let (mut state, _, _, uastc) = uastc_scene();
    let mut a = applier();
    a.delivery = crate::delivery::DeliveryPrefs::parse("uastc,decoded", "astc").unwrap();
    a.defer(uastc);
    a.apply(&state, &full_delta_tex(&state), &PayloadStore::default());
    let texture = state.textures.get_mut(&5).unwrap();
    texture.variants.clear();
    texture.version += 1;
    texture.hash = Some(Hash([43; 32]));

    assert!(a.refuse_transcode(&state, uastc).is_empty());
    assert_eq!(a.deferred_len(), 0);
}

#[test]
fn a_refused_transcode_is_never_selected_again() {
    let (state, _, decoded, uastc) = uastc_scene();
    let mut a = applier();
    a.delivery = crate::delivery::DeliveryPrefs::parse("uastc,decoded", "astc").unwrap();
    assert_eq!(a.delivery.select(&state.textures[&5]).unwrap().hash, uastc);

    let mut empty = state.clone();
    empty.textures.clear();
    a.refuse_transcode(&empty, uastc);
    assert_eq!(
        a.delivery.select(&state.textures[&5]).unwrap().hash,
        decoded
    );
}

#[test]
fn oversized_compressed_uploads_refetch_the_decoded_texture() {
    let (mut state, complete, decoded, uastc) = uastc_scene();
    let block = Hash([43; 32]);
    state.textures.get_mut(&5).unwrap().variants.push(TextureVariant {
        encoding: VariantEncoding::Block,
        opacity: None,
        hash: block,
        payload_bytes: 64,
        format: Some("ASTC_4x4".into()),
        params: None,
    });
    let mut store = PayloadStore::default();
    arrive_uastc(&mut store, uastc);
    arrive_uastc(&mut store, block);
    for first in ["block,uastc,decoded", "uastc,block,decoded"] {
        let mut a = applier();
        a.delivery = crate::delivery::DeliveryPrefs::parse(first, "astc").unwrap();
        let delta = full_delta_tex(&state);
        a.apply(&state, &delta, &store);
        let compressed = if first.starts_with("block") { block } else { uastc };
        assert_eq!(a.resident[&5].hash, Some(compressed));

        let (refused, replacements) = a.refuse_oversized_uploads(&state, 4);
        assert_eq!(refused, [uastc, block]);
        assert_eq!(replacements, [decoded]);
        assert!(!a.resident.contains_key(&5));
        assert!(!a.list.texture_ops.iter().any(|op| {
            matches!(op, gsw_canvas_draw_list::TextureOp::UploadCompressed { .. })
        }));
        assert_eq!(a.delivery.select(&state.textures[&5]).unwrap().hash, decoded);
        assert!(a.is_deferred(&decoded));
        assert!(a.revisit(&state, &complete));
        assert_eq!(a.resident[&5].hash, Some(decoded));
        assert!(!a.is_deferred(&decoded));
    }
}

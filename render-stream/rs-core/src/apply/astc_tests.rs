//! An image whose ASTC variant the host is still preparing: nothing is requested for it, what is
//! resident at its version keeps drawing, and the settled variant uploads once.

use super::override_tests::{applier, full_delta_tex, tex_scene, C1, G, P};
use super::*;
use crate::state::*;

const ASTC: Hash = Hash([42; 32]);

fn prefs(upgrade: bool) -> Applier {
    let mut a = applier();
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,astc,decoded", "etc2,astc").unwrap();
    a.delivery.upgrade = upgrade;
    a
}

fn delta(seq: i64) -> TxDelta {
    TxDelta { seq, textures_upserted: vec![5], ..TxDelta::default() }
}

fn settle(state: &mut ResolvedState, opacity: Option<(Hash, u64)>) {
    let t = state.textures.get_mut(&5).unwrap();
    t.pending = PendingVariants::NONE;
    t.variants.push(TextureVariant {
        encoding: VariantEncoding::Astc,
        opacity,
        hash: ASTC,
        payload_bytes: 100,
        format: Some("ASTC_4x4".into()),
        params: Some("astcenc-5.3.0/4x4/ldr-linear/fastest".into()),
    });
}

fn body() -> payloads::Decoded {
    payloads::Decoded::Texture(
        payloads::texture_transcoded("ASTC_4x4", 8, 8, false, &[0; 64]).unwrap(),
    )
}

/// Prepare, record what would be fetched, and apply without waiting for anything.
fn step(a: &mut Applier, s: &ResolvedState, d: &TxDelta, store: &PayloadStore) -> Vec<Hash> {
    a.prepare(s, d);
    let mut needed = Vec::new();
    a.needed(s, d, store, &mut needed);
    let uploads: Vec<_> = a.prepared_texture_uploads(s).collect();
    assert!(needed.iter().all(|h| uploads.contains(h)));
    a.apply(s, d, store);
    needed
}

#[test]
fn a_late_variant_uploads_once_and_decoded_is_never_needed() {
    for upgrade in [false, true] {
        let (mut s, full, _) = tex_scene();
        let mut drawn = applier();
        drawn.apply(&s, &full_delta_tex(&s), &full);
        let draws = drawn.list.draws.len();

        s.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
        let mut store = PayloadStore::default();
        let mut a = prefs(upgrade);
        assert!(step(&mut a, &s, &full_delta_tex(&s), &store).is_empty());
        assert_eq!(a.list.draws.len(), draws - 1, "a loading image is skipped");
        assert_eq!((a.deferred_len(), a.stats.texture_uploads), (0, 0));
        assert!(!a.needs_revisit(&s, &store));
        // An unrelated re-lowering of the same entry changes nothing.
        assert!(step(&mut a, &s, &delta(2), &store).is_empty());

        settle(&mut s, None);
        a.prepare(&s, &delta(3));
        let mut needed = Vec::new();
        a.needed(&s, &delta(3), &store, &mut needed);
        assert_eq!(needed, [ASTC]);
        store.insert(ASTC, body());
        a.apply(&s, &delta(3), &store);
        assert_eq!(a.list.draws.len(), draws);
        assert_eq!(a.resident[&5].hash, Some(ASTC));
        assert_eq!(a.account.uploads.iter().filter(|u| u.hash == Some(ASTC)).count(), 1);
        assert!(step(&mut a, &s, &delta(4), &store).is_empty());
        assert_eq!(a.uploaded_hashes.len(), 1, "one body was ever uploaded");
    }
}

#[test]
fn a_dropped_pending_key_falls_back_to_decoded() {
    let (mut s, full, decoded) = tex_scene();
    s.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
    let mut a = prefs(true);
    let empty = PayloadStore::default();
    assert!(step(&mut a, &s, &full_delta_tex(&s), &empty).is_empty());
    s.textures.get_mut(&5).unwrap().pending = PendingVariants::NONE;
    a.prepare(&s, &delta(2));
    let mut needed = Vec::new();
    a.needed(&s, &delta(2), &empty, &mut needed);
    assert_eq!(needed, [decoded]);
    a.apply(&s, &delta(2), &full);
    assert_eq!(a.resident[&5].hash, Some(decoded));
}

#[test]
fn a_resident_payload_of_the_same_version_keeps_drawing_while_pending() {
    for upgrade in [false, true] {
        let (mut s, mut store, decoded) = tex_scene();
        let mut a = prefs(upgrade);
        a.apply(&s, &full_delta_tex(&s), &store);
        let draws = a.list.draws.len();
        s.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
        assert!(step(&mut a, &s, &delta(2), &store).is_empty());
        assert_eq!(a.list.draws.len(), draws);
        assert_eq!(a.resident[&5].hash, Some(decoded));
        assert_eq!(a.stats.texture_frees, 0);
        assert!(a.referenced_payload_hashes().contains(&decoded));

        // Under `upgrade` the variant replaces it, and it draws until the body arrives.
        settle(&mut s, None);
        a.prepare(&s, &delta(3));
        let mut needed = Vec::new();
        a.needed(&s, &delta(3), &store, &mut needed);
        assert_eq!(needed, if upgrade { vec![ASTC] } else { vec![] });
        if upgrade {
            a.defer(ASTC);
        }
        a.apply(&s, &delta(3), &store);
        assert_eq!((a.list.draws.len(), a.stats.texture_frees), (draws, 0));
        assert_eq!(a.resident[&5].hash, Some(decoded));
        if upgrade {
            store.insert(ASTC, body());
            assert!(a.revisit(&s, &store));
            assert_eq!(a.resident[&5].hash, Some(ASTC));
            assert_eq!(a.list.draws.len(), draws);
        }
    }
}

#[test]
fn older_content_is_not_drawn_while_pending() {
    let (mut s, store, _) = tex_scene();
    let mut a = prefs(false);
    a.apply(&s, &full_delta_tex(&s), &store);
    let draws = a.list.draws.len();
    let t = s.textures.get_mut(&5).unwrap();
    (t.version, t.hash, t.pending) = (2, Some(Hash([43; 32])), PendingVariants::ASTC);
    assert!(step(&mut a, &s, &delta(2), &store).is_empty());
    assert_eq!((a.list.draws.len(), a.stats.texture_frees), (draws - 1, 1));
    assert!(!a.resident.contains_key(&5));
}

#[test]
fn a_refused_variant_requests_the_decoded_payload() {
    let (mut s, _, decoded) = tex_scene();
    settle(&mut s, None);
    let empty = PayloadStore::default();
    let mut a = prefs(true);
    let d = full_delta_tex(&s);
    a.prepare(&s, &d);
    a.defer(ASTC);
    a.apply(&s, &d, &empty);
    assert_eq!(a.refuse_transcode(&s, ASTC), [decoded]);
    assert!(a.is_deferred(&decoded));
}

#[test]
fn a_pending_flipbook_frame_requests_nothing() {
    let (mut s, _, _) = tex_scene();
    s.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
    let begin = std::sync::Arc::new(crate::flipbooks::Begin {
        id: 1,
        item: C1,
        command: 0,
        begin_us: 0,
        fps: 10.0,
        looping: true,
        frames: vec![crate::flipbooks::Frame {
            texture: 5,
            source: [0.0, 0.0, 8.0, 8.0],
            destination: [0.0, 0.0, 30.0, 20.0],
        }],
    });
    let mut a = prefs(true);
    a.prepare_flipbooks(&s, std::iter::once(&begin));
    let store = PayloadStore::default();
    let mut out = Vec::new();
    a.append_flipbook_payloads(&s, &store, &mut out);
    assert!(out.is_empty());
    settle(&mut s, None);
    a.append_flipbook_payloads(&s, &store, &mut out);
    assert_eq!(out, [ASTC]);
}

#[test]
fn a_static_subtree_waits_for_a_pending_image_then_rebakes() {
    let (mut s, _, _) = tex_scene();
    s.items.get_mut(&G).unwrap().commands.list.clear();
    s.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
    let mut store = PayloadStore::default();
    let mut a = prefs(true);
    a.cover_walk = false;
    let mut vals = [0.0; super::overrides::OVERRIDE_FLOATS];
    (vals[0], vals[3], vals[11]) = (1.0, 1.0, 2.0);
    vals[6..11].fill(1.0);
    a.set_overrides(&[P as u32], &vals).unwrap();
    a.apply(&s, &full_delta_tex(&s), &store);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 0);
    settle(&mut s, None);
    store.insert(ASTC, body());
    a.list.consumed();
    a.apply(&s, &delta(2), &store);
    assert_eq!(a.static_cache.stats(P).unwrap().bakes, 1);
}

#[test]
fn the_opacity_proof_is_requested_only_with_the_selected_astc_body() {
    let (mut s, _, decoded) = tex_scene();
    let map = Hash([44; 32]);
    settle(&mut s, Some((map, 18)));
    let mut store = PayloadStore::default();
    store.set_opacity_maps(true);
    for (family, want) in [("astc", vec![ASTC, map]), ("etc2", vec![decoded])] {
        let mut a = applier();
        a.delivery = crate::delivery::DeliveryPrefs::parse("astc,decoded", family).unwrap();
        let d = full_delta_tex(&s);
        a.prepare(&s, &d);
        let mut needed = Vec::new();
        a.needed(&s, &d, &store, &mut needed);
        assert_eq!(needed, want, "{family}");
    }
}

#[test]
fn stopping_astc_replaces_uploaded_awaited_and_in_flight_textures_once() {
    for state in ["uploaded", "in flight", "awaited"] {
        let (mut s, full, decoded) = tex_scene();
        let draws = {
            let mut a = applier();
            a.apply(&s, &full_delta_tex(&s), &full);
            a.list.draws.len()
        };
        let mut store = PayloadStore::default();
        let mut a = prefs(true);
        let d = full_delta_tex(&s);
        if state == "awaited" {
            s.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
        } else {
            settle(&mut s, None);
        }
        if state == "uploaded" {
            store.insert(ASTC, body());
        }
        a.prepare(&s, &d);
        if state == "in flight" {
            a.defer(ASTC);
        }
        a.apply(&s, &d, &store);

        let (refused, replacements) = a.stop_astc(&s, &store, &[]);
        assert_eq!(refused, if state == "awaited" { vec![] } else { vec![ASTC] }, "{state}");
        assert_eq!(replacements, [decoded], "{state}");
        assert_eq!(a.stats.texture_frees, u32::from(state == "uploaded"));
        assert!(!a.is_deferred(&ASTC) && a.is_deferred(&decoded));
        assert!(!a.delivery.has_family("astc"));

        store.insert(decoded, payloads::Decoded::Texture(full.textures[&decoded].clone()));
        assert!(a.revisit(&s, &store), "{state}");
        assert_eq!(a.resident[&5].hash, Some(decoded));
        assert_eq!(a.list.draws.len(), draws);
        // Nothing asks for ASTC again, whatever the host still lists.
        assert!(step(&mut a, &s, &delta(3), &store).is_empty());
        assert_eq!(a.stop_astc(&s, &PayloadStore::default(), &[]), (vec![], vec![]));
    }
}

#[test]
fn a_context_restore_fetches_no_decoded_body_for_an_awaited_texture() {
    let (mut s, mut store, decoded) = tex_scene();
    let px = store.textures.remove(&decoded).unwrap();
    store.insert(
        decoded,
        payloads::Decoded::Texture(payloads::TexturePixels { refetchable: true, ..px }),
    );
    let mut a = prefs(true);
    a.apply(&s, &full_delta_tex(&s), &store);
    let draws = a.list.draws.len();
    // Held pixels are uploaded again, so the texture stays.
    s.textures.get_mut(&5).unwrap().pending = PendingVariants::ASTC;
    step(&mut a, &s, &delta(2), &store);
    assert_eq!(a.restore_awaited(&s, &store), 0);
    assert!(store.release_pixels(&decoded));
    assert_eq!(a.restore_missing(&store), [decoded]);
    assert_eq!(a.restore_awaited(&s, &store), 1);
    assert!(a.restore_missing(&store).is_empty());
    assert_eq!(a.deferred_len(), 0);
    assert!(a.revisit(&s, &store));
    assert_eq!(a.list.draws.len(), draws - 1);
}

/// A verified GRT1 body, by the hash of its bytes.
fn wire_body(format: &str, side: u32, mipmaps: bool) -> (Hash, Vec<u8>) {
    let (w, h) = (u64::from(side), u64::from(side));
    let len = match crate::payload::block_data_bytes(format, w, h, mipmaps) {
        Some(n) => n as usize,
        None => 4 * (side * side) as usize,
    };
    let meta = format!(
        r#"{{"type":"texture-2d","format":"{format}","width":{side},"height":{side},"mipmaps":{mipmaps},"data_bytes":{len}}}"#
    );
    let mut out = crate::payload::GRT1_MAGIC.to_vec();
    out.extend((meta.len() as u32).to_le_bytes());
    out.extend(meta.as_bytes());
    out.extend((len as u32).to_le_bytes());
    out.resize(out.len() + len, 0);
    (crate::wire::sha256(&out), out)
}

/// Texture 5 selecting `body` as an 8x8 ASTC_4x4 variant without mipmaps, of `length` bytes.
fn select_body(s: &mut ResolvedState, hash: Hash, length: usize, opacity: Option<(Hash, u64)>) {
    settle(s, opacity);
    let v = &mut s.textures.get_mut(&5).unwrap().variants[0];
    (v.hash, v.payload_bytes) = (hash, length as i64);
}

/// The bodies that are not what `select_body` describes, with the length its entry states.
fn mismatched() -> Vec<(&'static str, Hash, Vec<u8>, usize)> {
    let case = |name, format, side, mips, extra| {
        let (hash, bytes) = wire_body(format, side, mips);
        let length = bytes.len() + extra;
        (name, hash, bytes, length)
    };
    vec![
        case("shape", "ASTC_4x4", 4, false, 0),
        case("format", "BPTC_RGBA", 8, false, 0),
        case("mip flag", "ASTC_4x4", 8, true, 0),
        case("length", "ASTC_4x4", 8, false, 16),
    ]
}

fn compressed_uploads(a: &Applier) -> usize {
    a.list
        .texture_ops
        .iter()
        .filter(|op| matches!(op, gsw_canvas_draw_list::TextureOp::UploadCompressed { .. }))
        .count()
}

#[test]
fn a_body_its_entry_does_not_describe_is_never_uploaded() {
    for (name, hash, bytes, length) in mismatched() {
        let (mut s, full, decoded) = tex_scene();
        select_body(&mut s, hash, length, None);
        let mut store = PayloadStore::default();
        store.provide(&bytes, &hash, crate::wire::LATEST, true).unwrap();
        let mut a = prefs(true);
        a.apply(&s, &full_delta_tex(&s), &store);
        assert_eq!(compressed_uploads(&a), 0, "{name}");
        assert!(!a.resident.contains_key(&5), "{name}");
        assert_eq!(a.take_refused_bodies(), Some((vec![hash], vec![decoded])), "{name}");
        assert_eq!(a.take_refused_bodies(), None);
        assert!(a.is_deferred(&decoded));
        store.insert(decoded, payloads::Decoded::Texture(full.textures[&decoded].clone()));
        assert!(a.revisit(&s, &store), "{name}");
        assert_eq!(a.resident[&5].hash, Some(decoded));

        // A fallback already in the store draws in the same apply, with nothing to fetch.
        let mut a = prefs(true);
        a.apply(&s, &full_delta_tex(&s), &store);
        assert_eq!(a.take_refused_bodies(), Some((vec![hash], vec![])), "{name}");
        assert_eq!((compressed_uploads(&a), a.resident[&5].hash), (0, Some(decoded)));
    }
}

#[test]
fn a_body_of_another_kind_falls_back() {
    let (mut s, _, decoded) = tex_scene();
    // A valid opacity map: 8x8, whole opaque.
    let bytes = [&crate::payload::GOM1_MAGIC[..], &[8, 0, 0, 0, 8, 0, 0, 0, 2, 1]].concat();
    let hash = crate::wire::sha256(&bytes);
    select_body(&mut s, hash, bytes.len(), None);
    let mut store = PayloadStore::default();
    store.set_opacity_maps(true);
    store.provide(&bytes, &hash, crate::wire::LATEST, true).unwrap();
    let mut a = prefs(true);
    a.apply(&s, &full_delta_tex(&s), &store);
    assert_eq!(a.take_refused_bodies(), Some((vec![hash], vec![decoded])));
}

#[test]
fn a_matching_wire_body_uploads() {
    let (mut s, _, _) = tex_scene();
    let (hash, bytes) = wire_body("ASTC_4x4", 8, false);
    select_body(&mut s, hash, bytes.len(), None);
    // Whole, staged and streamed bodies state the same length.
    let mut stage = payloads::PayloadStage::default();
    stage.stage(&bytes, &hash, crate::wire::LATEST, true).unwrap();
    let mut stream = payloads::PayloadStream::new(hash, crate::wire::LATEST, true, 0);
    stream.write(&bytes[..20]);
    stream.write(&bytes[20..]);
    for decoded in [stage.take(&hash).unwrap().decoded, stream.finish().unwrap().0] {
        let mut store = PayloadStore::default();
        store.insert(hash, decoded);
        let mut a = prefs(true);
        a.apply(&s, &full_delta_tex(&s), &store);
        assert_eq!((compressed_uploads(&a), a.take_refused_bodies()), (1, None));
        assert_eq!(a.resident[&5].hash, Some(hash));
    }
}

#[test]
fn a_cached_body_is_checked_again_for_a_changed_entry() {
    let (mut s, _, decoded) = tex_scene();
    let (hash, bytes) = wire_body("ASTC_4x4", 8, false);
    select_body(&mut s, hash, bytes.len(), None);
    let mut store = PayloadStore::default();
    store.provide(&bytes, &hash, crate::wire::LATEST, true).unwrap();
    let mut a = prefs(false);
    a.apply(&s, &full_delta_tex(&s), &store);
    a.list.consumed();
    assert_eq!(a.resident[&5].hash, Some(hash));
    // The next version names the same body for another size, so nothing would be uploaded for it.
    let t = s.textures.get_mut(&5).unwrap();
    (t.version, t.width, t.height) = (2, 4, 4);
    a.apply(&s, &delta(2), &store);
    assert_eq!(a.take_refused_bodies(), Some((vec![hash], vec![decoded])));
    assert!(!a.resident.contains_key(&5));
}

#[test]
fn a_restored_body_its_entry_does_not_describe_is_never_uploaded() {
    let (good, good_bytes) = wire_body("ASTC_4x4", 8, false);
    for (name, _, bytes, _) in mismatched().into_iter().filter(|c| c.0 != "length") {
        let (mut s, _, decoded) = tex_scene();
        select_body(&mut s, good, good_bytes.len(), None);
        let mut store = PayloadStore::default();
        store.provide(&good_bytes, &good, crate::wire::LATEST, true).unwrap();
        let mut a = prefs(false);
        a.apply(&s, &full_delta_tex(&s), &store);
        a.list.consumed();
        // The refetch answers something else under the name.
        store.provide(&bytes, &good, crate::wire::LATEST, false).unwrap();
        a.check_restored_body(&s, &store, good);
        assert_eq!(a.take_refused_bodies(), Some((vec![good], vec![decoded])), "{name}");
        assert!(a.revisit(&s, &store));
        a.context_restored(&store);
        assert_eq!(compressed_uploads(&a), 0, "{name}");

        // The body it had is taken back.
        store.provide(&good_bytes, &good, crate::wire::LATEST, true).unwrap();
        let mut a = prefs(false);
        a.apply(&s, &full_delta_tex(&s), &store);
        a.list.consumed();
        a.check_restored_body(&s, &store, good);
        assert_eq!(a.take_refused_bodies(), None);
        a.context_restored(&store);
        assert_eq!(compressed_uploads(&a), 1);
    }
}

#[test]
fn a_mismatched_body_gets_no_opacity_proof() {
    let map_body = |side: u32| {
        // A uniform, fully opaque map.
        let mut b = crate::payload::GOM1_MAGIC.to_vec();
        b.extend(side.to_le_bytes());
        b.extend(side.to_le_bytes());
        b.extend([2, 1]);
        b
    };
    let map = map_body(8);
    let map_hash = crate::wire::sha256(&map);
    let (good, good_bytes) = wire_body("ASTC_4x4", 8, false);
    let mut cases = vec![("match", good, good_bytes.clone(), good_bytes.len())];
    cases.extend(mismatched().into_iter().filter(|c| c.0 != "shape"));
    for (name, hash, bytes, length) in cases {
        let (mut s, _, _) = tex_scene();
        select_body(&mut s, hash, length, Some((map_hash, map.len() as u64)));
        let mut store = PayloadStore::default();
        store.set_opacity_maps(true);
        store.provide(&bytes, &hash, crate::wire::LATEST, true).unwrap();
        store.provide(&map, &map_hash, crate::wire::LATEST, true).unwrap();
        store.prepare_opacity_maps(&s);
        assert_eq!(store.textures[&hash].opacity.is_some(), name == "match", "{name}");
    }
}

#[test]
fn stopping_astc_drops_uploads_no_draw_consumed() {
    for format in ["ASTC_4x4", "ASTC_8x8"] {
        let (mut s, full, decoded) = tex_scene();
        let mut other = s.textures[&5].clone();
        let other_hash = Hash([46; 32]);
        (other.id, other.hash) = (6, Some(other_hash));
        s.textures.insert(6, other);
        let mut second = s.items[&C1].clone();
        second.id = C1 + 1;
        let Command::TextureRectRegion { tex, .. } = &mut second.commands.list[0] else {
            panic!("expected fixture to draw a texture region");
        };
        *tex = Some(6);
        s.items.insert(second.id, second);
        settle(&mut s, None);
        s.textures.get_mut(&5).unwrap().variants[0].format = Some(format.into());
        let mut store = PayloadStore::default();
        store.insert(
            ASTC,
            payloads::Decoded::Texture(
                payloads::texture_transcoded(format, 8, 8, false, &[0; 64]).unwrap(),
            ),
        );
        let pixels = || payloads::Decoded::Texture(full.textures[&decoded].clone());
        store.insert(other_hash, pixels());
        let mut a = prefs(true);
        a.apply(&s, &full_delta_tex(&s), &store);
        // A superseded upload of the same texture is still queued ahead of the newest one.
        let queued = a.list.texture_ops[..]
            .iter()
            .find(|op| matches!(op, gsw_canvas_draw_list::TextureOp::UploadCompressed { .. }))
            .copied()
            .unwrap();
        a.list.texture_ops.insert(0, queued);
        a.list.texture_ops.push(gsw_canvas_draw_list::TextureOp::Free { id: 99 });
        let unrelated = |a: &Applier| {
            a.list
                .texture_ops
                .iter()
                .filter(|op| {
                    matches!(op, gsw_canvas_draw_list::TextureOp::Upload { id: 6, .. }
                        | gsw_canvas_draw_list::TextureOp::Free { id: 99 })
                })
                .count()
        };
        assert_eq!((compressed_uploads(&a), unrelated(&a)), (2, 2));

        a.stop_astc(&s, &store, &[]);
        assert_eq!((compressed_uploads(&a), unrelated(&a)), (0, 2), "{format}");
        store.insert(decoded, pixels());
        assert!(a.revisit(&s, &store));
        assert_eq!((compressed_uploads(&a), a.resident[&5].hash), (0, Some(decoded)));
    }
}

#[test]
fn an_idle_restore_rebuilds_a_flipbook_whose_page_awaits_astc() {
    let (mut s, mut store, decoded) = tex_scene();
    let page = Hash([47; 32]);
    let mut t = s.textures[&5].clone();
    (t.id, t.hash) = (6, Some(page));
    s.textures.insert(6, t);
    let px = store.textures[&decoded].clone();
    store.insert(
        page,
        payloads::Decoded::Texture(payloads::TexturePixels { refetchable: true, ..px }),
    );
    let frame = |texture| crate::flipbooks::Frame {
        texture,
        source: [0.0, 0.0, 8.0, 8.0],
        destination: [0.0, 0.0, 30.0, 20.0],
    };
    let begin = std::sync::Arc::new(crate::flipbooks::Begin {
        id: 1,
        item: C1,
        command: 0,
        begin_us: 1000,
        fps: 10.0,
        looping: true,
        frames: vec![frame(5), frame(6)],
    });
    let mut a = prefs(true);
    let d = full_delta_tex(&s);
    a.prepare(&s, &d);
    a.prepare_flipbooks(&s, std::iter::once(&begin));
    a.apply(&s, &d, &store);
    assert!(a.flipbook_picture(&s, 101_000, 500.0, std::iter::once(&begin)));
    assert!(a.reapply(&s, &store));
    let drawn = |a: &Applier| a.items[&C1].lowered.draws[0].tex;
    assert_eq!(drawn(&a), lower::TexRef::Wire(6));
    a.list.consumed();

    s.textures.get_mut(&6).unwrap().pending = PendingVariants::ASTC;
    assert!(store.release_pixels(&page));
    assert_eq!(a.restore_awaited(&s, &store), 1);
    assert!(a.restore_missing(&store).is_empty(), "no decoded GET");
    assert!(a.revisit(&s, &store), "the restore's revisit has work without a notification");
    assert_eq!(drawn(&a), lower::TexRef::Wire(5));
}

#[test]
fn block_bodies_are_checked_only_in_an_astc_session() {
    // Outside mode `astc` the wire does not promise that a block body has its entry's mip flag.
    let (hash, bytes) = wire_body("DXT5", 8, true);
    for astc_session in [false, true] {
        let (mut s, _, decoded) = tex_scene();
        select_body(&mut s, hash, bytes.len(), None);
        let v = &mut s.textures.get_mut(&5).unwrap().variants[0];
        (v.encoding, v.format, v.params) =
            (VariantEncoding::Block, Some("DXT5".into()), None);
        let mut store = PayloadStore::default();
        store.provide(&bytes, &hash, crate::wire::LATEST, true).unwrap();
        let mut a = applier();
        a.delivery = crate::delivery::DeliveryPrefs::parse("block,decoded", "s3tc").unwrap();
        a.delivery.astc_session = astc_session;
        a.apply(&s, &full_delta_tex(&s), &store);
        let refused = astc_session.then(|| (vec![hash], vec![decoded]));
        assert_eq!(a.take_refused_bodies(), refused);
        assert_eq!(compressed_uploads(&a), usize::from(!astc_session));
    }
}

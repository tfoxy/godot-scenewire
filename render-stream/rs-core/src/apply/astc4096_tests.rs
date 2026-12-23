//! An image over the receiver's texture limit drawn from its reduced `astc4096` body: the body is
//! uploaded at its own size, and every draw keeps the full image's texels.

use super::override_tests::{applier, full_delta_tex, tex_scene, C1};
use super::*;
use crate::state::*;

const SIZE: (i64, i64) = (5380, 16);
const REDUCED: (i64, i64) = (4096, 12);

fn wire_body((w, h): (i64, i64)) -> (Hash, Vec<u8>) {
    let len = 16 * (w as usize).div_ceil(4) * (h as usize).div_ceil(4);
    let meta = format!(
        r#"{{"type":"texture-2d","format":"ASTC_4x4","width":{w},"height":{h},"mipmaps":false,"data_bytes":{len}}}"#
    );
    let mut out = crate::payload::GRT1_MAGIC.to_vec();
    out.extend((meta.len() as u32).to_le_bytes());
    out.extend(meta.as_bytes());
    out.extend((len as u32).to_le_bytes());
    out.resize(out.len() + len, 0);
    (crate::wire::sha256(&out), out)
}

fn variant(encoding: VariantEncoding, (hash, body): &(Hash, Vec<u8>)) -> TextureVariant {
    let limit = if encoding == VariantEncoding::Astc4096 { "/max4096" } else { "" };
    TextureVariant {
        encoding,
        opacity: None,
        hash: *hash,
        payload_bytes: body.len() as i64,
        format: Some("ASTC_4x4".into()),
        params: Some(format!("astcenc-5.3.0/4x4/ldr-linear/fastest{limit}").into()),
    }
}

/// Texture 5 as a `SIZE` image listing both variants, C1 drawing `src` of it, and a store holding
/// every body. Returns the decoded, full and reduced hashes.
fn scene(src: [f32; 4]) -> (ResolvedState, PayloadStore, [Hash; 3]) {
    let (mut s, _, decoded) = tex_scene();
    let (full, reduced) = (wire_body(SIZE), wire_body(REDUCED));
    let t = s.textures.get_mut(&5).unwrap();
    (t.width, t.height) = SIZE;
    t.variants =
        vec![variant(VariantEncoding::Astc, &full), variant(VariantEncoding::Astc4096, &reduced)];
    let Command::TextureRectRegion { src: at, .. } =
        &mut s.items.get_mut(&C1).unwrap().commands.list[0]
    else {
        panic!("expected fixture to draw a texture region");
    };
    *at = src;
    let mut store = PayloadStore::default();
    let rgba = vec![255; (4 * SIZE.0 * SIZE.1) as usize];
    let px = payloads::texture_rgba8("RGBA8", SIZE.0 as u32, SIZE.1 as u32, &rgba).unwrap();
    store.insert(decoded, payloads::Decoded::Texture(px));
    for (hash, body) in [&full, &reduced] {
        store.provide(body, hash, crate::wire::LATEST, true).unwrap();
    }
    (s, store, [decoded, full.0, reduced.0])
}

fn limited(max: i64) -> Applier {
    let mut a = applier();
    a.delivery = crate::delivery::DeliveryPrefs::parse(
        &format!("block,astc,astcmax{max},decoded"),
        "etc2,astc",
    )
    .unwrap();
    a.delivery.upgrade = true;
    a.max_texture_side = max as u32;
    a
}

fn delta(seq: i64) -> TxDelta {
    TxDelta { seq, textures_upserted: vec![5], ..TxDelta::default() }
}

fn needed(a: &mut Applier, s: &ResolvedState, d: &TxDelta) -> Vec<Hash> {
    let mut out = Vec::new();
    a.prepare(s, d);
    a.needed(s, d, &PayloadStore::default(), &mut out);
    out
}

fn uvs(a: &Applier) -> Vec<[f32; 2]> {
    let draws = a.list.draws.iter().filter(|d| d.texture == 5);
    draws
        .flat_map(|d| {
            let at = d.first_index as usize..(d.first_index + d.index_count) as usize;
            a.list.indices[at].iter().map(|&i| a.list.vertices[i as usize].uv)
        })
        .collect()
}

#[test]
fn each_limit_uploads_its_body_and_samples_the_same_region() {
    let region = [1345.0, 4.0, 2690.0, 8.0];
    let mut expected: Option<Vec<[f32; 2]>> = None;
    for max in [2048, 4096, 8192, 16384] {
        let (s, store, [decoded, full, reduced]) = scene(region);
        let mut a = limited(max);
        let d = full_delta_tex(&s);
        let (hash, size) = match max {
            2048 => (decoded, SIZE),
            4096 => (reduced, REDUCED),
            _ => (full, SIZE),
        };
        assert_eq!(needed(&mut a, &s, &d), [hash], "limit {max}");
        a.apply(&s, &d, &store);
        let r = &a.resident[&5];
        assert_eq!((r.hash, r.width, r.height), (Some(hash), size.0 as u32, size.1 as u32));
        let uploads: Vec<_> = a
            .list
            .texture_ops
            .iter()
            .filter_map(|op| match *op {
                gsw_canvas_draw_list::TextureOp::UploadCompressed { width, height, len, .. } => {
                    Some((i64::from(width), i64::from(height), len))
                }
                _ => None,
            })
            .collect();
        let blocks = (size.0 as u32).div_ceil(4) * (size.1 as u32).div_ceil(4);
        let want = if max == 2048 { vec![] } else { vec![(size.0, size.1, 16 * blocks)] };
        assert_eq!(uploads, want, "limit {max}");
        let bytes = if max == 2048 { 4 * SIZE.0 * SIZE.1 } else { i64::from(16 * blocks) };
        assert_eq!(a.stats.texture_upload_bytes as i64, bytes, "limit {max}");
        assert_eq!(store.textures[&hash].held_bytes() as i64, bytes);

        // Draws and shader texel math keep the full image's size.
        let texel = [1.0 / SIZE.0 as f32, 1.0 / SIZE.1 as f32];
        assert_eq!(a.list.texture_pixel_size(5), texel, "limit {max}");
        let at = uvs(&a);
        assert_eq!(at.iter().map(|uv| uv[0]).fold(f32::MAX, f32::min), 0.25);
        assert_eq!(at.iter().map(|uv| uv[0]).fold(f32::MIN, f32::max), 0.75);
        assert_eq!(expected.get_or_insert_with(|| at.clone()), &at, "limit {max}");
        a.context_restored(&store);
        assert_eq!(a.list.texture_pixel_size(5), texel, "limit {max}, restored");
    }
}

#[test]
fn a_wrongly_sized_reduced_body_falls_back_to_decoded() {
    // The full size, the size a rounded-down short side would have, and the halved decoded size.
    for size in [SIZE, (4096, 11), (2690, 8)] {
        let (mut s, mut store, [decoded, full, _]) = scene([0.0, 0.0, 8.0, 8.0]);
        let wrong = wire_body(size);
        store.provide(&wrong.1, &wrong.0, crate::wire::LATEST, true).unwrap();
        s.textures.get_mut(&5).unwrap().variants[1] = variant(VariantEncoding::Astc4096, &wrong);
        if size == SIZE {
            // One hash cannot be both variants.
            s.textures.get_mut(&5).unwrap().variants.remove(0);
        }
        let mut a = limited(4096);
        a.apply(&s, &full_delta_tex(&s), &store);
        assert_eq!(a.take_refused_bodies(), Some((vec![wrong.0], vec![])), "{size:?}");
        assert_eq!(a.resident[&5].hash, Some(decoded), "{size:?}");
        assert_ne!(a.resident[&5].hash, Some(full));
    }
    // The reduced body under the full variant's name is refused as well.
    let (mut s, store, [decoded, _, reduced]) = scene([0.0, 0.0, 8.0, 8.0]);
    let t = s.textures.get_mut(&5).unwrap();
    t.variants = vec![variant(VariantEncoding::Astc, &wire_body(REDUCED))];
    let mut a = limited(8192);
    a.apply(&s, &full_delta_tex(&s), &store);
    assert_eq!(a.take_refused_bodies(), Some((vec![reduced], vec![])));
    assert_eq!(a.resident[&5].hash, Some(decoded));
}

#[test]
fn a_pending_reduced_variant_is_awaited_and_replaces_a_resident_payload() {
    for resident in [false, true] {
        let (mut s, store, [decoded, full, reduced]) = scene([0.0, 0.0, 8.0, 8.0]);
        let listed = std::mem::take(&mut s.textures.get_mut(&5).unwrap().variants);
        let mut a = limited(4096);
        if resident {
            a.apply(&s, &full_delta_tex(&s), &store);
            assert_eq!(a.resident[&5].hash, Some(decoded));
        }
        let t = s.textures.get_mut(&5).unwrap();
        t.pending = PendingVariants::BOTH;
        let d = if resident { delta(2) } else { full_delta_tex(&s) };
        assert!(needed(&mut a, &s, &d).is_empty(), "resident {resident}");
        a.apply(&s, &d, &store);
        assert_eq!(a.resident.contains_key(&5), resident);
        // The variant this receiver cannot use settles first and changes nothing.
        let t = s.textures.get_mut(&5).unwrap();
        (t.pending, t.variants) = (PendingVariants::ASTC4096, vec![listed[0].clone()]);
        assert!(needed(&mut a, &s, &delta(3)).is_empty(), "resident {resident}");
        a.apply(&s, &delta(3), &store);
        assert_ne!(a.resident.get(&5).and_then(|r| r.hash), Some(full));
        // What is resident keeps drawing until the reduced body arrives.
        let t = s.textures.get_mut(&5).unwrap();
        (t.pending, t.variants) = (PendingVariants::NONE, listed);
        assert_eq!(needed(&mut a, &s, &delta(4)), [reduced]);
        a.defer(reduced);
        a.apply(&s, &delta(4), &PayloadStore::default());
        assert_eq!(a.resident.get(&5).and_then(|r| r.hash), resident.then_some(decoded));
        assert!(a.revisit(&s, &store));
        assert_eq!(a.resident[&5].hash, Some(reduced));
    }
}

#[test]
fn a_dropped_or_refused_reduced_variant_falls_back_to_decoded() {
    let (mut s, store, [decoded, _, reduced]) = scene([0.0, 0.0, 8.0, 8.0]);
    let mut a = limited(4096);
    a.apply(&s, &full_delta_tex(&s), &store);
    assert_eq!(a.resident[&5].hash, Some(reduced));
    // The context rejected its ASTC uploads.
    let (refused, replacements) = a.stop_astc(&s, &store, &[]);
    assert!(refused.contains(&reduced));
    assert_eq!(replacements, [decoded]);
    assert!(a.revisit(&s, &store));
    assert_eq!(a.resident[&5].hash, Some(decoded));

    let t = s.textures.get_mut(&5).unwrap();
    t.variants.pop();
    t.pending = PendingVariants::ASTC4096;
    let mut a = limited(4096);
    assert!(needed(&mut a, &s, &full_delta_tex(&s)).is_empty());
    s.textures.get_mut(&5).unwrap().pending = PendingVariants::NONE;
    assert_eq!(needed(&mut a, &s, &delta(2)), [decoded], "the full variant is over the limit");
}

#[test]
fn a_limit_learned_from_an_upload_selects_the_reduced_variant() {
    let (s, store, [_, full, reduced]) = scene([0.0, 0.0, 8.0, 8.0]);
    let mut a = applier();
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,astc,decoded", "astc").unwrap();
    a.apply(&s, &full_delta_tex(&s), &store);
    assert_eq!(a.resident[&5].hash, Some(full));
    assert_eq!(a.refuse_oversized_uploads(&s, 4096), (vec![full], vec![reduced]));
    assert!(a.revisit(&s, &store));
    assert_eq!(a.resident[&5].hash, Some(reduced));
    assert_eq!(a.refuse_oversized_uploads(&s, 4096).1, []);
    assert_eq!(a.resident[&5].hash, Some(reduced));
}

#[test]
fn a_flipbook_page_takes_the_reduced_variant() {
    let (s, store, [_, _, reduced]) = scene([0.0, 0.0, 8.0, 8.0]);
    let begin = std::sync::Arc::new(crate::flipbooks::Begin {
        id: 1,
        item: C1,
        command: 0,
        begin_us: 0,
        fps: 10.0,
        looping: true,
        frames: vec![crate::flipbooks::Frame {
            texture: 5,
            source: [2690.0, 0.0, 8.0, 8.0],
            destination: [0.0, 0.0, 30.0, 20.0],
        }],
    });
    let mut a = limited(4096);
    a.prepare_flipbooks(&s, std::iter::once(&begin));
    let mut out = Vec::new();
    a.append_flipbook_payloads(&s, &PayloadStore::default(), &mut out);
    assert_eq!(out, [reduced]);
    a.apply(&s, &full_delta_tex(&s), &store);
    assert_eq!((a.resident[&5].hash, a.take_refused_bodies()), (Some(reduced), None));
}

/// A GOM1 body for a `w` x `h` image, uniformly opaque.
fn opaque_map((w, h): (i64, i64)) -> (Hash, Vec<u8>) {
    let size = [(w as u32).to_le_bytes(), (h as u32).to_le_bytes()].concat();
    let bytes = [&crate::payload::GOM1_MAGIC[..], &size, &[2, 1]].concat();
    (crate::wire::sha256(&bytes), bytes)
}

#[test]
fn the_proof_of_a_reduced_body_has_the_entry_size() {
    let mut covers = Vec::new();
    for (size, bound) in [(SIZE, true), (REDUCED, false)] {
        let (mut s, mut store, [_, _, reduced]) = scene([0.0, 0.0, 5380.0, 16.0]);
        let (map, bytes) = opaque_map(size);
        s.textures.get_mut(&5).unwrap().variants[1].opacity = Some((map, bytes.len() as u64));
        store.set_opacity_maps(true);
        store.provide(&bytes, &map, crate::wire::LATEST, true).unwrap();
        let mut a = limited(4096);
        let d = full_delta_tex(&s);
        assert_eq!(
            {
                let mut out = Vec::new();
                let mut empty = PayloadStore::default();
                empty.set_opacity_maps(true);
                a.prepare(&s, &d);
                a.needed(&s, &d, &empty, &mut out);
                out
            },
            [reduced, map]
        );
        store.prepare_opacity_maps(&s);
        a.set_cover_min_area(0);
        assert_eq!(store.textures[&reduced].opacity.is_some(), bound, "{size:?}");
        a.apply(&s, &d, &store);
        covers.push(a.stats.covers);
    }
    assert_eq!(covers[0], covers[1] + 1, "the whole-image draw covers only with its proof");
}

#[test]
fn cover_analysis_uses_the_bodys_own_size() {
    use gsw_canvas_draw_list::cover::{CoverFacts, Held};
    let (mut s, mut store, _) = scene([0.0, 0.0, 8.0, 8.0]);
    let (map, bytes) = opaque_map(SIZE);
    for v in &mut s.textures.get_mut(&5).unwrap().variants {
        v.opacity = Some((map, bytes.len() as u64));
    }
    store.set_opacity_maps(true);
    store.provide(&bytes, &map, crate::wire::LATEST, true).unwrap();
    store.prepare_opacity_maps(&s);
    // The reduced body keeps its own size, also where the walk does not know the context's limit.
    let reduced = Held::Resized(REDUCED.0 as u32, REDUCED.1 as u32);
    for (max, known, want) in [(4096, 4096, reduced), (4096, 0, reduced), (8192, 8192, Held::Blocks(1))] {
        let mut a = limited(max);
        a.max_texture_side = known;
        a.apply(&s, &full_delta_tex(&s), &store);
        let facts = cover::Facts { resident: &a.resident, applier: &a };
        let o = facts.opacity(5).unwrap();
        assert_eq!((o.width(), o.height()), (5380, 16));
        assert_eq!(facts.held(5, o), want, "limit {max}, known {known}");
    }
}

/// A flip-book page no item names.
fn page_only(s: &mut ResolvedState, a: &mut Applier) {
    s.items.get_mut(&C1).unwrap().commands.list.clear();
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
    a.prepare_flipbooks(s, std::iter::once(&begin));
}

#[test]
fn an_oversized_page_only_a_flipbook_names_takes_the_reduced_variant() {
    let (mut s, store, [_, full, reduced]) = scene([0.0, 0.0, 8.0, 8.0]);
    let mut a = applier();
    a.delivery = crate::delivery::DeliveryPrefs::parse("block,astc,decoded", "astc").unwrap();
    page_only(&mut s, &mut a);
    a.apply(&s, &full_delta_tex(&s), &store);
    assert!(!a.texture_named(5));
    assert_eq!(a.resident[&5].hash, Some(full));
    assert_eq!(a.refuse_oversized_uploads(&s, 4096), (vec![full], vec![reduced]));
    assert!(a.is_deferred(&reduced));
}

#[test]
fn a_lower_limit_replaces_what_was_already_uploaded_and_keeps_the_rest() {
    let (s, store, [decoded, full, reduced]) = scene([0.0, 0.0, 8.0, 8.0]);
    let mut a = limited(8192);
    a.apply(&s, &full_delta_tex(&s), &store);
    a.list.consumed();
    assert_eq!(a.refuse_oversized_uploads(&s, 8192).1, []);
    assert_eq!(a.resident[&5].hash, Some(full));
    assert_eq!(a.refuse_oversized_uploads(&s, 4096), (vec![full], vec![reduced]));
    assert!(!a.resident.contains_key(&5));
    assert!(a.revisit(&s, &store));
    assert_eq!(a.resident[&5].hash, Some(reduced));
    // A larger limit does not come back into a session that found a smaller one.
    a.refuse_oversized_uploads(&s, 16384);
    assert_eq!(a.delivery.select(&s.textures[&5]).unwrap().hash, reduced);
    // The limit is no judgement on the body: a session with a larger one can use it again.
    a.delivery.max_texture_side = Some(8192);
    a.delivery.astc_max = Some(8192);
    assert_eq!(a.delivery.select(&s.textures[&5]).unwrap().hash, full);
    a.delivery.max_texture_side = Some(2048);
    assert_eq!(a.delivery.select(&s.textures[&5]).unwrap().hash, decoded);
}

/// Texture 6: texture 5's decoded content without any variant, drawn by an item of its own.
fn share_decoded(s: &mut ResolvedState) {
    let mut other = s.textures[&5].clone();
    (other.id, other.variants, other.pending) = (6, vec![], PendingVariants::NONE);
    s.textures.insert(6, other);
    let mut item = s.items[&C1].clone();
    item.id = C1 + 1;
    let Command::TextureRectRegion { tex, .. } = &mut item.commands.list[0] else {
        panic!("expected fixture to draw a texture region");
    };
    *tex = Some(6);
    s.items.insert(item.id, item);
}

#[test]
fn a_lower_limit_cancels_a_decoded_body_only_when_nothing_else_needs_it() {
    for shared in [false, true] {
        let (mut s, store, [decoded, _, reduced]) = scene([0.0, 0.0, 8.0, 8.0]);
        s.textures.get_mut(&5).unwrap().variants.remove(0);
        if shared {
            share_decoded(&mut s);
        }
        let d = full_delta_tex(&s);
        let mut a = limited(8192);
        assert_eq!(needed(&mut a, &s, &d), [decoded]);
        let (refused, replacements) = a.refuse_oversized_uploads(&s, 4096);
        assert_eq!(refused.contains(&decoded), !shared, "shared {shared}");
        assert_eq!(replacements, [reduced]);
        a.apply(&s, &d, &store);
        assert_eq!(a.resident[&5].hash, Some(reduced));
        assert_eq!(a.resident.get(&6).and_then(|r| r.hash), shared.then_some(decoded));
    }
}

#[test]
fn a_lower_limit_that_makes_a_texture_wait_cancels_its_decoded_body() {
    for shared in [false, true] {
        let (mut s, _, [decoded, _, _]) = scene([0.0, 0.0, 8.0, 8.0]);
        let t = s.textures.get_mut(&5).unwrap();
        (t.variants, t.pending) = (vec![], PendingVariants::ASTC4096);
        if shared {
            share_decoded(&mut s);
        }
        let mut a = limited(8192);
        assert_eq!(needed(&mut a, &s, &full_delta_tex(&s)), [decoded]);
        let (refused, replacements) = a.refuse_oversized_uploads(&s, 4096);
        assert!(a.delivery.awaits(&s.textures[&5]));
        let cancelled = if shared { vec![] } else { vec![decoded] };
        assert_eq!((refused, replacements), (cancelled, vec![]), "shared {shared}");
    }
}

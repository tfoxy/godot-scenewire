//! `canvas2d`: lower levels are kept with a texture's level 0, queued when a draw wants them,
//! fetched again when the store released them, and absent without the grant.

use super::override_tests::{applier, full_delta_tex, tex_scene};
use super::*;
use crate::state::*;
use gsw_canvas_draw_list::{lower_levels, CompressedFormat, LevelFormat, TextureOp};

/// A GRT1 body and its name.
pub(super) fn body(format: &str, width: u32, height: u32, data: &[u8]) -> (Hash, Vec<u8>) {
    flagged_body(format, width, height, true, data)
}

pub(super) fn flagged_body(
    format: &str,
    width: u32,
    height: u32,
    mipmaps: bool,
    data: &[u8],
) -> (Hash, Vec<u8>) {
    let meta = format!(
        r#"{{"type":"texture-2d","format":"{format}","width":{width},"height":{height},"mipmaps":{mipmaps},"data_bytes":{}}}"#,
        data.len()
    );
    let mut out = crate::payload::GRT1_MAGIC.to_vec();
    out.extend((meta.len() as u32).to_le_bytes());
    out.extend(meta.as_bytes());
    out.extend((data.len() as u32).to_le_bytes());
    out.extend(data);
    (crate::wire::sha256(&out), out)
}

/// Bytes that differ along the whole chain, so that a wrong offset shows.
pub(super) fn pattern(len: usize, seed: u8) -> Vec<u8> {
    (0..len).map(|i| seed.wrapping_add((i * 7) as u8)).collect()
}

/// The chain length of an uncompressed `width × height` source of `texel` bytes per texel.
pub(super) fn chain_len(width: u32, height: u32, texel: usize) -> usize {
    std::iter::once((0, width, height))
        .chain(lower_levels(width, height))
        .map(|(_, w, h)| w as usize * h as usize * texel)
        .sum()
}

/// `tex_scene`'s state with texture 5 naming a mipmapped body of the given shape.
fn scene(format: &str, width: u32, height: u32, data: &[u8]) -> (ResolvedState, Hash, Vec<u8>) {
    let (mut s, _, _) = tex_scene();
    let (hash, bytes) = body(format, width, height, data);
    let t = s.textures.get_mut(&5).unwrap();
    t.hash = Some(hash);
    t.format = Some(format.into());
    (t.width, t.height, t.mipmaps) = (i64::from(width), i64::from(height), true);
    (s, hash, bytes)
}

fn store_with(hash: &Hash, bytes: &[u8], granted: bool) -> PayloadStore {
    let mut store = PayloadStore::default();
    store.set_lower_levels(granted);
    store
        .provide(bytes, hash, crate::wire::LATEST, true)
        .unwrap();
    store
}

/// An 8×8 RGBA8 texture, applied and consumed; `refetchable` as a body fetched by hash.
fn drawn(refetchable: bool) -> (ResolvedState, PayloadStore, Hash, Vec<u8>, Applier) {
    let (s, h, bytes) = scene("RGBA8", 8, 8, &pattern(chain_len(8, 8, 4), 1));
    let mut store = store_with(&h, &bytes, true);
    store.textures.get_mut(&h).unwrap().refetchable = refetchable;
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    a.list.consumed();
    a.uploaded_hashes.clear();
    (s, store, h, bytes, a)
}

/// The fetched body arrives again.
fn arrive(store: &mut PayloadStore, hash: &Hash, bytes: &[u8]) {
    store
        .provide(bytes, hash, crate::wire::LATEST, true)
        .unwrap();
    store.textures.get_mut(hash).unwrap().refetchable = true;
}

/// The `UploadLevels` operations queued, as `(id, format, bytes)`.
fn queued_levels(a: &Applier) -> Vec<(u32, LevelFormat, u32)> {
    a.list
        .texture_ops
        .iter()
        .filter_map(|op| match *op {
            TextureOp::UploadLevels {
                id, format, len, ..
            } => Some((id, format, len)),
            _ => None,
        })
        .collect()
}

fn level0_ops(a: &Applier) -> usize {
    a.list
        .texture_ops
        .iter()
        .filter(|op| {
            matches!(
                op,
                TextureOp::Upload { .. }
                    | TextureOp::UploadHalf { .. }
                    | TextureOp::UploadCompressed { .. }
            )
        })
        .count()
}

/// Apply `bytes`, check what the store holds, want the levels and check what is queued.
fn upload_case(
    format: &str,
    width: u32,
    height: u32,
    data: &[u8],
    level0: u64,
    lower: &[u8],
    level_format: LevelFormat,
) {
    let (s, h, bytes) = scene(format, width, height, data);
    let store = store_with(&h, &bytes, true);
    let px = &store.textures[&h];
    assert_eq!(
        px.lower.bytes.as_ref().map(|b| &b[..]),
        Some(lower),
        "{format}"
    );
    assert_eq!(px.lower.len, lower.len() as u64, "{format}");
    assert_eq!(store.total_bytes(), level0 + lower.len() as u64, "{format}");

    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    assert_eq!(
        a.stats.texture_upload_bytes, level0,
        "{format}: level 0 alone"
    );
    assert_eq!(queued_levels(&a), [], "{format}: nothing wants them yet");
    assert!(!a.needs_revisit(&s, &store), "{format}");
    a.want_levels(5);
    assert!(
        a.needs_revisit(&s, &store),
        "{format}: only a redraw queues them"
    );
    a.settle_levels(&store);
    let len = lower.len() as u32;
    assert_eq!(queued_levels(&a), [(5, level_format, len)], "{format}");
    assert_eq!(level0_ops(&a), 1, "{format}");
    assert_eq!(
        a.list.texture_levels.get(&5),
        Some(&u64::from(len)),
        "{format}"
    );
    assert_eq!(
        a.stats.texture_upload_bytes,
        level0 + u64::from(len),
        "{format}"
    );
    assert!(!a.needs_revisit(&s, &store), "{format}");
    a.list.consumed();
    a.settle_levels(&store);
    assert_eq!(queued_levels(&a), [], "{format}: queued once");
}

#[test]
fn decoded_levels_are_converted_like_level_0() {
    // 5×3, 2×1, 1×1.
    let data = pattern(chain_len(5, 3, 3), 3);
    let lower: Vec<u8> = data[5 * 3 * 3..]
        .chunks_exact(3)
        .flat_map(|p| [p[0], p[1], p[2], 255])
        .collect();
    assert_eq!(lower.len(), 12);
    upload_case("RGB8", 5, 3, &data, 60, &lower, LevelFormat::Rgba8);
}

#[test]
fn half_float_levels_are_widened_like_level_0() {
    let data = pattern(chain_len(5, 3, 6), 5);
    let lower: Vec<u8> = data[5 * 3 * 6..]
        .chunks_exact(6)
        .flat_map(|p| [p[0], p[1], p[2], p[3], p[4], p[5], 0x00, 0x3c])
        .collect();
    assert_eq!(lower.len(), 24);
    upload_case("RGBH", 5, 3, &data, 5 * 3 * 8, &lower, LevelFormat::Rgba16f);
}

#[test]
fn block_levels_are_kept_as_sent() {
    for (format, w, h) in [("DXT5", 20, 12), ("BPTC_RGBA", 8, 8), ("ASTC_4x4", 8, 8)] {
        let total = crate::payload::block_data_bytes(format, u64::from(w), u64::from(h), true)
            .unwrap() as usize;
        let data = pattern(total, 9);
        let compressed = CompressedFormat::from_godot(format).unwrap();
        let level0 = compressed.level_bytes(w, h);
        upload_case(
            format,
            w,
            h,
            &data,
            level0,
            &data[level0 as usize..],
            LevelFormat::Compressed(compressed),
        );
    }
}

#[test]
fn a_chain_that_ends_early_keeps_what_it_has() {
    let data = pattern(chain_len(8, 8, 4), 1);
    // Levels 0 and 1, and part of level 2.
    let mut px = payloads::texture_rgba8("RGBA8", 8, 8, &data[..256]).unwrap();
    px.mipmaps = true;
    let px = px.with_lower_levels(&data[..256 + 64 + 5]);
    assert_eq!(
        px.lower.bytes.as_ref().map(|b| &b[..]),
        Some(&data[256..320])
    );
}

#[test]
fn a_session_without_the_grant_holds_and_queues_level_0_alone() {
    let (s, h, bytes) = scene("RGBA8", 8, 8, &pattern(chain_len(8, 8, 4), 1));
    let mut store = store_with(&h, &bytes, false);
    assert!(store.textures[&h].lower.bytes.is_none());
    assert_eq!(store.textures[&h].lower.len, 0);
    assert_eq!(store.total_bytes(), 256);
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    a.want_levels(5);
    assert!(!a.needs_revisit(&s, &store));
    a.settle_levels(&store);
    assert_eq!(a.list.texture_ops.len(), 1);
    assert_eq!(level0_ops(&a), 1);
    assert!(a.list.texture_levels.is_empty());
    assert!(a.take_level_fetches().is_empty());
    // A released body asks for nothing either.
    store.textures.get_mut(&h).unwrap().refetchable = true;
    assert!(store.release_pixels(&h));
    a.settle_levels(&store);
    assert!(a.take_level_fetches().is_empty());
}

#[test]
fn withdrawing_the_grant_drops_the_levels_held() {
    let (_, h, bytes) = scene("RGBA8", 8, 8, &pattern(chain_len(8, 8, 4), 1));
    let mut store = store_with(&h, &bytes, true);
    assert_eq!(store.total_bytes(), chain_len(8, 8, 4) as u64);
    store.set_lower_levels(false);
    assert_eq!(store.total_bytes(), 256);
    assert_eq!(store.textures[&h].held_bytes(), 256);
}

#[test]
fn staged_bodies_keep_their_levels_when_the_stage_does() {
    let (_, h, bytes) = scene("RGBA8", 8, 8, &pattern(chain_len(8, 8, 4), 1));
    for lower in [false, true] {
        let mut stage = payloads::PayloadStage::default();
        stage.lower_levels = lower;
        stage.stage(&bytes, &h, crate::wire::LATEST, true).unwrap();
        let mut streamed = payloads::PayloadStage::default();
        streamed.lower_levels = lower;
        let mut stream = payloads::PayloadStream::new(h, crate::wire::LATEST, true, 0);
        stream.write(&bytes);
        streamed.stage_stream(stream).unwrap();
        for stage in [&mut stage, &mut streamed] {
            let mut store = PayloadStore::default();
            store.set_lower_levels(true);
            store.insert(h, stage.take(&h).unwrap().decoded);
            assert_eq!(store.textures[&h].lower.bytes.is_some(), lower);
        }
    }
}

#[test]
fn a_released_texture_draws_from_level_0_until_its_body_returns() {
    let (s, mut store, h, bytes, mut a) = drawn(true);
    assert!(store.release_pixels(&h));
    assert_eq!(
        store.total_bytes(),
        0,
        "lower levels are released with level 0"
    );
    a.want_levels(5);
    a.settle_levels(&store);
    assert_eq!(a.take_level_fetches(), [h]);
    assert!(a.list.texture_ops.is_empty() && a.list.texture_levels.is_empty());
    a.settle_levels(&store);
    assert!(a.take_level_fetches().is_empty(), "asked once");
    assert!(!a.needs_revisit(&s, &store));

    arrive(&mut store, &h, &bytes);
    assert!(a.needs_revisit(&s, &store));
    assert!(a.revisit(&s, &store));
    a.settle_levels(&store);
    assert_eq!(queued_levels(&a), [(5, LevelFormat::Rgba8, 84)]);
    assert_eq!(level0_ops(&a), 0, "level 0 is on the GPU already");
    assert!(
        a.uploaded_hashes.contains(&h),
        "released again after the draw"
    );
    assert!(store.release_pixels(&h));
}

#[test]
fn a_body_that_returns_with_no_chain_is_not_asked_for_again() {
    let (_, mut store, h, bytes, mut a) = drawn(true);
    assert!(store.release_pixels(&h));
    a.want_levels(5);
    a.settle_levels(&store);
    assert_eq!(a.take_level_fetches(), [h]);
    arrive(&mut store, &h, &bytes);
    store.textures.get_mut(&h).unwrap().lower = payloads::LowerLevels::default();
    a.settle_levels(&store);
    assert!(a.uploaded_hashes.contains(&h));
    assert!(store.release_pixels(&h));
    a.settle_levels(&store);
    assert!(a.take_level_fetches().is_empty() && queued_levels(&a).is_empty());
}

/// A transcoded body that says it has mipmaps and holds no level below 0 (a GRT1 body cannot:
/// its length must be the whole chain's), under the name `scene` gave; `looked` as decoded
/// under the grant.
fn put_chain_less(store: &mut PayloadStore, hash: Hash, looked: bool) {
    let data = pattern(8 * 8 * 4, 7);
    let mut px = payloads::texture_rgba8("RGBA8", 8, 8, &data).unwrap();
    (px.mipmaps, px.refetchable) = (true, true);
    if looked {
        px = px.with_lower_levels(&data);
    }
    store.insert(hash, payloads::Decoded::Texture(px));
}

/// `scene`'s 8×8 texture applied from such a body.
fn chain_less(granted: bool) -> (ResolvedState, PayloadStore, Hash, Applier) {
    let (s, h, _) = scene("RGBA8", 8, 8, &pattern(chain_len(8, 8, 4), 7));
    let mut store = PayloadStore::default();
    store.set_lower_levels(granted);
    put_chain_less(&mut store, h, granted);
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    a.list.consumed();
    a.uploaded_hashes.clear();
    (s, store, h, a)
}

#[test]
fn a_body_with_no_level_below_0_is_never_fetched_for_levels() {
    let (_, mut store, h, mut a) = chain_less(true);
    assert!(store.release_pixels(&h));
    a.want_levels(5);
    a.settle_levels(&store);
    a.context_restored(&store);
    a.settle_levels(&store);
    assert!(a.take_level_fetches().is_empty());
    assert!(queued_levels(&a).is_empty());
}

#[test]
fn a_chain_less_body_decoded_without_the_grant_is_fetched_once() {
    let (_, mut store, h, mut a) = chain_less(false);
    store.set_lower_levels(true);
    a.want_levels(5);
    a.settle_levels(&store);
    assert_eq!(a.take_level_fetches(), [h]);
    put_chain_less(&mut store, h, true);
    a.settle_levels(&store);
    // Nothing to queue: the fetched body is released as any other.
    assert!(a.uploaded_hashes.contains(&h));
    assert!(store.release_pixels(&h));
    a.context_restored(&store);
    a.settle_levels(&store);
    assert!(a.take_level_fetches().is_empty() && queued_levels(&a).is_empty());
}

#[test]
fn a_session_without_the_grant_drops_the_inherited_levels() {
    for released in [false, true] {
        let (s, mut store, h, _, mut a) = drawn(true);
        a.want_levels(5);
        a.settle_levels(&store);
        a.list.consumed();
        assert_eq!(a.gpu_level_bytes(), 84);
        if released {
            assert!(store.release_pixels(&h));
        }
        store.set_lower_levels(false);
        let mut fresh = applier();
        fresh.inherit_residency(a);
        fresh.drop_inherited_levels();
        assert_eq!(fresh.gpu_level_bytes(), 0);
        assert!(matches!(
            fresh.list.texture_ops[..],
            [TextureOp::Free { id: 5 }]
        ));
        assert_eq!(fresh.resident_texture_hashes().count(), 0);
        // The next apply uploads level 0 alone, or asks for a body the store released.
        fresh.prepare(&s, &full_delta_tex(&s));
        let mut needed = Vec::new();
        fresh.needed(&s, &full_delta_tex(&s), &store, &mut needed);
        assert_eq!(needed.contains(&h), released);
    }
}

#[test]
fn an_inline_body_keeps_its_levels_and_uploads_them_late() {
    let (_, mut store, h, _, mut a) = drawn(false);
    assert!(!store.release_pixels(&h));
    assert_eq!(store.total_bytes(), chain_len(8, 8, 4) as u64);
    a.want_levels(5);
    a.settle_levels(&store);
    assert_eq!(queued_levels(&a), [(5, LevelFormat::Rgba8, 84)]);
    assert!(a.take_level_fetches().is_empty());
}

#[test]
fn new_contents_under_an_id_get_their_levels_too() {
    let (mut s, mut store, _, _, mut a) = drawn(false);
    a.want_levels(5);
    a.settle_levels(&store);
    a.list.consumed();
    let (next, bytes) = body("RGBA8", 8, 8, &pattern(chain_len(8, 8, 4), 2));
    store
        .provide(&bytes, &next, crate::wire::LATEST, true)
        .unwrap();
    let t = s.textures.get_mut(&5).unwrap();
    (t.hash, t.version) = (Some(next), 2);
    let d = TxDelta {
        seq: 1,
        textures_upserted: vec![5],
        ..TxDelta::default()
    };
    a.apply(&s, &d, &store);
    assert!(a.list.texture_levels.is_empty(), "level 0 replaced them");
    a.settle_levels(&store);
    assert_eq!(queued_levels(&a), [(5, LevelFormat::Rgba8, 84)]);
}

#[test]
fn a_freed_or_evicted_texture_loses_its_want_and_its_fetch() {
    for evicted in [false, true] {
        let (mut s, mut store, h, bytes, mut a) = drawn(true);
        assert!(store.release_pixels(&h));
        a.want_levels(5);
        a.settle_levels(&store);
        let kept = s.textures[&5].clone();
        if evicted {
            assert_eq!(a.restore_unavailable(h), 1);
        } else {
            s.textures.remove(&5);
            let d = TxDelta {
                seq: 1,
                textures_removed: vec![5],
                ..TxDelta::default()
            };
            a.apply(&s, &d, &store);
        }
        a.settle_levels(&store);
        assert!(a.take_level_fetches().is_empty(), "evicted={evicted}");
        a.list.consumed();

        // The same texture again is not wanted until a draw samples it so.
        s.textures.insert(5, kept);
        arrive(&mut store, &h, &bytes);
        a.apply(&s, &full_delta_tex(&s), &store);
        a.settle_levels(&store);
        assert!(queued_levels(&a).is_empty(), "evicted={evicted}");
        a.want_levels(5);
        assert!(store.release_pixels(&h));
        a.settle_levels(&store);
        assert_eq!(a.take_level_fetches(), [h], "evicted={evicted}");
    }
}

#[test]
fn a_reduced_texture_gets_no_levels_and_is_counted_once() {
    let (_, mut store, h, _, mut a) = drawn(true);
    a.max_texture_side = 4;
    a.want_levels(5);
    a.settle_levels(&store);
    a.settle_levels(&store);
    assert!(queued_levels(&a).is_empty());
    assert_eq!(a.shortcut_totals["texture-levels-reduced"], 1);
    // Nor is its body fetched for them.
    assert!(store.release_pixels(&h));
    a.settle_levels(&store);
    assert!(a.take_level_fetches().is_empty());
}

#[test]
fn a_lost_context_queues_held_levels_again() {
    let (_, store, _, _, mut a) = drawn(false);
    a.want_levels(5);
    a.settle_levels(&store);
    a.list.consumed();
    a.context_restored(&store);
    assert!(a.list.texture_levels.is_empty());
    assert_eq!(level0_ops(&a), 1);
    a.settle_levels(&store);
    assert_eq!(queued_levels(&a), [(5, LevelFormat::Rgba8, 84)]);
}

#[test]
fn a_lost_context_asks_again_for_a_released_body() {
    let (_, mut store, h, _, mut a) = drawn(true);
    a.want_levels(5);
    a.settle_levels(&store);
    a.list.consumed();
    // Levels on the GPU, pixels released: the loss takes the levels, and only a fetch brings them.
    assert!(store.release_pixels(&h));
    a.context_restored(&store);
    assert!(a.list.texture_levels.is_empty());
    a.settle_levels(&store);
    assert_eq!(a.take_level_fetches(), [h]);
    // A fetch asked before a loss may never be answered: it is asked again.
    a.context_restored(&store);
    a.settle_levels(&store);
    assert_eq!(a.take_level_fetches(), [h]);
}

#[test]
fn inherited_residency_carries_the_levels_and_the_wants() {
    for uploaded in [false, true] {
        let (s, mut store, h, bytes, mut a) = drawn(true);
        if !uploaded {
            assert!(store.release_pixels(&h));
        }
        a.want_levels(5);
        a.settle_levels(&store);
        a.list.consumed();
        let mut fresh = applier();
        fresh.inherit_residency(a);
        fresh.apply(&s, &full_delta_tex(&s), &store);
        assert_eq!(fresh.list.texture_levels.get(&5), uploaded.then_some(&84));
        if !uploaded {
            arrive(&mut store, &h, &bytes);
        }
        fresh.settle_levels(&store);
        assert_eq!(queued_levels(&fresh).len(), usize::from(!uploaded));
    }
}

#[test]
fn an_oversized_refusal_drops_queued_levels() {
    for format in ["RGBA8", "DXT5"] {
        let total = crate::payload::block_data_bytes(format, 8, 8, true)
            .map_or_else(|| chain_len(8, 8, 4), |n| n as usize);
        let (s, h, bytes) = scene(format, 8, 8, &pattern(total, 4));
        let store = store_with(&h, &bytes, true);
        let mut a = applier();
        a.apply(&s, &full_delta_tex(&s), &store);
        a.want_levels(5);
        a.settle_levels(&store);
        assert_eq!(queued_levels(&a).len(), 1, "{format}");
        a.refuse_oversized_uploads(&s, 4);
        assert!(queued_levels(&a).is_empty(), "{format}");
        assert!(a.list.texture_levels.is_empty(), "{format}");
    }
}

#[test]
fn stopping_astc_drops_queued_levels() {
    let total = crate::payload::block_data_bytes("ASTC_4x4", 8, 8, true).unwrap() as usize;
    let (s, h, bytes) = scene("ASTC_4x4", 8, 8, &pattern(total, 4));
    let store = store_with(&h, &bytes, true);
    let mut a = applier();
    a.apply(&s, &full_delta_tex(&s), &store);
    a.want_levels(5);
    a.settle_levels(&store);
    assert_eq!(queued_levels(&a).len(), 1);
    a.stop_astc(&s, &store, &[]);
    assert!(queued_levels(&a).is_empty());
    assert!(a.list.texture_levels.is_empty());
}

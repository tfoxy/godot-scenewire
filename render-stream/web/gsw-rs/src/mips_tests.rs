//! `canvas2d`: the browser adapter's part in keeping a texture's lower levels: the grant of the
//! session, the Basis worker's chain, a body fetched again, and the memory it reports.

use super::*;
use gsw_canvas_draw_list::{CompressedFormat, Sampler};
use render_stream_core as fixture_core;
include!("../../../rs-core/src/apply/ablation_fixture.rs");
use fixture_core::apply::payloads::{texture_rgba8, Decoded};

const GRANTED: &[u8] = include_bytes!("../../../protocol/golden-24/canvas2d/canvas2d-small.rs24");
const UNGRANTED: &[u8] = include_bytes!("../../../protocol/golden-24/hints.rs24");
/// Carries its bodies and a draw list; texture 13 is an 8×8 mipmapped RGBA8 image.
const INLINE: &[u8] = include_bytes!("../../../protocol/golden-24/canvas2d/canvas2d-inline.rs24");

/// No `canvas2d`; carries its bodies, and texture 1 is mipmapped.
const UNGRANTED_INLINE: &[u8] = include_bytes!("../../../protocol/golden-24/astc-block.rs24");

/// An 8×8 RGBA8 chain's level 0 and the levels below it.
const LEVEL0: u64 = 256;
const LOWER: u64 = 64 + 16 + 4;

fn grt(format: &str, width: u32, height: u32, data: &[u8]) -> (Hash, Vec<u8>) {
    let meta = format!(
        r#"{{"type":"texture-2d","format":"{format}","width":{width},"height":{height},"mipmaps":true,"data_bytes":{}}}"#,
        data.len()
    );
    let mut out = fixture_core::payload::GRT1_MAGIC.to_vec();
    out.extend((meta.len() as u32).to_le_bytes());
    out.extend(meta.as_bytes());
    out.extend((data.len() as u32).to_le_bytes());
    out.extend(data);
    (wire::sha256(&out), out)
}

/// The fixture's texture 5 as an 8×8 mipmapped RGBA8 one named `hash`, applied from the
/// client's store, and its levels queued.
fn resident(g: &GswRs, hash: Hash) -> Applier {
    let (mut state, mut a, _) = synthetic();
    let tex = state.textures.get_mut(&5).unwrap();
    (tex.width, tex.height, tex.mipmaps, tex.hash) = (8, 8, true, Some(hash));
    a.apply(&state, &full_delta(&state), &g.payloads);
    a.want_levels(5);
    a.settle_levels(&g.payloads);
    a
}

fn live(data: &[u8], g: &mut GswRs) {
    let spans = wire::split_records(data, 24).unwrap();
    g.rx = data[..spans[1].offset].to_vec();
    assert_eq!(g.live_session(g.rx.len(), 24.0), 0, "{}", g.error());
}

/// A client with a renderer, on `test_item_respecification.cjs`'s fake canvas: opening a session
/// needs one.
fn session_client(canvas: JsValue) -> GswRs {
    std::panic::set_hook(Box::new(|info| {
        web_sys::console::error_1(&JsValue::from_str(&info.to_string()));
    }));
    GswRs::new(canvas, r#"{"live_protocol":24}"#).unwrap()
}

fn client() -> GswRs {
    GswRs::new_without_canvas(r#"{"live_protocol":24}"#).unwrap()
}

/// Stage `body` as a fetched one and take it into the store, as a refetch does.
fn refetch(g: &mut GswRs, hash: Hash, body: &[u8]) {
    g.payload_buf = body.to_vec();
    assert_eq!(
        g.stage_payload(body.len(), &hash.to_hex()),
        0,
        "{}",
        g.error()
    );
    assert_eq!(g.restore_take(&hash.to_hex()), 0, "{}", g.error());
}

fn number(json: &str, key: &str) -> u64 {
    let at = json.find(&format!("\"{key}\":")).unwrap() + key.len() + 3;
    let digits: String = json[at..]
        .chars()
        .take_while(char::is_ascii_digit)
        .collect();
    digits.parse().unwrap()
}

#[wasm_bindgen]
pub fn canvas2d_the_session_grant_sets_the_store_and_a_later_session_without_it_drops_the_levels(
    canvas: JsValue,
) {
    let mut g = session_client(canvas.clone());
    g.set_canvas2d_offer(true);
    live(GRANTED, &mut g);
    assert!(g.payloads.lower_levels() && g.stage.lower_levels);
    // The applier has the grant too: it counts the fixture's mipmap bias of -0.5.
    let totals = &g.applier.as_ref().unwrap().shortcut_totals;
    assert_eq!(totals["mipmap-bias-ignored"], 1);
    let (hash, body) = grt("RGBA8", 8, 8, &vec![9; (LEVEL0 + LOWER) as usize]);
    refetch(&mut g, hash, &body);
    let a = resident(&g, hash);
    assert_eq!(a.gpu_level_bytes(), LOWER);
    g.applier = Some(a);

    assert_eq!(g.live_reset(true), 0, "{}", g.error());
    g.set_canvas2d_offer(false);
    live(UNGRANTED, &mut g);
    assert!(!g.payloads.lower_levels() && !g.stage.lower_levels);
    let a = g.applier.as_ref().unwrap();
    assert_eq!(a.gpu_level_bytes(), 0);
    assert_eq!(
        a.resident_texture_hashes().count(),
        0,
        "it uploads again without levels"
    );
    let px = &g.payloads.textures[&hash];
    assert!(px.lower.bytes.is_none());
    assert_eq!(g.payloads.total_bytes(), LEVEL0);
}

#[test]
#[wasm_bindgen]
pub fn regression_canvas2d_a_refetched_body_is_released_after_its_levels_upload() {
    let mut g = client();
    g.payloads.set_lower_levels(true);
    g.stage.lower_levels = true;
    let (hash, body) = grt("RGBA8", 8, 8, &vec![3; (LEVEL0 + LOWER) as usize]);
    refetch(&mut g, hash, &body);
    let mut a = resident(&g, hash);
    assert!(g.payloads.release_pixels(&hash));
    a.context_restored(&g.payloads);
    a.list.consumed();
    let mut fallback = String::new();
    settle_levels(&mut a, &g.payloads, None, &mut fallback);
    assert_eq!(fallback, format!("\n{}", hash.to_hex()));
    // Asked once.
    settle_levels(&mut a, &g.payloads, None, &mut fallback);
    assert_eq!(fallback, format!("\n{}", hash.to_hex()));

    refetch(&mut g, hash, &body);
    let px = &g.payloads.textures[&hash];
    assert!(px.refetchable);
    assert_eq!(px.lower.bytes.as_ref().map(|b| b.len() as u64), Some(LOWER));
    settle_levels(&mut a, &g.payloads, None, &mut fallback);
    assert_eq!(a.gpu_level_bytes(), LOWER);
    a.list.consumed();
    let mut queue = ReleaseQueue::new();
    queue_uploaded(&mut queue, &mut g.payloads, &mut a, None, true);
    let mut slices = 0;
    while drain_releases(&mut queue, &mut g.payloads, &a, None, true, u64::MAX) > 0 {
        slices += 1;
        assert!(slices < 8);
    }
    assert!(g.payloads.textures[&hash].released);
    assert_eq!(g.payloads.total_bytes(), 0);
}

/// A body the newest accepted state no longer names leaves with its texture at the next apply,
/// so it is not fetched: its kind could no longer be told.
#[wasm_bindgen]
pub fn canvas2d_a_body_the_newest_state_no_longer_names_is_not_fetched(canvas: JsValue) {
    let mut g = session_client(canvas.clone());
    g.set_canvas2d_offer(true);
    live(GRANTED, &mut g);
    let (hash, body) = grt("RGBA8", 8, 8, &vec![3; (LEVEL0 + LOWER) as usize]);
    for named in [false, true] {
        refetch(&mut g, hash, &body);
        let mut a = resident(&g, hash);
        assert!(g.payloads.release_pixels(&hash));
        a.context_restored(&g.payloads);
        let mut fallback = String::new();
        let accepted = g.validator.as_ref().filter(|_| !named);
        settle_levels(&mut a, &g.payloads, accepted, &mut fallback);
        assert_eq!(!fallback.is_empty(), named, "{fallback:?}");
    }
}

#[test]
#[wasm_bindgen]
pub fn regression_canvas2d_an_inline_body_keeps_its_levels_in_memory() {
    let mut g = client();
    g.payloads.set_lower_levels(true);
    let (hash, body) = grt("RGBA8", 8, 8, &vec![3; (LEVEL0 + LOWER) as usize]);
    g.payloads
        .provide(&body, &hash, wire::LATEST, true)
        .unwrap();
    let mut a = resident(&g, hash);
    a.list.consumed();
    let mut queue = ReleaseQueue::new();
    queue_uploaded(&mut queue, &mut g.payloads, &mut a, None, true);
    assert_eq!(g.payloads.total_bytes(), LEVEL0 + LOWER);
}

/// The Basis worker sends every level; the store keeps them under the grant.
#[test]
#[wasm_bindgen]
pub fn regression_canvas2d_a_transcoded_texture_keeps_the_levels_the_worker_sent() {
    // RGBA8 of odd size 5×3: 2×1 and 1×1 below it. ETC2 16×16: 8×8, 4×4, 2×2 and 1×1.
    for (format, width, height, level0, lower) in
        [("RGBA8", 5, 3, 60, 12), ("ETC2_RGBA8", 16, 16, 256, 112)]
    {
        for granted in [false, true] {
            let mut g = client();
            g.payloads.set_lower_levels(granted);
            let hash = Hash([42; 32]);
            let len = level0 + lower;
            g.ktx2_verified
                .insert((hash, false), (width, height, true, len, true));
            g.payload_buf = vec![5; len];
            assert_eq!(
                g.stage_http_transcoded(len, &hash.to_hex(), format),
                0,
                "{}",
                g.error()
            );
            let Decoded::Texture(px) = g.stage.take(&hash).unwrap().decoded else {
                panic!("{format}: not a texture");
            };
            assert_eq!(
                px.held_bytes(),
                (level0 + if granted { lower } else { 0 }) as u64
            );
            assert!(px.refetchable);
        }
    }
}

#[test]
#[wasm_bindgen]
pub fn regression_canvas2d_the_reported_memory_counts_the_levels_in_memory_and_on_the_gpu() {
    for (granted, held, gl) in [
        (false, LEVEL0, LEVEL0),
        (true, LEVEL0 + LOWER, LEVEL0 + LOWER),
    ] {
        let mut g = client();
        g.payloads.set_lower_levels(granted);
        let mut px = texture_rgba8("RGBA8", 8, 8, &[7; LEVEL0 as usize]).unwrap();
        px.mipmaps = true;
        let px = px.with_lower_levels(&vec![7; (LEVEL0 + LOWER) as usize]);
        let hash = Hash([7; 32]);
        g.payloads.insert(hash, Decoded::Texture(px));
        let a = resident(&g, hash);
        g.applier = Some(a);
        let json = g.residency_json();
        assert_eq!(number(&json, "bytes"), held, "{json}");
        assert_eq!(number(&json, "pinned_bytes"), held, "{json}");
        assert_eq!(number(&json, "decoded_texture_bytes"), held, "{json}");
        assert_eq!(number(&json, "gl_texture_bytes"), gl, "{json}");
    }
}

/// G7k's budget covers the store and the GL textures: the levels on the GPU are part of it.
#[wasm_bindgen]
pub fn canvas2d_the_memory_budget_counts_the_levels_on_the_gpu(canvas: JsValue) {
    for levels in [0, 100_000] {
        let mut g = session_client(canvas.clone());
        g.set_canvas2d_offer(true);
        live(GRANTED, &mut g);
        g.opts.memory_budget_bytes = Some(20_000);
        let unused = Hash([1; 32]);
        let px = texture_rgba8("RGBA8", 64, 64, &vec![1; 64 * 64 * 4]).unwrap();
        g.payloads.insert(unused, Decoded::Texture(px));
        g.applier
            .as_mut()
            .unwrap()
            .list
            .texture_levels
            .insert(9, levels);
        g.apply();
        assert_eq!(
            g.payloads.textures.contains_key(&unused),
            levels == 0,
            "{levels}"
        );
    }
}

/// `record`, a transaction, with its items under a mipmap filter and `meta` rewritten by `edit`.
fn mipmap_filtered(record: &[u8], edit: impl Fn(String) -> String) -> Vec<u8> {
    let end = 8 + wire::le_u32(record, 4) as usize;
    let meta = std::str::from_utf8(&record[8..end]).unwrap();
    let meta = edit(meta.replace(
        r#""texture_filter":"default""#,
        r#""texture_filter":"linear_mipmaps""#,
    ));
    let mut out = ((4 + meta.len() + record.len() - end) as u32)
        .to_le_bytes()
        .to_vec();
    out.extend((meta.len() as u32).to_le_bytes());
    out.extend(meta.as_bytes());
    out.extend(&record[end..]);
    out
}

/// `record`, a transaction, with its command of texture 8 drawing texture 13 instead, under a
/// mipmap filter.
fn drawing_the_chain(record: &[u8]) -> Vec<u8> {
    mipmap_filtered(record, |meta| {
        let drawn = meta.replace(
            r#""add_texture_rect","tex":8,"#,
            r#""add_texture_rect","tex":13,"#,
        );
        assert!(drawn.contains(r#""tex":13,"#));
        drawn
    })
}

/// The retry after an oversized upload draws what its revisit lowers, lower levels included. The
/// context takes textures up to 4096, and the client was not told: the upload is refused while it
/// draws.
#[wasm_bindgen]
pub fn canvas2d_the_retry_after_an_oversized_upload_takes_the_levels_its_revisit_wants(
    canvas: JsValue,
) {
    let mut g = session_client(canvas);
    g.set_canvas2d_offer(true);
    live(INLINE, &mut g);
    for span in &wire::split_records(INLINE, 24).unwrap()[1..] {
        let mut record = INLINE[span.offset..span.offset + span.byte_length].to_vec();
        let transaction = record[8..].starts_with(br#"{"type":"transaction""#);
        if transaction {
            record = drawing_the_chain(&record);
        }
        g.rx = record;
        assert!(g.live_accept(g.rx.len()) >= 0, "{}", g.error());
        if transaction {
            assert!(g.apply() >= 0, "{}", g.error());
            break;
        }
    }
    let hash = g.validator.as_ref().unwrap().state().textures[&13]
        .hash
        .unwrap();
    let a = g.applier.as_mut().unwrap();
    // The texture is not resident until a revisit applies it from the store again.
    assert!(a.restore_unavailable(hash) > 0);
    let side = 8192;
    a.list.upload_compressed_texture(
        999,
        side,
        4,
        CompressedFormat::Dxt1,
        &vec![0; side as usize * 4 / 2],
    );
    assert!(g.draw() >= 0, "{}", g.error());
    let a = g.applier.as_ref().unwrap();
    assert!(
        a.list.texture_levels.contains_key(&13),
        "{:?}",
        a.list.texture_levels
    );
}

/// Texture 13 sampled as the grant states for `linear_mipmaps`: linear, mipmap and level blend.
const MIPPED: u32 = Sampler::LINEAR | Sampler::MIPMAP | Sampler::MIPMAP_LINEAR;

/// Open a session on `data` and accept its records up to the first transaction, which `edit`
/// rewrites and which is left to apply. Returns that transaction as the stream holds it.
fn accept_first_transaction(
    g: &mut GswRs,
    data: &[u8],
    edit: impl Fn(&[u8]) -> Vec<u8>,
) -> Vec<u8> {
    live(data, g);
    for span in &wire::split_records(data, 24).unwrap()[1..] {
        let record = data[span.offset..span.offset + span.byte_length].to_vec();
        let transaction = record[8..].starts_with(br#"{"type":"transaction""#);
        g.rx = if transaction {
            edit(&record)
        } else {
            record.clone()
        };
        assert!(g.live_accept(g.rx.len()) >= 0, "{}", g.error());
        if transaction {
            return record;
        }
    }
    panic!("no transaction");
}

/// How `texture` is sampled by the draws of the last apply.
fn samplers_of(g: &GswRs, texture: u32) -> Vec<u32> {
    let draws = &g.applier.as_ref().unwrap().list.draws;
    let of = draws.iter().filter(|d| d.texture == texture);
    of.map(|d| d.sampler).collect()
}

/// What the next draw does to the applier's lists: queue the wanted levels, then take all.
fn execute(g: &mut GswRs) {
    let a = g.applier.as_mut().unwrap();
    settle_levels(a, &g.payloads, g.validator.as_ref(), &mut g.upload_fallback);
    a.list.consumed();
}

fn levels_on_the_gpu(g: &GswRs) -> u64 {
    g.applier.as_ref().unwrap().gpu_level_bytes()
}

/// A resync or a superseded transaction: a fresh applier takes over, under the session's grant.
#[wasm_bindgen]
pub fn canvas2d_a_rebuild_keeps_the_mipmap_sampling_of_the_session(canvas: JsValue) {
    for reupload in [false, true] {
        // Levels already up when the applier is replaced.
        let mut g = session_client(canvas.clone());
        g.set_canvas2d_offer(true);
        g.opts.rebuild_reupload = reupload;
        accept_first_transaction(&mut g, INLINE, drawing_the_chain);
        assert!(g.apply() >= 0, "{}", g.error());
        execute(&mut g);
        assert_eq!(samplers_of(&g, 13), [MIPPED]);
        assert_eq!(levels_on_the_gpu(&g), LOWER);
        assert!(g.live_rebuild() >= 0, "{}", g.error());
        assert!(g.apply() >= 0, "{}", g.error());
        assert_eq!(samplers_of(&g, 13), [MIPPED], "reupload {reupload}");
        execute(&mut g);
        assert_eq!(levels_on_the_gpu(&g), LOWER, "reupload {reupload}");

        // Level 0 alone when the applier is replaced: a resync whose full transaction is the
        // first to draw the texture with a mipmap filter.
        let mut g = session_client(canvas.clone());
        g.set_canvas2d_offer(true);
        g.opts.rebuild_reupload = reupload;
        let full = accept_first_transaction(&mut g, INLINE, <[u8]>::to_vec);
        assert!(g.apply() >= 0, "{}", g.error());
        execute(&mut g);
        assert_eq!(levels_on_the_gpu(&g), 0);
        g.transport_skip();
        g.rx = drawing_the_chain(&full);
        let was = br#""seq":1,"frame":1,"#;
        let at = g.rx.windows(was.len()).position(|w| w == was).unwrap();
        g.rx[at..at + was.len()].copy_from_slice(br#""seq":3,"frame":3,"#);
        assert!(g.live_accept(g.rx.len()) >= 0, "{}", g.error());
        assert!(g.live_rebuild() >= 0, "{}", g.error());
        assert!(g.apply() >= 0, "{}", g.error());
        assert_eq!(samplers_of(&g, 13), [MIPPED], "reupload {reupload}");
        execute(&mut g);
        assert_eq!(levels_on_the_gpu(&g), LOWER, "reupload {reupload}");

        // Without the grant a rebuild samples level 0 as before. `UNGRANTED_INLINE` draws its
        // mipmapped texture 1.
        let mut g = session_client(canvas.clone());
        g.opts.rebuild_reupload = reupload;
        accept_first_transaction(&mut g, UNGRANTED_INLINE, |record| {
            mipmap_filtered(record, |meta| meta)
        });
        assert!(g.live_rebuild() >= 0, "{}", g.error());
        assert!(g.apply() >= 0, "{}", g.error());
        assert_eq!(samplers_of(&g, 1), [Sampler::LINEAR], "reupload {reupload}");
        execute(&mut g);
        assert_eq!(levels_on_the_gpu(&g), 0);
    }
}

/// A restored context takes every texture again, lower levels included, and the draw says so.
#[wasm_bindgen]
pub fn canvas2d_a_restored_draw_reports_the_levels_it_uploads(
    canvas: JsValue,
    lose_and_restore: &js_sys::Function,
) {
    let mut g = session_client(canvas);
    g.set_canvas2d_offer(true);
    accept_first_transaction(&mut g, INLINE, drawing_the_chain);
    assert!(g.apply() >= 0, "{}", g.error());
    assert!(g.draw() >= 0, "{}", g.error());
    assert_eq!(levels_on_the_gpu(&g), LOWER);
    // The bodies are inline, so the store still holds all that the first draw uploaded.
    let first = g.last_upload_bytes_json();
    lose_and_restore.call0(&JsValue::NULL).unwrap();
    assert!(g.draw() >= 0, "{}", g.error());
    assert!(g.last_restore_draw);
    assert_eq!(levels_on_the_gpu(&g), LOWER);
    assert_eq!(g.last_upload_bytes_json(), first);
}

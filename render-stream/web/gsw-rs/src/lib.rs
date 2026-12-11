//! `rs-gsw-wasm`: the GSW browser receiver's one wasm module:
//! `render-stream-core` (decode, validation, resolve, D7's applier) and the renderer's
//! `canvas-items` executor, behind the per-transaction boundary of Q14c.
//!
//! 1. **Bytes in.** File mode: the whole recording enters wasm memory once (`alloc_recording`, a
//!    view write by the caller, `load`), outside every timer.
//! 2. **`accept(i)`** decodes, validates and resolves record `i` and computes the payloads its
//!    transaction needs (`needed_count`/`needed_ptr`, 32 bytes each). The caller copies each payload
//!    once into wasm (`alloc_payload`) and `provide` verifies its SHA-256 before use.
//! 3. **`apply()`** takes the accepted transaction to the retained state and the packed list's dirty
//!    ranges.
//! 4. **`draw()`** runs the texture ops, the dirty uploads, the GL draws and the blit.
//! 5. **Out**: a fixed `#[repr(C)]` block of u32 ([`Stats`]) the caller reads through a
//!    `Uint32Array` view of `stats_ptr()`, re-derived whenever memory grew.
//!
//! Off the frame path: `digest()` (the deferred record digest, D31), `evidence_json()` and `shot()`.
//! Nothing decoded crosses the boundary: no meta, no command objects, no draw list, no JSON per
//! frame.

mod damage_oracle;
mod program_hold;
mod prefix_memo;
mod static_stats;
#[cfg(test)]
mod static_tests;
use gsw_canvas_draw_list::policy::{DamagePreset, RenderPolicy, ShaderTime};
use gsw_canvas_draw_list::damage::PlanLimits;
#[cfg(test)]
use gsw_canvas_draw_list::policy::ExecCaps;
use program_hold::HeldPrograms;

use scenewire_canvas::canvas_items::{
    CanvasItemsExecutor, ContextState, ExecError, ExecOptions, ExecStats, FenceState, Sabotage,
    SurfacePass,
};
use scenewire_canvas::present::canvas::{GlCanvas, LossWatch};
use gsw_canvas_draw_list::{Binding, TextureOp, UniformValue};
use gsw_canvas_draw_list::{Format, Target};
use render_stream_core::apply::geom::{self, Xform};
use render_stream_core::apply::material_residency::MaterialCounts;
use render_stream_core::apply::overrides::{
    check_hit_filters, OverrideSabotage, PickOrder, Refresh,
};
use render_stream_core::apply::payloads::{Decoded, PayloadStage, PayloadStore, PayloadStream};
use render_stream_core::apply::pick_snapshot::{PickSnapshot, PickSnapshotCache};
use render_stream_core::apply::programs::{ProgramEntry, ProgramInfo};
use render_stream_core::apply::residency::TextureAccount;
use render_stream_core::apply::retention::Retention;
use render_stream_core::apply::{Applier, ApplySabotage, BindingKey, Viewport};
use render_stream_core::canon;
use render_stream_core::meta::Stretch;
use render_stream_core::prof;
use render_stream_core::state::VariantEncoding;
use render_stream_core::state::{Hash, Id, ResolvedState, ShaderSource};
use render_stream_core::validate::{Accepted, DigestPolicy, Options, Validator};
use render_stream_core::wire::{self, RecordSpan};
use std::collections::{BTreeSet, HashMap, HashSet, VecDeque};
use gsw_canvas_draw_list::opacity::OPACITY_RESOLVE_SLICE_PX;
use wasm_bindgen::{JsCast, prelude::*};

/// Resolve cursors refer to revisions in the store; the queue owns no pixel allocation.
type ReleaseQueue = VecDeque<(Hash, u64, usize)>;

#[derive(Clone, Copy, PartialEq, Eq)]
enum TranscodeArrival {
    Replay,
    Http,
    Restore,
}

fn surface_resident(a: &Applier, hash: &Hash) -> bool {
    a.surfaces
        .as_ref()
        .is_some_and(|set| set.resident_texture_hashes().any(|h| h == *hash))
}

fn prepared_uploads(a: &Applier, accepted: Option<&ResolvedState>) -> HashSet<Hash> {
    accepted
        .into_iter()
        .flat_map(|state| a.prepared_texture_uploads(state))
        .collect()
}

fn queue_uploaded(
    queue: &mut ReleaseQueue,
    store: &mut PayloadStore,
    a: &mut Applier,
    accepted: Option<&ResolvedState>,
    on: bool,
) {
    let uploaded = std::mem::take(&mut a.uploaded_hashes);
    if !on || a.sabotage.reupload || uploaded.is_empty() {
        return;
    }
    let protected = prepared_uploads(a, accepted);
    for hash in uploaded {
        let Some(px) = store.textures.get(&hash) else {
            continue;
        };
        if !px.refetchable
            || px.released
            || px.height <= 4
            || px.floats.is_some()
            || surface_resident(a, &hash)
        {
            continue;
        }
        if protected.contains(&hash) {
            // Retry on the next draw even if the pending transaction drops this upload.
            a.uploaded_hashes.insert(hash);
            continue;
        }
        let Some(opacity) = &px.opacity else {
            store.release_pixels(&hash);
            continue;
        };
        let id = opacity.id();
        queue.retain(|&(h, revision, _)| h != hash || revision == id);
        if opacity.resolve_some(&mut 0, 0).1 {
            store.release_pixels(&hash);
        } else if !queue.iter().any(|&(h, _, _)| h == hash) {
            queue.push_back((hash, id, 0));
        }
    }
}

fn restore_applier(queue: &mut ReleaseQueue, a: &mut Applier, store: &PayloadStore) {
    queue.clear();
    a.context_restored(store);
}

fn drain_releases(
    queue: &mut ReleaseQueue,
    store: &mut PayloadStore,
    a: &Applier,
    accepted: Option<&ResolvedState>,
    on: bool,
    budget_px: u64,
) -> usize {
    if queue.is_empty() {
        return 0;
    }
    let protected = prepared_uploads(a, accepted);
    let mut spent = 0;
    // Visit each queued revision at most once, leaving protected entries for a later slice.
    for _ in 0..queue.len() {
        let Some(&mut (hash, revision, ref mut cursor)) = queue.front_mut() else {
            break;
        };
        let Some(px) = store.textures.get(&hash) else {
            queue.pop_front();
            continue;
        };
        if !on
            || a.sabotage.reupload
            || px.released
            || px.opacity.as_ref().map(|o| o.id()) != Some(revision)
        {
            queue.pop_front();
            continue;
        }
        if protected.contains(&hash) {
            queue.rotate_left(1);
            continue;
        }
        let (visited, done) = px
            .opacity
            .as_ref()
            .unwrap()
            .resolve_some(cursor, budget_px.saturating_sub(spent));
        spent += visited;
        if done {
            if !surface_resident(a, &hash) {
                store.release_pixels(&hash);
            }
            queue.pop_front();
        } else {
            break;
        }
        if spent >= budget_px {
            break;
        }
    }
    queue.len()
}

// W11t: the /11 live coding (rs-core `coding`) for the browser receivers.
mod live_coding;
pub use live_coding::{coding_bench, LiveCoding};

pub const ACCEPT_TRANSACTION: i32 = 0;
pub const ACCEPT_RESOURCE: i32 = 1;
pub const ACCEPT_END: i32 = 2;
pub const ACCEPT_NEEDS_PAYLOADS: i32 = 3;
/// W13c: `live_accept` dropped a /13 patch that arrived while a `predict-check` resync awaits its
/// full transaction (render-stream-13.md "As built (W13c)"): no apply, no ack.
pub const ACCEPT_HELD: i32 = 4;
/// a /13 `item_meta` record. The validator holds it for
/// the transaction it describes; nothing to apply, nothing to ack, not a transaction. GSW's
/// receivers do not opt in, so this only keeps a stream that carries the records playable.
pub const ACCEPT_ITEM_META: i32 = 5;
/// A /15 `resource_hint` record (render-stream-15.md "Resource hints"), now in the validator's
/// hint table: nothing to apply, nothing to ack, not a transaction. `hint_json` reads it.
pub const ACCEPT_TWEEN: i32 = 8;
pub const ACCEPT_LOADING_PREVIEW: i32 = 9;
pub const ACCEPT_FLIPBOOK: i32 = 10;
pub const ACCEPT_RESOURCE_HINT: i32 = 6;
/// A /15 `resource_unhint` record: the hash left the hint table. `hint_json` reads it.
pub const ACCEPT_RESOURCE_UNHINT: i32 = 7;

/// The applier's cover walk follows the executor's real `MAX_TEXTURE_SIZE` (textures over it are
/// reduced at upload); without a context that reports one it keeps the applier's conservative
/// default.
/// The merged calls an execution of the applier's lists issues now: the root's, plus the
/// surface passes it would run (render-stream/16).
fn expected_calls(a: &Applier) -> u32 {
    a.expected_calls() + a.surfaces.as_ref().map_or(0, |s| s.expected_calls())
}

/// One frame of the applier's lists: its surface passes (render-stream/16; none without a
/// viewport, which is exactly `execute` of the root) and the root.
fn execute_lists<const LAT: bool>(
    x: &mut CanvasItemsExecutor,
    a: &mut Applier,
    transparent_clear: bool,
    deferred_surface_frees: &[u32],
) -> Result<ExecStats, ExecError> {
    if a.static_cache.totals().registrations != 0 {
        x.set_surface_copies(a.static_copy_textures());
    }
    // Only the executor sees the override. Keep the retained host target intact, including on
    // context-loss/error returns; non-root viewport passes keep their own clears and blending.
    let host_target = a.list.target;
    if transparent_clear {
        a.list.target = client_root_target(host_target, true);
        if let Some(set) = a.surfaces.as_mut() {
            for target in set.static_targets_mut() {
                *target = client_root_target(*target, true);
            }
        }
    }
    let execute = if LAT {
        CanvasItemsExecutor::lat_execute_frame
    } else {
        CanvasItemsExecutor::execute_frame
    };
    let result = match a.surfaces.as_ref() {
        None => execute(x, &a.list, &[], deferred_surface_frees),
        Some(set) => {
            let passes: Vec<SurfacePass<'_>> = set
                .passes()
                .map(|(list, clear)| SurfacePass { list, clear })
                .collect();
            if deferred_surface_frees.is_empty() {
                execute(x, &a.list, &passes, set.freed())
            } else {
                let mut freed = deferred_surface_frees.to_vec();
                freed.extend_from_slice(set.freed());
                freed.sort_unstable();
                freed.dedup();
                execute(x, &a.list, &passes, &freed)
            }
        }
    };
    if transparent_clear {
        a.list.target = host_target;
        if let Some(set) = a.surfaces.as_mut() {
            for target in set.static_targets_mut() {
                target.clear = host_target.clear;
                target.opaque = host_target.opaque;
            }
        }
    }
    result
}

/// Finish a successful execution while its surface order is still available to diagnostics.
/// The optional snapshot follows execute_lists: surface passes in order, then the root.
fn finish_successful_draw(a: &mut Applier, group_passes: Option<&mut String>) {
    if let Some(saved) = group_passes {
        let mut passes = Vec::new();
        let mut observe = |list: &gsw_canvas_draw_list::DrawList| {
            let report = gsw_canvas_draw_list::fill::account(list, &Default::default());
            passes.push(format!(
                "{{\"surface\":{},\"back_buffer_passes\":{},\"target_passes\":{}}}",
                list.target.surface, report.back_buffer_passes, report.target_passes
            ));
        };
        if let Some(surfaces) = &a.surfaces {
            for (list, _) in surfaces.passes() {
                observe(list);
            }
        }
        observe(&a.list);
        *saved = passes.join(",");
    }
    debug_assert!(!a.cover_due());
    a.list.consumed();
    debug_assert!(!a.cover_due());
    if let Some(set) = a.surfaces.as_mut() {
        set.consumed();
    }
}

fn check_backing_scale(scale: f64) -> Result<(), &'static str> {
    if scale.is_finite() && scale > 0.0 && scale <= 1.0 {
        Ok(())
    } else {
        Err("backing: expected finite scale in (0, 1]")
    }
}

fn backing_viewport(mut viewport: Viewport, scale: f64) -> Viewport {
    // Keep the default viewport bit for bit, including signed zeroes in its transform.
    if scale == 1.0 {
        return viewport;
    }
    let scale = scale as f32;
    let width = ((viewport.width as f32 * scale).floor() as u32).max(1);
    let height = ((viewport.height as f32 * scale).floor() as u32).max(1);
    let xf = [
        width as f32 / viewport.width as f32,
        0.0,
        0.0,
        height as f32 / viewport.height as f32,
        0.0,
        0.0,
    ];
    viewport.global_xform = geom::mul(&xf, &viewport.global_xform);
    viewport.width = width;
    viewport.height = height;
    viewport
}

// Use the actual floored dimensions, independently per axis, rather than the requested scale.
fn backing_ratio(backing: &Viewport, presentation: &Viewport) -> [f64; 2] {
    [
        backing.width as f64 / presentation.width as f64,
        backing.height as f64 / presentation.height as f64,
    ]
}

fn backing_point(x: f64, y: f64, ratio: [f64; 2]) -> [f32; 2] {
    [(x * ratio[0]) as f32, (y * ratio[1]) as f32]
}

fn presentation_rect(rect: geom::Rect, ratio: [f64; 2]) -> Vec<f64> {
    rect.iter()
        .enumerate()
        .map(|(i, v)| f64::from(*v) / ratio[i % 2])
        .collect()
}

fn presentation_xform(xform: Xform, ratio: [f64; 2]) -> [f64; 6] {
    std::array::from_fn(|i| f64::from(xform[i]) / ratio[i % 2])
}

// Overrides act in presentation space. Conjugate by the backing scale so translations and
// rotations still mean the same thing when the target is reduced (including unequal rounding).
fn backing_overrides(values: &[f32], ratio: [f64; 2]) -> Vec<f32> {
    let mut out = values.to_vec();
    if ratio != [1.0, 1.0] {
        for row in out.chunks_exact_mut(16) {
            row[1] = (f64::from(row[1]) * ratio[1] / ratio[0]) as f32;
            row[2] = (f64::from(row[2]) * ratio[0] / ratio[1]) as f32;
            row[4] = (f64::from(row[4]) * ratio[0]) as f32;
            row[5] = (f64::from(row[5]) * ratio[1]) as f32;
            row[12] = (f64::from(row[12]) * ratio[0]) as f32;
            row[13] = (f64::from(row[13]) * ratio[1]) as f32;
            row[14] = (f64::from(row[14]) * ratio[0]) as f32;
            row[15] = (f64::from(row[15]) * ratio[1]) as f32;
        }
    }
    out
}
/// Execution is paused, but the executor still owns pre-gap resources. Keep their frees
/// until the restore draw, which deletes them before uploading current resident resources.
#[derive(Default)]
struct DeferredFrees {
    textures: BTreeSet<u32>,
    surfaces: BTreeSet<u32>,
}

impl DeferredFrees {
    fn collect(&mut self, a: &Applier) {
        let mut textures = |list: &gsw_canvas_draw_list::DrawList| {
            for op in &list.texture_ops {
                if let TextureOp::Free { id } = op {
                    self.textures.insert(*id);
                }
            }
        };
        textures(&a.list);
        if let Some(set) = &a.surfaces {
            for (list, _) in set.passes() {
                textures(list);
            }
            self.surfaces.extend(set.freed());
        }
    }

    fn clear(&mut self) {
        self.textures.clear();
        self.surfaces.clear();
    }
}

fn consume_without_execute(a: &mut Applier) {
    a.uploaded_hashes.clear();
    a.list.consumed();
    if let Some(set) = a.surfaces.as_mut() {
        set.consumed();
    }
}

fn client_root_target(mut target: Target, transparent_clear: bool) -> Target {
    if transparent_clear {
        target.clear[3] = 0.0;
        // Opaque targets preserve destination alpha on blends. The canvas must accumulate coverage
        // over its transparent clear so the page can composite the executor's premultiplied output.
        target.opaque = false;
    }
    target
}

fn set_max_texture_side(applier: &mut Applier, executor: Option<&CanvasItemsExecutor>) {
    if let Some(side) = executor.map(CanvasItemsExecutor::max_texture_side) {
        if side > 0 {
            applier.max_texture_side = side;
        }
    }
}

/// W13c: a transaction message's `seq` and whether it is full, read from its meta's canonical
/// prefix (`{"type":"transaction","seq":N,"frame":N,"encoding":"…"`, every version's key order).
/// `None` for any other record (or one too short to say).
fn peek_transaction(record: &[u8]) -> Option<(u64, bool)> {
    let frame = wire::frame(record, 0).ok()?;
    let rest = frame
        .meta
        .strip_prefix(b"{\"type\":\"transaction\",\"seq\":")?;
    let digits = rest.iter().take_while(|c| c.is_ascii_digit()).count();
    let seq = std::str::from_utf8(&rest[..digits]).ok()?.parse().ok()?;
    let rest = rest[digits..].strip_prefix(b",\"frame\":")?;
    let digits = rest.iter().take_while(|c| c.is_ascii_digit()).count();
    let rest = rest[digits..].strip_prefix(b",\"encoding\":\"")?;
    Some((seq, rest.starts_with(b"full\"")))
}

/// A drawn reader's wire item id from its item row: only while the `(generation, items epoch)`
/// pair saved with the draw is still current (a freed row goes to the next new item, and a
/// replaced applier starts its rows over); `None` otherwise or for an absent row (`u32::MAX`).
fn trigger_item(
    drawn: (u64, u64),
    now: (u64, u64),
    row: u32,
    lookup: impl FnOnce(u32) -> Option<Id>,
) -> Option<Id> {
    (drawn == now && row != u32::MAX).then(|| lookup(row)).flatten()
}

/// The stats block (`web/bench/bench-rs.ts` `STAT_FIELDS`, same order).
#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct Stats {
    pub status: u32,
    pub seq: u32,
    pub frame: u32,
    pub needed: u32,
    pub structural: u32,
    pub relowered: u32,
    pub rows_written: u32,
    pub lowered_draws: u32,
    pub assembly_skips: u32,
    pub emitted_draws: u32,
    pub expected_calls: u32,
    pub executed_calls: u32,
    pub merged_draws: u32,
    pub texture_uploads: u32,
    pub texture_upload_bytes: u32,
    pub item_bytes: u32,
    pub vertex_bytes: u32,
    pub index_bytes: u32,
    pub parity_violations: u32,
    pub accepted_records: u32,
    pub digests_pending: u32,
    pub vertices: u32,
    pub indices: u32,
    pub draws: u32,
    /// G7l: the accepted transaction's encoding (0 full, 1 patch).
    pub encoding: u32,
    /// G7l: the connection (stream) the accepted record arrived on, 1 in file mode.
    pub stream: u32,
    /// I4: the last apply's `ApplyStats::why` (rs-core `Why` bits; 0 when it neither walked nor
    /// re-assembled).
    pub why: u32,
    /// I4: items holding /10 `canvas_group` or `copy_to_backbuffer` state after the last apply.
    pub back_buffer_items: u32,
    /// render-stream/16 viewport surfaces (rs-core `surfaces::SurfaceStats`), the last apply's:
    /// surface passes rendered, `surfacesSkipped` (reached but not built: the `viewports: false`
    /// option), due surfaces kept because nothing they draw changed, targets held and their
    /// pixels (saturating).
    pub surfaces_rendered: u32,
    pub surfaces_skipped: u32,
    pub surfaces_unchanged: u32,
    pub surfaces_allocated: u32,
    pub surface_pixels: u32,
    /// Last successful execution's damage plan and planning cost (microseconds).
    pub damage_mode: u32,
    pub damage_us: u32,
    pub damage_permille: u32,
    pub damage_regions: u32,
    pub slot_calls: u32,
    pub slot_bytes: u32,
    pub slot_fallbacks: u32,
    pub use_programs: u32,
    /// The last successful execution's `ExecStats::damage_reason` (0 unless the frame was Full:
    /// planner reason index + 1, executor invalidations from 100), back-buffer copies and clears,
    /// and surface passes drawn before the root. Its issued calls are `executed_calls`.
    pub damage_reason: u32,
    pub screen_copies: u32,
    pub surface_passes: u32,
    /// What made that execution Full (`ExecStats::damage_trigger_kind`, the
    /// `canvas_items::damage_trigger` kinds), its id and detail words; zero for other frames.
    pub damage_trigger_kind: u32,
    pub damage_trigger_id: u32,
    pub damage_trigger_detail: u32,
}

impl Stats {
    /// The calls the executor will issue for `a`'s lists (the root's and, render-stream/16, its
    /// surface passes'), and the surface counters.
    fn set_expected(&mut self, a: &Applier) {
        let sf = a.surfaces.as_ref();
        self.expected_calls = expected_calls(a);
        let ss = sf.map(|s| s.stats).unwrap_or_default();
        self.surfaces_rendered = ss.rendered;
        self.surfaces_skipped = ss.skipped_off;
        self.surfaces_unchanged = ss.unchanged;
        self.surfaces_allocated = ss.allocated;
        self.surface_pixels = ss.allocated_pixels.min(u64::from(u32::MAX)) as u32;
    }
}

/// `motion_ptr`'s block, `#[repr(C)]`: the last accepted transaction's motion facts
/// (rs-core `motion::TxMotion`), measured while `set_motion(true)`.
#[repr(C)]
#[derive(Clone, Copy, Default, Debug)]
pub struct MotionFacts {
    /// The transaction they describe (0: none measured on this connection yet).
    pub seq: u32,
    /// `motion::Change` bits.
    pub changes: u32,
    /// The largest displacement of changed visible content, in presentation px (may be infinite).
    pub max_px: f32,
    /// The largest modulate or colour channel step (0..1).
    pub color_step: f32,
    /// The same two over animation content (dynamic bodies, multimesh instances, flipbook
    /// geometry): `motion::TxMotion::anim_px`, `anim_color`. Read when `motion_len` is at least
    /// 24.
    pub anim_px: f32,
    pub anim_color: f32,
}

#[derive(Clone, Default)]
struct Opts {
    ablation: Option<render_stream_core::apply::ablation::Ablation>,
    digest_inline: bool,
    /// PH2 `"digest":"none"`: no record digest is ever computed (`DigestPolicy::Never`), for a
    /// caller that never reads one (the client package). The harness receiver never sends it.
    digest_never: bool,
    skip_payload_hash: bool,
    digest_skip: bool,
    format_rgba8: bool,
    exec: ExecOptions,
    policy: RenderPolicy,
    apply: ApplySabotage,
    /// TAG2: the override table's sabotages (`override-no-inherit`, `override-no-damage`,
    /// `override-fast-path-miss`).
    ov: OverrideSabotage,
    /// Native `ignore-presentation`: the session's stretch is not adopted (identity transform at
    /// the presentation size).
    ignore_presentation: bool,
    /// G7k (D29 amendment, Q10 soak), live mode only: `RS_RECEIVER_MEMORY_BUDGET_BYTES`, the
    /// store's own payload bytes (GL texture bytes are counted separately, by the live client).
    /// `None` is unlimited, matching the native receiver's unbudgeted default.
    memory_budget_bytes: Option<u64>,
    /// Sabotage `no-evict`: the budget above is parsed (so it is still reported) but
    /// [`PayloadStore::evict_unreferenced`] is simply never called.
    no_evict: bool,
    /// `RS_RECEIVER_TEXTURE_ENCODINGS` (default
    /// `block,decoded`) and `RS_RECEIVER_GPU_FORMAT_MASK` (families left out of `gpu_formats`).
    texture_encodings: Option<String>,
    gpu_format_mask: Vec<String>,
    /// Sabotage `ignore-format-mask`: the receiver states the masked `gpu_formats` but picks
    /// variants as if nothing were masked (`delivery-select` must catch it).
    ignore_format_mask: bool,
    /// P3-VX sabotage `vertex-flat-varyings`: every shader's varyings made `flat` before the
    /// transpiler sees the code (`pending_code`), as the native receiver does before
    /// `shader_set_code`.
    vertex_flat_varyings: bool,
    /// G8kp: `RS_RECEIVER_PROTOCOL=9` (live): offer render-stream.9 and accept a /9 session; CG1:
    /// 10 the same for render-stream.10 (W11c: 11, PM5: 12, VS4: 16, likewise). 0 when the options
    /// carry no `live_protocol` (7 or 8).
    live_protocol: u8,
    /// the shell runs the KTX2 transcoder worker, so
    /// the default `texture_encodings` lists `uastc` (`block,uastc,decoded`).
    transcoder: bool,
    /// G8kb (D6): `RS_RECEIVER_VARIANT_POLICY=keep|upgrade`; None is this receiver's default
    /// (upgrade where the context has neither bptc nor s3tc, the phone class, else keep).
    variant_policy: Option<bool>,
    /// The context limit supplied by a caller before the session starts.
    max_texture_side: Option<i64>,
    /// W11c (G7kh's rule on the wasm side): `RS_RECEIVER_LOG=summary` keeps no per-transaction
    /// evidence (no applied.json rows, mesh rows or parameter log), only running totals, so a
    /// long live run's wasm heap is bounded by the state.
    summary_log: bool,
    /// W11c receiver sabotages (render-stream-11.md, the W11c row): `ignore-released` (the store
    /// never drops a hash that left H), `evict-carried` (a carried record is dropped on arrival,
    /// so the next apply needs a hash still in C: `inline-fetch-zero` at the fetcher),
    /// `stale-dynamic-rx` (a dynamic body is ignored when its surface's shape holds) and `no-prune`
    /// (the validator keeps C lifelong: a returning hash is `resource-duplicate`).
    ignore_released: bool,
    evict_carried: bool,
    stale_dynamic_rx: bool,
    no_prune: bool,
    /// GRH `rebuild-reupload`: `live_rebuild` leaves the fresh applier's residency empty.
    rebuild_reupload: bool,
    /// `no-cover-walk`: the applier's cover walk off, so the list holds every draw and
    /// back-buffer operation (an A/B of the walk; it changes no pixel).
    no_cover_walk: bool,
    /// `no-cover-tiles`: the cover walk's tile half off, so the root list carries no depth
    /// tables (an A/B of the depth-tested tiles; it changes no pixel).
    no_cover_tiles: bool,
    no_group_sink: bool,
    group_pass_inventory: bool,
    /// PM6a's receiver sabotage `ignore-particle-emits` on GSW: every wire emit is dropped
    /// (counted `emits_dropped`) instead of consumed.
    ignore_particle_emits: bool,
    /// PFB's receiver sabotage `gl-particle-colors`: the emitters read the wire's colours, as
    /// GSW did before PFB, whatever the host's rendering method.
    gl_particle_colors: bool,
    /// PSE's receiver sabotage `shared-process-key` (GSW-only): every material on a process shader
    /// takes the shader's builtin key (the first material's), as GSW did before PSE, even when
    /// the shader switches the key's fields by uniforms.
    shared_process_key: bool,
    /// W13c: the /13 decoder sabotage `no-predict-reset` (render-stream-13.md "As built (W13a)",
    /// "Sabotages"): a full does not reset the prediction history, so the first full after units
    /// exist fails `predict-check` (rs-core `Options::no_predict_reset`).
    no_predict_reset: bool,
    /// render-stream/16 (viewport-surfaces-design.md D3): the `viewports` core option off
    /// (`"viewports":false`): the viewport table is applied, no surface pass is built, and every
    /// viewport texture samples transparent (stat `surfaces_skipped`).
    no_viewports: bool,
    client_tweens: bool,
    loading_previews: Option<render_stream_core::meta::PreviewGrant>,
    client_flipbooks: bool,
    loading_placeholder: render_stream_core::apply::LoadingPlaceholder,
    /// Client-only root clear override; neither the session nor offscreen surfaces change.
    transparent_clear: bool,
    /// Diagnostics: apply without submitting GL work, or scale only the root backing.
    no_execute: bool,
    backing: Option<f64>,
}

/// G8kb: every `uastc` variant hash of the state's textures (the KTX2 payloads).
fn uastc_hashes(st: &render_stream_core::state::ResolvedState) -> HashSet<Hash> {
    st.textures
        .values()
        .flat_map(|t| t.variants.iter())
        .filter(|v| v.encoding == VariantEncoding::Uastc)
        .map(|v| v.hash)
        .collect()
}

/// A flat string value `"key":"value"` of the caller-written options object (no escapes).
fn find_str(json: &str, key: &str) -> Option<String> {
    let needle = format!("\"{key}\":\"");
    let start = json.find(&needle)? + needle.len();
    let rest = &json[start..];
    let end = rest.find('"')?;
    Some(rest[..end].to_string())
}

/// `RS_RECEIVER_SABOTAGE` values the TypeScript shell, not this module, acts on, or that have no
/// effect on a file-mode GSW receiver (each is typed in the leg's evidence).
/// G7k: `no-evict` moved out of this list (parsed below, into `Opts.no_evict`); `leak-gl-textures`
/// stays here, since it leaks real GL objects by wrapping the canvas's WebGL2 context in
/// `live.ts`, not by changing anything this module uploads or deletes.
const SHELL_SABOTAGES: &[&str] = &[
    "css-opacity",
    "ack-on-receipt",
    // G7u: acks `submitted` from onmessage while the page is suspended (live.ts).
    "ack-while-hidden",
    "ack-while-hidden",
    "leak-gl-textures",
    "ignore-cache",
    "wrong-http-token",
    // G7o2: the page corrupts a fetched payload byte / provides in the frame (bench-rs.ts).
    "corrupt-payload",
    "verify-in-frame",
];

/// A bare `"key":123` (or `"key":123,`/`"key":123}`) numeric field, in the ad hoc scan
/// `parse_options` already uses for this flat, caller-written JSON object. `None` when the key is
/// absent or its value is not a non-negative integer.
fn find_number(json: &str, key: &str) -> Option<u64> {
    let needle = format!("\"{key}\":");
    let start = json.find(&needle)? + needle.len();
    let rest = &json[start..];
    let end = rest
        .find(|c: char| !c.is_ascii_digit())
        .unwrap_or(rest.len());
    if end == 0 {
        return None;
    }
    rest[..end].parse().ok()
}

/// Split a caller-written JSON object without matching keys inside nested objects or strings.
/// Policy strings contain no escapes; the surrounding legacy options may contain escaped strings.
fn object_fields(json: &str) -> Result<Vec<(&str, &str)>, String> {
    let json = json.trim();
    let body = json
        .strip_prefix('{')
        .and_then(|s| s.strip_suffix('}'))
        .ok_or("policy: expected object")?;
    if body.trim().is_empty() {
        return Ok(Vec::new());
    }
    let mut fields = Vec::new();
    let (mut start, mut depth, mut quoted, mut escaped) = (0, 0i32, false, false);
    for (i, ch) in body
        .char_indices()
        .chain(std::iter::once((body.len(), ',')))
    {
        if quoted {
            if escaped {
                escaped = false;
            } else if ch == '\\' {
                escaped = true;
            } else if ch == '"' {
                quoted = false;
            }
        } else {
            match ch {
                '"' => quoted = true,
                '{' | '[' => depth += 1,
                '}' | ']' => {
                    depth -= 1;
                    if depth < 0 {
                        return Err("policy: unbalanced object".into());
                    }
                }
                ',' if depth == 0 => {
                    let (key, value) = body[start..i]
                        .split_once(':')
                        .ok_or("policy: expected key:value")?;
                    let key = key
                        .trim()
                        .strip_prefix('"')
                        .and_then(|k| k.strip_suffix('"'))
                        .filter(|k| !k.contains(['"', '\\']))
                        .ok_or("policy: invalid key")?;
                    if fields.iter().any(|(k, _)| *k == key) {
                        return Err(format!("policy: duplicate key {key}"));
                    }
                    fields.push((key, value.trim()));
                    start = i + 1;
                }
                _ => {}
            }
        }
    }
    if quoted || depth != 0 {
        return Err("policy: unterminated value".into());
    }
    Ok(fields)
}

/// Policy JSON: {"shader_time":"live"|"pinned"|{"quantised":20},"damage":"off"|"static"|"stepped"}.
/// Missing fields are off. Capabilities are read-only and cannot be supplied here. Zero Hz is Live.
fn parse_policy(json: &str) -> Result<RenderPolicy, String> {
    let mut policy = RenderPolicy {
        caps: ExecOptions::POLICY_CAPS,
        ..RenderPolicy::default()
    };
    for (key, value) in object_fields(json)? {
        match key {
            "shader_time" => {
                policy.shader_time = match value {
                    "\"live\"" => ShaderTime::Live,
                    "\"pinned\"" => ShaderTime::Pinned,
                    _ => {
                        let fields = object_fields(value)?;
                        if fields.len() != 1 || fields[0].0 != "quantised" {
                            return Err(
                                "policy: expected shader_time live, pinned or {quantised:hz}"
                                    .into(),
                            );
                        }
                        let hz = fields[0].1;
                        if hz.is_empty()
                            || !hz.bytes().all(|c| c.is_ascii_digit())
                            || (hz.len() > 1 && hz.starts_with('0'))
                        {
                            return Err("policy: expected integer hz in 0..65535".into());
                        }
                        match hz.parse::<u16>().map_err(|_| "policy: hz exceeds u16")? {
                            0 => ShaderTime::Live,
                            hz => ShaderTime::Quantised { hz },
                        }
                    }
                }
            }
            "damage" => {
                policy.damage = match value {
                    "\"off\"" => DamagePreset::Off,
                    "\"static\"" => DamagePreset::Static,
                    "\"stepped\"" => DamagePreset::Stepped,
                    _ => return Err("policy: expected damage off, static or stepped".into()),
                }
            }
            _ => return Err(format!("policy: unknown key {key}")),
        }
    }
    Ok(policy)
}

fn parse_policy_options(json: &str) -> Result<RenderPolicy, String> {
    let mut policy = RenderPolicy {
        caps: ExecOptions::POLICY_CAPS,
        ..RenderPolicy::default()
    };
    if json.contains("\"damage_redraw\":true") {
        policy.damage = DamagePreset::Static;
    }
    if json.contains("\"policy\"") {
        if let Some((_, policy_json)) = object_fields(json)?
            .into_iter()
            .find(|(key, _)| *key == "policy")
        {
            policy = parse_policy(policy_json)?;
        }
    }
    Ok(policy)
}

fn parse_options(json: &str) -> Result<Opts, String> {
    // A flat, caller-written object: {"digest":"inline"|"deferred"|"none","sabotage":[...],
    // "format":...}.
    let mut o = Opts {
        digest_inline: json.contains("\"digest\":\"inline\""),
        digest_never: json.contains("\"digest\":\"none\""),
        ..Opts::default()
    };
    if let Some(selector) = find_str(json, "ablate").filter(|s| !s.is_empty()) {
        o.ablation = Some(render_stream_core::apply::ablation::Ablation::parse(&selector)?);
    }
    if let Some(scale) = find_str(json, "backing") {
        let scale: f64 = scale.parse().map_err(|_| "backing: expected scale in (0, 1]")?;
        check_backing_scale(scale)?;
        o.backing = Some(scale);
    }
    // G7t: draw the target in Godot's orientation and screen transform, so pixel-centre ties
    // break as the engine's (gate 4's hex box, gate 6's LineEdit).
    o.exec.godot_orientation = true;
    o.format_rgba8 = json.contains("\"format\":\"rgba8\"");
    // G7k (Q10 soak), live mode only; a file-mode caller never sends this key.
    o.memory_budget_bytes = find_number(json, "memory_budget_bytes");
    // G8kp: the delivery preference, checked against render-stream-9.md's grammar and names.
    o.texture_encodings = find_str(json, "texture_encodings").filter(|t| !t.is_empty());
    if let Some(enc) = &o.texture_encodings {
        render_stream_core::delivery::DeliveryPrefs::parse(enc, "none")
            .map_err(|e| format!("RS_RECEIVER_TEXTURE_ENCODINGS: {e}"))?;
    }
    if let Some(mask) = find_str(json, "gpu_format_mask").filter(|t| !t.is_empty()) {
        render_stream_core::delivery::DeliveryPrefs::parse("decoded", &mask)
            .map_err(|e| format!("RS_RECEIVER_GPU_FORMAT_MASK: {e}"))?;
        o.gpu_format_mask = mask.split(',').map(str::to_string).collect();
    }
    o.summary_log = json.contains("\"log\":\"summary\"");
    o.client_tweens = json.contains("\"client_tweens\":true");
    for (key, value) in object_fields(json)? {
        if key == "client_flipbooks" {
            if value != "true" {
                return Err("meta-schema: client_flipbooks must be true".into());
            }
            o.client_flipbooks = true;
            continue;
        }
        if key == "loading_previews" {
            let sizes = object_fields(value).map_err(|_| "meta-schema: loading_previews requires sizes")?;
            if sizes.len() != 2 || sizes[0].0 != "page" || sizes[1].0 != "region" {
                return Err("meta-schema: loading_previews requires page, region in order".into());
            }
            let page = match sizes[0].1 { "16" => 16, "32" => 32, "64" => 64,
                _ => return Err("meta-schema: loading_previews invalid page".into()) };
            let region = match sizes[1].1 { "0" => 0, "16" => 16, "32" => 32,
                _ => return Err("meta-schema: loading_previews invalid region".into()) };
            o.loading_previews = Some(render_stream_core::meta::PreviewGrant { page, region });
        }
        if key == "loading_placeholder" {
            o.loading_placeholder = match value {
                "\"white\"" => render_stream_core::apply::LoadingPlaceholder::White,
                "\"none\"" => render_stream_core::apply::LoadingPlaceholder::None,
                "\"preview\"" => render_stream_core::apply::LoadingPlaceholder::Preview,
                _ => return Err("loading_placeholder: expected white, none or preview".into()),
            };
        }
    }
    o.no_cover_tiles = json.contains("\"coverTiles\":false");
    o.no_group_sink = json.contains("\"groupSink\":false");
    o.group_pass_inventory = json.contains("\"groupPassInventory\":true");
    o.live_protocol = if json.contains("\"live_protocol\":23") {
        23
    } else if json.contains("\"live_protocol\":22") {
        22
    } else if json.contains("\"live_protocol\":21") {
        21
    } else if json.contains("\"live_protocol\":20") {
        20
    } else if json.contains("\"live_protocol\":19") {
        19
    } else if json.contains("\"live_protocol\":18") {
        18
    } else if json.contains("\"live_protocol\":17") {
        17
    } else if json.contains("\"live_protocol\":16") {
        16
    } else if json.contains("\"live_protocol\":15") {
        15
    } else if json.contains("\"live_protocol\":14") {
        14
    } else if json.contains("\"live_protocol\":13") {
        13
    } else if json.contains("\"live_protocol\":12") {
        12
    } else if json.contains("\"live_protocol\":11") {
        11
    } else if json.contains("\"live_protocol\":10") {
        10
    } else if json.contains("\"live_protocol\":9") {
        9
    } else {
        0
    };
    if o.client_flipbooks && o.live_protocol < 22 {
        return Err("meta-schema: client_flipbooks requires protocol 22 or later".into());
    }
    if o.loading_placeholder == render_stream_core::apply::LoadingPlaceholder::Preview
        && (o.live_protocol < 21 || o.loading_previews.is_none()) {
        return Err("loading_placeholder: preview requires protocol 21 and loading_previews".into());
    }
    o.transcoder = json.contains("\"transcoder\":true");
    o.no_viewports = json.contains("\"viewports\":false");
    o.policy = parse_policy_options(json)?;
    o.exec.damage = o.policy.damage != DamagePreset::Off;
    o.exec.damage_preset = o.policy.damage;
    o.transparent_clear = json.contains("\"transparent_clear\":true");
    o.variant_policy = match find_str(json, "variant_policy").as_deref() {
        None | Some("") => None,
        Some("keep") => Some(false),
        Some("upgrade") => Some(true),
        Some(other) => {
            return Err(format!(
                "RS_RECEIVER_VARIANT_POLICY: {other:?} (expected keep or upgrade)"
            ))
        }
    };
    if let Some(start) = json.find("\"sabotage\":[") {
        let rest = &json[start + 12..];
        let end = rest.find(']').unwrap_or(rest.len());
        for name in rest[..end]
            .split(',')
            .map(|s| s.trim().trim_matches('"'))
            .filter(|s| !s.is_empty())
        {
            match name {
                "skip-payload-hash" => o.skip_payload_hash = true,
                "digest-skip" => o.digest_skip = true,
                "no-execute" => o.no_execute = true,
                "tiny-viewport" => o.exec.tiny_viewport = true,
                "ignore-clip" => o.apply.ignore_clip = true,
                "clip-before-clear" => o.apply.clip_before_clear = true,
                "reupload" => o.apply.reupload = true,
                "stale-texture" => o.apply.stale_texture = true,
                "ignore-material" => o.apply.ignore_material = true,
                "ignore-canvas-modulate" => o.apply.ignore_canvas_modulate = true,
                "ignore-canvas-stacking" => o.apply.ignore_canvas_stacking = true,
                "ignore-z" => o.apply.ignore_z = true,
                // the override table's sabotages.
                "override-no-inherit" => o.ov.no_inherit = true,
                "override-no-damage" => o.ov.no_damage = true,
                "override-fast-path-miss" => o.ov.fast_path_miss = true,
                "inverse-skip" => o.ov.inverse_skip = true,
                // the tree pick's sabotages.
                "pick-draw-order" => o.ov.pick_draw_order = true,
                "pick-no-rect" => o.ov.pick_no_rect = true,
                "pick-no-clip" => o.ov.pick_no_clip = true,
                // The freeze-subtree hook's sabotages.
                "frozen-still-applies" => o.ov.frozen_still_applies = true,
                "frozen-sweeps" => o.ov.frozen_sweeps = true,
                "stale-param" => o.apply.stale_param = true,
                "blend-swap" => o.apply.blend_swap = true,
                "screen-copy-per-reader" => o.apply.screen_copy_per_reader = true,
                "shader-time-frozen" => o.apply.shader_time_frozen = true,
                "drop-canvas-group" => o.apply.drop_canvas_group = true,
                "full-backbuffer-copy" => o.apply.full_backbuffer_copy = true,
                "drop-msdf" => o.apply.lower.drop_msdf = true,
                "ignore-set-transform" => o.apply.lower.ignore_set_transform = true,
                "ignore-clip-ignore" => o.apply.lower.ignore_clip_ignore = true,
                "ignore-nine-patch-axis" => o.apply.lower.ignore_nine_patch_axis = true,
                "polygon-winding" => o.apply.lower.polygon_winding = true,
                "msdf-px-range" => o.apply.lower.msdf_px_range = true,
                // PM3: every add_multimesh skipped and counted, as GSW drew before PM3.
                "undrawn-multimesh" => o.apply.lower.undrawn_multimesh = true,
                // PM6b: PM6a's names. `undrawn-particles` is the pre-PM6 executor (every
                // add_particles counted particles-undrawn); `ignore-particle-emits` drops emits.
                "undrawn-particles" => o.apply.lower.undrawn_particles = true,
                "ignore-particle-emits" => o.ignore_particle_emits = true,
                // PFB: the emitters read the wire's colours whatever the host's rendering method.
                "gl-particle-colors" => o.gl_particle_colors = true,
                // PSE, GSW-only: every material on a process shader keyed by the shader's builtin.
                "shared-process-key" => o.shared_process_key = true,
                // PM3, GSW-only: a particles_animation CanvasItemMaterial drawn as its builtin.
                "no-flipbook" => o.apply.no_flipbook = true,
                // UIT: every /11 use_identity_transform ignored, as every receiver drew before UIT.
                "ignore-identity-transform" => o.apply.ignore_identity_transform = true,
                "no-evict" => o.no_evict = true,
                "drop-mesh-surface" => o.apply.mesh.drop_surface = true,
                "stale-mesh" => o.apply.mesh.stale = true,
                "ignore-presentation" => o.ignore_presentation = true,
                "ignore-format-mask" => o.ignore_format_mask = true,
                "vertex-flat-varyings" => o.vertex_flat_varyings = true,
                "ignore-released" => o.ignore_released = true,
                "evict-carried" => o.evict_carried = true,
                "stale-dynamic-rx" => o.stale_dynamic_rx = true,
                "no-prune" => o.no_prune = true,
                // W13c: a /13 full un-predicted against the history (no reset).
                "no-predict-reset" => o.no_predict_reset = true,
                // GRH: a coding resync's fresh applier does not inherit the resident textures, so
                // its full transaction uploads every texture again (the pre-GRH behaviour).
                "rebuild-reupload" => o.rebuild_reupload = true,
                // Not a sabotage: the cover walk off (the same pixels, more fill).
                "no-cover-walk" => o.no_cover_walk = true,
                // Not a sabotage either: the walk without its tile half.
                "no-cover-tiles" => o.no_cover_tiles = true,
                // GLJ: every texture upload copied into the draw list's byte arena (pre-GLJ), so
                // a viewer's first apply holds a second copy of the whole texture set at once.
                "arena-upload" => o.apply.arena_upload = true,
                shell if SHELL_SABOTAGES.contains(&shell) => {}
                other => {
                    if let Some(s) = Sabotage::parse(other)? {
                        o.exec.sabotage = Some(s);
                    }
                }
            }
        }
    }
    Ok(o)
}

/// G8kp: the delivery preference a receiver states (`delivery_json`).
#[derive(Default)]
struct DeliveryReport {
    texture_encodings: String,
    gpu_formats: String,
    gpu_formats_detected: String,
    gpu_format_mask: String,
    /// G8kb (D6): `keep` or `upgrade`, and whether the receiver's default chose it.
    variant_policy: &'static str,
    variant_policy_default: bool,
}

#[derive(Default)]
struct Totals {
    transactions: u64,
    structural: u64,
    relowered: u64,
    relowered_in_place: u64,
    draw_calls: u64,
    parity_violations: u64,
    texture_uploads: u64,
    provided: u64,
    provided_bytes: u64,
    restores: u64,
    /// G7k: `PayloadStore` entries [`PayloadStore::evict_unreferenced`] has freed, summed over
    /// every transaction applied (live mode, a budget set, `no-evict` not sabotaging it).
    residency_evictions: u64,
}

/// W11c: the /11 store and dynamic-mesh evidence (`evidence_json`'s `w11`), over every applied
/// transaction of the session.
#[derive(Default)]
struct W11Totals {
    /// The most store entries held after an apply, and the most beyond |names(S_n)| + |C| (the
    /// display's lag; `store-bounded` wants it within the credit window's in-flight states).
    store_max_entries: u64,
    store_max_excess: i64,
    /// Full log only: dynamic surfaces checked after an apply, and those whose held body's
    /// SHA-256 differed from the resolved state's `body_sha256` (`dynamic-applied`).
    dynamic_checked: u64,
    dynamic_mismatched: u64,
    first_mismatch_seq: Option<i64>,
    /// Named dynamic meshes left undrawn (a body never ingested), summed over applies.
    dynamic_undrawn: u64,
}

/// G7o2 `payload-verified-before-use`: how each payload a transaction used reached the store.
#[derive(Default)]
struct VerifyCounts {
    /// Staged by `stage_payload` (SHA-256 matched, decoded) / refused there.
    staged: u64,
    refused: u64,
    /// Provided from the stage (verified when it arrived, off the frame path).
    provided_staged: u64,
    /// Provided by `provide` (verified inside the frame, the pre-G7o2 path).
    provided_in_frame: u64,
    /// Provided without a SHA-256 check (the `skip-payload-hash` sabotage only).
    unverified_used: u64,
}

/// Q14d "Goldens" under the wasm build: `rs-core-check goldens`'s very function, run in this module
/// (Node or a browser). `read(path)` returns a golden file's bytes (`golden-6/full.rs6`, …) or
/// undefined; `only` 0 runs golden-2 to golden-6, else that one directory. Returns one JSON object
/// per check, one per line.
#[wasm_bindgen]
pub fn run_goldens(read: &js_sys::Function, only: u32, skip_payload_hash: bool) -> String {
    use render_stream_core::goldens::{run_all, GoldenOptions};
    let reader = |path: &str| -> Option<Vec<u8>> {
        let v = read.call1(&JsValue::NULL, &JsValue::from_str(path)).ok()?;
        if v.is_undefined() || v.is_null() {
            return None;
        }
        Some(js_sys::Uint8Array::new(&v).to_vec())
    };
    let opts = GoldenOptions {
        verify_payload_hashes: !skip_payload_hash,
        ..GoldenOptions::default()
    };
    let only = if only == 0 { None } else { Some(only as u8) };
    let esc = |s: &str| {
        s.replace('\\', "\\\\")
            .replace('"', "\\\"")
            .replace('\n', "\\n")
    };
    run_all(&reader, only, opts)
        .iter()
        .map(|c| {
            format!(
                "{{\"name\":\"{}\",\"ok\":{},\"detail\":\"{}\"}}",
                esc(&c.name),
                c.ok,
                esc(&c.detail)
            )
        })
        .collect::<Vec<_>>()
        .join("\n")
}

#[wasm_bindgen]
extern "C" {
    #[wasm_bindgen(js_namespace = performance, js_name = now)]
    fn performance_now() -> f64;
}

/// Diagnostics (never on the frame path): accept every record of `data` in this module, timing
/// each `Validator::accept` with `performance.now()` (µs per record, session excluded), with no GL,
/// so the wasm core can be timed in Node or a page without the renderer.
#[wasm_bindgen]
pub fn core_bench(data: &[u8], digest_inline: bool) -> Result<Vec<f64>, JsValue> {
    let err = |e: wire::Error| JsValue::from_str(&e.to_string());
    let version = wire::version_of_magic(data).ok_or_else(|| JsValue::from_str("bad-magic"))?;
    let spans = wire::split_records(data, version).map_err(err)?;
    let opts = Options {
        version,
        digest: if digest_inline {
            DigestPolicy::Inline
        } else {
            DigestPolicy::Deferred
        },
        verify_payload_hashes: true,
        early_prune: false,
        no_predict_reset: false,
        item_meta: Default::default(),
    };
    let mut v = Validator::new(spans[0].bytes(data), spans[0].offset, opts).map_err(err)?;
    let mut out = Vec::with_capacity(spans.len());
    for span in &spans[1..] {
        let t = performance_now();
        v.accept(span.bytes(data), span.offset).map_err(err)?;
        out.push((performance_now() - t) * 1000.0);
    }
    Ok(out)
}

fn performance_now_us() -> f64 {
    performance_now() * 1000.0
}

/// G7o2 diagnostics: turn the core's phase timers (`render_stream_core::prof`) on or off, on
/// `performance.now()`. Off (the default) they cost one thread-local read per mark.
#[wasm_bindgen]
pub fn prof_enable(on: bool) {
    prof::set_clock(on.then_some(performance_now_us as fn() -> f64));
}

/// G7o2: the phase times (µs, `prof_names()` order) accumulated since the last call, zeroed.
#[wasm_bindgen]
pub fn prof_take() -> Vec<f64> {
    prof::take().to_vec()
}

#[wasm_bindgen]
pub fn prof_names() -> String {
    prof::NAMES.join(",")
}

/// G7o2 diagnostics (never on the frame path): `rs-core-check profile` in this module, with no GL:
/// `repeats` replays of `data` (`read(hash_hex)` returns a payload's bytes, or undefined), one
/// JSON line per transaction with each timer's minimum over the replays.
#[wasm_bindgen]
pub fn core_profile(
    data: &[u8],
    read: &js_sys::Function,
    inline_digest: bool,
    repeats: u32,
) -> Result<String, JsValue> {
    let was = prof::enabled();
    prof_enable(true);
    let mut cache: std::collections::HashMap<Hash, Option<Vec<u8>>> = Default::default();
    let mut get = |h: &Hash| -> Option<Vec<u8>> {
        cache
            .entry(*h)
            .or_insert_with(|| {
                let v = read
                    .call1(&JsValue::NULL, &JsValue::from_str(&h.to_hex()))
                    .ok()?;
                if v.is_undefined() || v.is_null() {
                    return None;
                }
                Some(js_sys::Uint8Array::new(&v).to_vec())
            })
            .clone()
    };
    let mut runs = Vec::new();
    for _ in 0..repeats.max(1) {
        match prof::replay(data, inline_digest, &mut get) {
            Ok(r) => runs.push(r),
            Err(e) => {
                prof_enable(was);
                return Err(JsValue::from_str(&e.to_string()));
            }
        }
    }
    prof_enable(was);
    Ok(prof::min_over(runs)
        .iter()
        .map(|r| r.to_json().to_string())
        .collect::<Vec<_>>()
        .join("\n"))
}

/// I1: the floats of one item-query row (`GswRs::query_item`).
pub const QUERY_ROW: usize = 14;

/// I1/I2: the item queries' scratch ([`GswRs::query_item`] and the batches).
#[derive(Default)]
struct QueryScratch {
    item: [f64; QUERY_ROW],
    ids: Vec<u32>,
    rows: Vec<f64>,
    vis: Vec<u8>,
    ancestry: Vec<(Id, Option<Id>)>,
    ancestry_pairs: Vec<f64>,
    /// Bumped whenever the validator or the applier is replaced (each starts its epoch at 0).
    gen: u64,
    /// `(gen, validator epoch, applier epoch)` when `epoch` last moved.
    last: (u64, u64, u64),
    epoch: u64,
}

/// Item `id`'s facts in `row` ([`QUERY_ROW`] floats); false (the row untouched) when the state
/// holds no such item.
fn write_row(
    a: &Applier,
    state: &ResolvedState,
    id: u32,
    row: &mut [f64],
    ratio: [f64; 2],
) -> bool {
    let Some(f) = a.query_item(state, id) else {
        return false;
    };
    row[0] = f.parent.map_or(-1.0, f64::from);
    row[1] = f64::from(u8::from(f.visible));
    row[2] = f64::from(u8::from(f.xform.is_some()));
    for (o, x) in row[3..9]
        .iter_mut()
        .zip(presentation_xform(f.xform.unwrap_or([0.0; 6]), ratio))
    {
        *o = x;
    }
    row[9] = f64::from(u8::from(f.rect.is_some()));
    for (o, x) in row[10..14]
        .iter_mut()
        .zip(presentation_rect(f.rect.unwrap_or([0.0; 4]), ratio))
    {
        *o = x;
    }
    true
}
#[wasm_bindgen]
pub struct GswRs {
    canvas: GlCanvas,
    opts: Opts,
    /// Runtime execution toggle for an unmeasured replay prefix, independent of sabotages.
    ff_no_execute: bool,
    prefix_memo_on: bool,
    prefix_memo: prefix_memo::PrefixMemo,
    /// TAG2: an extension listens for removed items (`onItemsRemoved`): every applier logs them.
    log_removed: bool,
    /// HIT1: the client's mouse filters, handed to every applier (`set_hit_filters`).
    hit_filters: (Vec<u32>, Vec<u8>),
    /// ID2: the pick order, handed to every applier (`set_pick_order`).
    pick_order: PickOrder,
    // A new session needs its own snapshot even if its buffers match the previous session.
    pick_snapshot: PickSnapshotCache,
    data: Vec<u8>,
    version: u8,
    spans: Vec<RecordSpan>,
    validator: Option<Validator>,
    applier: Option<Applier>,
    /// The executor still owns these textures while the next session handshakes.
    previous_applier: Option<Applier>,
    retired_textures: BTreeSet<u32>,
    pinned_shader_time: Option<f32>,
    executor: Option<CanvasItemsExecutor>,
    /// Preparation, program polling and readback can restore the executor before the draw list
    /// has re-uploaded its textures. Track the canvas events independently of those calls.
    draw_loss: Option<LossWatch>,
    oracle: Option<damage_oracle::Oracle>,
    /// G8kp: what this receiver states and selects with (`delivery_json`), set at `start`.
    delivery: DeliveryReport,
    payloads: PayloadStore,
    /// W11c: the /11 retention rule over `payloads` (H = names(S_d) ∪ C ∪ names(S_n)).
    retention: Retention,
    w11: W11Totals,
    /// W11c: a summary log's running dispose counters (`created`, `freed_by_apply`) per stream,
    /// in place of the per-transaction evidence it does not keep.
    summary_dispose: (u32, u64, u64),
    /// G7o2: payloads verified and decoded when they arrived, not yet provided.
    stage: PayloadStage,
    verify: VerifyCounts,
    /// Payloads refused at upload, and their missing decoded replacements, for the shell.
    upload_fallback: String,
    /// G8kb: KTX2 payloads `stage_ktx2` verified (hash and shape) and handed to the shell's
    /// transcoder worker: (width, height, mipmaps, KTX2 bytes, hash-checked). Only these may be
    /// staged by `stage_transcoded`. Restore and transaction fetches can verify the same hash
    /// independently.
    ktx2_verified: HashMap<(Hash, bool), (u32, u32, bool, usize, bool)>,
    needed: Vec<Hash>,
    needed_bytes: Vec<u8>,
    provide_cursor: usize,
    payload_buf: Vec<u8>,
    release_uploaded: bool,
    opacity_resolve: ReleaseQueue,
    /// Payloads arriving in pieces (`stream_begin` .. `stream_finish`), each in its own buffer
    /// so concurrent fetches never share one; keyed by the id `stream_begin` returned.
    streams: HashMap<u32, PayloadStream>,
    next_stream: u32,
    first_tx: bool,
    /// Record index of each accepted record, session first (the validator's digest order).
    accepted: Vec<usize>,
    digested: usize,
    stats: Stats,
    last_exec: ExecStats,
    /// `(query.gen, applier items_epoch)` when `last_exec` was taken: a reader's item row maps
    /// to the drawn item only while both are unchanged.
    last_exec_items: (u64, u64),
    lat_gpu: Option<(js_sys::Function, js_sys::Function)>,
    lat_exec: [f64; 4],
    /// Opt-in inventory of the last successful draw, retained after list consumption.
    last_group_passes: String,
    deferred_frees: DeferredFrees,
    /// I1: the item queries' scratch, empty until an extension queries: one item's
    /// [`QUERY_ROW`] floats (`query_item`), the batch's ids (`query_ids`) and its rows
    /// (`query_items`) or visibility bytes (`items_visible`).
    query: QueryScratch,
    /// One emitter's simulated instances, packed by the glue through a view on this buffer
    /// (`particles_scratch`) and taken by `particles_set_scratch`: no allocation per emitter.
    particles_scratch: Vec<f32>,
    /// Output-only curve arena, independent of the simulation instance upload scratch.
    particles_curves: Vec<f32>,
    totals: Totals,
    /// G8g: the float payload formats (render-stream/8, D9) this receiver took as RGBA8 through
    /// rs-core's `texture_rgba8` quantization (GSW samples no float texture): the
    /// `float-texture-quantized` caveat of its evidence (render-stream-8.md "As built (G8f)").
    quantized_float: std::collections::BTreeSet<String>,
    shot_buf: Vec<u8>,
    error: String,
    /// Kind per needed hash (0 texture GRT1, 1 mesh GRM1, 2 shader GRP1), parallel to `needed`.
    needed_kinds: Vec<u8>,
    needed_flipbook_count: usize,
    /// The accepted-record index of the last accepted transaction (its digest slot).
    last_tx_record: usize,
    /// applied.json evidence, accumulated per applied transaction and serialized off the frame
    /// path (`applied_json_parts`).
    evidence: Vec<TxEvidence>,
    unsupported_out: Vec<UnsupportedOut>,
    prev_unsupported: HashSet<(Box<str>, Option<Id>, &'static str)>,
    /// Receiver-typed reasons already reported (each once, at its first transaction).
    typed_seen: HashSet<&'static str>,
    /// G7s: the custom shaders the accepted transaction names that have no program yet.
    pending: Vec<(Id, Hash, ShaderSource)>,
    /// Shaders a budgeted client has not defined yet (omitted via `mark_linking`).
    held: HeldPrograms<Hash, ShaderSource>,
    /// The next executor program id (one per transpiled shader code hash).
    next_program: u32,
    /// J1 (`set_async_programs`): `define_program` links without reading the status and
    /// `poll_programs` registers each program once its link settled.
    async_programs: bool,
    /// The programs begun and not settled: executor id, code hash, metadata.
    linking: Vec<(u32, Hash, ProgramInfo)>,
    /// `shader-param-parity` evidence: every binding's values whenever they changed.
    param_log: Vec<ParamLogEntry>,
    /// G7l live mode: the wasm-owned receive buffer one WebSocket message is copied into (Q14c
    /// step 1), the bytes this connection has received so far (a record's offset in the
    /// connection's `received.rs7`), and the last accepted record's digest.
    rx: Vec<u8>,
    rx_offset: usize,
    live: bool,
    /// W13c: a /13 transaction failed `predict-check` on this connection; until its full
    /// transaction arrives every patch is dropped unaccepted (`ACCEPT_HELD`): it is predicted from
    /// the failed transaction, which this receiver's history never took.
    predict_await_full: bool,
    /// W13c: `predict-check` failures and the patches dropped while awaiting their fulls.
    predict_failures: u32,
    predict_dropped: u32,
    stream_index: u32,
    last_digest: [u8; 32],
    /// The session viewport, kept so a resync can rebuild the applier (`live_rebuild`).
    viewport: Option<Viewport>,
    /// Root before backing reduction: runtime changes always start from this viewport.
    presentation_viewport: Option<Viewport>,
    transaction_pending: bool,
    /// Whole override table in the public presentation coordinate system.
    presentation_overrides: (Vec<u32>, Vec<f32>),
    /// G7g: the window `set_window` named (else the session's presentation size).
    window: Option<[u32; 2]>,
    /// G7g: the adopted presentation (`presentation_json`).
    presentation: Presentation,
    /// G7u: whether the last `draw` re-sent everything to a restored context.
    last_restore_draw: bool,
    /// GLJ: the texture bytes the last `draw` uploaded from the draw list's byte arena (copied
    /// there by `apply`) and from shared payloads (no copy), for `last_upload_bytes_json`.
    last_upload_bytes: (u64, u64),
    /// `set_motion`: measure each accepted transaction's motion (off by default).
    tween_records: Vec<render_stream_core::tweens::Record>,
    tween_picture: bool,
    flipbook_picture: bool,
    motion_on: bool,
    motion: MotionFacts,
}

/// G7g: the session's presentation as this receiver adopted it (receiver.gd
/// `_adopt_presentation`).
#[derive(Clone, Debug, Default, PartialEq)]
struct Presentation {
    window: [u32; 2],
    /// The render target (the canvas backing store): the window, as natively.
    target: [u32; 2],
    oversampling: f64,
    stretch_applied: bool,
    /// The session declares a presentation size (/6 and later): the check runs.
    declares: bool,
    /// Receiver-typed session entries: `presentation-mismatch` (the window is not the session's
    /// presentation size), `oversampling-mismatch` (the stretch's scale is not the declared
    /// `font_oversampling`).
    typed: Vec<&'static str>,
}

/// Godot 4.5.1's `canvas_items` stretch of a `logical` content size into a `window`
/// (`Window::_update_viewport_size`, scene/main/window.cpp:1190-1307): the aspect rule picks the
/// viewport (`size_2d_override`) and screen sizes, both floored; `integer` scales by a whole
/// factor; the margin centres the screen rect. The canvas receives
/// `translate(margin) * scale(screen / viewport)` (Viewport's stretch transform, attached at the
/// margin), and the root's oversampling is the smaller scale.
fn canvas_items_stretch(stretch: &Stretch, logical: [i64; 2], window: [u32; 2]) -> (Xform, f64) {
    let (vw, vh) = (window[0] as f32, window[1] as f32);
    let (dw, dh) = (logical[0] as f32, logical[1] as f32);
    let viewport_aspect = dw / dh;
    let video_aspect = vw / vh;
    let approx = (viewport_aspect - video_aspect).abs()
        <= 0.00001_f32.max(viewport_aspect.abs().max(video_aspect.abs()) * 0.00001);
    let (mut viewport, mut screen);
    if stretch.aspect == "ignore" || approx {
        viewport = (dw, dh);
        screen = (vw, vh);
    } else if viewport_aspect < video_aspect {
        if stretch.aspect == "keep_height" || stretch.aspect == "expand" {
            viewport = (dh * video_aspect, dh);
            screen = (vw, vh);
        } else {
            viewport = (dw, dh);
            screen = (vh * viewport_aspect, vh);
        }
    } else if stretch.aspect == "keep_width" || stretch.aspect == "expand" {
        viewport = (dw, dw / video_aspect);
        screen = (vw, vh);
    } else {
        viewport = (dw, dh);
        screen = (vw, vw / viewport_aspect);
    }
    screen = (screen.0.floor(), screen.1.floor());
    viewport = (viewport.0.floor(), viewport.1.floor());
    if stretch.scale_mode == "integer" {
        let f = ((screen.0 / viewport.0).floor())
            .min((screen.1 / viewport.1).floor())
            .max(1.0);
        screen = (viewport.0 * f, viewport.1 * f);
    }
    let mut margin = (0.0_f32, 0.0_f32);
    if screen.0 < vw {
        margin.0 = ((vw - screen.0) / 2.0).round();
    }
    if screen.1 < vh {
        margin.1 = ((vh - screen.1) / 2.0).round();
    }
    let (sx, sy) = (screen.0 / viewport.0, screen.1 / viewport.1);
    ([sx, 0.0, 0.0, sy, margin.0, margin.1], sx.min(sy) as f64)
}

/// One binding's values as of transaction `seq` (they hold until its next entry).
struct ParamLogEntry {
    seq: i64,
    slot: u32,
    key: Option<BindingKey>,
    binding: Binding,
}

/// The receiver-typed `unsupported` reason of a GSW shortcut, or
/// `None` for one the wire already types (an unsupported op, texture, mesh or material, a tie) or
/// whose pixels Q7 already classes `undecided` (`slice-mipmaps-level0`: a mipmapped texture drawn
/// minified samples level 0, inside its mask;
/// `slice-hairline-as-quads`: GL lines and points as 1-px quads, which land inside the
/// thin-line band with every decided pixel exact, so `gsw-hairline` is not typed).
pub fn typed_reason(shortcut: &str) -> Option<&'static str> {
    Some(match shortcut {
        "slice-shader-builtin" => "gsw-shader-builtin",
        "slice-aa-feather-omitted" => "gsw-aa-feather",
        "slice-ninepatch-tile-as-stretch" => "gsw-nine-patch-tile",
        "slice-mesh-primitive-skipped" => "gsw-mesh-primitive",
        "texture-not-resident-skipped" => "gsw-texture-not-resident",
        // render-stream/16 receiver caveats (viewport-surfaces-design.md Q5a-c).
        "viewport-accumulation" => "viewport-accumulation",
        "viewport-feedback" => "viewport-feedback",
        "viewport-too-large" => "viewport-too-large",
        "viewport-order" => "viewport-order",
        _ => return None,
    })
}

/// One applied transaction's applied.json facts (the TypeScript shell adds the fetch fields).
struct TxEvidence {
    /// G7l: the connection it arrived on (1 in file mode; 2 after a reconnect).
    stream: u32,
    seq: i64,
    frame: i64,
    encoding: &'static str,
    record: usize,
    created: u32,
    freed: u32,
    commands_replayed: u32,
    msdf_commands: u32,
    mesh_commands: u32,
    canvases_created: u32,
    canvas_attach: u32,
    canvas_stacking_sets: u32,
    tex: TextureAccount,
    /// The native receiver's /5 shader and material counters (G7s).
    mat: MaterialCounts,
    /// The transaction's `mesh_uploads` rows (G7t: native mesh residency).
    meshes: Vec<render_stream_core::apply::meshes::MeshUpload>,
    /// W11c, /11 full log: SHA-256 over every dynamic surface of the applied state, ascending by
    /// mesh id then surface, of (id u32 LE, surface u32 LE, the held body's SHA-256, or 32 zero bytes): what this
    /// receiver draws dynamic meshes from, comparable with the TypeScript resolved state's
    /// `body_sha256`s (`gsw-dynamic-applied`).
    dynamic_sha256: Option<Hash>,
}

/// One applied transaction's (created, freed) objects in the native receiver's RID terms
/// (`dispose_json`).
fn tx_dispose_counts(e: &TxEvidence) -> (u64, u64) {
    (
        u64::from(e.created)
            + u64::from(e.tex.created)
            + u64::from(e.mat.shaders_created)
            + u64::from(e.mat.materials_created)
            + e.meshes.iter().filter(|m| m.op == "create").count() as u64,
        u64::from(e.freed)
            + u64::from(e.tex.freed)
            + u64::from(e.mat.shaders_freed)
            + u64::from(e.mat.materials_freed)
            + e.meshes.iter().filter(|m| m.op == "free").count() as u64,
    )
}

/// An `unsupported[]` entry: emitted when its (op, item, reason) was not in the previous applied
/// transaction's set (`receiver.gd` `_note_applied`).
struct UnsupportedOut {
    seq: i64,
    item: Option<Id>,
    name: Box<str>,
    reason: &'static str,
    /// A shader refusal's shader id and (receiver-typed ones) why.
    shader: Option<Id>,
    detail: Option<Box<str>>,
}

fn json_str(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn fail(e: impl std::fmt::Display) -> String {
    e.to_string()
}

fn cast_canvas(canvas: JsValue) -> Result<GlCanvas, JsValue> {
    match canvas.dyn_into::<web_sys::HtmlCanvasElement>() {
        Ok(canvas) => Ok(GlCanvas::Html(canvas)),
        Err(canvas) => canvas
            .dyn_into::<web_sys::OffscreenCanvas>()
            .map(GlCanvas::Offscreen)
            .map_err(|_| JsValue::from_str("canvas must be an HTMLCanvasElement or OffscreenCanvas")),
    }
}

impl GswRs {
    fn new_with_canvas(canvas: GlCanvas, options: &str) -> Result<Self, JsValue> {
        let opts = parse_options(options).map_err(|e| JsValue::from_str(&e))?;
        let mut payloads = PayloadStore::default();
        if opts.transcoder {
            payloads.set_opacity_maps(true);
        }
        Ok(GswRs {
            canvas,
            opts,
            ff_no_execute: false,
            prefix_memo_on: false,
            prefix_memo: prefix_memo::PrefixMemo::default(),
            log_removed: false,
            hit_filters: (Vec::new(), Vec::new()),
            pick_order: PickOrder::Drawn,
            pick_snapshot: PickSnapshotCache::default(),
            data: Vec::new(),
            version: 6,
            spans: Vec::new(),
            validator: None,
            applier: None,
            previous_applier: None,
            retired_textures: BTreeSet::new(),
            pinned_shader_time: None,
            executor: None,
            draw_loss: None,
            oracle: None,
            delivery: DeliveryReport::default(),
            payloads,
            retention: Retention::default(),
            w11: W11Totals::default(),
            summary_dispose: (0, 0, 0),
            stage: PayloadStage::default(),
            verify: VerifyCounts::default(),
            ktx2_verified: HashMap::new(),
            upload_fallback: String::new(),
            needed: Vec::new(),
            needed_bytes: Vec::new(),
            provide_cursor: 0,
            payload_buf: Vec::new(),
            release_uploaded: false,
            opacity_resolve: VecDeque::new(),
            streams: HashMap::new(),
            next_stream: 0,
            first_tx: true,
            accepted: Vec::new(),
            digested: 0,
            stats: Stats::default(),
            last_exec: ExecStats::default(),
            last_exec_items: (0, 0),
            lat_gpu: None,
            lat_exec: [0.0; 4],
            last_group_passes: String::new(),
            deferred_frees: DeferredFrees::default(),
            query: QueryScratch::default(),
            particles_scratch: Vec::new(),
            particles_curves: Vec::new(),
            totals: Totals::default(),
            quantized_float: std::collections::BTreeSet::new(),
            shot_buf: Vec::new(),
            error: String::new(),
            needed_kinds: Vec::new(),
            needed_flipbook_count: 0,
            last_tx_record: 0,
            evidence: Vec::new(),
            unsupported_out: Vec::new(),
            prev_unsupported: HashSet::new(),
            typed_seen: HashSet::new(),
            pending: Vec::new(),
            held: HeldPrograms::default(),
            next_program: 1,
            async_programs: false,
            linking: Vec::new(),
            param_log: Vec::new(),
            rx: Vec::new(),
            rx_offset: 0,
            live: false,
            predict_await_full: false,
            predict_failures: 0,
            predict_dropped: 0,
            stream_index: 1,
            last_digest: [0; 32],
            viewport: None,
            presentation_viewport: None,
            transaction_pending: false,
            presentation_overrides: (Vec::new(), Vec::new()),
            window: None,
            presentation: Presentation::default(),
            last_restore_draw: false,
            last_upload_bytes: (0, 0),
            tween_records: Vec::new(),
            tween_picture: false,
            flipbook_picture: false,
            motion_on: false,
            motion: MotionFacts::default(),
        })
    }

    #[cfg(test)]
    fn new_without_canvas(options: &str) -> Result<Self, JsValue> {
        // State-only tests run in Node without a canvas and never call the executor.
        Self::new_with_canvas(GlCanvas::Html(JsValue::NULL.unchecked_into()), options)
    }
}

#[wasm_bindgen]
impl GswRs {
    #[wasm_bindgen(constructor)]
    pub fn new(canvas: JsValue, options: &str) -> Result<GswRs, JsValue> {
        let canvas = match canvas.dyn_into::<web_sys::OffscreenCanvas>() {
            Ok(canvas) => GlCanvas::Offscreen(canvas),
            // HTML canvases can come from another realm and fail an instanceof check.
            Err(canvas) => GlCanvas::Html(canvas.unchecked_into()),
        };
        Self::new_with_canvas(canvas, options)
    }

    /// Test tool: attach an independent full-redraw executor before starting a session.
    pub fn enable_damage_oracle(&mut self, canvas: JsValue) -> Result<(), JsValue> {
        if self.executor.is_some() || self.oracle.is_some() {
            return Err(JsValue::from_str("enable_damage_oracle must precede start"));
        }
        let mut options = self.opts.exec;
        options.damage = false;
        options.batching = 0;
        options.sabotage = None;
        let canvas = cast_canvas(canvas)?;
        self.oracle = Some(
            damage_oracle::Oracle::new(canvas, options).map_err(|e| JsValue::from_str(&e))?,
        );
        self.set_damage_redraw(true);
        Ok(())
    }

    /// Execute history outside the comparison window without including it in the report.
    pub fn damage_oracle_compare(&mut self, on: bool) {
        if let Some(o) = self.oracle.as_mut() { o.compare = on; }
    }

    pub fn damage_oracle_json(&self) -> String {
        self.oracle.as_ref().map_or_else(|| "null".into(), |o| o.json())
    }

    /// First mismatching target, RGBA8 top down; retained even after later frames execute.
    pub fn damage_oracle_shot(&self, shadow: bool) -> *const u8 {
        self.oracle.as_ref().map_or(std::ptr::null(), |o| o.shot(shadow))
    }

    /// The caller supplies its context's compressed upload limit before starting a session.
    /// Zero leaves delivery selection unconstrained.
    pub fn set_max_texture_side(&mut self, side: u32) {
        self.opts.max_texture_side = (side > 0).then_some(i64::from(side));
    }

    /// Toggle retained damage planning; the next enabled frame redraws in full.
    pub fn set_damage_redraw(&mut self, on: bool) {
        self.set_damage_preset(if on { DamagePreset::Static } else { DamagePreset::Off });
    }

    fn set_damage_preset(&mut self, preset: DamagePreset) {
        self.opts.policy.damage = preset;
        self.opts.exec.damage = preset != DamagePreset::Off;
        self.opts.exec.damage_preset = preset;
        if let Some(a) = self.applier.as_mut() {
            a.policy.damage = self.opts.policy.damage;
        }
        if let Some(x) = self.executor.as_mut() {
            let mut options = x.options();
            options.damage = self.opts.exec.damage;
            options.damage_preset = preset;
            x.set_options(options);
        }
    }

    /// QA override of the damage preset's partial-plan limits, for comparing them on a device.
    /// Each argument left undefined keeps the preset's value, and all three undefined clear the
    /// override; `calls_max` Infinity turns the replay-count limit off. The override survives
    /// preset and policy changes. A change makes the next planned frame redraw in full. Throws
    /// for `regions_max` outside 1..=64, a non-finite or non-positive `area_max`, or a
    /// non-positive `calls_max`, keeping the previous override.
    pub fn set_damage_limits(
        &mut self,
        regions_max: Option<u32>,
        area_max: Option<f32>,
        calls_max: Option<f32>,
    ) -> Result<(), JsValue> {
        let limits = PlanLimits::new(regions_max.map(|n| n as usize), area_max, calls_max)
            .map_err(|e| JsValue::from_str(&e))?;
        let limits = (!limits.is_unset()).then_some(limits);
        self.opts.exec.damage_limits = limits;
        if let Some(x) = self.executor.as_mut() {
            let mut options = x.options();
            options.damage_limits = limits;
            x.set_options(options);
        }
        Ok(())
    }

    /// Re-specify changed item textures to avoid waiting for draws using their old storage.
    pub fn set_respecify_items(&mut self, on: bool) {
        self.opts.exec.respecify_items = on;
        if let Some(x) = self.executor.as_mut() {
            let mut options = x.options();
            options.respecify_items = on;
            x.set_options(options);
        }
    }

    /// Per-scene depth tiles, retained across starts and live rebuilds (default on).
    pub fn set_cover_tiles(&mut self, on: bool) {
        self.opts.no_cover_tiles = !on;
        if let Some(a) = self.applier.as_mut() {
            a.set_cover_tiles(on);
        }
    }

    /// Choose the root backing size, retaining the scene, frozen records and surface targets.
    /// An accepted transaction keeps ownership of its outstanding provisions and apply.
    pub fn set_backing_scale(&mut self, scale: f64) -> Result<(), JsValue> {
        check_backing_scale(scale).map_err(JsValue::from_str)?;
        if self.opts.backing.unwrap_or(1.0) == scale {
            return Ok(());
        }
        self.opts.backing = Some(scale);
        let Some(presentation) = self.presentation_viewport else {
            return Ok(());
        };
        let viewport = backing_viewport(presentation, scale);
        self.viewport = Some(viewport);
        self.presentation.target = [viewport.width, viewport.height];
        let ratio = self.backing_ratio();
        if let Some(a) = self.applier.as_mut() {
            a.set_viewport(viewport);
            a.set_overrides(
                &self.presentation_overrides.0,
                &backing_overrides(&self.presentation_overrides.1, ratio),
            )
            .map_err(|e| JsValue::from_str(&e))?;
        }
        // Prepared transactions absorb the invalidation in their own apply. Otherwise refresh
        // now so the next draw has the resized rows even when no host transaction arrives.
        self.reapply();
        Ok(())
    }

    /// Current backing and presentation dimensions (zero before adopting a session).
    pub fn backing_info(&self) -> String {
        let p = self
            .presentation_viewport
            .map_or([0, 0], |v| [v.width, v.height]);
        let b = self.viewport.map_or([0, 0], |v| [v.width, v.height]);
        format!("{{\"scale\":{},\"backing_w\":{},\"backing_h\":{},\"presentation_w\":{},\"presentation_h\":{}}}",
            self.opts.backing.unwrap_or(1.0), b[0], b[1], p[0], p[1])
    }

    fn backing_ratio(&self) -> [f64; 2] {
        match (self.viewport.as_ref(), self.presentation_viewport.as_ref()) {
            (Some(b), Some(p)) => backing_ratio(b, p),
            _ => [1.0, 1.0],
        }
    }

    /// G7g: the window this receiver presents into (receiver.gd's root window: the native leg's
    /// `--resolution`), set before `start`. Unset, the window is the session's presentation size.
    pub fn set_window(&mut self, width: u32, height: u32) {
        self.window = Some([width.max(1), height.max(1)]);
    }

    /// G7g: how the session's presentation was adopted (receiver.gd `_adopt_presentation`):
    /// `{"window":[w,h],"target":[w,h],"oversampling":x,"stretch_applied":b,
    /// "presentation_check":"ok"|"mismatch","typed":[reason...]}`; empty before `start`.
    pub fn presentation_json(&self) -> String {
        let p = &self.presentation;
        if p.target == [0, 0] {
            return String::new();
        }
        let typed: Vec<String> = p.typed.iter().map(|r| format!("\"{r}\"")).collect();
        format!(
            "{{\"window\":[{},{}],\"target\":[{},{}],\"oversampling\":{},\"stretch_applied\":{},\"presentation_check\":{},\"typed\":[{}]}}",
            p.window[0],
            p.window[1],
            p.target[0],
            p.target[1],
            p.oversampling,
            p.stretch_applied,
            if !p.declares {
                "null"
            } else if p.typed.is_empty() {
                "\"ok\""
            } else {
                "\"mismatch\""
            },
            typed.join(",")
        )
    }

    // ------------------------------------------------------------------ G7s: shader programs

    /// After `accept` (and every `provide`): the custom shaders the transaction's named materials
    /// name that have no program yet (`Applier::pending_shaders_held`: not one whose code a live
    /// client deferred and the store does not hold yet). Each must be answered with
    /// `define_program`, `refuse_program`, or `hold_program` before `apply`. Held entries follow
    /// the applier's pending list until defined, refused, no longer referenced, or reset.
    /// Returns their count.
    pub fn pending_shaders(&mut self) -> u32 {
        self.pending = match (self.validator.as_ref(), self.applier.as_mut()) {
            (Some(v), Some(a)) => program_hold::pending_shaders(
                &mut self.held, a, v.state(), &self.payloads,
            ),
            _ => Vec::new(),
        };
        self.pending.len() as u32
    }

    /// A shader this call's budget did not reach: its materials are omitted, as for a link in
    /// flight, until a later call defines it. Pending indices stay stable for this snapshot.
    pub fn hold_program(&mut self, i: u32) -> i32 {
        let Some(entry) = self.pending.get(i as usize).copied() else {
            self.error = format!("hold_program: no pending shader {i}");
            return -1;
        };
        let Some(a) = self.applier.as_mut() else {
            self.error = "hold_program before start".into();
            return -1;
        };
        self.held.hold(entry);
        a.mark_linking(entry.1);
        0
    }

    pub fn pending_hash(&self, i: u32) -> String {
        self.pending
            .get(i as usize)
            .map(|p| p.1.to_hex())
            .unwrap_or_default()
    }

    pub fn pending_shader_id(&self, i: u32) -> i64 {
        self.pending
            .get(i as usize)
            .map(|p| i64::from(p.0))
            .unwrap_or(-1)
    }

    /// Whether pending shader `i`'s code is `withheld` (it comes from the operator's library).
    pub fn pending_withheld(&self, i: u32) -> bool {
        self.pending
            .get(i as usize)
            .is_some_and(|p| p.2 == ShaderSource::Withheld)
    }

    /// Pending shader `i`'s code, once it is held (a payload's, or a library's after
    /// `provide_library`): crosses the boundary once per shader code hash (Q14c).
    pub fn pending_code(&self, i: u32) -> Option<String> {
        let (_, hash, _) = self.pending.get(i as usize)?;
        let code = self.payloads.shaders.get(hash)?;
        Some(if self.opts.vertex_flat_varyings {
            render_stream_core::apply::programs::flat_varyings(code)
        } else {
            code.clone()
        })
    }

    /// A `withheld` shader's GRP1 from the operator's library, written by the caller at
    /// `alloc_payload`: verified against pending shader `i`'s hash (its name in the library) and
    /// decoded, as `RsResourceCache.library_code()` does. A library read is never a fetch.
    pub fn provide_library(&mut self, i: u32, len: usize) -> i32 {
        let result = (|| {
            let Some((_, hash, _)) = self.pending.get(i as usize).copied() else {
                self.error = format!("provide_library: no pending shader {i}");
                return -1;
            };
            match self
                .payloads
                .provide(&self.payload_buf[..len], &hash, self.version, true)
            {
                Ok(()) => 0,
                Err(e) => {
                    self.error = fail(e);
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// Pending shader `i` transpiled: compile `glsl` (the effects transpiler's item-space module)
    /// in the executor and register it with its metadata (the transpiler's result without
    /// `glsl` and `vertexGlsl`, JSON). `vertex_glsl` is the transpiler's `vertexGlsl` (P3-VX), or
    /// empty for a program on the plain vertex stage. Returns 0 when registered, 1 when GL refused
    /// it (registered as the typed refusal `gsw-shader-transpile` with the compile log), -1 on a
    /// usage error.
    pub fn define_program(&mut self, i: u32, glsl: &str, meta: &str, vertex_glsl: &str) -> i32 {
        let Some((_, hash, _)) = self.pending.get(i as usize).copied() else {
            self.error = format!("define_program: no pending shader {i}");
            return -1;
        };
        let (Some(a), Some(x)) = (self.applier.as_mut(), self.executor.as_mut()) else {
            self.error = "define_program before start".into();
            return -1;
        };
        let id = self.next_program;
        let info = match ProgramInfo::from_meta_json(id, meta) {
            // The facts the transpiler's metadata does not carry come from the code it transpiled
            // (the store's, or the library's once provided): whether its final alpha is a
            // uniform's multiple, so its draws are no-ops while that uniform is 0.
            Ok(info) => match self.payloads.shaders.get(&hash) {
                Some(code) => info.with_code(code),
                None => info,
            },
            Err(e) => {
                self.error = e;
                return -1;
            }
        };
        self.held.remove(hash);
        let vertex = (!vertex_glsl.is_empty()).then_some(vertex_glsl);
        let primary = if self.async_programs {
            x.begin_program(id, glsl, vertex)
        } else {
            x.define_program_with_vertex(id, glsl, vertex)
        };
        let shadow = self.oracle.as_mut().map(|o| {
            if self.async_programs {
                o.executor.begin_program(id, glsl, vertex)
            } else {
                o.executor.define_program_with_vertex(id, glsl, vertex)
            }
        });
        // What the code proves of its vertex stage, which the executors hold only as GLSL: the
        // damage planner bounds a keeps-positions program's draws by their geometry.
        let keeps = info.vertex && !info.vertex_moves;
        if primary.is_ok() {
            x.set_vertex_keeps_positions(id, keeps);
        }
        if let (Some(o), Some(Ok(()))) = (self.oracle.as_mut(), shadow.as_ref()) {
            o.executor.set_vertex_keeps_positions(id, keeps);
        }
        // A shared refusal follows the primary's typed refusal path, as in poll_programs.
        if primary.is_ok() {
            if let Some(Err(log)) = shadow {
                self.error = format!("oracle program {id}: {log}");
                return -1;
            }
        }
        if self.async_programs {
            // J1: the link runs in the driver's background; `poll_programs` registers it.
            return match primary {
                Ok(()) => {
                    self.next_program += 1;
                    a.mark_linking(hash);
                    self.linking.push((id, hash, info));
                    0
                }
                Err(log) => {
                    a.set_program(
                        hash,
                        ProgramEntry::Refused {
                            reason: "gsw-shader-transpile",
                            detail: format!("compile: {log}").into(),
                        },
                    );
                    1
                }
            };
        }
        match primary {
            Ok(()) => {
                self.next_program += 1;
                a.set_program(hash, ProgramEntry::Ready(info));
                0
            }
            Err(log) => {
                a.set_program(
                    hash,
                    ProgramEntry::Refused {
                        reason: "gsw-shader-transpile",
                        detail: format!("compile: {log}").into(),
                    },
                );
                1
            }
        }
    }

    /// J1: `define_program` from now on begins the link and returns at once (0: begun, as
    /// registered), and the program is registered by the `poll_programs` call that finds its link
    /// settled; until then the shader is not pending and what its materials draw is omitted
    /// (`Applier::mark_linking`). The live client turns it on; file mode keeps the synchronous
    /// definition, so a replay draws every program from its first apply.
    pub fn set_async_programs(&mut self, on: bool) {
        self.async_programs = on;
    }

    /// Opt-in draw batching bits; unimplemented bits have no effect.
    pub fn set_draw_batching(&mut self, mask: u32) {
        self.opts.exec.batching = mask;
        if let Some(x) = self.executor.as_mut() {
            let mut options = x.options();
            options.batching = mask;
            x.set_options(options);
        }
    }

    /// Pin material TIME on the first apply carrying it. The pin belongs to this core,
    /// so a coding resync can rebuild its applier without choosing a new phase.
    pub fn set_static_shaders(&mut self, on: bool) {
        let shader_time = if on { ShaderTime::Pinned } else { ShaderTime::Live };
        if self.opts.policy.shader_time != shader_time {
            self.opts.policy.shader_time = shader_time;
            self.pinned_shader_time = None;
            if let Some(a) = self.applier.as_mut() {
                a.policy.shader_time = shader_time;
                a.pinned_shader_time = None;
            }
        }
    }

    /// Replace all policy fields. See constructor policy JSON; capabilities are executor-owned.
    pub fn set_policy(&mut self, json: &str) -> Result<(), JsValue> {
        let policy = parse_policy(json).map_err(|e| JsValue::from_str(&e))?;
        if policy.shader_time != self.opts.policy.shader_time {
            self.pinned_shader_time = None;
        }
        self.set_damage_preset(policy.damage);
        self.opts.policy = policy;
        if let Some(a) = self.applier.as_mut() {
            a.policy = policy;
            a.pinned_shader_time = self.pinned_shader_time;
        }
        Ok(())
    }

    /// Replace the diagnostic selection at the next apply, preserving its previous projection.
    /// A mid-run swap does not reach a retained once snapshot; callers reset() first.
    pub fn set_ablate(&mut self, selector: &str) -> Result<(), JsValue> {
        render_stream_core::apply::ablation::set_ablate(&mut self.opts.ablation, selector)
            .map_err(|e| JsValue::from_str(&e))
    }

    /// Consume draw inputs without submitting them to GL while replaying an unmeasured span.
    pub fn set_no_execute(&mut self, off: bool) {
        self.ff_no_execute = off;
    }

    /// Opt in to verified payload and record-digest reuse during unmeasured prefixes.
    pub fn set_prefix_memo(&mut self, on: bool) {
        self.prefix_memo_on = on;
    }

    /// Stage a prefix payload verified earlier in this recording: 1 hit, 0 miss, -1 bad hash.
    pub fn memo_stage(&mut self, hash_hex: &str) -> i32 {
        if !self.prefix_memo_on || !self.ff_no_execute || self.opts.skip_payload_hash {
            return 0;
        }
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        if self.prefix_memo.stage_hit(&mut self.stage, &hash) {
            self.verify.staged += 1;
            1
        } else {
            0
        }
    }

    /// Per-repeat hits and retained entries; omitted by the bench unless explicitly enabled.
    pub fn prefix_memo_json(&self) -> String {
        self.prefix_memo.json(self.prefix_memo_on)
    }

    /// Requeue resident resources and the full draw list before resuming execution.
    pub fn resync_executor(&mut self) -> i32 {
        let Some(a) = self.applier.as_mut() else {
            self.error = "resync_executor before start".into();
            return -1;
        };
        // Replaying only the current list cannot reconstruct an accumulating surface.
        if let (Some(surfaces), Some(v)) = (&a.surfaces, &self.validator) {
            for id in surfaces.ids() {
                if v.state().viewports.get(&id).is_some_and(|surface| {
                    surface.clear != render_stream_core::state::ViewportClear::Always
                }) {
                    self.error = format!("resync_executor requires viewport clear=Always (surface {id})");
                    return -1;
                }
                if v.state().viewports.get(&id).is_some_and(|surface| {
                    matches!(surface.update, render_stream_core::state::ViewportUpdate::Once
                        | render_stream_core::state::ViewportUpdate::Disabled)
                }) {
                    self.error = format!("resync_executor cannot restore surface {id}: update=once/disabled snapshot");
                    return -1;
                }
            }
        }
        // Include the last unmeasured apply: its draw may be the restore draw itself.
        self.deferred_frees.collect(a);
        restore_applier(&mut self.opacity_resolve, a, &self.payloads);
        if let Some(id) = a.restore_forward_sampler() {
            self.error = format!("resync_executor cannot restore surface {id}: it samples a later surface");
            return -1;
        }
        a.list.texture_ops.splice(0..0, self.deferred_frees.textures.iter()
            .map(|id| TextureOp::Free { id: *id }));
        0
    }

    /// Diagnostic hash of the current executor output, including queued uploads and dirty ranges.
    /// Call at the same consumption boundary in both runs; never on the measured frame path.
    pub fn output_digest(&self) -> String {
        fn add(bytes: &mut Vec<u8>, a: &Applier) {
            bytes.extend_from_slice(&wire::sha256(format!("{:?}", a.list).as_bytes()).0);
            bytes.extend_from_slice(format!("{:?}", a.assembled_draws()).as_bytes());
            let s = &a.stats;
            bytes.extend_from_slice(format!(
                "{} {} {} {} {} {} {}",
                s.covers, s.covered_draws, s.covered_ops, s.noop_draws,
                s.tile_covers, s.tile_tested, s.tile_hidden_px
            ).as_bytes());
        }
        let Some(a) = &self.applier else { return String::new(); };
        let mut bytes = Vec::new();
        if let Some(set) = &a.surfaces {
            bytes.extend_from_slice(format!("freed {:?}", set.freed()).as_bytes());
            for (list, clear) in set.passes() {
                bytes.extend_from_slice(format!("pass {} {clear}", list.target.surface).as_bytes());
                if let Some(pass) = set.applier(list.target.surface) {
                    add(&mut bytes, pass);
                } else {
                    bytes.extend_from_slice(&wire::sha256(format!("{:?}", list).as_bytes()).0);
                }
            }
        }
        bytes.extend_from_slice(b"root");
        add(&mut bytes, a);
        wire::sha256(&bytes).to_hex()
    }

    /// Executor-declared optional features (read-only).
    pub fn policy_caps(&self) -> u32 {
        self.opts.policy.caps
    }

    /// J1: settle the links `define_program` began (`CanvasItemsExecutor::poll_programs`): call
    /// once per frame, before that frame's applier run. Each settled program is registered with
    /// the applier (its metadata, or the typed refusal `gsw-shader-transpile` with GL's log), and
    /// the next apply, or with none waiting a `revisit`, draws its materials. Returns
    /// `ready | (failed << 16)`: 0 when nothing settled.
    pub fn poll_programs(&mut self) -> i32 {
        if self.linking.is_empty() {
            return 0;
        }
        let Some(x) = self.executor.as_mut() else {
            return 0;
        };
        // The executor reports every begun id exactly once (settled, failed, or recompiled by a
        // context restore, a link polled on a lost context included), so `linking` empties.
        let mut done = x.poll_programs();
        if let Some(o) = self.oracle.as_mut() {
            o.primary_links.extend(done);
            o.shadow_links.extend(o.executor.poll_programs());
            done = Vec::new();
            for (id, primary) in std::mem::take(&mut o.primary_links) {
                if let Some(shadow) = o.shadow_links.remove(&id) {
                    if primary.is_ok() && shadow.is_err() {
                        self.error = format!("oracle program {id}: {shadow:?}");
                        return -1;
                    }
                    done.push((id, primary));
                } else {
                    o.primary_links.push((id, primary));
                }
            }
        }
        let (mut ready, mut failed) = (0i32, 0i32);
        for (id, result) in done {
            let Some(k) = self.linking.iter().position(|l| l.0 == id) else {
                continue;
            };
            let (_, hash, info) = self.linking.swap_remove(k);
            let entry = match result {
                Ok(()) => {
                    ready += 1;
                    ProgramEntry::Ready(info)
                }
                Err(log) => {
                    failed += 1;
                    ProgramEntry::Refused {
                        reason: "gsw-shader-transpile",
                        detail: format!("compile: {log}").into(),
                    }
                }
            };
            if let Some(a) = self.applier.as_mut() {
                a.set_program(hash, entry);
            }
        }
        ready.min(0xffff) | (failed.min(0x7fff) << 16)
    }

    /// Pending shader `i` is not drawn with its code: `reason` `gsw-shader-transpile` (the
    /// transpiler refused it; `detail` is its message) or `shader-withheld` (no library code).
    pub fn refuse_program(&mut self, i: u32, reason: &str, detail: &str) -> i32 {
        let Some((_, hash, _)) = self.pending.get(i as usize).copied() else {
            self.error = format!("refuse_program: no pending shader {i}");
            return -1;
        };
        let reason: &'static str = match reason {
            "gsw-shader-transpile" => "gsw-shader-transpile",
            "shader-withheld" => "shader-withheld",
            other => {
                self.error = format!("refuse_program: unknown reason {other:?}");
                return -1;
            }
        };
        let Some(a) = self.applier.as_mut() else {
            self.error = "refuse_program before start".into();
            return -1;
        };
        a.set_program(
            hash,
            ProgramEntry::Refused {
                reason,
                detail: detail.into(),
            },
        );
        self.held.remove(hash);
        0
    }

    /// Step 1, file mode: reserve `len` bytes for the recording; the caller writes them through a
    /// view of the returned pointer.
    pub fn alloc_recording(&mut self, len: usize) -> *mut u8 {
        self.prefix_memo = prefix_memo::PrefixMemo::default();
        self.data = vec![0; len];
        self.data.as_mut_ptr()
    }

    /// Frame the loaded recording: the record count, or -1 (see `error`).
    pub fn load(&mut self, len: usize) -> i32 {
        self.prefix_memo = prefix_memo::PrefixMemo::default();
        self.data.truncate(len);
        let Some(version) = wire::version_of_magic(&self.data) else {
            self.error = "bad-magic: not a render-stream/2..11 recording".into();
            return -1;
        };
        self.version = version;
        match wire::split_records(&self.data, version) {
            Ok(spans) => {
                self.spans = spans;
                self.spans.len() as i32
            }
            Err(e) => {
                self.error = fail(e);
                -1
            }
        }
    }

    /// Drop the session (state, payloads, list) and keep the GL context: a new repeat.
    pub fn reset(&mut self) -> i32 {
        self.prefix_memo.reset_hits();
        if let Some(ablation) = self.opts.ablation.as_mut() { ablation.reset_totals(); }
        self.validator = None;
        self.pick_snapshot = PickSnapshotCache::default();
        self.deferred_frees.clear();
        self.query.gen += 1;
        self.opacity_resolve.clear();
        self.applier = None;
        self.payloads.clear();
        self.retention.clear();
        self.w11 = W11Totals::default();
        self.summary_dispose = (0, 0, 0);
        self.stage.clear();
        self.streams.clear();
        self.ktx2_verified.clear();
        self.upload_fallback.clear();
        self.verify = VerifyCounts::default();
        self.needed.clear();
        self.needed_flipbook_count = 0;
        self.flipbook_picture = false;
        self.accepted.clear();
        self.digested = 0;
        self.first_tx = true;
        self.totals = Totals::default();
        self.stats = Stats::default();
        self.evidence.clear();
        self.unsupported_out.clear();
        self.prev_unsupported.clear();
        self.typed_seen.clear();
        self.pending.clear();
        self.held.clear();
        self.param_log.clear();
        0
    }

    /// Prepare the context before a live session arrives. Existing executors are retained.
    pub fn prepare_executor(&mut self) -> i32 {
        if self.executor.is_some() { return 0; }
        match CanvasItemsExecutor::begin(self.canvas.clone(), self.opts.exec) {
            Ok(executor) => {
                self.draw_loss = Some(LossWatch::new(self.canvas.as_ref()));
                self.executor = Some(executor);
                0
            }
            Err(e) => { self.error = e; -1 }
        }
    }

    /// Settle one builtin on the client's existing frame tick: 0 done, 1 more, -1 error.
    pub fn prepare_step(&mut self) -> i32 {
        let Some(executor) = self.executor.as_mut() else { return 0; };
        match executor.prepare_step() {
            Ok(true) => 0,
            Ok(false) => 1,
            Err(e) => { self.error = e; -1 }
        }
    }

    /// Accept the session record and size the target from its viewport.
    pub fn start(&mut self) -> i32 {
        match self.start_inner() {
            Ok(()) => 0,
            Err(e) => {
                self.error = e;
                -1
            }
        }
    }

    fn start_inner(&mut self) -> Result<(), String> {
        let span = *self.spans.first().ok_or("missing-session: no records")?;
        let opts = Options {
            version: self.version,
            // Live mode digests inline: a message is not kept after `live_accept`, and D31's
            // deferred digest needs the bytes, which only file mode holds. PH2: unless the caller
            // reads no digest at all.
            digest: if self.opts.digest_never {
                DigestPolicy::Never
            } else if self.opts.digest_inline || self.live {
                DigestPolicy::Inline
            } else {
                DigestPolicy::Deferred
            },
            verify_payload_hashes: !self.opts.skip_payload_hash,
            early_prune: false,
            no_predict_reset: self.opts.no_predict_reset,
            item_meta: Default::default(),
        };
        let mut v = Validator::new(span.bytes(&self.data), span.offset, opts).map_err(fail)?;
        v.set_no_prune(self.opts.no_prune);
        let s = v.session();
        if self.opts.client_tweens && !s.client_tweens {
            return Err("meta-schema: missing client_tweens grant".into());
        }
        if !self.opts.client_tweens && s.client_tweens {
            return Err("meta-schema: unrequested client_tweens grant".into());
        }
        if self.opts.loading_previews != s.loading_previews {
            return Err("meta-schema: loading_previews grant differs from request".into());
        }
        if self.live && self.opts.client_flipbooks != s.client_flipbooks {
            return Err("meta-schema: client_flipbooks grant differs from request".into());
        }
        let vp = &s.viewport;
        let size = vp.presentation_size.unwrap_or(vp.logical_size);
        let pres = [size[0].max(1) as u32, size[1].max(1) as u32];
        // G7g (receiver.gd `_adopt_presentation`): the receiver draws into its window. In the
        // session's own presentation it adopts the host's final transform bit for bit; in another
        // window (the presentation hazard) it computes the engine's canvas_items stretch for that
        // window; `ignore-presentation` keeps stretch disabled whatever the session says.
        let window = self.window.unwrap_or(pres);
        let canvas_items = vp.stretch.mode == "canvas_items" && !self.opts.ignore_presentation;
        let (global, oversampling) = if !canvas_items {
            (geom::IDENTITY, 1.0)
        } else if window == pres {
            let o = canvas_items_stretch(&vp.stretch, vp.logical_size, window).1;
            if size == vp.logical_size {
                (geom::IDENTITY, o)
            } else {
                (s.host_final_xform, o)
            }
        } else {
            canvas_items_stretch(&vp.stretch, vp.logical_size, window)
        };
        let mut typed = Vec::new();
        // receiver.gd checks only a session that declares its presentation (/6 and later).
        let declares = vp.presentation_size.is_some();
        if declares && window != pres {
            typed.push("presentation-mismatch");
        }
        // Compared as float32, the wire's own precision (receiver.gd).
        if declares
            && vp
                .font_oversampling
            .is_some_and(|declared| declared as f32 != oversampling as f32)
        {
            typed.push("oversampling-mismatch");
        }
        self.presentation = Presentation {
            window,
            target: window,
            oversampling,
            stretch_applied: canvas_items,
            declares,
            typed,
        };
        let mut viewport = Viewport {
            width: window[0],
            height: window[1],
            clear: s.clear_color,
            global_xform: global,
            cull_mask: vp.canvas_cull_mask as u32,
            format: if self.opts.format_rgba8 {
                Format::Rgba8
            } else {
                Format::Rgb10A2
            },
        };
        self.presentation_viewport = Some(viewport);
        self.presentation_overrides = (Vec::new(), Vec::new());
        self.transaction_pending = false;
        self.flipbook_picture = false;
        self.needed_flipbook_count = 0;
        if let Some(scale) = self.opts.backing {
            viewport = backing_viewport(viewport, scale);
            self.presentation.target = [viewport.width, viewport.height];
        }
        // A live executor sizes the canvas when it presents the new root target.
        // Keep the current bitmap visible until then.
        if self.executor.is_none() {
            if self.canvas.width() != viewport.width {
                self.canvas.set_width(viewport.width);
            }
            if self.canvas.height() != viewport.height {
                self.canvas.set_height(viewport.height);
            }
            self.executor = Some(if self.live {
                CanvasItemsExecutor::begin(self.canvas.clone(), self.opts.exec)?
            } else {
                CanvasItemsExecutor::new(self.canvas.clone(), self.opts.exec)?
            });
            self.draw_loss = Some(LossWatch::new(self.canvas.as_ref()));
        }
        let mut applier = Applier::new(viewport);
        applier.policy = self.opts.policy;
        applier.loading_placeholder = self.opts.loading_placeholder;
        applier.set_deferred_cover(true);
        applier.sabotage = self.opts.apply;
        applier.cover_walk = !self.opts.no_cover_walk;
        applier.set_cover_tiles(!self.opts.no_cover_tiles);
        applier.set_group_sink(!self.opts.no_group_sink);
        applier.viewports_enabled = !self.opts.no_viewports;
        set_max_texture_side(&mut applier, self.executor.as_ref());
        applier.ov_sabotage = self.opts.ov;
        applier.log_removed(self.log_removed);
        // Checked when it was set; an applier cannot refuse it.
        let _ = applier.set_hit_filters(&self.hit_filters.0, &self.hit_filters.1);
        applier.set_pick_order(self.pick_order);
        // J1: a link begun under the previous session's applier registers with this one.
        for (_, hash, _) in &self.linking {
            applier.mark_linking(*hash);
        }
        for (_, hash, _) in self.held.iter() {
            applier.mark_linking(*hash);
        }
        // PM3: GLES3 stores multimesh colours and custom data as half floats.
        applier.half_instances = s.engine.rendering_method == "gl_compatibility";
        // gpu_formats from this context's extensions,
        // minus the mask; the selection uses the stated list unless `ignore-format-mask`.
        let detected = self
            .executor
            .as_ref()
            .map(|e| e.gpu_families())
            .unwrap_or_default();
        let list = |fams: &[&str]| {
            if fams.is_empty() {
                "none".to_string()
            } else {
                fams.join(",")
            }
        };
        let stated: Vec<&str> = detected
            .iter()
            .copied()
            .filter(|f| !self.opts.gpu_format_mask.iter().any(|m| m == f))
            .collect();
        // G8kb: with the transcoder worker the default lists uastc (D3: after block, before
        // decoded); without it GSW never states an encoding it cannot transcode (Q3).
        let encodings = self.opts.texture_encodings.clone().unwrap_or_else(|| {
            if self.opts.transcoder {
                "block,uastc,decoded".to_string()
            } else {
                "block,decoded".to_string()
            }
        });
        let selection = if self.opts.ignore_format_mask {
            list(&detected)
        } else {
            list(&stated)
        };
        applier.delivery =
            render_stream_core::delivery::DeliveryPrefs::parse(&encodings, &selection)?;
        // `upgrade` is the phone default: a context
        // with neither BC family holds `decoded` at 4 B/px until a uastc variant appears, and
        // upgrading to its ASTC/ETC2 transcode trades one refetch for a quarter of the GPU memory.
        // Desktop contexts keep (a block variant, or the decoded copy, is already resident).
        let phone_class = !stated.iter().any(|f| *f == "bptc" || *f == "s3tc");
        applier.delivery.upgrade = self.opts.variant_policy.unwrap_or(phone_class);
        // G8kwh: WebGL's BC alignment rule. A BC `block` variant of a texture whose level 0 is not
        // 4-aligned is never chosen; GSW's transcoder applies the rule to its own target (G8kb's
        // webglFamilies), so such a texture's uastc variant stays.
        applier.delivery.bc_aligned_only = true;
        applier.delivery.transcoder_aligns = true;
        applier.delivery.max_texture_side = self.opts.max_texture_side;
        applier.stream_version = self.version;
        if let Some(old) = self.previous_applier.take() {
            let lost = self.draw_loss.as_ref().is_some_and(LossWatch::lost)
                || self
                    .executor
                    .as_ref()
                    .is_some_and(|x| x.context().is_context_lost());
            if lost {
                self.retired_textures.extend(old.into_session_texture_ids());
            } else {
                applier.inherit_session_residency(old);
            }
        }
        // A fresh applier will upload from the payload store during the first apply.
        if let Some(watch) = &self.draw_loss {
            watch.take_restored();
        }
        applier.list.texture_ops.splice(
            0..0,
            std::mem::take(&mut self.retired_textures)
                .into_iter()
                .map(|id| TextureOp::Free { id }),
        );
        self.delivery = DeliveryReport {
            texture_encodings: encodings,
            gpu_formats: list(&stated),
            gpu_formats_detected: list(&detected),
            gpu_format_mask: self.opts.gpu_format_mask.join(","),
            variant_policy: if applier.delivery.upgrade { "upgrade" } else { "keep" },
            variant_policy_default: self.opts.variant_policy.is_none(),
        };
        self.query.gen += 1;
        // render-stream/16: a fresh applier holds no surface pass; the old ones' GL objects go.
        if let Some(x) = self.executor.as_mut() {
            x.free_all_surfaces();
        }
        if let Some(o) = self.oracle.as_mut() { o.executor.free_all_surfaces(); }
        self.applier = Some(applier);
        self.viewport = Some(viewport);
        self.stats.stream = self.stream_index;
        self.validator = Some(v);
        self.pick_snapshot = PickSnapshotCache::default();
        self.accepted.push(0);
        self.stats.accepted_records = 1;
        self.sync_motion();
        Ok(())
    }

    /// Hands `motion_on` to the validator (with the presentation viewport's params) and to the
    /// dynamic mesh store; a fresh connection starts with no facts. Motion is measured in
    /// presentation pixels so the frame cap's idle thresholds do not depend on the backing scale.
    fn sync_motion(&mut self) {
        let params = match (self.motion_on, self.presentation_viewport.or(self.viewport)) {
            (true, Some(vp)) => Some(render_stream_core::motion::MotionParams {
                global: vp.global_xform,
                size: [vp.width as f32, vp.height as f32],
            }),
            _ => None,
        };
        if let Some(v) = self.validator.as_mut() {
            v.set_motion(params);
        }
        self.payloads.dynamic.measure = params.is_some();
        self.payloads.multimeshes.measure = params.is_some();
        self.motion = MotionFacts::default();
    }

    /// Step 2: decode, validate and resolve record `index`. Returns `ACCEPT_*`, or -1 (`error`).
    pub fn accept(&mut self, index: usize) -> i32 {
        let Some(span) = self.spans.get(index).copied() else {
            self.error = format!("no record {index}");
            return -1;
        };
        self.accept_bytes(
            false,
            span.offset,
            span.offset + span.byte_length,
            span.offset,
            index,
        )
    }

    /// Decode, validate and resolve one record held in `rx` (`live`) or `data` at `[a, b)`;
    /// `offset` is its place in the stream (messages only), `index` its record index.
    fn accept_bytes(&mut self, live: bool, a: usize, b: usize, offset: usize, index: usize) -> i32 {
        let Some(v) = self.validator.as_mut() else {
            self.error = "accept before start".into();
            return -1;
        };
        let bytes = if live {
            &self.rx[a..b]
        } else {
            &self.data[a..b]
        };
        let accepted = match v.accept(bytes, offset) {
            Ok(a) => a,
            Err(e) => {
                self.error = fail(e);
                return -1;
            }
        };
        if let Some(a) = self.applier.as_mut() {
            a.accept_loading_previews(v, accepted);
        }
        if let Some(Some(d)) = v.record_digests().last() {
            self.last_digest = d.0;
        }
        self.accepted.push(index);
        self.stats.accepted_records = self.accepted.len() as u32;
        match accepted {
            Accepted::Resource { hash } => {
                // Inline delivery: the validator verified the payload against its hash. W11c's
                // `evict-carried` sabotage drops it on arrival (it is still in C).
                if let Some(bytes) = v.inline_payload(&hash).filter(|_| !self.opts.evict_carried) {
                    if let Err(e) = self.payloads.provide(bytes, &hash, self.version, false) {
                        self.error = fail(e);
                        return -1;
                    }
                    self.note_quantized(&hash);
                }
                ACCEPT_RESOURCE
            }
            Accepted::End => ACCEPT_END,
            Accepted::ItemMeta => ACCEPT_ITEM_META,
            Accepted::Tween => ACCEPT_TWEEN,
            Accepted::Flipbook => ACCEPT_FLIPBOOK,
            Accepted::ResourceHint { .. } => ACCEPT_RESOURCE_HINT,
            Accepted::ResourceUnhint { .. } => ACCEPT_RESOURCE_UNHINT,
            Accepted::LoadingPreview { .. } => ACCEPT_LOADING_PREVIEW,
            Accepted::Transaction => {
                self.transaction_pending = true;
                if self.opts.client_tweens {
                    if let Some(r) = v.tween_record() {
                        self.tween_records.push(r.clone());
                    }
                    self.tween_picture = true;
                }
                self.last_tx_record = self.accepted.len() - 1;
                let st = v.state();
                self.stats.seq = st.seq as u32;
                self.stats.frame = st.frame as u32;
                self.stats.encoding = u32::from(st.encoding.as_str() != "full");
                let Some(a) = self.applier.as_mut() else {
                    self.error = "accept before start".into();
                    return -1;
                };
                if self.version >= 11 {
                    // W11c: the transaction's dynamic bodies replace their surfaces' geometry in
                    // place (by mesh id, no store entry and no hash), while the record is in hand.
                    // W13c: at /13 the validator's block ranges index the reconstructed /12
                    // record (`record_view`), not the predicted one it was given.
                    let rec = v.record_view(bytes);
                    let t = prof::start();
                    let ingested = if self.opts.stale_dynamic_rx {
                        // Sabotage: a body whose surface already holds one of the same shape is
                        // ignored (the surface keeps drawing its first pose).
                        let held = &self.payloads.dynamic;
                        let keep: Vec<_> = v
                            .dynamic_bodies()
                            .iter()
                            .filter(|b| {
                                let old = held
                                    .get(b.mesh)
                                    .and_then(|m| m.surfaces.get(b.surface as usize))
                                    .and_then(|g| g.as_ref());
                                let new = st
                                    .meshes
                                    .get(&b.mesh)
                                    .and_then(|m| m.surfaces.get(b.surface as usize));
                                !matches!((old, new), (Some(g), Some(n))
                                    if g.layout.vertex_count as i64 == n.vertex_count
                                        && g.layout.index_count as i64 == n.index_count
                                        && g.layout.format == n.format)
                            })
                            .copied()
                            .collect();
                        self.payloads.dynamic.ingest(st, &keep, rec)
                    } else {
                        self.payloads.dynamic.ingest(st, v.dynamic_bodies(), rec)
                    };
                    // PM6b: the transaction's emits. gl_compatibility's particles_emit is a no-op
                    // (render-stream-12.md "As built (PM6a)" rule 10), so GSW's simulation consumes
                    // them as one: counted, not simulated.
                    let emits = v.particle_emits().len() as u64;
                    if self.opts.ignore_particle_emits {
                        self.payloads.particles.emits_dropped += emits;
                    } else {
                        self.payloads.particles.emits_total += emits;
                    }
                    // PM3: the transaction's multimesh buffers, by multimesh id, likewise. The
                    // motion measure reads this transaction's buffers only.
                    self.payloads.multimeshes.recycle_moved();
                    if !self.payloads.multimeshes.is_empty() || !v.multimesh_buffers().is_empty() {
                        self.payloads
                            .multimeshes
                            .ingest(st, v.multimesh_buffers(), rec);
                    }
                    prof::add(prof::PAYLOAD_DECODE, t);
                    if let Err(e) = ingested {
                        self.error = fail(e);
                        return -1;
                    }
                    // W11c: hashes that left C ∪ names(S_n) leave the store now, unless the
                    // displayed state still draws from them (then after the apply).
                    if !self.opts.ignore_released {
                        self.retention.note(v);
                        let shown = &*a;
                        let held = &self.held;
                        self.retention
                            .sweep(v, &mut self.payloads, || {
                                let mut referenced = shown.referenced_payload_hashes();
                                held.protect_payloads(&mut referenced);
                                referenced
                            });
                    }
                }
                // A deferred payload the newest state names no longer is waited for by nothing:
                // it leaves the set (a client's failed or obsolete download never holds it).
                if self.version >= 11 && a.deferred_len() > 0 {
                    a.prune_deferred(|h| v.names_contains(h));
                }
                if self.motion_on {
                    // The undo log's facts, plus what the receiver measures of what it just took
                    // in (dynamic bodies, multimesh buffers, static geometry swapped in place).
                    // No facts (measuring started at this very commit) count as a full change:
                    // never idle by default.
                    let mut m = v.motion().copied().unwrap_or(render_stream_core::motion::TxMotion {
                        changes: render_stream_core::motion::Change::FULL,
                        ..Default::default()
                    });
                    if let Some(p) = v.motion_params() {
                        render_stream_core::motion::ingested(&mut m, p, v, &self.payloads);
                    }
                    self.motion = MotionFacts {
                        seq: st.seq as u32,
                        changes: m.changes,
                        max_px: m.max_px,
                        color_step: m.color_step,
                        anim_px: m.anim_px,
                        anim_color: m.anim_color,
                    };
                }
                a.prepare(st, v.delta());
                if v.session().client_flipbooks {
                    a.prepare_flipbooks(st, v.flipbook_begins());
                    self.flipbook_picture = true;
                }
                self.compute_needed()
            }
        }
    }

    /// The accepted transaction's needed set (after `Applier::prepare`): `ACCEPT_TRANSACTION`
    /// when nothing is missing, else `ACCEPT_NEEDS_PAYLOADS` with `needed_*` filled.
    fn compute_needed(&mut self) -> i32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            self.error = "accept before start".into();
            return -1;
        };
        let t = prof::start();
        let st = v.state();
        a.needed(st, v.delta(), &self.payloads, &mut self.needed);
        let maps: HashSet<Hash> = if self.payloads.opacity_maps_enabled() && !self.needed.is_empty() {
            st.textures.values().flat_map(|t| t.variants.iter()
                .filter_map(|v| v.opacity.map(|(h, _)| h))).collect()
        } else { HashSet::new() };
        if !maps.is_empty() {
            // An optional map dropped while disabled can remain carried and cannot be fetched.
            self.needed.retain(|h| !maps.contains(h) || v.check_fetch(h).is_ok());
        }
        if v.session().client_flipbooks {
            let required = self.needed.len();
            a.append_flipbook_payloads(st, &self.payloads, &mut self.needed);
            self.needed_flipbook_count = self.needed.len() - required;
        }
        self.provide_cursor = 0;
        self.stats.needed = self.needed.len() as u32;
        if self.needed.is_empty() {
            if !maps.is_empty() {
                self.needed_bytes.clear();
                self.needed_kinds.clear();
            }
            prof::add(prof::NEEDED, t);
            return ACCEPT_TRANSACTION;
        }
        self.needed_bytes.clear();
        self.needed_kinds.clear();
        let mesh: HashSet<Hash> = st
            .meshes
            .values()
            .flat_map(|m| m.surfaces.iter().filter_map(|s| s.hash))
            .collect();
        let shader: HashSet<Hash> = st.shaders.values().filter_map(|s| s.hash).collect();
        let ktx2 = uastc_hashes(st);
        for h in &self.needed {
            self.needed_bytes.extend_from_slice(&h.0);
            self.needed_kinds.push(if maps.contains(h) {
                4
            } else if shader.contains(h) {
                2
            } else if mesh.contains(h) {
                1
            } else if ktx2.contains(h) {
                3
            } else {
                0
            });
        }
        prof::add(prof::NEEDED, t);
        ACCEPT_NEEDS_PAYLOADS
    }

    // ------------------------------------------------------------------------ G7l: live mode

    /// Live step 1 (Q14c): room for one WebSocket message of `len` bytes, which the caller copies
    /// in once through a view of the returned pointer (taken after this call: it may grow memory).
    pub fn rx(&mut self, len: usize) -> *mut u8 {
        if self.rx.len() < len {
            self.rx.resize(len, 0);
        }
        self.rx.as_mut_ptr()
    }

    /// REC1: the receive buffer's current pointer, without resizing (after `decode_rx` grew it,
    /// `rx()`'s earlier pointer is stale).
    pub fn rx_ptr(&self) -> *const u8 {
        self.rx.as_ptr()
    }

    /// A connection's first message, `len` bytes in `rx`: the magic of `version` (7, or G8g's 8:
    /// render-stream/8's live transport is /7's with /8's tables) followed by exactly the session
    /// record (render-stream-2.md "Live transport"). Starts the session as `start` does.
    /// 0, or -1 (`error`: `bad-magic`, `truncated`, `live-framing`, or the session's own codes).
    pub fn live_session(&mut self, len: usize, version: u8) -> i32 {
        self.live = true;
        // G8kp: a receiver that offered render-stream.9 (RS_RECEIVER_PROTOCOL=9, `live_protocol`
        // in the options) speaks /9 only, CG1: one that offered render-stream.10 /10 only; G8g: 7
        // or 8 otherwise (the page passes the version it offered).
        // W11c: one that offered render-stream.11 /11 only.
        // PM5: one that offered render-stream.12 /12 only.
        let ok = match self.opts.live_protocol {
            0 => version == 7 || version == 8,
            p => version == p,
        };
        if !ok {
            self.error = format!(
                "live-version: render-stream/{version} (options live_protocol {}) has no live transport here",
                if self.opts.live_protocol == 0 { 7 } else { self.opts.live_protocol }
            );
            return -1;
        }
        let msg = &self.rx[..len];
        if wire::version_of_magic(msg) != Some(version) {
            self.error = format!(
                "bad-magic: expected {}, got {}",
                wire::hex(&wire::magic(version)),
                wire::hex(&msg[..len.min(wire::MAGIC_LEN)])
            );
            return -1;
        }
        let spans = match wire::split_records(msg, version) {
            Ok(s) => s,
            Err(e) => {
                self.error = fail(e);
                return -1;
            }
        };
        if spans.len() != 1 {
            self.error = format!(
                "live-framing: the first message holds {} records, expected exactly the session",
                spans.len()
            );
            return -1;
        }
        self.data = msg.to_vec();
        self.spans = spans;
        self.version = version;
        self.rx_offset = len;
        self.start()
    }

    /// Every later message, `len` bytes in `rx`: exactly one record, accepted as `accept` does
    /// (resource, transaction or end). Returns `ACCEPT_*`, or -1 (`error`; `live-framing` when the
    /// message is not exactly one record, after the record itself was accepted, as natively).
    pub fn live_accept(&mut self, len: usize) -> i32 {
        let offset = self.rx_offset;
        if len < 4 {
            self.error = format!(
                "truncated: record_len prefix at offset {offset} runs past the end of the input"
            );
            return -1;
        }
        let byte_length = 4 + wire::le_u32(&self.rx, 0) as usize;
        if byte_length > len {
            self.error = format!(
                "truncated: record at offset {offset} declares {byte_length} bytes but only {len} remain"
            );
            return -1;
        }
        // A lost transaction can name a preview hash absent from the last accepted state.
        // Previews are advisory, so discard them until the recovery full restores the names.
        if self.version >= 21
            && self.validator.as_ref().is_some_and(|v| {
                v.session().loading_previews.is_some() && (v.skipping() || self.predict_await_full)
            })
            && self.rx.get(8..byte_length).is_some_and(|m| m.starts_with(b"{\"type\":\"loading_preview\""))
        {
            if byte_length != len {
                self.error = format!(
                    "live-framing: a message of {len} bytes holds a {byte_length}-byte record; every message after the first is exactly one record"
                );
                return -1;
            }
            self.rx_offset += len;
            return ACCEPT_HELD;
        }
        // W13c: while a `predict-check` resync awaits its full transaction, patches are dropped.
        if self.predict_await_full {
            match peek_transaction(&self.rx[..byte_length]) {
                Some((_, false)) => {
                    self.predict_dropped += 1;
                    // TAG1: an item_meta record before this patch described it.
                    if let Some(v) = self.validator.as_mut() {
                        v.discard_item_meta_pending();
                    }
                    return ACCEPT_HELD;
                }
                Some((_, true)) => self.predict_await_full = false,
                None => {}
            }
        }
        let index = self.accepted.len();
        let code = self.accept_bytes(true, 0, byte_length, offset, index);
        if code < 0 {
            // W13c (render-stream-13.md "Decoding and check order"): a /13 transaction whose
            // reconstructed blocks miss `predict_check` (W13r: or whose zero runs fail) applied
            // nothing; the caller resyncs it with reason `coding`, and the patches before the
            // full are dropped here.
            let err = self.error.split(':').next().unwrap_or("");
            if self.version >= 13 && render_stream_core::predict::is_coding_error(err) {
                self.predict_await_full = true;
                self.predict_failures += 1;
            }
            return code;
        }
        self.rx_offset += len;
        if byte_length != len {
            self.error = format!(
                "live-framing: a message of {len} bytes holds a {byte_length}-byte record; every message after the first is exactly one record"
            );
            return -1;
        }
        code
    }

    /// The last accepted transaction's host capture time, when the session grants tweens.
    pub fn transaction_time_us(&self) -> Option<f64> {
        self.validator
            .as_ref()
            .and_then(Validator::tween_time)
            .map(|time| time as f64)
    }

    /// The last accepted record's SHA-256 (live mode digests inline): 32 bytes, zeros under
    /// `"digest":"none"`.
    pub fn last_digest_ptr(&self) -> *const u8 {
        self.last_digest.as_ptr()
    }

    /// GTS (rs-core `Validator::transport_skip`, render-stream-11.md "As built (W11d)" 1): the
    /// live coding skipped transactions (a `coding` resync, W11t), so the next one is the full
    /// transaction the resync forces, at a later seq than the last accepted + 1. The validator
    /// then accepts the seq jump and prunes C to names(S) after that full.
    pub fn transport_skip(&mut self) {
        // A resync ends old playback before accepting its new full and announcements.
        self.tween_records.clear();
        self.tween_picture = false;
        self.flipbook_picture = false;
        if let Some(a) = self.applier.as_mut() {
            a.reset_tweens_for_resync();
            a.reset_flipbooks_for_resync();
        }
        if let Some(v) = self.validator.as_mut() {
            v.transport_skip();
        }
    }

    /// A resync (`RS_RECEIVER_RESYNC`) skipped transactions the applier never saw, and the
    /// applier is delta-driven, so the full transaction that ends it is applied by a fresh
    /// applier that walks the whole resolved state, as the native receiver's reconcile does.
    /// Payloads stay (content-addressed). Returns `ACCEPT_TRANSACTION` or `ACCEPT_NEEDS_PAYLOADS`.
    pub fn live_rebuild(&mut self) -> i32 {
        self.transaction_pending = true;
        let (Some(v), Some(viewport)) = (self.validator.as_ref(), self.viewport) else {
            self.error = "live_rebuild before start".into();
            return -1;
        };
        let mut applier = Applier::new(viewport);
        applier.policy = self.opts.policy;
        applier.loading_placeholder = self.opts.loading_placeholder;
        applier.set_deferred_cover(true);
        applier.sabotage = self.opts.apply;
        applier.cover_walk = !self.opts.no_cover_walk;
        applier.set_cover_tiles(!self.opts.no_cover_tiles);
        applier.set_group_sink(!self.opts.no_group_sink);
        applier.viewports_enabled = !self.opts.no_viewports;
        set_max_texture_side(&mut applier, self.executor.as_ref());
        applier.half_instances = v.session().engine.rendering_method == "gl_compatibility";
        // GRH: the executor still holds the GPU textures; the fresh applier reconciles against
        // them instead of uploading all of them again. The old applier's other state goes first.
        if let Some(mut old) = self.applier.take() {
            // The override table, removed-id log and frozen display survive supersession.
            applier.inherit_overrides(&mut old);
            applier.inherit_loading_previews(&mut old, v);
            // Supersession folds accepted records in call order and preserves the timeline.
            // transport_skip already reset playback and frozen poses for a coding resync.
            applier.tweens = std::mem::take(&mut old.tweens);
            applier.inherit_flipbooks(&mut old);
            if !self.opts.rebuild_reupload {
                applier.inherit_residency(old);
            } else {
                // Re-uploading residency must still flush the old queue: the executor keeps
                // its textures, including ones a pending Free or Size has yet to update.
                applier.inherit_pending_texture_ops(&mut old);
            }
        }
        applier.delivery.max_texture_side = self.opts.max_texture_side;
        // J1: a link still settling registers with this applier when it does.
        for (_, hash, _) in &self.linking {
            applier.mark_linking(*hash);
        }
        for (_, hash, _) in self.held.iter() {
            applier.mark_linking(*hash);
        }
        applier.prepare(v.state(), v.delta());
        if v.session().client_flipbooks {
            applier.prepare_flipbooks(v.state(), v.flipbook_begins());
        }
        self.query.gen += 1;
        // render-stream/16: a fresh applier holds no surface pass; the old ones' GL objects go.
        if let Some(x) = self.executor.as_mut() {
            x.free_all_surfaces();
        }
        self.applier = Some(applier);
        self.compute_needed()
    }

    /// RS_RECEIVER_RECONNECT's dispose evidence (off the frame path), in the native receiver's
    /// RID terms with the applier's retained objects as the RIDs (items, non-root canvases,
    /// resident textures, meshes, shaders and materials): `{"created":..,"freed_by_apply":..,
    /// "owned":..}` over this connection, `created` and `freed_by_apply` summed from its applied
    /// transactions' counters and `owned` counted from the applier's own tables.
    pub fn dispose_json(&self) -> String {
        let (mut created, mut freed) = (0u64, 0u64);
        for e in self
            .evidence
            .iter()
            .filter(|e| e.stream == self.stream_index)
        {
            let (c, f) = tx_dispose_counts(e);
            created += c;
            freed += f;
        }
        if self.summary_dispose.0 == self.stream_index {
            created += self.summary_dispose.1;
            freed += self.summary_dispose.2;
        }
        let owned = self
            .applier
            .as_ref()
            .map(|a| a.retained())
            .unwrap_or_default();
        format!(
            "{{\"created\":{created},\"freed_by_apply\":{freed},\"owned\":{},\"items\":{},\"canvases\":{},\"textures\":{},\"meshes\":{},\"shaders\":{},\"materials\":{}}}",
            owned.iter().sum::<usize>(),
            owned[0],
            owned[1],
            owned[2],
            owned[3],
            owned[4],
            owned[5]
        )
    }

    /// Drop the connection's session while keeping the GL context and the displayed frame.
    /// With `keep_payloads`, the next session reconciles against the verified payloads and GPU
    /// textures. A cold reset retires those textures at the next draw.
    pub fn live_reset(&mut self, keep_payloads: bool) -> i32 {
        self.tween_records.clear();
        self.tween_picture = false;
        self.flipbook_picture = false;
        self.needed_flipbook_count = 0;
        self.validator = None;
        self.pick_snapshot = PickSnapshotCache::default();
        self.query.gen += 1;
        let outgoing = self.applier.take();
        if self.executor.is_some() {
            if let Some(outgoing) = outgoing {
                self.previous_applier = Some(outgoing);
            }
            if !keep_payloads {
                if let Some(old) = self.previous_applier.take() {
                    self.retired_textures.extend(old.into_session_texture_ids());
                }
            }
        }
        self.window = None;
        self.viewport = None;
        self.presentation_viewport = None;
        self.presentation_overrides = (Vec::new(), Vec::new());
        self.transaction_pending = false;
        if !keep_payloads {
            self.opacity_resolve.clear();
            self.payloads.clear();
        }
        // W11c: dynamic geometry is keyed by the old session's mesh ids, and the retention queue
        // by its states: neither survives a new session (its first full carries every body).
        self.payloads.dynamic.clear();
        self.retention.clear();
        self.stage.clear();
        self.streams.clear();
        self.ktx2_verified.clear();
        self.upload_fallback.clear();
        self.needed.clear();
        self.provide_cursor = 0;
        self.accepted.clear();
        self.digested = 0;
        self.first_tx = true;
        self.prev_unsupported.clear();
        self.pending.clear();
        self.held.clear();
        self.spans.clear();
        self.data.clear();
        self.rx_offset = 0;
        self.predict_await_full = false;
        self.stream_index += 1;
        self.stats = Stats {
            stream: self.stream_index,
            ..Stats::default()
        };
        0
    }

    /// The payload hashes held in memory, sorted hex, comma-separated (`live.reconnect`'s
    /// `memory_hashes`).
    pub fn memory_hashes(&self) -> String {
        let mut out: Vec<String> = self
            .payloads
            .textures
            .keys()
            .chain(self.payloads.meshes.keys())
            .chain(self.payloads.shaders.keys())
            .map(|h| h.to_hex())
            .collect();
        out.sort();
        out.join(",")
    }

    pub fn needed_count(&self) -> u32 {
        self.needed.len() as u32
    }

    pub fn needed_ptr(&self) -> *const u8 {
        self.needed_bytes.as_ptr()
    }

    /// One byte per needed hash: 0 a texture (GRT1, `.grt`), 1 a mesh surface (GRM1, `.grm`),
    /// 2 shader code (GRP1, `.grp`), 3 KTX2 (`.ktx2`), 4 opacity map (GOM1, `.gom1`).
    pub fn needed_kinds_ptr(&self) -> *const u8 {
        self.needed_kinds.as_ptr()
    }

    /// Trailing needed hashes used only by flip-book frames can be deferred immediately.
    pub fn needed_flipbook_count(&self) -> usize {
        self.needed_flipbook_count
    }

    /// Enable GOM1 proofs and fetch map bodies. Enabled by default with a transcoder.
    pub fn set_opacity_maps(&mut self, on: bool) {
        self.payloads.set_opacity_maps(on);
    }

    pub fn opacity_maps_json(&self) -> String {
        format!("{{\"enabled\":{},\"missing\":{},\"mismatched\":{}}}",
            self.payloads.opacity_maps_enabled(), self.payloads.opacity_map_missing,
            self.payloads.opacity_map_mismatched)
    }

    /// Enable CPU pixel release only for sessions able to restore bodies over HTTP.
    pub fn set_release_uploaded(&mut self, on: bool) {
        self.release_uploaded = on;
    }

    /// Resolve one bounded slice and release completed uploaded textures. A lost context
    /// leaves pixels intact until its restore draw has uploaded them again.
    pub fn release_step(&mut self, budget_px: u32) -> i32 {
        let Some(a) = self.applier.as_ref() else {
            self.error = "release_step before start".into();
            return -1;
        };
        if !self.executor.as_mut().is_some_and(|x| x.context_state() == ContextState::Ready) {
            return self.opacity_resolve.len() as i32;
        }
        let t = prof::start();
        let pending = drain_releases(
            &mut self.opacity_resolve,
            &mut self.payloads,
            a,
            self.validator.as_ref().map(Validator::state),
            self.release_uploaded,
            u64::from(budget_px),
        );
        prof::add(prof::RELEASE_STEP, t);
        pending as i32
    }

    fn shrink_payload_buf(&mut self) {
        const PAYLOAD_BUF_KEEP_BYTES: usize = 1 << 20;
        if self.payload_buf.capacity() > PAYLOAD_BUF_KEEP_BYTES {
            self.payload_buf = Vec::new();
        }
    }

    /// Reserve room for the next needed payload; the caller writes it through a view.
    pub fn alloc_payload(&mut self, len: usize) -> *mut u8 {
        if self.payload_buf.len() < len {
            self.payload_buf.resize(len, 0);
        }
        self.payload_buf.as_mut_ptr()
    }

    /// Verify (SHA-256 against the next needed hash) and ingest the payload just written.
    pub fn provide(&mut self, len: usize) -> i32 {
        let result = (|| {
            let Some(hash) = self.needed.get(self.provide_cursor).copied() else {
                self.error = "provide: nothing is needed".into();
                return -1;
            };
            let bytes = &self.payload_buf[..len];
            match self
                .payloads
                .provide(bytes, &hash, self.version, !self.opts.skip_payload_hash)
            {
                Ok(()) => {
                    self.note_quantized(&hash);
                    self.provide_cursor += 1;
                    self.totals.provided += 1;
                    self.totals.provided_bytes += len as u64;
                    self.verify.provided_in_frame += 1;
                    if self.opts.skip_payload_hash {
                        self.verify.unverified_used += 1;
                    }
                    0
                }
                Err(e) => {
                    self.error = fail(e);
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// G7o2: verify (SHA-256 against `hash_hex`, the needed hash the payload was fetched for) and
    /// decode the payload just written through `alloc_payload`, when it arrives (a fetch
    /// completion, between frames) rather than inside the frame that applies it. A mismatch is
    /// refused here (`resource-hash`, nothing staged), so the transaction can never use it.
    pub fn stage_payload(&mut self, len: usize, hash_hex: &str) -> i32 {
        let result = (|| {
            let Some(hash) = Hash::from_hex(hash_hex) else {
                self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
                return -1;
            };
            let bytes = &self.payload_buf[..len];
            if !self.payloads.opacity_maps_enabled()
                && render_stream_core::payload::payload_kind(bytes, self.version)
                    == render_stream_core::payload::PayloadKind::OpacityMap {
                return 0;
            }
            let result = if self.prefix_memo_on && self.ff_no_execute && !self.opts.skip_payload_hash {
                self.prefix_memo.stage(&mut self.stage, bytes, &hash, self.version)
            } else {
                self.stage.stage(bytes, &hash, self.version, !self.opts.skip_payload_hash)
            };
            match result {
                Ok(()) => {
                    self.stage.mark_refetchable(&hash);
                    self.verify.staged += 1;
                    0
                }
                Err(e) => {
                    self.verify.refused += 1;
                    self.error = fail(e);
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// Begin staging the payload fetched for `hash_hex` as it arrives, in pieces (a fetch
    /// body's chunks), instead of whole through `alloc_payload` and `stage_payload`. `size_hint`
    /// (the response's `Content-Length`, 0 when unknown) only sizes the buffer reserved for it,
    /// with no zero fill; a longer body grows it. Returns the stream's id (> 0), or -1 (`error`).
    /// Each piece: `stream_chunk_ptr`, a write through a view taken after that call (it may grow
    /// the memory), `stream_commit` (hashes it). Then `stream_finish`, or `stream_abort`.
    pub fn stream_begin(&mut self, hash_hex: &str, size_hint: usize) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        self.next_stream = if self.next_stream >= i32::MAX as u32 {
            1
        } else {
            self.next_stream + 1
        };
        let id = self.next_stream;
        self.streams.insert(
            id,
            PayloadStream::new(hash, self.version, !self.opts.skip_payload_hash, size_hint),
        );
        id as i32
    }

    /// A worker-owned body, hashed before transferring exclusive ownership to the caller.
    /// Its chunks must be exactly those bytes. The digest is checked against the main thread's
    /// requested hash at finish, through the same refusal and staging counters as a wasm hash.
    /// The `skip-payload-hash` sabotage takes the plain stream path and ignores the digest.
    pub fn stream_begin_hashed(&mut self, hash_hex: &str, digest_hex: &str, size_hint: usize) -> i32 {
        if self.opts.skip_payload_hash {
            return self.stream_begin(hash_hex, size_hint);
        }
        let Some(digest) = Hash::from_hex(digest_hex) else {
            self.error = "resource-hash: worker digest is not a sha256 hex name".into();
            self.verify.refused += 1;
            return -1;
        };
        let id = self.stream_begin(hash_hex, 0);
        if id > 0 {
            let hash = *self.streams[&(id as u32)].expected();
            self.streams.insert(id as u32,
                PayloadStream::with_digest(hash, self.version, digest, size_hint));
        }
        id
    }

    /// Room for the next `len` bytes of stream `id`, written by the caller through a view of
    /// the memory taken after this call. 0 when `id` is not open (aborted, or a reset dropped it).
    pub fn stream_chunk_ptr(&mut self, id: u32, len: usize) -> *mut u8 {
        match self.streams.get_mut(&id) {
            Some(s) => s.spare(len),
            None => std::ptr::null_mut(),
        }
    }

    /// The `len` bytes just written at `stream_chunk_ptr(id, n)` (`len <= n`) are the stream's
    /// next piece: hashed now. -1 when `id` is not open.
    pub fn stream_commit(&mut self, id: u32, len: usize) -> i32 {
        let Some(s) = self.streams.get_mut(&id) else {
            self.error = format!("resource-unavailable: payload stream {id} is not open");
            return -1;
        };
        // SAFETY: the caller wrote these `len` bytes at the spare capacity `stream_chunk_ptr`
        // returned (the ABI's contract), and wasm linear memory has no uninitialized bytes.
        unsafe { s.commit(len) };
        0
    }

    /// Stream `id` is complete: its SHA-256 (hashed piece by piece) checked against the hash it
    /// began for, and the payload decoded and staged, exactly as `stage_payload` stages the same
    /// bytes (and refuses them: `resource-hash`, nothing staged). An unmipmapped RGBA8 texture keeps
    /// the stream's buffer as its pixels. The buffer is freed either way.
    pub fn stream_finish(&mut self, id: u32) -> i32 {
        let Some(s) = self.streams.remove(&id) else {
            self.error = format!("resource-unavailable: payload stream {id} is not open");
            return -1;
        };
        if !self.payloads.opacity_maps_enabled() && s.is_opacity_map() { return 0; }
        let hash = *s.expected();
        match self.stage.stage_stream(s) {
            Ok(()) => {
                self.stage.mark_refetchable(&hash);
                self.verify.staged += 1;
                0
            }
            Err(e) => {
                self.verify.refused += 1;
                self.error = fail(e);
                -1
            }
        }
    }

    /// Drop stream `id` and free its buffer (a failed, aborted or superseded fetch).
    pub fn stream_abort(&mut self, id: u32) {
        self.streams.remove(&id);
    }

    /// The payload streams open now (the shell's leak check).
    pub fn stream_count(&self) -> u32 {
        self.streams.len() as u32
    }

    /// Diagnostic kind and decoded residency bytes for a staged payload.
    pub fn staged_info(&self, hash_hex: &str) -> String {
        let (kind, bytes) = Hash::from_hex(hash_hex)
            .map_or(("other", 0), |h| self.stage.info(&h));
        format!("{kind},{bytes}")
    }

    /// Whether `hash_hex` is staged (verified, not yet provided).
    pub fn is_staged(&self, hash_hex: &str) -> bool {
        Hash::from_hex(hash_hex).is_some_and(|h| self.stage.has(&h))
    }

    /// G8kb: whether `hash_hex` names a KTX2 payload (a `uastc` variant of a texture of the
    /// accepted state): the shell transcodes it (`stage_ktx2`, the worker, `stage_transcoded`)
    /// instead of staging it with `stage_payload`.
    pub fn is_ktx2(&self, hash_hex: &str) -> bool {
        let (Some(h), Some(v)) = (Hash::from_hex(hash_hex), self.validator.as_ref()) else {
            return false;
        };
        uastc_hashes(v.state()).contains(&h)
    }

    /// Whether a context-restore hash identifies a resident UASTC texture.
    pub fn is_restore_ktx2(&self, hash_hex: &str) -> bool {
        Hash::from_hex(hash_hex).is_some_and(|hash| self.restore_ktx2_shape(hash).is_some())
    }

    /// Verify a refetched KTX2 against the source used by the resident upload.
    pub fn stage_restore_ktx2(&mut self, len: usize, hash_hex: &str) -> i32 {
        self.stage_ktx2_with(len, hash_hex, true)
    }

    /// step 1 of a KTX2 payload's arrival. Verify the
    /// bytes just written through `alloc_payload` (SHA-256 against `hash_hex`, then rs-core's KTX2
    /// header and shape checks against the entry listing it) before the shell posts them to its
    /// transcoder worker; nothing is staged yet. A mismatch is refused here (`resource-hash`), as
    /// `stage_payload` refuses one, so a perturbed KTX2 is never transcoded.
    pub fn stage_ktx2(&mut self, len: usize, hash_hex: &str) -> i32 {
        self.stage_ktx2_with(len, hash_hex, false)
    }

    fn restore_ktx2_shape(&self, hash: Hash) -> Option<(i64, i64, bool)> {
        self.applier.as_ref()?.restore_ktx2_shape(hash)
    }

    fn stage_ktx2_with(&mut self, len: usize, hash_hex: &str, restore: bool) -> i32 {
        let result = (|| {
            let Some(hash) = Hash::from_hex(hash_hex) else {
                self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
                return -1;
            };
            let shape = if restore {
                self.restore_ktx2_shape(hash)
            } else {
                self.validator.as_ref().and_then(|v| {
                    v.state().textures.values().find_map(|t| {
                        t.variants
                            .iter()
                            .any(|x| x.hash == hash && x.encoding == VariantEncoding::Uastc)
                            .then_some((t.width, t.height, t.mipmaps))
                    })
                })
            };
            let Some((w, h, mips)) = shape else {
                self.verify.refused += 1;
                let source = if restore {
                    "resident textures"
                } else {
                    "accepted state"
                };
                self.error =
                    format!("resource-payload: {hash_hex} is not a uastc variant of the {source}");
                return -1;
            };
            let verify = !self.opts.skip_payload_hash;
            match render_stream_core::apply::payloads::verify_ktx2(
                &self.payload_buf[..len],
                &hash,
                verify,
                w,
                h,
                mips,
            ) {
                Ok(()) => {
                    self.ktx2_verified
                        .insert((hash, restore), (w as u32, h as u32, mips, len, verify));
                    0
                }
                Err(e) => {
                    self.verify.refused += 1;
                    self.error = fail(e);
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// G8kb: step 3 of a KTX2 payload's arrival. Stage the worker's transcode of `hash_hex` (every
    /// level, level 0 first, just written through `alloc_payload`) as `format`, an Image.Format
    /// name (a block format this context uploads, or `RGBA8`). Only a KTX2 `stage_ktx2` verified
    /// may be staged; `provide_staged` then moves it to the store like any staged payload.
    pub fn stage_transcoded(&mut self, len: usize, hash_hex: &str, format: &str) -> i32 {
        self.stage_transcoded_with(len, hash_hex, format, TranscodeArrival::Replay)
    }

    /// Stage a transcode whose source KTX2 can be fetched again by its hash.
    pub fn stage_http_transcoded(&mut self, len: usize, hash_hex: &str, format: &str) -> i32 {
        self.stage_transcoded_with(len, hash_hex, format, TranscodeArrival::Http)
    }

    /// Restore a verified KTX2 into the store. A transaction can be fetching the same hash, so
    /// leave its staged body available for `provide_staged`.
    pub fn stage_restore_transcoded(&mut self, len: usize, hash_hex: &str, format: &str) -> i32 {
        self.stage_transcoded_with(len, hash_hex, format, TranscodeArrival::Restore)
    }

    fn stage_transcoded_with(
        &mut self,
        len: usize,
        hash_hex: &str,
        format: &str,
        arrival: TranscodeArrival,
    ) -> i32 {
        let restore = arrival == TranscodeArrival::Restore;
        let result = (|| {
            let Some(hash) = Hash::from_hex(hash_hex) else {
                self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
                return -1;
            };
            let Some((w, h, mips, ktx2_len, verified)) =
                self.ktx2_verified.remove(&(hash, restore))
            else {
                self.error = format!(
                    "resource-unverified: KTX2 {hash_hex} was transcoded without being verified"
                );
                return -1;
            };
            match render_stream_core::apply::payloads::texture_transcoded(
                format,
                w,
                h,
                mips,
                &self.payload_buf[..len],
            ) {
                Ok(mut px) => {
                    px.refetchable = arrival != TranscodeArrival::Replay;
                    let decoded = Decoded::Texture(px);
                    if restore {
                        self.insert_restored(hash, decoded, ktx2_len);
                    } else {
                        self.stage.put(hash, decoded, ktx2_len, verified);
                    }
                    self.verify.staged += 1;
                    0
                }
                Err(e) => {
                    self.error = format!("delivery-transcode-failed: {e}");
                    -1
                }
            }
        })();
        self.shrink_payload_buf();
        result
    }

    /// the transcode of KTX2
    /// `hash_hex` failed (`delivery-transcode-failed`). The variant is refused for the session, so
    /// D3 falls through to the entry's next choice (at worst `decoded`, always servable), and the
    /// needed set is recomputed for the transaction being fetched: the shell re-reads it and
    /// fetches what is neither held nor staged. Returns `accept`'s code (`ACCEPT_TRANSACTION`
    /// when nothing more is needed), or -1 before a session.
    pub fn transcode_failed(&mut self, hash_hex: &str) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        self.ktx2_verified.remove(&(hash, false));
        let Some(a) = self.applier.as_mut() else {
            self.error = "transcode_failed before start".into();
            return -1;
        };
        a.delivery.refuse(hash);
        self.compute_needed()
    }

    /// Refuse a failed transcode for this session. Replace it in deferred work using the
    /// currently accepted texture entries, and return missing replacement hashes as consecutive
    /// 64-character hex names. A replacement already in the store is picked up by the next apply
    /// or revisit. The remainder of a pending transaction's provide order is preserved.
    pub fn transcode_failed_current(
        &mut self,
        hash_hex: &str,
    ) -> Result<String, wasm_bindgen::JsError> {
        let hash = Hash::from_hex(hash_hex)
            .ok_or_else(|| wasm_bindgen::JsError::new("transcode_failed_current: bad hash"))?;
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return Err(wasm_bindgen::JsError::new(
                "transcode_failed_current before start",
            ));
        };
        self.ktx2_verified.remove(&(hash, false));
        let replacements = a.refuse_transcode(v.state(), hash);
        self.remove_needed(hash);
        Ok(replacements
            .into_iter()
            .filter(|h| !self.payloads.has_pixels(h))
            .map(|h| h.to_hex())
            .collect())
    }

    fn remove_needed(&mut self, hash: Hash) -> Option<bool> {
        let from = self.provide_cursor.min(self.needed.len());
        let i = self.needed[from..]
            .iter()
            .position(|h| *h == hash)
            .map(|i| from + i)?;
        let flipbook_only = i >= self.needed.len() - self.needed_flipbook_count;
        if flipbook_only {
            self.needed_flipbook_count -= 1;
        }
        self.needed.remove(i);
        if i < self.needed_kinds.len() {
            self.needed_kinds.remove(i);
        }
        if (i + 1) * 32 <= self.needed_bytes.len() {
            self.needed_bytes.drain(i * 32..(i + 1) * 32);
        }
        Some(flipbook_only)
    }

    /// A live client stops waiting for the needed payload `hash_hex`, still being fetched: it
    /// leaves the needed set, the apply goes ahead without it, and what draws it is skipped (never
    /// drawn from the entry's older payload) until it reaches the store (`restore_take`), when
    /// `revisit` or the next transaction's apply draws it. Shader code may be deferred too: its
    /// shader gets no program meanwhile and what its materials draw is omitted (never drawn
    /// shaderless); once the code is in the store the shader is pending again (`pending_shaders`)
    /// and compiles before the revisit or apply that draws it. 0, or -1 (`error`).
    pub fn defer_payload(&mut self, hash_hex: &str) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        if self.applier.is_none() {
            self.error = "defer before start".into();
            return -1;
        }
        let Some(flipbook_only) = self.remove_needed(hash) else {
            self.error = format!("resource-defer: payload {hash_hex} is not needed");
            return -1;
        };
        let a = self.applier.as_mut().unwrap();
        if flipbook_only {
            a.defer_flipbook(hash);
        } else {
            a.defer(hash);
        }
        0
    }

    /// With no transaction accepted and unapplied: the deferred payloads that reached the store
    /// are made resident and what draws them re-lowered, an apply of an empty delta over the same
    /// state (no ack, no evidence row). 1 when it applied (the caller draws), else 0.
    pub fn revisit(&mut self) -> i32 {
        self.revisit_with(false)
    }

    /// J1: with no transaction accepted and unapplied, an apply of an empty delta over the same
    /// state that takes the emitter buffers set since the last apply (a particle simulation that
    /// settled between transactions). 1 when it applied (the caller draws), else 0.
    pub fn reapply(&mut self) -> i32 {
        self.revisit_with(true)
    }

    fn revisit_with(&mut self, always: bool) -> i32 {
        // The first transaction reconciles inherited textures with the new session's state.
        if self.first_tx {
            return 0;
        }
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        self.payloads.prepare_opacity_maps(v.state());
        a.pinned_shader_time = self.pinned_shader_time;
        let applied = if let Some(ablation) = self.opts.ablation.as_mut() {
            render_stream_core::apply::ablation::revisit_web(
                ablation, v.state(), &self.payloads, a, always,
            )
        } else if always {
            a.reapply(v.state(), &self.payloads)
        } else {
            a.revisit(v.state(), &self.payloads)
        };
        if !applied {
            return 0;
        }
        if self.opts.policy.shader_time == ShaderTime::Pinned && self.pinned_shader_time.is_none() {
            self.pinned_shader_time = v.state().shader_time.map(|time| time as f32);
        }
        let st = &a.stats;
        self.stats.lowered_draws = st.lowered_draws;
        self.stats.assembly_skips = st.assembly_skips;
        self.stats.emitted_draws = st.emitted_draws;
        self.stats.vertices = st.vertex_count;
        self.stats.indices = st.index_count;
        self.stats.draws = st.emitted_draws;
        self.stats.set_expected(a);
        1
    }

    /// Names membership for a live client's tracked payloads: `hashes_hex` is whole 64-char hex
    /// names back to back; one byte per name, 1 when the newest accepted state names it (any
    /// entry, any variant: `Validator::names_contains`), else 0. Only /11 and later keep the
    /// names, so below /11 every name answers 1 (nothing is pruned). A malformed name answers 1.
    pub fn names_mask(&self, hashes_hex: &str) -> Vec<u8> {
        let n = hashes_hex.len() / 64;
        let mut out = vec![1u8; n];
        let Some(v) = self.validator.as_ref().filter(|_| self.version >= 11) else {
            return out;
        };
        for (k, b) in out.iter_mut().enumerate() {
            let hex = hashes_hex.get(64 * k..64 * k + 64).unwrap_or("");
            if let Some(h) = Hash::from_hex(hex) {
                *b = u8::from(v.names_contains(&h));
            }
        }
        out
    }

    /// A staged payload (verified, not yet in the store) nothing uses any more is dropped. Whether
    /// one was.
    pub fn drop_staged(&mut self, hash_hex: &str) -> bool {
        Hash::from_hex(hash_hex).is_some_and(|h| self.stage.take(&h).is_some())
    }

    /// A context restore could not fetch `hash_hex` again (a resident texture payload the store
    /// no longer holds): the textures resident from it leave residency, never drawn from stale
    /// contents, and what draws them is re-lowered by the next `revisit` (no transaction prepared)
    /// or apply. Returns how many textures left residency, or -1 before a session.
    pub fn restore_unavailable(&mut self, hash_hex: &str) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        let Some(a) = self.applier.as_mut() else {
            self.error = "restore_unavailable before start".into();
            return -1;
        };
        self.ktx2_verified.remove(&(hash, true));
        a.restore_unavailable(hash) as i32
    }

    /// The payloads deferred and not in the store yet.
    pub fn deferred_count(&self) -> u32 {
        self.applier.as_ref().map_or(0, |a| a.deferred_len() as u32)
    }

    /// G7o2: provide the next needed payload from the stage (verified when it arrived). Fails when
    /// it was never staged, i.e. never verified: the caller must not apply.
    pub fn provide_staged(&mut self) -> i32 {
        let Some(hash) = self.needed.get(self.provide_cursor).copied() else {
            self.error = "provide: nothing is needed".into();
            return -1;
        };
        let Some(s) = self.stage.take(&hash) else {
            self.error = format!(
                "resource-unverified: payload {} was not verified before use",
                hash.to_hex()
            );
            return -1;
        };
        self.payloads.insert(hash, s.decoded);
        self.note_quantized(&hash);
        self.provide_cursor += 1;
        self.totals.provided += 1;
        self.totals.provided_bytes += s.bytes as u64;
        self.verify.provided_staged += 1;
        if !s.verified {
            self.verify.unverified_used += 1;
        }
        0
    }

    /// On-demand cover diagnostics for the root list.
    pub fn cover_json(&self) -> String {
        let Some(a) = &self.applier else {
            return String::new();
        };
        format!(
            "{{\"culled_draws\":{},\"culled_tiles\":{},\"tile_hidden_pixels\":{},\"drawn_ops\":{}}}",
            a.stats.covered_draws,
            a.list.depth_tiles.len(),
            a.stats.tile_hidden_px,
            a.list.draws.len(),
        )
    }

    /// G7k (Q10 soak): residency, one JSON object. `entries`/`bytes` are the `PayloadStore`'s own
    /// cache held now, and `evictions` are what it has freed so far this connection
    /// (`budget_bytes` is `null` when no `RS_RECEIVER_MEMORY_BUDGET_BYTES` was set, so a caller
    /// can tell "no budget" from "budget respected with headroom"). `resident_textures`/
    /// `resident_meshes` are [`Applier::retained`]'s GPU-object counts -- 0 before a session
    /// starts, so this is safe to call at any time, not only after a context restore.
    pub fn residency_json(&self) -> String {
        let owned = self
            .applier
            .as_ref()
            .map(|a| a.retained())
            .unwrap_or_default();
        let (gl_bytes, pinned_bytes) = self.pinned_and_gl_bytes();
        // Diagnostic-only walk: no per-stage or per-frame accounting on the normal path.
        // Count shared pixel allocations once per store entry, not once per Arc owner.
        let (mut decoded_bytes, mut block_bytes, mut half_bytes) = (0u64, 0u64, 0u64);
        for px in self.payloads.textures.values() {
            decoded_bytes += px.rgba.len() as u64;
            block_bytes += px.compressed.as_ref().map_or(0, |b| b.len() as u64);
            half_bytes += px.half.as_ref().map_or(0, |b| b.len() as u64);
        }
        let released: Vec<_> = self.payloads.textures.values().filter(|px| px.released).collect();
        let pending_px: u64 = self.opacity_resolve.iter().filter_map(|(h, id, _)| {
            let px = self.payloads.textures.get(h)?;
            let o = px.opacity.as_ref()?;
            (!px.released && o.id() == *id).then(|| o.unresolved_pixels())
        }).sum();
        format!(
            "{{\"entries\":{},\"bytes\":{},\"gl_texture_bytes\":{},\"pinned_bytes\":{},\"evictions\":{},\"budget_bytes\":{},\"resident_items\":{},\"resident_textures\":{},\"resident_meshes\":{},\"resident_shaders\":{},\"resident_materials\":{},\"decoded_texture_bytes\":{},\"block_texture_bytes\":{},\"half_texture_bytes\":{},\"opacity_resolve_pending\":{},\"opacity_resolve_pending_px\":{},\"released_textures\":{},\"released_texture_bytes\":{},\"recording_capacity\":{},\"payload_scratch_capacity\":{},\"rx_capacity\":{},\"upload_arena_capacity\":{}{}}}",
            self.payloads.len(),
            self.payloads.total_bytes(),
            gl_bytes,
            pinned_bytes,
            self.totals.residency_evictions,
            match self.opts.memory_budget_bytes {
                Some(b) => b.to_string(),
                None => "null".to_string(),
            },
            owned[0],
            owned[2],
            owned[3],
            owned[4],
            owned[5],
            decoded_bytes,
            block_bytes,
            half_bytes,
            self.opacity_resolve.len(),
            pending_px,
            released.len(),
            released.iter().map(|px| px.level0_bytes).sum::<u64>(),
            self.data.capacity(),
            self.payload_buf.capacity(),
            self.rx.capacity(),
            self.applier.as_ref().map_or(0, |a| a.list.texture_bytes.capacity()),
            self.retention_keys(),
        )
    }

    /// W11c: residency_json's /11 keys (empty below /11, so /8-/10 samples are unchanged):
    /// the dynamic bodies held, the retention rule's drops and queue, and |names(S_n)| and |C|
    /// (`store-bounded`: entries <= |names| + window).
    fn retention_keys(&self) -> String {
        if self.version < 11 {
            return String::new();
        }
        let d = &self.payloads.dynamic;
        let (names, carried) = self
            .validator
            .as_ref()
            .map(|v| (v.names_len(), v.carried_len()))
            .unwrap_or_default();
        format!(
            ",\"dynamic_meshes\":{},\"dynamic_surfaces\":{},\"dynamic_bytes\":{},\"dynamic_bodies_total\":{},\"released_total\":{},\"release_pending\":{},\"names\":{},\"carried\":{}",
            d.len(),
            d.surfaces(),
            d.bytes(),
            d.bodies_total,
            self.retention.released_total,
            self.retention.pending_len(),
            names,
            carried
        )
    }

    /// W11c (render-stream-11.md decision 9, `inline-fetch-zero`): may the fetcher GET `hash_hex`
    /// over HTTP now? "" when it may (always below /11), else the validator's refusal
    /// (`inline-fetch-zero: ...`), which the fetcher reports as a receiver failure.
    pub fn check_fetch(&self, hash_hex: &str) -> String {
        let (Some(v), Some(h)) = (self.validator.as_ref(), Hash::from_hex(hash_hex)) else {
            return String::new();
        };
        match v.check_fetch(&h) {
            Ok(()) => String::new(),
            Err(e) => fail(e),
        }
    }

    /// G7k: (GL texture bytes, pinned bytes). GL texture bytes are the resident textures' level-0
    /// RGBA8 (what the page holds as texture objects, each resident texture once). Pinned bytes
    /// are the store's referenced entries -- the floor [`PayloadStore::evict_unreferenced`]
    /// cannot go below.
    fn pinned_and_gl_bytes(&self) -> (u64, u64) {
        let Some(a) = self.applier.as_ref() else {
            return (0, 0);
        };
        let gl: std::collections::HashSet<_> = a.resident_texture_hashes().collect();
        let gl_bytes = gl.iter().filter_map(|h| self.payloads.textures.get(h))
            .map(|px| px.level0_bytes).sum();
        let mut referenced = a.referenced_payload_hashes();
        self.held.protect_payloads(&mut referenced);
        if let Some(v) = self.validator.as_ref() {
            self.payloads.protect_opacity_maps(v.state(), &mut referenced);
            referenced.extend(
                self.payloads.hashes().filter(|h| v.check_fetch(h).is_err()).copied(),
            );
        }
        let pinned = self.payloads.bytes_of(&referenced);
        (gl_bytes, pinned)
    }

    /// G7o2 `payload-verified-before-use` counts, one JSON object.
    pub fn payload_verify_json(&self) -> String {
        let v = &self.verify;
        format!(
            "{{\"staged\":{},\"refused\":{},\"provided_staged\":{},\"provided_in_frame\":{},\"unverified_used\":{},\"still_staged\":{}}}",
            v.staged,
            v.refused,
            v.provided_staged,
            v.provided_in_frame,
            v.unverified_used,
            self.stage.len()
        )
    }

    /// Step 3: the accepted transaction to the packed list.
    pub fn apply(&mut self) -> i32 {
        if self.provide_cursor < self.needed.len() {
            self.error = format!(
                "apply: {} needed payload(s) not provided",
                self.needed.len() - self.provide_cursor
            );
            return -1;
        }
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            self.error = "apply before start".into();
            return -1;
        };
        self.payloads.prepare_opacity_maps(v.state());
        // A deferred payload that reached the store since (`defer_payload`) is drawn by this apply.
        a.absorb_deferred(v.state(), &self.payloads);
        a.pinned_shader_time = self.pinned_shader_time;
        let st = if let Some(ablation) = self.opts.ablation.as_mut() {
            render_stream_core::apply::ablation::apply_web(
                ablation, v.state(), v.delta(), &self.payloads, a,
            );
            a.stats.clone()
        } else {
            a.apply(v.state(), v.delta(), &self.payloads).clone()
        };
        if self.opts.policy.shader_time == ShaderTime::Pinned && self.pinned_shader_time.is_none() {
            self.pinned_shader_time = v.state().shader_time.map(|time| time as f32);
        }
        self.transaction_pending = false;
        // W11c: the display moved to S_n, so what only the old display held leaves now.
        if !self.opts.ignore_released {
            let shown = &*a;
            let held = &self.held;
            self.retention
                .sweep(v, &mut self.payloads, || {
                    let mut referenced = shown.referenced_payload_hashes();
                    held.protect_payloads(&mut referenced);
                    referenced
                });
        }
        let mut dynamic_sha = None;
        if self.version >= 11 {
            let w = &mut self.w11;
            let entries = self.payloads.len() as u64;
            w.store_max_entries = w.store_max_entries.max(entries);
            w.store_max_excess = w
                .store_max_excess
                .max(entries as i64 - (v.names_len() + v.carried_len()) as i64);
            w.dynamic_undrawn += a.meshes.dynamic_undrawn;
            // PH2: `"digest":"none"` keeps body identities, not SHA-256s, so it has no
            // `dynamic-applied` evidence to give.
            if !self.opts.summary_log && !self.opts.digest_never {
                let st = v.state();
                let mut ids: Vec<Id> = st
                    .meshes
                    .iter()
                    .filter(|(_, m)| m.is_dynamic())
                    .map(|(id, _)| *id)
                    .collect();
                ids.sort_unstable();
                let mut digest = Vec::new();
                for id in ids {
                    let m = &st.meshes[&id];
                    let held = self.payloads.dynamic.get(id);
                    for (k, s) in m.surfaces.iter().enumerate() {
                        let got = held
                            .and_then(|d| d.surfaces.get(k))
                            .and_then(|g| g.as_ref())
                            .map(render_stream_core::apply::dynamic::body_sha256);
                        w.dynamic_checked += 1;
                        if got != s.body_sha256 {
                            w.dynamic_mismatched += 1;
                            w.first_mismatch_seq.get_or_insert(st.seq);
                        }
                        digest.extend_from_slice(&id.to_le_bytes());
                        digest.extend_from_slice(&(k as u32).to_le_bytes());
                        digest.extend_from_slice(&got.map_or([0u8; 32], |h| h.0));
                    }
                }
                dynamic_sha = Some(wire::sha256(&digest));
            }
        }
        // G7k (Q10 soak): live mode, a budget set, `no-evict` not sabotaging it. Evicting after
        // `apply` (not before) means this transaction's own newly-resident hashes are always in
        // `referenced_payload_hashes` and so can never be the entries evicted to make room for
        // them (G6s's native rule: never evict the needed set).
        if self.live && !self.opts.no_evict {
            if let Some(budget) = self.opts.memory_budget_bytes {
                // D29 amendment: the budget counts the store's payload bytes plus the GL textures
                // the resident textures hold; only the store's unreferenced entries can go.
                let mut referenced = a.referenced_payload_hashes();
                // Budgeted definitions still need this code after the apply's cache sweep.
                self.held.protect_payloads(&mut referenced);
                self.payloads.protect_opacity_maps(v.state(), &mut referenced);
                // The same shared predicate native uses: named/carried inline bytes cannot
                // be fetched again, even when no currently drawn command references them.
                referenced.extend(
                    self.payloads.hashes().filter(|h| v.check_fetch(h).is_err()).copied(),
                );
                let gl: std::collections::HashSet<_> = a.resident_texture_hashes().collect();
                let store_budget = budget.saturating_sub(gl.iter().filter_map(|h| self.payloads.textures.get(h))
                    .map(|px| px.level0_bytes).sum());
                let evicted = self.payloads.evict_unreferenced(&referenced, store_budget);
                self.totals.residency_evictions += evicted as u64;
            }
        }
        let t = prof::start();
        // applied.json evidence (no serialization here: `applied_json_parts` does it later).
        let state = v.state();
        let tx = TxEvidence {
            stream: self.stream_index,
            seq: state.seq,
            frame: state.frame,
            encoding: state.encoding.as_str(),
            record: self.last_tx_record,
            created: st.created,
            freed: st.freed,
            commands_replayed: st.commands_replayed,
            msdf_commands: st.msdf_commands,
            mesh_commands: st.mesh_commands,
            canvases_created: st.canvases_created,
            canvas_attach: st.canvas_attach,
            canvas_stacking_sets: st.canvas_stacking_sets,
            tex: std::mem::take(&mut a.account),
            mat: a.material_counts,
            meshes: std::mem::take(&mut a.meshes.uploads),
            dynamic_sha256: dynamic_sha,
        };
        if self.opts.summary_log {
            // W11c: a summary log keeps only what `dispose_json` sums.
            let (created, freed) = tx_dispose_counts(&tx);
            if self.summary_dispose.0 != self.stream_index {
                self.summary_dispose = (self.stream_index, 0, 0);
            }
            self.summary_dispose.1 += created;
            self.summary_dispose.2 += freed;
        } else {
            self.evidence.push(tx);
        }
        let mut now = HashSet::with_capacity(state.unsupported.len());
        for u in &state.unsupported {
            let key = (u.op.clone(), u.item, u.reason);
            if !self.prev_unsupported.contains(&key) && !now.contains(&key) {
                self.unsupported_out.push(UnsupportedOut {
                    seq: state.seq,
                    item: u.item,
                    name: u.op.clone(),
                    reason: u.reason,
                    shader: None,
                    detail: None,
                });
            }
            now.insert(key);
        }
        self.prev_unsupported = now;
        // G7s: shaders drawn without their code, once per (shader, hash), in the native
        // receiver's shape (`shader_set_code` / `shader-withheld`, plus `gsw-shader-transpile`).
        for r in a.shader_refusals.drain(..) {
            self.unsupported_out.push(UnsupportedOut {
                seq: state.seq,
                item: None,
                name: "shader_set_code".into(),
                reason: r.reason,
                shader: Some(r.shader),
                detail: (r.reason != "shader-withheld").then_some(r.detail),
            });
        }
        for &slot in a.bindings_changed.iter().filter(|_| !self.opts.summary_log) {
            self.param_log.push(ParamLogEntry {
                seq: state.seq,
                slot,
                key: a.binding_key(slot),
                binding: a.list.bindings[slot as usize].clone(),
            });
        }
        // Receiver-typed refusals: a shortcut that fired for the first time this transaction.
        for (k, n) in &a.shortcut_totals {
            if *n == 0 {
                continue;
            }
            if let Some(reason) = typed_reason(k) {
                if self.typed_seen.insert(reason) {
                    self.unsupported_out.push(UnsupportedOut {
                        seq: state.seq,
                        item: None,
                        name: (*k).into(),
                        reason,
                        shader: None,
                        detail: None,
                    });
                }
            }
        }
        self.first_tx = false;
        self.totals.transactions += 1;
        self.totals.structural += u64::from(st.structural);
        self.totals.relowered += u64::from(st.relowered);
        self.totals.relowered_in_place += u64::from(st.relowered_in_place);
        self.stats.structural = u32::from(st.structural);
        self.stats.why = st.why;
        self.stats.back_buffer_items = st.back_buffer_items;
        self.stats.relowered = st.relowered;
        self.stats.rows_written = st.rows_written;
        self.stats.lowered_draws = st.lowered_draws;
        self.stats.assembly_skips = st.assembly_skips;
        self.stats.emitted_draws = st.emitted_draws;
        self.stats.vertices = st.vertex_count;
        self.stats.indices = st.index_count;
        self.stats.draws = st.emitted_draws;
        self.stats.set_expected(a);
        prof::add(prof::ADAPTER, t);
        0
    }

    /// Install browser timer query hooks around the primary executor.
    pub fn lat_gpu_hooks(&mut self, start: js_sys::Function, end: js_sys::Function) {
        self.lat_gpu = Some((start, end));
    }

    /// Last draw's CPU phases in milliseconds and actual issue count.
    pub fn lat_take(&self) -> Vec<f64> {
        vec![
            prof::get(prof::COVER) / 1000.0,
            self.lat_exec[0],
            self.lat_exec[1],
            self.lat_exec[2],
            self.lat_exec[3],
        ]
    }

    /// Step 4: texture ops, dirty uploads, draws, blit. 1 when upload refusal changed the
    /// fetches the shell should make (`take_upload_fallback`), 0 otherwise, -1 on an error.
    pub fn draw(&mut self) -> i32 {
        if self.lat_gpu.is_some() {
            self.draw_inner::<true>()
        } else {
            self.draw_inner::<false>()
        }
    }

    /// After draw returned 1, take the refused and missing replacement hashes.
    pub fn take_upload_fallback(&mut self) -> String {
        std::mem::take(&mut self.upload_fallback)
    }

    fn draw_inner<const LAT: bool>(&mut self) -> i32 {
        if LAT {
            self.lat_exec = [0.0; 4];
        }
        let (Some(a), Some(x)) = (self.applier.as_mut(), self.executor.as_mut()) else {
            self.error = "draw before start".into();
            return -1;
        };
        let cover_t = if LAT { prof::start() } else { None };
        a.settle_cover();
        if LAT {
            prof::add(prof::COVER, cover_t);
        }
        self.stats.set_expected(a);
        self.stats.emitted_draws = a.stats.emitted_draws;
        self.stats.draws = a.stats.emitted_draws;
        let t = prof::start();
        if self.opts.no_execute || self.ff_no_execute {
            self.deferred_frees.collect(a);
            consume_without_execute(a);
            self.last_exec = ExecStats::default();
            self.last_upload_bytes = (0, 0);
            self.stats.expected_calls = 0;
            self.stats.executed_calls = 0;
            prof::add(prof::EXECUTE, t);
            return 0;
        }
        let deferred_surface_frees: Vec<u32> = self.deferred_frees.surfaces.iter().copied().collect();
        let mut expected = expected_calls(a);
        if LAT {
            if let Some((begin, _)) = &self.lat_gpu {
                let _ = begin.call0(&JsValue::NULL);
            }
        }
        let restore_before_draw = self.draw_loss.as_ref().is_some_and(|watch| {
            watch.lost() && x.context_state() != ContextState::Lost && watch.take_restored()
        });
        self.last_upload_bytes = (0, 0);
        let first_result = (!restore_before_draw).then(|| {
            self.last_upload_bytes = a.list.queued_texture_bytes();
            let result =
                execute_lists::<LAT>(x, a, self.opts.transparent_clear, &deferred_surface_frees);
            if LAT {
                self.lat_exec = x.lat_take();
            }
            result
        });
        // Restored GL objects need the entire list and every resident texture. Requeue them
        // before executing when the loss was observed, or retry if execution discovered it.
        let mut result = match first_result {
            Some(result)
                if !matches!(result, Err(ExecError::NeedsFullUpload))
                    && !matches!(&result, Ok(es) if es.restored == 1)
                    && x.context_state() != ContextState::Restored =>
            {
                self.last_restore_draw = false;
                result
            }
            _ => {
                restore_applier(&mut self.opacity_resolve, a, &self.payloads);
                let cover_t = if LAT { prof::start() } else { None };
                a.settle_cover();
                if LAT {
                    prof::add(prof::COVER, cover_t);
                }
                self.stats.set_expected(a);
                self.stats.emitted_draws = a.stats.emitted_draws;
                self.stats.draws = a.stats.emitted_draws;
                let (arena, shared) = a.list.queued_texture_bytes();
                self.last_upload_bytes.0 += arena;
                self.last_upload_bytes.1 += shared;
                self.totals.restores += 1;
                self.last_restore_draw = true;
                expected = expected_calls(a);
                let result =
                    execute_lists::<LAT>(x, a, self.opts.transparent_clear, &deferred_surface_frees);
                if LAT {
                    for (total, part) in self.lat_exec.iter_mut().zip(x.lat_take()) {
                        *total += part;
                    }
                }
                result
            }
        };
        let mut fallback = None;
        if let (Err(ExecError::OversizedCompressedTexture { max_side }), Some(v)) =
            (&result, self.validator.as_ref())
        {
            // GL validated the whole frame before issuing any uploads. Retry the retained list
            // after removing the rejected uploads and re-lowering their draws and dependents.
            let (refused, mut replacements) =
                a.refuse_oversized_uploads(v.state(), &self.payloads, *max_side);
            replacements.retain(|hash| !self.payloads.has_pixels(hash));
            fallback = Some((refused, replacements));
            a.revisit(v.state(), &self.payloads);
            a.settle_cover();
            self.stats.set_expected(a);
            self.stats.emitted_draws = a.stats.emitted_draws;
            self.stats.draws = a.stats.emitted_draws;
            self.last_upload_bytes = a.list.queued_texture_bytes();
            expected = expected_calls(a);
            result = execute_lists::<LAT>(x, a, self.opts.transparent_clear, &deferred_surface_frees);
            if LAT {
                for (total, part) in self.lat_exec.iter_mut().zip(x.lat_take()) {
                    *total += part;
                }
            }
        }
        if LAT {
            if let Some((_, end)) = &self.lat_gpu {
                let _ = end.call0(&JsValue::NULL);
            }
            let [prep, issue, blit, _] = self.lat_exec;
            for (phase, ms) in [
                (prof::EXEC_PREP, prep),
                (prof::EXEC_ISSUE, issue),
                (prof::EXEC_BLIT, blit),
            ] {
                prof::sub(phase, -ms * 1000.0);
            }
        }
        match result {
            Ok(es) => {
                if let Some(o) = self.oracle.as_mut() {
                    if let Err(e) = execute_lists::<false>(&mut o.executor, a, self.opts.transparent_clear, &deferred_surface_frees)
                        .and_then(|_| o.observe(x, &es, self.stats.frame, self.stats.seq, a.viewport().width, a.viewport().height)) {
                        self.opacity_resolve.clear();
                        self.error = format!("damage oracle: {e:?}");
                        return -1;
                    }
                }
                finish_successful_draw(
                    a,
                    self.opts.group_pass_inventory.then_some(&mut self.last_group_passes),
                );
                queue_uploaded(
                    &mut self.opacity_resolve,
                    &mut self.payloads,
                    a,
                    self.validator.as_ref().map(Validator::state),
                    self.release_uploaded,
                );
                self.deferred_frees.clear();
                self.last_exec = es;
                self.last_exec_items = (self.query.gen, a.items_epoch());
                self.stats.damage_mode = es.damage_mode;
                self.stats.damage_us = es.damage_us;
                self.stats.damage_permille = es.damage_permille;
                self.stats.damage_regions = es.damage_regions;
                self.stats.damage_reason = es.damage_reason;
                self.stats.screen_copies = es.screen_copies;
                self.stats.surface_passes = es.surface_passes;
                self.stats.damage_trigger_kind = es.damage_trigger_kind;
                self.stats.damage_trigger_id = es.damage_trigger_id;
                self.stats.damage_trigger_detail = es.damage_trigger_detail;
                self.stats.executed_calls = es.draw_calls;
                self.stats.merged_draws = es.draws_merged;
                self.stats.texture_uploads = es.texture_uploads;
                self.stats.texture_upload_bytes = es.texture_upload_bytes;
                self.stats.item_bytes = es.item_bytes;
                self.stats.vertex_bytes = es.vertex_bytes;
                self.stats.index_bytes = es.index_bytes;
                self.stats.slot_calls = es.slot_calls;
                self.stats.slot_bytes = es.slot_bytes;
                self.stats.slot_fallbacks = es.slot_fallbacks;
                self.stats.use_programs = es.use_programs;
                // The independent K=1 expectation predates the executor's COPY boundaries.
                // Slot accounting below already includes those splits in draws_merged.
                expected += es.copy_splits;
                if es.slot_calls != 0 { expected = es.draws - es.draws_skipped - es.draws_merged; }
                self.totals.draw_calls += u64::from(es.draw_calls);
                self.totals.texture_uploads += u64::from(es.texture_uploads);
                // draw-count-parity: planned calls = lowered draws - typed skips - merges, over
                // the lists this execution ran (the root's and its surface passes'), counted
                // before they are consumed. Skip frames plan no calls and retain the prior picture.
                self.stats.expected_calls = expected;
                if es.parity_violation(expected) {
                    self.stats.parity_violations += 1;
                    self.totals.parity_violations += 1;
                }
                prof::add(prof::EXECUTE, t);
                self.release_step(OPACITY_RESOLVE_SLICE_PX as u32);
                if let Some((refused, replacements)) = fallback.filter(|(r, _)| !r.is_empty()) {
                    for &hash in &refused {
                        self.remove_needed(hash);
                    }
                    let encode = |hashes: Vec<Hash>| -> String {
                        hashes.into_iter().map(|hash| hash.to_hex()).collect()
                    };
                    self.upload_fallback = format!("{}\n{}", encode(refused), encode(replacements));
                    return 1;
                }
                0
            }
            Err(e) => {
                self.opacity_resolve.clear();
                self.error = format!("execute: {e:?}");
                -1
            }
        }
    }

    // ------------------------------------------------------------- TAG2: client extensions

    /// the `item_meta` record `live_accept` just
    /// returned `ACCEPT_ITEM_META` for: its meta JSON, read from the receive buffer (valid until
    /// the next `rx`). Empty when the buffer holds no record.
    pub fn item_meta_json(&self) -> String {
        if self.rx.len() < 8 {
            return String::new();
        }
        let len = wire::le_u32(&self.rx, 4) as usize;
        self.rx
            .get(8..8 + len)
            .map(|b| String::from_utf8_lossy(b).into_owned())
            .unwrap_or_default()
    }

    // ------------------------------------------------------------- /15 resource hints

    /// The `resource_hint` or `resource_unhint` record `live_accept` just returned
    /// `ACCEPT_RESOURCE_HINT` / `ACCEPT_RESOURCE_UNHINT` for: its meta JSON as received (canonical,
    /// and already checked against render-stream-15.md "Records", so the page parses it as is).
    /// Valid until the next `rx`.
    pub fn hint_json(&self) -> String {
        self.item_meta_json()
    }

    /// The hinted payload selected with the demand fetcher's delivery preferences, or empty
    /// when no hint or selection is available. This does not change the accepted needed set.
    pub fn hint_select(&self, hash_hex: &str) -> String {
        let Some(h) = Hash::from_hex(hash_hex) else {
            return String::new();
        };
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return String::new();
        };
        let Some((hash, encoding, bytes)) = v.hint(&h).and_then(|h| a.delivery.select_hint(h))
        else {
            return String::new();
        };
        format!(
            "{{\"hash\":{},\"encoding\":{},\"bytes\":{}}}",
            json_str(&hash.to_hex()),
            json_str(encoding),
            bytes
        )
    }

    /// What this receiver already has of a hinted `hash_hex`: bit 0, the payload body is in the
    /// store or staged; bit 1, the newest accepted state already draws it (a texture with this hash is
    /// named by a command, material or canvas texture: a hint that trails its reference). A texture
    /// only listed in the table does not count: a host hints a texture created while armed right
    /// after the transaction that lists it, ahead of its first draw.
    pub fn hint_state(&self, hash_hex: &str) -> u32 {
        let Some(h) = Hash::from_hex(hash_hex) else {
            return 0;
        };
        let selected = match (self.validator.as_ref(), self.applier.as_ref()) {
            (Some(v), Some(a)) => v.hint(&h).and_then(|h| a.delivery.select_hint(h)),
            _ => None,
        };
        let held = self.payloads.has_body(&h)
            || self.stage.has(&h)
            || selected
                .is_some_and(|(hash, _, _)| self.payloads.has_body(&hash) || self.stage.has(&hash));
        let named = match (self.validator.as_ref(), self.applier.as_ref()) {
            (Some(v), Some(a)) if v.names_contains(&h) => v
                .state()
                .textures
                .iter()
                .any(|(id, t)| t.hash == Some(h) && a.texture_named(*id)),
            _ => false,
        };
        u32::from(held) | (u32::from(named) << 1)
    }

    /// The hinted hashes whose textures the last accepted transaction made named (first drawn by
    /// a command, or named by a material or canvas texture), as concatenated 64-hex hashes (empty
    /// when none). Merely listing an entry in the texture table is not a reference: a texture
    /// created while armed is listed at once and drawn later, which is what its hint announces.
    /// The walk is over the applier's prepared textures, never the whole state.
    pub fn hint_refs(&self) -> String {
        let mut out = String::new();
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return out;
        };
        if v.hints().next().is_none() {
            return out;
        }
        let textures = &v.state().textures;
        for id in a.prepared_textures() {
            if let Some(h) = textures.get(&id).and_then(|t| t.hash) {
                if v.hint(&h).is_some() {
                    out.push_str(&h.to_hex());
                }
            }
        }
        out
    }

    /// TAG2 `onItemsRemoved`: log the ids each apply removes (this applier and every later one).
    pub fn set_log_removed(&mut self, on: bool) {
        self.log_removed = on;
        if let Some(a) = self.applier.as_mut() {
            a.log_removed(on);
        }
    }

    /// TAG2: the ids removed since the last call (empty unless `set_log_removed(true)`).
    pub fn take_removed(&mut self) -> Vec<u32> {
        self.applier
            .as_mut()
            .map(Applier::take_removed)
            .unwrap_or_default()
    }

    /// Whether announced client tweens still need display ticks.
    pub fn tweens_active(&self) -> bool {
        self.applier.as_ref().is_some_and(|a| a.tweens.active())
    }
    /// The shell calls this before applying/drawing a new picture, or before an idle redraw.
    /// `picture` must never be true merely because bytes arrived or payloads are pending.
    pub fn tween_tick(&mut self, local_us: f64, picture: bool) -> i32 {
        if !self.opts.client_tweens {
            return 0;
        }
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        let new_picture = picture && self.tween_picture;
        let input = if new_picture {
            v.tween_time().map(|t| (t, self.tween_records.as_slice()))
        } else {
            None
        };
        let active = a.tweens.active();
        if let Some(ablation) = self.opts.ablation.as_ref() {
            a.tween_tick(ablation.projected(v.state()), &self.payloads, local_us, input);
        } else {
            a.tween_tick(v.state(), &self.payloads, local_us, input);
        }
        if new_picture {
            self.tween_records.clear();
            self.tween_picture = false;
        }
        self.stats.set_expected(a);
        i32::from(active || a.tweens.active())
    }
    /// Bit 0 requests a draw of a changed selection. Bit 1 asks for further clock samples.
    /// Bit 2 indicates a selection still bound to the displayed picture.
    pub fn flipbook_tick(&mut self, local_us: f64, picture: bool) -> i32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        if !v.session().client_flipbooks {
            return 0;
        }
        if self.transaction_pending {
            return (i32::from(a.flipbooks_animating()) << 1) | (i32::from(a.flipbooks_visible()) << 2);
        }
        let state = v.state();
        let changed = if picture && std::mem::take(&mut self.flipbook_picture) {
            v.tween_time().is_some_and(|time| {
                a.flipbook_picture(state, time, local_us, v.flipbook_begins())
            })
        } else {
            a.sample_flipbooks(local_us)
        };
        if changed {
            if let Some(ablation) = self.opts.ablation.as_mut() {
                render_stream_core::apply::ablation::revisit_web(
                    ablation, state, &self.payloads, a, true,
                );
            } else {
                a.reapply(state, &self.payloads);
            }
            self.stats.set_expected(a);
        }
        i32::from(changed)
            | (i32::from(a.flipbooks_animating()) << 1)
            | (i32::from(a.flipbooks_visible()) << 2)
    }

    pub fn tween_diagnostics_json(&self) -> String {
        let Some(a) = self.applier.as_ref() else {
            return "{}".into();
        };
        let d = &a.tweens.diagnostics;
        let (live, held) = a.tweens.counts();
        let mut json = format!("{{\"begins\":{},\"cancels\":{},\"claims_replaced\":{},\"completed\":{},\"retired_unowned\":{},\"unknown_cancels\":{},\"backward_anchor_holds\":{},\"tween_redraws\":{},\"live_tweens\":{},\"held_components\":{}}}",d.begins,d.cancels,d.claims_replaced,d.completed,d.retired_unowned,d.unknown_cancels,d.backward_anchor_holds,d.tween_redraws,live,held);
        if self.opts.live_protocol >= 19 {
            json.pop();
            json.push_str(&format!(",\"material_begins\":{},\"material_retired\":{},\"live_material_tweens\":{},\"held_material_components\":{}}}", d.material_begins, d.material_retired, a.tweens.materials.live_len(), a.tweens.materials.held_count()));
        }
        json
    }
    /// TAG2 (§3.2): the client's override table, whole (packed: an id each, 16 floats each:
    /// 6 affine, 4 modulate, 1 visible, 1 hold and raise, 4 clip outsets).
    /// 0, or -1 (`error`: `override-table`). Composed at the next apply, or `refresh_overrides`.
    pub fn set_overrides(&mut self, ids: &[u32], vals: &[f32]) -> i32 {
        let ratio = self.backing_ratio();
        let Some(a) = self.applier.as_mut() else {
            if ids.is_empty() {
                return 0;
            }
            self.error = "override-table: no session".into();
            return -1;
        };
        let scaled;
        let values = if ratio == [1.0, 1.0] { vals } else {
            scaled = backing_overrides(vals, ratio);
            &scaled
        };
        match a.set_overrides(ids, values) {
            Ok(()) => {
                self.presentation_overrides = (ids.to_vec(), vals.to_vec());
                0
            },
            Err(e) => {
                self.error = e;
                -1
            }
        }
    }

    /// This instance decodes the raise flag in the packed override hold mode.
    pub fn override_raise_supported(&self) -> bool {
        true
    }

    /// Invalidate a cached root at the next apply. Redraws can keep sampling the old bake
    /// until then. Returns false when the root has no cached override.
    pub fn invalidate_static(&mut self, root: u32) -> bool {
        self.applier.as_mut().is_some_and(|a| a.invalidate_static(root))
    }

    /// Cached-subtree diagnostics, off the frame path, in rs-core-check's report shape.
    pub fn static_cache_json(&self) -> String {
        static_stats::json(self.applier.as_ref())
    }

    /// TAG2 redraw path: compose a changed table now, with no transaction. 0 clean, 1 deferred
    /// (a transaction is accepted and not applied: its apply composes the table), 2 moved,
    /// 3 walked.
    pub fn refresh_overrides(&mut self) -> i32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        let r = if let Some(ablation) = self.opts.ablation.as_ref() {
            a.refresh_overrides(ablation.projected(v.state()), &self.payloads)
        } else {
            a.refresh_overrides(v.state(), &self.payloads)
        };
        self.stats.set_expected(a);
        match r {
            Refresh::Clean => 0,
            Refresh::Deferred => 1,
            Refresh::Moved => 2,
            Refresh::Walked => 3,
        }
    }

    /// TAG2 `ItemQuery` (I2: no allocation): writes the game's facts of item `id` (no override),
    /// from the newest accepted state, into the scratch row at `query_item_ptr` ([`QUERY_ROW`]
    /// floats: `[parent (-1: none), visible, has_xform, xform x6, has_rect, rect x4]`). Returns
    /// 1, or 0 (the row untouched) when the state holds no such item.
    pub fn query_item(&mut self, id: u32) -> u32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return 0;
        };
        let ratio = self.backing_ratio();
        u32::from(write_row(a, v.state(), id, &mut self.query.item, ratio))
    }

    /// The item parent id in the newest accepted state, or -1 if there is no item parent,
    /// no such item, or no state.
    pub fn query_parent(&self, id: u32) -> f64 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return -1.0;
        };
        a.query_parent(v.state(), id)
            .flatten()
            .map_or(-1.0, f64::from)
    }

    /// Internal extension composition base: tweens included, extension overrides excluded.
    /// Reuses the item scratch row, without changing public host query semantics or epochs.
    pub fn query_display_transform(&mut self, id: u32) -> u32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else { return 0; };
        let Some(xform) = a.query_display_transform(v.state(),id) else { return 0; };
        let ratio = self.backing_ratio();
        for (out,value) in self.query.item.iter_mut().zip(presentation_xform(xform, ratio)) { *out = value; }
        1
    }

    /// I2: the address of `query_item`'s row, fixed for this instance's lifetime (a caller's
    /// view of it is re-derived only when memory grows).
    pub fn query_item_ptr(&self) -> *const f64 {
        self.query.item.as_ptr()
    }

    /// I1: item `id`'s effective visibility (the game's, no override; `query_item`'s `visible`)
    /// from the ancestor walk alone: 1 visible, 0 not, 2 no such item (or no state).
    pub fn item_visible(&self, id: u32) -> u32 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return 2;
        };
        match a.item_visible(v.state(), id) {
            Some(true) => 1,
            Some(false) => 0,
            None => 2,
        }
    }

    /// Room for a batch of `n` ids, written by the caller before an item batch query
    /// (`n` u32 at the returned address, valid until memory grows).
    pub fn query_ids(&mut self, n: usize) -> *mut u32 {
        self.query.ids.resize(n, 0);
        self.query.ids.as_mut_ptr()
    }

    /// Walk the ancestry of the first `n` batch ids. Returns the number of pairs written
    /// at `query_ancestry_ptr`, or zero when there is no state.
    pub fn query_ancestry(&mut self, n: usize) -> usize {
        let q = &mut self.query;
        q.ancestry_pairs.clear();
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return 0;
        };
        a.query_ancestry(v.state(), &q.ids[..n.min(q.ids.len())], &mut q.ancestry);
        q.ancestry_pairs.extend(
            q.ancestry
                .iter()
                .flat_map(|&(id, parent)| [f64::from(id), parent.map_or(-1.0, f64::from)]),
        );
        q.ancestry.len()
    }

    /// Address of the `[id, parent]` f64 pairs in first-visit order, with -1 for no
    /// parent. Read before the next ancestry query using the current memory buffer.
    pub fn query_ancestry_ptr(&self) -> *const f64 {
        self.query.ancestry_pairs.as_ptr()
    }

    /// I1: `query_item` for each of the first `n` batch ids, row after row ([`QUERY_ROW`] floats
    /// each); an id the state does not hold reads `[-1, 0, ...]` (no parent, not visible, no
    /// transform, no rect). Returns the rows' address (valid until the next batch or memory
    /// growth).
    pub fn query_items(&mut self, n: usize) -> *const f64 {
        let ratio = self.backing_ratio();
        let q = &mut self.query;
        let n = n.min(q.ids.len());
        q.rows.clear();
        q.rows.resize(n * QUERY_ROW, 0.0);
        if let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) {
            for (k, row) in q.rows.chunks_exact_mut(QUERY_ROW).enumerate() {
                if !write_row(a, v.state(), q.ids[k], row, ratio) {
                    row[0] = -1.0;
                }
            }
        } else {
            for row in q.rows.chunks_exact_mut(QUERY_ROW) {
                row[0] = -1.0;
            }
        }
        q.rows.as_ptr()
    }

    /// I1: `item_visible` for each of the first `n` batch ids, one byte each (1 visible, 0 not,
    /// 2 no such item). Returns the bytes' address (valid until the next batch or memory growth).
    pub fn items_visible(&mut self, n: usize) -> *const u8 {
        let q = &mut self.query;
        let n = n.min(q.ids.len());
        q.vis.clear();
        q.vis.resize(n, 2);
        if let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) {
            for (out, id) in q.vis.iter_mut().zip(&q.ids) {
                *out = match a.item_visible(v.state(), *id) {
                    Some(true) => 1,
                    Some(false) => 0,
                    None => 2,
                };
            }
        }
        q.vis.as_ptr()
    }

    /// I1: a number that changes whenever an item query (`query_item`, `item_visible`,
    /// `query_children`, `query_control_rect`, `query_subtree_rect`) may answer differently: an
    /// accepted transaction changed an item or a canvas, an apply created, freed or re-lowered
    /// an item record, or the state or applier was replaced. A transaction that changes no item
    /// (a static scene's new seq) keeps it. Only grows; f64 (exact far past any session's count).
    pub fn query_epoch(&mut self) -> f64 {
        let q = &mut self.query;
        let now = (
            q.gen,
            self.validator.as_ref().map_or(0, |v| v.items_epoch()),
            self.applier.as_ref().map_or(0, |a| a.items_epoch()),
        );
        if now != q.last {
            q.last = now;
            q.epoch += 1;
        }
        q.epoch as f64
    }

    /// `ItemQuery.controlRect`: global presentation px, before overrides; `[x, y, w, h]`,
    /// or empty when the item has no Control box.
    pub fn query_control_rect(&self, id: u32) -> Vec<f64> {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return Vec::new();
        };
        a.query_control_rect(v.state(), id)
            .map(|r| presentation_rect(r, self.backing_ratio()))
            .unwrap_or_default()
    }

    /// TAG2 `ItemQuery.subtreeRect`: `[x, y, w, h]`, or empty.
    pub fn query_subtree_rect(&self, id: u32) -> Vec<f64> {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return Vec::new();
        };
        a.query_subtree_rect(v.state(), id)
            .map(|r| presentation_rect(r, self.backing_ratio()))
            .unwrap_or_default()
    }

    /// HIT1: the client's mouse filters, whole (`ids[k]` takes `filters[k]`: 1 STOP/PASS, 2
    /// IGNORE or not a Control), which `hit_test` / `to_game` pick by; kept for every later
    /// applier of the session. 0, or -1 (`error`: `hit-filters`).
    pub fn set_hit_filters(&mut self, ids: &[u32], filters: &[u8]) -> i32 {
        if let Err(e) = check_hit_filters(ids, filters) {
            self.error = e;
            return -1;
        }
        self.hit_filters = (ids.to_vec(), filters.to_vec());
        if let Some(a) = self.applier.as_mut() {
            let _ = a.set_hit_filters(ids, filters);
        }
        0
    }

    /// ID2: the order `hit_test` / `to_game` pick by, kept for every later applier of the session:
    /// 0 HIT1's draw order (the default), 1 Godot's GUI tree order (`Applier::pick_tree`). 0, or
    /// -1 (`error`: `pick-order`).
    pub fn set_pick_order(&mut self, order: u32) -> i32 {
        let order = match PickOrder::from_code(order) {
            Ok(o) => o,
            Err(e) => {
                self.error = e.to_string();
                return -1;
            }
        };
        self.pick_order = order;
        if let Some(a) = self.applier.as_mut() {
            a.set_pick_order(order);
        }
        0
    }

    /// INP1 `ItemQuery.hitTest`: the topmost drawn item under the presentation-space point, or
    /// -1, picked by the HIT1 mouse filters when the client set any (`Applier::pick`). Reads the
    /// last walk's draw order; computes nothing until called. Returns f64 (not the
    /// core's u32 item id directly): wasm-bindgen maps i64 to BigInt, which the page's JSON would
    /// refuse to serialise.
    pub fn hit_test(&self, x: f64, y: f64) -> f64 {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return -1.0;
        };
        let [x, y] = backing_point(x, y, self.backing_ratio());
        a.pick(v.state(), x, y).map_or(-1.0, f64::from)
    }

    /// INP1 `toGame`: `[item (-1: none), x, y]`, the point mapped through the inverse of the hit
    /// item's effective override; empty when that override is singular.
    pub fn to_game(&self, x: f64, y: f64) -> Vec<f64> {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return vec![-1.0, x, y];
        };
        let ratio = self.backing_ratio();
        let [bx, by] = backing_point(x, y, ratio);
        match a.to_game(v.state(), bx, by) {
            Some((item, p)) => vec![
                item.map_or(-1.0, f64::from),
                f64::from(p[0]) / ratio[0],
                f64::from(p[1]) / ratio[1],
            ],
            None => Vec::new(),
        }
    }

    /// [u32 pointer, u32 length, f32 pointer, f32 length, unchanged]. Lengths count elements.
    /// Read the buffers before another snapshot build, session change, reset or free.
    pub fn pick_snapshot(&mut self) -> Vec<u32> {
        let mut snapshot = match (&self.validator, &self.applier) {
            (Some(v), Some(a)) => PickSnapshot::build(a, v.state()),
            _ => PickSnapshot::empty(PickOrder::Drawn),
        };
        snapshot.set_ratio(self.backing_ratio());
        let (snapshot, unchanged) = self.pick_snapshot.update(snapshot);
        let (words, floats) = snapshot.buffers();
        vec![
            words.as_ptr() as u32,
            words.len() as u32,
            floats.as_ptr() as u32,
            floats.len() as u32,
            u32::from(unchanged),
        ]
    }

    /// TAG2 `ItemQuery.children`, in the state's order.
    pub fn query_children(&self, id: u32) -> Vec<u32> {
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_ref()) else {
            return Vec::new();
        };
        a.query_children(v.state(), id)
    }

    /// GLJ: `{"arena":A,"shared":S}`, the texture bytes the last `draw` took from the draw list's
    /// byte arena (a copy `apply` made) and from the payload store's own bytes (shared, no copy).
    pub fn last_upload_bytes_json(&self) -> String {
        let (arena, shared) = self.last_upload_bytes;
        format!("{{\"arena\":{arena},\"shared\":{shared}}}")
    }

    /// G7u (D14, D29): the resident textures' payload hashes the store no longer holds, sorted
    /// hex, comma-separated. A context restore refetches each before the restore `draw`, which
    /// re-uploads only what the store holds.
    pub fn restore_missing(&self) -> String {
        self.applier
            .as_ref()
            .map(|a| {
                a.restore_missing(&self.payloads)
                    .iter()
                    .map(|h| h.to_hex())
                    .collect::<Vec<_>>()
                    .join(",")
            })
            .unwrap_or_default()
    }

    /// G7u: a refetched payload (verified when it arrived, `stage_payload`) into the store, for a
    /// context restore. 0, or -1 when it was never staged (`error`).
    pub fn restore_take(&mut self, hash_hex: &str) -> i32 {
        let Some(hash) = Hash::from_hex(hash_hex) else {
            self.error = format!("resource-unavailable: {hash_hex:?} is not a sha256 hex name");
            return -1;
        };
        let Some(s) = self.stage.take(&hash) else {
            self.error =
                format!("resource-unverified: payload {hash_hex} was not verified before use");
            return -1;
        };
        self.insert_restored(hash, s.decoded, s.bytes);
        0
    }

    fn insert_restored(&mut self, hash: Hash, decoded: Decoded, bytes: usize) {
        self.payloads.insert(hash, decoded);
        self.note_quantized(&hash);
        self.totals.provided += 1;
        self.totals.provided_bytes += bytes as u64;
    }

    /// G7u `live.context_loss` facts, one JSON object: what is resident (the applier's textures
    /// and meshes) and what the last `draw` sent (`restore_draw` true when it re-sent everything
    /// to a restored context: its texture uploads, and the vertex and index bytes that carry every
    /// mesh's geometry, since meshes are lowered into the list's shared buffers).
    pub fn restore_json(&self) -> String {
        let owned = self
            .applier
            .as_ref()
            .map(|a| a.retained())
            .unwrap_or_default();
        let es = &self.last_exec;
        format!(
            "{{\"restore_draw\":{},\"restores\":{},\"resident_textures\":{},\"resident_meshes\":{},\"texture_uploads\":{},\"vertex_bytes\":{},\"index_bytes\":{},\"draw_calls\":{}}}",
            self.last_restore_draw,
            self.totals.restores,
            owned[2],
            owned[3],
            es.texture_uploads,
            es.vertex_bytes,
            es.index_bytes,
            es.draw_calls
        )
    }

    /// The emitters this receiver simulates and what changed since the last call: metadata JSON
    /// with curve offsets into `particles_curves_ptr`, or empty when nothing did. Call after
    /// transactions are accepted and before `apply`, and copy the curves before other wasm calls.
    pub fn particles_sync(&mut self) -> String {
        self.particles_curves.clear();
        let Some(v) = self.validator.as_ref() else {
            return String::new();
        };
        let st = v.state();
        self.payloads.particles.retain(st);
        if st.particles.is_empty() && self.payloads.particles.is_empty() {
            return String::new();
        }
        // PFB: a RendererRD host's process shader read its colour uniforms linearized.
        let linear = !self.opts.gl_particle_colors
            && render_stream_core::apply::particles::host_linearizes_particle_colors(
                &v.session().engine.rendering_method,
            );
        render_stream_core::apply::particles::describe_with_curves(
            st,
            &mut self.payloads,
            linear,
            self.opts.shared_process_key,
            &mut self.particles_curves,
        )
    }

    /// Curve arena from the most recent `particles_sync`, addressed in f32 units by its JSON.
    /// Copy into durable JS arrays before any other wasm call can grow memory or replace it.
    pub fn particles_curves_ptr(&self) -> *const f32 {
        self.particles_curves.as_ptr()
    }

    /// PM6b: the host's shader time for the newest accepted state (the process material reads
    /// `TIME`, so a /12 stream with an emitter carries it), or NaN without one.
    pub fn shader_time(&self) -> f64 {
        self.validator
            .as_ref()
            .and_then(|v| v.state().shader_time)
            .unwrap_or(f64::NAN)
    }

    /// PM6b: emitter `id`'s simulated instances (16 floats each), for the next `apply`.
    pub fn particles_set(&mut self, id: u32, data: &[f32]) {
        self.payloads.particles.set(id, data);
    }

    /// The scratch buffer for `floats` instance floats (grown, never shrunk): the glue packs one
    /// emitter into a view on it, then calls `particles_set_scratch`. The pointer is valid until
    /// the next call that may grow wasm memory.
    pub fn particles_scratch(&mut self, floats: usize) -> *mut f32 {
        if self.particles_scratch.len() < floats {
            self.particles_scratch.resize(floats, 0.0);
        }
        self.particles_scratch.as_mut_ptr()
    }

    /// `particles_set` with the first `floats` floats of the scratch buffer.
    pub fn particles_set_scratch(&mut self, id: u32, floats: usize) {
        let n = floats.min(self.particles_scratch.len());
        self.payloads.particles.set(id, &self.particles_scratch[..n]);
    }

    pub fn stats_ptr(&self) -> *const Stats {
        &self.stats
    }

    /// Stats block size in bytes. Clients must bound their view before reading newer fields.
    pub fn stats_len(&self) -> u32 {
        std::mem::size_of::<Stats>() as u32
    }

    /// Measure each accepted transaction's motion (`motion_ptr`), or stop. Off by default: it
    /// costs O(changed) per transaction plus a read of every replaced dynamic body's positions.
    /// Kept across connections.
    pub fn set_motion(&mut self, on: bool) {
        self.motion_on = on;
        self.sync_motion();
    }

    /// The `MotionFacts` block: the last accepted transaction's facts while `set_motion(true)`.
    pub fn motion_ptr(&self) -> *const MotionFacts {
        &self.motion
    }

    /// The `MotionFacts` block's size in bytes: 24 with the animation measures (`anim_px`,
    /// `anim_color`). A core without this method has the first 16 only.
    pub fn motion_len(&self) -> u32 {
        std::mem::size_of::<MotionFacts>() as u32
    }

    /// D31: digest every accepted record that has none yet (the deferred policy; with inline there
    /// is nothing to do). Returns how many were digested. Sabotage `digest-skip` leaves the newest
    /// one undigested, which `record-digest-complete` must catch.
    pub fn digest(&mut self) -> u32 {
        let Some(v) = self.validator.as_mut() else {
            return 0;
        };
        if self.opts.digest_never {
            // PH2: `"digest":"none"` reads no digest, so none is owed.
            return 0;
        }
        let mut n = 0;
        let len = v.record_digests().len();
        let stop = if self.opts.digest_skip {
            len.saturating_sub(1)
        } else {
            len
        };
        for k in self.digested.min(stop)..stop {
            if v.record_digests()[k].is_none() {
                let index = self.accepted[k];
                let span = self.spans[index];
                let hash = if self.prefix_memo_on && self.ff_no_execute {
                    self.prefix_memo.digest(index, span.bytes(&self.data))
                } else {
                    wire::record_sha256(span.bytes(&self.data))
                };
                v.set_record_digest(k, hash);
                n += 1;
            }
        }
        self.digested = self.digested.max(stop);
        self.stats.digests_pending =
            v.record_digests().iter().filter(|d| d.is_none()).count() as u32;
        n
    }

    /// The last frame's fence: 1 complete, 0 pending, -1 none outstanding.
    pub fn poll_fence(&mut self) -> i32 {
        match self.executor.as_mut().map(|x| x.poll_fence()) {
            Some(FenceState::Complete { .. }) => 1,
            Some(FenceState::Pending { .. }) => 0,
            _ => -1,
        }
    }

    pub fn target_width(&self) -> u32 {
        self.applier
            .as_ref()
            .map(|a| a.viewport().width)
            .unwrap_or(0)
    }

    pub fn target_height(&self) -> u32 {
        self.applier
            .as_ref()
            .map(|a| a.viewport().height)
            .unwrap_or(0)
    }

    /// The shot: the target read back (RGBA/UNSIGNED_BYTE, rows top-down); a pointer to
    /// `4·w·h` bytes, or null.
    pub fn shot(&mut self) -> *const u8 {
        let (w, h) = (self.target_width() as usize, self.target_height() as usize);
        self.shot_buf.resize(4 * w * h, 0);
        match self
            .executor
            .as_mut()
            .map(|x| x.read_target(&mut self.shot_buf))
        {
            Some(Ok(())) => self.shot_buf.as_ptr(),
            Some(Err(e)) => {
                self.error = format!("shot: {e:?}");
                std::ptr::null()
            }
            None => std::ptr::null(),
        }
    }

    pub fn error(&self) -> String {
        self.error.clone()
    }

    /// The session record's meta, as the wire carries it (the shell reads the viewport, stream and
    /// resources blocks from it once, at start).
    /// `{texture_encodings, gpu_formats,
    /// gpu_formats_detected, gpu_format_mask}` as this receiver states them (after `start`).
    pub fn delivery_json(&self) -> String {
        let d = &self.delivery;
        format!(
            "{{\"texture_encodings\":{},\"gpu_formats\":{},\"gpu_formats_detected\":{},\"gpu_format_mask\":{},\"variant_policy\":{},\"variant_policy_default\":{},\"bc_aligned_only\":true,\"transcoder_aligns\":true}}",
            json_str(&d.texture_encodings),
            json_str(&d.gpu_formats),
            json_str(&d.gpu_formats_detected),
            json_str(&d.gpu_format_mask),
            json_str(d.variant_policy),
            d.variant_policy_default
        )
    }

    pub fn session_meta(&self) -> String {
        let Some(span) = self.spans.first() else {
            return String::new();
        };
        wire::frame(span.bytes(&self.data), span.offset)
            .map(|f| String::from_utf8_lossy(f.meta).into_owned())
            .unwrap_or_default()
    }

    /// The current resolved state as the native receiver dumps it (`state/seq-<n>.json`, Godot's
    /// float spelling): evidence, called only for the seqs `RS_RECEIVER_STATE_SEQS` names.
    pub fn state_dump(&self) -> String {
        let Some(v) = self.validator.as_ref() else {
            return String::new();
        };
        let mut out = Vec::with_capacity(8192);
        canon::write_state_godot(&mut out, v.state());
        out.push(b'\n');
        String::from_utf8(out).unwrap_or_default()
    }

    /// The canonical resolved state (`self-test-rs-core.ts`'s form) of the current transaction.
    pub fn state_canonical(&self) -> String {
        self.validator
            .as_ref()
            .map(|v| canon::transaction_json(v.state()))
            .unwrap_or_default()
    }

    /// Start a report window without discarding cached classification or projection.
    pub fn reset_ablation_totals(&mut self) {
        if let Some(a) = self.opts.ablation.as_mut() {
            a.clear_totals();
        }
    }

    pub fn ablation_json(&self) -> String {
        self.opts.ablation.as_ref().map_or_else(|| "[]".into(), |a| a.json())
    }

    /// applied.json's receiver-side parts (off the frame path, after `digest()`): every applied
    /// transaction (`seq`, `frame`, `encoding`, `record_sha256`, `created`, `freed`, the command
    /// counts and the texture accounting of `resources`), `uploads[]` and `unsupported[]`, in the
    /// native receiver's shapes. The shell adds its own fields (fetches, timings, frames).
    pub fn applied_json_parts(&self) -> String {
        let digests = self.validator.as_ref().map(|v| v.record_digests());
        let mut out = String::from("{\"transactions\":[");
        for (i, e) in self.evidence.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            let sha = digests
                .and_then(|d| d.get(e.record).copied().flatten())
                .map(|h| format!("\"{}\"", h.to_hex()))
                .unwrap_or_else(|| "null".into());
            out.push_str(&format!(
                "{{\"stream\":{},\"seq\":{},\"frame\":{},\"encoding\":\"{}\",\"record_sha256\":{},\"created\":{},\"freed\":{},\"commands_replayed\":{},\"msdf_commands\":{},\"mesh_commands\":{},\"resources\":{{\"created\":{},\"updated\":{},\"replaced\":{},\"freed\":{},\"upload_bytes\":{},\"canvases_created\":{},\"canvas_attach\":{},\"canvas_stacking_sets\":{},\"shaders_created\":{},\"shader_code_sets\":{},\"materials_created\":{},\"param_sets\":{},\"instance_param_sets\":{},\"meshes_created\":{},\"meshes_rebuilt\":{},\"surface_updates\":{},\"mesh_upload_bytes\":{}}}}}",
                e.stream,
                e.seq,
                e.frame,
                e.encoding,
                sha,
                e.created,
                e.freed,
                e.commands_replayed,
                e.msdf_commands,
                e.mesh_commands,
                e.tex.created,
                e.tex.updated,
                e.tex.replaced,
                e.tex.freed,
                e.tex.upload_bytes,
                e.canvases_created,
                e.canvas_attach,
                e.canvas_stacking_sets,
                e.mat.shaders_created,
                e.mat.shader_code_sets,
                e.mat.materials_created,
                e.mat.param_sets,
                e.mat.instance_param_sets,
                e.meshes.iter().filter(|m| m.op == "create").count(),
                e.meshes.iter().filter(|m| m.op == "rebuild").count(),
                e.meshes.iter().filter(|m| m.op == "update").count(),
                e.meshes.iter().map(|m| m.bytes).sum::<u64>()
            ));
            if let Some(d) = e.dynamic_sha256 {
                // W11c: /11 only (None below), so /8-/10 parts are unchanged.
                out.pop();
                out.push_str(&format!(",\"dynamic_sha256\":\"{}\"}}", d.to_hex()));
            }
        }
        out.push_str("],\"uploads\":[");
        let mut first = true;
        for e in &self.evidence {
            for u in &e.tex.uploads {
                if !first {
                    out.push(',');
                }
                first = false;
                // G8kp: `encoding` (D3's choice) only from /9, so older reports are unchanged.
                out.push_str(&format!(
                    "{{\"id\":{},\"hash\":{},\"op\":\"{}\",\"data_bytes\":{},\"stream\":{},\"seq\":{}{}}}",
                    u.id,
                    u.hash
                        .map(|h| format!("\"{}\"", h.to_hex()))
                        .unwrap_or_else(|| "null".into()),
                    u.op,
                    u.data_bytes,
                    e.stream,
                    e.seq,
                    u.encoding
                        .map(|enc| format!(",\"encoding\":\"{enc}\""))
                        .unwrap_or_default()
                ));
            }
        }
        out.push_str("],\"mesh_uploads\":[");
        let mut first = true;
        for e in &self.evidence {
            for m in &e.meshes {
                if !first {
                    out.push(',');
                }
                first = false;
                let surfaces: Vec<String> = m.surfaces.iter().map(|k| k.to_string()).collect();
                let buffers: Vec<String> = m.buffers.iter().map(|b| format!("\"{b}\"")).collect();
                out.push_str(&format!(
                    "{{\"id\":{},\"op\":\"{}\",\"surfaces\":[{}],\"buffers\":[{}],\"bytes\":{},\"stream\":{},\"seq\":{}}}",
                    m.id,
                    m.op,
                    surfaces.join(","),
                    buffers.join(","),
                    m.bytes,
                    e.stream,
                    e.seq
                ));
            }
        }
        out.push_str("],\"unsupported\":[");
        for (i, u) in self.unsupported_out.iter().enumerate() {
            if i > 0 {
                out.push(',');
            }
            out.push_str(&format!(
                "{{\"seq\":{},\"item\":{},\"name\":{},\"reason\":{}",
                u.seq,
                u.item
                    .map(|i| i.to_string())
                    .unwrap_or_else(|| "null".into()),
                json_str(&u.name),
                json_str(u.reason)
            ));
            if let Some(s) = u.shader {
                out.push_str(&format!(",\"shader\":{s}"));
            }
            if let Some(d) = &u.detail {
                out.push_str(&format!(",\"detail\":{}", json_str(d)));
            }
            out.push('}');
        }
        // G8g: the receiver-side caveat of a quantized float texture (render-stream-8.md "As built
        // (G8f)"; no wire change), with the float formats it was taken for.
        let q: Vec<String> = self.quantized_float.iter().map(|f| format!("\"{f}\"")).collect();
        out.push(']');
        // PM6b: applied.json `w11.particles`, the native receiver's keys where GSW has them (the
        // shell adds what its simulation counts: emitters made, restarts, seed sets).
        if let (true, Some(a)) = (self.version >= 12, self.applier.as_ref()) {
            let p = &self.payloads.particles;
            let total = |k: &str| a.shortcut_totals.get(k).copied().unwrap_or(0);
            let undrawn = total("particles-undrawn");
            let skipped = total("particles-unavailable-skipped");
            if p.sets_total + a.particles_commands + undrawn + skipped + p.emits_total + p.emits_dropped > 0 {
                out.push_str(&format!(
                    ",\"w11_particles\":{{\"particles_commands\":{},\"skipped_particles_commands\":{},\"particles_commands_undrawn\":{},\"emits\":{},\"emits_dropped\":{},\"buffer_sets\":{},\"buffers_held\":{},\"buffers_dropped\":{}}}",
                    a.particles_commands,
                    skipped,
                    undrawn,
                    p.emits_total,
                    p.emits_dropped,
                    p.sets_total,
                    p.created_total,
                    p.freed_total
                ));
            }
        }
        // PM3: applied.json `w11.multimesh`, the native receiver's keys where GSW has them.
        if let (true, Some(a)) = (self.version >= 11, self.applier.as_ref()) {
            let m = &self.payloads.multimeshes;
            let total = |k: &str| a.shortcut_totals.get(k).copied().unwrap_or(0);
            let undrawn = total("multimesh-undrawn");
            let skipped = total("multimesh-unavailable-skipped");
            if m.buffers_total + a.multimesh_commands + undrawn + skipped > 0 {
                out.push_str(&format!(
                    ",\"w11_multimesh\":{{\"multimeshes_created\":{},\"multimeshes_freed\":{},\"buffer_sets\":{},\"buffer_bytes\":{},\"multimesh_commands\":{},\"skipped_multimesh_commands\":{},\"undrawn\":{},\"instances_written\":{}}}",
                    m.created_total,
                    m.freed_total,
                    m.buffers_total,
                    m.bytes_total,
                    a.multimesh_commands,
                    skipped,
                    undrawn,
                    a.instances_written
                ));
            }
        }
        out.push_str(&format!(",\"float_quantized\":[{}]", q.join(",")));
        out.push_str(if q.is_empty() {
            ",\"caveats\":[]}"
        } else {
            ",\"caveats\":[\"float-texture-quantized\"]}"
        });
        out
    }

    /// `shader-param-parity` evidence (off the frame path): every item-space binding's values each
    /// time they changed, `{seq, slot, material, canvas, item, program, post_modulate, uniforms:
    /// {name: [..]}, samplers: {name: texture}}`, one JSON object per line.
    pub fn shader_params_jsonl(&self) -> String {
        let mut out = String::new();
        // The f32 GL value, written exactly (as its f64 widening).
        let num = |x: f32| {
            if x.is_finite() {
                format!("{}", f64::from(x))
            } else {
                "null".to_string()
            }
        };
        for e in &self.param_log {
            let (material, canvas, item) = match e.key {
                Some(k) => (
                    k.material.to_string(),
                    k.canvas.to_string(),
                    k.item.map(|i| i.to_string()).unwrap_or("null".into()),
                ),
                None => ("null".into(), "null".into(), "null".into()),
            };
            let uniforms: Vec<String> = e
                .binding
                .uniforms
                .iter()
                .map(|u| {
                    let values: Vec<String> = match &u.value {
                        UniformValue::Float(v) => v.iter().map(|x| num(*x)).collect(),
                        UniformValue::Int(v) => v.iter().map(|x| x.to_string()).collect(),
                    };
                    format!("{}:[{}]", json_str(&u.name), values.join(","))
                })
                .collect();
            let samplers: Vec<String> = e
                .binding
                .samplers
                .iter()
                .map(|s| format!("{}:{}", json_str(&s.name), s.texture))
                .collect();
            let pm: Vec<String> = e.binding.post_modulate.iter().map(|x| num(*x)).collect();
            out.push_str(&format!(
                "{{\"seq\":{},\"slot\":{},\"material\":{material},\"canvas\":{canvas},\"item\":{item},\"program\":{},\"post_modulate\":[{}],\"uniforms\":{{{}}},\"samplers\":{{{}}}}}\n",
                e.seq,
                e.slot,
                e.binding.program,
                pm.join(","),
                uniforms.join(","),
                samplers.join(",")
            ));
        }
        out
    }

    /// G8g: records `hash`'s payload format when it is a float one (quantized to RGBA8 on decode).
    fn note_quantized(&mut self, hash: &Hash) {
        if let Some(t) = self.payloads.textures.get(hash) {
            if matches!(
                t.format.as_str(),
                "RF" | "RGF" | "RGBF" | "RGBAF" | "RH" | "RGH" | "RGBH" | "RGBAH"
            ) {
                self.quantized_float.insert(t.format.clone());
            }
        }
    }

    /// The last execution's full-redraw trigger (evidence only): its kind, id and detail words, the
    /// wire item id of a reader draw's item row (null once an item was freed or the applier was
    /// replaced since that draw, because a freed row is reused by the next new item), and
    /// the planner's reader triggers (count, and the first eight with their draw index, screen-op
    /// index, binding slot and device-pixel bounds).
    fn damage_trigger_json(&self) -> String {
        use scenewire_canvas::canvas_items::damage_trigger::READER_DRAW;
        let es = &self.last_exec;
        let item = (es.damage_trigger_kind == READER_DRAW)
            .then_some(self.applier.as_ref())
            .flatten()
            .and_then(|a| {
                trigger_item(
                    self.last_exec_items,
                    (self.query.gen, a.items_epoch()),
                    es.damage_trigger_detail,
                    |row| render_stream_core::apply::lower::census_item_rows(a).get(&row).copied(),
                )
            });
        let triggers = self.executor.as_ref().map(|x| x.damage_triggers()).unwrap_or(&[]);
        let opt = |v: Option<String>| v.unwrap_or_else(|| "null".into());
        let first: Vec<String> = triggers
            .iter()
            .take(8)
            .map(|t| {
                format!(
                    "{{\"draw\":{},\"op\":{},\"program_slot\":{},\"bounds\":[{},{},{},{}]}}",
                    t.draw,
                    opt(t.op.map(|o| o.to_string())),
                    opt(t.program_slot.map(|p| p.to_string())),
                    t.bounds[0],
                    t.bounds[1],
                    t.bounds[2],
                    t.bounds[3]
                )
            })
            .collect();
        format!(
            "{{\"kind\":{},\"id\":{},\"detail\":{},\"item\":{},\"triggers\":{},\"first\":[{}]}}",
            es.damage_trigger_kind,
            es.damage_trigger_id,
            es.damage_trigger_detail,
            opt(item.map(|i| i.to_string())),
            triggers.len(),
            first.join(",")
        )
    }

    /// The run's evidence (off the frame path): totals, the typed shortcuts, the wire's unsupported
    /// set, the digests, the last frame's executor counters.
    pub fn evidence_json(&self) -> String {
        let mut out = String::from("{");
        let t = &self.totals;
        out.push_str(&format!(
            "\"transactions\":{},\"structural\":{},\"relowered\":{},\"relowered_in_place\":{},\"draw_calls\":{},\"parity_violations\":{},\"texture_uploads\":{},\"provided\":{},\"provided_bytes\":{},\"restores\":{}",
            t.transactions,
            t.structural,
            t.relowered,
            t.relowered_in_place,
            t.draw_calls,
            t.parity_violations,
            t.texture_uploads,
            t.provided,
            t.provided_bytes,
            t.restores
        ));
        out.push_str(",\"shortcuts\":{");
        if let Some(a) = &self.applier {
            let parts: Vec<String> = a
                .shortcut_totals
                .iter()
                .map(|(k, v)| format!("\"{k}\":{v}"))
                .collect();
            out.push_str(&parts.join(","));
        }
        out.push('}');
        if let Some(v) = &self.validator {
            let st = v.state();
            let unsupported: Vec<String> = st
                .unsupported
                .iter()
                .map(|u| {
                    format!(
                        "{{\"op\":\"{}\",\"item\":{},\"reason\":\"{}\"}}",
                        u.op,
                        u.item.map(|i| i.to_string()).unwrap_or("null".into()),
                        u.reason
                    )
                })
                .collect();
            out.push_str(&format!(",\"unsupported\":[{}]", unsupported.join(",")));
            let digests = v.record_digests();
            out.push_str(&format!(
                ",\"records_accepted\":{},\"records_digested\":{}",
                digests.len(),
                digests.iter().filter(|d| d.is_some()).count()
            ));
            if let Some(Some(last)) = digests.last() {
                out.push_str(&format!(",\"last_record_sha256\":\"{}\"", last.to_hex()));
            }
        }
        if self.applier.as_ref().is_some_and(|a| a.static_cache.totals().registrations != 0) {
            out.push_str(&format!(",\"static_cache\":{}", self.static_cache_json()));
        }
        if self.opts.group_pass_inventory {
            out.push_str(&format!(",\"group_passes\":[{}]", self.last_group_passes));
        }
        out.push_str(&format!(",\"last_exec\":{}", self.last_exec.to_json()));
        if self.last_exec.damage_trigger_kind != 0 {
            out.push_str(&format!(",\"damage_trigger\":{}", self.damage_trigger_json()));
        }
        if self.version >= 11 {
            let w = &self.w11;
            let d = &self.payloads.dynamic;
            out.push_str(&format!(
                ",\"w11\":{{\"store_max_entries\":{},\"store_max_excess\":{},\"store_entries\":{},\"released_total\":{},\"release_pending\":{},\"dynamic_meshes\":{},\"dynamic_bytes\":{},\"dynamic_bodies_total\":{},\"dynamic_body_bytes_total\":{},\"dynamic_checked\":{},\"dynamic_mismatched\":{},\"first_mismatch_seq\":{},\"dynamic_undrawn\":{}}}",
                w.store_max_entries,
                w.store_max_excess,
                self.payloads.len(),
                self.retention.released_total,
                self.retention.pending_len(),
                d.len(),
                d.bytes(),
                d.bodies_total,
                d.body_bytes_total,
                w.dynamic_checked,
                w.dynamic_mismatched,
                w.first_mismatch_seq.map_or("null".to_string(), |s| s.to_string()),
                w.dynamic_undrawn
            ));
        }
        if self.version >= 13 {
            // W13c: the /13 accept path's evidence (render-stream-13.md "As built (W13c)").
            let units = self
                .validator
                .as_ref()
                .map(|v| {
                    let (b, a, m) = v.prediction_history().h1().counts();
                    b + a + m
                })
                .unwrap_or(0);
            out.push_str(&format!(
                ",\"w13\":{{\"predict_failures\":{},\"predict_dropped\":{},\"no_predict_reset\":{},\"history_units\":{}}}",
                self.predict_failures, self.predict_dropped, self.opts.no_predict_reset, units
            ));
        }
        out.push('}');
        out
    }
}

#[cfg(test)]
mod tween_tests;
#[cfg(test)]
mod flipbook_tests;
#[cfg(test)]
mod opacity_tests;
#[cfg(test)]
mod release_tests;

// Pure protocol helpers: the native C ABI exports the same JSON/text boundary.
#[wasm_bindgen]
pub fn client_hello(input: &str) -> Result<String, JsValue> {
    render_stream_core::client::call("client_hello", input).map_err(|e| JsValue::from_str(&e))
}
#[wasm_bindgen]
pub fn resolve_descriptor(input: &str) -> Result<String, JsValue> {
    render_stream_core::client::call("resolve_descriptor", input).map_err(|e| JsValue::from_str(&e))
}
#[wasm_bindgen]
pub fn parse_host_error(input: &str) -> Result<String, JsValue> {
    render_stream_core::client::call("parse_host_error", input).map_err(|e| JsValue::from_str(&e))
}
#[wasm_bindgen]
pub fn encode_ack(input: &str) -> Result<String, JsValue> {
    render_stream_core::client::call("encode_ack", input).map_err(|e| JsValue::from_str(&e))
}
#[wasm_bindgen]
pub fn subprotocol(input: &str) -> Result<String, JsValue> {
    render_stream_core::client::call("subprotocol", input).map_err(|e| JsValue::from_str(&e))
}

#[cfg(test)]
mod live_reset_browser_tests {
    use super::*;

    fn fixture() -> (&'static [u8], &'static [u8]) {
        let data = include_bytes!("../../../protocol/golden-8/full.rs8");
        let spans = wire::split_records(data, 8).unwrap();
        (&data[..spans[1].offset], spans[1].bytes(data))
    }

    fn start(g: &mut GswRs, session: &[u8]) {
        g.rx(session.len());
        g.rx[..session.len()].copy_from_slice(session);
        assert_eq!(g.live_session(session.len(), 8), 0, "{}", g.error());
    }

    fn accept(g: &mut GswRs) -> i32 {
        let (_, tx) = fixture();
        g.rx(tx.len());
        g.rx[..tx.len()].copy_from_slice(tx);
        g.live_accept(tx.len())
    }

    fn bodies() -> [(Hash, &'static [u8]); 2] {
        [
            include_bytes!("../../../protocol/golden-8/payloads/a1.grt").as_slice(),
            include_bytes!("../../../protocol/golden-8/payloads/f.grt").as_slice(),
        ]
        .map(|body| (wire::sha256(body), body))
    }

    fn stage(g: &mut GswRs, hash: Hash) {
        let (_, body) = bodies().into_iter().find(|(h, _)| *h == hash).unwrap();
        stage_body(g, hash, body);
    }

    fn stage_body(g: &mut GswRs, hash: Hash, body: &[u8]) {
        g.alloc_payload(body.len());
        g.payload_buf[..body.len()].copy_from_slice(body);
        assert_eq!(g.stage_payload(body.len(), &hash.to_hex()), 0, "{}", g.error());
    }

    fn provide_needed(g: &mut GswRs) {
        for hash in g.needed.clone() {
            stage(g, hash);
            assert_eq!(g.provide_staged(), 0, "{}", g.error());
        }
    }

    fn apply_and_draw(g: &mut GswRs) {
        assert_eq!(g.apply(), 0, "{}", g.error());
        assert_eq!(g.draw(), 0, "{}", g.error());
    }

    fn receiver(canvas: web_sys::HtmlCanvasElement, release: bool) -> GswRs {
        std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
        let mut g = GswRs::new(canvas.into(), "{}").unwrap();
        g.set_window(640, 360);
        g.set_release_uploaded(release);
        g
    }

    fn initial_draw(canvas: web_sys::HtmlCanvasElement, release: bool) -> GswRs {
        let mut g = receiver(canvas, release);
        start(&mut g, fixture().0);
        assert_eq!(accept(&mut g), ACCEPT_NEEDS_PAYLOADS, "{}", g.error());
        assert_eq!(g.needed.len(), bodies().len());
        provide_needed(&mut g);
        apply_and_draw(&mut g);
        assert_eq!(g.release_step(u32::MAX), 0);
        assert_eq!(g.payloads.has_pixels(&bodies()[0].0), !release);
        g
    }

    #[wasm_bindgen]
    pub fn browser_live_presentation_reset(canvas: web_sys::HtmlCanvasElement) {
        let mut g = initial_draw(canvas.clone(), true);
        let (session, _) = fixture();
        let mut resized = session.to_vec();
        for key in [
            br#""logical_size":[640,360]"#.as_slice(),
            br#""presentation_size":[640,360]"#,
            br#""host_window_size":[640,360]"#,
        ] {
            let pos = resized.windows(key.len()).position(|s| s == key).unwrap() + key.len() - 8;
            resized[pos..pos + 7].copy_from_slice(b"800,450");
        }
        // The session also carries the host-visible size in a binary f32 block.
        let old_size = [640f32, 360.].map(f32::to_le_bytes).concat();
        let new_size = [800f32, 450.].map(f32::to_le_bytes).concat();
        let pos = resized
            .windows(old_size.len())
            .position(|s| s == old_size)
            .unwrap();
        resized[pos..pos + new_size.len()].copy_from_slice(&new_size);
        let read_canvas = |g: &mut GswRs| {
            let mut pixels = vec![0; (640 * 360 * 4) as usize];
            g.executor.as_mut().unwrap().read_canvas(&mut pixels).unwrap();
            pixels
        };
        let previous_pixels = read_canvas(&mut g);
        assert_eq!([canvas.width(), canvas.height()], [640, 360]);

        g.live_reset(true);
        g.live_reset(true); // A connection can close again before its session arrives.
        start(&mut g, &resized);
        g.set_backing_scale(0.5).unwrap();
        let revisit = g.revisit();
        let reapply = g.reapply();
        assert_eq!([canvas.width(), canvas.height()], [640, 360]);
        assert!(read_canvas(&mut g) == previous_pixels, "the old frame should still be visible");
        let accepted = accept(&mut g);
        assert!(
            g.needed.is_empty(),
            "replacement needs {} payloads after a pre-transaction revisit",
            g.needed.len()
        );
        assert_eq!(accepted, ACCEPT_TRANSACTION, "{}", g.error());
        assert_eq!([revisit, reapply], [0, 0]);
        assert_eq!(g.presentation.window, [800, 450]);
        assert!(g.presentation.typed.is_empty());
        assert_eq!(g.apply(), 0, "{}", g.error());
        assert_eq!([canvas.width(), canvas.height()], [640, 360]);
        assert!(read_canvas(&mut g) == previous_pixels, "the old frame should still be visible");
        assert_eq!(g.draw(), 0, "{}", g.error());
        assert_eq!([canvas.width(), canvas.height()], [400, 225]);
        assert_eq!(g.last_exec.texture_uploads, 0);
        assert!(g.executor.as_ref().unwrap().has_texture(1));

        g.live_reset(true);
        start(&mut g, &resized);
        assert_eq!(accept(&mut g), ACCEPT_TRANSACTION, "{}", g.error());
        assert_eq!(g.apply(), 0, "{}", g.error());
        assert_eq!(g.draw(), 0, "{}", g.error());
        assert_eq!(g.last_exec.texture_uploads, 0);

        // A cold reset must retire even the textures stashed by an earlier warm reset.
        g.live_reset(true);
        g.live_reset(false);
        let empty = include_bytes!("../../../protocol/golden-8/off.rs8");
        let spans = wire::split_records(empty, 8).unwrap();
        start(&mut g, &empty[..spans[1].offset]);
        let tx = spans[1].bytes(empty);
        g.rx(tx.len());
        g.rx[..tx.len()].copy_from_slice(tx);
        assert_eq!(g.live_accept(tx.len()), ACCEPT_TRANSACTION, "{}", g.error());
        assert_eq!(g.apply(), 0, "{}", g.error());
        assert_eq!(g.draw(), 0, "{}", g.error());
        assert!(!g.executor.as_ref().unwrap().has_texture(1));
    }

    #[wasm_bindgen]
    pub fn browser_live_reset_pending_releases(canvas: web_sys::HtmlCanvasElement) {
        let [(old_hash, old_body), (small_hash, small_body)] = bodies();
        // The upload draw resolves one slice. Use a texture large enough to leave work queued.
        let side = 1024;
        let data_bytes = side * side * 4;
        let image_meta = format!(
            r#"{{"type":"texture-2d","format":"RGBA8","width":{side},"height":{side},"mipmaps":false,"data_bytes":{data_bytes}}}"#
        );
        let mut body = old_body[..8].to_vec();
        body.extend((image_meta.len() as u32).to_le_bytes());
        body.extend(image_meta.bytes());
        body.extend((data_bytes as u32).to_le_bytes());
        body.resize(body.len() + data_bytes, 0);
        let hash = wire::sha256(&body);

        let (session, tx) = fixture();
        let frame = wire::frame(tx, 0).unwrap();
        let tx_meta = std::str::from_utf8(frame.meta).unwrap();
        let texture = |hash: Hash, side: usize, len: usize| {
            format!(
                r#""hash":"{}","format":"RGBA8","source_format":null,"width":{side},"height":{side},"mipmaps":false,"payload_bytes":{len}"#,
                hash.to_hex()
            )
        };
        let tx_meta = tx_meta.replace(
            &texture(old_hash, 16, old_body.len()),
            &texture(hash, side, body.len()),
        );
        let blocks = &tx[frame.body..];
        let mut tx = ((4 + tx_meta.len() + blocks.len()) as u32).to_le_bytes().to_vec();
        tx.extend((tx_meta.len() as u32).to_le_bytes());
        tx.extend(tx_meta.bytes());
        tx.extend(blocks);

        let mut g = receiver(canvas, true);
        let accept = |g: &mut GswRs| {
            start(g, session);
            g.rx(tx.len());
            g.rx[..tx.len()].copy_from_slice(&tx);
            g.live_accept(tx.len())
        };
        let draw_with_upload = |g: &mut GswRs| {
            assert_eq!(accept(g), ACCEPT_NEEDS_PAYLOADS, "{}", g.error());
            for needed in g.needed.clone() {
                let bytes = if needed == hash {
                    body.as_slice()
                } else {
                    assert_eq!(needed, small_hash);
                    small_body
                };
                stage_body(g, needed, bytes);
                assert_eq!(g.provide_staged(), 0, "{}", g.error());
            }
            apply_and_draw(g);
            assert!(g.executor.as_ref().unwrap().has_texture(1));
        };
        let pending = |g: &GswRs| {
            assert!(g.payloads.has_pixels(&hash));
            assert!(g.opacity_resolve.iter().any(|&(h, _, _)| h == hash));
        };
        draw_with_upload(&mut g);
        pending(&g);
        g.live_reset(true);
        assert_eq!(accept(&mut g), ACCEPT_TRANSACTION, "{}", g.error());
        assert!(g.needed.is_empty());
        apply_and_draw(&mut g);
        assert_eq!(g.last_exec.texture_uploads, 0);
        assert_eq!(g.release_step(u32::MAX), 0);
        assert!(
            !g.payloads.has_pixels(&hash),
            "the carried release must drop CPU pixels"
        );

        g.live_reset(false);
        draw_with_upload(&mut g);
        pending(&g);
        g.live_reset(false);
        assert!(g.opacity_resolve.is_empty());
    }

    #[wasm_bindgen]
    pub struct BrowserLiveResetContextLoss {
        g: GswRs,
        pixels: Vec<u8>,
        released: Vec<Hash>,
    }

    fn target_pixels(g: &mut GswRs) -> Vec<u8> {
        let x = g.executor.as_mut().unwrap();
        let (w, h) = x.target_size().unwrap();
        let mut out = vec![0; (w * h * 4) as usize];
        x.read_target(&mut out).unwrap();
        out
    }

    #[wasm_bindgen]
    impl BrowserLiveResetContextLoss {
        #[wasm_bindgen(constructor)]
        pub fn new(canvas: web_sys::HtmlCanvasElement, release: bool) -> Self {
            let mut g = initial_draw(canvas, release);
            let pixels = target_pixels(&mut g);
            let released = bodies()
                .into_iter()
                .map(|(h, _)| h)
                .filter(|h| !g.payloads.has_pixels(h))
                .collect();
            Self {
                g,
                pixels,
                released,
            }
        }

        pub fn reset(&mut self) {
            assert_eq!(self.g.live_reset(true), 0);
        }

        pub fn accept_replacement(&mut self) {
            start(&mut self.g, fixture().0);
            assert_eq!(accept(&mut self.g), ACCEPT_TRANSACTION, "{}", self.g.error());
            assert!(self.g.needed.is_empty());
        }

        pub fn check_restored(&mut self, after_accept: bool) {
            let g = &mut self.g;
            assert_eq!(g.prepare_executor(), 0, "{}", g.error());
            loop {
                match g.prepare_step() {
                    0 => break,
                    1 => {}
                    code => panic!("prepare_step {code}: {}", g.error()),
                }
            }
            if after_accept {
                let wanted = g.restore_missing();
                let missing: Vec<Hash> = wanted.split(',').filter_map(Hash::from_hex).collect();
                assert_eq!(missing, self.released);
                for hash in missing {
                    stage(g, hash);
                    assert_eq!(g.restore_take(&hash.to_hex()), 0, "{}", g.error());
                }
            } else {
                start(g, fixture().0);
                let expected = if self.released.is_empty() {
                    ACCEPT_TRANSACTION
                } else {
                    ACCEPT_NEEDS_PAYLOADS
                };
                assert_eq!(accept(g), expected, "replacement accept: {}", g.error());
                assert_eq!(g.needed, self.released);
                provide_needed(g);
            }
            apply_and_draw(g);
            let actual = target_pixels(g);
            let diff = actual
                .chunks_exact(4)
                .zip(self.pixels.chunks_exact(4))
                .filter(|(a, b)| a != b)
                .count();
            assert_eq!(actual.len(), self.pixels.len());
            assert_eq!(diff, 0, "pixels changed after context restoration");
        }
    }
}

#[cfg(test)]
mod ablation_tests {
    use render_stream_core as fixture_core;
    include!("../../../rs-core/src/apply/ablation_fixture.rs");

    fn check_ablation_override_walk(clip: bool, tween: bool) {
        std::panic::set_hook(Box::new(|p| {
            web_sys::console::error_1(&p.to_string().into())
        }));
        use fixture_core::apply::{
            ablation::apply_web,
            programs::{ProgramEntry, ProgramInfo},
        };
        use fixture_core::{
            validate::{Options, Validator},
            wire,
        };
        let opts = if clip {
            r#"{"ablate":"drop:clipgroup","client_tweens":true}"#
        } else {
            r#"{"ablate":"plain:shader:*","client_tweens":true}"#
        };
        let mut g = super::GswRs::new_without_canvas(opts).unwrap();
        let data = include_bytes!("../../../protocol/golden-8/full.rs8");
        let spans = wire::split_records(data, 8).unwrap();
        let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(8)).unwrap();
        for span in &spans[1..4] {
            v.accept(span.bytes(data), span.offset).unwrap();
        }
        let record = spans[4].bytes(data);
        let frame = wire::frame(record, spans[4].offset).unwrap();
        let meta = std::str::from_utf8(frame.meta).unwrap();
        let start = meta.find(r#"{"id":7,"origin":"adopted","parent"#).unwrap();
        let end = meta[start..]
            .find(r#",{"id":8,"origin":"created","parent"#)
            .unwrap()
            + start;
        let tail = meta[end..].find(r#"],"textures":["#).unwrap() + end;
        let owner = meta[start..end]
            .replace(r#""children":[]"#, r#""children":[8]"#)
            .replace(r#""clip":false"#, &format!(r#""clip":{clip}"#));
        let child = meta[end + 1..tail]
            .replace(
                r#""parent":{"kind":"canvas","id":1}"#,
                r#""parent":{"kind":"item","id":7}"#,
            )
            .replace(
                r#"{"op":"add_texture_rect","tex":7,"tile":false,"transpose":false,"f":60}"#,
                r#"{"op":"add_rect","aa":false,"f":60}"#,
            );
        let meta = format!("{}{owner},{child}{}", &meta[..start], &meta[tail..])
            .replace(r#""items":[1,2,3,4,5,6,8]"#, r#""items":[1,2,3,4,5,6]"#);
        let mut body = record[frame.body..].to_vec();
        // The first block holds eight 18-float item rows. Keep the child inside its
        // parent's clip, so restoring that clip produces an observable scissor.
        assert_eq!(u32::from_le_bytes(body[4..8].try_into().unwrap()), 144 * 4);
        for (k, value) in geom::IDENTITY.iter().enumerate() {
            let offset = 8 + (7 * 18 + k) * 4;
            body[offset..offset + 4].copy_from_slice(&value.to_le_bytes());
        }
        let mut tx = ((4 + meta.len() + body.len()) as u32)
            .to_le_bytes()
            .to_vec();
        tx.extend_from_slice(&(meta.len() as u32).to_le_bytes());
        tx.extend_from_slice(meta.as_bytes());
        tx.extend_from_slice(&body);
        v.accept(&tx, spans[4].offset).unwrap();
        assert_eq!(v.state().items[&7].clip, clip);
        let hash = v.state().shaders[&1].hash.unwrap();
        let code = "shader_type canvas_item; void fragment(){COLOR=vec4(1.0);}";
        g.payloads.shaders.insert(hash, code.into());
        let mut a = Applier::new(super::Viewport {
            width: 640,
            height: 360,
            ..viewport()
        });
        a.cover_walk = false;
        a.set_program(
            hash,
            ProgramEntry::Ready(
                ProgramInfo::from_meta_json(
                    1,
                    r#"{"blend":"mix","lightMode":"normal","uniforms":[],"samplers":[]}"#,
                )
                .unwrap()
                .with_code(code),
            ),
        );
        a.apply(v.state(), v.delta(), &g.payloads);
        assert!(
            a.list.draws.iter().any(|d| d.program != 0),
            "base custom program must draw"
        );
        if clip {
            assert!(a
                .list
                .draws
                .iter()
                .any(|d| d.flags & gsw_canvas_draw_list::DRAW_SCISSOR != 0));
        }
        apply_web(
            g.opts.ablation.as_mut().unwrap(),
            v.state(),
            v.delta(),
            &g.payloads,
            &mut a,
        );
        if tween {
            use fixture_core::tweens::{Begin, Event, Kind, Pose, Record, Step};
            let record = Record {
                seq: v.state().seq,
                frame: v.state().frame,
                time: 0,
                poses: vec![Pose {
                    item: 8,
                    kind: Kind::Node2d,
                    values: [
                        0., 0., 0., 1., 1., 0., 0., 0., 1., 1., 1., 1., 1., 1., 1., 1.,
                    ],
                }],
                events: vec![Event::Begin(Begin {
                    id: 1,
                    item: 8,
                    order: 1,
                    begin: 0,
                    end: 1_000_000,
                    steps: vec![Step {
                        components: vec![0],
                        start: 0,
                        duration: 1_000_000,
                        trans: 0,
                        ease: 0,
                        from: Some(vec![0.]),
                        to: vec![1.],
                    }],
                })],
            };
            a.tween_tick(v.state(), &g.payloads, 0., Some((0, &[record])));
            // Restore the projection after seeding playback; the adapter's tick is under test.
            apply_web(
                g.opts.ablation.as_mut().unwrap(),
                v.state(),
                v.delta(),
                &g.payloads,
                &mut a,
            );
        }
        g.validator = Some(v);
        g.applier = Some(a);
        assert_eq!(
            g.set_overrides(
                &[1],
                &[1., 0., 0., 1., 0., 0., 1., 1., 1., 1., 0., 0., 0., 0., 0., 0.]
            ),
            0
        );
        if tween {
            assert_eq!(g.tween_tick(500_000., false), 1);
        } else {
            assert_eq!(g.refresh_overrides(), 3);
        }
        let a = g.applier.as_ref().unwrap();
        assert!(!a.list.draws.is_empty());
        if clip {
            assert!(
                a.list
                    .draws
                    .iter()
                    .all(|d| d.flags & gsw_canvas_draw_list::DRAW_SCISSOR == 0),
                "drop:clipgroup must stay unclipped after an override walk"
            );
        } else {
            assert!(
                a.list.draws.iter().all(|d| d.program == 0),
                "plain:shader must stay builtin after an override walk"
            );
        }
    }

    #[test]
    fn group_pass_inventory_retains_consumed_surface_passes() {
        use fixture_core::{
            validate::{Options, Validator},
            wire,
        };
        let data = include_bytes!("../../../protocol/golden-16/viewports.rs16");
        let spans = wire::split_records(data, 16).unwrap();
        let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(16)).unwrap();
        v.accept(spans[1].bytes(data), spans[1].offset).unwrap();
        let mut a = Applier::new(viewport());
        a.apply(v.state(), v.delta(), &super::PayloadStore::default());
        a.settle_cover();
        let expected: Vec<_> = a
            .surfaces
            .as_ref()
            .unwrap()
            .passes()
            .map(|(list, _)| list.target.surface)
            .chain(std::iter::once(0))
            .collect();
        assert!(expected.len() > 1, "fixture must execute non-root surfaces");
        let mut saved = String::new();
        super::finish_successful_draw(&mut a, Some(&mut saved));
        assert_eq!(a.surfaces.as_ref().unwrap().passes().count(), 0);
        let evidence = format!("{{\"group_passes\":[{saved}]}}");
        assert_eq!(evidence.matches("\"surface\":").count(), expected.len());
        let mut position = 0;
        for surface in expected {
            let row = format!("{{\"surface\":{surface},");
            let offset = evidence[position..]
                .find(&row)
                .unwrap_or_else(|| panic!("missing executed surface {surface} in {evidence}"));
            position += offset + row.len();
        }
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn loading_preview_options_test() {
        use render_stream_core::apply::LoadingPlaceholder;
        assert_eq!(
            super::parse_options("{}").unwrap().loading_placeholder,
            LoadingPlaceholder::White,
        );
        for (value, expected) in [
            ("white", LoadingPlaceholder::White),
            ("none", LoadingPlaceholder::None),
        ] {
            let opts = super::parse_options(
                &format!(r#"{{"loading_placeholder":"{value}"}}"#),
            ).unwrap();
            assert_eq!(opts.loading_placeholder, expected);
        }
        for value in [r#""invalid""#, "null", "false", "1"] {
            assert!(super::parse_options(
                &format!(r#"{{"loading_placeholder":{value}}}"#),
            ).is_err());
        }
        let opts = super::parse_options(r#"{"loading_placeholder":"preview","live_protocol":21,"loading_previews":{"page":64,"region":32}}"#).unwrap();
        assert_eq!(opts.loading_placeholder, LoadingPlaceholder::Preview);
        assert_eq!(opts.loading_previews, Some(render_stream_core::meta::PreviewGrant { page:64, region:32 }));
        for input in [r#"{"loading_placeholder":"preview"}"#,
            r#"{"loading_placeholder":"preview","live_protocol":20,"loading_previews":{"page":64,"region":32}}"#,
            r#"{"loading_placeholder":"preview","live_protocol":21}"#] {
            assert!(super::parse_options(input).is_err());
        }
    }

    #[test]
    fn group_sink_is_default_on_and_can_be_disabled_at_load() {
        assert!(!super::parse_options("{}").unwrap().no_group_sink);
        assert!(super::parse_options(r#"{"groupSink":false}"#).unwrap().no_group_sink);
        assert!(!super::parse_options(r#"{"groupSink":true}"#).unwrap().no_group_sink);
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_ablation_plain_override_walk() {
        check_ablation_override_walk(false, false);
    }
    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_ablation_clip_override_walk() {
        check_ablation_override_walk(true, false);
    }
    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_ablation_plain_tween_walk() {
        check_ablation_override_walk(false, true);
    }
    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_ablation_clip_tween_walk() {
        check_ablation_override_walk(true, true);
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_resync_rejects_accumulating_surfaces() {
        use fixture_core::{validate::{Options, Validator}, wire};
        std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
        for clear in ["never", "next_frame", "always"] {
            let mut g = super::GswRs::new_without_canvas("{}").unwrap();
            let data = include_bytes!("../../../protocol/golden-16/viewports.rs16");
            let spans = wire::split_records(data, 16).unwrap();
            let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(16)).unwrap();
            let record = spans[1].bytes(data);
            let frame = wire::frame(record, spans[1].offset).unwrap();
            let meta = std::str::from_utf8(frame.meta).unwrap()
                .replace(r#""clear":"next_frame""#, r#""clear":"always""#)
                .replacen(r#""clear":"always""#, &format!(r#""clear":"{clear}""#), 1);
            let body = &record[frame.body..];
            let mut tx = ((4 + meta.len() + body.len()) as u32).to_le_bytes().to_vec();
            tx.extend_from_slice(&(meta.len() as u32).to_le_bytes());
            tx.extend_from_slice(meta.as_bytes());
            tx.extend_from_slice(body);
            v.accept(&tx, spans[1].offset).unwrap();
            let mut a = Applier::new(viewport());
            a.apply(v.state(), v.delta(), &g.payloads);
            assert!(a.surfaces.as_ref().unwrap().ids().contains(&1));
            g.validator = Some(v);
            g.applier = Some(a);
            let before = g.output_digest();
            if clear == "always" {
                assert_eq!(g.resync_executor(), 0);
            } else {
                assert_eq!(g.resync_executor(), -1);
                assert_eq!(g.error(), "resync_executor requires viewport clear=Always (surface 1)");
                assert_eq!(g.output_digest(), before, "rejection must not mutate executor inputs");
            }
        }
    }

    fn resync_scene() -> (ResolvedState, fixture_core::validate::Validator) {
        resync_scene_with_update("always")
    }

    fn resync_scene_with_update(update: &str) -> (ResolvedState, fixture_core::validate::Validator) {
        use fixture_core::{validate::{Options, Validator}, wire};
        let data = include_bytes!("../../../protocol/golden-16/viewports.rs16");
        let spans = wire::split_records(data, 16).unwrap();
        let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(16)).unwrap();
        let record = spans[1].bytes(data);
        let frame = wire::frame(record, spans[1].offset).unwrap();
        let mut meta = std::str::from_utf8(frame.meta).unwrap()
            .replace(r#""clear":"next_frame""#, r#""clear":"always""#)
            // Match the synthetic passes' modes in the validator used by restore guards.
            .replace(r#""update":"when_parent_visible""#, r#""update":"always""#)
            .replace(r#""update":"disabled""#, r#""update":"always""#);
        if update != "always" {
            meta = meta.replacen(r#""update":"always""#, &format!(r#""update":"{update}""#), 1)
                .replacen(r#""once_seq":0"#, r#""once_seq":1"#, 1);
        }
        let body = &record[frame.body..];
        let mut tx = ((4 + meta.len() + body.len()) as u32).to_le_bytes().to_vec();
        tx.extend_from_slice(&(meta.len() as u32).to_le_bytes());
        tx.extend_from_slice(meta.as_bytes());
        tx.extend_from_slice(body);
        v.accept(&tx, spans[1].offset).unwrap();
        let mut s = v.state().clone();
        let surface = s.viewports[&1].clone();
        let alias = s.textures[&3].clone();
        s.items.clear();
        s.canvases.clear();
        s.textures.clear();
        s.viewports.clear();
        let mut c = root();
        c.items = vec![10, 11, 12];
        s.canvases.insert(1, c);
        for id in 1..=3 {
            let tex = 99 + id;
            s.items.insert(9 + id, item(9 + id, ON_ROOT, resync_texture(tex)));
            let mut c = root();
            c.id = 1 + id;
            c.root = false;
            c.attached = false;
            c.items = vec![10 * (1 + id)];
            s.canvases.insert(c.id, c);
            let mut p = surface.clone();
            p.id = id;
            if id != 1 {
                p.update = fixture_core::state::ViewportUpdate::Always;
                p.once_seq = 0;
            }
            p.parent = Some(0);
            p.active_seq = id as i64;
            p.size = [32, 16];
            p.canvases = vec![ViewportCanvas { canvas: 1 + id, layer: 0, sublayer: 0 }];
            p.canvas_xforms = vec![geom::IDENTITY];
            s.viewports.insert(id, p);
            let mut t = alias.clone();
            t.id = tex;
            t.viewport = Some(id);
            s.textures.insert(tex, t);
            let parent = Parent { kind: ParentKind::Canvas, id: 1 + id };
            s.items.insert(10 * (1 + id), item(10 * (1 + id), parent,
                rect_cmds([0.0, 0.0, 32.0, 16.0], [0.0, 1.0, 0.0, 1.0])));
        }
        (s, v)
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_resync_rejects_retained_snapshots() {
        use fixture_core::state::ViewportUpdate;
        std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
        for (update, expected) in [("once", ViewportUpdate::Once), ("disabled", ViewportUpdate::Disabled)] {
            let (s, v) = resync_scene_with_update(update);
            assert_eq!(v.state().viewports[&1].update, expected);
            let mut g = super::GswRs::new_without_canvas("{}").unwrap();
            let mut a = Applier::new(viewport());
            a.apply(&s, &full_delta(&s), &g.payloads);
            assert!(a.surfaces.as_ref().unwrap().ids().contains(&1));
            super::consume_without_execute(&mut a);
            g.applier = Some(a);
            g.validator = Some(v);
            let before = g.output_digest();
            assert_eq!(g.resync_executor(), -1);
            assert_eq!(g.error(), "resync_executor cannot restore surface 1: update=once/disabled snapshot");
            assert_eq!(g.output_digest(), before, "rejection must not mutate executor inputs");
        }
    }

    fn resync_texture(id: Id) -> Commands {
        Commands { list: vec![Command::TextureRect { tex: Some(id), tile: false,
            transpose: false, rect: [0.0, 0.0, 32.0, 16.0], modulate: [1.0; 4] }],
            ..Commands::default() }
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_resync_surface_dependency_order() {
        std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
        for forward in [false, true] {
            let (mut s, v) = resync_scene();
            if forward {
                s.items.get_mut(&20).unwrap().commands = resync_texture(101);
                s.items.get_mut(&30).unwrap().commands = resync_texture(102);
            } else {
                s.items.get_mut(&30).unwrap().commands = resync_texture(100);
                s.items.get_mut(&40).unwrap().commands = resync_texture(101);
            }
            let mut g = super::GswRs::new_without_canvas("{}").unwrap();
            let mut a = Applier::new(viewport());
            for seq in 1..=3 {
                s.seq = seq;
                s.items.get_mut(&40).unwrap().modulate[0] = seq as f32 / 3.0;
                a.apply(&s, &full_delta(&s), &g.payloads);
                let order: Vec<_> = a.surfaces.as_ref().unwrap().passes()
                    .map(|(list, _)| list.target.surface).collect();
                if seq == 1 { assert_eq!(order, vec![1, 2, 3]); }
                super::consume_without_execute(&mut a);
            }
            g.applier = Some(a);
            g.validator = Some(v);
            if forward {
                assert_eq!(g.resync_executor(), -1);
                assert_eq!(g.error(), "resync_executor cannot restore surface 1: it samples a later surface");
            } else {
                assert_eq!(g.resync_executor(), 0);
            }
        }
    }

    /// Runs in a browser with a real executor, so stale parked targets and image allocations
    /// are observed in addition to the applier's lists.
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_resync_delivers_frees(canvas: web_sys::HtmlCanvasElement) {
        std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
        for same_apply in [false, true] {
            let mut baseline = Vec::new();
            for ff in [false, true] {
                let (mut s, v) = resync_scene();
                // Only A is reached. Keep its alias in the root when A is deactivated.
                s.canvases.get_mut(&1).unwrap().items = vec![10, 13];
                s.items.insert(13, item(13, ON_ROOT, resync_texture(200)));
                s.items.get_mut(&13).unwrap().xform[4] = 40.0;
                let parent = Parent { kind: ParentKind::Canvas, id: 2 };
                s.items.insert(21, item(21, parent, resync_texture(201)));
                s.canvases.get_mut(&2).unwrap().items.push(21);
                let (image_state, _, store) = synthetic();
                for id in [200, 201] {
                    let mut t = image_state.textures[&5].clone();
                    t.id = id;
                    s.textures.insert(id, t);
                }
                let mut g = super::GswRs::new(canvas.clone().into(), "{}").unwrap();
                g.payloads = store;
                let mut a = Applier::new(viewport());
                a.apply(&s, &full_delta(&s), &g.payloads);
                g.applier = Some(a);
                g.validator = Some(v);
                assert_eq!(g.prepare_executor(), 0, "{}", g.error());
                assert_eq!(g.draw(), 0, "{}", g.error());
                assert_eq!(g.executor.as_ref().unwrap().surfaces(), vec![1]);
                assert!(!g.shot().is_null());
                let initial = g.shot_buf.clone();
                g.set_no_execute(ff);
                s.seq += 1;
                s.items.remove(&13);
                s.items.remove(&21);
                s.canvases.get_mut(&1).unwrap().items = vec![10];
                s.canvases.get_mut(&2).unwrap().items = vec![20];
                s.textures.remove(&200);
                s.textures.remove(&201);
                let mut d = full_delta(&s);
                d.items_removed = vec![13, 21];
                d.textures_removed = vec![200, 201];
                if same_apply { s.viewports.get_mut(&1).unwrap().active = false; }
                g.applier.as_mut().unwrap().apply(&s, &d, &g.payloads);
                if !same_apply {
                    assert_eq!(g.draw(), 0, "{}", g.error());
                    if !ff { assert_eq!(g.last_exec.texture_frees, 2); }
                    s.seq += 1;
                    s.viewports.get_mut(&1).unwrap().active = false;
                    g.applier.as_mut().unwrap().apply(&s, &full_delta(&s), &g.payloads);
                }
                assert_eq!(g.applier.as_ref().unwrap().surfaces.as_ref().unwrap().freed(), &[1]);
                // Also cover frees in the last unmeasured apply, before its restore draw.
                if !same_apply || !ff { assert_eq!(g.draw(), 0, "{}", g.error()); }
                if ff {
                    g.set_no_execute(false);
                    assert_eq!(g.resync_executor(), 0, "{}", g.error());
                    assert_eq!(g.draw(), 0, "{}", g.error());
                    assert_eq!(g.last_exec.texture_frees, 2, "image frees must reach the executor");
                }
                assert!(g.executor.as_ref().unwrap().surfaces().is_empty(), "surface free must reach the executor");
                assert!(g.deferred_frees.textures.is_empty());
                assert!(g.deferred_frees.surfaces.is_empty());
                assert!(!g.shot().is_null());
                assert_ne!(g.shot_buf, initial, "deactivated alias must lose its old pixels");
                if ff { assert_eq!(g.shot_buf, baseline, "restore must match executed replay"); }
                else { baseline = g.shot_buf.clone(); }
                // A second restore cannot replay the deferred image frees.
                assert_eq!(g.resync_executor(), 0, "{}", g.error());
                assert_eq!(g.draw(), 0, "{}", g.error());
                assert_eq!(g.last_exec.texture_frees, 0);
            }
        }
    }

    fn check_surface_revisit(always: bool) {
        std::panic::set_hook(Box::new(|p| {
            web_sys::console::error_1(&p.to_string().into())
        }));
        use fixture_core::apply::ablation::apply_web;
        use fixture_core::{
            validate::{Options, Validator},
            wire,
        };
        let mut g = super::GswRs::new_without_canvas(r#"{"ablate":"drop:clipgroup"}"#).unwrap();
        let data = include_bytes!("../../../protocol/golden-16/viewports.rs16");
        let spans = wire::split_records(data, 16).unwrap();
        let mut v = Validator::new(spans[0].bytes(data), 8, Options::new(16)).unwrap();
        let record = spans[1].bytes(data);
        let frame = wire::frame(record, spans[1].offset).unwrap();
        let meta = std::str::from_utf8(frame.meta).unwrap();
        // Keep the vector's viewport graph and float blocks; make its surface item a clipped rect.
        let start = meta
            .find(r#""id":3,"origin":"created","parent":{"kind":"canvas","id":2}"#)
            .unwrap();
        let (prefix, item) = meta.split_at(start);
        let meta = format!(
            "{}{}",
            prefix,
            item.replace(r#""clip":false"#, r#""clip":true"#)
        )
        .replace(
            r#"{"op":"add_texture_rect","tex":5,"tile":false,"transpose":false,"f":16}"#,
            r#"{"op":"add_rect","aa":false,"f":16}"#,
        );
        let body = &record[frame.body..];
        let mut tx = ((4 + meta.len() + body.len()) as u32)
            .to_le_bytes()
            .to_vec();
        tx.extend_from_slice(&(meta.len() as u32).to_le_bytes());
        tx.extend_from_slice(meta.as_bytes());
        tx.extend_from_slice(body);
        v.accept(&tx, spans[1].offset).unwrap();
        let mut a = Applier::new(viewport());
        a.cover_walk = false;
        a.apply(v.state(), v.delta(), &g.payloads);
        assert!(!a
            .surfaces
            .as_ref()
            .unwrap()
            .applier(1)
            .unwrap()
            .list
            .draws
            .is_empty());
        apply_web(
            g.opts.ablation.as_mut().unwrap(),
            v.state(),
            v.delta(),
            &g.payloads,
            &mut a,
        );
        assert!(a
            .surfaces
            .as_ref()
            .unwrap()
            .applier(1)
            .unwrap()
            .list
            .draws
            .is_empty());
        a.list.consumed();
        a.surfaces.as_mut().unwrap().consumed();
        g.validator = Some(v);
        g.applier = Some(a);
        g.first_tx = false; // The fixture applied its first transaction directly above.
        assert_eq!(g.revisit(), 0, "no revisit reason");
        let hash = Hash([77; 32]);
        g.applier.as_mut().unwrap().defer(hash);
        g.payloads
            .shaders
            .insert(hash, "shader_type canvas_item;".into());
        assert_eq!(if always { g.reapply() } else { g.revisit() }, 1);
        assert!(g
            .applier
            .as_ref()
            .unwrap()
            .surfaces
            .as_ref()
            .unwrap()
            .applier(1)
            .unwrap()
            .list
            .draws
            .is_empty());
        // A pending transaction must keep ownership of prepare/apply.
        let state = g.validator.as_ref().unwrap().state();
        g.applier
            .as_mut()
            .unwrap()
            .prepare(state, &TxDelta::default());
        assert_eq!(g.revisit(), 0);
        assert_eq!(g.reapply(), 0);
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_ablation_surface_revisit() {
        check_surface_revisit(false);
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_ablation_surface_reapply() {
        check_surface_revisit(true);
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_backing_scale_validation_and_default_identity() {
        for scale in [0.0, -0.1, 1.01, f64::NAN, f64::INFINITY, f64::NEG_INFINITY] {
            assert!(super::check_backing_scale(scale).is_err());
        }
        for scale in [f64::MIN_POSITIVE, 0.5, 1.0] {
            assert!(super::check_backing_scale(scale).is_ok());
        }
        let mut vp = viewport();
        vp.global_xform = [1.25, -0.0, 0.25, 2.0, 15.0, -7.0];
        let full = super::backing_viewport(vp, 1.0);
        assert_eq!([full.width, full.height], [vp.width, vp.height]);
        assert_eq!(
            full.global_xform.map(f32::to_bits),
            vp.global_xform.map(f32::to_bits)
        );
        assert!(super::parse_options("{}").unwrap().backing.is_none());
    }

    #[test]
    fn query_parent() {
        use fixture_core::validate::{Options, Validator};
        use fixture_core::wire;

        std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
        let mut g = super::GswRs::new_without_canvas("{}").unwrap();
        assert_eq!(g.query_parent(11), -1.0);

        let data = include_bytes!("../../../protocol/golden-17/full.rs17");
        let spans = wire::split_records(data, 17).unwrap();
        let mut v = Validator::new(spans[0].bytes(data), 0, Options::new(17)).unwrap();
        // Sequence 9 has item 11 under item 10. The next transaction removes item 11.
        for span in &spans[1..=9] {
            v.accept(span.bytes(data), span.offset).unwrap();
        }
        g.validator = Some(v);
        g.applier = Some(Applier::new(viewport()));

        let epoch = g.query_epoch();
        assert_eq!(g.query_parent(11), 10.0);
        assert_eq!(g.query_parent(10), -1.0);
        assert_eq!(g.query_parent(u32::MAX), -1.0);
        assert_eq!(g.query_epoch(), epoch);
    }

    #[test]
    fn query_ancestry() {
        use fixture_core::validate::{Options, Validator};
        use fixture_core::wire;

        let mut g = super::GswRs::new_without_canvas("{}").unwrap();
        let ids = [11, u32::MAX, 10];
        g.query_ids(ids.len());
        g.query.ids.copy_from_slice(&ids);
        assert_eq!(g.query_ancestry(ids.len()), 0);

        let data = include_bytes!("../../../protocol/golden-17/full.rs17");
        let spans = wire::split_records(data, 17).unwrap();
        let mut v = Validator::new(spans[0].bytes(data), 0, Options::new(17)).unwrap();
        for span in &spans[1..=9] {
            v.accept(span.bytes(data), span.offset).unwrap();
        }
        g.validator = Some(v);
        g.applier = Some(Applier::new(viewport()));

        assert_eq!(g.query_ancestry(ids.len()), 3);
        assert_eq!(g.query_ancestry_ptr(), g.query.ancestry_pairs.as_ptr());
        assert_eq!(
            g.query.ancestry_pairs,
            [11.0, 10.0, 10.0, -1.0, f64::from(u32::MAX), -1.0]
        );
        assert_eq!(g.query_ancestry(1), 2);
        assert_eq!(g.query.ancestry_pairs, [11.0, 10.0, 10.0, -1.0]);
        g.validator = None;
        assert_eq!(g.query_ancestry(ids.len()), 0);
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_backing_picks_and_queries_stay_in_presentation_pixels() {
        // The Node WASM runner calls exported regressions directly.
        query_parent();
        query_ancestry();
        let mut it = item(1, ON_ROOT, rect_cmds([8.0, 4.0, 32.0, 16.0], [1.0; 4]));
        it.custom_rect = true;
        it.custom_rect_rect = [8.0, 4.0, 32.0, 16.0];
        let s = state_with(vec![it]);
        let store = PayloadStore::default();
        // Odd sizes exercise independent flooring, too; include a translated host transform.
        let mut vp = viewport();
        vp.width = 65;
        vp.height = 33;
        vp.global_xform[4] = 2.0;
        vp.global_xform[5] = 1.0;
        let mut full_row = [0.0; super::QUERY_ROW];
        for scale in [1.0, 0.5, 0.37] {
            let backing = super::backing_viewport(vp, scale);
            let ratio = super::backing_ratio(&backing, &vp);
            let mut a = Applier::new(backing);
            a.cover_walk = false;
            a.apply(&s, &full_delta(&s), &store);
            let [x, y] = super::backing_point(20.0, 12.0, ratio);
            assert_eq!(a.pick(&s, x, y), Some(1));
            a.set_pick_order(super::PickOrder::Tree);
            assert_eq!(a.pick(&s, x, y), Some(1));
            let (_, game) = a.to_game(&s, x, y).unwrap();
            assert!((f64::from(game[0]) / ratio[0] - 20.0).abs() < 0.001);
            assert!((f64::from(game[1]) / ratio[1] - 12.0).abs() < 0.001);
            let mut row = [0.0; super::QUERY_ROW];
            assert!(super::write_row(&a, &s, 1, &mut row, ratio));
            if scale == 1.0 {
                full_row = row;
            }
            for (actual, expected) in row.iter().zip(full_row) {
                assert!((actual - expected).abs() < 1.0, "scale={scale}: {row:?}");
            }
            let control = super::presentation_rect(a.query_control_rect(&s, 1).unwrap(), ratio);
            for (actual, expected) in control.iter().zip([10.0, 5.0, 32.0, 16.0]) {
                assert!((actual - expected).abs() < 1.0);
            }
            let mut values = [0.0; 16];
            values[..6].copy_from_slice(&[1.0, 0.0, 0.0, 1.0, 5.0, 3.0]);
            values[6..11].fill(1.0);
            let packed = super::backing_overrides(&values, ratio);
            a.set_overrides(&[1], &packed).unwrap();
            a.refresh_overrides(&s, &store);
            let [x, y] = super::backing_point(25.0, 15.0, ratio);
            let (hit, game) = a.to_game(&s, x, y).unwrap();
            assert_eq!(hit, Some(1));
            assert!((f64::from(game[0]) / ratio[0] - 20.0).abs() < 0.001);
            assert!((f64::from(game[1]) / ratio[1] - 12.0).abs() < 0.001);
        }
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_backing_clip_outsets_and_tree_picks_use_presentation_pixels() {
        let mut parent = item(1, ON_ROOT, rect_cmds([0.0, 0.0, 20.0, 12.0], [1.0; 4]));
        parent.clip = true;
        parent.children = vec![2];
        let child = item(
            2,
            Parent {
                kind: ParentKind::Item,
                id: 1,
            },
            rect_cmds([21.0, 3.0, 8.0, 2.0], [1.0; 4]),
        );
        let s = state_with(vec![parent, child]);
        let store = PayloadStore::default();
        let mut vp = viewport();
        vp.width = 65;
        vp.height = 33;
        let mut values = [0.0; 16];
        values[..6].copy_from_slice(&geom::IDENTITY);
        values[6..11].fill(1.0);
        values[12..16].copy_from_slice(&[2.0, 4.0, 3.0, 6.0]);
        for scale in [1.0, 0.5] {
            let backing = super::backing_viewport(vp, scale);
            let ratio = super::backing_ratio(&backing, &vp);
            if scale != 1.0 {
                assert_ne!(ratio[0], ratio[1]);
            }
            let packed = super::backing_overrides(&values, ratio);
            for i in 12..16 {
                assert_eq!(packed[i], (f64::from(values[i]) * ratio[i % 2]) as f32);
            }
            let mut a = Applier::new(backing);
            a.cover_walk = false;
            a.apply(&s, &full_delta(&s), &store);
            a.set_overrides(&[1], &packed).unwrap();
            a.refresh_overrides(&s, &store);
            a.set_hit_filters(&[2], &[1]).unwrap();
            for (x, expected) in [(22.0, Some(2)), (26.0, None)] {
                let [bx, by] = super::backing_point(x, 4.0, ratio);
                assert_eq!(a.pick_tree(&s, bx, by), expected, "scale={scale}, x={x}");
            }
        }
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_ff_preserves_no_execute_sabotage() {
        std::panic::set_hook(Box::new(|p| web_sys::console::error_1(&p.to_string().into())));
        for sabotage in [false, true] {
            let options = if sabotage { r#"{"sabotage":["no-execute"]}"# } else { "{}" };
            let mut g = super::GswRs::new_without_canvas(options).unwrap();
            g.set_no_execute(true);
            assert!(g.opts.no_execute || g.ff_no_execute);
            g.reset();
            assert!(g.ff_no_execute, "reset keeps the caller's execution toggle");
            g.set_no_execute(false);
            assert_eq!(g.opts.no_execute || g.ff_no_execute, sabotage, "ending fast-forward must preserve no-execute sabotage");
            assert_eq!(g.opts.no_execute, sabotage);
        }
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_matrix_diagnostic_options() {
        let defaults = super::parse_options("{}").unwrap();
        assert!(!defaults.no_execute);
        assert!(defaults.backing.is_none());
        let tiny = super::parse_options(r#"{"sabotage":["tiny-viewport"]}"#).unwrap();
        assert_ne!(
            tiny.exec, defaults.exec,
            "tiny-viewport must reach the executor"
        );
        let opts = super::parse_options(r#"{"sabotage":["no-execute"],"backing":"0.5"}"#).unwrap();
        assert!(opts.no_execute);
        let scaled = super::backing_viewport(viewport(), opts.backing.unwrap());
        assert_eq!([scaled.width, scaled.height], [32, 16]);
        assert_eq!(scaled.global_xform, [0.5, 0.0, 0.0, 0.5, 0.0, 0.0]);
        let full = super::backing_viewport(viewport(), 1.0);
        assert_eq!([full.width, full.height], [64, 32]);
        assert_eq!(full.global_xform, viewport().global_xform);
        let zero = super::backing_viewport(viewport(), 0.0);
        assert_eq!([zero.width, zero.height], [1, 1]);
        for scale in ["0", "-0.1", "1.1", "NaN", "inf", "bad"] {
            assert!(super::parse_options(&format!(r#"{{"backing":"{scale}"}}"#)).is_err());
        }
        let (s, mut a, store) = synthetic();
        a.apply(&s, &full_delta(&s), &store);
        let draws = a.list.draws.clone();
        assert!(!a.list.dirty.is_clean());
        super::consume_without_execute(&mut a);
        assert!(a.list.dirty.is_clean());
        assert_eq!(a.list.draws, draws);
        assert!(a.list.texture_ops.is_empty());
    }

    #[test]
    #[wasm_bindgen::prelude::wasm_bindgen]
    pub fn regression_ablation_options_and_shared_matches() {
        use fixture_core::apply::ablation::{apply_web, classify, classify_shared};
        let (s, mut a, store) = synthetic();
        let mut opts = super::parse_options(r#"{"ablate":"drop:noop,plain:shader:02"}"#).unwrap();
        a.apply(&s, &full_delta(&s), &store);
        let mut classes = classify_shared(&s, *a.viewport(), &store);
        for (id,set) in classify(&s,&mut a).items { classes.items.entry(id).or_default().extend(set); }
        let expected = opts.ablation.as_ref().unwrap().matched(&classes);
        assert_eq!(expected, vec![vec![3,4,10], vec![8]]);
        let selector = opts.ablation.as_mut().unwrap();
        apply_web(selector, &s, &full_delta(&s), &store, &mut a);
        assert!(selector.json().contains("\"first_item_ids\":[3,4,10]"));
        assert!(super::parse_options(r#"{"ablate":"plain:noop"}"#).is_err());
        assert!(super::parse_options("{}").unwrap().ablation.is_none());
    }
}

#[cfg(test)]
mod trigger_item_tests {
    use super::trigger_item;

    #[test]
    fn trigger_item_resolves_only_while_the_drawn_items_are_current() {
        let lookup = |row: u32| (row == 4).then_some(77);
        assert_eq!(trigger_item((2, 9), (2, 9), 4, lookup), Some(77));
        assert_eq!(trigger_item((2, 9), (2, 9), 5, lookup), None);
        // An item freed since the draw (epoch moved), or a replaced applier (generation moved).
        assert_eq!(trigger_item((2, 9), (2, 10), 4, lookup), None);
        assert_eq!(trigger_item((2, 9), (3, 0), 4, lookup), None);
        assert_eq!(trigger_item((2, 9), (3, 9), 4, lookup), None);
        assert_eq!(trigger_item((2, 9), (2, 9), u32::MAX, |_| Some(1)), None);
    }
}

#[cfg(test)]
mod policy_tests {
    use super::*;

    #[test]
    fn policy_json_defaults_steps_and_errors() {
        let off = parse_policy("{}").unwrap();
        assert_eq!(off.shader_time, ShaderTime::Live);
        assert_eq!(off.damage, DamagePreset::Off);
        assert_eq!(off.caps, ExecCaps::DAMAGE);
        let p =
            parse_policy(r#"{ "shader_time": {"quantised": 20}, "damage": "stepped" }"#).unwrap();
        assert_eq!(p.shader_time, ShaderTime::Quantised { hz: 20 });
        assert_eq!(p.damage, DamagePreset::Stepped);
        assert_eq!(
            parse_policy(r#"{"shader_time":{"quantised":0}}"#)
                .unwrap()
                .shader_time,
            ShaderTime::Live
        );
        assert_eq!(
            parse_policy(r#"{"shader_time":"pinned"}"#)
                .unwrap()
                .shader_time,
            ShaderTime::Pinned
        );
        for json in [
            r#"{"caps":1}"#,
            r#"{"unknown":0}"#,
            r#"{"damage":"sttaic"}"#,
            r#"{"shader_time":{"quantised":65536}}"#,
            r#"{"shader_time":{"quantised":-1}}"#,
            r#"{"shader_time":{"quantised":20.5}}"#,
            r#"{"shader_time":{"quantised":020}}"#,
            r#"{"shader_time":{"quantised":20,"extra":0}}"#,
            r#"{"damage":"off","damage":"static"}"#,
            r#"{"damage":"off",}"#,
            r#"{"shader_time":true}"#,
            r#"{"shader_time":{"quantised":20}"#,
        ] {
            assert!(parse_policy(json).is_err(), "accepted {json}");
        }
    }

    #[test]
    fn nested_policy_and_legacy_damage_share_state() {
        let p =
            parse_policy_options(r#"{"damage_redraw":true,"policy":{"damage":"off"}}"#).unwrap();
        assert_eq!(p.damage, DamagePreset::Off);
        let p = parse_policy_options(r#"{"damage_redraw":true}"#).unwrap();
        assert_eq!(p.damage, DamagePreset::Static);
        assert!(parse_policy_options(r#"{"policy":{"extra":true}}"#).is_err());
    }

    #[wasm_bindgen]
    pub fn regression_policy_json() {
        policy_json_defaults_steps_and_errors();
    }

    #[wasm_bindgen]
    pub fn regression_policy_options() {
        nested_policy_and_legacy_damage_share_state();
    }

    #[wasm_bindgen]
    pub fn item_respecification_reaches_executor(canvas: JsValue) {
        let mut g = GswRs::new(canvas, "{}").unwrap();
        assert!(!g.opts.exec.respecify_items);

        g.set_respecify_items(true);
        assert_eq!(g.prepare_executor(), 0, "{}", g.error);
        assert!(g.executor.as_ref().unwrap().options().respecify_items);

        g.set_respecify_items(false);
        assert!(!g.executor.as_ref().unwrap().options().respecify_items);
        g.set_respecify_items(true);
        assert!(g.executor.as_ref().unwrap().options().respecify_items);
    }

    #[wasm_bindgen]
    pub fn damage_limits_reach_executor(canvas: JsValue) {
        let mut g = GswRs::new(canvas, r#"{"policy":{"damage":"stepped"}}"#).unwrap();
        g.set_damage_limits(Some(2), None, Some(f32::INFINITY)).unwrap();
        assert_eq!(g.prepare_executor(), 0, "{}", g.error);
        let limits = g.executor.as_ref().unwrap().options().damage_limits.unwrap();
        assert_eq!(limits.regions_max, Some(2));
        assert_eq!(limits.calls_max, Some(f32::INFINITY));

        g.set_damage_limits(None, Some(0.3), None).unwrap();
        let options = g.executor.as_ref().unwrap().options();
        assert_eq!(options.damage_limits.unwrap().area_max, Some(0.3));
        assert_eq!(options.damage_preset, DamagePreset::Stepped);
        g.set_damage_redraw(false);
        g.set_damage_redraw(true);
        let options = g.executor.as_ref().unwrap().options();
        assert_eq!(options.damage_limits.unwrap().area_max, Some(0.3));
        g.set_damage_limits(None, None, None).unwrap();
        assert_eq!(g.executor.as_ref().unwrap().options().damage_limits, None);
    }

    #[test]
    fn damage_limits_setter_validates_clears_and_survives_policy_changes() {
        let mut g = GswRs::new_without_canvas("{}").unwrap();
        assert_eq!(g.opts.exec.damage_limits, None);
        g.set_damage_limits(Some(1), Some(0.25), Some(f32::INFINITY)).unwrap();
        let set = g.opts.exec.damage_limits;
        assert_eq!(
            set,
            Some(PlanLimits {
                regions_max: Some(1),
                area_max: Some(0.25),
                calls_max: Some(f32::INFINITY),
            })
        );
        for (regions, area, calls) in [
            (Some(0), None, None),
            (Some(65), None, None),
            (None, Some(0.0), None),
            (None, Some(f32::NAN), None),
            (None, Some(f32::INFINITY), None),
            (None, None, Some(-1.0)),
            (None, None, Some(f32::NAN)),
        ] {
            assert!(g.set_damage_limits(regions, area, calls).is_err());
            assert_eq!(g.opts.exec.damage_limits, set);
        }
        g.set_damage_redraw(true);
        g.set_policy(r#"{"damage":"stepped"}"#).unwrap();
        assert_eq!(g.opts.exec.damage_preset, DamagePreset::Stepped);
        assert_eq!(g.opts.exec.damage_limits, set);
        g.set_damage_limits(None, None, None).unwrap();
        assert_eq!(g.opts.exec.damage_limits, None);
    }

    #[wasm_bindgen]
    pub fn regression_policy_shims_and_atomic_setter() {
        let mut g =
            GswRs::new_without_canvas(r#"{"policy":{"shader_time":"pinned","damage":"static"}}"#)
                .unwrap();
        assert_eq!(g.opts.policy.shader_time, ShaderTime::Pinned);
        assert!(g.opts.exec.damage);
        assert_eq!(g.policy_caps(), ExecCaps::DAMAGE);
        g.applier = Some(Applier::new(Viewport {
            width: 64,
            height: 32,
            clear: [0.0; 4],
            global_xform: geom::IDENTITY,
            cull_mask: u32::MAX,
            format: Format::Rgba8,
        }));
        g.pinned_shader_time = Some(3.5);
        g.set_static_shaders(false);
        assert_eq!(g.opts.policy.shader_time, ShaderTime::Live);
        assert_eq!(g.pinned_shader_time, None);
        g.set_static_shaders(true);
        assert_eq!(g.opts.policy.shader_time, ShaderTime::Pinned);
        assert_eq!(
            g.applier.as_ref().unwrap().policy.shader_time,
            ShaderTime::Pinned
        );
        g.set_damage_redraw(false);
        assert_eq!(g.opts.policy.damage, DamagePreset::Off);
        g.set_policy(r#"{"shader_time":{"quantised":20},"damage":"stepped"}"#)
            .unwrap();
        assert_eq!(g.opts.policy.shader_time, ShaderTime::Quantised { hz: 20 });
        assert_eq!(g.opts.policy.damage, DamagePreset::Stepped);
        assert_eq!(g.applier.as_ref().unwrap().policy, g.opts.policy);
        assert!(g.opts.exec.damage);
        assert_eq!(g.opts.exec.damage_preset, DamagePreset::Stepped);
        let saved = g.opts.policy;
        assert!(g.set_policy(r#"{"unknown":1}"#).is_err());
        assert_eq!(g.opts.policy, saved);
        g.set_policy("{}").unwrap();
        assert_eq!(g.opts.policy.shader_time, ShaderTime::Live);
        assert_eq!(g.opts.policy.damage, DamagePreset::Off);
        assert!(!g.opts.exec.damage);
        assert_eq!(g.opts.exec.damage_preset, DamagePreset::Off);
    }
}

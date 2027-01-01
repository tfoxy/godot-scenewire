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

mod api;
mod bench;
mod opts;
pub use bench::*;
use bench::performance_now;
use opts::*;
mod damage_oracle;
mod program_hold;
mod prefix_memo;
mod static_background;
mod static_stats;
#[cfg(feature = "world3d")]
mod world3d;
#[cfg(feature = "world3d")]
pub use world3d::DRAW_LOST;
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
        if !px.can_release_pixels(&hash, &store.particles.precise) || surface_resident(a, &hash) {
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

/// `canvas2d`: before an execute, queue the lower levels the store holds for the textures drawn
/// with a mipmap filter, and ask the shell for the bodies it no longer holds.
fn settle_levels(
    a: &mut Applier,
    store: &PayloadStore,
    accepted: Option<&Validator>,
    fallback: &mut String,
) {
    a.settle_levels(store);
    let mut fetches = a.take_level_fetches();
    // A body the newest state no longer names leaves with its texture, or only stands in for newer content.
    if let Some(v) = accepted {
        fetches.retain(|h| v.names_contains(h));
    }
    if !fetches.is_empty() {
        append_fallback(fallback, Vec::new(), fetches);
    }
}

/// Adds `refused` and `replacements` to the two lines of `take_upload_fallback`'s text.
fn append_fallback(fallback: &mut String, refused: Vec<Hash>, replacements: Vec<Hash>) {
    let encode =
        |hashes: Vec<Hash>| -> String { hashes.into_iter().map(|hash| hash.to_hex()).collect() };
    let earlier = std::mem::take(fallback);
    let (r, p) = earlier.split_once('\n').unwrap_or_default();
    *fallback = format!("{r}{}\n{p}{}", encode(refused), encode(replacements));
}

fn restore_applier(
    queue: &mut ReleaseQueue,
    a: &mut Applier,
    store: &PayloadStore,
    limit: u32,
    backing: Option<(Viewport, f64)>,
) -> bool {
    queue.clear();
    a.restore_for_executor(store, limit, backing)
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
/// full transaction: no apply, no ack.
pub const ACCEPT_HELD: i32 = 4;
/// a /13 `item_meta` record. The validator holds it for
/// the transaction it describes; nothing to apply, nothing to ack, not a transaction. GSW's
/// receivers do not opt in, so this only keeps a stream that carries the records playable.
pub const ACCEPT_ITEM_META: i32 = 5;
/// A /15 `resource_hint` record (render-stream.md "Resource hint and unhint records"), now in the validator's
/// hint table: nothing to apply, nothing to ack, not a transaction. `hint_json` reads it.
pub const ACCEPT_TWEEN: i32 = 8;
pub const ACCEPT_LOADING_PREVIEW: i32 = 9;
pub const ACCEPT_FLIPBOOK: i32 = 10;
/// An `input_echo_ready` or associated `input_echo` record (render-stream.md "Input echo"):
/// nothing to apply, nothing to ack, not a transaction.
pub const ACCEPT_INPUT_ECHO: i32 = 11;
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
    #[cfg(feature = "world3d")] world: &mut world3d::World3d,
) -> Result<ExecStats, ExecError> {
    #[cfg(feature = "world3d")]
    let world = world.frame(x)?;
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
    #[cfg(feature = "world3d")]
    let execute = |x: &mut CanvasItemsExecutor,
                   root: &gsw_canvas_draw_list::DrawList,
                   passes: &[SurfacePass<'_>],
                   freed: &[u32]| match &world {
        Some(world) => x.execute_frame_world(root, passes, freed, world),
        None => execute(x, root, passes, freed),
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

#[cfg(test)]
fn backing_viewport(viewport: Viewport, scale: f64) -> Viewport {
    viewport.backing(scale)
}

// Use the actual floored dimensions, independently per axis, rather than the requested scale.
fn backing_ratio(backing: &Viewport, presentation: &Viewport) -> [f64; 2] {
    if backing.width == presentation.width && backing.height == presentation.height {
        return [1.0, 1.0];
    }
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
    scale_backing_overrides(&mut out, ratio);
    out
}

fn scale_backing_overrides(values: &mut [f32], ratio: [f64; 2]) {
    if ratio != [1.0, 1.0] {
        for row in values.chunks_exact_mut(16) {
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
    /// Whether the caller configured live transport for render-stream/24.
    live_configured: bool,
    /// the shell runs the KTX2 transcoder worker, so
    /// the default `texture_encodings` lists `uastc` (`block,uastc,decoded`).
    transcoder: bool,
    /// Fetch and use the opacity proofs of the variants the session lists. The transcoder implies it.
    opacity_maps: bool,
    /// G8kb (D6): `RS_RECEIVER_VARIANT_POLICY=keep|upgrade`; None is this receiver's default
    /// (upgrade where the context has neither bptc nor s3tc, the phone class, else keep).
    variant_policy: Option<bool>,
    /// The context limit supplied by a caller before the session starts.
    max_texture_side: Option<i64>,
    /// W11c (G7kh's rule on the wasm side): `RS_RECEIVER_LOG=summary` keeps no per-transaction
    /// evidence (no applied.json rows, mesh rows or parameter log), only running totals, so a
    /// long live run's wasm heap is bounded by the state.
    summary_log: bool,
    /// W11c receiver sabotages (the W11c row): `ignore-released` (the store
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
    /// W13c: the /13 decoder sabotage `no-predict-reset` (
    /// "Sabotages"): a full does not reset the prediction history, so the first full after units
    /// exist fails `predict-check` (rs-core `Options::no_predict_reset`).
    no_predict_reset: bool,
    /// render-stream/16 (viewport-surfaces-design.md D3): the `viewports` core option off
    /// (`"viewports":false`): the viewport table is applied, no surface pass is built, and every
    /// viewport texture samples transparent (stat `surfaces_skipped`).
    no_viewports: bool,
    client_tweens: bool,
    loading_previews: Option<render_stream_core::meta::PreviewGrant>,
    parameters_only: bool,
    client_flipbooks: bool,
    loading_placeholder: render_stream_core::apply::LoadingPlaceholder,
    /// Client-only root clear override; neither the session nor offscreen surfaces change.
    transparent_clear: bool,
    /// Diagnostics: apply without submitting GL work, or scale only the root backing.
    no_execute: bool,
    backing: Option<f64>,
    /// The session is a rigid3d version 3 one.
    #[cfg(feature = "world3d")]
    rigid3d: bool,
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
    /// Framing has started, so stream diagnostics are available.
    framed_stream: bool,
    spans: Vec<RecordSpan>,
    validator: Option<Validator>,
    movement: Option<Box<render_stream_core::apply::movement::Movement>>,
    static_background: Option<static_background::Background>,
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
    /// This context rejected an ASTC upload: it states and selects no ASTC, reconnects included.
    astc_stopped: bool,
    /// The one `getError` read owed to the first ASTC uploads of a session or restored context.
    astc_checked: bool,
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
    /// `float-texture-quantized` caveat of its evidence.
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
    reported_lights: HashSet<Id>,
    prev_unsupported: HashSet<(Box<str>, Option<Id>, &'static str)>,
    /// Receiver-typed reasons already reported (each once, at its first transaction).
    typed_seen: HashSet<&'static str>,
    /// G7s: the custom shaders the accepted transaction names that have no program yet.
    pending: Vec<(Id, Hash, ShaderSource)>,
    pending_lit_start: usize,
    lit_links: Vec<(u32, LitLink)>,
    /// Shaders a budgeted client has not defined yet (omitted via `mark_linking`).
    held: HeldPrograms<Hash, ShaderSource>,
    /// The next executor program id (one per transpiled shader code hash).
    next_program: u32,
    /// J1 (`set_async_programs`): `define_program` links without reading the status and
    /// `poll_programs` registers each program once its link settled.
    async_programs: bool,
    /// The programs begun and not settled: executor id, code hash, metadata.
    linking: Vec<(u32, Hash, ProgramInfo)>,
    /// Translation features of the grant, including canvas maps and lighting.
    linking_canvas2d: u8,
    /// The canvas2d version in the live hello, zero when absent.
    canvas2d_offered: u8,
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
    /// Input echo (render-stream.md "Input echo"): this connection's matcher, fed by the ready
    /// and echo records `live_accept` takes.
    echo: render_stream_core::input_echo::Matcher,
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
    #[cfg(feature = "world3d")]
    world3d: world3d::World3d,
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
        "shader-global-unavailable" => "gsw-shader-global",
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

#[cfg(test)]
mod typed_reason_tests {
    #[test]
    fn a_missing_global_is_typed_as_the_refusal_its_program_carries() {
        use render_stream_core::apply::{globals::SHADER_GLOBAL, ApplyShortcut};
        assert_eq!(
            super::typed_reason(ApplyShortcut::ShaderGlobal.as_str()),
            Some(SHADER_GLOBAL)
        );
    }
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

enum LitLink {
    Builtin(bool),
    Custom(Id, Hash, ProgramInfo),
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
    fn session_backing(&mut self, presentation: Viewport, limit: u32) -> Viewport {
        self.presentation_viewport = Some(presentation);
        let viewport = presentation.limited_backing(self.opts.backing.unwrap_or(1.0), limit);
        self.presentation.target = [viewport.width, viewport.height];
        viewport
    }

    fn restore_executor(&mut self, limit: u32) {
        let a = self.applier.as_mut().unwrap();
        let backing = self.presentation_viewport.map(|p| (p, self.opts.backing.unwrap_or(1.0)));
        if !restore_applier(&mut self.opacity_resolve, a, &self.payloads, limit, backing) {
            return;
        }
        let viewport = *a.viewport();
        self.viewport = Some(viewport);
        self.presentation.target = [viewport.width, viewport.height];
        if let Some(presentation) = self.presentation_viewport {
            let ratio = backing_ratio(&viewport, &presentation);
            static_background::install_current(
                self.static_background.as_ref(),
                self.validator.as_ref(),
                self.movement.as_deref(),
                a,
                &self.presentation_overrides,
                ratio,
            ).expect("validated presentation overrides");
        }
        if let Some(v) = &self.validator {
            a.reapply(v.state(), &self.payloads);
        }
    }


    fn new_with_canvas(canvas: GlCanvas, options: &str) -> Result<Self, JsValue> {
        let opts = parse_options(options).map_err(|e| JsValue::from_str(&e))?;
        let mut payloads = PayloadStore::default();
        if opts.parameters_only {
            payloads.disable_shader_source();
        }
        if opts.opacity_maps {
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
            framed_stream: false,
            spans: Vec::new(),
            validator: None,
            movement: None,
            static_background: None,
            applier: None,
            previous_applier: None,
            retired_textures: BTreeSet::new(),
            pinned_shader_time: None,
            executor: None,
            draw_loss: None,
            oracle: None,
            delivery: DeliveryReport::default(),
            astc_stopped: false,
            astc_checked: false,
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
            reported_lights: HashSet::new(),
            prev_unsupported: HashSet::new(),
            typed_seen: HashSet::new(),
            pending: Vec::new(),
            pending_lit_start: 0,
            lit_links: Vec::new(),
            held: HeldPrograms::default(),
            next_program: 1,
            async_programs: false,
            linking: Vec::new(),
            linking_canvas2d: 0,
            canvas2d_offered: 0,
            param_log: Vec::new(),
            rx: Vec::new(),
            rx_offset: 0,
            live: false,
            predict_await_full: false,
            predict_failures: 0,
            predict_dropped: 0,
            echo: Default::default(),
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
            #[cfg(feature = "world3d")]
            world3d: world3d::World3d::default(),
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

    /// The caller supplies its context's compressed upload limit before starting a session, and
    /// again when the context may have another. Zero leaves delivery selection unconstrained. A
    /// running session takes a smaller limit now and a larger one never: its hello stated the old
    /// one. Returns like `draw`.
    pub fn set_max_texture_side(&mut self, side: u32) -> i32 {
        self.opts.max_texture_side = (side > 0).then_some(i64::from(side));
        let (Some(v), Some(a)) = (self.validator.as_ref(), self.applier.as_mut()) else {
            return 0;
        };
        if side == 0 {
            return 0;
        }
        a.max_texture_side = side;
        if a.delivery.max_texture_side.is_some_and(|known| known <= i64::from(side)) {
            return 0;
        }
        let (refused, mut replacements) = a.refuse_oversized_uploads(v.state(), side);
        replacements.retain(|hash| !self.payloads.has_pixels(hash));
        self.set_upload_fallback(refused, replacements)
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
        let limit = self.applier.as_ref().map_or(0, |a| a.max_texture_side);
        let viewport = presentation.limited_backing(scale, limit);
        self.viewport = Some(viewport);
        self.presentation.target = [viewport.width, viewport.height];
        let ratio = self.backing_ratio();
        if let Some(a) = self.applier.as_mut() {
            a.set_viewport(viewport);
            static_background::install_current(
                self.static_background.as_ref(),
                self.validator.as_ref(),
                self.movement.as_deref(),
                a,
                &self.presentation_overrides,
                ratio,
            )
            .map_err(|e| JsValue::from_str(&e))?;
        }
        // Prepared transactions absorb the invalidation in their own apply. Otherwise refresh
        // now so the next draw has the resized rows even when no host transaction arrives.
        self.reapply();
        Ok(())
    }

    /// Requested scale and effective backing and presentation dimensions (zero before adopting a session).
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

    /// J1: `define_program` from now on begins the link and returns at once (0: begun, as
    /// registered), and the program is registered by the `poll_programs` call that finds its link
    /// settled; until then the shader is not pending and what its materials draw is omitted
    /// (`Applier::mark_linking`). The live client turns it on; file mode keeps the synchronous
    /// definition, so a replay draws every program from its first apply.
    pub fn set_async_programs(&mut self, on: bool) {
        self.async_programs = on;
    }

    /// A live session may grant only the offered version (zero for no offer).
    /// A recording accepts version 1 or 2 by its session record.
    pub fn set_canvas2d_offer(&mut self, offered: u8) {
        self.canvas2d_offered = offered;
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
        self.restore_executor(self.executor.as_ref().map_or(0, CanvasItemsExecutor::max_texture_side));
        let a = self.applier.as_mut().unwrap();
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
mod live_reset_browser_tests;

#[cfg(test)]
mod ablation_tests;

#[cfg(test)]
mod trigger_item_tests;

#[cfg(test)]
mod policy_tests;

#[cfg(test)]
mod mips_tests;

#[cfg(all(test, feature = "world3d"))]
mod world3d_tests;

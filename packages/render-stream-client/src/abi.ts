// The wasm ABI of `rs-gsw-wasm` (render-stream/web/gsw-rs/src/lib.rs, wasm-bindgen
// `--target web`): the interface used by the client, including accept codes and the stats block.

export interface UploadFallback {
  refused: string[];
  replacements: string[];
}

export function takeUploadFallback(core: GswRs): UploadFallback | undefined {
  const payloads = core.take_upload_fallback?.();
  if (!payloads) return undefined;
  const [refused, replacements] = payloads.split("\n");
  const hashes = (line: string) => line.match(/.{64}/g) ?? [];
  return { refused: hashes(refused), replacements: hashes(replacements) };
}

/** The wasm-bindgen surface of `rs-gsw-wasm` (web/gsw-rs/src/lib.rs). */
export interface GswRs {
  alloc_recording(len: number): number;
  load(len: number): number;
  start(): number;
  /** Compressed texture selection limit from the adopted context. Zero clears it. */
  /** A smaller limit applies to the running session. Returns like `draw`. */
  set_max_texture_side?(side: number): number;
  /** Context-only preparation before a session; absent on older cores. */
  prepare_executor?(): number;
  /** One builtin per existing frame tick: 0 done, 1 more, -1 error. */
  prepare_step?(): number;
  accept(index: number): number;
  needed_count(): number;
  needed_ptr(): number;
  needed_kinds_ptr(): number;
  parameters_only?(): boolean;
  enable_movement?(): void;
  movement_request?(json: string): string;
  needed_flipbook_count?(): number;
  alloc_payload(len: number): number;
  provide(len: number): number;
  /** Verify and decode a payload on arrival / provide the next needed one from there. */
  stage_payload(len: number, hash: string): number;
  /** Kind and decoded residency bytes, comma separated; absent on older cores. */
  staged_info?(hash: string): string;
  provide_staged(): number;
  /** A payload staged as its body arrives, piece by piece, in its own buffer: begin (the id,
   * or -1), per piece a pointer then a commit (hashed there), then finish (verify, decode,
   * stage; -1 on a refusal) or abort. `stream_count` is the streams open. */
  stream_begin(hash: string, sizeHint: number): number;
  /** The worker hashed the exact, exclusively owned body these chunks come from. Rust still
   * checks the digest against the main thread's requested hash at finish. Older cores hash. */
  stream_begin_hashed?(hash: string, digest: string, sizeHint: number): number;
  stream_chunk_ptr(id: number, len: number): number;
  stream_commit(id: number, len: number): number;
  stream_finish(id: number): number;
  stream_abort(id: number): void;
  stream_count(): number;
  /** A KTX2 (uastc) payload: verified, transcoded in the worker, staged; or refused. */
  is_ktx2(hash: string): boolean;
  stage_ktx2(len: number, hash: string): number;
  stage_transcoded(len: number, hash: string, format: string): number;
  /** Stage a transcode of a KTX2 fetched over the session's resource path. */
  stage_http_transcoded?(len: number, hash: string, format: string): number;
  /** A resident KTX2 can outlive the accepted texture entry during context restore. */
  is_restore_ktx2?(hash: string): boolean;
  stage_restore_ktx2?(len: number, hash: string): number;
  stage_restore_transcoded?(len: number, hash: string, format: string): number;
  transcode_failed(hash: string): number;
  /** Refuse the variant and defer its replacements in the current state. Returns only missing
   * replacement hashes (consecutive 64-character hex names). */
  transcode_failed_current?(hash: string): string;
  payload_verify_json(): string;
  apply(): number;
  /** 1 when uploads were refused, 0 on a normal draw, -1 on an error, and with the `rigid3d`
   * option -2 when the context was lost and nothing was shown. */
  draw(): number;
  /** `submitted` was handed to the transport, so the next picture may arrive. 3D cores only. */
  rigid3d_submitted?(): void;
  /** Use no ASTC from here on: its upload failed. Returns like `draw`. */
  stop_astc?(): number;
  /** An ASTC upload was rejected, so later hellos must not offer it. */
  astc_stopped?(): boolean;
  /** Two lines of consecutive 64-character hashes: refused, then missing replacements. */
  take_upload_fallback?(): string;
  lat_gpu_hooks?(start: () => void, end: () => void): void;
  lat_take?(): Float64Array;
  /** GLJ: `{arena, shared}`, the texture bytes the last draw took from the draw list's byte arena
   * (copied by apply) and from the payload store's own bytes (shared). */
  last_upload_bytes_json(): string;
  stats_ptr(): number;
  /** Stats block size in bytes. Absent on older cores, which expose only the 33-word prefix. */
  stats_len?(): number;
  /** Measure each accepted transaction's motion (`motion_ptr`), or stop. Optional: a core built
   * before it has neither method, and the client then reads no motion facts. */
  set_motion?(on: boolean): void;
  set_damage_redraw?(on: boolean): void;
  /** Damage planner limits override; an undefined argument keeps the preset's value, all three
   * undefined clear it. `callsMax` Infinity is no limit. Throws for out-of-range values. */
  set_damage_limits?(
    regionsMax?: number,
    areaMax?: number,
    callsMax?: number,
  ): void;
  set_respecify_items?(on: boolean): void;
  set_cover_tiles?(on: boolean): void;
  set_release_uploaded(on: boolean): void;
  release_step(budgetPx: number): number;
  /** Local root resolution; absent on older cores. Throws for a scale outside (0, 1]. */
  set_backing_scale?(scale: number): void;
  backing_info?(): string;
  /** The motion facts block (`MOTION_FIELDS`) of the last accepted transaction. */
  motion_ptr?(): number;
  /** The motion facts block's size in bytes. Optional: a core without it has only the first four
   * fields (no animation measures). */
  motion_len?(): number;
  digest(): number;
  poll_fence(): number;
  shot(): number;
  target_width(): number;
  target_height(): number;
  error(): string;
  session_meta(): string;
  /** `{texture_encodings, gpu_formats, gpu_formats_detected, gpu_format_mask}` after start. */
  delivery_json(): string;
  // The window this receiver presents into, and how it adopted the session's presentation.
  set_window(width: number, height: number): void;
  presentation_json(): string;
  state_dump(): string;
  applied_json_parts(): string;
  evidence_json(): string;
  shader_params_jsonl(): string;
  pending_shaders(): number;
  pending_lit?(i: number): boolean;
  pending_hash(i: number): string;
  pending_shader_id(i: number): bigint;
  pending_withheld(i: number): boolean;
  pending_code(i: number): string | undefined;
  provide_library(i: number, len: number): number;
  define_program(
    i: number,
    glsl: string,
    meta: string,
    vertexGlsl: string,
  ): number;
  refuse_program(i: number, reason: string, detail: string): number;
  /** Hold a shader this call's define budget did not reach; its materials stay omitted.
   * Optional: older cores define every pending shader in the same call. */
  hold_program?(i: number): number;
  /** J1: `define_program` begins the link without reading its status, and `poll_programs`
   * registers each program once its link settled (until then its materials' draws are omitted).
   * Optional: a core built before it defines every program synchronously. */
  set_async_programs?(on: boolean): void;
  /** The version of the `canvas2d` grant offered in hello, zero if absent. A
   * recording (no live session) accepts it by its session record. Optional: an older core
   * refuses every granted session. */
  set_canvas2d_offer?(offered: 0 | 1 | 2 | 3): void;
  /** Pin material TIME; optional so older glue ignores the client option. */
  set_static_shaders?(on: boolean): void;
  set_static_background?(on: boolean): void;
  set_draw_batching?(mask: number): void;
  /** J1: an apply of no change over the same state, taking emitter buffers set since the last
   * (1: applied). Optional: a core built before it. */
  reapply?(): number;
  /** J1: settle the begun links (once per frame callback, before its applier run): `ready |
   * (failed << 16)`, 0 when nothing settled. */
  poll_programs?(): number;
  pending_lighting?(): boolean;
  // Live mode.
  rx(len: number): number;
  /** The receive buffer's current pointer (after `decode_rx`; `rx()` may have grown it). */
  rx_ptr(): number;
  live_session(len: number, version: number): number;
  live_accept(len: number): number;
  /** Validated host capture time of the last accepted transaction, when available. */
  transaction_time_us?(): number | undefined;
  last_digest_ptr(): number;
  live_rebuild(): number;
  /** A coding resync skipped transactions; the next full may jump the seq. */
  transport_skip(): void;
  dispose_json(): string;
  live_reset(keepPayloads: boolean): number;
  memory_hashes(): string;
  // The in-place context restore.
  restore_missing(): string;
  restore_take(hash: string): number;
  /** The bounded resource hold: a needed payload the apply goes without (0, or -1 `error`). */
  defer_payload(hash: string): number;
  names_mask(hashesHex: string): Uint8Array;
  drop_staged(hash: string): boolean;
  restore_unavailable(hash: string): number;
  /** The deferred payloads now in the store made drawable with no transaction (1: applied). */
  revisit(): number;
  deferred_count(): number;
  /** Whether a payload is staged (verified on arrival, not yet in the store). */
  is_staged(hash: string): boolean;
  restore_json(): string;
  // Live mode's residency and budget.
  residency_json(): string;
  cover_json?(): string;
  /** W11c: "" when a GET of the hash is allowed, else the `inline-fetch-zero` refusal. */
  check_fetch(hash: string): string;
  // PM6b: /12 GPU particles (particles.ts).
  particles_sync(): string;
  /** Output curve arena from the last sync (optional for cores with inline curve JSON). */
  particles_curves_ptr?(): number;
  shader_time(): number;
  particles_set(id: number, data: Float32Array): void;
  /** The scratch buffer `particles_set_scratch` takes (optional: a core built before it). */
  particles_scratch?(floats: number): number;
  particles_set_scratch?(id: number, floats: number): void;
  // Client extensions (render-stream.md "Item metadata record").
  item_meta_json(): string;
  // Resource hints (render-stream.md "Resource hint and unhint records"); only a `resourceHints`
  // client calls these.
  /** The hint or unhint record just accepted: its meta JSON as received. */
  hint_json(): string;
  /** Bit 0: the payload is in the store or staged; bit 1: the accepted state names it. */
  hint_state(hash: string): number;
  /** The selected hinted payload as {hash, encoding, bytes}, or "". Older cores lack it. */
  hint_select?(hash: string): string;
  /** Input echo (render-stream.md "Input echo"): one JSON operation on the connection's
   * matcher, answered in JSON (rs-core `input_echo::call`). Older cores lack it. */
  input_echo?(op: string): string;
  /** The hinted hashes the last accepted transaction's upserted textures carry (64 hex each,
   * concatenated). */
  hint_refs(): string;
  set_log_removed(on: boolean): void;
  take_removed(): Uint32Array;
  /** Whole override table, 16 floats per id; last four are clip outsets (L/T/R/B). */
  set_overrides(ids: Uint32Array, vals: Float32Array): number;
  /** Recognizes the raise flag in the packed override hold mode. */
  override_raise_supported?(): boolean;
  refresh_overrides(): number;
  /** Cached-subtree support; older wasm treats hold value 2 as frozen. */
  invalidate_static?(id: number): boolean;
  static_cache_json?(): string;
  tweens_active?(): boolean;
  tween_tick?(localUs: number, picture: boolean): number;
  flipbook_tick?(localUs: number, picture: boolean): number;
  tween_diagnostics_json?(): string;
  query_display_transform?(id: number): number;
  /** The item parent id, or -1 when there is no item parent or no item. */
  query_parent?(id: number): number;
  /** Walk the ancestry of the first `n` batch ids and return the number of pairs. */
  query_ancestry?(n: number): number;
  /** Address of the ancestry's f64 pairs (`[id, parent]`, -1 for no parent). */
  query_ancestry_ptr?(): number;
  /** 1 when the item's row was written at `query_item_ptr()` (14 f64), 0 for no such item. */
  query_item(id: number): number;
  query_item_ptr(): number;
  /** 1 visible, 0 not, 2 no such item. */
  item_visible(id: number): number;
  /** Room for a batch of `n` u32 ids; returns its address. */
  query_ids(n: number): number;
  /** The batch's rows (14 f64 per id); returns their address. */
  query_items(n: number): number;
  /** The batch's visibility bytes (1, 0, 2 as `item_visible`); returns their address. */
  items_visible(n: number): number;
  /** Moves whenever an item query may answer differently. */
  query_epoch(): number;
  query_control_rect(id: number): Float64Array;
  query_subtree_rect(id: number): Float64Array;
  query_children(id: number): Uint32Array;
  // Pointer mapping.
  hit_test(x: number, y: number): number;
  to_game(x: number, y: number): Float64Array;
  /** [u32 pointer, u32 length, f32 pointer, f32 length, unchanged], lengths in elements.
   * Optional for cores built before worker picking. */
  pick_snapshot?(): Uint32Array;
  // The mouse filters hit tests pick by (1 STOP/PASS, 2 IGNORE or not a Control).
  set_hit_filters(ids: Uint32Array, filters: Uint8Array): number;
  // The order hit tests pick by (0 topmost-drawn order, 1 Godot's GUI tree order).
  set_pick_order(order: number): number;
  free(): void;
}

export interface GswRsModule {
  prof_enable?(on: boolean): void;
  prof_take?(): Float64Array;
  default(init: {
    module_or_path: BufferSource | WebAssembly.Module;
  }): Promise<{ memory: WebAssembly.Memory }>;
  GswRs: {
    new (canvas: HTMLCanvasElement | OffscreenCanvas, options: string): GswRs;
  };
  /** W11t: rs-core's live-coding decoder (gsw-rs live_coding.rs). */
  LiveCoding: { new (offer: string, maxBytes: number): LiveCoding };
}

/** W11t (gsw-rs `LiveCoding`): decodes each /11 live message in place in a GswRs's rx buffer. */
export interface LiveCoding {
  decode_rx(g: GswRs, len: number): number;
  error(): string;
  seq(): number;
  stats_json(): string;
  free(): void;
}

export const ACCEPT_TRANSACTION = 0;
export const ACCEPT_RESOURCE = 1;
export const ACCEPT_END = 2;
export const ACCEPT_NEEDS_PAYLOADS = 3;
/** W13c: a /13 patch dropped while a `predict-check` resync awaits its full (no apply, no ack). */
export const ACCEPT_HELD = 4;
/** A /13 `item_meta` record: the core holds it for its
 * transaction; nothing to apply, nothing to ack, not a transaction. */
export const ACCEPT_ITEM_META = 5;
/** An advisory `resource_hint` record. See render-stream.md "Resource hint and unhint records". */
export const ACCEPT_RESOURCE_HINT = 6;
/** A /15 `resource_unhint` record. */
export const ACCEPT_RESOURCE_UNHINT = 7;
/** A /21 loading preview, retained by rs-core without drawing or credit. */
export const ACCEPT_LOADING_PREVIEW = 9;
export const ACCEPT_FLIPBOOK = 10;
/** An `input_echo_ready` or associated `input_echo` record: the core's matcher took it;
 * nothing to apply, nothing to ack. */
export const ACCEPT_INPUT_ECHO = 11;

/** lib.rs `Stats`, `#[repr(C)]`, all u32, in this order. */
export const STAT_FIELDS = [
  "status",
  "seq",
  "frame",
  "needed",
  "structural",
  "relowered",
  "rows_written",
  "lowered_draws",
  "assembly_skips",
  "emitted_draws",
  "expected_calls",
  "executed_calls",
  "merged_draws",
  "texture_uploads",
  "texture_upload_bytes",
  "item_bytes",
  "vertex_bytes",
  "index_bytes",
  "parity_violations",
  "accepted_records",
  "digests_pending",
  "vertices",
  "indices",
  "draws",
  "encoding",
  "stream",
  "why",
  "back_buffer_items",
  // Viewport surfaces: passes rendered, surfacesSkipped (the `viewports: false`
  // option), due surfaces kept unchanged, targets held and their pixels.
  "surfaces_rendered",
  "surfaces_skipped",
  "surfaces_unchanged",
  "surfaces_allocated",
  "surface_pixels",
  "damage_mode",
  "damage_us",
  "damage_permille",
  "damage_regions",
  "slot_calls",
  "slot_bytes",
  "slot_fallbacks",
  "use_programs",
  // The last successful execution's full-redraw reason (0 unless Full), back-buffer copies and
  // clears, and surface passes drawn before the root.
  "damage_reason",
  "screen_copies",
  "surface_passes",
  // What made that execution full: a canvas_items `damage_trigger` kind, its id and detail.
  "damage_trigger_kind",
  "damage_trigger_id",
  "damage_trigger_detail",
] as const;
export type StatName = (typeof STAT_FIELDS)[number];

/** lib.rs `MotionFacts`, `#[repr(C)]`, in this order: `seq` and `changes` u32, `max_px` and
 * `color_step` f32. */
export const MOTION_FIELDS = [
  "seq",
  "changes",
  "max_px",
  "color_step",
  "anim_px",
  "anim_color",
] as const;

/** Bound a stats view to both this client's schema and the core's allocation. */
export function statsWords(g: GswRs): number {
  return Math.max(
    0,
    Math.min(STAT_FIELDS.length, Math.floor((g.stats_len?.() ?? 33 * 4) / 4)),
  );
}

/** A reader of the available stats fields, its view re-derived whenever memory grew. */
export function statsReader(
  g: GswRs,
  mem: WebAssembly.Memory,
): () => Record<string, number> {
  let view: Uint32Array | null = null;
  let buffer: ArrayBuffer | null = null;
  return () => {
    if (buffer !== mem.buffer || !view) {
      buffer = mem.buffer;
      view = new Uint32Array(mem.buffer, g.stats_ptr(), statsWords(g));
    }
    const out: Record<string, number> = {};
    for (let i = 0; i < view.length; i++) out[STAT_FIELDS[i]] = view[i];
    return out;
  };
}

/** The GswRs methods the client calls: a glue missing any of them is a stale or foreign core
 * (`core-load-failed`). */
export const CLIENT_CORE_METHODS = [
  "rx",
  "rx_ptr",
  "live_session",
  "live_accept",
  "live_rebuild",
  "live_reset",
  "transport_skip",
  "needed_count",
  "needed_ptr",
  "needed_kinds_ptr",
  "alloc_payload",
  "stage_payload",
  "provide_staged",
  "is_staged",
  "restore_take",
  "defer_payload",
  "names_mask",
  "drop_staged",
  "restore_unavailable",
  "revisit",
  "restore_missing",
  "check_fetch",
  "apply",
  "draw",
  "stats_ptr",
  "error",
  "session_meta",
  "set_window",
  "set_release_uploaded",
  "release_step",
  "pending_shaders",
  "pending_hash",
  "pending_shader_id",
  "pending_withheld",
  "pending_code",
  "provide_library",
  "define_program",
  "refuse_program",
  "particles_sync",
  "shader_time",
  "particles_set",
  "item_meta_json",
  "hint_json",
  "hint_state",
  "hint_refs",
  "set_log_removed",
  "take_removed",
  "set_overrides",
  "refresh_overrides",
  "query_item",
  "query_item_ptr",
  "item_visible",
  "query_ids",
  "query_items",
  "items_visible",
  "query_epoch",
  "query_control_rect",
  "query_subtree_rect",
  "query_children",
  "hit_test",
  "to_game",
  "set_hit_filters",
  "set_pick_order",
  "free",
] as const satisfies readonly (keyof GswRs)[];

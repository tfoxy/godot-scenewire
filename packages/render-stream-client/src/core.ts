// The core seam: what the protocol loop (loop.ts) asks of the wasm core, in the loop's own terms,
// and its implementation over `rs-gsw-wasm` (abi.ts). The loop is tested against a fake of
// `StreamCore`. `WasmStreamCore` touches wasm memory and performs the calls in the order required
// by the protocol loop.

import type { BasisTranscoder } from "../../../render-stream/web/basis-transcoder/client";
import {
  type KtxStage,
  stageKtx,
} from "../../../render-stream/web/basis-transcoder/staging";
import {
  ACCEPT_END,
  ACCEPT_FLIPBOOK,
  ACCEPT_HELD,
  ACCEPT_INPUT_ECHO,
  ACCEPT_ITEM_META,
  ACCEPT_LOADING_PREVIEW,
  ACCEPT_NEEDS_PAYLOADS,
  ACCEPT_RESOURCE,
  ACCEPT_RESOURCE_HINT,
  type GswRs,
  type GswRsModule,
  type LiveCoding,
  MOTION_FIELDS,
  STAT_FIELDS,
  statsWords,
  takeUploadFallback,
  type UploadFallback,
} from "./abi";
import type { RenderStreamProtocol } from "./endpoint";
import {
  type ExtensionCore,
  ITEM_ROW_STRIDE,
  OVERRIDE_RAISE_FLAG,
} from "./extensions";
import type { ResourceHintRecord } from "./hints";
import type { ParentEdges } from "./parent-edges";
import {
  CLIENT_PARTICLE_PACING,
  GswParticles,
  type ParticleBurstPacing,
} from "./particles";
import {
  definePrograms,
  LIVE_PROGRAM_BUDGET,
  type ProgramCounts,
  ProgramError,
} from "./programs";
import {
  StagingCounters,
  type StagingSample,
  type StagingStats,
  stagingSample,
} from "./staging";

/** A typed failure: the receiver's reason names (`host-error`, `resource-unavailable`, ...) and
 * the wasm's own codes, with the seq it happened at when there is one. */
export class StreamFailure extends Error {
  override name = "StreamFailure";
  constructor(
    readonly seq: number | null,
    readonly reason: string,
    detail: string,
  ) {
    super(detail);
  }
}

/** `draw` found the context lost before its event: nothing was shown, and it is no failure. */
export class DrawLost extends Error {}

/** A wasm error string `code: detail` as a failure (receiver.gd `_fail_with_error`). */
export function failWith(seq: number | null, error: string): StreamFailure {
  const at = error.indexOf(": ");
  return at < 0
    ? new StreamFailure(seq, error, "")
    : new StreamFailure(seq, error.slice(0, at), error.slice(at + 2));
}

/** On-demand residency diagnostics. Byte counts describe live store contents, while
 * `heapBytes` measures the wasm linear memory's grown size. Pinned bytes are a subset
 * of store bytes; GL bytes estimate resident level-0 storage by unique payload hash. */
export interface RenderStreamResidency {
  entries: number;
  bytes: number;
  glTextureBytes: number;
  pinnedBytes: number;
  /** RGBA8 level-0 bytes, including textures decoded from other source formats. */
  decodedTextureBytes?: number;
  blockTextureBytes?: number;
  halfTextureBytes?: number;
  /** Texture entries whose CPU pixels have been released. */
  releasedTextures?: number;
  /** Level-0 bytes of those released pixels. */
  releasedTextureBytes?: number;
  /** Cumulative payload drops under the stream's release rule. */
  releasedTotal?: number;
}

/** Cover results for the current root draw list, sampled on demand. */
export interface RenderStreamCoverStats {
  /** Draws removed by the cover walk, including draws that change no pixels. */
  culledDraws: number;
  /** Depth tile rectangles emitted to reject fragments from earlier draws. */
  culledTiles: number;
  /** Pixels of depth-tested draw bounds hidden by the tile rectangles. */
  tileHiddenPixels: number;
  /** Draw operations retained after culling, before merging GPU calls. */
  drawnOps: number;
}

/** A hint selected with the same delivery preferences as a demand payload. */
export interface HintSelection {
  hash: string;
  encoding: string;
  bytes: number;
}

/** Cached-subtree diagnostics in the core's report shape. Read only by stats(), never per frame. */
export interface StaticCacheStats {
  /** Present when the built-in hold was requested. An empty markedRoots list means no hold is available. */
  readonly background?: {
    readonly enabled: boolean;
    readonly markedRoots: readonly number[];
  };
  readonly roots: readonly {
    readonly root: number;
    readonly state: "pending" | "baked" | "live";
    readonly reason: string | null;
    readonly bakes: number;
    readonly last_invalidation: {
      readonly frame: number;
      readonly reason: string;
    } | null;
  }[];
  readonly totals: {
    readonly registrations: number;
    readonly releases: number;
    readonly bakes: number;
    readonly invalidations: number;
    readonly live_fallbacks: number;
    /** Decimal u64 text, so JSON preserves the count. */
    readonly target_texels: string;
  };
}

/** The owned pick buffers for a drawn frame. They can be transferred off the receiver thread. */
export interface PickSnapshot {
  order: "drawn" | "tree";
  ratio: [number, number];
  u32: Uint32Array;
  f32: Float32Array;
}

/** A payload a transaction needs, hex SHA-256 and kind (0 texture, 1 mesh, 2 shader, 3 KTX2). */
export interface Needed {
  hash: string;
  kind: number;
  /** Used only by flip-book frames, so this payload never holds a picture. */
  flipbookOnly?: true;
}

// flipbook_tick's result flags; mirrors the wasm binding.
export const FLIPBOOK_CHANGED = 1;
export const FLIPBOOK_ANIMATING = 2;
export const FLIPBOOK_VISIBLE = 4;

/** What one binary message was. */
export type CoreMessage =
  | { kind: "session"; meta: SessionMeta }
  | {
      kind: "transaction";
      seq: number;
      frame: number;
      full: boolean;
      needed: Needed[];
    }
  | { kind: "resource" }
  | { kind: "end" }
  /** A skipped patch. Only a coding decoder skip bypasses the validator's discard. */
  | { kind: "held"; coding: boolean }
  /** An item_meta record (identities for extensions): nothing to apply, no ack. */
  | { kind: "item_meta" }
  | { kind: "tween" }
  | { kind: "loading_preview" }
  | { kind: "flipbook" }
  /** An input echo ready or associated record, already taken by the core's matcher. */
  | { kind: "input_echo" }
  /** W11t: a based message that did not decode: ask the host for a `coding` resync. */
  | { kind: "coding-resync"; seq: number; error: string }
  /** A `resource_hint` is advisory and requires no apply or ack. `held`:
   * the payload is already in the store or staged; `named`: the accepted state already names
   * it (the hint trails its first reference). */
  | { kind: "hint"; hint: ResourceHintRecord; held: boolean; named: boolean }
  /** A /15 `resource_unhint`: the host stops serving `hash` under the pin rule. */
  | { kind: "unhint"; hash: string };

/** A matcher answer (rs-core `input_echo::call`); `error` on a malformed operation. */
export interface InputEchoAnswer {
  control?: string | null;
  tag?: { stream_id: string; run: number; seq: number } | null;
  ok?: boolean;
  samples?: {
    run: number;
    seq: number;
    tap_us: number;
    send_us: number | null;
    present_us: number;
    basis: "presented" | "estimate";
  }[];
  ready?: boolean;
  pending?: number;
  error?: string;
}

/** The session record's parts the loop reads (`GswRs.session_meta`). */
export interface SessionMeta {
  client_flipbooks?: true;
  session_id?: string;
  stream?: { stream_id?: string };
  viewport?: {
    presentation_size?: [number, number] | null;
    logical_size?: [number, number] | null;
  };
  resources?: { fetch?: string; http_path?: string | null };
  publication?: { credit_window?: number } | null;
}

export interface StreamCore {
  /** A fresh connection: a fresh live-coding decoder (W11c: one per connection). */
  /** `canvas2d`: the hello of this connection offers the grant, so its session may hold it. */
  beginConnection(protocol: RenderStreamProtocol, canvas2d?: 1 | 2 | 3): void;
  /** Use full item texture uploads on a granted desynchronized context. */
  enableItemRespecification?(): void;
  /** Prepare the context after opening transport; older cores do this at the session. */
  prepareExecutor?(): void;
  /** One preparation slice; true once done. Draw synchronously finishes any remainder. */
  prepareStep?(): boolean;
  /** One binary message: decoded (W11t), then the session (a connection's first) or one record.
   * Throws `StreamFailure`. `copyDecoded` (only when a recorder is on) copies the decoded
   * bytes out of wasm so `takeDecoded` can hand them to the recorder. */
  receive(
    data: ArrayBuffer,
    sessionSeen: boolean,
    copyDecoded?: boolean,
  ): CoreMessage;
  /** Host capture time in microseconds, read immediately after accepting a transaction. */
  transactionTimeUs?(): number | undefined;
  /** A copy of the last decoded message's bytes (`receive` with `copyDecoded` true), or
   * null. The pure client never asks, so it never copies. */
  takeDecoded(): Uint8Array | null;
  /** /15: the hinted hashes the last accepted transaction's upserted textures carry. Absent:
   * the loop learns no reference of a hinted hash. */
  hintRefs?(): string[];
  /** The demand selector's choice for a hint; null when unsupported or no longer hinted. */
  hintSelect?(hash: string): HintSelection | null;
  /** The coding skipped transactions; the next full may jump the seq. */
  transportSkip(): void;
  /** Input echo: one operation on the connection's matcher (rs-core `input_echo::call`), with
   * times in this thread's monotonic microseconds. Absent: a core without input echo. */
  inputEcho?(op: Record<string, unknown>): InputEchoAnswer;
  /** A fresh applier over the whole resolved state (inheriting the GPU residency); returns
   * the newest transaction's needed set. */
  rebuild(seq: number): Needed[];
  /** W11c `inline-fetch-zero`: "" when a GET of `hash` is allowed, else the refusal. */
  checkFetch(hash: string): string;
  /** A fetched body, verified and decoded on arrival; the refusal, or null. */
  stage(hash: string, bytes: Uint8Array, sample?: StagingSample): string | null;
  stagingStats?(): StagingStats;
  staticCacheStats?(): StaticCacheStats | undefined;
  isKtx2?(hash: string, restore?: boolean): boolean;
  stageKtx2?(
    hash: string,
    bytes: Uint8Array,
    transcoder: BasisTranscoder,
    current: () => boolean,
    sample?: StagingSample,
    restore?: boolean,
  ): Promise<KtxStage>;
  transcodeFailed?(hash: string): string[];
  /** A fetched body staged as it arrives, each chunk hashed when written, with no copy of
   * the whole body; `sizeHint` (its `Content-Length`, 0 when unknown) sizes the buffer only.
   * `workerDigest` is only for exclusively owned bytes hashed before worker transfer; the
   * requested `hash` remains independent. Absent: whole bodies through `stage`. */
  stageStream?(
    hash: string,
    sizeHint: number,
    sample?: StagingSample,
    workerDigest?: string,
  ): StagingStream;
  isStaged(hash: string): boolean;
  /** The next needed payload from the stage into the store; the refusal, or null. */
  provideStaged(): string | null;
  /** A staged payload into the store out of needed order (a fold's leftover, a restore, a
   * deferred payload's arrival). */
  takeStaged(hash: string): string | null;
  /** The loop stops waiting for the needed payload `hash` (still being fetched, or unavailable):
   * the apply goes ahead without it and what draws it is not drawn until it is in the store
   * (`takeStaged`). Shader code too: its materials' draws are omitted (never shaderless) until
   * the code arrives and compiles. The refusal (not needed), or null. In needed order with
   * `provideStaged`. */
  deferPayload(hash: string): string | null;
  /** With nothing accepted and unapplied: makes the deferred payloads now in the store drawable
   * (programs for arrived shader code first, then an apply of no change over the same state), or
   * re-lowers what `restoreUnavailable` took out; true when it applied (the caller draws). */
  revisit(seq: number): boolean;
  /** Names membership over the newest accepted state, one byte per hash (1 named by any entry
   * or variant, else 0): the loop asks it for the payloads it tracks, after each accepted
   * transaction, only while it tracks any. */
  named(hashes: readonly string[]): Uint8Array;
  /** A staged payload nothing uses any more (an obsolete download that completed) is dropped
   * unprovided; whether one was. */
  dropStaged(hash: string): boolean;
  /** A context restore cannot fetch the resident payload `hash` again: what was resident from it
   * leaves residency (never drawn from stale contents) and the next `revisit` (nothing accepted
   * and unapplied) or apply re-lowers what draws it. The refusal, or null. */
  restoreUnavailable(hash: string): string | null;
  /** Programs for the accepted state's shaders, and the /12 particles step (before `apply`). */
  prepareApply(seq: number): void;
  /** J1: settle the shader programs whose links run in the driver's background, once per frame
   * callback and before its applier run. True when one settled: the next apply draws its
   * materials (omitted until then), or with nothing accepted and unapplied a `revisit`. Absent
   * (or a core that links synchronously): never anything to settle. */
  pollPrograms?(): boolean;
  /** J1: a frame callback with no applier run: particle bursts in progress continue (no host time
   * passes), and one that ends is applied over the same state, as is a shader-pin toggle.
   * True when that applied (the caller draws). Absent: bursts advance only with applies. */
  settleParticles?(seq: number): boolean;
  /** Suspend off-frame particle work during context loss. */
  pauseParticles?(paused: boolean): void;
  /** Restart GPU emitters in the selected client simulation mode. */
  setStaticParticles?(on: boolean): void;
  /** Pin material TIME while particle simulation keeps the carried clock. */
  setStaticShaders?(on: boolean): void;
  setStaticBackground?(on: boolean): void;
  setDrawBatching?(mask: number): void;
  setDamageRedraw?(on: boolean): void;
  /** QA override of the damage planner's limits (null: the preset's own). */
  setDamageLimits?(limits: CoreDamageLimits | null): void;
  setCoverTiles?(on: boolean): void;
  setReleaseUploaded?(on: boolean): void;
  /** Drain uploaded texture opacity work; returns the number of entries still pending. */
  releaseStep?(budgetPx: number): number;
  setBackingScale?(scale: number): void;
  getBackingScale?(): RenderStreamBackingInfo | null;
  tweensActive?(): boolean;
  tweenTick?(nowMs: number, picture: boolean): boolean;
  flipbookTick?(nowMs: number, picture: boolean): number;
  tweenDiagnostics?(): Record<string, number>;
  apply(seq: number): void;
  /** What the last `apply` did to the draw list, read after it (`RenderStreamStats`). The
   * returned object may be reused by the next call. Absent: the loop reports none. */
  applyStats?(): CoreApplyStats;
  /** Last successful draw's damage diagnostics, if supported; the object may be reused. */
  damageStats?(): Readonly<CoreDamageStats> | undefined;
  /** Measure each accepted transaction's motion (`motion`), or stop; kept across connections.
   * Returns whether the core can (a core built before the measure cannot). Absent: it cannot. */
  setMotion?(on: boolean): boolean;
  /** The last accepted transaction's motion facts, read right after `receive` answered it; null
   * while not measuring. The returned object may be reused by the next call. */
  motion?(): CoreMotion | null;
  /** Throws `DrawLost` when the context was lost (`rigid3d` only). */
  draw(seq: number): void;
  /** `submitted` for the drawn picture went to the transport (`rigid3d` only). */
  rigid3dSubmitted?(): void;
  takeUploadFallback?(): UploadFallback | undefined;
  /** The context's MAX_TEXTURE_SIZE. When it shrank, `takeUploadFallback` then answers what to
   * fetch instead of the bodies over it. */
  setMaxTextureSide?(side: number): void;
  /** Use no ASTC from here on; `takeUploadFallback` then answers what to fetch instead. */
  stopAstc?(): void;
  /** This context rejected an ASTC upload: later hellos leave the family out. */
  astcStopped?(): boolean;
  /** The redraw after a context restore; "lost" when the context was lost again. */
  redraw(seq: number): "ok" | "lost";
  /** Resident payloads the store no longer holds (to refetch before the redraw). */
  restoreMissing(): string[];
  /** A fresh session on the next message (a reconnect); payloads kept when `keepPayloads`. */
  reset(keepPayloads: boolean): void;
  heapBytes(): number;
  /** Called only by stats(), never by the frame or staging path. */
  residency?(): RenderStreamResidency | undefined;
  coverStats?(): RenderStreamCoverStats | undefined;
  /** Custom shader counters, absent on cores that do not report them. */
  programCounts?(): Readonly<ProgramCounts>;
  dispose(): void;
}

export interface CoreDamageStats {
  mode: number;
  us: number;
  permille: number;
  regions: number;
  /** Full-redraw reason code (`RenderStreamStats.damageReasonCounts`), 0 unless Full; absent or 0
   * from a core without it. */
  reason?: number;
  /** Calls issued, back-buffer copies and clears, and surface passes drawn before the root. */
  drawCalls?: number;
  screenCopies?: number;
  surfacePasses?: number;
  /** What made a full frame full (`RenderStreamStats.damageFrames` `trigger`): kind, id, detail. */
  triggerKind?: number;
  triggerId?: number;
  triggerDetail?: number;
}

/** `StreamCore.applyStats`: the core's apply diagnostics (lib.rs `Stats`). */
export interface CoreApplyStats {
  /** The apply walked the item tree and re-assembled the draw list. */
  structural: boolean;
  /** Why it walked or re-assembled: `RenderStreamStats.lastApplyWhy`. */
  why: number;
  /** Items holding a canvas group or a back-buffer copy. */
  backBufferItems: number;
  /** Viewport surfaces after the apply (`RenderStreamStats.surfacesRendered` and
   * the four after it); absent from a core without them. */
  surfacesRendered?: number;
  surfacesSkipped?: number;
  surfacesUnchanged?: number;
  surfacesAllocated?: number;
  surfacePixels?: number;
}

/** `StreamCore.motion`: one transaction's motion facts (rs-core `motion::TxMotion`). */
export interface CoreMotion {
  /** The transaction they describe. */
  seq: number;
  /** rs-core `motion::Change` bits: 1 full, 2 structure (added, removed, reparented, reordered),
   * 4 visibility, 8 content (commands other than positions and colours), 16 appearance
   * (material, clip, a clipping custom rect, filter, groups, a changed viewport entry), 32
   * resource (texture, shader, material, a static mesh, a multimesh's or emitter's
   * configuration, defaults), 64 reshape (a dynamic body or multimesh buffer that cannot be
   * measured: another vertex count, other UVs or indices, drawn by a multimesh or particles,
   * custom data a material reads), 128 viewport (content a sub-viewport draws), 256 unmeasured
   * (a multimesh buffer or static geometry the receiver did not measure). 0: only positions and
   * colours moved. */
  changes: number;
  /** The largest displacement of changed visible scene content (items, canvases, an emitter's
   * transform), in presentation px (a bound; may be `Infinity`). */
  maxPx: number;
  /** The largest step of a modulate or colour channel of the scene content (0..1). */
  colorStep: number;
  /** The same two over animation content: dynamic mesh bodies (skeletal deformation), multimesh
   * instances (CPU particles) and flipbook geometry. Absent from a core built before them (it
   * counts that content in `maxPx` and `colorStep`). */
  animPx?: number;
  animColorStep?: number;
}

/** One payload being staged as it arrives (`StreamCore.stageStream`). After `finish` or `abort`
 * nothing more is written; an unfinished stream must be aborted, which frees its buffer. */
export interface StagingStream {
  /** The body's next bytes (copied into wasm and hashed now). */
  write(chunk: Uint8Array): void;
  /** The body is complete: verified and decoded as `stage` would; the refusal, or null. */
  finish(): string | null;
  abort(): void;
}

/** `queryItem`'s answer for an item the state does not hold. */
const NO_ROW: ArrayLike<number> = new Float64Array(0);

/** `n` rows of an item the state does not hold: no parent, nothing else. */
function fillUnknownRows(out: Float64Array, n: number): void {
  out.fill(0, 0, n * ITEM_ROW_STRIDE);
  for (let k = 0; k < n; k++) out[k * ITEM_ROW_STRIDE] = -1;
}

const STAT_SEQ = STAT_FIELDS.indexOf("seq");
const STAT_FRAME = STAT_FIELDS.indexOf("frame");
const STAT_ENCODING = STAT_FIELDS.indexOf("encoding");
const STAT_STRUCTURAL = STAT_FIELDS.indexOf("structural");
const STAT_WHY = STAT_FIELDS.indexOf("why");
const STAT_BACK_BUFFER_ITEMS = STAT_FIELDS.indexOf("back_buffer_items");
const STAT_SURFACES_RENDERED = STAT_FIELDS.indexOf("surfaces_rendered");
const STAT_SURFACES_SKIPPED = STAT_FIELDS.indexOf("surfaces_skipped");
const STAT_SURFACES_UNCHANGED = STAT_FIELDS.indexOf("surfaces_unchanged");
const STAT_SURFACES_ALLOCATED = STAT_FIELDS.indexOf("surfaces_allocated");
const STAT_SURFACE_PIXELS = STAT_FIELDS.indexOf("surface_pixels");
const STAT_DAMAGE_MODE = STAT_FIELDS.indexOf("damage_mode");
const STAT_DAMAGE_US = STAT_FIELDS.indexOf("damage_us");
const STAT_DAMAGE_PERMILLE = STAT_FIELDS.indexOf("damage_permille");
const STAT_DAMAGE_REGIONS = STAT_FIELDS.indexOf("damage_regions");
const STAT_EXECUTED_CALLS = STAT_FIELDS.indexOf("executed_calls");
const STAT_DAMAGE_REASON = STAT_FIELDS.indexOf("damage_reason");
const STAT_SCREEN_COPIES = STAT_FIELDS.indexOf("screen_copies");
const STAT_SURFACE_PASSES = STAT_FIELDS.indexOf("surface_passes");
const STAT_TRIGGER_KIND = STAT_FIELDS.indexOf("damage_trigger_kind");
const STAT_TRIGGER_ID = STAT_FIELDS.indexOf("damage_trigger_id");
const STAT_TRIGGER_DETAIL = STAT_FIELDS.indexOf("damage_trigger_detail");
const MOTION_SEQ = MOTION_FIELDS.indexOf("seq");
const MOTION_CHANGES = MOTION_FIELDS.indexOf("changes");
const MOTION_MAX_PX = MOTION_FIELDS.indexOf("max_px");
const MOTION_COLOR_STEP = MOTION_FIELDS.indexOf("color_step");
const MOTION_ANIM_PX = MOTION_FIELDS.indexOf("anim_px");
const MOTION_ANIM_COLOR = MOTION_FIELDS.indexOf("anim_color");

const hex = (bytes: Uint8Array): string => {
  let s = "";
  for (const b of bytes) s += b.toString(16).padStart(2, "0");
  return s;
};

/** The chosen root backing scale and current dimensions, in pixels. */
export interface RenderStreamBackingInfo {
  readonly scale: number;
  readonly backingWidth: number;
  readonly backingHeight: number;
  readonly presentationWidth: number;
  readonly presentationHeight: number;
}

export function checkBackingScale(scale: number): void {
  if (
    typeof scale !== "number" ||
    !Number.isFinite(scale) ||
    scale <= 0 ||
    scale > 1
  )
    throw new TypeError(
      "render-stream client: backingScale must be finite and in (0, 1]",
    );
}

/** QA override of the damage planner's partial-plan limits, for comparing them on a device.
 * Each omitted field keeps the damage preset's value; pixels are the same under any limits. */
export interface RenderStreamDamageLimits {
  /** Most regions a partial redraw merges into: an integer in 1..64 (preset 4). */
  regionsMax?: number;
  /** Largest partial redraw, as a fraction of the target's pixels: finite and positive. */
  areaMax?: number;
  /** Largest replayed draw count (a draw counts once per region it meets) per admitted draw:
   * finite and positive, or `null` / `Infinity` for no limit (the presets set none). */
  callsMax?: number | null;
}

/** Validated damage limits; `callsMax` Infinity is no limit. Null: no override. */
export interface CoreDamageLimits {
  readonly regionsMax?: number;
  readonly areaMax?: number;
  readonly callsMax?: number;
}

const DAMAGE_LIMIT_KEYS = new Set(["regionsMax", "areaMax", "callsMax"]);

/** All three undefined clear the core's override. */
function applyDamageLimits(
  g: Pick<GswRs, "set_damage_limits">,
  limits: CoreDamageLimits | null,
): void {
  g.set_damage_limits?.(limits?.regionsMax, limits?.areaMax, limits?.callsMax);
}

/** Validate a `damageLimits` value; null, undefined and `{}` all mean no override. */
export function checkDamageLimits(value: unknown): CoreDamageLimits | null {
  if (value === undefined || value === null) return null;
  if (typeof value !== "object" || Array.isArray(value))
    throw new TypeError(
      "render-stream client: damageLimits must be an object or null",
    );
  for (const key of Object.keys(value))
    if (!DAMAGE_LIMIT_KEYS.has(key))
      throw new TypeError(
        `render-stream client: damageLimits has no field ${JSON.stringify(key)}`,
      );
  const { regionsMax, areaMax, callsMax } = value as RenderStreamDamageLimits;
  if (
    regionsMax !== undefined &&
    (typeof regionsMax !== "number" ||
      !Number.isInteger(regionsMax) ||
      regionsMax < 1 ||
      regionsMax > 64)
  )
    throw new TypeError(
      "render-stream client: damageLimits.regionsMax must be an integer in 1..64",
    );
  // The wasm setter takes f32 thresholds: also reject values that round to 0 or Infinity there.
  if (
    areaMax !== undefined &&
    (typeof areaMax !== "number" ||
      !Number.isFinite(areaMax) ||
      areaMax <= 0 ||
      !Number.isFinite(Math.fround(areaMax)) ||
      Math.fround(areaMax) <= 0)
  )
    throw new TypeError(
      "render-stream client: damageLimits.areaMax must be finite and positive",
    );
  if (
    callsMax !== undefined &&
    callsMax !== null &&
    (typeof callsMax !== "number" ||
      Number.isNaN(callsMax) ||
      callsMax <= 0 ||
      Math.fround(callsMax) <= 0)
  )
    throw new TypeError(
      "render-stream client: damageLimits.callsMax must be positive, Infinity or null",
    );
  const limits: { regionsMax?: number; areaMax?: number; callsMax?: number } =
    {};
  if (regionsMax !== undefined) limits.regionsMax = regionsMax;
  if (areaMax !== undefined) limits.areaMax = areaMax;
  if (callsMax !== undefined)
    limits.callsMax = callsMax === null ? Number.POSITIVE_INFINITY : callsMax;
  return Object.keys(limits).length === 0 ? null : limits;
}

/** Same override: both absent, or the same validated fields. */
export function sameDamageLimits(
  a: CoreDamageLimits | null,
  b: CoreDamageLimits | null,
): boolean {
  return (
    a?.regionsMax === b?.regionsMax &&
    a?.areaMax === b?.areaMax &&
    a?.callsMax === b?.callsMax
  );
}

/** `StreamCore` over a replaceable `GswRs` instance and its module memory. */
export class WasmStreamCore implements StreamCore, ExtensionCore {
  private instance: GswRs | null = null;
  private executorError: string | null = null;
  private sessionStarted = false;
  private uploadFallbackPending = false;
  private logRemoved = false;
  /** Snapshot of the last successful table copy; re-sent only when an instance is replaced. */
  private overrideTable: [Uint32Array, Float32Array] | null = null;
  private overrideResend = false;
  /** `setMotion`: re-applied to every new instance. */
  private motionOn = false;
  private releaseUploaded = false;
  private motionU32: Uint32Array | null = null;
  private motionF32: Float32Array | null = null;
  /** The block holds the animation measures (`motion_len`). */
  private motionAnim = false;
  private readonly motionOut: CoreMotion = {
    seq: 0,
    changes: 0,
    maxPx: 0,
    colorStep: 0,
  };
  private coding: LiveCoding | null = null;
  private particles: GswParticles;
  private staticParticles = false;
  private drawBatching: number | undefined;
  private drawBatchingDirty = false;
  private staticShaders = false;
  private staticShadersDirty = false;
  private staticBackground: boolean | undefined;
  private staticBackgroundDirty = false;
  private damageRedraw = false;
  private damageLimits: CoreDamageLimits | null = null;
  private respecifyItems = false;
  private coverTiles = true;
  private backingScale = 1;
  private backingScaleDirty = false;
  private particleUploadReady = false;
  private particleIdlePaused = false;
  private programsHeld = false;
  private lightingOffered = false;
  /** Accept exposes the next state's shaders before its payloads are ready for apply. */
  private transactionPending = false;
  private readonly programs: ProgramCounts = {
    defined: 0,
    refused: 0,
    library_reads: 0,
    identical_glsl: 0,
  };
  private lastAcceptedSeq = 0;
  private statsView: Uint32Array | null = null;
  private readonly damage: CoreDamageStats = {
    mode: 0,
    us: 0,
    permille: 0,
    regions: 0,
    reason: 0,
    drawCalls: 0,
    screenCopies: 0,
    surfacePasses: 0,
    triggerKind: 0,
    triggerId: 0,
    triggerDetail: 0,
  };
  private readonly applied: CoreApplyStats = {
    structural: false,
    why: 0,
    backBufferItems: 0,
    surfacesRendered: 0,
    surfacesSkipped: 0,
    surfacesUnchanged: 0,
    surfacesAllocated: 0,
    surfacePixels: 0,
  };
  /** The view of `query_item`'s scratch row, re-derived on a new instance or memory growth. */
  private itemView: Float64Array | null = null;
  /** `queryEpoch` = base + the instance's epoch; a new instance starts past the last answer. */
  private epochBase = 1;
  private epochLast = 1;
  private maxTextureSide: number | undefined;
  /** Kept across core instances, which share the context that rejected ASTC. */
  private astcRejected = false;
  private disposed = false;
  /** The decoded bytes of the last `receive`, only when `copyDecoded` asked. */
  private decoded: Uint8Array | null = null;
  private clientFlipbooksGranted = false;

  constructor(
    private readonly mod: GswRsModule,
    private readonly memory: WebAssembly.Memory,
    private readonly build: (protocol: RenderStreamProtocol) => GswRs,
    private protocol: RenderStreamProtocol,
    private readonly liveCoding: string,
    private readonly inboundBytes: number,
    private readonly particlePacing: ParticleBurstPacing = CLIENT_PARTICLE_PACING,
  ) {
    this.particles = this.makeParticles();
    this.instance = build(protocol);
    this.instance.set_async_programs?.(true);
    this.instance.set_static_shaders?.(this.staticShaders);
  }

  private get g(): GswRs {
    if (this.instance === null)
      throw new Error("the stream core is unavailable");
    return this.instance;
  }

  transactionTimeUs(): number | undefined {
    return this.g.transaction_time_us?.();
  }

  tweensActive(): boolean {
    return this.g.tweens_active?.() ?? false;
  }
  tweenTick(nowMs: number, picture: boolean): boolean {
    return (this.g.tween_tick?.(nowMs * 1000, picture) ?? 0) > 0;
  }
  flipbookTick(nowMs: number, picture: boolean): number {
    return this.g.flipbook_tick?.(nowMs * 1000, picture) ?? 0;
  }
  tweenDiagnostics(): Record<string, number> {
    return JSON.parse(this.g.tween_diagnostics_json?.() ?? "{}");
  }

  queryDisplayedTransform(id: number): import("./extensions").Affine2D | null {
    const g = this.instance;
    if (!g) return null;
    if (!g.query_display_transform) {
      const row = this.queryItem(id);
      return row.length && row[2]
        ? [row[3], row[4], row[5], row[6], row[7], row[8]]
        : null;
    }
    if (g.query_display_transform(id) === 0) return null;
    const row = new Float64Array(this.memory.buffer, g.query_item_ptr(), 6);
    return [row[0], row[1], row[2], row[3], row[4], row[5]];
  }

  beginConnection(protocol = this.protocol, canvas2d?: 1 | 2 | 3): void {
    this.sessionStarted = false;
    this.executorError = null;
    this.programsHeld = false;
    this.transactionPending = false;
    if (this.disposed) throw new Error("the stream core is disposed");
    this.coding?.free();
    this.coding = null;
    if (this.instance === null || protocol !== this.protocol) {
      this.resetParticles();
      const old = this.instance;
      this.astcRejected = this.astcStopped();
      this.instance = null;
      old?.free();
      this.statsView = null;
      this.motionU32 = null;
      this.retireQueries();
      this.decoded = null;
      this.lastAcceptedSeq = 0;
      this.programs.defined = 0;
      this.programs.refused = 0;
      this.programs.library_reads = 0;
      this.programs.identical_glsl = 0;
      const next = this.build(protocol);
      try {
        if (this.logRemoved) next.set_log_removed(true);
        if (this.motionOn) next.set_motion?.(true);
        next.set_damage_redraw?.(this.damageRedraw);
        if (this.damageLimits) applyDamageLimits(next, this.damageLimits);
        if (this.respecifyItems) next.set_respecify_items?.(true);
        next.set_cover_tiles?.(this.coverTiles);
        if (this.maxTextureSide !== undefined)
          next.set_max_texture_side?.(this.maxTextureSide);
        if (this.astcRejected) next.stop_astc?.();
        next.set_release_uploaded(this.releaseUploaded);
        next.set_backing_scale?.(this.backingScale);
        next.set_async_programs?.(true);
        next.set_static_shaders?.(this.staticShaders);
        if (this.staticBackground !== undefined)
          next.set_static_background?.(this.staticBackground);
        if (this.drawBatching !== undefined)
          next.set_draw_batching?.(this.drawBatching);
      } catch (e) {
        next.free();
        throw e;
      }
      this.instance = next;
      this.protocol = protocol;
      // Unlike the option setters, set_overrides needs an initialized session/applier.
      this.overrideResend = this.overrideTable !== null;
    }
    // Per connection: a changed descriptor changes the offer without rebuilding the core.
    if (canvas2d === 3 && !this.instance?.pending_lighting)
      throw new Error(
        "canvas2d-grant: this wasm module does not support version 3",
      );
    this.lightingOffered = canvas2d === 3;
    this.instance?.set_canvas2d_offer?.(canvas2d ?? 0);
    this.coding =
      this.liveCoding !== ""
        ? new this.mod.LiveCoding(this.liveCoding, this.inboundBytes)
        : null;
    this.lastAcceptedSeq = 0;
  }

  setMaxTextureSide(side: number): void {
    this.maxTextureSide = side;
    this.uploadFallbackPending ||=
      (this.g.set_max_texture_side?.(side) ?? 0) > 0;
  }

  prepareExecutor(): void {
    if ((this.g.prepare_executor?.() ?? 0) < 0) this.preparationFailed();
  }

  prepareStep(): boolean {
    if (this.executorError !== null) return true;
    const result = this.g.prepare_step?.() ?? 0;
    if (result < 0) this.preparationFailed();
    return result <= 0;
  }

  private preparationFailed(): void {
    const error = this.g.error();
    // Loss can be observed before the canvas event; the loop holds work until restore.
    if (/lost/i.test(error)) throw failWith(null, error);
    this.executorError = error;
    // Session validation keeps precedence over GL construction errors, as synchronous start did.
    if (this.sessionStarted) throw failWith(null, this.executorError);
  }

  receive(
    data: ArrayBuffer,
    sessionSeen: boolean,
    copyDecoded = false,
  ): CoreMessage {
    const g = this.g;
    let len = data.byteLength;
    // One copy into wasm's receive buffer (the pointer after rx(), which may grow).
    const p = g.rx(len);
    new Uint8Array(this.memory.buffer, p, len).set(new Uint8Array(data));
    this.decoded = null;
    if (this.coding !== null) {
      const n = this.coding.decode_rx(g, len);
      if (n === 0) return { kind: "held", coding: true };
      if (n < 0) {
        const seq = this.coding.seq();
        const error = this.coding.error();
        if (seq === 0) throw failWith(this.seqOrNull(), error);
        return { kind: "coding-resync", seq, error };
      }
      len = n;
    }
    // A recorder copies the decoded record out of wasm (decode may have grown rx, so read
    // the pointer again). The pure client passes `copyDecoded` false and copies nothing.
    if (copyDecoded) {
      this.decoded = new Uint8Array(
        this.memory.buffer,
        g.rx_ptr(),
        len,
      ).slice();
    }
    if (!sessionSeen) {
      this.resetParticles();
      if (g.live_session(len, this.protocol) < 0)
        throw failWith(null, g.error());
      this.sessionStarted = true;
      if (this.executorError !== null) throw failWith(null, this.executorError);
      if (this.overrideResend && this.overrideTable !== null) {
        const [ids, vals] = this.overrideTable;
        if (this.writeOverrides(ids, vals) < 0) throw failWith(null, g.error());
        this.overrideResend = false;
      }
      const meta: SessionMeta = JSON.parse(g.session_meta());
      this.clientFlipbooksGranted = meta.client_flipbooks === true;
      return { kind: "session", meta };
    }
    const code = g.live_accept(len);
    if (code < 0) {
      const err = g.error();
      if (err.startsWith("live-framing")) throw failWith(null, err);
      const seq = failureSeq(data, this.lastAcceptedSeq + 1);
      // W13c (render-stream.md "Limits and validation"): a /13 transaction whose
      // reconstructed blocks miss predict_check applied nothing; it resyncs as a coding failure,
      // and the core drops the patches before the full (ACCEPT_HELD).
      if (err.startsWith("predict-check"))
        return {
          kind: "coding-resync",
          seq:
            this.coding !== null
              ? this.coding.seq()
              : (seq ?? this.lastAcceptedSeq + 1),
          error: err,
        };
      throw failWith(seq, err);
    }
    // One compare for a transaction (0 or 3) to pass the codes from ACCEPT_HELD up.
    if (code >= ACCEPT_HELD) {
      // W13c: a patch dropped while a predict-check resync awaits its full.
      if (code === ACCEPT_HELD) return { kind: "held", coding: false };
      if (code === 8) return { kind: "tween" };
      if (code === ACCEPT_FLIPBOOK) return { kind: "flipbook" };
      if (code === ACCEPT_INPUT_ECHO) return { kind: "input_echo" };
      if (code === ACCEPT_LOADING_PREVIEW) return { kind: "loading_preview" };
      if (code === ACCEPT_ITEM_META) return { kind: "item_meta" };
      return this.hintMessage(code === ACCEPT_RESOURCE_HINT);
    }
    if (code === ACCEPT_RESOURCE) return { kind: "resource" };
    if (code === ACCEPT_END) return { kind: "end" };
    this.transactionPending = true;
    const st = this.stats();
    const seq = st[STAT_SEQ];
    this.lastAcceptedSeq = seq;
    return {
      kind: "transaction",
      seq,
      frame: st[STAT_FRAME],
      full: st[STAT_ENCODING] === 0,
      needed: this.readNeeded(code),
    };
  }

  /** The hint or unhint record just accepted (render-stream.md "Resource hint and unhint records"; the core checked
   * every key, so the meta is read as is). */
  private hintMessage(hint: boolean): CoreMessage {
    const g = this.g;
    const m = JSON.parse(g.hint_json()) as Record<string, unknown>;
    const hash = m.hash as string;
    if (!hint) return { kind: "unhint", hash };
    const state = g.hint_state(hash);
    return {
      kind: "hint",
      hint: {
        hash,
        format: m.format as string,
        sourceFormat: m.source_format as string | null,
        width: m.width as number,
        height: m.height as number,
        mipmaps: m.mipmaps as boolean,
        payloadBytes: m.payload_bytes as number,
        variants: (m.variants as Record<string, unknown>[]).map((v) => ({
          encoding: v.encoding as string,
          hash: v.hash as string,
          payloadBytes: v.payload_bytes as number,
          format: (v.format as string | undefined) ?? null,
        })),
        path: m.path as string | null,
        cause: m.cause as ResourceHintRecord["cause"],
        priority: m.priority as number,
      },
      held: (state & 1) !== 0,
      named: (state & 2) !== 0,
    };
  }

  get hintSelect(): StreamCore["hintSelect"] {
    return typeof this.g.hint_select === "function"
      ? this.selectHint
      : undefined;
  }

  private readonly selectHint = (hash: string): HintSelection | null => {
    const selected = this.g.hint_select?.(hash) ?? "";
    return selected === "" ? null : (JSON.parse(selected) as HintSelection);
  };

  hintRefs(): string[] {
    const s = this.g.hint_refs();
    const out: string[] = [];
    for (let i = 0; i + 64 <= s.length; i += 64) out.push(s.slice(i, i + 64));
    return out;
  }

  inputEcho(op: Record<string, unknown>): InputEchoAnswer {
    const g = this.g;
    if (typeof g.input_echo !== "function")
      return { error: "input_echo: this core has no input echo" };
    return JSON.parse(g.input_echo(JSON.stringify(op))) as InputEchoAnswer;
  }

  transportSkip(): void {
    this.g.transport_skip();
  }

  rebuild(seq: number): Needed[] {
    const code = this.g.live_rebuild();
    if (code < 0) throw failWith(seq, this.g.error());
    return this.readNeeded(code);
  }

  checkFetch(hash: string): string {
    return this.g.check_fetch(hash);
  }

  private readonly staging = new StagingCounters();

  stagingStats(): StagingStats {
    return this.staging.snapshot();
  }

  private recordStaging(
    hash: string,
    sample: StagingSample,
    staged = true,
  ): void {
    const info = (staged ? this.g.staged_info?.(hash).split(",") : null) ?? [
      "other",
      "0",
    ];
    sample.bytesOut = Number(info[1]);
    this.staging.record(info[0], sample);
  }

  stage(
    hash: string,
    bytes: Uint8Array,
    sample = stagingSample(),
  ): string | null {
    sample.digestPath = "wasm";
    const ptr = this.g.alloc_payload(bytes.length);
    let t = performance.now();
    new Uint8Array(this.memory.buffer, ptr, bytes.length).set(bytes);
    sample.copyMs += performance.now() - t;
    sample.bytesIn += bytes.length;
    t = performance.now();
    const result = this.g.stage_payload(bytes.length, hash);
    // Whole-body staging includes its hash in this export's finish time.
    sample.finishMs += performance.now() - t;
    this.recordStaging(hash, sample, result >= 0);
    return result < 0 ? this.g.error() : null;
  }

  isKtx2(hash: string, restore = false): boolean {
    return restore
      ? this.g.is_restore_ktx2?.(hash) === true
      : this.g.is_ktx2(hash);
  }

  async stageKtx2(
    hash: string,
    bytes: Uint8Array,
    transcoder: BasisTranscoder,
    current: () => boolean,
    sample = stagingSample(),
    restore = false,
  ): Promise<KtxStage> {
    const g = this.g;
    const verify = restore ? g.stage_restore_ktx2 : g.stage_ktx2;
    const stage = restore
      ? g.stage_restore_transcoded
      : (g.stage_http_transcoded ?? g.stage_transcoded);
    if (!verify || !stage || !this.isKtx2(hash, restore))
      return { kind: "discarded" };
    sample.digestPath = "wasm";
    sample.bytesIn += bytes.length;
    const write = (data: Uint8Array) => {
      const ptr = g.alloc_payload(data.length);
      const start = performance.now();
      new Uint8Array(this.memory.buffer, ptr, data.length).set(data);
      sample.copyMs += performance.now() - start;
      return data.length;
    };
    const result = await stageKtx(
      () => {
        const len = write(bytes);
        const start = performance.now();
        const rc = verify.call(g, len, hash);
        sample.finishMs += performance.now() - start;
        return rc < 0 ? g.error() : null;
      },
      () => {
        const { gpu_formats } = JSON.parse(g.delivery_json()) as {
          gpu_formats: string;
        };
        return transcoder.transcode(bytes, gpu_formats.split(","));
      },
      (t) => {
        const len = write(t.data);
        const start = performance.now();
        const rc = stage.call(g, len, hash, t.format);
        sample.finishMs += performance.now() - start;
        return rc < 0 ? g.error() : null;
      },
      () => current() && this.instance === g,
    );
    if (result.kind !== "discarded" && current() && this.instance === g) {
      if (restore && result.kind === "staged") {
        // Restore provides the texture immediately, bypassing the transaction staging table.
        sample.bytesOut = result.texture.level0Bytes;
        this.staging.record(
          result.texture.format === "RGBA8" ? "rgba8Texture" : "otherTexture",
          sample,
        );
      } else {
        this.recordStaging(hash, sample, result.kind === "staged");
      }
    }
    return result;
  }

  transcodeFailed(hash: string): string[] {
    return this.g.transcode_failed_current?.(hash).match(/.{64}/g) ?? [];
  }

  stageStream(
    hash: string,
    sizeHint: number,
    sample = stagingSample(),
    workerDigest?: string,
  ): StagingStream {
    const g = this.g;
    const hint = Math.max(0, Math.floor(sizeHint)) >>> 0;
    if (workerDigest === undefined || !g.stream_begin_hashed)
      sample.digestPath = "wasm";
    // Only the buffered worker path supplies a digest; network streams keep hashing in wasm.
    const id =
      workerDigest === undefined || !g.stream_begin_hashed
        ? g.stream_begin(hash, hint)
        : g.stream_begin_hashed(hash, workerDigest, hint);
    let refused = id < 0 ? g.error() : null;
    let open = id > 0;
    // A reconnect that rebuilt the instance (or a dispose) dropped the stream with it.
    const live = (): boolean => open && this.instance === g;
    const memory = this.memory;
    let recorded = false;
    const record = (staged = false) => {
      if (recorded) return;
      recorded = true;
      if (this.instance === g) this.recordStaging(hash, sample, staged);
      else this.staging.record("other", sample);
    };
    return {
      write(chunk) {
        if (!live() || chunk.length === 0) return;
        const ptr = g.stream_chunk_ptr(id, chunk.length);
        if (ptr === 0) {
          open = false; // a reset dropped it
          refused = "resource-unavailable: the payload stream was dropped";
          return;
        }
        // The view is taken after the reservation, which may have grown the memory.
        let t = performance.now();
        new Uint8Array(memory.buffer, ptr, chunk.length).set(chunk);
        sample.copyMs += performance.now() - t;
        sample.bytesIn += chunk.length;
        t = performance.now();
        g.stream_commit(id, chunk.length);
        sample.commitMs += performance.now() - t;
      },
      finish() {
        if (!live()) {
          record();
          return (
            refused ?? "resource-unavailable: the payload stream was dropped"
          );
        }
        open = false;
        const t = performance.now();
        const result = g.stream_finish(id);
        sample.finishMs += performance.now() - t;
        record(result >= 0);
        return result < 0 ? g.error() : null;
      },
      abort() {
        if (live()) g.stream_abort(id);
        open = false;
        record();
      },
    };
  }

  isStaged(hash: string): boolean {
    return this.g.is_staged(hash);
  }

  provideStaged(): string | null {
    return this.g.provide_staged() < 0 ? this.g.error() : null;
  }

  takeStaged(hash: string): string | null {
    return this.g.restore_take(hash) < 0 ? this.g.error() : null;
  }

  deferPayload(hash: string): string | null {
    return this.g.defer_payload(hash) < 0 ? this.g.error() : null;
  }

  revisit(seq: number): boolean {
    // Shader code that arrived compiles before the apply that draws its materials; a process
    // shader's arrival re-creates its emitters, which the next apply steps (no host time passed
    // here, so nothing is stepped or uploaded).
    // A prepared transaction may still be fetching shader code; prepareApply defines it once
    // its payloads are provided or deferred. The wasm revisit declines while it is prepared.
    if (!this.transactionPending) {
      try {
        this.programsHeld = definePrograms(
          this.g,
          this.programs,
          undefined,
          LIVE_PROGRAM_BUDGET,
        );
      } catch (e) {
        if (e instanceof ProgramError)
          throw new StreamFailure(seq, e.reason, e.message);
        throw e;
      }
    }
    this.particles.syncOnly(this.g, this.memory);
    return this.g.revisit() > 0;
  }

  named(hashes: readonly string[]): Uint8Array {
    if (hashes.length === 0) return new Uint8Array(0);
    return this.g.names_mask(hashes.join(""));
  }

  dropStaged(hash: string): boolean {
    return this.g.drop_staged(hash);
  }

  restoreUnavailable(hash: string): string | null {
    return this.g.restore_unavailable(hash) < 0 ? this.g.error() : null;
  }

  prepareApply(seq: number): void {
    try {
      this.programsHeld = definePrograms(
        this.g,
        this.programs,
        undefined,
        LIVE_PROGRAM_BUDGET,
      );
    } catch (e) {
      if (e instanceof ProgramError)
        throw new StreamFailure(seq, e.reason, e.message);
      throw e;
    }
    this.particles.step(this.g, this.memory);
    this.particleUploadReady = false;
  }

  pollPrograms(): boolean {
    const g = this.instance;
    if (g === null) return false;
    const before = this.programs.defined + this.programs.refused;
    if (
      !this.transactionPending &&
      (this.programsHeld ||
        (this.lightingOffered && g.pending_lighting?.() === true))
    ) {
      try {
        this.programsHeld = definePrograms(
          g,
          this.programs,
          undefined,
          LIVE_PROGRAM_BUDGET,
        );
      } catch (e) {
        if (e instanceof ProgramError)
          throw new StreamFailure(this.lastAcceptedSeq, e.reason, e.message);
        throw e;
      }
    }
    const settled = g.poll_programs?.() ?? 0;
    // A held slice can define or refuse synchronously, with no GL link reporting a settle.
    if (settled === 0)
      return this.programs.defined + this.programs.refused !== before;
    // A failed link was counted defined when it began: it draws shaderless, as refused.
    const failed = settled >>> 16;
    this.programs.defined -= failed;
    this.programs.refused += failed;
    return true;
  }

  private makeParticles(): GswParticles {
    const particles = new GswParticles(
      this.particlePacing,
      () => {
        // Uploads happen off-frame; reapply and GL draws stay on the frame callback.
        this.particleUploadReady = true;
      },
      this.staticParticles,
    );
    particles.pauseIdle(this.particleIdlePaused);
    return particles;
  }

  private resetParticles(): void {
    this.particles.dispose();
    this.particleUploadReady = false;
    this.particles = this.makeParticles();
  }

  setDrawBatching(mask: number): void {
    if (this.drawBatching !== mask) this.drawBatchingDirty = true;
    this.drawBatching = mask;
    this.instance?.set_draw_batching?.(mask);
  }

  setStaticShaders(on: boolean): void {
    if (this.staticShaders !== on) this.staticShadersDirty = true;
    this.staticShaders = on;
    this.instance?.set_static_shaders?.(on);
  }

  setStaticBackground(on: boolean): void {
    if (this.staticBackground !== on) this.staticBackgroundDirty = true;
    this.staticBackground = on;
    this.instance?.set_static_background?.(on);
  }

  setBackingScale(scale: number): void {
    checkBackingScale(scale);
    if (this.disposed || this.backingScale === scale) return;
    this.instance?.set_backing_scale?.(scale);
    this.backingScale = scale;
    this.backingScaleDirty = true;
  }

  getBackingScale(): RenderStreamBackingInfo | null {
    const json = this.instance?.backing_info?.();
    if (!json) return null;
    const info = JSON.parse(json) as {
      scale: number;
      backing_w: number;
      backing_h: number;
      presentation_w: number;
      presentation_h: number;
    };
    return {
      scale: info.scale,
      backingWidth: info.backing_w,
      backingHeight: info.backing_h,
      presentationWidth: info.presentation_w,
      presentationHeight: info.presentation_h,
    };
  }

  setReleaseUploaded(on: boolean): void {
    this.releaseUploaded = on;
    this.instance?.set_release_uploaded(on);
  }

  releaseStep(budgetPx: number): number {
    return this.g.release_step(budgetPx);
  }

  setCoverTiles(on: boolean): void {
    this.coverTiles = on;
    // draw() settles pending cover work, so this needs no reapply/dirty flag.
    this.instance?.set_cover_tiles?.(on);
  }

  setDamageRedraw(on: boolean): void {
    this.damageRedraw = on;
    this.instance?.set_damage_redraw?.(on);
  }

  setDamageLimits(limits: CoreDamageLimits | null): void {
    this.damageLimits = limits;
    if (this.instance) applyDamageLimits(this.instance, limits);
  }

  enableItemRespecification(): void {
    this.respecifyItems = true;
    this.instance?.set_respecify_items?.(true);
  }

  setStaticParticles(on: boolean): void {
    this.staticParticles = on;
    this.particles.setStaticParticles(on);
  }

  pauseParticles(paused: boolean): void {
    this.particleIdlePaused = paused;
    this.particles.pauseIdle(paused);
  }

  settleParticles(_seq: number): boolean {
    const g = this.instance;
    // A resize already rebuilt and applied an idle picture in wasm. Schedule its draw even
    // when no host transaction or particle work arrives. A pending transaction owns its apply.
    if (g !== null && this.backingScaleDirty && !this.transactionPending) {
      this.backingScaleDirty = false;
      return true;
    }
    if (g === null || g.reapply === undefined) return false;
    const uploaded =
      this.particles.settling && this.particles.settle(g, this.memory);
    if (
      !uploaded &&
      !this.particleUploadReady &&
      !this.staticShadersDirty &&
      !this.staticBackgroundDirty &&
      !this.drawBatchingDirty
    )
      return false;
    this.particleUploadReady = false;
    const applied = g.reapply() > 0;
    if (applied) {
      this.staticShadersDirty = false;
      this.staticBackgroundDirty = false;
      this.drawBatchingDirty = false;
    }
    return applied;
  }

  apply(seq: number): void {
    this.transactionPending = false;
    if (this.g.apply() < 0) throw failWith(seq, this.g.error());
    this.staticShadersDirty = false;
    this.staticBackgroundDirty = false;
    this.drawBatchingDirty = false;
    this.backingScaleDirty = false;
  }

  draw(seq: number): void {
    if (this.particles.expire(this.g, this.memory)) this.g.reapply?.();
    const result = this.g.draw();
    if (result === -2) throw new DrawLost();
    if (result < 0) throw failWith(seq, this.g.error());
    this.particles.consumed();
    this.uploadFallbackPending ||= result > 0;
  }

  rigid3dSubmitted(): void {
    this.g.rigid3d_submitted?.();
  }

  redraw(seq: number): "ok" | "lost" {
    if (this.particles.restored()) this.g.reapply?.();
    if (this.particles.expire(this.g, this.memory)) this.g.reapply?.();
    const result = this.g.draw();
    if (result >= 0) {
      this.particles.consumed();
      this.uploadFallbackPending ||= result > 0;
      return "ok";
    }
    const err = this.g.error();
    if (/lost/i.test(err)) return "lost";
    throw failWith(seq, err);
  }

  stopAstc(): void {
    this.uploadFallbackPending ||= (this.g.stop_astc?.() ?? 0) > 0;
  }

  astcStopped(): boolean {
    return this.astcRejected || this.instance?.astc_stopped?.() === true;
  }

  takeUploadFallback(): UploadFallback | undefined {
    if (!this.uploadFallbackPending) return undefined;
    this.uploadFallbackPending = false;
    return takeUploadFallback(this.g);
  }

  restoreMissing(): string[] {
    const missing = this.g.restore_missing();
    return missing === "" ? [] : missing.split(",");
  }

  reset(keepPayloads: boolean): void {
    this.uploadFallbackPending = false;
    this.resetParticles();
    this.instance?.live_reset(keepPayloads);
    this.overrideTable = null;
    this.overrideResend = false;
    this.programsHeld = false;
    this.transactionPending = false;
    this.backingScaleDirty = false;
    this.lastAcceptedSeq = 0;
    this.clientFlipbooksGranted = false;
  }

  heapBytes(): number {
    return this.instance === null ? 0 : this.memory.buffer.byteLength;
  }

  residency(): RenderStreamResidency | undefined {
    const json = this.instance?.residency_json?.();
    if (!json) return undefined;
    const r = JSON.parse(json);
    return {
      entries: r.entries,
      bytes: r.bytes,
      glTextureBytes: r.gl_texture_bytes,
      pinnedBytes: r.pinned_bytes,
      decodedTextureBytes: r.decoded_texture_bytes,
      blockTextureBytes: r.block_texture_bytes,
      halfTextureBytes: r.half_texture_bytes,
      releasedTextures: r.released_textures,
      releasedTextureBytes: r.released_texture_bytes,
      releasedTotal: r.released_total,
    };
  }

  coverStats(): RenderStreamCoverStats | undefined {
    const json = this.instance?.cover_json?.();
    if (!json) return undefined;
    const r = JSON.parse(json);
    return {
      culledDraws: r.culled_draws,
      culledTiles: r.culled_tiles,
      tileHiddenPixels: r.tile_hidden_pixels,
      drawnOps: r.drawn_ops,
    };
  }

  programCounts(): Readonly<ProgramCounts> {
    return { ...this.programs };
  }

  // The recorder's one copy per received message, made only when asked (`copyDecoded`).

  takeDecoded(): Uint8Array | null {
    return this.decoded;
  }

  // The extension host's calls (never made by a client with no extension).

  itemMetaJson(): string {
    return this.g.item_meta_json();
  }

  setMotion(on: boolean): boolean {
    this.motionOn = on;
    const g = this.instance;
    if (g === null) return true;
    if (
      typeof g.set_motion !== "function" ||
      typeof g.motion_ptr !== "function"
    )
      return false;
    g.set_motion(on);
    return true;
  }

  motion(): CoreMotion | null {
    const g = this.instance;
    if (!this.motionOn || g === null || typeof g.motion_ptr !== "function")
      return null;
    if (
      this.motionU32 === null ||
      this.motionU32.buffer !== this.memory.buffer
    ) {
      const ptr = g.motion_ptr();
      this.motionAnim = (g.motion_len?.() ?? 0) >= 4 * MOTION_FIELDS.length;
      const fields = this.motionAnim ? MOTION_FIELDS.length : MOTION_ANIM_PX;
      this.motionU32 = new Uint32Array(this.memory.buffer, ptr, fields);
      this.motionF32 = new Float32Array(this.memory.buffer, ptr, fields);
    }
    const u = this.motionU32;
    const f = this.motionF32 as Float32Array;
    const out = this.motionOut;
    out.seq = u[MOTION_SEQ];
    out.changes = u[MOTION_CHANGES];
    out.maxPx = f[MOTION_MAX_PX];
    out.colorStep = f[MOTION_COLOR_STEP];
    if (this.motionAnim) {
      out.animPx = f[MOTION_ANIM_PX];
      out.animColorStep = f[MOTION_ANIM_COLOR];
    }
    return out;
  }

  movementRequest(json: string): string {
    return this.instance?.movement_request?.(json) ?? "null";
  }

  setLogRemoved(on: boolean): void {
    this.logRemoved = on;
    this.instance?.set_log_removed(on);
  }

  takeRemoved(): Uint32Array {
    return this.g.take_removed();
  }

  /** Whole override table, 16 floats per id; last four are clip outsets (L/T/R/B). */
  setOverrides(ids: Uint32Array, vals: Float32Array): void {
    if (this.writeOverrides(ids, vals) < 0)
      throw failWith(this.seqOrNull(), this.g.error());
    this.overrideTable = ids.length > 0 ? [ids.slice(), vals.slice()] : null;
    this.overrideResend = false;
  }

  private writeOverrides(ids: Uint32Array, vals: Float32Array): number {
    const g = this.g;
    let packed = vals;
    if (!g.override_raise_supported?.()) {
      // Older wasm treats any nonzero mode other than 2 as frozen.
      for (let k = 11; k < vals.length; k += 16) {
        const hold = vals[k] - OVERRIDE_RAISE_FLAG;
        if (hold === 0 || hold === 1 || hold === 2) {
          if (packed === vals) packed = vals.slice();
          packed[k] = hold;
        }
      }
    }
    return g.set_overrides(ids, packed);
  }

  refreshOverrides(): number {
    return this.g.refresh_overrides();
  }

  invalidateStatic(id: number): boolean {
    return this.instance?.invalidate_static?.(id) ?? false;
  }

  staticCacheStats(): StaticCacheStats | undefined {
    const json = this.instance?.static_cache_json?.();
    return json === undefined ? undefined : JSON.parse(json);
  }

  /** A view of the core's one scratch row (no copy, no allocation): valid until the next
   * `queryItem` on this core. */
  queryItem(id: number): ArrayLike<number> {
    const g = this.instance;
    if (g === null || g.query_item(id) === 0) return NO_ROW;
    let v = this.itemView;
    if (v === null || v.buffer !== this.memory.buffer) {
      v = new Float64Array(
        this.memory.buffer,
        g.query_item_ptr(),
        ITEM_ROW_STRIDE,
      );
      this.itemView = v;
    }
    return v;
  }

  queryParent(id: number): number | null {
    const g = this.instance;
    if (!g) return null;
    const parent = g.query_parent ? g.query_parent(id) : this.queryItem(id)[0];
    return parent >= 0 ? parent : null;
  }

  queryAncestry(ids: ArrayLike<number>, out: ParentEdges): boolean {
    const g = this.instance;
    if (!g?.query_ancestry || !g.query_ancestry_ptr) return false;
    out.begin();
    const n = ids.length;
    if (n === 0) return true;
    const idsPtr = g.query_ids(n);
    new Uint32Array(this.memory.buffer, idsPtr, n).set(ids);
    const count = g.query_ancestry(n);
    if (count === 0) {
      // Without state, each candidate's parent query would return null.
      for (let i = 0; i < n; i++) out.set(ids[i], null);
      return true;
    }
    const pairsPtr = g.query_ancestry_ptr();
    const pairs = new Float64Array(this.memory.buffer, pairsPtr, count * 2);
    for (let i = 0; i < pairs.length; i += 2) {
      const parent = pairs[i + 1];
      out.set(pairs[i], parent >= 0 ? parent : null);
    }
    return true;
  }

  itemVisible(id: number): boolean {
    return this.instance !== null && this.instance.item_visible(id) === 1;
  }

  queryItems(ids: ArrayLike<number>, out: Float64Array): void {
    const g = this.instance;
    const n = ids.length;
    if (g === null) {
      fillUnknownRows(out, n);
      return;
    }
    if (n === 0) return;
    const idsPtr = g.query_ids(n);
    new Uint32Array(this.memory.buffer, idsPtr, n).set(ids);
    const p = g.query_items(n);
    out.set(new Float64Array(this.memory.buffer, p, n * ITEM_ROW_STRIDE));
  }

  itemsVisible(ids: ArrayLike<number>, out: Uint8Array): void {
    const g = this.instance;
    const n = ids.length;
    if (g === null || n === 0) {
      out.fill(0, 0, n);
      return;
    }
    const idsPtr = g.query_ids(n);
    new Uint32Array(this.memory.buffer, idsPtr, n).set(ids);
    const visibilityPtr = g.items_visible(n);
    const v = new Uint8Array(this.memory.buffer, visibilityPtr, n);
    for (let k = 0; k < n; k++) out[k] = v[k] === 1 ? 1 : 0;
  }

  /** Strictly greater on a new instance than anything the old one answered. */
  queryEpoch(): number {
    const g = this.instance;
    const e = this.epochBase + (g === null ? 0 : g.query_epoch());
    this.epochLast = e;
    return e;
  }

  queryControlRect(id: number): ArrayLike<number> {
    return this.instance?.query_control_rect(id) ?? [];
  }

  querySubtreeRect(id: number): ArrayLike<number> {
    return this.instance?.query_subtree_rect(id) ?? [];
  }

  queryChildren(id: number): Uint32Array {
    return this.instance?.query_children(id) ?? new Uint32Array(0);
  }

  // On demand only; nothing here runs per frame. A failed rebuild has no instance to query.

  hitTest(x: number, y: number): number | null {
    const id = this.instance?.hit_test(x, y) ?? -1;
    return id < 0 ? null : id;
  }

  /** The mouse filters `hitTest` / `toGame` pick by, whole (1 STOP/PASS, 2 IGNORE). */
  setHitFilters(ids: Uint32Array, filters: Uint8Array): void {
    const g = this.instance;
    if (g && g.set_hit_filters(ids, filters) < 0)
      throw failWith(this.seqOrNull(), g.error());
  }

  /** The order `hitTest` / `toGame` pick by: topmost-drawn order, or Godot's GUI tree order. */
  setPickOrder(order: "drawn" | "tree"): void {
    const g = this.instance;
    if (g && g.set_pick_order(order === "tree" ? 1 : 0) < 0)
      throw failWith(this.seqOrNull(), g.error());
  }

  /** `[item (-1: none), x, y]` of the drawn point mapped to the game's, or empty (a singular
   * override). */
  toGame(x: number, y: number): ArrayLike<number> {
    return this.instance?.to_game(x, y) ?? [];
  }

  /** The changed snapshot, or null if unchanged or unavailable. Read after drawing. */
  pickSnapshot(): PickSnapshot | null {
    const result = this.instance?.pick_snapshot?.();
    if (result?.[4] !== 0) return null;
    const [wordPtr, wordCount, floatPtr, floatCount] = result;
    const memory = this.memory.buffer;
    const u32 = new Uint32Array(memory, wordPtr, wordCount).slice();
    const f32 = new Float32Array(memory, floatPtr, floatCount).slice();
    // The u32 header stores the two f64 ratios in little-endian order after the mode.
    const ratios = new DataView(
      memory,
      wordPtr + Uint32Array.BYTES_PER_ELEMENT,
      16,
    );
    return {
      order: u32[0] === 1 ? "tree" : "drawn",
      ratio: [ratios.getFloat64(0, true), ratios.getFloat64(8, true)],
      u32,
      f32,
    };
  }

  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    this.particles.dispose();
    this.coding?.free();
    this.coding = null;
    this.instance?.free();
    this.instance = null;
    this.statsView = null;
    this.overrideTable = null;
    this.overrideResend = false;
    this.motionU32 = null;
    this.retireQueries();
    this.decoded = null;
  }

  /** The instance is going: its scratch view dies and the next epoch starts past its last. */
  private retireQueries(): void {
    this.itemView = null;
    this.epochBase = this.epochLast + 1;
    this.epochLast = this.epochBase;
  }

  private seqOrNull(): number | null {
    return this.lastAcceptedSeq > 0 ? this.lastAcceptedSeq : null;
  }

  damageStats(): Readonly<CoreDamageStats> | undefined {
    const st = this.stats();
    if (st.length <= STAT_DAMAGE_REGIONS) return undefined;
    const out = this.damage;
    out.mode = st[STAT_DAMAGE_MODE];
    out.us = st[STAT_DAMAGE_US];
    out.permille = st[STAT_DAMAGE_PERMILLE];
    out.regions = st[STAT_DAMAGE_REGIONS];
    out.drawCalls = st[STAT_EXECUTED_CALLS];
    // An older core's shorter block lacks these: report 0.
    out.reason = st[STAT_DAMAGE_REASON] ?? 0;
    out.screenCopies = st[STAT_SCREEN_COPIES] ?? 0;
    out.surfacePasses = st[STAT_SURFACE_PASSES] ?? 0;
    out.triggerKind = st[STAT_TRIGGER_KIND] ?? 0;
    out.triggerId = st[STAT_TRIGGER_ID] ?? 0;
    out.triggerDetail = st[STAT_TRIGGER_DETAIL] ?? 0;
    return out;
  }

  applyStats(): CoreApplyStats {
    const st = this.stats();
    const out = this.applied;
    out.structural = st[STAT_STRUCTURAL] !== 0;
    out.why = st[STAT_WHY];
    out.backBufferItems = st[STAT_BACK_BUFFER_ITEMS];
    out.surfacesRendered = st[STAT_SURFACES_RENDERED];
    out.surfacesSkipped = st[STAT_SURFACES_SKIPPED];
    out.surfacesUnchanged = st[STAT_SURFACES_UNCHANGED];
    out.surfacesAllocated = st[STAT_SURFACES_ALLOCATED];
    out.surfacePixels = st[STAT_SURFACE_PIXELS];
    return out;
  }

  /** The stats block (lib.rs `Stats`), its view re-derived whenever memory grew. */
  private stats(): Uint32Array {
    if (this.statsView === null || this.statsView.buffer !== this.memory.buffer)
      this.statsView = new Uint32Array(
        this.memory.buffer,
        this.g.stats_ptr(),
        statsWords(this.g),
      );
    return this.statsView;
  }

  private readNeeded(code: number): Needed[] {
    if (code !== ACCEPT_NEEDS_PAYLOADS) return [];
    const g = this.g;
    const n = g.needed_count();
    const hashes = new Uint8Array(this.memory.buffer, g.needed_ptr(), 32 * n);
    const kinds = new Uint8Array(this.memory.buffer, g.needed_kinds_ptr(), n);
    const out: Needed[] = [];
    const required =
      n -
      (this.clientFlipbooksGranted ? (g.needed_flipbook_count?.() ?? 0) : 0);
    for (let k = 0; k < required; k++)
      out.push({
        hash: hex(hashes.subarray(32 * k, 32 * k + 32)),
        kind: kinds[k],
      });
    for (let k = required; k < n; k++)
      out.push({
        hash: hex(hashes.subarray(32 * k, 32 * k + 32)),
        kind: kinds[k],
        flipbookOnly: true,
      });
    return out;
  }
}

/** A failing record's seq (receiver.gd `_receive_binary`): its meta's integer `seq` for a
 * transaction (or a record that did not decode), else the next expected seq; null for a resource
 * or end record. Read from the message's own meta JSON, off the frame path. */
export function failureSeq(buf: ArrayBuffer, expected: number): number | null {
  try {
    const v = new DataView(buf);
    const metaLen = v.getUint32(4, true);
    const meta = JSON.parse(
      new TextDecoder().decode(new Uint8Array(buf, 8, metaLen)),
    ) as { type?: string; seq?: unknown };
    if (meta.type === "resource" || meta.type === "end") return null;
    return Number.isInteger(meta.seq) ? (meta.seq as number) : expected;
  } catch {
    return expected;
  }
}

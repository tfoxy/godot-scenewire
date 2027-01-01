// The client's live protocol loop.
//
// 1. A message decodes and validates in its own event (one copy into wasm, W11t live coding
//    first), is acked `received`, and queues.
// 2. With `applyOn: "message"` (the default): while frame callbacks run, nothing waits ahead of
//    it and fewer than MESSAGE_APPLY_MAX_UNDRAWN applied transactions wait for a draw, the same
//    event applies it (ack `applied`) when it needs no payload, or starts its fetches.
// 3. Otherwise one frame callback (rAF) runs the connection phases, then the pending
//    transaction's fetches (each payload verified by wasm on arrival), then apply, ack
//    `applied`. Every frame callback with an apply since its last draw draws the newest applied
//    state once and acks `submitted` for each of them.
// Applied, for a transaction that needs no payload, means accepted into the applier's prepared
// state (the core merges every transaction accepted since its last run): the applier itself
// (lowering, the cover walk, the draw list) and the per-apply glue (programs, particles) run once,
// in the frame callback that draws, for every transaction applied since the last one. A host
// frame rate above the draw rate costs one accept per transaction, not one apply. A transaction
// that needs payloads runs the applier when its payloads are in (the earlier ones with it), so
// its payloads go in right before the run that takes them; until then the transactions applied
// before it wait with it and are not drawn (at most `resourceHoldMs`).
// Credit (`applied` by default, or `submitted`) never comes on receipt alone: a hidden
// page runs no frame callback, so after MESSAGE_APPLY_MAX_FRAME_GAP_MS arrivals wait for one, no
// credit returns and the hub stops publishing to this connection.
//
// Credit window 2: a transaction that arrives while another waits for its payloads folds
// into it in place, and several queued transactions apply in one callback, drawing the newest;
// each folded one is acked with it. Window 1 (the host's grant may be 1) keeps the superseded path:
// the newest is applied by a fresh applier.
//
// Bounded hold: a transaction waits for its payloads at most `resourceHoldMs` (from the first
// callback that found one missing). Then it applies without the texture and mesh payloads still in
// flight ("deferred"): what draws them is not drawn, except that an image changed in place, with
// the same size and format, keeps its old content. The rest is drawn, and acks flow, so the host
// keeps publishing. A later transaction needing a deferred payload does not wait for it again. The
// fetches go on; each deferred payload that arrives goes into the store, and the next apply, or
// with none waiting a revisit (an apply over the same state, no ack), draws what needs it. Shader
// code defers too: a material whose code is not in has no program, and what it draws (and whatever
// inherits it) is omitted, never drawn shaderless, until the code arrives and compiles before the
// revisit or apply that draws it.
//
// Unavailable payloads: a GET settles on its own (`missing`: 404, 410; `temporary`: 408, 429,
// 5xx, a rejected request, a stall), the other GETs and the queue go on, and the payload is
// retried up to three times on temporary failure while still needed (250/500/1000 ms backoff).
// Missing payloads and exhausted fast retries settle unavailable: deferred as above. Temporary
// failures keep retrying at a slower pace while named; missing payloads are fetched
// afresh after leaving and reentering the names or on reconnect.
// After each accepted transaction the loop asks the core which tracked payloads (queued, waiting
// to retry, in flight, deferred, unavailable) the state still names (one batched call, none while
// it tracks nothing): a queued GET or retry of one no longer
// named is dropped, one in flight goes on (its body is verified and kept if it is named again,
// dropped if not; its failure is that older naming's and says nothing about a newer one), and a
// deferred or unavailable one stops being tracked. A `fatal` GET (401, 403, another status, a
// request that cannot be made), a body that fails verification or decoding, and a protocol error
// still fail the stream. `stats().resources` reports the unavailable payloads (counts and the last
// RESOURCE_LOG_MAX, deduplicated by hash); none is ever a failed status.
//
// Loss: a close without an end record, other than 1002/1008/1009, reconnects as a fresh session
// (the applier is reset, the payload store, the compiled module and the browser's
// HTTP cache are kept), after 1, 2, 4, 8 s and then every 10 s; the count resets once a connection
// draws. A coding failure asks a `coding` resync in place (W11t, GTS `transport_skip`), and the
// full it forces is applied by a rebuilt applier that inherits the GPU residency (GRH). A WebGL
// context loss holds the loop; after the restore, one callback redraws the last applied state
// in place, refetching any resident payload the store no longer holds. One that cannot be fetched
// is unavailable: what drew it leaves residency and is re-lowered (a revisit, or the apply of the
// transaction waiting), and the rest draws.

import type { BasisTranscoder } from "../../../render-stream/web/basis-transcoder/client";
import { type AckStage, AckWriter } from "./ack";
import { type ColdPayload, ColdTracker } from "./cold";
import type {
  InputEchoAnswer,
  Needed,
  RenderStreamCoverStats,
  RenderStreamResidency,
  SessionMeta,
  StreamCore,
} from "./core";
import {
  DrawLost,
  FLIPBOOK_ANIMATING,
  FLIPBOOK_CHANGED,
  FLIPBOOK_VISIBLE,
  failWith,
  StreamFailure,
} from "./core";
import { type RenderStreamEndpoint, sameEndpoint } from "./endpoint";
import type { ExtensionHost, ItemMetaRequestJson } from "./extensions";
import { type FetchResult, LiveFetcher } from "./fetcher";
import {
  FrameCap,
  frameCapLimits,
  motionWake,
  type RenderStreamFrameCap,
  type RenderStreamFrameCapBounds,
} from "./frame-cap";
import { clientHello, type LoadingPreviewRequest, withoutAstc } from "./hello";
import { type HintLead, HintTable } from "./hints";
import type { LatProbe } from "./lat-probe";
import {
  PacingStarvationTracker,
  type RenderStreamPacing,
  resolvePacing,
} from "./pacing";
import type { ProgramCounts } from "./programs";
import type { RenderStreamRecorder } from "./recorder";
import { FETCH_PARALLEL } from "./resource-limits";
import type { ResourceMemory } from "./resource-memory";
import { SaverPacer, type SaverSlot } from "./saver";
import type { StagingStats } from "./staging";
import type {
  RenderStreamTransport,
  RenderStreamTransportFactory,
} from "./transport";

/** The failure reasons the client reports (the receiver's typed names, plus the client's own).
 * `core-load-failed`'s detail says why: `stale core: ...`, `timeout after <ms> ms in <steps>`. */
export type RenderStreamFailureReason =
  | "live-connect-failed"
  | "host-error"
  /** The host's capture has `canvas2d` on and the stream descriptor did not offer it. */
  | "canvas2d-required"
  | "live-disconnected"
  | "resource-unavailable"
  | "receiver-error"
  | "core-load-failed"
  | "no-webgl2"
  | (string & {});

export type RenderStreamStatus =
  | { kind: "connecting" }
  /** A session arrived (`firstFrame` false) or drew its first frame (`firstFrame` true).
   * A presentation re-hello with a picture already on screen skips the loading status. */
  | { kind: "streaming"; firstFrame: boolean }
  | { kind: "reconnecting"; attempt: number; inMs: number }
  | { kind: "failed"; reason: RenderStreamFailureReason; detail: string }
  | { kind: "ended" };

export interface RenderStreamStats {
  /** Whether the stream canvas has a desynchronized context. `stats()` reports false before
   * context creation. Optional so consumer stats literals remain compatible. */
  lowLatencyCanvas?: boolean;
  /** What the canvas granted for a `lowLatencyContext` request. Present only with that request
   * on a low-latency canvas. */
  lowLatencyContext?: {
    requested: { alpha?: boolean; drawingBuffer?: string };
    desynchronized: boolean | null;
    alpha: boolean | null;
    /** The drawing buffer's format now (`rgba8`, `srgb8a8`, `rgba16f` or hex), read on demand. */
    drawingBufferFormat: string | null;
    drawingBufferSize: [number, number] | null;
    /** Why part of the request was refused or unsupported. */
    issues: string[];
  };
  /** Frame callbacks skipped by the GPU draw gate across connections. Present with the low-latency canvas. */
  lowLatencyGateSkips?: number;
  /** Frame callbacks the GPU gate let through after local input. Present with the low-latency canvas. */
  lowLatencyGateInputBypasses?: number;
  /** Frame callbacks until a fence is observed signalled, over the latest 120 draws.
   * Present when GPU fence measurement is active. */
  lowLatencyFenceLag?: { p50: number; p95: number; max: number; n: number };
  /** Outstanding fences evicted at capacity across connections. */
  lowLatencyFenceDropped?: number;
  /** Cached static roots and lifecycle totals; absent on older wasm. Read on demand. */
  staticCache?: import("./core").StaticCacheStats;
  /** Selected preset, or null when using the credit knobs directly. The pacing fields through
   * `draws` are set by `stats()` before disposal; optional so consumer stats literals remain
   * compatible, as with `frameCap`. */
  pacing?: RenderStreamPacing | null;
  /** Whether balanced has fallen back to fidelity for subsequent connections. */
  pacingFallback?: boolean;
  /** The current connection's hello stage, or the next one's before connecting. */
  creditStage?: CreditStage;
  /** The session's granted credit window; null before a session. */
  creditWindowGranted?: number | null;
  /** Starved cycles / sampled cycles in the last PACING_TRIAL_CYCLES eligible completed cycles after
   * the first drawn frame, excluding payload work. Only during the active balanced trial (submitted
   * stage, any session grant); null before a sample or outside the trial. */
  starvedCycleShare?: number | null;
  /** Presented stream draws over all connections, including revisits and restored redraws.
   * Uses the loop's drawSerial counter. */
  draws?: number;

  /** Opt-in tween diagnostics; pauses count payload waits, not frame callbacks. */
  clientTweens?: {
    payload_wait_pauses: number;
    /** /19 material diagnostics from rs-core, absent with older core builds. */
    material_begins?: number;
    material_retired?: number;
    live_material_tweens?: number;
    held_material_components?: number;
    [key: string]: number | undefined;
  };

  /** Draws in the last second (up to 256), by damage mode: off, full, partial, skip. */
  damageModeCounts?: readonly [number, number, number, number];
  /** Medians over those draws, or null before one: planning microseconds, damaged target
   * permille, and redraw region count. Sampling uses preallocated rings. */
  damageUsP50?: number | null;
  damagePermilleP50?: number | null;
  damageRegionsP50?: number | null;
  /** Full draws in the same window by reason code (keys present only for reasons seen):
   * 1 first frame, 2 invalidated, 3 dirty-all upload, 4 a changed region reaches a screen reader,
   * 5 a reader or mipmap reads history, 6 damaged area over the limit, 7 replayed calls over the
   * limit; executor invalidations: 100 a surface pass drew (or a surface target was freed), 101
   * context restored, 102 root target reallocated, 103 orientation, 104 sabotage, 105 damage
   * option, 106 batching option. */
  damageReasonCounts?: Readonly<Record<number, number>>;
  /** The newest draws (up to DAMAGE_FRAMES = 128), oldest first, one entry per successful draw:
   * `t` is the loop clock at the draw (ms, the drawing thread's `performance.now()`), `mode` as in
   * `damageModeCounts`, `reason` as in `damageReasonCounts` (0 unless full), damaged `permille`
   * and `regions`, issued `drawCalls`, back-buffer `screenCopies` (copies and clears) and
   * `surfacePasses` drawn before the root. A full draw also names what made it full, as
   * `[kind, id, detail]` in `trigger` (all 0 otherwise):
   * 0 no detail (first frame, invalidated, dirty-all, context restored, target reallocated, an
   *   option changed);
   * 1 surface passes drew (reason 100): first pass's surface id, pass count;
   * 2 surface targets freed (reason 100): first freed surface id, freed target count;
   * 3 a draw reads the back buffer (reason 4 or 5): its root draw index, its item row
   *   (0xffffffff when the draw has no vertex);
   * 4 a mipmap screen operation reads history (reason 5): its screen-op index, the draw it
   *   precedes;
   * 5 area over the limit (reason 6): the rejected partial plan's damaged permille, its replayed
   *   draws;
   * 6 calls over the limit (reason 7): replayed draws per 1000 admitted, the replayed draws.
   * Built only when stats() is called. */
  damageFrames?: readonly {
    t: number;
    mode: number;
    reason: number;
    permille: number;
    regions: number;
    drawCalls: number;
    screenCopies: number;
    surfacePasses: number;
    trigger: readonly [kind: number, id: number, detail: number];
  }[];
  /** Main-thread payload staging totals and per-payload maxima, by decoded kind. */
  staging?: StagingStats;
  /** Transactions applied (folded ones included) by this client, over all its connections. */
  applied: number;
  /** Applies (drawn frames) over the last second. */
  appliesPerSec: number;
  /** Median ms from a credit-stage ack (`applied` by default) to the next transaction's
   * arrival (the last 64), or null. */
  creditRttMsP50: number | null;
  /** The wasm instance's memory (0 after dispose). */
  heapBytes: number;
  /** Live store contents, sampled only when stats() is called. */
  residency?: RenderStreamResidency;
  /** Culling of the current root draw list, sampled only when stats() is called. */
  cover?: RenderStreamCoverStats;
  /** Custom shader counters for the current wasm instance (kept across reconnects). Defined
   * includes links still pending; refused includes transpile and compile failures. */
  programs?: Readonly<ProgramCounts>;
  /** The open connection's carrier, or null while not connected (or on a custom transport
   * that does not name one). `stats()` always sets it; it is optional so that code building a
   * `RenderStreamStats` of its own (a consumer's test double) need not. */
  carrier?: "websocket" | "webtransport" | null;
  /** Payloads the drawn state went without (the resource hold ran out) and still being fetched:
   * what draws them is not on screen yet. `stats()` always sets it (optional as `carrier`). */
  deferredPayloads?: number;
  /** Applies that walked the item tree and re-assembled the draw list (the core's slow path),
   * over all connections: compare with `applied`. `stats()` always sets it (optional as
   * `carrier`). */
  structuralApplies?: number;
  /** Why the last apply walked or re-assembled, as the core's bits: 1 first, 2 defaults,
   * 4 material, 8 texture-size, 16 item-removed, 32 item-added, 64 content-shape, 128 order-key,
   * 256 dependency, 512 canvas, 1024 compact, 2048 move-fallback, 4096 move-attach,
   * 8192 override, 16384 back-buffer (a move or content change reached a canvas group). 0 when
   * it did neither. `stats()` always sets it (optional as `carrier`). */
  lastApplyWhy?: number;
  /** Items in the last applied state holding a canvas group or a back-buffer copy. `stats()`
   * always sets it (optional as `carrier`). */
  backBufferItems?: number;
  /** Viewport surfaces (render-stream.md "Non-root viewports"), as of the last apply (`stats()` always sets them;
   * optional as `carrier`): surface passes the frame draws (`surfacesRendered`), surfaces the
   * frame reaches that the client did not build because the client was created with
   * `viewports: false` (`surfacesSkipped`; their viewport textures draw transparent), due surfaces
   * kept because nothing they draw changed (`surfacesUnchanged`), render targets held
   * (`surfacesAllocated`) and their pixels (`surfacePixels`, saturating). All 0 on a stream with
   * no viewport surfaces, for example when the host sets `GRC_VIEWPORTS=off`. */
  surfacesRendered?: number;
  surfacesSkipped?: number;
  surfacesUnchanged?: number;
  surfacesAllocated?: number;
  surfacePixels?: number;
  /** Payloads a transaction needed that the store did not hold, drawn since the client started.
   * The cold-payload fields below are always set by `stats()` (optional as `carrier`). */
  missedPayloads?: number;
  /** Missed payloads that went at least one frame unshown: frame callbacks ran between the first
   * transaction naming one and the draw that first drew it (staged and uploaded). */
  coldPayloads?: number;
  /** Those frames, summed over every missed payload, and the most for one. */
  coldFramesSum?: number;
  coldFramesMax?: number;
  /** The longest first reference to first draw, in ms. */
  coldMsMax?: number;
  /** The last `COLD_LOG_MAX` missed payloads (newest last), one record each: a frozen array,
   * the same one until a draw adds a record. */
  coldPayloadLog?: readonly ColdPayload[];
  /** Payloads the host could not serve (`ResourceDiagnostics`): a frozen object, the same one
   * until one more is found or one stops being tracked. `stats()` always sets it (optional as
   * `carrier`). */
  resources?: ResourceDiagnostics;
  /** /15 resource hints (`resourceHints`). The hint fields are set by `stats()` only on a
   * `resourceHints` client. `resource_hint` records received, over every connection. */
  hintsReceived?: number;
  /** Hint GETs verified and staged successfully (over every connection). */
  hintsPrefetched?: number;
  /** Payload bytes successfully prefetched, in bytes. */
  hintPrefetchBytes?: number;
  /** Hint payloads whose fetching (after retries) or verification failed. */
  hintPrefetchFailed?: number;
  /** Additional fast GET attempts after temporary failures (demand and hints, over every connection). */
  getRetries?: number;
  /** Resource files taken from the `resourceMemory` instead of requested, over every connection.
   * This and the next are set by `stats()` only with that option. */
  resourceMemoryHits?: number;
  /** The total length of those files, in bytes. */
  resourceMemoryHitBytes?: number;
  /** `resource_unhint` records received. */
  unhintsReceived?: number;
  /** Hints in effect whose payload the client neither holds nor has seen a transaction name. */
  hintsPending?: number;
  /** Hints a transaction first drew after they arrived (each counted once). */
  hintsReferenced?: number;
  /** Hints that arrived for a hash the accepted state already drew. */
  hintsLate?: number;
  /** Hints the table's bound (`HINT_TABLE_MAX`) dropped. */
  hintsDropped?: number;
  /** The shortest and longest hint-to-first-reference lead in ms, or null before one. */
  hintLeadMsMin?: number | null;
  hintLeadMsMax?: number | null;
  /** The last `HINT_LEAD_LOG_MAX` referenced hints (newest last): a frozen array, the same one
   * until a reference adds a record. */
  hintLeadLog?: readonly HintLead[];
  /** The frame cap in effect (`frameCap`). The frame-cap fields are always set by `stats()`
   * (optional as `carrier`). */
  frameCap?: RenderStreamFrameCap;
  /** Saver's display divisor (1 during measurement), or null outside saver. Always set by
   * `stats()`; optional for consumer stats literals, like `carrier`. */
  saverDivisor?: number | null;
  /** Measured display rate in Hz; null before calibration or outside saver. */
  saverDisplayHz?: number | null;
  /** Eligible slots without a callback / eligible slots over the last 2 s, or null before
   * any eligible slot or outside saver. Stalls are excluded. */
  saverMissedSlotShare?: number | null;
  /** Eligible callback slots without a fresh transaction drawn / eligible slots over the
   * last 2 s, or null before any eligible slot or outside saver. */
  saverStaleSlotShare?: number | null;
  /** Uncapped callback capacity in Hz; null before measurement or outside saver. */
  saverCapacityHz?: number | null;
  /** The cap is engaged now: idle under `automatic`, presenting every other frame callback. */
  frameCapEngaged?: boolean;
  /** Frame callbacks run while the cap was engaged, over every connection. Under saver,
   * counts only saver-eligible slots. */
  cappedFrames?: number;
  /** Of those, the ones that presented nothing because of the cap (about half). */
  skippedFrames?: number;
  /** What last woke the cap or kept it awake, for diagnosis: `mode` (a switch), `input`, `session`,
   * `restore` (a context restore), `rebuild`, `payload` (a late payload drawn in), `end` (the
   * stream's end, drawn before draining), `extension` (an extension animating), `unmeasured` (no
   * motion facts), a transaction's change (`full`, `structure`, `visibility`, `content`,
   * `appearance`, `resource`, `reshape`, `viewport`), or `motion` / `colour` past the ambient
   * bounds. */
  frameCapWake?: string;
}

/** Why a payload was unavailable: `missing` (404, 410) or `temporary` (408, 429, 5xx, a rejected
 * request, a stall: it could not be had now). */
export type ResourceUnavailableReason = "missing" | "temporary";

/** One payload found unavailable (deduplicated by hash). */
export interface ResourceDiagnostic {
  hash: string;
  /** wasm's payload kind: 0 texture, 1 mesh, 2 shader, 3 KTX2, 4 opacity proof; -1 unknown. */
  kind: number;
  /** The transaction that first needed it, at the first finding (0: none applied yet). */
  seq: number;
  reason: ResourceUnavailableReason;
  /** The GET's HTTP status, or null (no response). */
  status: number | null;
  detail: string;
  /** Found by a context restore's refetch. */
  restore: boolean;
  /** How many times it was found unavailable (consecutive temporary failures are one finding). */
  count: number;
  /** When it was last found (ms, the loop clock). */
  at: number;
}

export interface ResourceDiagnostics {
  /** Payloads unavailable now, including named demands on slow retry. */
  unavailable: number;
  /** Findings since the client started, over all its connections, and by reason. */
  found: number;
  missing: number;
  temporary: number;
  /** The last RESOURCE_LOG_MAX payloads found (newest last), one record per hash. */
  recent: readonly ResourceDiagnostic[];
}

/** Records kept in `ResourceDiagnostics.recent`. */
export const RESOURCE_LOG_MAX = 32;

/** The frame and timer functions the loop runs on (the page's, or a test's). */
export interface LoopClock {
  now(): number;
  requestFrame(cb: (ts: number) => void): number;
  cancelFrame(id: number): void;
  setTimeout(cb: () => void, ms: number): number;
  clearTimeout(id: number): void;
}

/** What the hello states about the canvas, read when the socket opens. */
export interface HelloCanvas {
  backing: [number, number];
  css: [number, number];
  dprMilli: number;
  gpuFormats: string;
  /** The context's MAX_TEXTURE_SIZE, which an ASTC offer states; absent when it never told one. */
  maxTextureSide?: number;
}

/** @internal Observation only, using the loop's monotonic clock in milliseconds.
 * Return values are ignored and exceptions cannot fail playback. */
export interface PacingObserver {
  onTransaction?(info: {
    seq: number;
    frame: number;
    arrivalMs: number;
    /** Capture time in microseconds on the host clock, present with a tween grant. */
    tUs?: number;
  }): void;
  onPresent?(info: { seqs: number[]; newestSeq: number; tMs: number }): void;
  onSlot?(info: Readonly<SaverSlot>): void;
}

export interface LoopOptions {
  /** @internal Stop receiving after accepting this sequence or a later one. */
  holdAtSeq?: number;
  /** @internal Capture after the end record and all outstanding work have been drawn. */
  snapshotOnEnd?: boolean;
  /** @internal Called synchronously after drawing the final state for readback. */
  onHeldDraw?: (seq: number, hostFrame: number) => void;
  /** Measurement only; absent in normal clients. */
  latProbe?: LatProbe;
  core: StreamCore;
  transport: RenderStreamTransportFactory;
  endpoint: RenderStreamEndpoint;
  creditWindow?: 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8;
  pacing?: RenderStreamPacing;
  /** @internal Observe pacing without controlling presentation or credit. */
  pacingObserver?: PacingObserver;
  /** The hello's credit stage: the ack the host waits on. Default `applied`. */
  creditStage?: CreditStage;
  /** Where a transaction with every payload in is applied (acked `applied`): `frame` (the next
   * frame callback) or `message` (its own `onmessage`, while frames run). Either way the applier
   * runs once per drawn frame, in the frame callback, before the draw. Default `message`. */
  applyOn?: ApplyOn;
  onStatus: (s: RenderStreamStatus) => void;
  onHintsChanged?(): void;
  canvas: () => HelloCanvas;
  /** The executor's context, for stats, fence measurement and the desynchronized draw gate. */
  canvasContext?: CanvasContext | null;
  /** The requested low-latency canvas was granted. */
  lowLatencyCanvas?: boolean;
  lowLatencyGate?: boolean;
  measureGpuLag?: boolean;
  clock: LoopClock;
  /** The longest a connection may stay unopened, in time the frame callbacks ran (each counts
   * at most 1000 ms, so a frozen page does not use it up); default 10000. */
  connectTimeoutMs?: number;
  /** A resource GET with no progress (no response, no body bytes) for this long fails
   * `resource-unavailable`; default 10000. */
  fetchTimeoutMs?: number;
  /** The longest a transaction waits for its payloads before it applies without the texture and
   * mesh payloads still in flight (their items drawn once they arrive); default
   * `DEFAULT_RESOURCE_HOLD_MS`. 0 never waits; `Infinity` always waits for every payload. */
  resourceHoldMs?: number;
  /** The rigid3d world's version, with its fixed profile in the other options. */
  rigid3d?: 3;
  /** The extension list's runtime; null (the pure client) costs one branch per frame. */
  ext?: ExtensionHost | null;
  /** Metadata requested by extensions and built-in features. */
  itemMeta?: ItemMetaRequestJson | null;
  /** The session arrived. `keepStreaming` means the current picture stays on screen. */
  onSession?: (
    keepStreaming: boolean,
    presentation: [number, number] | null,
  ) => void;
  onPresentation?: (size: [number, number], sessionId: string) => void;
  /** The recorder (null: the pure client copies nothing). */
  recorder?: RenderStreamRecorder | null;
  /** Checked resource files kept for the next receiver (`LiveFetcher`'s `memory`). */
  resourceMemory?: ResourceMemory;
  /** Keep resource hints in a table (`hints`) and prefetch while idle. Default false. */
  resourceHints?: boolean | "integrator";
  clientTweens?: boolean;
  textureTranscoder?: BasisTranscoder;
  /** Offer ASTC when the canvas's `gpuFormats` lists it. */
  directAstc?: boolean;
  /** Repeat the ASTC probe upload on a restored context; absent when ASTC is not in use. */
  probeAstc?: () => boolean;
  clientFlipbooks?: boolean;
  loadingPreviews?: LoadingPreviewRequest;
  /** Hint GETs at once, default 2; clamped below the fetch cap to reserve a demand slot. */
  prefetchMaxInFlight?: number;
  /** Completed plus in-flight hint payload bytes per connection, default 64 MiB. */
  prefetchBudgetBytes?: number;
  /** The idle frame cap (frame-cap.ts); default `off`. */
  frameCap?: RenderStreamFrameCap;
  /** What still counts as ambient under the cap (frame-cap.ts defaults). */
  frameCapBounds?: RenderStreamFrameCapBounds;
  /** Input echo: the statistics run to start with (default 0: off). */
  inputEchoRun?: number;
  /** Input echo: one tagged tap's first presentation, times in this thread's clock (µs). */
  onInputPresented?: InputPresentedCallback;
  /** Input echo: tags can be minted for `streamId` and `run` (the ready record arrived), or
   * not any more (`streamId` null: a run change or a new session). */
  onInputEchoReady?: (streamId: string | null, run: number) => void;
}

/** One tagged tap's first presentation (render-stream.md "Input echo"): microsecond times on
 * the receiving page's monotonic clock; `sendUs` is null when the caller gave no send time. */
export type InputPresentedCallback = (
  run: number,
  seq: number,
  tapUs: number,
  presentUs: number,
  basis: "presented" | "estimate",
  sendUs: number | null,
) => void;

/** A tag for the game's own input path to carry (render-stream.md "Input echo"). */
export interface RenderStreamTapEcho {
  stream_id: string;
  run: number;
  seq: number;
}

type CanvasContext = Pick<
  WebGL2RenderingContext,
  | "getContextAttributes"
  | "fenceSync"
  | "flush"
  | "getSyncParameter"
  | "deleteSync"
  | "SYNC_GPU_COMMANDS_COMPLETE"
  | "SYNC_STATUS"
  | "SIGNALED"
>;

const FENCE_LAG_WINDOW = 120;
const MAX_DRAW_FENCES = 4;

class DrawFences {
  private readonly outstanding: {
    sync: WebGLSync;
    draw: number;
    callback: number;
  }[] = [];
  private readonly lags = new Uint32Array(FENCE_LAG_WINDOW);
  private callback = 0;
  dropped = 0;

  constructor(private readonly gl: CanvasContext) {}

  beginFrame(): void {
    this.callback++;
  }

  /** Retire signalled fences in submission order. The gate waits on the draw before the latest. */
  poll(draws: number): boolean {
    const { gl, outstanding } = this;
    let olderPending = false;
    let pending = 0;
    for (const fence of outstanding) {
      if (gl.getSyncParameter(fence.sync, gl.SYNC_STATUS) !== gl.SIGNALED) {
        outstanding[pending++] = fence;
        if (fence.draw === draws - 2) olderPending = true;
      } else {
        gl.deleteSync(fence.sync);
        if (fence.draw >= draws - FENCE_LAG_WINDOW)
          this.lags[fence.draw % FENCE_LAG_WINDOW] =
            this.callback - fence.callback;
      }
    }
    outstanding.length = pending;
    return olderPending;
  }

  add(draw: number): void {
    const { gl, outstanding } = this;
    this.lags[draw % FENCE_LAG_WINDOW] = 0;
    const sync = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);
    gl.flush();
    if (sync === null) return;
    if (outstanding.length === MAX_DRAW_FENCES) {
      gl.deleteSync(outstanding.shift()!.sync);
      this.dropped++;
    }
    outstanding.push({ sync, draw, callback: this.callback });
  }

  stats(): NonNullable<RenderStreamStats["lowLatencyFenceLag"]> {
    const sorted = this.lags.filter((lag) => lag > 0).sort();
    const n = sorted.length;
    return {
      p50: sorted[Math.ceil(n * 0.5) - 1] ?? 0,
      p95: sorted[Math.ceil(n * 0.95) - 1] ?? 0,
      max: sorted[n - 1] ?? 0,
      n,
    };
  }

  clear(): void {
    this.outstanding.length = 0;
  }

  dispose(): void {
    for (const { sync } of this.outstanding) this.gl.deleteSync(sync);
    this.clear();
  }
}

/** The ack the host's credit waits on selected by the hello’s `credit_stage`. */
export type CreditStage = "submitted" | "applied";
/** Where a ready transaction is applied. */
export type ApplyOn = "frame" | "message";
/** The defaults: crediting at `applied` and applying in `onmessage` take
 * the wait for the next vsync out of the credit round trip. */
export const DEFAULT_CREDIT_STAGE: CreditStage = "applied";
export const DEFAULT_APPLY_ON: ApplyOn = "message";

/** `applyOn: "message"` applies in `onmessage` only while the frame callbacks run: no frame
 * callback for this long (a hidden page) and arrivals queue for the next one, so no credit
 * returns from a page that draws nothing. */
export const MESSAGE_APPLY_MAX_FRAME_GAP_MS = 100;
/** `applyOn: "message"` applies in `onmessage` while fewer than this many applied transactions
 * wait for a draw; past it, arrivals wait for the frame callback, so a client whose draws fall behind (a slow
 * GPU, a busy thread) is paced by its draws again and never applies far more than it shows. Two
 * absorbs a host frame rate a little above the panel's (60 Hz against a panel just under it). */
export const MESSAGE_APPLY_MAX_UNDRAWN = 2;

/** The default `resourceHoldMs`: never wait. Like images on a web page, a texture or mesh still
 * loading is not drawn and everything else is; it pops in once it arrives. */
export const DEFAULT_RESOURCE_HOLD_MS = 0;

export const RS_CLOSE_PRESENTATION = 4000;
export const RS_CLOSE_PRESENTATION_REASON = "presentation";
/** Backoff before reconnect attempt n (1-based): 1, 2, 4, 8 s, then 10 s. */
export const RECONNECT_BACKOFF_MS = [1000, 2000, 4000, 8000, 10000] as const;
const CLOSE_WAIT_MS = 2000;
/** The most one frame callback adds to a connection's connecting time. */
const CONNECT_STEP_MAX_MS = 1000;
const INPUT_UNGATED_MS = 300;
const RTT_SAMPLES = 64;
const APPLY_RING = 256;
/** `RenderStreamStats.damageFrames` length: the newest entries of the APPLY_RING damage ring. */
const DAMAGE_FRAMES = 128;
const INLINE_PREVIEW = 1;
const INLINE_FLIPBOOK = 2;

/** A payload the loop tracks: the seq that first needed it (a failure's seq) and its kind. */
interface Tracked {
  seq: number;
  kind: number;
  flipbookOnly?: true;
}

interface Queued {
  seq: number;
  frame: number;
  full: boolean;
  needed: Needed[];
}

interface Pending {
  item: Queued;
  stage: "fetch" | "ready";
  /** Fetched bodies by hash, with the refusal staging gave them (null: staged). */
  bodies: Map<string, string | null>;
  /** The seq each payload was requested for (a folded one's failure is reported at it), and its
   * kind. */
  requester: Map<string, Tracked>;
  /** When a callback first found a payload missing (the hold's start), or -1. */
  since: number;
}

type Phase =
  | "idle"
  | "connecting"
  | "streaming"
  | "backoff"
  | "draining"
  | "failed"
  | "ended"
  | "disposed";

/** One connection's identity: events of an older one are ignored. */
interface Connection {
  transport: RenderStreamTransport | null;
  rehello: boolean;
  opened: boolean;
  closeInfo: { code: number; reason: string } | null;
  sessionSeen: boolean;
  /** The canvas's texture limit when the hello was sent. */
  textureLimit?: number;
  sessionId: string;
  keepStreaming: boolean;
  drawn: boolean;
  presentation: [number, number] | null;
  streamId: string;
  credit: ReturnType<typeof resolvePacing>;
}

export class StreamLoop {
  private endpoint: RenderStreamEndpoint;
  private phase: Phase = "idle";
  private conn: Connection | null = null;
  private frameId: number | null = null;
  private timerId: number | null = null;
  /** Running time the current connection has spent connecting, and when it was last counted. */
  private connectRanMs = 0;
  private connectCountedAt = 0;
  /** When the wait for the close after the end of a stream gives up (wall clock). */
  private closeDeadline = 0;
  /** Reconnect attempts since the last connection that drew (0: this is not a reconnect). */
  private attempt = 0;
  private grantedWindow = 1;
  private queue: Queued[] = [];
  private coalesced: Queued[] = [];
  private pending: Pending | null = null;
  private fetcher: LiveFetcher | null = null;
  private makeFetcher: ((restore?: boolean) => LiveFetcher) | null = null;
  private endSeen = false;
  private rebuildDue = false;
  private connApplied = 0;
  private firstFrameSent = false;
  private ctx: "ok" | "lost" | "restoring" = "ok";
  private restoreFetcher: LiveFetcher | null = null;
  private restoreWant: string[] | null = null;
  /** Polled restore results; null is a queued request cancelled after leaving the names. */
  private readonly restoreResults = new Map<string, FetchResult | null>();
  /** Bodies restored into the store after the newest transaction computed its needed list. */
  private readonly restoredForPending = new Set<string>();
  /** Restore requests of a naming that left while the displayed state was being restored. */
  private readonly restoreStale = new Set<string>();
  private lastAppliedSeq = 0;
  private lastAppliedFrame = 0;
  private holding = false;
  /** Input echo: the statistics run (0: off, no echo work), whether this connection's ready
   * record arrived, an echo record came since the last transaction, and tags wait for a draw. */
  private echoRun = 0;
  private echoReady = false;
  private echoRecord = false;
  private echoPending = false;
  /** IN12: the transaction on screen (the last draw's), null before one in this session; a
   * pointer target's `frame`. */
  drawnSeq: number | null = null;
  /** Seqs applied (folded ones included) and not drawn yet; their `submitted` acks wait for
   * the draw. */
  private undrawn: number[] = [];
  /** The newest seq applied since the applier last ran (null: none). Its run (`flushApply`)
   * comes before the next draw, revisit or context-restore redraw. */
  private applyDue: number | null = null;
  /** Ack text from a prefix cached per stream id (the acks are the steady-state sends). */
  private readonly acks = new AckWriter();
  /** The start of the last frame callback (null: none on this loop yet). */
  private lastFrameAt: number | null = null;
  // Stats: counters and two fixed rings, no per-frame allocation.
  private applied = 0;
  private structuralApplies = 0;
  private lastApplyWhy = 0;
  private backBufferItems = 0;
  private surfaces = {
    rendered: 0,
    skipped: 0,
    unchanged: 0,
    allocated: 0,
    pixels: 0,
  };
  private readonly damageTimes = new Float64Array(APPLY_RING);
  private readonly damageModes = new Uint32Array(APPLY_RING);
  private readonly damageUs = new Uint32Array(APPLY_RING);
  private readonly damagePermille = new Uint32Array(APPLY_RING);
  private readonly damageRegions = new Uint32Array(APPLY_RING);
  private readonly damageReasons = new Uint32Array(APPLY_RING);
  private readonly damageDrawCalls = new Uint32Array(APPLY_RING);
  private readonly damageScreenCopies = new Uint32Array(APPLY_RING);
  private readonly damageSurfacePasses = new Uint32Array(APPLY_RING);
  /** Trigger kind, id and detail per sample, three words each. */
  private readonly damageTriggers = new Uint32Array(APPLY_RING * 3);
  private damageCount = 0;
  private readonly applyTimes = new Float64Array(APPLY_RING);
  private applyCount = 0;
  private readonly rtts = new Float64Array(RTT_SAMPLES);
  private rttCount = 0;
  private lastCreditAt: number | null = null;
  /** Payloads an applied transaction went without (the hold ran out), still being fetched, with
   * the seq that needed each (a failure's seq). */
  private readonly deferred = new Map<string, Tracked>();
  /** Payloads whose GET settled unavailable: deferred until a temporary failure recovers,
   * or until the accepted state stops naming them. */
  private readonly unavailable = new Map<
    string,
    Tracked & {
      reason: ResourceUnavailableReason;
      attempt: number;
      due: number;
    }
  >();
  /** GETs (in flight, or completed and not polled) of payloads the accepted state stopped naming
   * after they were asked: an older naming's, whose failure says nothing about a newer one. */
  private readonly stale = new Set<string>();
  /** The payload class is intrinsic to the hash, including after a fold or a new naming. */
  private readonly proofs = new Set<string>();
  /** `stats().resources`. */
  private readonly diag = {
    found: 0,
    missing: 0,
    temporary: 0,
    ring: [] as ResourceDiagnostic[],
    view: null as ResourceDiagnostics | null,
  };
  /** A revisit drew deferred payloads in: the callback draws once with no transaction. */
  private revisitDraw = false;
  private inlineChanges = 0;
  /** Applier runs so far (J1: a callback with none may settle particle bursts). */
  private applierRuns = 0;
  /** Missed payloads, first reference to first draw. */
  private readonly cold: ColdTracker;
  /** /15 resource hints; null unless `resourceHints` (nothing hint-related runs then). */
  readonly hints: HintTable | null;
  private readonly prefetch: {
    active: Map<string, { hint: string; reserved: number }>;
    attempted: Set<string>;
    /** Failed hints bypass stored bodies for the client's lifetime, including reconnects. */
    fresh: Set<string>;
    stopped: boolean;
    spent: number;
    hintsPrefetched: number;
    hintPrefetchBytes: number;
    hintPrefetchFailed: number;
    getRetries: number;
  } | null;
  /** The idle frame cap; under `off` one branch per frame callback and nothing measured. */
  private readonly cap: FrameCap;
  private readonly drawFences: DrawFences | null;
  private lowLatencyGate: boolean;
  private consecutiveGateSkips = 0;
  private lowLatencyGateSkips = 0;
  private lowLatencyGateInputBypasses = 0;
  private lastLocalInputAt = -Infinity;
  private saver: SaverPacer | null = null;

  private creditStage: CreditStage;
  private pacing: RenderStreamPacing | null;
  private fellBack = false;
  private starvation: PacingStarvationTracker | null = null;
  private readonly resourceHoldMs: number;
  private readonly ext: ExtensionHost | null;
  private readonly recorder: RenderStreamRecorder | null;
  private memoryHits = 0;
  private memoryHitBytes = 0;

  constructor(private readonly o: LoopOptions) {
    this.endpoint = o.endpoint;
    this.echoRun = o.inputEchoRun ?? 0;
    this.configureItemUploads();
    this.drawFences =
      (o.lowLatencyCanvas || o.measureGpuLag) && o.canvasContext
        ? new DrawFences(o.canvasContext)
        : null;
    this.lowLatencyGate = o.lowLatencyGate ?? false;
    this.pacing = o.pacing ?? null;
    if (this.pacing === "saver")
      this.saver = new SaverPacer(o.clock, o.pacingObserver?.onSlot);
    if (this.pacing === "balanced")
      this.starvation = new PacingStarvationTracker();
    this.creditStage = o.creditStage ?? DEFAULT_CREDIT_STAGE;
    this.ext = o.ext ?? null;
    this.recorder = o.recorder ?? null;
    this.cold = new ColdTracker(() => o.clock.now());
    const cold = this.cold;
    this.hints = o.resourceHints
      ? new HintTable(
          () => o.clock.now(),
          () => cold.frames,
          undefined,
          o.onHintsChanged,
        )
      : null;
    this.prefetch =
      this.hints === null
        ? null
        : {
            active: new Map(),
            attempted: new Set(),
            fresh: new Set(),
            stopped: false,
            spent: 0,
            hintsPrefetched: 0,
            hintPrefetchBytes: 0,
            hintPrefetchFailed: 0,
            getRetries: 0,
          };
    const hold = o.resourceHoldMs ?? DEFAULT_RESOURCE_HOLD_MS;
    this.resourceHoldMs = hold >= 0 ? hold : DEFAULT_RESOURCE_HOLD_MS;
    this.cap = new FrameCap(
      o.frameCap ?? "off",
      o.clock.now(),
      frameCapLimits(o.frameCapBounds),
    );
    if (this.cap.mode === "automatic") o.core.setMotion?.(true);
    if (o.latProbe) this.installLatProbe(o.latProbe);
  }

  /** Replace methods once, so the disabled loop has no per-stage probe checks. */
  private installLatProbe(p: LatProbe): void {
    const message = this.onMessage.bind(this);
    this.onMessage = (conn, data, eventTime) => {
      p.beginMessage(data, eventTime);
      try {
        message(conn, data, eventTime);
      } finally {
        p.endMessage();
      }
    };
    const frame = this.onFrame;
    this.onFrame = (ts) => {
      p.beginFrame(ts);
      try {
        frame(ts);
      } finally {
        p.endFrame();
      }
    };
    const core = this.o.core;
    const receive = core.receive.bind(core);
    core.receive = (...args) => {
      const m = receive(...args);
      p.accept("seq" in m ? m.seq : null);
      return m;
    };
    const prepare = core.prepareApply.bind(core),
      apply = core.apply.bind(core);
    core.prepareApply = (seq) => {
      p.applyStart();
      prepare(seq);
    };
    core.apply = (seq) => {
      try {
        apply(seq);
      } finally {
        p.applyEnd();
      }
    };
    const drawCore = this.drawCore.bind(this);
    this.drawCore = (seq) => {
      p.beforeDraw([...this.undrawn]);
      drawCore(seq);
    };
    const draw = core.draw.bind(core);
    core.draw = (seq) => {
      p.drawStart();
      draw(seq);
      p.drawEnd();
    };
  }

  // ----------------------------------------------------------------------- public

  connect(): void {
    if (
      this.phase !== "idle" &&
      this.phase !== "failed" &&
      this.phase !== "ended"
    )
      return;
    if (this.phase !== "idle") this.o.core.reset(true);
    this.applyDue = null;
    this.attempt = 0;
    this.status({ kind: "connecting" });
    this.open();
  }

  /** A changed descriptor: an active client reconnects with it at once; an idle, failed or
   * ended one keeps it for the next `connect`. */
  setEndpoint(e: RenderStreamEndpoint): void {
    if (!sameEndpoint(e, this.endpoint)) {
      this.fellBack = false;
      this.resetStarvation();
    }
    this.endpoint = e;
    if (
      this.phase === "connecting" ||
      this.phase === "streaming" ||
      this.phase === "backoff" ||
      this.phase === "draining"
    ) {
      this.teardown(1000, "endpoint changed");
      this.attempt = 0;
      this.status({ kind: "connecting" });
      this.open();
    }
  }

  /** The idle frame cap from now on, and its bounds when given (over the defaults; omitted, the
   * current ones stay). Switching is itself activity: the cap engages only after a quiet period.
   * `off` stops the core's motion measure too. */
  setFrameCap(
    mode: RenderStreamFrameCap,
    bounds?: RenderStreamFrameCapBounds,
  ): void {
    if (this.phase === "disposed") return;
    const limits = bounds === undefined ? undefined : frameCapLimits(bounds);
    this.cap.setMode(mode, this.o.clock.now(), limits);
    this.o.core.setMotion?.(mode === "automatic");
  }

  /** An input: an engaged cap presents from the next frame callback, and idle starts over. */
  wake(): void {
    this.cap.activity(this.o.clock.now(), "input");
  }

  noteLocalInput(at = this.o.clock.now()): void {
    this.lastLocalInputAt = at;
  }

  setLowLatencyGate(on: boolean): void {
    if (this.lowLatencyGate === on) return;
    this.lowLatencyGate = on;
    this.consecutiveGateSkips = 0;
  }

  setPacing(pacing: RenderStreamPacing): void {
    if (this.phase === "disposed") return;
    if (this.pacing === pacing && !this.fellBack) {
      this.saver?.reset();
      return;
    }
    this.saver =
      pacing === "saver"
        ? new SaverPacer(this.o.clock, this.o.pacingObserver?.onSlot)
        : null;
    this.pacing = pacing;
    this.fellBack = false;
    this.resetStarvation();
    const next = this.resolveCredit();
    const current = this.conn?.credit;
    if (
      (this.phase === "connecting" || this.phase === "streaming") &&
      current !== undefined &&
      (current.creditWindow !== next.creditWindow ||
        current.creditStage !== next.creditStage)
    )
      this.quietRehello("pacing changed");
  }

  /** A lifecycle reset supplied by the page when it becomes visible again. */
  resetSaver(): void {
    this.saver?.reset();
  }

  private resetStarvation(): void {
    this.starvation =
      this.pacing === "balanced" && !this.fellBack
        ? new PacingStarvationTracker()
        : null;
  }

  private pacingTrial(): boolean {
    return (
      this.pacing === "balanced" &&
      !this.fellBack &&
      this.conn?.sessionSeen === true &&
      this.firstFrameSent &&
      this.creditStage === "submitted"
    );
  }

  /** Observe before arrival/frame processing can drain work that overlapped an open cycle. */
  private skipPayloadCycle(): void {
    if (
      this.starvation?.isOpen &&
      (this.pending?.stage === "fetch" ||
        this.deferred.size > 0 ||
        this.fetcher?.busy() === true)
    )
      this.starvation.payloadOutstanding();
  }

  /** Keep the retry count: only an actual draw resets failures' backoff. */
  private quietRehello(reason: string): void {
    const prev = this.conn;
    const presentation = reason === RS_CLOSE_PRESENTATION_REASON;
    const inherit =
      presentation || (prev !== null && (prev.opened || prev.rehello));
    this.teardown(1000, reason, presentation);
    this.open(inherit, presentation && this.drawSerial > 0);
  }

  private resolveCredit() {
    return this.pacing === null
      ? {
          creditWindow: this.o.creditWindow ?? 8,
          creditStage: this.o.creditStage ?? DEFAULT_CREDIT_STAGE,
        }
      : resolvePacing(this.pacing, this.fellBack);
  }

  contextLost(): void {
    if (this.phase === "disposed") return;
    this.ctx = "lost";
    // The lost context invalidates its sync objects.
    this.dropDrawFences();
    this.o.core.pauseParticles?.(true);
    this.clearContextRestore();
  }

  private clearContextRestore(): void {
    this.restoreFetcher?.abort();
    this.restoreFetcher = null;
    this.restoreWant = null;
    this.restoreResults.clear();
    this.restoreStale.clear();
  }

  private configureItemUploads(): void {
    if (this.o.canvasContext?.getContextAttributes()?.desynchronized === true)
      this.o.core.enableItemRespecification?.();
  }

  contextRestored(): void {
    if (this.phase === "disposed" || this.ctx === "ok") return;
    this.configureItemUploads();
    this.ctx = "restoring";
    this.astcProbeDue = this.o.probeAstc !== undefined;
    this.textureLimitDue = true;
    this.dropDrawFences();
    this.resetSaver();
    this.o.core.pauseParticles?.(false);
    this.cap.activity(this.o.clock.now(), "restore");
  }

  private astcProbeDue = false;
  private textureLimitDue = false;
  private drawSerial = 0;
  private releaseDrain = false;
  private tweenWaitPaused = false;
  private flipbookRecordPending = false;
  private flipbookPicturePending = false;
  private flipbookStatus = 0;
  private tweenPayloadPauses = 0;

  stats(): RenderStreamStats {
    const now = this.o.clock.now();
    let perSec = 0;
    const n = Math.min(this.applyCount, APPLY_RING);
    for (let i = 0; i < n; i++) if (now - this.applyTimes[i] <= 1000) perSec++;
    let p50: number | null = null;
    const m = Math.min(this.rttCount, RTT_SAMPLES);
    if (m > 0) {
      const sorted = Array.from(this.rtts.subarray(0, m)).sort((a, b) => a - b);
      p50 = sorted[(m - 1) >> 1];
    }
    const saver = this.saver?.stats();
    return {
      saverDivisor: saver?.divisor ?? null,
      saverDisplayHz: saver?.displayHz ?? null,
      saverMissedSlotShare: saver?.missedSlotShare ?? null,
      saverStaleSlotShare: saver?.staleSlotShare ?? null,
      saverCapacityHz: saver?.capacityHz ?? null,
      ...this.damageStats(now),
      ...(this.o.clientTweens
        ? {
            clientTweens: {
              ...this.o.core.tweenDiagnostics?.(),
              payload_wait_pauses: this.tweenPayloadPauses,
            },
          }
        : {}),
      pacing: this.pacing,
      pacingFallback: this.fellBack,
      creditStage: this.conn?.opened
        ? this.creditStage
        : this.resolveCredit().creditStage,
      creditWindowGranted: this.conn?.sessionSeen ? this.grantedWindow : null,
      starvedCycleShare: this.pacingTrial()
        ? (this.starvation?.share ?? null)
        : null,
      draws: this.drawSerial,
      lowLatencyCanvas:
        this.o.canvasContext?.getContextAttributes()?.desynchronized ?? false,
      ...(this.o.lowLatencyCanvas && this.drawFences !== null
        ? {
            lowLatencyGateSkips: this.lowLatencyGateSkips,
            lowLatencyGateInputBypasses: this.lowLatencyGateInputBypasses,
          }
        : {}),
      ...(this.drawFences !== null
        ? {
            lowLatencyFenceLag: this.drawFences.stats(),
            lowLatencyFenceDropped: this.drawFences.dropped,
          }
        : {}),
      applied: this.applied,
      appliesPerSec: perSec,
      creditRttMsP50: p50,
      heapBytes: this.o.core.heapBytes(),
      residency: this.o.core.residency?.(),
      cover: this.o.core.coverStats?.(),
      staging: this.o.core.stagingStats?.(),
      staticCache: this.o.core.staticCacheStats?.(),
      programs: this.o.core.programCounts?.(),
      carrier:
        this.conn?.opened && this.conn.closeInfo === null
          ? (this.conn.transport?.carrier ?? null)
          : null,
      deferredPayloads: this.deferred.size,
      resources: this.resourceDiagnostics(),
      structuralApplies: this.structuralApplies,
      lastApplyWhy: this.lastApplyWhy,
      backBufferItems: this.backBufferItems,
      surfacesRendered: this.surfaces.rendered,
      surfacesSkipped: this.surfaces.skipped,
      surfacesUnchanged: this.surfaces.unchanged,
      surfacesAllocated: this.surfaces.allocated,
      surfacePixels: this.surfaces.pixels,
      ...this.cold.totals,
      coldPayloadLog: this.cold.log(),
      ...(this.hints !== null ? this.hintStats(this.hints) : {}),
      ...(this.o.resourceMemory !== undefined
        ? {
            resourceMemoryHits: this.memoryHits,
            resourceMemoryHitBytes: this.memoryHitBytes,
          }
        : {}),
      frameCap: this.cap.mode,
      frameCapEngaged: this.cap.engaged,
      cappedFrames: this.cap.cappedFrames,
      skippedFrames: this.cap.skippedFrames,
      frameCapWake: this.cap.wake,
    };
  }

  private sampleDamage(now: number): void {
    const d = this.o.core.damageStats?.();
    if (d === undefined) return;
    const i = this.damageCount++ % APPLY_RING;
    this.damageTimes[i] = now;
    this.damageModes[i] = d.mode;
    this.damageUs[i] = d.us;
    this.damagePermille[i] = d.permille;
    this.damageRegions[i] = d.regions;
    this.damageReasons[i] = d.reason ?? 0;
    this.damageDrawCalls[i] = d.drawCalls ?? 0;
    this.damageScreenCopies[i] = d.screenCopies ?? 0;
    this.damageSurfacePasses[i] = d.surfacePasses ?? 0;
    this.damageTriggers[i * 3] = d.triggerKind ?? 0;
    this.damageTriggers[i * 3 + 1] = d.triggerId ?? 0;
    this.damageTriggers[i * 3 + 2] = d.triggerDetail ?? 0;
  }

  private damageStats(now: number): Partial<RenderStreamStats> {
    const counts: [number, number, number, number] = [0, 0, 0, 0];
    const reasons: Record<number, number> = {};
    const us: number[] = [],
      permille: number[] = [],
      regions: number[] = [];
    for (let i = 0; i < Math.min(this.damageCount, APPLY_RING); i++) {
      if (now - this.damageTimes[i] > 1000) continue;
      const mode = this.damageModes[i];
      if (mode <= 3) counts[mode]++;
      const reason = this.damageReasons[i];
      if (reason !== 0) reasons[reason] = (reasons[reason] ?? 0) + 1;
      us.push(this.damageUs[i]);
      permille.push(this.damagePermille[i]);
      regions.push(this.damageRegions[i]);
    }
    const frames: NonNullable<RenderStreamStats["damageFrames"]>[number][] = [];
    const n = Math.min(this.damageCount, DAMAGE_FRAMES);
    for (let k = this.damageCount - n; k < this.damageCount; k++) {
      const i = k % APPLY_RING;
      frames.push({
        t: this.damageTimes[i],
        mode: this.damageModes[i],
        reason: this.damageReasons[i],
        permille: this.damagePermille[i],
        regions: this.damageRegions[i],
        drawCalls: this.damageDrawCalls[i],
        screenCopies: this.damageScreenCopies[i],
        surfacePasses: this.damageSurfacePasses[i],
        trigger: [
          this.damageTriggers[i * 3],
          this.damageTriggers[i * 3 + 1],
          this.damageTriggers[i * 3 + 2],
        ],
      });
    }
    const median = (v: number[]): number | null => {
      if (v.length === 0) return null;
      v.sort((a, b) => a - b);
      return v[(v.length - 1) >> 1];
    };
    return {
      damageModeCounts: counts,
      damageUsP50: median(us),
      damagePermilleP50: median(permille),
      damageRegionsP50: median(regions),
      damageReasonCounts: reasons,
      damageFrames: frames,
    };
  }

  private hintStats(h: HintTable): Partial<RenderStreamStats> {
    const p = this.prefetch;
    return {
      ...h.totals,
      hintsPending: h.pending,
      hintLeadLog: h.log(),
      hintsPrefetched: p?.hintsPrefetched ?? 0,
      hintPrefetchBytes: p?.hintPrefetchBytes ?? 0,
      hintPrefetchFailed: p?.hintPrefetchFailed ?? 0,
      getRetries: p?.getRetries ?? 0,
    };
  }

  /** Stops the loop and closes the connection (1000); the caller frees the core. Idempotent. */
  dispose(): void {
    if (this.phase === "disposed") return;
    this.drawFences?.dispose();
    this.teardown(1000, "dispose");
    this.phase = "disposed";
    this.o.core.pauseParticles?.(true);
    this.stopFrames();
  }

  get state(): string {
    return this.phase;
  }

  /** The active session's ID once its applier has drawn. */
  get drawnSessionId(): string | null {
    return this.conn?.drawn ? this.conn.sessionId : null;
  }

  // ----------------------------------------------------------------------- connection

  private executorPreparing = false;
  private executorNeedsBegin = false;

  private open(rehello = false, keepStreaming = false): void {
    this.starvation?.reset();
    this.resetSaver();
    const core = this.o.core;
    this.phase = "connecting";
    this.connectRanMs = 0;
    this.connectCountedAt = this.o.clock.now();
    const conn: Connection = {
      transport: null,
      rehello,
      opened: false,
      closeInfo: null,
      sessionSeen: false,
      sessionId: "",
      keepStreaming,
      drawn: false,
      presentation: null,
      streamId: "",
      credit: this.resolveCredit(),
    };
    this.conn = conn;
    this.firstFrameSent = false;
    const protocol = this.endpoint.protocol;
    try {
      core.beginConnection(protocol, this.endpoint.canvas2d);
    } catch (e) {
      this.fail(
        e instanceof StreamFailure
          ? e
          : new StreamFailure(
              null,
              "core-load-failed",
              e instanceof Error ? e.message : String(e),
            ),
      );
      return;
    }
    try {
      conn.transport = this.o.transport(
        this.endpoint,
        `render-stream.${protocol}`,
        {
          open: () => this.onOpen(conn),
          messageTimestamp: this.o.latProbe !== undefined,
          message: (d, eventTime) => this.onMessage(conn, d, eventTime),
          close: (code, reason) => {
            if (conn !== this.conn) return;
            conn.closeInfo = { code, reason };
            // A transport factory can report a close before it returns. The frame
            // callback handles that case once the connection is fully installed.
            if (conn.transport !== null)
              this.rehelloPresentation(conn.closeInfo);
          },
        },
      );
    } catch (e) {
      conn.closeInfo = { code: 1006, reason: `cannot connect: ${String(e)}` };
    }
    this.startFrames();
  }

  /** The core selects under the limit the hello states. */
  private updateTextureLimit(c: HelloCanvas): void {
    if (c.maxTextureSide !== undefined)
      this.o.core.setMaxTextureSide?.(c.maxTextureSide);
  }

  private onOpen(conn: Connection): void {
    if (conn !== this.conn || this.phase !== "connecting") return;
    conn.opened = true;
    this.phase = "streaming";
    const c = this.o.canvas();
    this.updateTextureLimit(c);
    conn.textureLimit = c.maxTextureSide;
    const size = [...c.backing, ...c.css, c.dprMilli].join();
    if (this.o.rigid3d && size !== "640,360,640,360,1000") {
      this.fail(
        new StreamFailure(
          null,
          "receiver-error",
          `rigid3d needs a canvas of 640 x 360 pixels and CSS pixels at device pixel ratio 1 (got ${size})`,
        ),
      );
      return;
    }
    const credit = this.resolveCredit();
    conn.credit = credit;
    this.creditStage = credit.creditStage;
    this.send(
      clientHello(
        {
          protocol: this.endpoint.protocol,
          creditWindow: credit.creditWindow,
          creditStage: this.creditStage,
          token: this.endpoint.token,
          backing: c.backing,
          css: c.css,
          dprMilli: c.dprMilli,
          gpuFormats: this.o.core.astcStopped?.()
            ? withoutAstc(c.gpuFormats)
            : c.gpuFormats,
          textureTranscoderReady: this.o.textureTranscoder !== undefined,
          directAstc: this.o.directAstc,
          maxTextureSide: c.maxTextureSide,
          itemMeta: this.o.itemMeta ?? this.ext?.request ?? null,
          clientTweens: this.o.clientTweens,
          clientFlipbooks: this.o.clientFlipbooks,
          inputEcho: this.endpoint.inputEcho === true,
          canvas2d: this.endpoint.canvas2d,
          rigid3d: this.o.rigid3d,
        },
        this.o.loadingPreviews,
      ),
    );
    this.executorPreparing = true;
    this.executorNeedsBegin = true;
    if (this.ctx === "ok") {
      try {
        this.beginExecutor();
      } catch (e) {
        this.fail(e);
      }
    }
  }

  private beginExecutor(): void {
    try {
      this.o.core.prepareExecutor?.();
      this.executorNeedsBegin = false;
    } catch (e) {
      if (
        e instanceof StreamFailure &&
        /lost/i.test(`${e.reason} ${e.message}`)
      )
        this.contextLost();
      else throw e;
    }
  }

  private send(message: Record<string, unknown>): void {
    this.conn?.transport?.send(JSON.stringify(message));
  }

  /** `at` (ms, the loop clock): acks of one apply or one draw share it, so a fold reads as one
   * instant (the host tap's rule: `applied` acks sharing the receiver's `t_us` applied together). */
  private ack(seq: number, stage: AckStage, at = this.o.clock.now()): void {
    const conn = this.conn;
    const transport = conn?.transport;
    if (!transport) return;
    transport.send(
      this.acks.write(conn.streamId, seq, stage, Math.round(at * 1000)),
    );
  }

  /** Acks `submitted` every applied seq waiting for a draw, with one `t_us`, and clears them. */
  private ackUndrawnSubmitted(now: number): void {
    const undrawn = this.undrawn;
    if (undrawn.length > 0 && this.pacingTrial()) {
      this.starvation?.creditReturned();
      this.skipPayloadCycle();
    }
    for (let i = 0; i < undrawn.length; i++)
      this.ack(undrawn[i] as number, "submitted", now);
    if (this.o.rigid3d && undrawn.length > 0) this.o.core.rigid3dSubmitted?.();
    undrawn.length = 0;
  }

  private onMessage(
    conn: Connection,
    data: ArrayBuffer | string,
    _eventTime?: number,
  ): void {
    if (this.holding || conn !== this.conn || this.phase !== "streaming")
      return;
    try {
      if (typeof data === "string") this.onHostText(conn, data);
      else this.onBinary(conn, data);
    } catch (e) {
      this.fail(e);
    }
  }

  private onHostText(conn: Connection, text: string): never {
    let reason: string | null = null;
    let detail = text;
    try {
      const m = JSON.parse(text) as Record<string, unknown>;
      if (
        Object.keys(m).length === 3 &&
        m.type === "error" &&
        typeof m.reason === "string" &&
        typeof m.detail === "string"
      ) {
        reason = m.reason;
        detail = m.detail;
      }
    } catch {
      // not JSON: unexpected text
    }
    if (reason === "unauthorized" && !conn.sessionSeen)
      throw new StreamFailure(null, "live-connect-failed", "unauthorized");
    throw new StreamFailure(
      this.lastAppliedSeq || null,
      reason === "canvas2d-required" ? reason : "host-error",
      reason === null
        ? `unexpected text message ${JSON.stringify(text)}`
        : `${reason}: ${detail}`,
    );
  }

  private onBinary(conn: Connection, buf: ArrayBuffer): void {
    this.skipPayloadCycle();
    const rec = this.recorder;
    const m = this.o.core.receive(buf, conn.sessionSeen, rec !== null);
    if (rec) {
      // The decoded record, in receipt order (the session carries the magic). `held` and
      // `coding-resync` are not records: nothing to record.
      const bytes = this.o.core.takeDecoded() as Uint8Array;
      if (m.kind === "session") rec.session(bytes);
      else if (m.kind === "transaction")
        rec.record(bytes, "transaction", m.full, m.seq);
      else if (m.kind === "resource") rec.record(bytes, "resource", false, 0);
      else if (
        m.kind === "item_meta" ||
        m.kind === "tween" ||
        m.kind === "flipbook"
      )
        rec.record(bytes, m.kind, false, 0);
      else if (m.kind === "end") rec.record(bytes, "end", false, 0);
      // Hints are not recorded: advisory, a recording replays as the same frames without them.
    }
    switch (m.kind) {
      case "item_meta":
        // Identities for the extensions, at receipt (no ext: skipped).
        if (this.ext) this.ext.itemMeta();
        return;
      case "loading_preview":
        if (this.o.loadingPreviews !== undefined)
          this.inlineChanges |= INLINE_PREVIEW;
        return;
      case "flipbook":
        this.flipbookRecordPending = this.o.clientFlipbooks === true;
        return;
      case "tween":
        return;
      case "held":
        // Plain-coded auxiliaries can still arrive before each skipped patch.
        if (m.coding) this.o.core.transportSkip();
        this.echoRecord = false;
        this.flipbookRecordPending = false;
        return;
      case "input_echo":
        if (this.echoRun > 0) this.echoRecordTaken(conn);
        return;
      case "resource":
        if (this.flipbookStatus & FLIPBOOK_VISIBLE)
          this.inlineChanges |= INLINE_FLIPBOOK;
        return;
      case "coding-resync":
        // W11t: the decoder skips based transactions until the full one, which a rebuilt
        // applier applies (the applier is delta-driven); the full may jump the seq.
        this.rebuildDue = true;
        this.resetFlipbooks();
        this.echoRecord = false;
        this.o.core.transportSkip();
        this.ext?.resync();
        this.send({
          type: "resync",
          stream_id: conn.streamId,
          seq: m.seq,
          reason: "coding",
        });
        return;
      case "session":
        conn.sessionSeen = true;
        this.beginSession(conn, m.meta);
        return;
      case "end":
        this.endSeen = true;
        return;
      case "transaction":
        if (this.echoRecord) this.echoTransaction();
        // A hold must draw the accepted transaction before pacing can reopen the connection.
        if (this.o.holdAtSeq !== undefined && m.seq >= this.o.holdAtSeq) {
          this.holding = true;
          break;
        }
        if (this.pacingTrial() && this.starvation?.transaction()) {
          this.fellBack = true;
          this.starvation = null;
          this.quietRehello("pacing fallback");
          return;
        }
        break;
      // After `transaction`: a transaction never reaches these compares.
      case "hint":
        this.hints?.hint(m.hint, m.held, m.named);
        return;
      case "unhint":
        this.hints?.unhint(m.hash);
        return;
    }
    if (this.flipbookRecordPending) {
      this.flipbookPicturePending = true;
      this.flipbookRecordPending = false;
    }
    if (this.ext) this.ext.transaction();
    if (this.hints !== null && this.hints.size > 0)
      this.hints.referenced(this.o.core.hintRefs?.() ?? []);
    const now = this.o.clock.now();
    if (this.lastCreditAt !== null) {
      this.rtts[this.rttCount % RTT_SAMPLES] = now - this.lastCreditAt;
      this.rttCount++;
      this.lastCreditAt = null;
    }
    try {
      this.o.pacingObserver?.onTransaction?.({
        seq: m.seq,
        frame: m.frame,
        arrivalMs: now,
        tUs: this.o.core.transactionTimeUs?.(),
      });
    } catch {
      /* Observation cannot fail playback. */
    }
    this.ack(m.seq, "received");
    // The cap's measure, at receipt: a real change wakes it before the next frame callback (a
    // folded or superseded transaction counts as much as one applied alone).
    if (this.cap.mode === "automatic") {
      const why = motionWake(
        this.o.core.motion?.() ?? null,
        m.seq,
        this.cap.limits,
      );
      if (why !== null) this.cap.activity(now, why);
    }
    // Every accepted transaction moves the names: what the loop tracks and the newest state no
    // longer names stops being tracked (a payload may leave and come back in one batch).
    this.restoredForPending.clear();
    for (const n of m.needed) if (n.kind === 4) this.proofs.add(n.hash);
    this.sweepNames();
    if (m.needed.length > 0)
      this.cold.referenced(
        m.seq,
        this.unavailable.size === 0
          ? m.needed
          : m.needed.filter((n) => !this.unavailable.has(n.hash)),
      );
    const item: Queued = {
      seq: m.seq,
      frame: m.frame,
      full: m.full,
      needed: m.needed,
    };
    if (this.pending !== null && this.windowed()) {
      this.foldIntoPending(this.pending, item);
      return;
    }
    if (this.pending !== null) {
      // Window 1: the wasm core holds ONE accepted state, so the newest supersedes the pending
      // one and is applied by a fresh applier (takeQueued's rebuild).
      this.pending = null;
      // Hinted GETs can be joined by the rebuilt transaction; keep them and demand GETs
      // sharing the same fetcher. Without hints, cancel other work but preserve retry bounds
      // and deadlines; an obsolete retry must still settle as stale after the rebuild.
      if (this.prefetch === null) {
        this.fetcher?.cancel({ keepRetries: true });
        for (const hash of this.stale)
          if (!this.fetcher?.has(hash)) this.stale.delete(hash);
      }
      this.deferred.clear(); // The rebuilt applier needs these again (joining kept GETs).
      this.rebuildDue = true;
    }
    this.queue.push(item);
    if ((this.o.applyOn ?? DEFAULT_APPLY_ON) === "message")
      this.applyOnMessage(now);
  }

  /** `applyOn: "message"`: the queued transactions go now, not at the next frame callback,
   * when nothing waits ahead of them and the frame callbacks run. A transaction that needs
   * payloads starts its fetches here and applies at the frame callback that finds them in. */
  private applyOnMessage(now: number): void {
    if (
      this.ctx !== "ok" ||
      this.pending !== null ||
      this.rebuildDue ||
      // An engaged cap draws every other callback on purpose: twice as many applies may wait.
      this.undrawn.length >=
        MESSAGE_APPLY_MAX_UNDRAWN * (this.cap.engaged ? 2 : 1) ||
      this.lastFrameAt === null ||
      now - this.lastFrameAt > MESSAGE_APPLY_MAX_FRAME_GAP_MS
    )
      return;
    this.takeQueued(false);
  }

  private beginSession(conn: Connection, session: SessionMeta): void {
    this.starvation?.reset();
    this.tweenWaitPaused = false;
    conn.sessionId = session.session_id ?? "";
    conn.streamId = session.stream?.stream_id ?? "";
    // The pin rule ends with the connection; a new one re-sends the hints still in effect.
    this.hints?.clear();
    this.clearPrefetch();
    conn.presentation =
      session.viewport?.presentation_size ??
      session.viewport?.logical_size ??
      null;
    this.o.onSession?.(conn.keepStreaming, conn.presentation);
    this.drawnSeq = null;
    this.cap.activity(this.o.clock.now(), "session");
    this.ext?.beginSession(conn.sessionId, conn.streamId, conn.presentation);
    if (this.echoRun > 0) this.echoSession();
    this.grantedWindow = session.publication?.credit_window ?? 1;
    const res = session.resources ?? {};
    const fetchKind = res.fetch ?? "none";
    this.fetcher?.abort();
    this.fetcher = null;
    this.makeFetcher = null;
    if (fetchKind === "directory")
      throw new StreamFailure(
        null,
        "resource-unavailable",
        "a live session advertises fetch directory",
      );
    if (fetchKind === "http") {
      const httpPath = res.http_path ?? null;
      if (httpPath === null)
        throw new StreamFailure(
          null,
          "resource-unavailable",
          "fetch http with http_path null",
        );
      const transport = conn.transport as RenderStreamTransport;
      const token = this.endpoint.token;
      // Bodies are staged as they arrive, unless the recorder needs each whole body.
      const stager =
        this.recorder === null
          ? (this.o.core.stageStream?.bind(this.o.core) ?? null)
          : null;
      this.makeFetcher = (restore = false) =>
        new LiveFetcher(
          (path, signal, opts) =>
            transport.fetchResource(path, {
              token,
              signal,
              stream: opts?.stream === true,
              progress: opts?.progress,
              ...(opts?.fresh && { fresh: true }),
            }),
          httpPath,
          this.o.fetchTimeoutMs ?? 10000,
          0,
          (r, current, wholeBody) =>
            this.stageFetched(r, current, wholeBody, restore),
          // An unavailable payload's GET settles on its own: the others keep going.
          {
            maxInFlight: FETCH_PARALLEL,
            stager,
            wholeBody:
              this.o.textureTranscoder === undefined
                ? undefined
                : (hash) => this.o.core.isKtx2?.(hash, restore) === true,
            wanted: (hash, background) => {
              if (restore) return this.restoreWant?.includes(hash) === true;
              if (this.wanted(hash) || this.isNamed(hash)) return true;
              const hint = background
                ? this.prefetch?.active.get(hash)?.hint
                : undefined;
              return hint !== undefined && this.hints?.has(hint) === true;
            },
            failures: "settle",
            abortOnCancel: true,
            memory: this.o.resourceMemory,
            fresh:
              this.o.resourceHints === "integrator"
                ? (hash) => this.prefetch?.fresh.has(hash) === true
                : undefined,
            checkBodySize:
              !restore && this.o.resourceHints === "integrator"
                ? (hash, bytes) => this.checkHintSize(hash, bytes)
                : undefined,
            onMemoryHit: (bytes) => {
              this.memoryHits++;
              this.memoryHitBytes += bytes;
            },
            retry: {
              now: () => this.o.clock.now(),
              mode: (hash, background) => {
                if (
                  this.conn !== conn ||
                  conn.closeInfo !== null ||
                  this.phase !== "streaming"
                )
                  return null;
                if (restore)
                  return this.restoreWant?.includes(hash) &&
                    !this.restoreStale.has(hash)
                    ? "demand"
                    : null;
                // The frame callback schedules subsequent attempts after fast exhaustion.
                if (this.unavailable.has(hash)) return null;
                // A failed integrator hint settles before any joined demand retries afresh.
                if (background && this.o.resourceHints === "integrator")
                  return null;
                // An older naming's failure must settle before a new naming asks afresh.
                if (this.wanted(hash))
                  return this.stale.has(hash) ? null : "demand";
                // A fold may still await an earlier joined hint while the state names it.
                if (
                  (!background || this.pending?.requester.has(hash)) &&
                  !this.stale.has(hash) &&
                  this.isNamed(hash)
                )
                  return "demand";
                const hint = background
                  ? this.prefetch?.active.get(hash)?.hint
                  : undefined;
                return hint !== undefined && this.hints?.has(hint)
                  ? "prefetch"
                  : null;
              },
              onRetry: () => {
                if (this.prefetch !== null) this.prefetch.getRetries++;
              },
            },
          },
        );
      this.fetcher = this.makeFetcher();
    }
    this.o.core.setReleaseUploaded?.(this.makeFetcher !== null);
    if (!conn.keepStreaming)
      this.status({ kind: "streaming", firstFrame: false });
  }

  // ----------------------------------------------------------------------- frames

  private startFrames(): void {
    if (this.frameId === null)
      this.frameId = this.o.clock.requestFrame(this.onFrame);
  }

  private stopFrames(): void {
    if (this.frameId !== null) this.o.clock.cancelFrame(this.frameId);
    this.frameId = null;
    if (this.timerId !== null) this.o.clock.clearTimeout(this.timerId);
    this.timerId = null;
  }

  private onFrame = (timestamp?: number): void => {
    const drawsBefore = this.drawSerial;
    const cycleWasOpen = this.starvation?.isOpen === true;
    this.frameId = null;
    this.lastFrameAt = this.o.clock.now();
    this.cold.beginFrame();
    try {
      this.skipPayloadCycle();
      if (this.ext) this.ext.beginFrame();
      if (
        this.executorPreparing &&
        this.ctx === "ok" &&
        this.phase === "streaming" &&
        this.conn?.closeInfo === null
      ) {
        try {
          // An absent executor reports no pending stages, so retry Stage A before stepping.
          if (this.executorNeedsBegin) this.beginExecutor();
          if (!this.executorNeedsBegin)
            this.executorPreparing = this.o.core.prepareStep?.() === false;
        } catch (e) {
          if (
            e instanceof StreamFailure &&
            /lost/i.test(`${e.reason} ${e.message}`)
          )
            this.contextLost();
          else throw e;
        }
      }
      this.step(cycleWasOpen, timestamp ?? this.lastFrameAt);
      if (
        this.releaseDrain &&
        this.makeFetcher !== null &&
        this.ctx === "ok" &&
        this.drawSerial === drawsBefore
      )
        this.releaseDrain = (this.o.core.releaseStep?.(262144) ?? 0) > 0;
    } catch (e) {
      if (!(e instanceof DrawLost)) {
        this.fail(e);
        return;
      }
      // What was applied stays undrawn: the redraw after the restore draws and acks it.
      this.contextLost();
    } finally {
      this.cold.endFrame();
    }
    if (
      this.phase === "connecting" ||
      this.phase === "streaming" ||
      this.phase === "draining"
    )
      this.startFrames();
  };

  /** receiver.gd `_process_live`, one callback. */
  private step(cycleWasOpen: boolean, frameTimestamp: number): void {
    const now = this.o.clock.now();
    const drawsBefore = this.drawSerial;
    const drawnBefore = this.drawnSeq;
    const conn = this.conn as Connection;
    const fences = this.drawFences;
    const gateFences = this.o.lowLatencyCanvas ? fences : null;
    if (fences !== null) {
      fences.beginFrame();
      if (
        this.ctx === "ok" &&
        (gateFences === null || this.phase !== "streaming")
      )
        fences.poll(this.drawSerial);
    }
    if (conn.closeInfo !== null && this.rehelloPresentation(conn.closeInfo))
      return;
    switch (this.phase) {
      case "connecting":
        // A freeze runs this callback before the queued socket events: count a long gap as one
        // step, so that an open event which arrived meanwhile still gets its turn.
        this.connectRanMs += Math.min(
          now - this.connectCountedAt,
          CONNECT_STEP_MAX_MS,
        );
        this.connectCountedAt = now;
        if (
          conn.closeInfo !== null ||
          this.connectRanMs > (this.o.connectTimeoutMs ?? 10000)
        )
          this.connectFailed(conn);
        return;
      case "draining":
        if (conn.closeInfo !== null || now > this.closeDeadline) {
          this.teardown(1000, "end seen");
          this.phase = "ended";
          this.status({ kind: "ended" });
        }
        return;
      case "streaming":
        break;
      default:
        return;
    }
    // The idle cap: whether this callback presents. A skipped one still applies and acks.
    let present = true;
    let gated = false;
    if (this.ctx !== "ok") {
      this.stepContext();
    } else {
      if (this.unavailable.size > 0 && conn.closeInfo === null)
        this.retryUnavailable(now);
      // Observe every callback, including ones forced by client tweens.
      const saverPresent = this.saver?.presents(frameTimestamp) ?? true;
      present =
        (this.o.clientTweens && this.o.core.tweensActive?.() === true) ||
        this.presents(now, saverPresent);
      // J1: links that settled since the last callback register before this callback's
      // applier run, which draws their materials.
      const linked = this.o.core.pollPrograms?.() === true;
      const runs = this.applierRuns;
      // The low-latency canvas tests its gate after payload arrivals and end-of-stream handling.
      const drawNow = present && gateFences === null;
      if (this.pending !== null) {
        this.advancePending();
        if (this.pending?.stage === "ready") this.applyReady(drawNow);
      } else if (this.queue.length > 0) {
        this.takeQueued(drawNow);
      }
      if (
        this.pending === null &&
        this.queue.length === 0 &&
        (this.deferred.size > 0 || this.fetcher?.busy() === true)
      )
        this.pollDeferred();
      if (this.prefetch !== null) this.prefetchIdle();
      if (linked || this.inlineChanges) {
        const forceDue = linked || (this.inlineChanges & INLINE_PREVIEW) !== 0;
        this.inlineChanges = 0;
        this.programsSettled(forceDue);
      }
      // J1: with no applier run in this callback and none waiting, particle bursts still in
      // progress continue (a host that went idle right after the join still converges), and one
      // that ends is applied over the same state and drawn.
      if (
        this.applierRuns === runs &&
        this.undrawn.length === 0 &&
        !this.revisitDraw &&
        this.applyDue === null &&
        !this.acceptedUntaken() &&
        this.connApplied > 0 &&
        this.o.core.settleParticles?.(this.lastAppliedSeq) === true
      )
        this.revisitDraw = true;
      // A payload arrival wakes the idle cap. Ending and held streams must present to draw
      // the last applied state and acknowledge it as `submitted` before draining.
      if (!present && (this.revisitDraw || this.endSeen || this.holding)) {
        this.cap.activity(now, this.revisitDraw ? "payload" : "end");
        present = true;
      }
      if (gateFences !== null) {
        const olderPending = gateFences.poll(this.drawSerial);
        gated = this.skipGpuDraw(olderPending, present, now);
        if (gated) present = false;
      }
    }
    this.skipPayloadCycle();
    // Exclude GPU-gated callbacks from the balanced trial's starvation evidence.
    if (cycleWasOpen && !gated && this.pacingTrial())
      this.starvation?.frame(this.ctx === "ok" && present);
    if (this.o.clientTweens) {
      const paused =
        this.ctx === "ok" &&
        this.connApplied > 0 &&
        this.o.core.tweensActive?.() === true &&
        this.acceptedUntaken();
      if (paused && !this.tweenWaitPaused) {
        this.tweenPayloadPauses++;
        this.tweenWaitPaused = true;
      }
      // A context loss in the middle of a payload wait does not start another wait.
      if (!this.acceptedUntaken()) this.tweenWaitPaused = false;
    }
    const flipbookChanged =
      (this.flipbookStatus & FLIPBOOK_ANIMATING) !== 0 &&
      this.ctx === "ok" &&
      this.drawSerial === drawsBefore &&
      this.undrawn.length === 0 &&
      !this.revisitDraw &&
      !this.acceptedUntaken() &&
      this.tickFlipbooks(now, false);
    if (this.ctx === "ok" && (present || flipbookChanged)) {
      if (this.undrawn.length > 0) {
        // The transactions applied before one accepted and not yet taken (waiting for its
        // payloads, or queued through a context loss) run with it: the core's prepared state
        // holds them all.
        if (this.applyDue === null || !this.acceptedUntaken())
          this.drawApplied();
      } else if (this.revisitDraw) this.drawRevisit(now);
      else if (
        (flipbookChanged ||
          (this.o.clientTweens && this.o.core.tweensActive?.() === true)) &&
        this.drawSerial === drawsBefore
      )
        this.animationRedraw(now, flipbookChanged);
      else if (this.ext) this.extensionRedraw(now);
    }
    if (this.drawSerial > drawsBefore)
      this.saver?.draw(this.o.clock.now(), this.drawnSeq !== drawnBefore);
    this.saver?.finishSlot();
    if (this.phase !== "streaming") return;
    if (
      this.ctx === "ok" &&
      (this.endSeen || this.holding) &&
      this.queue.length === 0 &&
      this.pending === null &&
      (this.deferred.size === 0 || conn.closeInfo !== null)
    ) {
      if (
        (this.holding || this.o.snapshotOnEnd) &&
        this.o.onHeldDraw &&
        this.connApplied > 0
      ) {
        // An earlier draw may already have presented. Draw again in this callback so
        // the default framebuffer is valid until the one readback finishes.
        if (this.drawSerial === drawsBefore) this.drawCore(this.lastAppliedSeq);
        this.o.onHeldDraw(this.lastAppliedSeq, this.lastAppliedFrame);
      }
      // The receiver closes first (the host lingers for it after the end record), once the
      // deferred payloads are drawn (unless the host closed already).
      this.phase = "draining";
      conn.transport?.close(1000, this.holding ? "sequence held" : "end seen");
      this.closeDeadline = now + CLOSE_WAIT_MS;
      return;
    }
    if (conn.closeInfo !== null && !this.endSeen && !this.holding) {
      const { code, reason } = conn.closeInfo;
      if (!conn.sessionSeen && code === 1008 && reason === "unauthorized")
        throw new StreamFailure(null, "live-connect-failed", "unauthorized");
      // The close alone, when the error message before it was lost.
      if (code === 1008 && reason === "canvas2d-required")
        throw new StreamFailure(
          this.lastAppliedSeq || null,
          "canvas2d-required",
          `${reason}: the host closed with ${code}`,
        );
      if (code === 1002 || code === 1008 || code === 1009)
        throw new StreamFailure(
          this.lastAppliedSeq || null,
          "host-error",
          `${reason}: the host closed with ${code}`,
        );
      if (
        !conn.sessionSeen &&
        !conn.rehello &&
        this.attempt === 0 &&
        this.applied === 0
      )
        throw new StreamFailure(
          null,
          "live-connect-failed",
          `the connection closed (code ${code}) before its session`,
        );
      this.scheduleReconnect();
    }
  }

  /** The cap counts saver-eligible slots; an extension asking redraws is always activity. */
  private presents(now: number, saverPresent: boolean): boolean {
    if (this.cap.mode === "off") return saverPresent;
    if (this.ext?.wantsRedraw) this.cap.activity(now, "extension");
    return saverPresent && this.cap.present(now);
  }

  private skipGpuDraw(
    olderPending: boolean,
    present: boolean,
    now: number,
  ): boolean {
    // A callback skipped by pacing leaves the gate's skip count intact.
    if (!this.lowLatencyGate || !present) return false;
    if (
      // Ending and held streams must drain, including any readback in this callback.
      !this.endSeen &&
      !this.holding &&
      // Allow progress even if fence status is slow to update.
      this.consecutiveGateSkips < 4 &&
      olderPending
    ) {
      // Leave time for the host's response to arrive on the stream.
      if (now - this.lastLocalInputAt < INPUT_UNGATED_MS) {
        this.lowLatencyGateInputBypasses++;
      } else {
        this.consecutiveGateSkips++;
        this.lowLatencyGateSkips++;
        return true;
      }
    }
    this.consecutiveGateSkips = 0;
    return false;
  }

  private dropDrawFences(): void {
    this.drawFences?.clear();
    this.consecutiveGateSkips = 0;
  }

  private rehelloPresentation({
    code,
    reason,
  }: NonNullable<Connection["closeInfo"]>): boolean {
    if (
      code !== RS_CLOSE_PRESENTATION ||
      reason !== RS_CLOSE_PRESENTATION_REASON ||
      this.endSeen ||
      this.holding ||
      (this.phase !== "connecting" && this.phase !== "streaming")
    )
      return false;
    this.quietRehello(reason);
    return true;
  }

  private connectFailed(conn: Connection): void {
    const c = conn.closeInfo;
    // Authentication failures are terminal even during a quiet re-hello.
    if (conn.rehello && c?.code === 1008 && c.reason === "unauthorized")
      throw new StreamFailure(null, "live-connect-failed", "unauthorized");
    // A reconnect or quiet re-hello that does not open waits for the next attempt.
    if (this.attempt > 0 || conn.rehello) {
      this.scheduleReconnect();
      return;
    }
    const why =
      c === null
        ? "not open in time"
        : `close code ${c.code}${c.reason ? ` ${JSON.stringify(c.reason)}` : ""}${conn.opened ? "" : ", never opened"}`;
    throw new StreamFailure(
      null,
      "live-connect-failed",
      c?.code === 1008 && c.reason === "unauthorized"
        ? "unauthorized"
        : `no open connection (${why})`,
    );
  }

  private scheduleReconnect(): void {
    this.teardown(1000, "reconnect");
    const delay =
      RECONNECT_BACKOFF_MS[
        Math.min(this.attempt, RECONNECT_BACKOFF_MS.length - 1)
      ];
    this.attempt++;
    this.phase = "backoff";
    this.status({ kind: "reconnecting", attempt: this.attempt, inMs: delay });
    this.timerId = this.o.clock.setTimeout(() => {
      this.timerId = null;
      if (this.phase === "backoff") this.open();
    }, delay);
  }

  /** Closes the current connection and drops its unapplied state; the core starts a fresh
   * session on the next one (payloads kept). */
  private teardown(
    code: number,
    reason: string,
    resetBeforeSession = false,
  ): void {
    this.executorPreparing = false;
    this.executorNeedsBegin = false;
    const conn = this.conn;
    this.conn = null;
    if (conn?.sessionSeen && this.echoRun > 0) {
      this.o.core.inputEcho?.({ op: "end" });
      this.clearEchoReady();
    }
    if (conn?.transport) conn.transport.close(code, reason);
    if (this.timerId !== null) this.o.clock.clearTimeout(this.timerId);
    this.timerId = null;
    this.fetcher?.abort();
    this.fetcher = null;
    this.makeFetcher = null;
    this.clearContextRestore();
    this.restoredForPending.clear();
    this.releaseDrain = false;
    this.pending = null;
    this.queue = [];
    this.coalesced = [];
    this.deferred.clear();
    // A reconnect fetches what was unavailable afresh.
    this.unavailable.clear();
    this.stale.clear();
    this.proofs.clear();
    this.diag.view = null;
    this.cold.reset();
    this.hints?.clear();
    this.clearPrefetch();
    this.inlineChanges = 0;
    this.resetFlipbooks();
    this.revisitDraw = false;
    this.undrawn.length = 0;
    this.applyDue = null;
    this.endSeen = false;
    this.holding = false;
    this.rebuildDue = false;
    this.lastCreditAt = null;
    if (conn?.sessionSeen || resetBeforeSession) {
      this.o.core.reset(true);
      this.connApplied = 0;
    }
  }

  private fail(e: unknown): void {
    if (this.phase === "disposed" || this.phase === "failed") return;
    const f =
      e instanceof StreamFailure
        ? e
        : new StreamFailure(
            this.lastAppliedSeq || null,
            "receiver-error",
            e instanceof Error ? e.message : String(e),
          );
    this.teardown(1000, "receiver failure");
    this.phase = "failed";
    this.stopFrames();
    this.status({ kind: "failed", reason: f.reason, detail: f.message });
  }

  private status(s: RenderStreamStatus): void {
    try {
      this.o.onStatus(s);
    } catch {
      // a product callback's error is not the stream's
    }
  }

  // ----------------------------------------------------------------------- transactions

  /** The session granted multiple in-flight transactions. */
  private windowed(): boolean {
    return this.grantedWindow >= 2;
  }

  /** `next` folds into the pending transaction in place: the fetches it made are kept, and
   * only the payloads neither fetched nor requested yet (nor unavailable) are queued. */
  private foldIntoPending(p: Pending, next: Queued): void {
    this.coalesced.push(p.item);
    p.item = next;
    p.stage = "fetch";
    const fetcher = this.fetcher;
    const misses = next.needed.filter(
      (n) =>
        !p.bodies.has(n.hash) &&
        !this.unavailable.has(n.hash) &&
        !(fetcher?.has(n.hash) ?? false) &&
        (!this.stagesAhead() || !this.o.core.isStaged(n.hash)) &&
        (!n.flipbookOnly || this.canRequestFlipbook(n.hash)),
    );
    for (const n of misses)
      p.requester.set(n.hash, { seq: next.seq, kind: n.kind });
    const keep = new Set(next.needed.map((n) => n.hash));
    for (const h of this.deferred.keys()) keep.add(h);
    for (const h of this.unavailable.keys()) keep.add(h);
    fetcher?.retain(keep);
    for (const h of p.bodies.keys()) keep.add(h);
    this.cold.retain(keep);
    this.queueNeeded(next.seq, misses);
  }

  /** The newest queued transaction becomes the one to apply (receiver.gd `_apply_newest`). */
  private takeQueued(draw: boolean): void {
    let rebuild = this.rebuildDue;
    const queued = this.queue;
    this.queue = [];
    const item = queued[queued.length - 1];
    const firstNeeder = new Map<string, number>();
    if (this.windowed()) {
      for (const q of queued)
        for (const n of q.needed)
          if (!firstNeeder.has(n.hash)) firstNeeder.set(n.hash, q.seq);
      // Several queued transactions apply in this one callback, drawing only the newest.
      for (const older of queued.slice(0, -1)) this.coalesced.push(older);
    } else if (queued.length > 1) rebuild = true; // superseded
    if (rebuild) {
      this.rebuildDue = false;
      // A rebuilt applier (a resync, a superseded window-1 transaction) is a real change.
      this.cap.activity(this.o.clock.now(), "rebuild");
      // The rebuilt applier runs from the accepted state: nothing of the old one's is due.
      this.applyDue = null;
      item.needed = this.o.core.rebuild(item.seq);
      for (const n of item.needed) if (n.kind === 4) this.proofs.add(n.hash);
      // The rebuilt applier needs these (whatever an older transaction named and this one
      // does not is no longer waited for).
      this.cold.retain(new Set(item.needed.map((n) => n.hash)));
      this.cold.referenced(
        item.seq,
        item.needed.filter((n) => !this.unavailable.has(n.hash)),
      );
    }
    this.pending = {
      item,
      stage: "fetch",
      bodies: new Map(),
      requester: new Map(
        item.needed.map((n) => [
          n.hash,
          { seq: firstNeeder.get(n.hash) ?? item.seq, kind: n.kind },
        ]),
      ),
      since: -1,
    };
    // Unavailable demands have their own retry schedule (or are finally missing); a GET
    // already queued or in flight (a deferred payload's, a folded one's) is not asked twice.
    const misses = item.needed.filter(
      (n) =>
        !this.unavailable.has(n.hash) &&
        (!this.stagesAhead() || !this.o.core.isStaged(n.hash)) &&
        (!n.flipbookOnly || this.canRequestFlipbook(n.hash)),
    );
    this.queueNeeded(item.seq, misses);
    this.advancePending();
    if (this.pending?.stage === "ready") this.applyReady(draw);
  }

  /** Opacity proofs follow drawing payloads, including ones from subsequent folds. */
  private queueNeeded(seq: number, needed: readonly Needed[]): void {
    if (this.restoreWant !== null || this.restoredForPending.size > 0)
      needed = needed.filter(
        (n) =>
          !this.restoreWant?.includes(n.hash) &&
          !this.restoredForPending.has(n.hash),
      );
    if (needed.length === 0) return;
    const hashes = needed.map((n) => n.hash);
    const f = this.needFetcher(seq, hashes[0]);
    this.checkFetches(seq, hashes);
    this.extendDemand(f, hashes);
  }

  private extendDemand(f: LiveFetcher, hashes: readonly string[]): void {
    f.extend(hashes.filter((h) => !this.proofs.has(h)));
    f.extend(
      hashes.filter((h) => this.proofs.has(h)),
      true,
    );
  }

  /** A hint or a variant's fallback can stage a payload before a transaction needs it. */
  private stagesAhead(): boolean {
    return (
      this.prefetch !== null ||
      this.o.textureTranscoder !== undefined ||
      this.o.directAstc === true
    );
  }

  private canRequestFlipbook(hash: string): boolean {
    return this.fetcher !== null && this.o.core.checkFetch(hash) === "";
  }

  private needFetcher(seq: number, hash: string): LiveFetcher {
    if (this.fetcher === null)
      throw new StreamFailure(
        seq,
        "resource-unavailable",
        `payload ${hash} is needed, and the session has no HTTP fetch`,
      );
    return this.fetcher;
  }

  /** W11c `inline-fetch-zero`: a hash that always arrives inline is never fetched. */
  private checkFetches(seq: number, misses: readonly string[]): void {
    for (const h of misses) {
      const err = this.o.core.checkFetch(h);
      if (err !== "") throw new StreamFailure(seq, "inline-fetch-zero", err);
    }
  }

  /** A 200 body in its fetch completion (between frames): verified and decoded by wasm. */
  private stageFetched(
    r: FetchResult,
    current: () => boolean,
    wholeBody: boolean,
    restore: boolean,
  ): void | Promise<void> {
    if (this.phase === "disposed" || r.data === null) return;
    // The recorder keeps the fetched body (before wasm takes ownership and it is dropped).
    const bytes = r.data;
    // A recording is the application's to transfer: it never gets the memory's bytes.
    this.recorder?.resource(
      r.hash,
      this.o.resourceMemory === undefined ? bytes : bytes.slice(),
    );
    const t0 = this.o.clock.now();
    const transcoder = this.o.textureTranscoder;
    if (wholeBody && transcoder !== undefined && this.o.core.stageKtx2) {
      r.data = null;
      return this.o.core
        .stageKtx2(r.hash, bytes, transcoder, current, r.staging, restore)
        .then((result) => {
          if (!current()) return;
          if (result.kind === "staged") r.stage_error = null;
          if (result.kind === "invalid") r.stage_error = result.error;
          if (result.kind === "failed")
            r.transcodeFailure = `delivery-transcode-failed: ${result.error}`;
          if (result.kind === "discarded") r.discarded = true;
          else this.cold.staged(r.hash, this.o.clock.now() - t0);
        });
    }
    r.stage_error = this.o.core.stage(r.hash, bytes, r.staging);
    this.cold.staged(r.hash, this.o.clock.now() - t0);
    r.data = null; // in wasm now
  }

  /** Replace the failed variant in both the shell and the core's unprovided/deferred work. */
  private fetchTranscodeFallback(hash: string, seq: number): void {
    const replacements = this.o.core.transcodeFailed?.(hash) ?? [];
    this.fetchTextureFallback([hash], replacements, seq);
  }

  private fetchTextureFallback(
    refused: string[],
    replacements: string[],
    seq: number,
  ): void {
    const core = this.o.core;
    for (const hash of refused) {
      this.deferred.delete(hash);
      this.cold.forget(hash);
      this.pending?.requester.delete(hash);
    }
    const forget = (q: Queued) => {
      q.needed = q.needed.filter((n) => !refused.includes(n.hash));
    };
    if (this.pending !== null) forget(this.pending.item);
    for (const q of this.queue) forget(q);
    if (replacements.length === 0) {
      this.programsSettled(true);
      return;
    }
    const fetcher = this.needFetcher(seq, replacements[0]);
    const misses: string[] = [];
    for (const h of replacements) {
      if (this.unavailable.has(h)) continue;
      const kind = core.isKtx2?.(h) ? 3 : 0;
      if (core.isStaged(h) && !fetcher.has(h)) {
        const pending = this.pending;
        if (pending?.item.needed.some((n) => n.hash === h)) {
          pending.bodies.set(h, null);
          continue;
        }
        if (!this.queue.some((q) => q.needed.some((n) => n.hash === h))) {
          const error = core.takeStaged(h);
          if (error !== null) throw refusal(seq, error);
          this.cold.inStore(h);
          continue;
        }
      }
      this.deferred.set(h, { seq, kind });
      this.cold.referenced(seq, [{ hash: h, kind }]);
      misses.push(h);
    }
    this.checkFetches(seq, misses);
    fetcher.extend(misses);
    this.programsSettled(true); // The replacement may already be in the store.
  }

  /** The pending transaction's fetches (polled); all in (or unavailable), or the hold over, every
   * payload in provided in wasm's order and every other one deferred. */
  private advancePending(): void {
    const p = this.pending as Pending;
    const core = this.o.core;
    const seq = p.item.seq;
    // A hint or variant fallback may have staged these before the transaction took them. A body
    // the fetcher still has a result for is taken with that result, below: a result left behind
    // would later answer for a body that is gone.
    const stagedAhead = (h: string): boolean =>
      core.isStaged(h) && !(this.fetcher?.has(h) ?? false);
    if (this.stagesAhead())
      for (const n of p.item.needed)
        if (!p.bodies.has(n.hash) && stagedAhead(n.hash))
          p.bodies.set(n.hash, null);
    const deferred = this.deferred;
    const unavailable = this.unavailable;
    if (this.o.clientFlipbooks) {
      for (const n of p.item.needed) {
        if (!n.flipbookOnly) {
          if (deferred.get(n.hash)?.flipbookOnly) deferred.delete(n.hash);
          const unavailablePayload = unavailable.get(n.hash);
          if (unavailablePayload?.flipbookOnly)
            delete unavailablePayload.flipbookOnly;
        } else if (stagedAhead(n.hash)) {
          p.bodies.set(n.hash, null);
        } else if (
          !deferred.has(n.hash) &&
          !unavailable.has(n.hash) &&
          this.fetcher?.has(n.hash)
        ) {
          deferred.set(n.hash, {
            seq: p.requester.get(n.hash)?.seq ?? seq,
            kind: n.kind,
            flipbookOnly: true,
          });
        }
      }
    }
    /** Missing, not deferred already (a deferred one is not waited for again) and not
     * unavailable. */
    const waiting = (h: string): boolean =>
      !p.bodies.has(h) &&
      !deferred.has(h) &&
      !unavailable.has(h) &&
      !this.restoredForPending.has(h);
    const outstanding = (): boolean =>
      p.item.needed.some((n) => !n.flipbookOnly && waiting(n.hash)) ||
      this.folding();
    if (outstanding() && this.fetcher !== null) {
      for (const r of this.fetcher.poll().results) {
        if (this.prefetchResult(r)) continue;
        const t =
          unavailable.get(r.hash) ??
          p.requester.get(r.hash) ??
          deferred.get(r.hash);
        if (!this.settle(r, t?.seq ?? seq, t?.kind ?? -1)) continue;
        if (r.transcodeFailure !== undefined) {
          this.fetchTranscodeFallback(r.hash, t?.seq ?? seq);
          continue;
        }
        p.bodies.set(r.hash, r.stage_error ?? null);
        this.cold.fetched(r);
      }
      if (outstanding()) {
        const now = this.o.clock.now();
        if (p.since < 0) p.since = now;
        if (now - p.since < this.resourceHoldMs) return;
        // The hold is over: what is still missing is deferred (shader code too: its materials'
        // draws are omitted until it arrives and compiles).
        for (const n of p.item.needed)
          if (!n.flipbookOnly && waiting(n.hash))
            deferred.set(n.hash, {
              seq: p.requester.get(n.hash)?.seq ?? seq,
              kind: n.kind,
            });
      }
    }
    for (const n of p.item.needed) {
      if (
        !p.bodies.has(n.hash) &&
        (n.flipbookOnly ||
          deferred.has(n.hash) ||
          unavailable.has(n.hash) ||
          this.restoredForPending.has(n.hash))
      ) {
        const err = core.deferPayload(n.hash);
        if (err !== null)
          throw new StreamFailure(
            p.requester.get(n.hash)?.seq ?? seq,
            "receiver-error",
            err,
          );
        continue;
      }
      const err = p.bodies.get(n.hash) ?? core.provideStaged();
      if (err !== null && err !== undefined)
        throw refusal(p.requester.get(n.hash)?.seq ?? seq, err);
    }
    this.restoredForPending.clear();
    // A body fetched for a folded transaction the newest no longer needs goes to the store
    // too, so it is never refetched (a deferred one is then drawn by this apply), while the
    // state still names it; one it names no longer is dropped. Empty at window 1.
    let leftover: string[] | null = null;
    for (const [hash, stageError] of p.bodies) {
      if (p.item.needed.some((n) => n.hash === hash)) continue;
      if (stageError === null && !core.isStaged(hash)) continue;
      const forSeq =
        p.requester.get(hash)?.seq ?? deferred.get(hash)?.seq ?? seq;
      if (stageError !== null) throw refusal(forSeq, stageError);
      if (leftover === null) leftover = [];
      leftover.push(hash);
    }
    if (leftover !== null) {
      const named = core.named(leftover);
      for (let i = 0; i < leftover.length; i++) {
        const hash = leftover[i] as string;
        if (named[i] === 0) {
          core.dropStaged(hash);
          p.bodies.delete(hash);
          this.cold.forget(hash);
          continue;
        }
        const err = core.takeStaged(hash);
        if (err !== null) throw refusal(p.requester.get(hash)?.seq ?? seq, err);
      }
    }
    if (deferred.size > 0) for (const h of p.bodies.keys()) deferred.delete(h);
    // Every fetched body is in the store now: the draw after this apply draws it.
    for (const h of p.bodies.keys()) this.cold.inStore(h);
    p.stage = "ready";
  }

  /** Window 2: GETs of a folded transaction's payloads still going (not a deferred one's, nor
   * one the state no longer names). */
  private folding(): boolean {
    const f = this.fetcher;
    if (f === null || !this.windowed()) return false;
    if (
      this.deferred.size === 0 &&
      this.unavailable.size === 0 &&
      this.stale.size === 0 &&
      (this.prefetch?.active.size ?? 0) === 0
    )
      return f.busy();
    for (const h of f.requested())
      if (
        !this.deferred.has(h) &&
        !this.unavailable.has(h) &&
        !this.stale.has(h) &&
        (!this.prefetch?.active.has(h) || this.pending?.requester.has(h))
      )
        return true;
    return false;
  }

  /** Nothing waiting to apply: the deferred payloads fetched since go into the store, and a
   * revisit (an apply over the same state, no ack) makes what draws them drawable; the callback
   * then draws. Another fetched body (a folded one's) goes into the store too while it is named;
   * one no longer named is dropped. A failure settles its payload unavailable. */
  private pollDeferred(): void {
    const f = this.fetcher;
    if (f === null) return;
    const core = this.o.core;
    let arrived = false;
    let ordinaryArrived = false;
    for (const r of f.poll().results) {
      if (this.prefetchResult(r)) continue;
      const unavailable = this.unavailable.get(r.hash);
      const t = this.deferred.get(r.hash) ?? unavailable;
      const forSeq = t?.seq ?? this.lastAppliedSeq;
      if (!this.settle(r, forSeq, t?.kind ?? -1)) continue;
      if (r.transcodeFailure !== undefined) {
        this.fetchTranscodeFallback(r.hash, forSeq);
        continue;
      }
      if (r.stage_error) throw refusal(forSeq, r.stage_error);
      if (t === undefined && !this.isNamed(r.hash)) {
        core.dropStaged(r.hash);
        this.cold.forget(r.hash);
        continue;
      }
      if (core.isStaged(r.hash)) {
        const err = core.takeStaged(r.hash);
        if (err !== null) throw refusal(forSeq, err);
      }
      this.cold.fetched(r);
      this.cold.inStore(r.hash);
      if (this.deferred.delete(r.hash) || unavailable !== undefined) {
        arrived = true;
        if (!t?.flipbookOnly) ordinaryArrived = true;
      }
    }
    // With a run due, that run takes them in (the core's revisit declines while prepared).
    if (
      arrived &&
      (this.applyDue === null
        ? core.revisit(this.lastAppliedSeq)
        : ordinaryArrived)
    )
      this.revisitDraw = true;
  }

  /** Initial hint GETs and retries share the idle gate and hint priority order. */
  private prefetchIdle(): void {
    const p = this.prefetch;
    const f = this.fetcher;
    const hints = this.hints;
    if (
      p === null ||
      f === null ||
      hints === null ||
      p.stopped ||
      (this.o.resourceHints === "integrator" && this.connApplied === 0) ||
      this.o.core.hintSelect === undefined ||
      this.pending !== null ||
      this.queue.length > 0 ||
      this.deferred.size > 0 ||
      this.endSeen ||
      this.conn?.closeInfo !== null ||
      this.ctx !== "ok"
    )
      return;
    for (const h of f.requested()) if (!p.active.has(h)) return;
    const max = Math.min(FETCH_PARALLEL - 1, this.o.prefetchMaxInFlight ?? 2);
    const budget = this.o.prefetchBudgetBytes ?? 64 << 20;
    if (p.active.size === 0 && (max <= 0 || p.spent >= budget)) return;
    const activeHints = new Set(
      [...p.active.values()].map((entry) => entry.hint),
    );
    for (const h of hints.entries()) {
      if (this.o.resourceHints === "integrator" && h.cause !== "integrator")
        continue;
      if (
        !activeHints.has(h.hash) &&
        (h.state !== "pending" || p.active.size >= max || p.spent >= budget)
      )
        continue;
      const selected = this.o.core.hintSelect?.(h.hash);
      // KTX2 verification needs the texture shape from an accepted transaction.
      if (!selected || selected.encoding === "uastc") continue;
      if (p.active.has(selected.hash)) {
        f.prefetch(selected.hash); // A due retry uses its existing slot and byte reservation.
        continue;
      }
      if (h.state !== "pending" || p.active.size >= max || p.spent >= budget)
        continue;
      if (this.o.core.isStaged(selected.hash)) {
        hints.markFetched(h.hash);
        continue;
      }
      if (
        p.attempted.has(selected.hash) ||
        f.has(selected.hash) ||
        this.unavailable.has(selected.hash) ||
        this.restoreWant?.includes(selected.hash)
      )
        continue;
      if (selected.bytes > budget - p.spent) continue;
      if (this.o.resourceHints === "integrator") {
        if (this.o.core.checkFetch(selected.hash) !== "") continue;
      } else this.checkFetches(this.lastAppliedSeq, [selected.hash]);
      if (!f.prefetch(selected.hash)) break;
      p.active.set(selected.hash, { hint: h.hash, reserved: selected.bytes });
      p.attempted.add(selected.hash);
      p.spent += selected.bytes;
    }
  }

  private hintDemand(hash: string): boolean {
    return (
      this.wanted(hash) ||
      (this.pending?.requester.has(hash) === true && this.isNamed(hash))
    );
  }

  /** A bad advisory size disables further prefetch for this connection. A demand
   * that has joined the GET uses the normal body verification instead. */
  private checkHintSize(hash: string, bytes: number): string | null {
    const p = this.prefetch;
    const entry = p?.active.get(hash);
    if (
      p === null ||
      entry === undefined ||
      entry.reserved === bytes ||
      this.hintDemand(hash)
    )
      return null;
    p.stopped = true;
    return "resource-payload: hint size does not match decoded body";
  }

  /** Count a hint result, keeping unused verified bytes staged until demand names them. A
   * joined demand follows the ordinary provide/defer/failure path below the caller. */
  private prefetchResult(r: FetchResult): boolean {
    const p = this.prefetch;
    const entry = p?.active.get(r.hash);
    if (p === null || entry === undefined) return false;
    p.active.delete(r.hash);
    p.spent += (r.error === "" && !r.discarded ? r.bytes : 0) - entry.reserved;
    const demand = this.hintDemand(r.hash);
    if (r.discarded) {
      if (demand) return false;
      this.stale.delete(r.hash);
      return true;
    }
    if (r.error === "" && !r.stage_error) {
      p.hintsPrefetched++;
      p.hintPrefetchBytes += r.bytes;
      this.hints?.markFetched(entry.hint);
    } else {
      p.hintPrefetchFailed++;
      if (this.o.resourceHints === "integrator") {
        p.fresh.add(r.hash);
        if (demand) this.fetcher?.extend([r.hash], this.proofs.has(r.hash));
        this.stale.delete(r.hash);
        return true;
      }
    }
    if (demand) return false;
    this.stale.delete(r.hash);
    return true;
  }

  private clearPrefetch(): void {
    const p = this.prefetch;
    if (p === null) return;
    p.active.clear();
    p.attempted.clear();
    p.stopped = false;
    p.spent = 0;
  }

  /** An inline frame payload joins a due apply at its next presentation slot. With no due
   * apply, the core decides whether the payload changes the current picture. */
  private programsSettled(forceDue: boolean): void {
    if (this.connApplied === 0) return;
    const draws =
      this.applyDue === null
        ? this.o.core.revisit(this.lastAppliedSeq)
        : forceDue;
    if (draws) this.revisitDraw = true;
  }

  // ----------------------------------------------------------------------- unavailable payloads

  /** After each accepted transaction: of the payloads tracked (queued, in flight, deferred,
   * unavailable), each the newest state no longer names stops being tracked. One batched core
   * call, and none while nothing is tracked (the warm stream's case). */
  private sweepNames(): void {
    const f = this.fetcher;
    const busy = f?.busy() === true;
    if (
      !busy &&
      this.deferred.size === 0 &&
      this.unavailable.size === 0 &&
      this.restoreWant === null
    )
      return;
    const tracked: string[] = [];
    for (const h of this.deferred.keys()) tracked.push(h);
    for (const h of this.unavailable.keys()) tracked.push(h);
    for (const h of this.restoreWant ?? []) tracked.push(h);
    // Advisory GETs survive leaving the names, but a joined demand still needs its naming
    // generation tracked: its old failure must not suppress a later naming.
    if (busy)
      for (const h of (f as LiveFetcher).requested())
        if (
          !this.deferred.has(h) &&
          !this.unavailable.has(h) &&
          (!this.prefetch?.active.has(h) || this.wanted(h))
        )
          tracked.push(h);
    if (tracked.length === 0) return;
    const named = this.o.core.named(tracked);
    for (let i = 0; i < tracked.length; i++)
      if (named[i] === 0) this.leave(tracked[i] as string);
  }

  /** `hash` left the accepted names: its queued GET goes, one in flight goes on as an older
   * naming's, and it is neither deferred nor unavailable any more (a later naming fetches it
   * afresh). */
  private leave(hash: string): void {
    const f = this.fetcher;
    if (f !== null) {
      f.unqueue(hash);
      if (f.has(hash)) this.stale.add(hash);
    }
    if (this.restoreWant?.includes(hash)) {
      this.restoreStale.add(hash);
      this.restoreFetcher?.unqueue(hash);
      if (!this.restoreFetcher?.has(hash) && !this.restoreResults.has(hash))
        this.restoreResults.set(hash, null);
    }
    this.deferred.delete(hash);
    if (this.unavailable.delete(hash)) this.diag.view = null;
    this.cold.forget(hash);
  }

  private isNamed(hash: string): boolean {
    return this.o.core.named([hash])[0] !== 0;
  }

  /** Whether a payload of the newest state is waited for or deferred (a stale GET's failure
   * then asks it again, for this naming). */
  private wanted(hash: string): boolean {
    if (this.deferred.has(hash) || this.unavailable.has(hash)) return true;
    const has = (q: Queued) => q.needed.some((n) => n.hash === hash);
    if (this.pending !== null && has(this.pending.item)) return true;
    return this.queue.some(has);
  }

  /** One completed GET: true for a body (verified on arrival; content-addressed, so it serves
   * whichever naming wants it), false for a failure settled here (the payload unavailable, or
   * an older naming's failure dropped). A fatal one throws. */
  private settle(r: FetchResult, seq: number, kind: number): boolean {
    const stale = this.stale.delete(r.hash);
    if (r.discarded) {
      // A hash can become wanted again between releasing its body and polling its result.
      if (this.wanted(r.hash))
        this.fetcher?.extend([r.hash], this.proofs.has(r.hash));
      return false;
    }
    if (r.error === "") {
      if (this.unavailable.delete(r.hash)) this.diag.view = null;
      return true;
    }
    if (r.outcome !== "missing" && r.outcome !== "temporary")
      throw failWith(seq, r.error);
    if (stale) {
      // That naming's answer: the payload is fetched again if the newest state wants it.
      if (this.wanted(r.hash))
        this.fetcher?.extend([r.hash], this.proofs.has(r.hash));
      return false;
    }
    this.markUnavailable(
      r.hash,
      seq,
      this.proofs.has(r.hash) ? 4 : kind,
      r.outcome,
      r.status,
      r.error,
      false,
    );
    return false;
  }

  /** `hash` is unavailable: what draws it is omitted until a temporary failure recovers, or
   * a new naming fetches it. Consecutive slow temporary failures retain one diagnostic record. */
  private markUnavailable(
    hash: string,
    seq: number,
    kind: number,
    reason: ResourceUnavailableReason,
    status: number | null,
    detail: string,
    restore: boolean,
  ): void {
    const previous = this.unavailable.get(hash);
    const tracked = this.deferred.get(hash) ?? previous;
    this.deferred.delete(hash);
    this.cold.forget(hash);
    const attempt = reason === "temporary" ? (previous?.attempt ?? 0) + 1 : 0;
    const due =
      reason === "temporary"
        ? this.o.clock.now() +
          (attempt === 1 ? 2000 : 4000) * (1 + Math.random() * 0.1)
        : Infinity;
    this.unavailable.set(hash, {
      seq: previous?.seq ?? seq,
      kind: previous?.kind ?? kind,
      reason,
      flipbookOnly: tracked?.flipbookOnly,
      attempt,
      due,
    });
    if (previous?.reason === reason) return;
    const d = this.diag;
    d.found++;
    if (reason === "missing") d.missing++;
    else d.temporary++;
    const at = this.o.clock.now();
    const i = d.ring.findIndex((e) => e.hash === hash);
    const prev = i >= 0 ? (d.ring.splice(i, 1)[0] as ResourceDiagnostic) : null;
    if (d.ring.length >= RESOURCE_LOG_MAX) d.ring.shift();
    d.ring.push(
      Object.freeze({
        hash,
        kind: kind >= 0 ? kind : (prev?.kind ?? kind),
        seq: prev?.seq ?? seq,
        reason,
        status,
        detail,
        restore,
        count: (prev?.count ?? 0) + 1,
        at,
      }),
    );
    d.view = null;
  }

  /** Slow attempts use the same demand queue as initial misses. A paused page resumes on its
   * next frame; while a GET or its result is in the fetcher, the entry cannot queue again. */
  private retryUnavailable(now: number): void {
    const f = this.fetcher;
    if (f === null) return;
    for (const [hash, entry] of this.unavailable) {
      if (entry.due > now || f.has(hash)) continue;
      if (!this.isNamed(hash)) {
        this.leave(hash);
        continue;
      }
      this.checkFetches(entry.seq, [hash]);
      f.extend([hash], this.proofs.has(hash));
    }
  }

  /** `stats().resources`: the same frozen object until it changes. */
  private resourceDiagnostics(): ResourceDiagnostics {
    const d = this.diag;
    if (d.view === null)
      d.view = Object.freeze({
        unavailable: this.unavailable.size,
        found: d.found,
        missing: d.missing,
        temporary: d.temporary,
        recent: Object.freeze(d.ring.slice()),
      });
    return d.view;
  }

  /** The revisited state drawn, with no transaction: acks nothing, asks no credit. */
  private drawRevisit(now: number): void {
    this.revisitDraw = false;
    if (this.o.clientTweens) this.o.core.tweenTick?.(now, false);
    if (this.flipbookStatus & FLIPBOOK_ANIMATING)
      this.tickFlipbooks(now, false);
    if (this.ext) this.ext.beforeDraw(null, now);
    this.drawCore(this.lastAppliedSeq);
  }

  /** The pending transaction, every payload in: apply and ack applied; then, in a frame callback
   * (`draw`), draw and ack submitted. From `onmessage` the draw waits for the next frame
   * callback, which draws the newest applied state once for every apply since the last draw.
   * One that needed no payload leaves the applier's run to that draw (`applyDue`); one whose
   * payloads just went in runs it now. */
  private applyReady(draw: boolean): void {
    const p = this.pending as Pending;
    this.pending = null;
    const seq = p.item.seq;
    if (!draw && p.item.needed.length === 0 && p.bodies.size === 0)
      this.applyDue = seq;
    else {
      this.applyDue = null;
      this.runApplier(seq);
    }
    const folded = this.coalesced;
    this.coalesced = [];
    const now = this.o.clock.now();
    for (const f of folded) {
      this.ack(f.seq, "applied", now);
      this.undrawn.push(f.seq);
    }
    this.ack(seq, "applied", now);
    this.undrawn.push(seq);
    if (this.creditStage === "applied") this.lastCreditAt = now;
    this.lastAppliedSeq = seq;
    this.lastAppliedFrame = p.item.frame;
    this.applied += folded.length + 1;
    this.connApplied += folded.length + 1;
    this.applyTimes[this.applyCount % APPLY_RING] = now;
    this.applyCount++;
    if (draw) this.drawApplied();
  }

  /** Whether a transaction accepted into the core waits to be taken: pending (its payloads) or
   * queued. The core's prepared state holds it, so the applier runs only with it. */
  private acceptedUntaken(): boolean {
    return this.pending !== null || this.queue.length > 0;
  }

  /** The due run of the applier, if any. */
  private flushApply(): void {
    const seq = this.applyDue;
    if (seq === null) return;
    this.applyDue = null;
    this.runApplier(seq);
  }

  /** One run of the applier over every transaction accepted since the last (`seq` the newest):
   * programs and particles, the core's apply, its facts, then the extensions' `applied`. */
  private runApplier(seq: number): void {
    this.applierRuns++;
    const core = this.o.core;
    core.prepareApply(seq);
    core.apply(seq);
    const facts = core.applyStats?.();
    if (facts) {
      if (facts.structural) this.structuralApplies++;
      this.lastApplyWhy = facts.why;
      this.backBufferItems = facts.backBufferItems;
      this.surfaces.rendered = facts.surfacesRendered ?? 0;
      this.surfaces.skipped = facts.surfacesSkipped ?? 0;
      this.surfaces.unchanged = facts.surfacesUnchanged ?? 0;
      this.surfaces.allocated = facts.surfacesAllocated ?? 0;
      this.surfaces.pixels = facts.surfacePixels ?? 0;
    }
    if (this.ext) this.ext.applied();
  }

  /** Draws the newest applied state and acks submitted every seq applied since the last draw. */
  private drawApplied(): void {
    this.flushApply();
    if (this.o.clientTweens && !this.acceptedUntaken())
      this.o.core.tweenTick?.(this.o.clock.now(), true);
    if (
      this.o.clientFlipbooks &&
      this.flipbookPictureDue() &&
      !this.acceptedUntaken()
    )
      this.tickFlipbooks(this.o.clock.now(), true);
    const seq = this.lastAppliedSeq;
    if (this.ext) this.ext.beforeDraw(seq, this.o.clock.now());
    this.revisitDraw = false;
    this.drawCore(seq);
    // The first successful draw makes its returned credit eligible for the trial. Keep the
    // first-frame notification after the submitted acks, as on every other connection.
    const firstFrame = !this.firstFrameSent;
    this.firstFrameSent = true;
    this.drawnSeq = seq;
    const now = this.o.clock.now();
    this.ackUndrawnSubmitted(now);
    if (this.creditStage !== "applied") this.lastCreditAt = now;
    this.attempt = 0;
    if (firstFrame) {
      this.status({ kind: "streaming", firstFrame: true });
    }
  }

  /** An extension asked to draw again with no
   * transaction: `beforeDraw` (seq null), the table composed, one draw. Acks nothing, asks no
   * credit. */
  private animationRedraw(now: number, flipbookChanged: boolean): void {
    if (this.acceptedUntaken() || this.connApplied === 0) return;
    const tweenChanged =
      this.o.clientTweens && this.o.core.tweenTick?.(now, false);
    if (tweenChanged || flipbookChanged) {
      if (this.ext) this.ext.beforeDraw(null, now);
      this.drawCore(this.lastAppliedSeq);
    }
  }

  private flipbookPictureDue(): boolean {
    return (
      this.flipbookPicturePending ||
      (this.flipbookStatus & FLIPBOOK_VISIBLE) !== 0
    );
  }

  private tickFlipbooks(now: number, picture: boolean): boolean {
    if (picture) this.flipbookPicturePending = false;
    this.flipbookStatus = this.o.core.flipbookTick?.(now, picture) ?? 0;
    return (this.flipbookStatus & FLIPBOOK_CHANGED) !== 0;
  }

  private resetFlipbooks(): void {
    this.flipbookStatus = 0;
    this.flipbookRecordPending = false;
    this.flipbookPicturePending = false;
  }

  private extensionRedraw(now: number): void {
    const ext = this.ext as ExtensionHost;
    if (!ext.wantsRedraw || this.connApplied === 0 || this.pending !== null)
      return;
    ext.beforeDraw(null, now);
    this.drawCore(this.lastAppliedSeq);
    ext.redraws++;
  }

  /** One draw of the applied state; it closes every missed payload in the store since the last
   * one (one branch when there is none). */
  private drawCore(seq: number): void {
    if (!this.cold.pending) {
      this.o.core.draw(seq);
      this.didDraw(seq);
      return;
    }
    const start = this.o.clock.now();
    this.o.core.draw(seq);
    this.didDraw(seq);
    this.cold.drew(start);
  }

  private takeUploadFallback(seq: number): void {
    const fallback = this.o.core.takeUploadFallback?.();
    if (fallback !== undefined)
      this.fetchTextureFallback(fallback.refused, fallback.replacements, seq);
  }

  private didDraw(seq: number): void {
    this.takeUploadFallback(seq);
    this.drawFences?.add(this.drawSerial);
    this.releaseDrain = this.makeFetcher !== null;
    this.drawSerial++;
    const conn = this.conn;
    if (conn && !conn.drawn) {
      conn.drawn = true;
      if (conn.presentation)
        this.o.onPresentation?.(conn.presentation, conn.sessionId);
    }
    // Before the present observer runs: its callback may read stats(), and the sample's time must
    // be the draw's, not the callback's end.
    this.sampleDamage(this.o.clock.now());
    if (this.echoPending) this.echoPresented(seq);
    this.notifyPresent(seq);
  }

  // ----------------------------------------------------------------------- input echo

  /** The statistics surface opened with a fresh positive run, or closed (0). A change drops the
   * previous run's tags and, on a granted session, sends the run control. At 0 nothing echo
   * related runs per frame or per record. */
  setInputEcho(run: number): void {
    if (run === this.echoRun) return;
    this.echoRun = run;
    this.clearEchoReady();
    this.sendEchoControl(this.o.core.inputEcho?.({ op: "run", run }));
  }

  private clearEchoReady(): void {
    this.echoReady = false;
    this.echoRecord = false;
    this.echoPending = false;
    this.o.onInputEchoReady?.(null, this.echoRun);
  }

  /** A tag for a tap at `tapMs` (default now; this thread's clock), or null without a grant, a
   * ready record or a run. `sendMs` is kept for diagnostics. */
  nextTapEcho(tapMs?: number, sendMs?: number): RenderStreamTapEcho | null {
    if (this.echoRun === 0 || !this.echoReady) return null;
    const answer = this.o.core.inputEcho?.({
      op: "mint",
      tap_us: Math.round((tapMs ?? this.o.clock.now()) * 1000),
      send_us: sendMs === undefined ? null : Math.round(sendMs * 1000),
    });
    const tag = answer?.tag;
    return tag
      ? { stream_id: tag.stream_id, run: tag.run, seq: tag.seq }
      : null;
  }

  /** A tag minted on another thread from the ready record this loop announced
   * (`onInputEchoReady`), with times already on this thread's clock. */
  registerTapEcho(
    run: number,
    seq: number,
    tapMs: number,
    sendMs?: number,
  ): boolean {
    if (this.echoRun === 0 || !this.echoReady) return false;
    const answer = this.o.core.inputEcho?.({
      op: "register",
      run,
      seq,
      tap_us: Math.round(tapMs * 1000),
      send_us: sendMs === undefined ? null : Math.round(sendMs * 1000),
    });
    return answer?.ok === true;
  }

  /** The control a granted session owes the host while a run is active: a core new to the run
   * answers it to `run`, a core that kept the run answers it to `take_control`. */
  private echoSession(): void {
    this.clearEchoReady();
    const core = this.o.core;
    let answer = core.inputEcho?.({ op: "run", run: this.echoRun });
    if (answer && answer.control == null)
      answer = core.inputEcho?.({ op: "take_control" });
    this.sendEchoControl(answer);
  }

  /** Controls go only on a connection whose session arrived (never ahead of the hello). */
  private sendEchoControl(answer: InputEchoAnswer | undefined): void {
    const control = answer?.control;
    if (typeof control === "string" && this.conn?.sessionSeen)
      this.conn.transport?.send(control);
  }

  private echoRecordTaken(conn: Connection): void {
    this.echoRecord = true;
    if (this.echoReady) return;
    if (this.o.core.inputEcho?.({ op: "state" }).ready === true) {
      this.echoReady = true;
      this.o.onInputEchoReady?.(conn.streamId, this.echoRun);
    }
  }

  private echoTransaction(): void {
    this.echoRecord = false;
    if (this.echoRun === 0) return;
    this.echoPending =
      (this.o.core.inputEcho?.({ op: "state" }).pending ?? 0) > 0;
  }

  /** The draw of the state through `seq` presents every tag associated with it or with a
   * transaction folded into it, once; independent of the credit stage. */
  private echoPresented(seq: number): void {
    const core = this.o.core;
    const answer = core.inputEcho?.({
      op: "present",
      through: seq,
      present_us: Math.round(this.o.clock.now() * 1000),
    });
    this.echoPending = (core.inputEcho?.({ op: "state" }).pending ?? 0) > 0;
    const notify = this.o.onInputPresented;
    if (!notify || !answer?.samples) return;
    for (const s of answer.samples) {
      // An earlier callback in this batch may have stopped or replaced the run.
      if (this.echoRun <= 0 || s.run !== this.echoRun) continue;
      try {
        notify(s.run, s.seq, s.tap_us, s.present_us, s.basis, s.send_us);
      } catch {
        /* Observation cannot fail playback. */
      }
    }
  }

  private notifyPresent(seq: number): void {
    if (!this.o.pacingObserver?.onPresent) return;
    try {
      this.o.pacingObserver.onPresent({
        seqs: [...this.undrawn],
        newestSeq: seq,
        tMs: this.o.clock.now(),
      });
    } catch {
      /* Observation cannot fail playback. */
    }
  }

  // ----------------------------------------------------------------------- context loss

  /** Nothing while lost; once restored, refetch any evicted resident payload, then redraw
   * the last applied state with no transaction. Credit resumes with the next transaction. A
   * payload the refetch cannot get is unavailable: what was resident from it leaves residency (the
   * redraw skips its draws, never stale contents) and is re-lowered by a revisit before the redraw,
   * or, with a transaction accepted and not applied (never applied over by an empty one), by that
   * transaction's apply. */
  private stepContext(): void {
    if (this.ctx !== "restoring") return;
    if (this.textureLimitDue) {
      // A restored context can be another GPU's.
      this.textureLimitDue = false;
      const c = this.o.canvas();
      // A session selects under the limit its hello stated, or under a smaller one.
      const stated = this.conn?.sessionSeen
        ? undefined
        : this.conn?.textureLimit;
      if (stated !== undefined && c.maxTextureSide !== undefined)
        c.maxTextureSide = Math.min(stated, c.maxTextureSide);
      this.updateTextureLimit(c);
      if (this.conn?.sessionSeen) this.takeUploadFallback(this.lastAppliedSeq);
    }
    if (this.astcProbeDue) {
      // Before any resident texture is fetched or uploaded again.
      this.astcProbeDue = false;
      if (this.o.core.astcStopped?.() === false && !this.o.probeAstc?.()) {
        this.o.core.stopAstc?.();
        if (this.conn?.sessionSeen)
          this.takeUploadFallback(this.lastAppliedSeq);
      }
    }
    if (!this.conn?.sessionSeen) {
      // Resume executor preparation while waiting for the session. The core
      // will discard stale residency when it adopts the session.
      this.ctx = "ok";
      return;
    }
    const core = this.o.core;
    if (this.restoreWant === null) {
      this.restoreWant = [];
      for (const hash of core.restoreMissing()) {
        // A body already staged for a waiting transaction can restore residency now.
        // The transaction will defer its obsolete needed entry and use that resident body.
        if (this.pending?.bodies.get(hash) === null && core.isStaged(hash)) {
          const err = core.takeStaged(hash);
          if (err !== null) throw refusal(this.lastAppliedSeq, err);
          this.pending.bodies.delete(hash);
          this.cold.inStore(hash);
          this.restoredForPending.add(hash);
          continue;
        }
        if (!this.unavailable.has(hash) && !this.fetcher?.has(hash)) {
          this.restoreWant.push(hash);
          continue;
        }
        // A missing body may also be a demand of a newer texture sharing the hash. The
        // demand fetcher owns its GET (or its final missing result). Re-lower the restored
        // picture while it is absent, and let the existing deferred path draw its arrival.
        const err = core.restoreUnavailable(hash);
        if (err !== null)
          throw new StreamFailure(this.lastAppliedSeq, "receiver-error", err);
        if (
          !this.unavailable.has(hash) &&
          !this.deferred.has(hash) &&
          this.isNamed(hash)
        )
          this.deferred.set(hash, {
            seq: this.pending?.requester.get(hash)?.seq ?? this.lastAppliedSeq,
            kind: this.proofs.has(hash) ? 4 : core.isKtx2?.(hash) ? 3 : 0,
          });
      }
      if (this.restoreWant.length > 0) {
        if (this.makeFetcher === null)
          throw new StreamFailure(
            this.lastAppliedSeq,
            "resource-unavailable",
            `context restore: payload ${this.restoreWant[0]} left the store, and the session has no HTTP fetch`,
          );
        this.restoreFetcher = this.makeFetcher(true);
        this.extendDemand(this.restoreFetcher, this.restoreWant);
      }
    }
    if (this.restoreFetcher !== null) {
      const seq = this.lastAppliedSeq;
      for (const r of this.restoreFetcher.poll().results) {
        if (
          r.error !== "" &&
          r.outcome !== "missing" &&
          r.outcome !== "temporary"
        )
          throw failWith(seq, r.error);
        if (r.stage_error) throw refusal(seq, r.stage_error);
        if (r.transcodeFailure || r.discarded) {
          const error =
            r.transcodeFailure ?? "context restore: transcode discarded";
          this.restoreResults.set(r.hash, {
            ...r,
            error,
            outcome: "temporary",
          });
        } else {
          this.restoreResults.set(r.hash, r);
        }
      }
      if (this.restoreWant.some((h) => !this.restoreResults.has(h))) return;
      for (const h of this.restoreWant) {
        const ktx2 = core.isKtx2?.(h, true) === true;
        const result = this.restoreResults.get(h);
        if (result?.error !== "") {
          const err = core.restoreUnavailable(h);
          if (err !== null) throw new StreamFailure(seq, "receiver-error", err);
          if (!this.isNamed(h)) continue;
          const kind = this.proofs.has(h) ? 4 : ktx2 ? 3 : 0;
          if (this.restoreStale.has(h)) {
            // A new naming gets a fresh demand once the old restore GET has settled.
            this.deferred.set(h, { seq, kind });
            this.fetcher?.extend([h], this.proofs.has(h));
          } else if (result) {
            this.markUnavailable(
              h,
              seq,
              kind,
              result.outcome === "missing" ? "missing" : "temporary",
              result.status,
              result.error,
              true,
            );
          }
          continue;
        }
        // The KTX2 arrival already put its transcode in the store.
        if (!ktx2) {
          const err = core.takeStaged(h);
          if (err !== null)
            throw new StreamFailure(seq, "resource-invalid", err);
        }
        if (this.acceptedUntaken()) this.restoredForPending.add(h);
      }
      this.restoreFetcher = null;
      this.restoreResults.clear();
      this.restoreStale.clear();
    }
    // The first apply and draw will use the recovered textures.
    if (this.connApplied === 0) {
      this.restoreWant = null;
      this.ctx = "ok";
      return;
    }
    // Nothing accepted and unapplied: re-lower what drew a texture that left residency (its
    // payload unavailable, its ASTC pending or rejected). The core declines when none did. With a
    // run due, that run re-lowers them.
    if (
      this.pending === null &&
      this.queue.length === 0 &&
      this.applyDue === null
    )
      core.revisit(this.lastAppliedSeq);
    // Not while a transaction accepted since waits (for its payloads, or queued through the
    // loss): the due run is its run (the redraw then shows the last run's state, and the
    // transactions due wait for it).
    if (!this.acceptedUntaken()) this.flushApply();
    const redrawAt = this.o.clock.now();
    if (this.o.clientTweens && !this.acceptedUntaken())
      core.tweenTick?.(redrawAt, true);
    if (
      this.o.clientFlipbooks &&
      this.flipbookPictureDue() &&
      !this.acceptedUntaken()
    )
      this.tickFlipbooks(redrawAt, true);
    if (core.redraw(this.lastAppliedSeq) === "lost") {
      this.ctx = "lost";
      this.restoreWant = null;
      return;
    }
    this.didDraw(this.lastAppliedSeq);
    if (this.cold.pending) this.cold.drew(redrawAt);
    this.restoreWant = null;
    this.ctx = "ok";
    // The redraw drew the newest applied state, so every apply waiting for a draw is in it
    // (unless its run is still due: those wait for the draw after it).
    if (this.applyDue === null) {
      this.drawnSeq = this.lastAppliedSeq;
      this.ackUndrawnSubmitted(this.o.clock.now());
    }
  }
}

function refusal(seq: number, err: string): StreamFailure {
  return new StreamFailure(
    seq,
    err.startsWith("resource-hash")
      ? "resource-hash-mismatch"
      : "resource-invalid",
    err,
  );
}

// createRenderStreamClient: one canvas, one live stream, one wasm
// instance, released by `dispose()`.

import type { GswRs } from "./abi";
import { probeAstc } from "./astc-probe";
import {
  type CoreDamageLimits,
  checkBackingScale,
  checkDamageLimits,
  type RenderStreamBackingInfo,
  type RenderStreamDamageLimits,
  StreamFailure,
  sameDamageLimits,
  WasmStreamCore,
} from "./core";
import {
  type RenderStreamEndpoint,
  type RenderStreamProtocol,
  rigid3dEndpoint,
  sameEndpoint,
  validateEndpoint,
} from "./endpoint";
import {
  ExtensionHost,
  IDENTITY,
  type ItemQuery,
  mergeWants,
  type Point,
  type Rect,
  type RenderStreamExtension,
} from "./extensions";
import {
  frameCapLimits,
  type RenderStreamFrameCap,
  type RenderStreamFrameCapBounds,
} from "./frame-cap";
import { type HeldFrame, readHeldFrame } from "./held-frame";
import {
  CLIENT_INBOUND_BYTES,
  CLIENT_LIVE_CODING,
  clientTextureEncodings,
  coreStartOptions,
  gpuFormatsOf,
  type LoadingPreviewRequest,
  loadingPreviewRequest,
  maxTextureSideOf,
  textureVariantPolicy,
  withoutAstc,
} from "./hello";
import type { HintEntry } from "./hints";
import { LatProbe, latProbeEnabled } from "./lat-probe";
import {
  CORE_LOAD_TIMEOUT_MS,
  CoreLoadError,
  loadCore,
  type RenderStreamCore,
} from "./loader";
import {
  type ApplyOn,
  type CreditStage,
  type HelloCanvas,
  type InputPresentedCallback,
  type LoopClock,
  type PacingObserver,
  type RenderStreamStats,
  type RenderStreamStatus,
  type RenderStreamTapEcho,
  StreamLoop,
} from "./loop";
import { BIND_MOVEMENT, MovementReceiver } from "./movement";
import { checkPacing, type RenderStreamPacing, resolvePacing } from "./pacing";
import {
  checkPictureTurn,
  clientToPresentation,
  type PictureTurn,
  presentationToClient,
  readLayout,
  readPictureCssSize,
} from "./pointer";
import {
  coreItemQuery,
  POINTER_TARGET_SOURCE,
  type WorkerPointerTargetSource,
} from "./pointer-targets";
import { scheduleTranspilerWarmup } from "./programs";
import {
  createRecorder,
  type RecorderOptions,
  type Recording,
  type RenderStreamRecorder,
} from "./recorder";
import { ResourceMemory } from "./resource-memory";
import {
  startTextureTranscoder,
  type TextureTranscoderOptions,
} from "./texture-transcoder";
import {
  carrierTransport,
  type RenderStreamCarrier,
  type RenderStreamTransportFactory,
} from "./transport";

// Match canvas_items/gl.rs CONTEXT_ATTRIBUTES: the first getContext fixes these,
// even when the session has not created the executor yet. RGBA8 blits require a
// single-sampled default framebuffer.
export const CONTEXT_ATTRIBUTES: WebGLContextAttributes = {
  alpha: true,
  antialias: false,
  depth: false,
  stencil: false,
  premultipliedAlpha: true,
  preserveDrawingBuffer: false,
  desynchronized: false,
};

/** @internal Match the scoped client and the worker capability probe. An opaque low-latency
 * request is honoured only without `transparentClear`, whose underlay needs canvas alpha. */
export function webglContextAttributes(
  lowLatencyCanvas: boolean | undefined,
  request?: LowLatencyContextRequest,
  transparentClear?: boolean,
): WebGLContextAttributes {
  if (!lowLatencyCanvas) return CONTEXT_ATTRIBUTES;
  return request?.alpha === false && !transparentClear
    ? { ...CONTEXT_ATTRIBUTES, desynchronized: true, alpha: false }
    : { ...CONTEXT_ATTRIBUTES, desynchronized: true };
}

/** A different drawing buffer behind the low-latency canvas. A single-buffered canvas is scanned
 * out while the GPU writes it, and the buffer the browser picks decides whether that shows as a
 * clean tear or as corrupt tiles on some displays; another format can avoid the corrupt tiles. */
export interface LowLatencyContextRequest {
  /** `false` asks for an opaque canvas. Refused while `transparentClear` is on. */
  alpha?: boolean;
  /** Ask for this drawing-buffer format through WebGL2 `drawingBufferStorage`. */
  drawingBuffer?: "rgba8" | "srgb8a8" | "rgba16f";
}

const DRAWING_BUFFER_FORMATS = {
  rgba8: 0x8058,
  srgb8a8: 0x8c43,
  rgba16f: 0x881a,
} as const;

function drawingBufferFormatName(format: unknown): string | null {
  if (typeof format !== "number") return null;
  for (const [name, value] of Object.entries(DRAWING_BUFFER_FORMATS))
    if (value === format) return name;
  return `0x${format.toString(16)}`;
}

type DrawingBufferGl = WebGL2RenderingContext & {
  drawingBufferStorage?: (
    format: number,
    width: number,
    height: number,
  ) => void;
  drawingBufferFormat?: number;
};

/** Ask `gl` for the requested drawing buffer; returns why it was not applied, or null. */
function applyDrawingBuffer(
  gl: WebGL2RenderingContext,
  drawingBuffer: NonNullable<LowLatencyContextRequest["drawingBuffer"]>,
): string | null {
  const dgl = gl as DrawingBufferGl;
  if (typeof dgl.drawingBufferStorage !== "function")
    return "drawingBufferStorage unsupported";
  if (
    drawingBuffer === "rgba16f" &&
    gl.getExtension("EXT_color_buffer_half_float") === null &&
    gl.getExtension("EXT_color_buffer_float") === null
  )
    return "rgba16f needs EXT_color_buffer_half_float or EXT_color_buffer_float";
  const format = DRAWING_BUFFER_FORMATS[drawingBuffer];
  try {
    dgl.drawingBufferStorage(
      format,
      gl.drawingBufferWidth,
      gl.drawingBufferHeight,
    );
  } catch (e) {
    return `drawingBufferStorage threw: ${String(e)}`;
  }
  const error = gl.getError();
  if (error !== gl.NO_ERROR)
    return `drawingBufferStorage error 0x${error.toString(16)}`;
  return dgl.drawingBufferFormat === format
    ? null
    : `drawingBufferStorage left ${drawingBufferFormatName(dgl.drawingBufferFormat)}`;
}

export interface RenderStreamClientOptions {
  canvas: HTMLCanvasElement;
  /** Request a desynchronized WebGL2 context (Chrome's low-latency canvas) at the canvas's
   * first getContext. Fixed for the canvas's lifetime. Default false. */
  lowLatencyCanvas?: boolean;
  /** Gate draws on GPU fences when the low-latency canvas is granted. Default false. */
  lowLatencyGate?: boolean;
  /** Request another drawing buffer for the low-latency canvas. Fixed for the canvas's lifetime and
   * ignored without `lowLatencyCanvas`; `stats().lowLatencyContext` reports what was granted. */
  lowLatencyContext?: LowLatencyContextRequest;
  /** Measure GPU fence lag on a normal WebGL2 canvas. Default false. */
  measureGpuLag?: boolean;
  core: RenderStreamCore;
  endpoint: RenderStreamEndpoint;
  /** @internal Hold the first accepted sequence at or above this value. */
  holdAtSeq?: number;
  /** @internal Keep a copy of the final drawn frame once a bounded stream ends. */
  snapshotOnEnd?: boolean;
  /** @internal Receive a one-shot readback for holdAtSeq or snapshotOnEnd. */
  onHeldFrame?: (frame: HeldFrame) => void;
  /** Default: the `carrier` below. An explicit factory overrides it. */
  transport?: RenderStreamTransportFactory;
  /** Which live carrier to use. `auto` (default): WebTransport when the descriptor has
   * `webTransport`, `globalThis.WebTransport` exists and the page is a secure context, else
   * WebSocket + fetch. `auto` also uses WebSocket on Android (`userAgentData.platform` or the UA
   * string), without loading the WebTransport chunk, because WebTransport delivers fewer frames
   * than WebSocket on throttled Android devices and gives the mirror no benefit yet; an explicit
   * `webtransport` still uses it on Android; a WebTransport attempt that fails before `open` is retried over WebSocket
   * and the client then stays on WebSocket. `websocket`: always WebSocket. `webtransport`: never
   * falls back (a failure is `live-connect-failed`). */
  carrier?: RenderStreamCarrier;
  /** Fetch WebSocket resources in a dedicated worker (default true). False keeps HTTP reads
   * on the main thread. Ignored by WebTransport and custom transport factories. */
  fetchInWorker?: boolean;
  /** Reject redirects on resource GETs in both built-in HTTP paths. */
  rejectResourceRedirects?: boolean;
  /** Ignore all shader source, including library and warm cache entries. */
  shaderMode?: "parametersOnly";
  /** Experimental: receive the rigid3d version 3 world. Needs a core built with `--world3d` and
   * the fixed profile that `rigid3dOptions` of `@scenewire/render-stream-client/world3d` fills in. */
  rigid3d?: 3;
  /** Offer UASTC texture variants once the KTX2 transcoder worker is ready. If startup
   * fails or exceeds coreLoadTimeoutMs, connect with the default texture offer. */
  textureTranscoder?: TextureTranscoderOptions;
  /** Offer ASTC textures encoded by the host when the canvas's context can upload them. They
   * need no transcoder worker. Default true. */
  directAstc?: boolean;
  /** Product modules, composed in this order. Default `[]` omits the `item_meta` hello key.
   * An extension can use `wants` to request item metadata such as `instance_id` and `mouse_filter`.
   * The host's `GRC_ITEM_META` policy grants the requested fields it permits. */
  extensions?: readonly RenderStreamExtension[];
  /** Request a credit window of 1 through 8 in the hello. Default 8. The host grants the window
   * for the connection's lifetime. An explicit value excludes `pacing` and prevents `setPacing`. */
  creditWindow?: 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8;
  /** Resolve both credit knobs for each connection. `fidelity` requests `applied` with a window
   * of 8, the defaults. `balanced` starts with `submitted` and a window of 3. It quietly
   * reconnects with fidelity settings if more than half of the last 32 eligible credit cycles
   * were starved, regardless of the grant.
   * Samples begin after the first drawn frame and exclude cycles overlapping payload work.
   * `saver` presents at a display divisor with headroom, using fidelity credit.
   * Fallback survives reconnects until `setPacing` or a different endpoint resets it. Omitted:
   * preserve the existing credit-knob behaviour. Mutually exclusive with either explicit knob;
   * invalid values or combinations throw `TypeError`. Change at runtime with `setPacing`. */
  pacing?: RenderStreamPacing;
  /** @internal Observe pacing without controlling presentation or credit. */
  pacingObserver?: PacingObserver;
  /** The hello's credit stage, the ack the host's credit waits on; default `applied`.
   * `submitted` returns credit at a draw for every transaction folded into it. Mutually
   * exclusive with `pacing`; an explicit value also prevents `setPacing`. Fixed per connection. */
  creditStage?: CreditStage;
  /** Where a ready transaction is applied (acked `applied`): the next frame callback (`frame`) or
   * its own `onmessage` while frames run (`message`, the default). Either way the renderer's
   * apply work runs once per drawn frame, in the frame callback, for every transaction since. */
  applyOn?: ApplyOn;
  /** The longest, in ms, a transaction waits for the resources it needs; default 0. Past it,
   * the transaction applies without textures, meshes and shader code still loading: dependent
   * drawing is omitted (no older picture in its place), and everything else draws. Late arrivals
   * redraw with or without a new transaction. 0 (the default) never waits, as a web page loads its
   * images; a small value draws a payload that arrives within it with its transaction; `Infinity`
   * waits for every resource (frames hold meanwhile). */
  resourceHoldMs?: number;
  /** When set, the client records the decoded messages since the last full and the fetched
   * payloads, exported by `RenderStreamClient.recording()`. Absent: the pure client (no ring, no
   * copies). */
  recorder?: RecorderOptions;
  /** Resource files kept, after their content was checked, for the receiver that replaces this
   * one: make one `ResourceMemory` and give it to each in turn. A file it holds is not requested.
   * For the main thread receiver only. Absent: nothing is kept. */
  resourceMemory?: ResourceMemory;
  /** The deadline of the whole core load (build.json to the glue's init), in ms; default 30000.
   * A load that has not finished is `failed` `core-load-failed`, detail `timeout after <ms> ms in
   * <steps>` (the steps still pending: `build fetch`, `wasm fetch`, `wasm hash`, `wasm compile`,
   * `glue import`, `core init`), and nothing of it runs on. The connect deadline starts only once
   * the core is up. */
  coreLoadTimeoutMs?: number;
  /** Enable the client hint table exposed by `hints()`, hint statistics, and idle prefetch.
   * The host's `GRC_RESOURCE_HINTS` setting controls whether it sends hints. The subprotocol
   * offer is always `render-stream.24`. Default false. Cores without hint selection use only
   * the table. "integrator" prefetches only integrator hints, after the first applied
   * picture on each connection. */
  resourceHints?: boolean | "integrator";
  /** Play announced Godot tweens locally, including material parameters. Approximate parity.
   * Default false. */
  clientTweens?: boolean;
  /** Play announced texture flip-books locally. Default false. */
  clientFlipbooks?: boolean;
  /** Pending named texture payloads draw white by default. "none" omits affected draws until
   * their payload arrives. "preview" draws loading previews when available, otherwise omits
   * the draw. Unset and freed texture fallbacks keep drawing. */
  loadingPlaceholder?: "white" | "none" | "preview";
  /** Preview maximum sides in pixels for "preview" mode. Defaults to page 64 and region 32.
   * Region 0 requests page previews only. Previews draw with linear filtering. */
  loadingPreview?: Partial<LoadingPreviewRequest>;
  /** Hint GETs at once (default 2). At most 3, reserving a slot for demand; 0 disables prefetch. */
  prefetchMaxInFlight?: number;
  /** Per-connection hint payload byte budget, completed plus in flight (default 64 MiB). */
  prefetchBudgetBytes?: number;
  /** Draw the host's non-root viewports (render-stream.md "Non-root viewports": a `SubViewport`'s own picture
   * shown through a `ViewportTexture`, a `SubViewportContainer`, an embedded window). Default
   * true. `false` builds no surface pass: the viewport table is still applied, every viewport
   * texture draws transparent, and `stats().surfacesSkipped` counts the surfaces the frame reached
   * and did not build. You can set this option when creating a client against a running host. */
  viewports?: boolean;
  /** Clear the stream canvas to transparent so the page can show an underlay. Default false:
   * use the host's clear colour. Applies to the root canvas only; viewport surfaces keep their
   * host clears. Uses the executor's alpha-enabled, premultiplied WebGL context. */
  transparentClear?: boolean;
  /** The idle frame cap, for battery and heat over long sessions on a GPU-bound device; change it
   * at runtime with `setFrameCap`. `off` (the default): every frame callback presents, and nothing
   * is measured. `automatic`: once nobody has interacted for `FRAME_CAP_QUIET_MS` and the stream
   * shows only ambient motion (sub-pixel drift, an idle skeleton, continuous particles, a
   * time-driven shader, a slow fade), the client presents every other frame callback (30 fps on a
   * 60 Hz panel), and the first frame callback after an input or a real change presents again. A
   * real change is anything added, removed, reordered, shown or hidden, any content, material or
   * resource change (an emitter restarted or reconfigured included), or motion or a colour step
   * past `frameCapBounds`. Input is a pointer, touch, key or wheel event anywhere in the canvas's
   * document, or `wake()`. Transactions are still applied and acked as they arrive,
   * so the host's rate is unchanged (with `creditStage: "submitted"` and credit window 1, the host
   * is paced by the presented frames, as it always is at that stage). A core built without the
   * motion measure never engages the cap. Under saver, an engaged cap skips every other saver
   * slot; `off` leaves saver pacing unchanged. */
  frameCap?: RenderStreamFrameCap;
  /** Warm GPU particles once to a representative frame and hold them. Default false.
   * CPU particles stay live. Frozen one-shots retire on the next apply/present after their
   * burst window; no timer forces a redraw. Change at runtime with `setStaticParticles`. */
  staticParticles?: boolean;
  /** Pin material TIME to the first carried shader time after enabling. Default false.
   * Particle simulation keeps its carried clock. Change with `setStaticShaders`. */
  staticShaders?: boolean;
  /** Hold the host-marked decorative background. Name this option (even false) to
   * request its group at connection time and enable runtime switching. Defaults to off. */
  staticBackground?: boolean;
  /** Texture-slot batching: true = bit 1; false = 0; or a u32 mask.
   * Omitted: retain the executor default (currently off). */
  drawBatching?: boolean | number;
  /** Retain unchanged canvas frames. Defaults to false. */
  damageRedraw?: boolean;
  /** QA: override the damage planner's partial-plan limits while `damageRedraw` (or a damage
   * policy) is on. Omitted fields keep the preset's values; omitted or null keeps the presets
   * exactly. Change with `setDamageLimits`. */
  damageLimits?: RenderStreamDamageLimits | null;
  /** Use the cover walk's depth tiles. Defaults to true; switch per scene with `setCoverTiles`. */
  coverTiles?: boolean;
  /** Fraction of presentation pixels used for the canvas backing, in (0, 1]. Defaults to 1. */
  backingScale?: number;
  /** How much motion per transaction still counts as ambient under `frameCap` (each field
   * optional, defaults: scene content `IDLE_MOTION_MAX_PX` 1 px and `IDLE_COLOR_STEP_MAX` 8/255,
   * animation content `IDLE_ANIMATION_MAX_PX` 128 px and `IDLE_ANIMATION_COLOR_STEP_MAX`
   * unbounded). Change them at runtime with `setFrameCap(mode, bounds)`. */
  frameCapBounds?: RenderStreamFrameCapBounds;
  onStatus?: (s: RenderStreamStatus) => void;
  /** The first drawn frame for a changed presentation size or session ID. Size is in host pixels. */
  onPresentation?: (presentation: [number, number], sessionId: string) => void;
  /** Input echo (render-stream.md "Input echo"), while `setInputEcho` has a positive run: once
   * per tag from `nextTapEcho`, at the first draw showing the tap's effect. Times are
   * microseconds on this page's `performance.now()` clock (a worker receiver's are translated);
   * `basis` is `presented` for a verified delivery, else `estimate`. */
  onInputPresented?: InputPresentedCallback;
}

/** A point in the game's input space (the host window's px) and the item drawn there. */
export interface GamePoint {
  readonly point: Point;
  /** The topmost drawn item at the point (a card's child, say: `query.parent` climbs); null on
   * bare clear colour. */
  readonly item: number | null;
  /** The point as it is drawn (presentation space), before the inverse of the override. */
  readonly drawn: Point;
}

export interface RenderStreamClient {
  /** Loads the core (once, under `coreLoadTimeoutMs`) and connects; again after `failed` or
   * `ended` (a failed load is retried). */
  connect(): void;
  /** A changed descriptor reconnects with it (an idle, failed or ended client keeps it for the
   * next `connect`). Throws `RenderStreamEndpointError` for an invalid one.
   * A change in effective protocol rebuilds the core at the next connection. */
  setEndpoint(e: RenderStreamEndpoint): void;
  /** Select a preset and reset balanced's fallback. If the resolved hello changes while connecting
   * or streaming, quietly reconnect (no `connecting` status), retaining the core and payload
   * store. The new connection emits `streaming` at its session and first draw as usual.
   * Otherwise keep it for the next connection; the same preset and hello are a no-op unless
   * resetting a fallback. Throws `TypeError` for an invalid preset or if either credit knob
   * was explicit at creation. No-op after dispose. Always present on a created client;
   * optional so consumer test doubles need not implement it. */
  setPacing?(pacing: RenderStreamPacing): void;
  stats(): Readonly<RenderStreamStats>;
  /** The page point `(clientX, clientY)` (an event's, CSS px) as a presentation-space
   * point (the host window's px), or null where the picture is not: a letterbox bar, outside the
   * canvas's box, or no session yet. Reads the canvas's layout on demand. */
  cssToPresentation(clientX: number, clientY: number): Point | null;
  /** A presentation-space rect (an item's `query.rect`, say) in page px, for a DOM overlay
   * anchored to it. Canvas-local: subtract `canvas.getBoundingClientRect()`. */
  presentationToCss(r: Rect): Rect;
  /** A presentation-space point as the game sees it: the topmost drawn item under it, and
   * the point through the inverse of that item's effective override (so a tap on a raised card
   * is where the game has the card). With no item under it the point is unchanged and `item` is
   * null. Returns null while the active session awaits its first draw. */
  toGame(x: number, y: number): GamePoint | null;
  /** `cssToPresentation` then `toGame`, returning null on a letterbox bar or before a draw. */
  clientToGame(clientX: number, clientY: number): GamePoint | null;
  /** Stops the frame loop, closes the connection (1000), aborts a core load and in-flight GETs,
   * frees every wasm-bindgen object, loses the WebGL context and drops the instance. Idempotent. */
  dispose(): void;
  /** The recording so far (null when the client was built without `recorder`). */
  recording(): Recording | null;
  /** The resource hints in effect on the current connection, in prefetch order (ascending
   * `priority`, then arrival): a frozen array, the same one until the table changes. Empty
   * without `resourceHints`. */
  hints(): readonly HintEntry[];
  /** The idle frame cap from now on (`frameCap`), and with `bounds` its bounds
   * (`frameCapBounds`: over the defaults, not over the previous bounds; omitted, they stay).
   * Switching counts as an interaction: an `automatic` cap engages only after a quiet period. A
   * client `createRenderStreamClient` returns always has it; it is optional so that a consumer's
   * test double need not. */
  setFrameCap?(
    mode: RenderStreamFrameCap,
    bounds?: RenderStreamFrameCapBounds,
  ): void;
  /** An input the canvas's document does not see (a consumer's own input layer, a gamepad, a
   * second device): an engaged frame cap presents from the next frame callback, and the quiet
   * period starts over. Cheap enough to call on every input event; nothing under `off`. Always
   * there on a created client (optional as `setFrameCap`). */
  wake?(): void;
  /** With the GPU draw gate enabled, call for each local input sent to the host to let
   * presentation through the gate for 300 ms after the latest call. */
  noteLocalInput?(): void;
  /** Toggle the GPU draw gate without reconnecting or changing the canvas context. */
  setLowLatencyGate?(on: boolean): void;
  /** Warm and hold GPU emitters, or restart them in live mode. Always present on created clients;
   * optional so existing consumer test doubles remain compatible. */
  setStaticParticles?(on: boolean): void;
  /** Switch the material TIME pin at runtime. */
  setStaticShaders?(on: boolean): void;
  /** Switch the background hold when staticBackground was supplied at creation. */
  setStaticBackground?(on: boolean): void;
  setDrawBatching?(value: boolean | number): void;
  setDamageRedraw?(on: boolean): void;
  /** QA: replace the damage limits override (null or `{}` clears it); a change redraws the next
   * frame in full. */
  setDamageLimits?(limits: RenderStreamDamageLimits | null): void;
  /** Switch depth tiles per scene without changing pixels. */
  setCoverTiles?(on: boolean): void;
  /** Change the canvas backing scale in (0, 1]; a rare settings change costing one full redraw. */
  setBackingScale?(scale: number): void;
  /** Declare the page's clockwise CSS quarter turns (default 0) for pointer mapping, overlay
   * rectangles and the next hello's CSS size. Can be set before connect or at runtime.
   * Throws TypeError for any value other than 0, 1, 2 or 3. */
  setPictureTurn?(quarterTurns: PictureTurn): void;
  /** Input echo: a fresh positive run when a statistics surface opens, 0 when it closes. On a
   * granted session the run control is sent (again for each new session while the run is
   * active); at 0 no echo work runs. Always present on created clients. */
  setInputEcho?(run: number): void;
  /** Input echo: a tag `{stream_id, run, seq}` for a tap at `tapMs` (default now), on this page's
   * `performance.now()` clock, minted synchronously; `sendMs` is kept for diagnostics. null
   * without a grant, before the host's ready record, or at run 0. */
  nextTapEcho?(tapMs?: number, sendMs?: number): RenderStreamTapEcho | null;
  getBackingScale?(): RenderStreamBackingInfo | null;
}

/** The events that count as input for the frame cap, listened to on the canvas's document. */
export const WAKE_EVENTS = [
  "pointerdown",
  "pointermove",
  "pointerup",
  "touchstart",
  "touchmove",
  "keydown",
  "keyup",
  "wheel",
] as const;
export const WAKE_LISTEN: AddEventListenerOptions = {
  capture: true,
  passive: true,
};

/** @internal The loop clock uses the browser APIs of its current scope. */
export const pageClock: LoopClock = {
  now: () => performance.now(),
  requestFrame: (cb) => globalThis.requestAnimationFrame(cb),
  cancelFrame: (id) => globalThis.cancelAnimationFrame(id),
  setTimeout: (cb, ms) => Number(globalThis.setTimeout(cb, ms)),
  clearTimeout: (id) => globalThis.clearTimeout(id),
};

/** @internal CSS dimensions and DPR supplied by the owner of a transferred canvas. */
export type Layout = Pick<HelloCanvas, "css" | "dprMilli">;

type ClientScope =
  | {
      canvas: HTMLCanvasElement;
      layout?: undefined;
      clock: LoopClock;
      document?: undefined;
      onHintsChanged?: undefined;
      onSession?: undefined;
      onInputEchoReady?: undefined;
    }
  | {
      canvas: OffscreenCanvas;
      layout(): Layout;
      clock: LoopClock;
      document: null;
      latProbe: LatProbe | null;
      onHintsChanged?(): void;
      onSession?(keepStreaming: boolean): void;
      onInputEchoReady?(streamId: string | null, run: number): void;
      takeLoadedCore?(): Awaited<ReturnType<typeof loadCore>> | undefined;
    };

type ClientOptions = Omit<RenderStreamClientOptions, "canvas">;

export function drawBatchingMask(value: boolean | number): number {
  if (typeof value === "boolean") return value ? 1 : 0;
  if (
    typeof value !== "number" ||
    !Number.isInteger(value) ||
    value < 0 ||
    value > 0xffff_ffff
  )
    throw new TypeError(
      "render-stream client: drawBatching must be a boolean or u32 mask",
    );
  return value;
}

export function createRenderStreamClient(
  options: RenderStreamClientOptions,
): RenderStreamClient {
  return createScopedClient(options, {
    get canvas() {
      return options.canvas;
    },
    clock: pageClock,
  });
}

/** @internal Share validation and construction with the offscreen entry point. */
export function createScopedClient(
  options: ClientOptions,
  scope: ClientScope,
): Client {
  const { endpoint, coreLoadTimeoutMs, ext } = validateClientOptions(options);
  // Absent the option there is no recorder (and no per-message copy); present, one ring.
  const recorder = options.recorder ? createRecorder(options.recorder) : null;
  return new Client(options, scope, endpoint, coreLoadTimeoutMs, ext, recorder);
}

/** @internal Check options on the owning thread before constructing the receiver. */
export function validateClientOptions(options: ClientOptions) {
  const hold = options.holdAtSeq;
  if (hold !== undefined && (!Number.isSafeInteger(hold) || hold < 1))
    throw new TypeError(
      "render-stream client: holdAtSeq must be a positive safe integer",
    );
  const carrier = options.carrier ?? "auto";
  if (
    carrier !== "auto" &&
    carrier !== "websocket" &&
    carrier !== "webtransport"
  )
    throw new TypeError(
      'render-stream client: carrier must be "auto", "websocket" or "webtransport"',
    );
  if (options.pacing !== undefined) {
    checkPacing(options.pacing);
    if (options.creditWindow !== undefined || options.creditStage !== undefined)
      throw new TypeError(
        "render-stream client: pacing owns creditWindow and creditStage",
      );
  }
  const endpoint = clientEndpoint(options, options.endpoint);
  const creditWindow = options.creditWindow ?? 8;
  if (!Number.isInteger(creditWindow) || creditWindow < 1 || creditWindow > 8)
    throw new TypeError("render-stream client: creditWindow must be in 1..8");
  const coreLoadTimeoutMs = options.coreLoadTimeoutMs ?? CORE_LOAD_TIMEOUT_MS;
  // setTimeout fires at once past 2^31 - 1 ms.
  if (
    !(Number.isFinite(coreLoadTimeoutMs) && coreLoadTimeoutMs > 0) ||
    coreLoadTimeoutMs > 0x7fffffff
  )
    throw new TypeError(
      "render-stream client: coreLoadTimeoutMs must be a positive number of ms (at most 2^31 - 1)",
    );
  const exts = options.extensions ?? [];
  if (
    exts.some((e) => e instanceof MovementReceiver) &&
    (exts.length !== 1 || options.clientTweens)
  )
    throw new TypeError(
      "render-stream client: retained movement requires one writer and host poses",
    );
  const ids = new Set<string>();
  for (const e of exts) {
    if (typeof e?.id !== "string" || e.id === "" || ids.has(e.id))
      throw new TypeError(
        "render-stream client: every extension needs a unique, non-empty id",
      );
    ids.add(e.id);
  }
  const ext =
    exts.length > 0
      ? new ExtensionHost(exts, options.staticBackground !== undefined)
      : null;
  if (
    options.resourceMemory !== undefined &&
    !(options.resourceMemory instanceof ResourceMemory)
  )
    throw new TypeError(
      "render-stream client: resourceMemory must be a ResourceMemory",
    );
  // The core refuses the other conflicts by name when it starts.
  if (
    options.rigid3d !== undefined &&
    (options.rigid3d !== 3 ||
      options.creditWindow !== 1 ||
      options.creditStage !== "submitted" ||
      (options.resourceHoldMs ?? 0) !== 0 ||
      options.shaderMode !== "parametersOnly" ||
      options.rejectResourceRedirects !== true ||
      options.carrier !== "websocket" ||
      options.directAstc !== false ||
      (options.backingScale ?? 1) !== 1 ||
      options.staticBackground !== undefined ||
      ext?.request)
  )
    throw new TypeError(
      "render-stream client: rigid3d needs the options of rigid3dOptions() and extensions without wants",
    );
  const resourceHints = options.resourceHints;
  if (
    resourceHints !== undefined &&
    typeof resourceHints !== "boolean" &&
    resourceHints !== "integrator"
  )
    throw new TypeError(
      'render-stream client: resourceHints must be a boolean or "integrator"',
    );
  for (const key of ["prefetchMaxInFlight", "prefetchBudgetBytes"] as const) {
    const value = options[key];
    if (value !== undefined && (!Number.isSafeInteger(value) || value < 0))
      throw new TypeError(
        `render-stream client: ${key} must be a non-negative safe integer`,
      );
  }
  if (
    options.loadingPlaceholder !== undefined &&
    options.loadingPlaceholder !== "white" &&
    options.loadingPlaceholder !== "none" &&
    options.loadingPlaceholder !== "preview"
  )
    throw new TypeError(
      'render-stream client: loadingPlaceholder must be "white", "none" or "preview"',
    );
  loadingPreviewRequest(options.loadingPlaceholder, options.loadingPreview);
  checkBooleanSetting("lowLatencyGate", options.lowLatencyGate ?? false);
  checkLowLatencyContext(options.lowLatencyContext);
  checkBooleanSetting("measureGpuLag", options.measureGpuLag ?? false);
  checkBooleanSetting(
    "rejectResourceRedirects",
    options.rejectResourceRedirects ?? false,
  );
  if (
    options.shaderMode !== undefined &&
    options.shaderMode !== "parametersOnly"
  )
    throw new TypeError("render-stream client: invalid shaderMode");
  checkBooleanSetting("clientFlipbooks", options.clientFlipbooks ?? false);
  if (typeof (options.clientTweens ?? false) !== "boolean")
    throw new TypeError("render-stream client: clientTweens must be a boolean");
  if (typeof (options.viewports ?? true) !== "boolean")
    throw new TypeError("render-stream client: viewports must be a boolean");
  if (typeof (options.transparentClear ?? false) !== "boolean")
    throw new TypeError(
      "render-stream client: transparentClear must be a boolean",
    );
  if (options.drawBatching !== undefined)
    drawBatchingMask(options.drawBatching);
  if (typeof (options.staticShaders ?? false) !== "boolean")
    throw new TypeError(
      "render-stream client: staticShaders must be a boolean",
    );
  if (typeof (options.damageRedraw ?? false) !== "boolean")
    throw new TypeError("render-stream client: damageRedraw must be a boolean");
  if (options.staticBackground !== undefined)
    checkBooleanSetting("staticBackground", options.staticBackground);
  checkDamageLimits(options.damageLimits);
  if (typeof (options.staticParticles ?? false) !== "boolean")
    throw new TypeError(
      "render-stream client: staticParticles must be a boolean",
    );
  if (options.backingScale !== undefined)
    checkBackingScale(options.backingScale);
  if (typeof (options.coverTiles ?? true) !== "boolean")
    throw new TypeError("render-stream client: coverTiles must be a boolean");
  checkFrameCap(options.frameCap ?? "off", options.frameCapBounds);
  return { endpoint, coreLoadTimeoutMs, ext };
}

export function checkFrameCap(
  mode: unknown,
  bounds?: RenderStreamFrameCapBounds,
): asserts mode is RenderStreamFrameCap {
  if (mode !== "off" && mode !== "automatic")
    throw new TypeError(
      'render-stream client: frameCap must be "off" or "automatic"',
    );
  if (bounds !== undefined) frameCapLimits(bounds);
}

export function checkPacingSetter(
  pacing: RenderStreamPacing,
  options: Pick<ClientOptions, "creditWindow" | "creditStage">,
): void {
  checkPacing(pacing);
  if (options.creditWindow !== undefined || options.creditStage !== undefined)
    throw new TypeError(
      "render-stream client: setPacing conflicts with explicit credit knobs",
    );
}

export function checkBooleanSetting(key: string, value: unknown): void {
  if (typeof value !== "boolean")
    throw new TypeError(`render-stream client: ${key} must be a boolean`);
}

/** @internal Settings that the rigid3d profile fixes, refused at run time too. */
export function checkRigid3dSetting(
  options: Pick<ClientOptions, "rigid3d">,
  key: string,
  changed: boolean,
): void {
  if (options.rigid3d && changed)
    throw new TypeError(`render-stream client: rigid3d excludes ${key}`);
}

function clientEndpoint(
  options: ClientOptions,
  endpoint: RenderStreamEndpoint,
): RenderStreamEndpoint {
  const valid = validateEndpoint(endpoint);
  return options.rigid3d ? rigid3dEndpoint(valid) : valid;
}

export function validateClientEndpoint(
  options: ClientOptions,
  endpoint: RenderStreamEndpoint,
): RenderStreamEndpoint {
  const next = clientEndpoint(options, endpoint);
  loadingPreviewRequest(options.loadingPlaceholder, options.loadingPreview);
  if (options.creditWindow !== undefined && options.creditWindow > 8)
    throw new TypeError(
      "render-stream client: creditWindow exceeds endpoint protocol range",
    );
  return next;
}

function checkLowLatencyContext(
  request: LowLatencyContextRequest | undefined,
): void {
  if (request === undefined) return;
  if (typeof request !== "object" || request === null)
    throw new TypeError(
      "render-stream client: lowLatencyContext must be an object",
    );
  if (request.alpha !== undefined && typeof request.alpha !== "boolean")
    throw new TypeError(
      "render-stream client: lowLatencyContext.alpha must be a boolean",
    );
  if (
    request.drawingBuffer !== undefined &&
    !Object.hasOwn(DRAWING_BUFFER_FORMATS, request.drawingBuffer)
  )
    throw new TypeError(
      'render-stream client: lowLatencyContext.drawingBuffer must be "rgba8", "srgb8a8" or "rgba16f"',
    );
}

export const NO_HINTS: readonly HintEntry[] = Object.freeze([]);

export const EMPTY_STATS: RenderStreamStats = Object.freeze({
  lowLatencyCanvas: false,
  damageModeCounts: Object.freeze([0, 0, 0, 0] as const),
  damageUsP50: null,
  damagePermilleP50: null,
  damageRegionsP50: null,
  applied: 0,
  appliesPerSec: 0,
  creditRttMsP50: null,
  heapBytes: 0,
  carrier: null,
});

export function preConnectStats(
  pacing: RenderStreamPacing | null,
  creditStage: CreditStage | undefined,
): RenderStreamStats {
  return {
    ...EMPTY_STATS,
    saverDivisor: null,
    saverDisplayHz: null,
    saverMissedSlotShare: null,
    saverStaleSlotShare: null,
    saverCapacityHz: null,
    pacing,
    pacingFallback: false,
    creditStage:
      pacing === null
        ? (creditStage ?? "applied")
        : resolvePacing(pacing, false).creditStage,
    creditWindowGranted: null,
    starvedCycleShare: null,
    draws: 0,
  };
}

class Client implements RenderStreamClient {
  readonly contextAttributes: WebGLContextAttributes;
  /** The page canvas's context once created, for the low-latency context report. */
  private canvasGl: WebGL2RenderingContext | null = null;
  /** Why a requested low-latency drawing buffer or alpha was not applied. */
  private lowLatencyContextIssues: string[] = [];
  private readonly latProbe: LatProbe | null;
  private loop: StreamLoop | null = null;
  private lowLatencyGate: boolean;
  private pendingLocalInputAt: number | undefined;
  private core: WasmStreamCore | null = null;
  private loading: Promise<void> | null = null;
  /** Aborts receiver startup in flight (dispose). */
  private loadAbort: AbortController | null = null;
  private textureTranscoder: Awaited<
    ReturnType<typeof startTextureTranscoder>
  > = null;
  /** One factory per client: the sticky fallback and the WebTransport cache live in it. */
  private readonly carrierFactory: RenderStreamTransportFactory;
  private disposed = false;
  /** The last drawn presentation stays in use while the next session starts. */
  private presentation: [number, number] | null = null;
  private presentationSessionId: string | null = null;
  private sessionPresentation: [number, number] | null = null;
  private readonly onLost = (e: Event) => {
    // Keep the context restorable; the loop holds until the restore.
    e.preventDefault();
    this.loop?.contextLost();
  };
  private readonly onRestored = () => {
    // A restored context has a default drawing buffer again.
    if (this.canvasGl) this.requestDrawingBuffer(this.canvasGl);
    this.loop?.contextRestored();
  };
  /** The frame cap in effect (the loop's, once there is one). */
  private pacing: RenderStreamPacing | null;
  private frameCap: RenderStreamFrameCap;
  private staticParticles: boolean;
  private drawBatching: number | undefined;
  private staticShaders: boolean;
  private staticBackground: boolean | undefined;
  private damageRedraw: boolean;
  private damageLimits: CoreDamageLimits | null;
  private coverTiles: boolean;
  private backingScale: number;
  private pictureTurn: PictureTurn = 0;
  private inputEchoRun = 0;
  /** Its bounds (the loop's, once there is one). */
  private frameCapBounds: RenderStreamFrameCapBounds | undefined;
  /** The document the wake listeners are on (null: none, the cap is off). */
  private wakeDoc: Document | null = null;
  private readonly onInput = () => this.loop?.wake();
  private visibilityDoc: Document | null = null;
  private readonly onVisibility = () => {
    if (this.visibilityDoc?.visibilityState === "visible")
      this.loop?.resetSaver();
  };

  private get pageCanvas(): HTMLCanvasElement | null {
    return this.scope.document === null ? null : this.scope.canvas;
  }

  private listenVisibility(): void {
    const want =
      this.pacing === "saver" && !this.disposed
        ? (this.pageCanvas?.ownerDocument ?? null)
        : null;
    if (want === this.visibilityDoc) return;
    this.visibilityDoc?.removeEventListener(
      "visibilitychange",
      this.onVisibility,
    );
    want?.addEventListener("visibilitychange", this.onVisibility);
    this.visibilityDoc = want;
  }

  constructor(
    private readonly o: ClientOptions,
    private readonly scope: ClientScope,
    private endpoint: RenderStreamEndpoint,
    private readonly coreLoadTimeoutMs: number,
    private readonly ext: ExtensionHost | null,
    private readonly recorder: RenderStreamRecorder | null,
  ) {
    this.contextAttributes = webglContextAttributes(
      o.lowLatencyCanvas,
      o.lowLatencyContext,
      o.transparentClear,
    );
    if (
      o.lowLatencyCanvas &&
      o.lowLatencyContext?.alpha === false &&
      o.transparentClear
    )
      this.lowLatencyContextIssues.push(
        "alpha:false refused: transparentClear needs alpha",
      );
    this.lowLatencyGate = o.lowLatencyGate ?? false;
    if (scope.document === null) this.latProbe = scope.latProbe;
    else this.latProbe = latProbeEnabled() ? new LatProbe() : null;
    this.carrierFactory =
      o.transport ??
      carrierTransport(o.carrier ?? "auto", {
        fetchInWorker: o.fetchInWorker,
        rejectResourceRedirects: o.rejectResourceRedirects,
      });
    this.pacing = o.pacing ?? null;
    this.frameCap = o.frameCap ?? "off";
    this.staticParticles = o.staticParticles ?? false;
    this.drawBatching =
      o.drawBatching === undefined
        ? undefined
        : drawBatchingMask(o.drawBatching);
    this.staticShaders = o.staticShaders ?? false;
    this.staticBackground = o.staticBackground;
    this.damageRedraw = o.damageRedraw ?? false;
    this.damageLimits = checkDamageLimits(o.damageLimits);
    this.coverTiles = o.coverTiles ?? true;
    this.backingScale = o.backingScale ?? 1;
    this.frameCapBounds = o.frameCapBounds;
    this.listenInput();
    this.listenVisibility();
  }

  setPacing(pacing: RenderStreamPacing): void {
    if (this.disposed) return;
    checkPacingSetter(pacing, this.o);
    this.pacing = pacing;
    this.listenVisibility();
    this.loop?.setPacing(pacing);
  }

  setFrameCap(
    mode: RenderStreamFrameCap,
    bounds?: RenderStreamFrameCapBounds,
  ): void {
    checkFrameCap(mode, bounds);
    if (this.disposed) return;
    this.frameCap = mode;
    if (bounds !== undefined) this.frameCapBounds = { ...bounds };
    this.listenInput();
    this.loop?.setFrameCap(mode, bounds);
  }

  setDrawBatching(value: boolean | number): void {
    const mask = drawBatchingMask(value);
    if (this.disposed || this.drawBatching === mask) return;
    this.drawBatching = mask;
    this.core?.setDrawBatching(mask);
    this.loop?.wake();
  }

  setStaticShaders(on: boolean): void {
    checkBooleanSetting("staticShaders", on);
    if (this.disposed || this.staticShaders === on) return;
    this.staticShaders = on;
    this.core?.setStaticShaders(on);
    this.loop?.wake();
  }

  setStaticBackground(on: boolean): void {
    checkBooleanSetting("staticBackground", on);
    if (
      this.disposed ||
      this.staticBackground === undefined ||
      this.staticBackground === on
    )
      return;
    this.staticBackground = on;
    this.core?.setStaticBackground(on);
    this.loop?.wake();
  }

  setBackingScale(scale: number): void {
    checkBackingScale(scale);
    checkRigid3dSetting(this.o, "backingScale", scale !== 1);
    if (this.disposed || this.backingScale === scale) return;
    this.core?.setBackingScale(scale);
    this.backingScale = scale;
    this.loop?.wake();
  }

  setPictureTurn(quarterTurns: PictureTurn): void {
    checkPictureTurn(quarterTurns);
    if (!this.disposed) this.pictureTurn = quarterTurns;
  }

  getBackingScale(): RenderStreamBackingInfo | null {
    return this.disposed ? null : (this.core?.getBackingScale() ?? null);
  }

  /** Snapshot readers run where the backing canvas is owned. */
  readDrawState() {
    const { canvas } = this.scope;
    return {
      seq: this.loop?.drawnSeq ?? null,
      sessionId:
        this.sessionPresentation === null
          ? null
          : (this.loop?.drawnSessionId ?? null),
      presentation: this.presentation,
      backing: [canvas.width, canvas.height] as [number, number],
    };
  }

  /** Read the pick buffers on the canvas's owning thread after a draw. */
  pickSnapshot() {
    this.ext?.flushHitFilters();
    return this.core?.pickSnapshot() ?? null;
  }

  setVisible(visible: boolean): void {
    if (visible && this.pacing === "saver") this.loop?.resetSaver();
  }

  setInputEcho(run: number): void {
    checkInputEchoRun(run);
    if (this.disposed || this.inputEchoRun === run) return;
    this.inputEchoRun = run;
    this.loop?.setInputEcho(run);
  }

  nextTapEcho(tapMs?: number, sendMs?: number): RenderStreamTapEcho | null {
    checkEchoTime("tapMs", tapMs);
    checkEchoTime("sendMs", sendMs);
    if (this.disposed) return null;
    return this.loop?.nextTapEcho(tapMs, sendMs) ?? null;
  }

  /** @internal A tag a worker's owner minted, its times on this thread's clock. */
  registerTapEcho(
    run: number,
    seq: number,
    tapMs: number,
    sendMs?: number,
  ): boolean {
    return (
      !this.disposed &&
      (this.loop?.registerTapEcho(run, seq, tapMs, sendMs) ?? false)
    );
  }

  setCoverTiles(on: boolean): void {
    checkBooleanSetting("coverTiles", on);
    if (this.disposed || this.coverTiles === on) return;
    this.coverTiles = on;
    this.core?.setCoverTiles(on);
    this.loop?.wake();
  }

  setDamageRedraw(on: boolean): void {
    checkBooleanSetting("damageRedraw", on);
    checkRigid3dSetting(this.o, "damageRedraw", on);
    if (this.disposed || this.damageRedraw === on) return;
    this.damageRedraw = on;
    this.core?.setDamageRedraw(on);
  }

  setDamageLimits(limits: RenderStreamDamageLimits | null): void {
    const next = checkDamageLimits(limits);
    if (this.disposed || sameDamageLimits(this.damageLimits, next)) return;
    this.damageLimits = next;
    this.core?.setDamageLimits(next);
  }

  setStaticParticles(on: boolean): void {
    checkBooleanSetting("staticParticles", on);
    if (this.disposed || this.staticParticles === on) return;
    this.staticParticles = on;
    this.core?.setStaticParticles(on);
    this.loop?.wake();
  }

  wake(): void {
    if (this.frameCap !== "off") this.loop?.wake();
  }

  noteLocalInput(): void {
    if (this.loop) this.loop.noteLocalInput();
    else if (!this.disposed) this.pendingLocalInputAt = this.scope.clock.now();
  }

  setLowLatencyGate(on: boolean): void {
    checkBooleanSetting("lowLatencyGate", on);
    if (this.disposed) return;
    this.lowLatencyGate = on;
    this.loop?.setLowLatencyGate(on);
  }

  /** Input listeners on the canvas's document exactly while the cap is `automatic`. */
  private listenInput(): void {
    const want =
      this.frameCap === "automatic" && !this.disposed
        ? (this.pageCanvas?.ownerDocument ?? null)
        : null;
    if (want === this.wakeDoc) return;
    for (const t of WAKE_EVENTS) {
      this.wakeDoc?.removeEventListener(t, this.onInput, WAKE_LISTEN);
      want?.addEventListener(t, this.onInput, WAKE_LISTEN);
    }
    this.wakeDoc = want;
  }

  connect(): void {
    if (this.disposed) return;
    if (this.loop !== null) {
      this.loop.connect();
      return;
    }
    if (this.loading !== null) return;
    this.status({ kind: "connecting" });
    scheduleTranspilerWarmup();
    this.loading = this.load().catch((e: unknown) => {
      this.loading = null;
      this.loadAbort = null;
      this.textureTranscoder?.terminate();
      this.textureTranscoder = null;
      if (this.disposed) return;
      const reason = e instanceof NoWebgl2 ? "no-webgl2" : "core-load-failed";
      this.status({
        kind: "failed",
        reason,
        detail: e instanceof Error ? e.message : String(e),
      });
    });
  }

  setEndpoint(e: RenderStreamEndpoint): void {
    const next = validateClientEndpoint(this.o, e);
    if (sameEndpoint(next, this.endpoint)) return;
    this.endpoint = next;
    this.loop?.setEndpoint(next);
  }

  stats(): Readonly<RenderStreamStats> {
    if (this.disposed) return EMPTY_STATS;
    const stats =
      this.loop?.stats() ?? preConnectStats(this.pacing, this.o.creditStage);
    const report = this.lowLatencyContextReport();
    return report === null ? stats : { ...stats, lowLatencyContext: report };
  }

  private requestDrawingBuffer(gl: WebGL2RenderingContext): void {
    const drawingBuffer = this.o.lowLatencyContext?.drawingBuffer;
    if (!this.o.lowLatencyCanvas || drawingBuffer === undefined) return;
    const issue = applyDrawingBuffer(gl, drawingBuffer);
    if (issue !== null) this.lowLatencyContextIssues.push(issue);
  }

  private lowLatencyContextReport():
    | RenderStreamStats["lowLatencyContext"]
    | null {
    const request = this.o.lowLatencyContext;
    if (!this.o.lowLatencyCanvas || request === undefined) return null;
    const gl = this.canvasGl as DrawingBufferGl | null;
    const attributes = gl?.getContextAttributes() ?? null;
    return {
      requested: { ...request },
      desynchronized: attributes?.desynchronized ?? null,
      alpha: attributes?.alpha ?? null,
      drawingBufferFormat: drawingBufferFormatName(gl?.drawingBufferFormat),
      drawingBufferSize:
        gl === null ? null : [gl.drawingBufferWidth, gl.drawingBufferHeight],
      issues: [...this.lowLatencyContextIssues],
    };
  }

  cssToPresentation(clientX: number, clientY: number): Point | null {
    const presentation = this.presentation ?? this.sessionPresentation;
    if (this.disposed || presentation === null) return null;
    const canvas = this.pageCanvas;
    if (canvas === null) return null;
    return clientToPresentation(
      readLayout(canvas, presentation, undefined, this.pictureTurn),
      clientX,
      clientY,
    );
  }

  presentationToCss(r: Rect): Rect {
    const canvas = this.pageCanvas;
    if (canvas === null)
      throw new TypeError(
        "render-stream client: CSS coordinates require a page canvas",
      );
    const l = readLayout(
      canvas,
      this.presentation ?? this.sessionPresentation,
      undefined,
      this.pictureTurn,
    );
    return presentationToClient(l, r);
  }

  toGame(x: number, y: number): GamePoint | null {
    if (
      this.disposed ||
      this.core === null ||
      this.loop?.drawnSessionId == null
    )
      return null;
    this.ext?.flushHitFilters();
    const m = this.core.toGame(x, y);
    if (m.length !== 3) return null;
    return {
      point: { x: m[1], y: m[2] },
      item: m[0] < 0 ? null : m[0],
      drawn: { x, y },
    };
  }

  clientToGame(clientX: number, clientY: number): GamePoint | null {
    const p = this.cssToPresentation(clientX, clientY);
    return p === null ? null : this.toGame(p.x, p.y);
  }

  recording(): Recording | null {
    return this.recorder?.export() ?? null;
  }

  hints(): readonly HintEntry[] {
    return this.loop?.hints?.entries() ?? NO_HINTS;
  }

  /** IN12: what `pointerTargetResolver` reads, on demand (pointer-targets.ts). */
  [POINTER_TARGET_SOURCE](): WorkerPointerTargetSource {
    let bare: ItemQuery | null = null;
    return {
      cssToPresentation: (x, y) => this.cssToPresentation(x, y),
      query: () => {
        if (
          this.disposed ||
          this.core === null ||
          this.loop?.drawnSessionId == null
        )
          return null;
        if (this.ext) return this.ext.query;
        bare ??= coreItemQuery(() => this.core);
        return bare;
      },
      effective: (id) => this.ext?.overrides.effective(id) ?? IDENTITY,
      overridesRevision: () => this.ext?.overridesRevision() ?? 0,
      memoizedEffective: (parent) =>
        this.ext?.memoizedEffective(parent) ?? (() => IDENTITY),
      drawnSeq: () => this.loop?.drawnSeq ?? null,
    };
  }

  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    this.listenInput();
    this.listenVisibility();
    this.loadAbort?.abort();
    this.loadAbort = null;
    this.textureTranscoder?.terminate();
    this.textureTranscoder = null;
    const canvas = this.scope.canvas;
    this.loop?.dispose();
    this.loop = null;
    this.ext?.dispose();
    canvas.removeEventListener("webglcontextlost", this.onLost);
    canvas.removeEventListener("webglcontextrestored", this.onRestored);
    this.core?.dispose();
    this.core = null;
    canvas
      .getContext("webgl2", this.contextAttributes)
      ?.getExtension("WEBGL_lose_context")
      ?.loseContext();
  }

  private present(size: [number, number], sessionId: string): void {
    if (
      this.presentationSessionId === sessionId &&
      this.presentation?.[0] === size[0] &&
      this.presentation[1] === size[1]
    )
      return;
    this.presentation = size;
    this.presentationSessionId = sessionId;
    const notify = this.o.onPresentation;
    if (!notify) return;
    // Let the draw finish its accounting before calling consumer code.
    queueMicrotask(() => {
      if (this.disposed) return;
      try {
        notify([...size], sessionId);
      } catch {
        // A product callback cannot fail the stream.
      }
    });
  }

  private status(s: RenderStreamStatus): void {
    if (this.disposed) return;
    try {
      this.o.onStatus?.(s);
    } catch {
      // a product callback's error is not the stream's
    }
  }

  private async load(): Promise<void> {
    const abort = new AbortController();
    this.loadAbort = abort;
    const preloaded =
      this.scope.document === null ? this.scope.takeLoadedCore?.() : undefined;
    const { mod, memory } = await (preloaded ??
      loadCore(this.o.core, {
        timeoutMs: this.coreLoadTimeoutMs,
        signal: abort.signal,
      }));
    if (this.disposed) return;
    if (
      this.o.textureTranscoder !== undefined &&
      typeof mod.GswRs.prototype.transcode_failed_current === "function"
    ) {
      const transcoder = await startTextureTranscoder(
        this.o.textureTranscoder,
        this.pageCanvas?.ownerDocument.baseURI ?? globalThis.location.href,
        abort.signal,
        this.coreLoadTimeoutMs,
      );
      if (this.disposed) {
        transcoder?.terminate();
        return;
      }
      this.textureTranscoder = transcoder;
    }
    this.loadAbort = null;
    const { canvas, layout, clock } = this.scope;
    // The opt-in policy is part of the core constructor's options.
    const directAstc =
      this.o.directAstc !== false &&
      typeof mod.GswRs.prototype?.stop_astc === "function";
    // The core adopts this context, so it must exist with the client's attributes either way.
    const textureGl = canvas.getContext("webgl2", this.contextAttributes);
    const listedGpuFormats = this.o.rigid3d
      ? "none"
      : gpuFormatsOf(textureGl?.getSupportedExtensions() ?? [], null);
    const maskAstc =
      directAstc &&
      textureGl !== null &&
      listedGpuFormats.split(",").includes("astc") &&
      !probeAstc(textureGl);
    const gpuFormats = maskAstc
      ? withoutAstc(listedGpuFormats)
      : listedGpuFormats;
    let maxTextureSide = maxTextureSideOf(textureGl);
    const protocol = this.endpoint.protocol;
    const lat = this.latProbe;
    if (lat) {
      if (!mod.prof_enable || !mod.prof_take)
        throw new CoreLoadError("latProbe requires a probe-enabled wasm build");
      mod.prof_enable(true);
    }
    const build = (protocol: RenderStreamProtocol): GswRs => {
      const presentation = this.endpoint.presentation;
      if (presentation) {
        canvas.width = presentation[0];
        canvas.height = presentation[1];
      }
      let g: GswRs;
      try {
        g = new mod.GswRs(
          canvas,
          coreStartOptions(
            protocol,
            this.o.viewports ?? true,
            this.o.transparentClear ?? false,
            this.damageRedraw,
            this.o.clientTweens,
            this.coverTiles,
            this.backingScale,
            this.o.loadingPlaceholder,
            loadingPreviewRequest(
              this.o.loadingPlaceholder,
              this.o.loadingPreview,
            ),
            this.textureTranscoder
              ? textureVariantPolicy(gpuFormats)
              : undefined,
            this.o.clientFlipbooks,
            this.o.shaderMode,
            {
              // The hello's own function, so both state one offer.
              encodings: clientTextureEncodings(
                gpuFormats,
                this.textureTranscoder !== null,
                directAstc,
                maxTextureSide,
              ),
              maskAstc,
              // Every compressed variant needs its proof to cull, also where the GPU has no ASTC.
              opacityMaps: directAstc,
            },
            this.o.rigid3d,
          ),
        );
      } catch (e) {
        const probeCanvas =
          layout !== undefined
            ? new OffscreenCanvas(1, 1)
            : document.createElement("canvas");
        const probe = probeCanvas.getContext("webgl2", this.contextAttributes);
        probe?.getExtension("WEBGL_lose_context")?.loseContext();
        if (probe === null)
          throw new NoWebgl2("this browser gives no WebGL2 context");
        throw new CoreLoadError(`the core refused the canvas: ${String(e)}`);
      }
      try {
        if (this.o.extensions?.[0] instanceof MovementReceiver) {
          if (!g.enable_movement || !g.movement_request)
            throw new CoreLoadError(
              "retained movement requires a compatible wasm core",
            );
          g.enable_movement();
        }
        if (this.staticBackground !== undefined && !g.set_static_background)
          throw new CoreLoadError(
            "staticBackground requires a compatible wasm core",
          );
        if (this.o.shaderMode === "parametersOnly" && !g.parameters_only?.())
          throw new CoreLoadError(
            "parametersOnly requires a compatible wasm core",
          );
        if (
          this.o.clientFlipbooks &&
          (!g.flipbook_tick || !g.needed_flipbook_count)
        )
          throw new CoreLoadError(
            "clientFlipbooks requires a flip-book capable wasm core",
          );
        if (lat) {
          if (!g.lat_take || !g.lat_gpu_hooks || !mod.prof_take)
            throw new CoreLoadError(
              "latProbe requires a probe-enabled wasm build",
            );
          g.lat_gpu_hooks(lat.gpuStart, lat.gpuEnd);
          const accept = g.live_accept.bind(g);
          const draw = g.draw.bind(g);
          const take = g.lat_take.bind(g);
          const resetProfile = mod.prof_take;
          g.live_accept = (len) => {
            try {
              return accept(len);
            } finally {
              lat.accepted();
            }
          };
          g.draw = () => {
            resetProfile();
            const result = draw();
            lat.phases(take());
            return result;
          };
        }
        if (presentation) g.set_window(presentation[0], presentation[1]);
      } catch (e) {
        g.free();
        throw e;
      }
      return g;
    };
    this.core = new WasmStreamCore(
      mod,
      memory,
      build,
      protocol,
      this.o.rigid3d ? "" : CLIENT_LIVE_CODING,
      CLIENT_INBOUND_BYTES,
    );
    this.core.setStaticParticles(this.staticParticles);
    this.core.setStaticShaders(this.staticShaders);
    if (this.staticBackground !== undefined)
      this.core.setStaticBackground(this.staticBackground);
    if (this.drawBatching !== undefined)
      this.core.setDrawBatching(this.drawBatching);
    this.core.setDamageRedraw(this.damageRedraw);
    if (this.damageLimits) this.core.setDamageLimits(this.damageLimits);
    this.core.setCoverTiles(this.coverTiles);
    this.core.setBackingScale(this.backingScale);
    this.ext?.bind(this.core);
    const movement = this.o.extensions?.[0];
    if (movement instanceof MovementReceiver)
      movement[BIND_MOVEMENT](
        (json) => this.core?.movementRequest(json) ?? "null",
      );
    // This can precede the session's executor: create its context with the same attributes.
    const gl =
      textureGl === undefined
        ? canvas.getContext("webgl2", this.contextAttributes)
        : textureGl;
    if (layout !== undefined && gl === null) {
      this.core.dispose();
      this.core = null;
      throw new NoWebgl2("this browser gives no WebGL2 context");
    }
    if (gl) {
      this.canvasGl = gl;
      this.requestDrawingBuffer(gl);
    }
    if (maxTextureSide !== undefined)
      this.core.setMaxTextureSide(maxTextureSide);
    if (lat) lat.bindGl(gl);
    // The transferred canvas dispatches context events in its owning worker.
    canvas.addEventListener("webglcontextlost", this.onLost);
    canvas.addEventListener("webglcontextrestored", this.onRestored);
    const onHeldFrame = this.o.onHeldFrame;
    this.loop = new StreamLoop({
      holdAtSeq: this.o.holdAtSeq,
      snapshotOnEnd: this.o.snapshotOnEnd,
      onHeldDraw:
        onHeldFrame && (this.o.holdAtSeq !== undefined || this.o.snapshotOnEnd)
          ? (seq, frame) => onHeldFrame(readHeldFrame(gl, seq, frame))
          : undefined,
      latProbe: lat ?? undefined,
      core: this.core,
      transport: this.carrierFactory,
      endpoint: this.endpoint,
      creditWindow: this.o.creditWindow,
      creditStage: this.o.creditStage,
      pacing: this.pacing ?? undefined,
      pacingObserver: this.o.pacingObserver,
      applyOn: this.o.applyOn,
      resourceHoldMs: this.o.resourceHoldMs,
      rigid3d: this.o.rigid3d,
      ext: this.ext,
      itemMeta:
        this.ext === null && this.staticBackground !== undefined
          ? mergeWants([], true)
          : undefined,
      recorder: this.recorder,
      resourceMemory: this.o.resourceMemory,
      resourceHints: this.o.resourceHints,
      onHintsChanged: this.scope.onHintsChanged,
      clientTweens: this.o.clientTweens === true,
      textureTranscoder: this.textureTranscoder ?? undefined,
      directAstc,
      probeAstc:
        directAstc && gl && gpuFormats.split(",").includes("astc")
          ? () => probeAstc(gl)
          : undefined,
      clientFlipbooks: this.o.clientFlipbooks === true,
      loadingPreviews: loadingPreviewRequest(
        this.o.loadingPlaceholder,
        this.o.loadingPreview,
      ),
      prefetchMaxInFlight: this.o.prefetchMaxInFlight,
      prefetchBudgetBytes: this.o.prefetchBudgetBytes,
      frameCap: this.frameCap,
      frameCapBounds: this.frameCapBounds,
      onSession: (keepStreaming, presentation) => {
        this.sessionPresentation = presentation;
        this.scope.onSession?.(keepStreaming);
      },
      onPresentation: (size, sessionId) => this.present(size, sessionId),
      inputEchoRun: this.inputEchoRun,
      onInputPresented: this.o.onInputPresented,
      onInputEchoReady: this.scope.onInputEchoReady,
      onStatus: (s) => this.status(s),
      clock,
      canvasContext: gl,
      lowLatencyGate: this.lowLatencyGate,
      measureGpuLag: this.o.measureGpuLag === true,
      lowLatencyCanvas:
        this.contextAttributes.desynchronized === true &&
        gl?.getContextAttributes()?.desynchronized === true,
      canvas: () => {
        // A lost context answers none; the last known limit stands until it is restored.
        maxTextureSide = maxTextureSideOf(gl) ?? maxTextureSide;
        if (layout !== undefined) {
          const { css, dprMilli } = layout();
          return {
            backing: [canvas.width, canvas.height],
            css,
            dprMilli,
            gpuFormats,
            maxTextureSide,
          };
        }
        return {
          backing: [canvas.width, canvas.height],
          css: readPictureCssSize(canvas, this.pictureTurn),
          dprMilli: Math.round(window.devicePixelRatio * 1000),
          gpuFormats,
          maxTextureSide,
        };
      },
    });
    if (this.pendingLocalInputAt !== undefined) {
      this.loop.noteLocalInput(this.pendingLocalInputAt);
      this.pendingLocalInputAt = undefined;
    }
    this.loading = null;
    this.loop.connect();
  }
}

/** @internal A statistics run: an integer from 0 to 2^53 - 1. */
export function checkInputEchoRun(run: number): void {
  if (!Number.isSafeInteger(run) || run < 0)
    throw new TypeError(
      "render-stream client: input echo run must be an integer from 0 to 2^53 - 1",
    );
}

function checkEchoTime(name: string, value: number | undefined): void {
  if (value !== undefined && !Number.isFinite(value))
    throw new TypeError(
      `render-stream client: ${name} must be a finite number`,
    );
}

class NoWebgl2 extends StreamFailure {
  constructor(detail: string) {
    super(null, "no-webgl2", detail);
  }
}

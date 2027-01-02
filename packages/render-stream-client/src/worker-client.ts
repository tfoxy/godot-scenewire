import {
  checkBooleanSetting,
  checkFrameCap,
  checkInputEchoRun,
  checkPacingSetter,
  checkRigid3dSetting,
  createRenderStreamClient,
  drawBatchingMask,
  EMPTY_STATS,
  type Layout,
  NO_HINTS,
  pageClock,
  preConnectStats,
  type RenderStreamClient,
  type RenderStreamClientOptions,
  validateClientEndpoint,
  validateClientOptions,
  WAKE_EVENTS,
  WAKE_LISTEN,
} from "./client";
import {
  checkBackingScale,
  checkDamageLimits,
  type PickSnapshot,
  type RenderStreamBackingInfo,
  type RenderStreamDamageLimits,
} from "./core";
import {
  type RenderStreamEndpoint,
  sameEndpoint,
  webSocketUrl,
} from "./endpoint";
import type { Rect } from "./extensions";
import type {
  RenderStreamFrameCap,
  RenderStreamFrameCapBounds,
} from "./frame-cap";
import type { HintEntry } from "./hints";
import {
  LAT_FRAME_CAPACITY,
  LAT_MESSAGE_CAPACITY,
  LAT_TIME_FIELDS,
  type LatFrame,
  type LatMessage,
  LatRing,
  type LatRows,
  latProbeEnabled,
} from "./lat-probe";
import type { RenderStreamCore } from "./loader";
import type {
  RenderStreamStats,
  RenderStreamStatus,
  RenderStreamTapEcho,
} from "./loop";
import type { RenderStreamPacing } from "./pacing";
import { pickAt, pickItemAt } from "./pick-walk";
import {
  checkPictureTurn,
  clientToPresentation,
  type PictureTurn,
  presentationToClient,
  readLayout,
  readPictureCssSize,
} from "./pointer";
import {
  POINTER_TARGET_ANNOTATION,
  POINTER_TARGET_RESOLVER,
  POINTER_TARGET_SOURCE,
  type PointerTargetAnnotation,
  type PointerTargetResolverOptions,
  type PointerTargetSourceHolder,
  pointerTargetAt,
  resolverFor,
} from "./pointer-targets";
import { mainSplitAdapter, type PublishedValues } from "./split-extension";
import { textureTranscoderUrls } from "./texture-transcoder";
import {
  type Command,
  type FrameSnapshot,
  type PlainOptions,
  type RenderStreamFallbackReason,
  type RenderStreamWorkerSetup,
  type TestContextOp,
  WORKER_PROTOCOL_VERSION,
  type Event as WorkerEvent,
} from "./worker-protocol";

export type { PublishFrame, SplitExtension } from "./split-extension";
export type {
  RenderStreamFallbackReason,
  RenderStreamWorkerSetup,
} from "./worker-protocol";

export interface RenderStreamWorkerClientOptions<I>
  extends RenderStreamClientOptions {
  /** Defaults to the worker. Select main for page-owned options such as custom transports. */
  receiverThread?: "worker" | "main";
  /** Build worker pick snapshots after each draw. Defaults to true. */
  hits?: boolean;
  worker(): Worker;
  setup: RenderStreamWorkerSetup<I>;
  /** A structured-cloneable value supplied to setup in the selected receiver scope. */
  init: I;
}

export interface WorkerRenderStreamClient extends RenderStreamClient {
  receiverThread(): "pending" | "worker" | "main";
  fallbackReason(): RenderStreamFallbackReason | null;
  /** The latest value published by an extension in the current connection. */
  published<T = unknown>(extId: string): T | undefined;
  /** Subscribe to changed extension ids. Returns an unsubscribe function. */
  onPublished(listener: (extId: string) => void): () => void;
  hitAnnotation<T = unknown>(extId: string, item: number): T | null;
  control(extId: string, message: unknown): void;
  /** @internal Drives context loss on worker test pages. */
  testContext(op: TestContextOp): void;
}

type Control = Extract<Command, { k: "control" }>;

const READY_GRACE_MS = 2000;
const DISPOSE_TIMEOUT_MS = 1000;

function absoluteCore(
  { buildUrl, ...core }: RenderStreamCore,
  base: string,
): RenderStreamCore {
  return {
    ...core,
    glueUrl: new URL(core.glueUrl, base).href,
    wasmUrl: new URL(core.wasmUrl, base).href,
    ...(buildUrl ? { buildUrl: new URL(buildUrl, base).href } : {}),
  };
}

function absoluteEndpoint(
  endpoint: RenderStreamEndpoint,
  base: string,
): RenderStreamEndpoint {
  return {
    ...endpoint,
    url: webSocketUrl(endpoint.url, base),
    // The session appends a leading-slash resource path to this prefix.
    resourceBase: new URL(endpoint.resourceBase || "/", base).href.replace(
      /\/$/,
      "",
    ),
  };
}

function offscreenAvailable(canvas: HTMLCanvasElement): boolean {
  const page = canvas.ownerDocument.defaultView ?? globalThis;
  return (
    typeof page.HTMLCanvasElement?.prototype.transferControlToOffscreen ===
      "function" &&
    typeof canvas.transferControlToOffscreen === "function" &&
    typeof globalThis.OffscreenCanvas === "function" &&
    typeof globalThis.Worker === "function"
  );
}

function translateLatencyTime(row: LatFrame | LatMessage, offset: number) {
  const times: Partial<
    Record<(typeof LAT_TIME_FIELDS)[number], number | null>
  > = row;
  for (const name of LAT_TIME_FIELDS) {
    const time = times[name];
    if (typeof time === "number") times[name] = time + offset;
  }
}

/** Create a synchronous client whose worker starts at connect and adopts the canvas once ready. */
export function createRenderStreamWorkerClient<I>(
  options: RenderStreamWorkerClientOptions<I>,
): WorkerRenderStreamClient {
  return new WorkerClient(options);
}

class WorkerClient<I> implements WorkerRenderStreamClient {
  private readonly canvas: HTMLCanvasElement;
  private readonly document: Document;
  private readonly page: typeof globalThis;
  private readonly plain: PlainOptions;
  private readonly loadTimeout: number;
  private readonly probe: boolean;
  private endpoint: RenderStreamEndpoint;
  private absolute: RenderStreamEndpoint;
  private sentEndpoint: RenderStreamEndpoint | undefined;
  private sentLayout: Layout | undefined;
  private thread: ReturnType<WorkerRenderStreamClient["receiverThread"]> =
    "pending";
  private reason: RenderStreamFallbackReason | null = null;
  private main: RenderStreamClient | null = null;
  private mainSplit: ReturnType<typeof mainSplitAdapter> | null = null;
  private mainPointerTargets: PointerTargetResolverOptions | undefined;
  private workerPointerTargets = false;
  private worker: Worker | null = null;
  private started = false;
  private disposed = false;
  private timer: number | undefined;
  private terminal: RenderStreamStatus | null = null;
  private lastStatus: RenderStreamStatus | null = null;
  private readonly pendingSetters = new Map<
    Extract<Command, { k: "set" }>["key"],
    Extract<Command, { k: "set" }>
  >();
  private readonly pendingControls: Control[] = [];
  private readonly warnedControls = new Set<string>();
  private readonly publications = new Map<string, unknown>();
  private readonly publicationListeners = new Set<(extId: string) => void>();
  private readonly annotations = new Map<string, Map<number, unknown>>();
  private resize: ResizeObserver | null = null;
  private resolution: MediaQueryList | null = null;
  private unlisten = false;
  private listeningForWake = false;
  private wakePending = false;
  /** Worker clock minus page clock, in ms (worker `performance.now()` + offset = page time). */
  private offset = 0;
  /** Input echo on the page side of a worker receiver: the run, and the stream the worker's
   * ready record named (null: tags cannot be minted yet), with the last tag minted. */
  private echo: { run: number; streamId: string | null; lastSeq: number } = {
    run: 0,
    streamId: null,
    lastSeq: 0,
  };
  private frame: Pick<
    FrameSnapshot,
    "conn" | "seq" | "tMs" | "presentation" | "backing"
  > | null = null;
  private reportedPresentation: {
    size: [number, number];
    sessionId: string;
  } | null = null;
  private backing: [number, number] = [0, 0];
  private pictureTurn: PictureTurn = 0;
  private pick: PickSnapshot | null = null;
  private backingInfo: RenderStreamBackingInfo | null = null;
  private latestStats: RenderStreamStats | null = null;
  private latestHints: readonly HintEntry[] = NO_HINTS;
  private latestHintsConn: number | null = null;
  private finishProbe: (() => void) | undefined;

  constructor(private readonly options: RenderStreamWorkerClientOptions<I>) {
    const {
      canvas,
      core: _core,
      endpoint,
      transport,
      extensions,
      recorder,
      pacingObserver: _observer,
      onStatus: _status,
      onPresentation: _presentation,
      onHeldFrame: _heldFrame,
      onInputPresented: _inputPresented,
      receiverThread,
      hits: _hits,
      worker: _worker,
      setup: _setup,
      init: _init,
      audio,
      ...plain
    } = options as RenderStreamWorkerClientOptions<I> & { audio?: unknown };
    this.canvas = canvas;
    this.document = canvas.ownerDocument;
    this.page = this.document.defaultView ?? globalThis;
    this.plain = plain;
    this.endpoint = endpoint;
    this.absolute = endpoint;
    this.loadTimeout = 0;
    this.probe = false;
    if (receiverThread === "main") {
      this.useMain();
      return;
    }
    for (const [key, value] of Object.entries({
      transport,
      extensions,
      recorder,
      audio,
      resourceMemory: plain.resourceMemory,
    })) {
      if (value !== undefined)
        throw new TypeError(
          `render-stream client: worker mode does not support ${key}`,
        );
    }
    const validated = validateClientOptions({
      ...plain,
      core: options.core,
      endpoint,
    });
    this.endpoint = validated.endpoint;
    this.loadTimeout = validated.coreLoadTimeoutMs;
    if (!offscreenAvailable(canvas)) {
      this.useMain("no-offscreen");
      return;
    }
    this.absolute = absoluteEndpoint(this.endpoint, this.document.URL);
    this.backing = [canvas.width, canvas.height];
    this.probe = latProbeEnabled();
    this.listen();
  }

  receiverThread() {
    return this.thread;
  }
  fallbackReason() {
    return this.reason;
  }

  published<T = unknown>(extId: string): T | undefined {
    return this.publications.get(extId) as T | undefined;
  }

  onPublished(listener: (extId: string) => void): () => void {
    if (!this.disposed) this.publicationListeners.add(listener);
    return () => this.publicationListeners.delete(listener);
  }

  hitAnnotation<T = unknown>(extId: string, item: number): T | null {
    if (this.disposed) return null;
    if (this.mainSplit)
      return this.mainSplit.hitAnnotation(extId, item) as T | null;
    const hits = this.annotations.get(extId);
    return hits?.has(item) ? (hits.get(item) as T) : null;
  }

  control(extId: string, message: unknown): void {
    if (this.disposed || this.terminal) return;
    if (this.mainSplit) {
      this.mainSplit.control(extId, message);
    } else if (this.thread === "worker") {
      this.post({ k: "control", ext: extId, msg: message });
    } else {
      // Capture the same message now even if the worker handshake is still pending.
      try {
        this.pendingControls.push({
          k: "control",
          ext: extId,
          msg: structuredClone(message),
        });
      } catch (error) {
        this.warnControl(extId, error);
      }
    }
  }

  connect(): void {
    if (this.disposed) return;
    if (this.main) {
      this.main.connect();
      return;
    }
    if (this.terminal) {
      this.status(this.terminal);
      return;
    }
    if (this.thread === "worker") {
      this.post({ k: "connect" });
      return;
    }
    if (this.started) return;
    this.started = true;
    this.status({ kind: "connecting" });
    if (this.disposed) return;
    try {
      const worker = this.options.worker();
      if (this.disposed) {
        worker.terminate();
        return;
      }
      this.worker = worker;
      worker.onmessage = this.onMessage;
      worker.onerror = this.onWorkerError;
      worker.onmessageerror = this.onWorkerError;
      const observer = this.options.pacingObserver;
      const { textureTranscoder } = this.plain;
      this.sentEndpoint = this.absolute;
      this.sentLayout = this.layout();
      worker.postMessage({
        k: "init",
        v: WORKER_PROTOCOL_VERSION,
        core: absoluteCore(this.options.core, this.document.URL),
        endpoint: this.absolute,
        options:
          textureTranscoder === undefined
            ? this.plain
            : {
                ...this.plain,
                textureTranscoder: textureTranscoderUrls(
                  textureTranscoder,
                  this.document.baseURI,
                ),
              },
        layout: this.sentLayout,
        latProbe: this.probe,
        observe: {
          pacing: observer !== undefined,
          slots: observer?.onSlot !== undefined,
          hits: this.options.hits ?? true,
          ...(this.options.onHeldFrame && { heldFrame: true }),
        },
        init: this.options.init,
      } satisfies Command);
      this.timer = pageClock.setTimeout(
        () => this.fallback("worker-timeout"),
        Math.min(this.loadTimeout + READY_GRACE_MS, 0x7fff_ffff),
      );
    } catch {
      this.fallback("worker-start");
    }
  }

  dispose(): void {
    if (this.disposed) return;
    this.disposed = true;
    this.stopListening();
    this.pendingControls.length = 0;
    this.publicationListeners.clear();
    this.publications.clear();
    this.annotations.clear();
    this.pick = null;
    this.main?.dispose();
    this.mainSplit = null;
    if (this.thread !== "worker" || this.worker === null) {
      this.stopWorker();
      return;
    }
    try {
      this.worker.postMessage({ k: "dispose" } satisfies Command);
      this.timer = pageClock.setTimeout(
        () => this.stopWorker(),
        DISPOSE_TIMEOUT_MS,
      );
    } catch {
      this.stopWorker();
    }
  }

  setEndpoint(endpoint: RenderStreamEndpoint): void {
    if (this.main) {
      this.main.setEndpoint(endpoint);
      return;
    }
    const next = validateClientEndpoint(this.options, endpoint);
    const absolute = absoluteEndpoint(next, this.document.URL);
    if (this.disposed || sameEndpoint(absolute, this.absolute)) return;
    this.echo.streamId = null;
    this.endpoint = next;
    this.absolute = absolute;
    if (this.thread === "worker") this.postEndpoint();
  }

  setPacing(pacing: RenderStreamPacing): void {
    if (this.disposed) return;
    if (this.main) {
      this.main.setPacing?.(pacing);
      return;
    }
    checkPacingSetter(pacing, this.plain);
    this.plain.pacing = pacing;
    this.set({ k: "set", key: "setPacing", value: [pacing] });
  }

  setFrameCap(
    mode: RenderStreamFrameCap,
    bounds?: RenderStreamFrameCapBounds,
  ): void {
    if (this.main) {
      this.main.setFrameCap?.(mode, bounds);
      return;
    }
    checkFrameCap(mode, bounds);
    if (this.disposed) return;
    this.plain.frameCap = mode;
    if (bounds !== undefined) this.plain.frameCapBounds = { ...bounds };
    if (mode === "off") this.wakePending = false;
    this.listenWake();
    this.set({
      k: "set",
      key: "setFrameCap",
      value: [
        mode,
        this.thread === "pending" ? this.plain.frameCapBounds : bounds,
      ],
    });
  }

  setDrawBatching(value: boolean | number): void {
    if (this.main) {
      this.main.setDrawBatching?.(value);
      return;
    }
    drawBatchingMask(value);
    if (this.disposed) return;
    this.plain.drawBatching = value;
    this.set({ k: "set", key: "setDrawBatching", value: [value] });
  }

  setBackingScale(scale: number): void {
    if (this.main) {
      this.main.setBackingScale?.(scale);
      return;
    }
    checkBackingScale(scale);
    checkRigid3dSetting(this.plain, "backingScale", scale !== 1);
    if (this.disposed) return;
    this.plain.backingScale = scale;
    this.set({ k: "set", key: "setBackingScale", value: [scale] });
  }

  setPictureTurn(quarterTurns: PictureTurn): void {
    checkPictureTurn(quarterTurns);
    if (this.disposed) return;
    if (this.main) {
      this.main.setPictureTurn?.(quarterTurns);
      return;
    }
    this.pictureTurn = quarterTurns;
    this.onResize();
  }

  setDamageLimits(limits: RenderStreamDamageLimits | null): void {
    if (this.main) {
      this.main.setDamageLimits?.(limits);
      return;
    }
    checkDamageLimits(limits);
    if (this.disposed) return;
    // A copy: the caller may mutate its object before a pending worker adopts the options.
    const value = limits === null ? null : { ...limits };
    this.plain.damageLimits = value;
    this.set({ k: "set", key: "setDamageLimits", value: [value] });
  }

  setStaticParticles(value: boolean): void {
    this.setBoolean("staticParticles", "setStaticParticles", value);
  }
  setStaticShaders(value: boolean): void {
    this.setBoolean("staticShaders", "setStaticShaders", value);
  }
  setStaticBackground(value: boolean): void {
    checkBooleanSetting("staticBackground", value);
    if (this.plain.staticBackground === undefined) return;
    this.setBoolean("staticBackground", "setStaticBackground", value);
  }
  setDamageRedraw(value: boolean): void {
    checkRigid3dSetting(this.plain, "damageRedraw", value);
    this.setBoolean("damageRedraw", "setDamageRedraw", value);
  }
  setCoverTiles(value: boolean): void {
    this.setBoolean("coverTiles", "setCoverTiles", value);
  }

  setLowLatencyGate(on: boolean): void {
    this.setBoolean("lowLatencyGate", "setLowLatencyGate", on);
  }

  private setBoolean(
    key:
      | "staticParticles"
      | "staticShaders"
      | "staticBackground"
      | "damageRedraw"
      | "coverTiles"
      | "lowLatencyGate",
    method:
      | "setStaticParticles"
      | "setStaticShaders"
      | "setStaticBackground"
      | "setDamageRedraw"
      | "setCoverTiles"
      | "setLowLatencyGate",
    value: boolean,
  ): void {
    if (this.main) {
      this.main[method]?.(value);
      return;
    }
    checkBooleanSetting(key, value);
    if (this.disposed) return;
    this.plain[key] = value;
    this.set({ k: "set", key: method, value: [value] });
  }

  wake(): void {
    if (this.main) this.main.wake?.();
    else this.onInput();
  }

  setInputEcho(run: number): void {
    if (this.main) {
      this.main.setInputEcho?.(run);
      return;
    }
    checkInputEchoRun(run);
    if (this.disposed || run === this.echo.run) return;
    this.echo = { run, streamId: null, lastSeq: 0 };
    if (this.thread === "worker") this.postInputEcho();
  }

  /** Minted here, synchronously, from the stream and run the worker's ready record named; the
   * worker learns the tag with its times moved to the worker's clock. */
  nextTapEcho(tapMs?: number, sendMs?: number): RenderStreamTapEcho | null {
    if (this.main) return this.main.nextTapEcho?.(tapMs, sendMs) ?? null;
    for (const [name, value] of [
      ["tapMs", tapMs],
      ["sendMs", sendMs],
    ] as const) {
      if (value !== undefined && !Number.isFinite(value))
        throw new TypeError(
          `render-stream client: ${name} must be a finite number`,
        );
    }
    const echo = this.echo;
    if (
      this.disposed ||
      this.thread !== "worker" ||
      this.worker === null ||
      echo.run === 0 ||
      echo.streamId === null
    )
      return null;
    const seq = ++echo.lastSeq;
    this.post({
      k: "echo-tap",
      streamId: echo.streamId,
      run: echo.run,
      seq,
      tapMs: (tapMs ?? this.page.performance.now()) - this.offset,
      sendMs: sendMs === undefined ? null : sendMs - this.offset,
    });
    return { stream_id: echo.streamId, run: echo.run, seq };
  }

  noteLocalInput(): void {
    if (this.disposed) return;
    if (this.main) this.main.noteLocalInput?.();
    else if (this.thread === "worker" && this.plain.lowLatencyCanvas === true)
      this.post({ k: "noteLocalInput" });
  }

  stats(): Readonly<RenderStreamStats> {
    return (
      this.main?.stats() ??
      this.latestStats ??
      (this.disposed
        ? EMPTY_STATS
        : preConnectStats(this.plain.pacing ?? null, this.plain.creditStage))
    );
  }

  hints(): readonly HintEntry[] {
    return this.main?.hints() ?? this.latestHints;
  }

  getBackingScale(): RenderStreamBackingInfo | null {
    return (
      this.main?.getBackingScale?.() ??
      (this.disposed ? null : this.backingInfo)
    );
  }

  recording() {
    return this.main?.recording() ?? null;
  }

  cssToPresentation(x: number, y: number) {
    if (this.main) return this.main.cssToPresentation(x, y);
    const presentation = this.frame?.presentation;
    if (this.disposed || !presentation) return null;
    return clientToPresentation(
      readLayout(this.canvas, presentation, this.backing, this.pictureTurn),
      x,
      y,
    );
  }

  presentationToCss(rect: Rect): Rect {
    if (this.main) return this.main.presentationToCss(rect);
    return presentationToClient(
      readLayout(
        this.canvas,
        this.frame?.presentation ?? null,
        this.backing,
        this.pictureTurn,
      ),
      rect,
    );
  }

  toGame(x: number, y: number) {
    if (this.main) return this.main.toGame(x, y);
    return this.disposed || this.pick === null ? null : pickAt(this.pick, x, y);
  }
  clientToGame(x: number, y: number) {
    if (this.main) return this.main.clientToGame(x, y);
    const point = this.cssToPresentation(x, y);
    return point === null ? null : this.toGame(point.x, point.y);
  }
  [POINTER_TARGET_RESOLVER](options?: PointerTargetResolverOptions) {
    if (this.main) {
      const source = (this.main as PointerTargetSourceHolder)[
        POINTER_TARGET_SOURCE
      ];
      if (!source)
        throw new TypeError(
          "pointerTargetResolver: expected a client from createRenderStreamClient",
        );
      return resolverFor(
        source.call(this.main),
        options?.climb === undefined ? this.mainPointerTargets : options,
      );
    }
    if (!this.workerPointerTargets || options?.climb !== undefined)
      throw new TypeError(
        "pointerTargetResolver: declare pointerTargets in the worker setup",
      );
    return (x: number, y: number) => {
      const drawn = this.cssToPresentation(x, y);
      if (!drawn || !this.pick) return null;
      const hit = pickItemAt(this.pick, drawn.x, drawn.y);
      if (hit === null) return null;
      const target = this.hitAnnotation<PointerTargetAnnotation>(
        POINTER_TARGET_ANNOTATION,
        hit,
      );
      return target && pointerTargetAt(target, drawn, this.frame?.seq ?? null);
    };
  }

  testContext(op: TestContextOp): void {
    if (!this.disposed && this.thread === "worker")
      this.post({ k: "test", op });
  }

  private useMain(reason: RenderStreamFallbackReason | null = null): void {
    const {
      core,
      setup,
      init,
      extensions,
      transport,
      recorder,
      pacingObserver,
    } = this.options;
    this.reason = reason;
    const configured: ReturnType<RenderStreamWorkerSetup<I>> =
      extensions === undefined ? setup(init) : { extensions };
    const { extensions: chosen, pointerTargets } = configured;
    this.mainPointerTargets = pointerTargets;
    const adapter = mainSplitAdapter(
      chosen,
      () =>
        (this.main as PointerTargetSourceHolder | null)?.[
          POINTER_TARGET_SOURCE
        ]?.(),
      pacingObserver,
      (values) => this.mergePublications(values),
    );
    this.main = createRenderStreamClient({
      ...this.plain,
      core,
      canvas: this.canvas,
      endpoint: this.endpoint,
      extensions: chosen,
      transport,
      recorder,
      pacingObserver: adapter.pacingObserver,
      onStatus: (status) => this.status(status),
      onPresentation: this.options.onPresentation,
      onHeldFrame: this.options.onHeldFrame,
      onInputPresented: this.options.onInputPresented,
    });
    if (this.echo.run > 0) this.main.setInputEcho?.(this.echo.run);
    if (this.pictureTurn !== 0) this.main.setPictureTurn?.(this.pictureTurn);
    this.mainSplit = adapter;
    this.thread = "main";
    for (const { ext, msg } of this.pendingControls) adapter.control(ext, msg);
    this.pendingControls.length = 0;
  }

  private fallback(reason: RenderStreamFallbackReason): void {
    if (this.disposed || this.thread !== "pending") return;
    this.stopWorker();
    this.stopListening();
    try {
      this.useMain(reason);
      this.main?.connect();
    } catch (error) {
      this.failWorker(String(error));
    }
  }

  private adopt(event: Extract<WorkerEvent, { k: "ready" }>): void {
    if (!this.worker || this.thread !== "pending") return;
    if (event.v !== WORKER_PROTOCOL_VERSION) {
      this.fallback("worker-start");
      return;
    }
    this.clearTimer();
    let canvas: OffscreenCanvas;
    try {
      canvas = this.canvas.transferControlToOffscreen();
    } catch {
      this.fallback("transfer-failed");
      return;
    }
    this.thread = "worker";
    this.offset = event.timeOrigin - this.page.performance.timeOrigin;
    this.backing = [canvas.width, canvas.height];
    if (this.probe) this.installLatencyProbe();
    try {
      this.worker.postMessage({ k: "canvas", canvas } satisfies Command, [
        canvas,
      ]);
    } catch (error) {
      this.failWorker(String(error));
      return;
    }
    for (const setter of this.pendingSetters.values()) this.post(setter);
    this.pendingSetters.clear();
    // The run can be set before connect(), before there is a worker to queue for.
    if (this.echo.run > 0) this.postInputEcho();
    for (const command of this.pendingControls) this.post(command);
    this.pendingControls.length = 0;
    this.postEndpoint();
    this.onResize();
    this.onVisibility();
    this.post({ k: "connect" });
  }

  private readonly onMessage = ({ data }: MessageEvent<WorkerEvent>): void => {
    // Rows already posted by the worker can arrive while disposal is in flight.
    if ("lat" in data && data.lat) this.consumeLatency?.(data.lat);
    if (data.k === "disposed") {
      this.latestStats = data.stats;
      this.stopWorker();
      return;
    }
    if (this.disposed) return;
    switch (data.k) {
      case "ready":
        this.adopt(data);
        break;
      case "refused":
        this.fallback(data.reason);
        break;
      case "pointer-targets":
        this.workerPointerTargets = true;
        break;
      case "status":
        this.latestStats = data.stats;
        if (data.status.kind === "streaming" && !data.status.firstFrame) {
          this.frame = null;
          this.pick = null;
          this.latestHints = NO_HINTS;
          this.latestHintsConn = null;
          this.backingInfo = null;
        }
        if (
          data.status.kind === "failed" &&
          data.status.reason === "receiver-worker"
        )
          this.failWorker(data.status.detail);
        else this.status(data.status);
        break;
      case "frame":
        this.merge(data);
        break;
      case "hints":
        this.mergeHints(data.conn, data.hints);
        break;
      case "held-frame":
        this.notify(() => this.options.onHeldFrame?.(data.frame));
        break;
      case "echo-ready":
        if (data.run === this.echo.run)
          this.echo = { run: data.run, streamId: data.streamId, lastSeq: 0 };
        break;
      case "input-presented": {
        if (this.echo.run <= 0 || data.run !== this.echo.run) break;
        const page = (us: number) => Math.round(us + this.offset * 1000);
        this.notify(() =>
          this.options.onInputPresented?.(
            data.run,
            data.seq,
            page(data.tapUs),
            page(data.presentUs),
            data.basis,
            data.sendUs === null ? null : page(data.sendUs),
          ),
        );
        break;
      }
    }
  };

  private readonly onWorkerError = (event: Event): void => {
    if (this.disposed) {
      this.stopWorker();
      return;
    }
    if (this.thread === "pending") this.fallback("worker-start");
    else
      this.failWorker(
        ("message" in event && String(event.message)) ||
          "receiver worker message failed",
      );
  };

  private failWorker(detail: string): void {
    this.stopWorker();
    this.stopListening();
    this.pendingControls.length = 0;
    this.terminal = { kind: "failed", reason: "receiver-worker", detail };
    this.status(this.terminal);
  }

  private status(status: RenderStreamStatus): void {
    if (this.disposed) return;
    // The facade already reported the initial boot on either receiver.
    if (status.kind === "connecting" && this.lastStatus?.kind === "connecting")
      return;
    if (status.kind === "streaming" && !status.firstFrame) {
      this.publications.clear();
      this.annotations.clear();
      this.mainSplit?.reset();
    }
    this.lastStatus = status;
    this.notify(() => this.options.onStatus?.(status));
  }

  private notify(callback: () => void) {
    if (this.disposed) return;
    try {
      callback();
    } catch {
      // A consumer's callback cannot fail the receiver.
    }
  }

  private set(command: Extract<Command, { k: "set" }>): void {
    if (this.thread === "worker") this.post(command);
    else if (this.worker) this.pendingSetters.set(command.key, command);
  }

  private post(command: Command): void {
    try {
      this.worker?.postMessage(command);
    } catch (error) {
      if (
        command.k === "control" &&
        (error as { name?: string } | null)?.name === "DataCloneError"
      )
        this.warnControl(command.ext, error);
      else this.failWorker(String(error));
    }
  }

  private warnControl(extId: string, error: unknown): void {
    if (this.warnedControls.has(extId)) return;
    this.warnedControls.add(extId);
    console.error(
      `render-stream extension "${extId}" control message error`,
      error,
    );
  }

  private postInputEcho(): void {
    this.post({ k: "set", key: "setInputEcho", value: [this.echo.run] });
  }

  private postEndpoint(): void {
    if (this.sentEndpoint && sameEndpoint(this.absolute, this.sentEndpoint))
      return;
    this.sentEndpoint = this.absolute;
    this.post({ k: "endpoint", endpoint: this.absolute });
  }

  private clearTimer(): void {
    if (this.timer !== undefined) pageClock.clearTimeout(this.timer);
    this.timer = undefined;
  }

  private stopWorker(): void {
    this.echo.streamId = null;
    this.clearTimer();
    this.pendingSetters.clear();
    if (this.disposed) {
      this.finishProbe?.();
      this.finishProbe = undefined;
    }
    if (!this.worker) return;
    this.worker.onmessage = null;
    this.worker.onerror = null;
    this.worker.onmessageerror = null;
    this.worker.terminate();
    this.worker = null;
  }

  private layout(): Layout {
    return {
      css: readPictureCssSize(this.canvas, this.pictureTurn),
      dprMilli: Math.round(this.page.devicePixelRatio * 1000),
    };
  }

  private readonly onResize = () => {
    if (this.thread !== "worker" || !this.worker) return;
    const next = this.layout();
    if (
      next.dprMilli === this.sentLayout?.dprMilli &&
      next.css[0] === this.sentLayout.css[0] &&
      next.css[1] === this.sentLayout.css[1]
    )
      return;
    this.sentLayout = next;
    this.post({ k: "layout", ...next });
  };

  private readonly onResolution = () => {
    this.resolution?.removeEventListener("change", this.onResolution);
    this.resolution =
      this.page.matchMedia?.(
        `(resolution: ${this.page.devicePixelRatio}dppx)`,
      ) ?? null;
    this.resolution?.addEventListener("change", this.onResolution);
    this.onResize();
  };

  private readonly onVisibility = () => {
    if (this.thread === "worker")
      this.post({
        k: "visible",
        visible: this.document.visibilityState === "visible",
      });
  };

  private readonly onInput = () => {
    if (
      this.thread !== "worker" ||
      !this.worker ||
      this.wakePending ||
      this.plain.frameCap !== "automatic" ||
      this.disposed
    )
      return;
    this.wakePending = true;
    this.post({ k: "wake" });
  };

  private listen(): void {
    this.document.addEventListener("visibilitychange", this.onVisibility);
    this.unlisten = true;
    if (typeof this.page.ResizeObserver === "function") {
      this.resize = new this.page.ResizeObserver(this.onResize);
      this.resize.observe(this.canvas);
    }
    this.onResolution();
    this.listenWake();
  }

  private listenWake(): void {
    const want = this.unlisten && this.plain.frameCap === "automatic";
    if (want === this.listeningForWake) return;
    this.listeningForWake = want;
    for (const event of WAKE_EVENTS) {
      if (want)
        this.document.addEventListener(event, this.onInput, WAKE_LISTEN);
      else this.document.removeEventListener(event, this.onInput, WAKE_LISTEN);
    }
  }

  private stopListening(): void {
    if (!this.unlisten) return;
    this.unlisten = false;
    this.listenWake();
    this.document.removeEventListener("visibilitychange", this.onVisibility);
    this.resize?.disconnect();
    this.resize = null;
    this.resolution?.removeEventListener("change", this.onResolution);
    this.resolution = null;
  }

  private consumeLatency:
    | ((lat: NonNullable<FrameSnapshot["lat"]>) => void)
    | undefined;

  private installLatencyProbe(): void {
    const messages = new LatRing<LatMessage>(LAT_MESSAGE_CAPACITY);
    const frames = new LatRing<LatFrame>(LAT_FRAME_CAPACITY);
    let gpu_timer = false;
    let finished = false;
    this.consumeLatency = (lat) => {
      gpu_timer = lat.gpu_timer;
      for (const row of lat.messages) {
        translateLatencyTime(row, this.offset);
        messages.push(row);
      }
      for (const row of lat.frames) {
        translateLatencyTime(row, this.offset);
        frames.push(row);
      }
    };
    const page = this.page as typeof globalThis & {
      __latProbe?: () => LatRows;
      __latProbeInfo?: () => unknown;
    };
    const drain = () => {
      const rows = {
        origin: page.performance.timeOrigin,
        messages: messages.take(),
        frames: frames.take(),
      };
      if (finished) remove();
      return rows;
    };
    const info = () => ({
      messages: messages.count,
      frames: frames.count,
      gpu_timer,
    });
    page.__latProbe = drain;
    page.__latProbeInfo = info;
    function remove() {
      if (page.__latProbe === drain) delete page.__latProbe;
      if (page.__latProbeInfo === info) delete page.__latProbeInfo;
    }
    this.finishProbe = () => {
      this.consumeLatency = undefined;
      finished = true;
      if (!messages.count && !frames.count) remove();
    };
  }

  private mergeHints(conn: number, hints: readonly HintEntry[]): void {
    this.latestHints = Object.freeze(hints);
    this.latestHintsConn = conn;
  }

  private mergePublications(values: PublishedValues): void {
    const entries = Object.entries(values);
    for (const [id, value] of entries) this.publications.set(id, value);
    for (const [id] of entries) {
      for (const listener of this.publicationListeners)
        this.notify(() => listener(id));
    }
  }

  private merge(frame: FrameSnapshot): void {
    this.wakePending = false;
    const { conn, seq, presentation, backing, sessionId = "" } = frame;
    const tMs = frame.tMs + this.offset;
    if (conn !== this.frame?.conn) {
      if (conn !== this.latestHintsConn) this.latestHints = NO_HINTS;
      this.backingInfo = null;
      this.pick = null;
      this.publications.clear();
      this.annotations.clear();
    }
    this.frame = { conn, seq, tMs, presentation, backing };
    this.backing = backing;
    if (frame.stats) this.latestStats = frame.stats;
    if (frame.backingInfo !== undefined) this.backingInfo = frame.backingInfo;
    if (frame.pick) this.pick = frame.pick;
    if (frame.hints) this.mergeHints(conn, frame.hints);
    if (frame.annotations) {
      this.annotations.clear();
      for (const [id, hits] of Object.entries(frame.annotations))
        this.annotations.set(id, new Map(hits));
    }
    if (frame.published) this.mergePublications(frame.published);
    if (
      presentation !== null &&
      sessionId !== null &&
      (sessionId !== this.reportedPresentation?.sessionId ||
        presentation[0] !== this.reportedPresentation.size[0] ||
        presentation[1] !== this.reportedPresentation.size[1])
    ) {
      this.reportedPresentation = { size: presentation, sessionId };
      this.notify(() =>
        this.options.onPresentation?.([...presentation], sessionId),
      );
    }

    const observer = this.options.pacingObserver;
    if (!observer) return;
    const arrival = (info: NonNullable<FrameSnapshot["arrivals"]>[number]) =>
      this.notify(() =>
        observer.onTransaction?.({
          ...info,
          arrivalMs: info.arrivalMs + this.offset,
        }),
      );
    const slot = (info: NonNullable<FrameSnapshot["slots"]>[number]) =>
      this.notify(() =>
        observer.onSlot?.({ ...info, t: info.t + this.offset }),
      );
    const present = () => {
      if (frame.present)
        this.notify(() => observer.onPresent?.({ ...frame.present!, tMs }));
    };
    if (frame.observerOrder) {
      let a = 0;
      let s = 0;
      for (const kind of frame.observerOrder) {
        if (kind === "arrival") arrival(frame.arrivals![a++]);
        else if (kind === "slot") slot(frame.slots![s++]);
        else present();
      }
    } else {
      frame.arrivals?.forEach(arrival);
      present();
      frame.slots?.forEach(slot);
    }
  }
}

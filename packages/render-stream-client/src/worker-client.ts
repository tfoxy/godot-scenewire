import {
  checkBooleanSetting,
  checkFrameCap,
  checkPacingSetter,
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
import { checkBackingScale, type RenderStreamBackingInfo } from "./core";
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
import type { RenderStreamStats, RenderStreamStatus } from "./loop";
import type { RenderStreamPacing } from "./pacing";
import {
  clientToPresentation,
  presentationToClient,
  readLayout,
} from "./pointer";
import {
  POINTER_TARGET_SOURCE,
  type PointerTargetSourceHolder,
} from "./pointer-targets";
import {
  type Command,
  type FrameSnapshot,
  type PlainOptions,
  type RenderStreamFallbackReason,
  type RenderStreamWorkerSetup,
  WORKER_PROTOCOL_VERSION,
  type Event as WorkerEvent,
} from "./worker-protocol";

export type {
  RenderStreamFallbackReason,
  RenderStreamWorkerSetup,
} from "./worker-protocol";

export interface RenderStreamWorkerClientOptions<I>
  extends RenderStreamClientOptions {
  /** Defaults to the worker. Select main for page-owned options such as custom transports. */
  receiverThread?: "worker" | "main";
  worker(): Worker;
  setup: RenderStreamWorkerSetup<I>;
  /** A structured-cloneable value supplied to setup in the selected receiver scope. */
  init: I;
}

export interface WorkerRenderStreamClient extends RenderStreamClient {
  receiverThread(): "pending" | "worker" | "main";
  fallbackReason(): RenderStreamFallbackReason | null;
}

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
  private resize: ResizeObserver | null = null;
  private resolution: MediaQueryList | null = null;
  private unlisten = false;
  private listeningForWake = false;
  private wakePending = false;
  private offset = 0;
  private frame: Pick<
    FrameSnapshot,
    "conn" | "seq" | "tMs" | "presentation" | "backing"
  > | null = null;
  private backing: [number, number] = [0, 0];
  private backingInfo: RenderStreamBackingInfo | null = null;
  private latestStats: RenderStreamStats | null = null;
  private latestHints: readonly HintEntry[] = NO_HINTS;
  private removeProbe: (() => void) | undefined;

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
      onHeldFrame: _heldFrame,
      receiverThread,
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
      this.sentEndpoint = this.absolute;
      this.sentLayout = this.layout();
      worker.postMessage({
        k: "init",
        v: WORKER_PROTOCOL_VERSION,
        core: absoluteCore(this.options.core, this.document.URL),
        endpoint: this.absolute,
        options: this.plain,
        layout: this.sentLayout,
        latProbe: this.probe,
        observe: {
          pacing: observer !== undefined,
          slots: observer?.onSlot !== undefined,
          hits: false,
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
    this.removeProbe?.();
    this.removeProbe = undefined;
    this.main?.dispose();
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
    if (this.disposed) return;
    this.plain.backingScale = scale;
    this.set({ k: "set", key: "setBackingScale", value: [scale] });
  }

  setStaticParticles(value: boolean): void {
    this.setBoolean("staticParticles", "setStaticParticles", value);
  }
  setStaticShaders(value: boolean): void {
    this.setBoolean("staticShaders", "setStaticShaders", value);
  }
  setDamageRedraw(value: boolean): void {
    this.setBoolean("damageRedraw", "setDamageRedraw", value);
  }
  setCoverTiles(value: boolean): void {
    this.setBoolean("coverTiles", "setCoverTiles", value);
  }

  private setBoolean(
    key: "staticParticles" | "staticShaders" | "damageRedraw" | "coverTiles",
    method:
      | "setStaticParticles"
      | "setStaticShaders"
      | "setDamageRedraw"
      | "setCoverTiles",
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

  stats(): Readonly<RenderStreamStats> {
    return (
      this.main?.stats() ??
      this.latestStats ??
      (this.disposed
        ? EMPTY_STATS
        : preConnectStats(
            this.plain.pacing ?? null,
            this.plain.creditStage,
            this.endpoint.protocol,
          ))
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
      readLayout(this.canvas, presentation, this.backing),
      x,
      y,
    );
  }

  presentationToCss(rect: Rect): Rect {
    if (this.main) return this.main.presentationToCss(rect);
    return presentationToClient(
      readLayout(this.canvas, this.frame?.presentation ?? null, this.backing),
      rect,
    );
  }

  // Worker hit queries require a synchronous pick snapshot on the page.
  toGame(x: number, y: number) {
    return this.main?.toGame(x, y) ?? null;
  }
  clientToGame(x: number, y: number) {
    return this.main?.clientToGame(x, y) ?? null;
  }
  [POINTER_TARGET_SOURCE]() {
    const source = (this.main as PointerTargetSourceHolder | null)?.[
      POINTER_TARGET_SOURCE
    ];
    if (!source)
      throw new TypeError(
        "pointerTargetResolver requires a main-thread receiver",
      );
    return source.call(this.main);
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
    this.main = createRenderStreamClient({
      ...this.plain,
      core,
      canvas: this.canvas,
      endpoint: this.endpoint,
      extensions: extensions ?? setup(init).extensions,
      transport,
      recorder,
      pacingObserver,
      onStatus: (status) => this.status(status),
      onHeldFrame: this.options.onHeldFrame,
    });
    this.thread = "main";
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
    this.postEndpoint();
    this.onResize();
    this.onVisibility();
    this.post({ k: "connect" });
  }

  private readonly onMessage = ({ data }: MessageEvent<WorkerEvent>): void => {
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
      case "status":
        this.latestStats = data.stats;
        if (data.status.kind === "streaming" && !data.status.firstFrame) {
          this.frame = null;
          this.latestHints = NO_HINTS;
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
      case "held-frame":
        this.notify(() => this.options.onHeldFrame?.(data.frame));
        break;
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
    this.terminal = { kind: "failed", reason: "receiver-worker", detail };
    this.status(this.terminal);
  }

  private status(status: RenderStreamStatus): void {
    if (this.disposed) return;
    // The facade already reported the initial boot on either receiver.
    if (status.kind === "connecting" && this.lastStatus?.kind === "connecting")
      return;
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
      this.failWorker(String(error));
    }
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
    this.clearTimer();
    this.pendingSetters.clear();
    if (!this.worker) return;
    this.worker.onmessage = null;
    this.worker.onerror = null;
    this.worker.onmessageerror = null;
    this.worker.terminate();
    this.worker = null;
  }

  private layout(): Layout {
    const { width, height } = this.canvas.getBoundingClientRect();
    return {
      css: [Math.round(width), Math.round(height)],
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
    const drain = () => ({
      origin: page.performance.timeOrigin,
      messages: messages.take(),
      frames: frames.take(),
    });
    const info = () => ({
      messages: messages.count,
      frames: frames.count,
      gpu_timer,
    });
    page.__latProbe = drain;
    page.__latProbeInfo = info;
    this.removeProbe = () => {
      this.consumeLatency = undefined;
      if (page.__latProbe === drain) delete page.__latProbe;
      if (page.__latProbeInfo === info) delete page.__latProbeInfo;
    };
  }

  private merge(frame: FrameSnapshot): void {
    this.wakePending = false;
    const { conn, seq, presentation, backing } = frame;
    const tMs = frame.tMs + this.offset;
    if (conn !== this.frame?.conn) {
      this.latestHints = NO_HINTS;
      this.backingInfo = null;
    }
    this.frame = { conn, seq, tMs, presentation, backing };
    this.backing = backing;
    if (frame.stats) this.latestStats = frame.stats;
    if (frame.backingInfo !== undefined) this.backingInfo = frame.backingInfo;
    if (frame.hints) this.latestHints = Object.freeze(frame.hints);
    if (frame.lat) this.consumeLatency?.(frame.lat);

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

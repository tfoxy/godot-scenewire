import { MessageChannel, type MessagePort } from "node:worker_threads";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import {
  createRenderStreamClient,
  EMPTY_STATS,
  pageClock,
  type RenderStreamClientOptions,
} from "../src/client";
import { RenderStreamEndpointError } from "../src/endpoint";
import type { HintEntry } from "../src/hints";
import { LAT_TIME_FIELDS, type LatFrame, type LatRows } from "../src/lat-probe";
import type { RenderStreamStatus } from "../src/loop";
import { pointerTargetResolver } from "../src/pointer-targets";
import {
  createRenderStreamWorkerClient,
  type RenderStreamFallbackReason,
  type RenderStreamWorkerClientOptions,
  type WorkerRenderStreamClient,
} from "../src/worker-client";
import type {
  Command,
  FrameSnapshot,
  Event as WorkerEvent,
} from "../src/worker-protocol";

vi.mock("../src/client", { spy: true });

const core = {
  glueUrl: "../glue.js",
  wasmUrl: "./core.wasm",
  buildUrl: "/build.json",
};
const endpoint = {
  url: "./stream",
  resourceBase: "./images",
  token: null,
  protocol: 18 as const,
  webTransport: { url: "https://wt.example.test/stream" },
};
const offscreen = { width: 300, height: 150 };
const firstFrame: FrameSnapshot = {
  k: "frame",
  conn: 1,
  seq: 4,
  tMs: 28,
  presentation: [1000, 500],
  backing: [200, 100],
};
const ready = (offset = 0): WorkerEvent => ({
  k: "ready",
  v: 1,
  timeOrigin: performance.timeOrigin + offset,
});

type Setup = RenderStreamWorkerClientOptions<{ game: string }>;
const clients: WorkerRenderStreamClient[] = [];
const workers: FakeWorker[] = [];
const resolutions: Array<{ query: string; media: EventTarget }> = [];
let transfer: ReturnType<typeof vi.fn>;
let triggerResize: () => void;
let disconnectResize: ReturnType<typeof vi.fn>;
let originalTransfer: PropertyDescriptor | undefined;
let readPageSize: { width: number; height: number };

class FakeWorker {
  onmessage: Worker["onmessage"] = null;
  onmessageerror: Worker["onmessageerror"] = null;
  onerror: Worker["onerror"] = null;
  readonly port: MessagePort;
  readonly host: MessagePort;
  readonly commands: Command[] = [];
  private readonly deliveries: (() => void)[] = [];

  constructor() {
    const { port1, port2 } = new MessageChannel();
    this.port = port1;
    this.host = port2;
    port1.on("message", (data: WorkerEvent) => {
      const done = this.deliveries.shift();
      try {
        this.onmessage?.call(
          this as unknown as Worker,
          { data } as MessageEvent,
        );
      } finally {
        done?.();
      }
    });
    port2.on("message", () => {});
    workers.push(this);
  }

  readonly postMessage = vi.fn(
    (message: Command, _transfer?: Transferable[]) => {
      this.commands.push(structuredClone(message));
      this.port.postMessage(message);
    },
  );

  event(event: WorkerEvent) {
    return new Promise<void>((resolve) => {
      this.deliveries.push(resolve);
      this.host.postMessage(event);
    });
  }

  readonly terminate = vi.fn(() => this.close());

  close(): void {
    this.port.close();
    this.host.close();
  }
}

function mainStub(options: RenderStreamClientOptions) {
  return {
    connect: vi.fn(() => {
      options.onStatus?.({ kind: "connecting" });
      options.onStatus?.({ kind: "connecting" });
    }),
    setEndpoint: vi.fn(),
    stats: () => EMPTY_STATS,
    cssToPresentation: () => null,
    presentationToCss: (rect) => rect,
    toGame: () => null,
    clientToGame: () => null,
    dispose: vi.fn(),
    recording: () => null,
    hints: () => [],
  } satisfies ReturnType<typeof createRenderStreamClient>;
}

beforeEach(() => {
  vi.clearAllMocks();
  vi.mocked(createRenderStreamClient).mockImplementation(mainStub);
  transfer = vi.fn(() => offscreen);
  originalTransfer = Object.getOwnPropertyDescriptor(
    HTMLCanvasElement.prototype,
    "transferControlToOffscreen",
  );
  Object.defineProperty(
    HTMLCanvasElement.prototype,
    "transferControlToOffscreen",
    {
      value: transfer,
      configurable: true,
    },
  );
  vi.stubGlobal("OffscreenCanvas", class {});
  vi.stubGlobal("Worker", class {});
  vi.stubGlobal("devicePixelRatio", 1);
  readPageSize = { width: 100, height: 100 };
  disconnectResize = vi.fn();
  vi.stubGlobal(
    "ResizeObserver",
    class {
      constructor(callback: () => void) {
        triggerResize = callback;
      }
      observe() {}
      disconnect = disconnectResize;
    },
  );
  vi.stubGlobal("matchMedia", (query: string) => {
    const media = new EventTarget();
    resolutions.push({ query, media });
    return media;
  });
});

afterEach(() => {
  for (const client of clients.splice(0)) client.dispose();
  for (const worker of workers.splice(0)) worker.close();
  resolutions.length = 0;
  if (originalTransfer)
    Object.defineProperty(
      HTMLCanvasElement.prototype,
      "transferControlToOffscreen",
      originalTransfer,
    );
  else
    Reflect.deleteProperty(
      HTMLCanvasElement.prototype,
      "transferControlToOffscreen",
    );
  vi.unstubAllGlobals();
  vi.restoreAllMocks();
  history.replaceState(null, "", location.pathname);
});

function launch(options: Partial<Setup> = {}) {
  const fake = new FakeWorker();
  const worker = vi.fn(() => fake as unknown as Worker);
  const onStatus = vi.fn<(status: RenderStreamStatus) => void>();
  const extensions = [{ id: "page-extension" }];
  const setup = vi.fn(() => ({ extensions }));
  const canvas = options.canvas ?? document.createElement("canvas");
  Object.defineProperties(canvas, {
    clientWidth: { get: () => readPageSize.width },
    clientHeight: { get: () => readPageSize.height },
  });
  canvas.getBoundingClientRect = () =>
    new DOMRect(0, 0, readPageSize.width, readPageSize.height);
  const config: Setup = {
    canvas,
    core,
    endpoint,
    worker,
    onStatus,
    setup,
    init: { game: "demo" },
    ...options,
  };
  const client = createRenderStreamWorkerClient(config);
  clients.push(client);
  return { client, config, canvas, fake, worker, onStatus, setup, extensions };
}

function captureTimers() {
  const callbacks = new Map<number, { fn: () => void; ms: number }>();
  let id = 0;
  const start = vi
    .spyOn(pageClock, "setTimeout")
    .mockImplementation((fn, ms) => {
      callbacks.set(++id, { fn, ms });
      return id;
    });
  vi.spyOn(pageClock, "clearTimeout").mockImplementation((n) => {
    callbacks.delete(n);
  });
  return { callbacks, start };
}

it("delivers the held frame without posting its callback to the worker", async () => {
  const onHeldFrame = vi.fn<NonNullable<Setup["onHeldFrame"]>>();
  const { client, fake } = launch({ snapshotOnEnd: true, onHeldFrame });
  client.connect();
  expect(fake.commands[0]).toMatchObject({
    k: "init",
    options: { snapshotOnEnd: true },
    observe: { heldFrame: true },
  });
  await fake.event(ready());
  const frame = {
    seq: 9,
    hostFrame: 10,
    width: 1,
    height: 1,
    rgba: Uint8Array.of(1, 2, 3, 4),
  };
  await fake.event({ k: "held-frame", frame });
  expect(onHeldFrame).toHaveBeenCalledOnce();
  const { rgba, ...facts } = onHeldFrame.mock.calls[0][0];
  expect(facts).toEqual({ seq: 9, hostFrame: 10, width: 1, height: 1 });
  expect([...rgba]).toEqual([1, 2, 3, 4]);
  client.dispose();
  await fake.event({ k: "held-frame", frame });
  expect(onHeldFrame).toHaveBeenCalledTimes(1);
});

describe("worker fallback on an untouched canvas", () => {
  const failures: Array<
    [
      RenderStreamFallbackReason,
      (
        handle: ReturnType<typeof launch>,
        timers: ReturnType<typeof captureTimers>,
      ) => void | Promise<void>,
    ]
  > = [
    ["no-offscreen", () => {}],
    [
      "worker-start",
      ({ worker, fake }) => {
        expect(worker).toHaveBeenCalledOnce();
        fake.onerror?.(new ErrorEvent("error"));
      },
    ],
    [
      "worker-timeout",
      (_, { callbacks }) => {
        [...callbacks.values()][0].fn();
      },
    ],
    [
      "worker-core-load",
      ({ fake }) =>
        fake.event({
          k: "refused",
          reason: "worker-core-load",
          detail: "bad load",
        }),
    ],
    [
      "worker-no-raf",
      ({ fake }) =>
        fake.event({ k: "refused", reason: "worker-no-raf", detail: "no rAF" }),
    ],
    [
      "no-offscreen-webgl2",
      ({ fake }) =>
        fake.event({
          k: "refused",
          reason: "no-offscreen-webgl2",
          detail: "no GL",
        }),
    ],
    ["transfer-failed", ({ fake }) => fake.event(ready())],
  ];

  it.each(
    failures,
  )("falls back with %s and reports one connecting status", async (reason, fail) => {
    const timers = captureTimers();
    if (reason === "no-offscreen") vi.stubGlobal("Worker", undefined);
    if (reason === "transfer-failed")
      transfer.mockImplementation(() => {
        throw new DOMException("already in use");
      });
    const handle = launch({ coreLoadTimeoutMs: 32 });
    const {
      client,
      canvas,
      worker,
      fake,
      setup,
      config,
      onStatus,
      extensions,
    } = handle;
    const getContext = vi.spyOn(canvas, "getContext");
    expect(client.receiverThread()).toBe(
      reason === "no-offscreen" ? "main" : "pending",
    );
    expect(worker).not.toHaveBeenCalled();
    client.connect();
    if (reason !== "no-offscreen") {
      expect(timers.start).toHaveBeenCalledWith(expect.any(Function), 2032);
      expect(setup).not.toHaveBeenCalled();
    }
    expect(transfer).not.toHaveBeenCalled();
    await fail(handle, timers);
    expect(client.receiverThread()).toBe("main");
    expect(client.fallbackReason()).toBe(reason);
    expect(setup).toHaveBeenCalledExactlyOnceWith(config.init);
    expect(createRenderStreamClient).toHaveBeenCalledExactlyOnceWith(
      expect.objectContaining({ canvas, extensions }),
    );
    expect(onStatus.mock.calls).toEqual([[{ kind: "connecting" }]]);
    expect(getContext).not.toHaveBeenCalled();
    expect(transfer).toHaveBeenCalledTimes(
      reason === "transfer-failed" ? 1 : 0,
    );
    expect(fake.commands.some((command) => command.k === "canvas")).toBe(false);
    expect(fake.terminate).toHaveBeenCalledTimes(
      reason === "no-offscreen" ? 0 : 1,
    );
  });

  it("handles a throwing worker factory and a pre-ready message error", () => {
    const throwing = vi.fn<() => Worker>(() => {
      throw new Error("factory unavailable");
    });
    const first = launch({ worker: throwing });
    first.client.connect();
    expect(first.client.fallbackReason()).toBe("worker-start");
    const second = launch();
    second.client.connect();
    second.fake.onmessageerror?.call(
      second.fake as unknown as Worker,
      new MessageEvent("messageerror"),
    );
    expect(second.client.fallbackReason()).toBe("worker-start");
    expect(transfer).not.toHaveBeenCalled();
  });

  it("honors explicit main mode and rejects page callbacks and objects in worker mode", () => {
    const transport = vi.fn();
    const explicit = launch({ receiverThread: "main", transport });
    explicit.client.connect();
    expect(explicit.client.receiverThread()).toBe("main");
    expect(explicit.client.fallbackReason()).toBeNull();
    expect(explicit.worker).not.toHaveBeenCalled();
    expect(createRenderStreamClient).toHaveBeenCalledWith(
      expect.objectContaining({ transport }),
    );
    for (const forbidden of [
      { transport },
      { recorder: {} },
      { extensions: [] },
      { audio: {} },
    ])
      expect(() =>
        createRenderStreamWorkerClient({
          ...explicit.config,
          ...forbidden,
          receiverThread: "worker",
        }),
      ).toThrow(TypeError);
  });
});

it("posts absolute core and endpoint URLs from the owning document", async () => {
  const owner = document.implementation.createHTMLDocument();
  vi.spyOn(owner, "URL", "get").mockReturnValue(
    "https://owner.example.test/games/view/index.html?setting=1",
  );
  expect(owner.URL).not.toBe(location.href);
  const { client, fake, setup } = launch({
    canvas: owner.createElement("canvas"),
  });
  expect(client.stats()).toMatchObject({
    creditStage: "applied",
    draws: 0,
    pacing: null,
  });
  client.connect();
  expect(fake.commands).toEqual([
    expect.objectContaining({
      k: "init",
      core: {
        glueUrl: "https://owner.example.test/games/glue.js",
        wasmUrl: "https://owner.example.test/games/view/core.wasm",
        buildUrl: "https://owner.example.test/build.json",
      },
      endpoint: {
        ...endpoint,
        url: "wss://owner.example.test/games/view/stream",
        resourceBase: "https://owner.example.test/games/view/images",
      },
    }),
  ]);
  client.setEndpoint({ ...endpoint, url: "../new", resourceBase: "" });
  await fake.event(ready());
  expect(fake.commands.slice(1)).toEqual([
    { k: "canvas", canvas: offscreen },
    {
      k: "endpoint",
      endpoint: {
        ...endpoint,
        url: "wss://owner.example.test/games/new",
        resourceBase: "https://owner.example.test",
      },
    },
    expect.objectContaining({ k: "visible" }),
    { k: "connect" },
  ]);
  expect(fake.postMessage).toHaveBeenCalledWith(
    { k: "canvas", canvas: offscreen },
    [offscreen],
  );
  expect(setup).not.toHaveBeenCalled();
  expect(client.receiverThread()).toBe("worker");
});

it("validates setters locally and forwards layout, DPR, visibility and coalesced wake", async () => {
  const { client, fake, canvas } = launch();
  expect(() => client.setPacing?.("invalid" as "saver")).toThrow(TypeError);
  expect(() => client.setFrameCap?.("automatic", { motionPx: -1 })).toThrow(
    TypeError,
  );
  expect(() => client.setDrawBatching?.(1.2)).toThrow(TypeError);
  expect(() => client.setBackingScale?.(0)).toThrow(TypeError);
  expect(() => client.setCoverTiles?.(1 as unknown as boolean)).toThrow(
    TypeError,
  );
  expect(() => client.setEndpoint({ ...endpoint, url: "" })).toThrow(
    RenderStreamEndpointError,
  );
  expect(fake.commands).toHaveLength(0);

  client.connect();
  client.setPacing?.("saver");
  client.setFrameCap?.("automatic", { motionPx: 2 });
  client.setFrameCap?.("automatic");
  expect(fake.commands).toEqual([
    expect.objectContaining({
      k: "init",
      layout: { css: [100, 100], dprMilli: 1000 },
    }),
  ]);
  await fake.event(ready());
  expect(fake.commands).toContainEqual({
    k: "set",
    key: "setPacing",
    value: ["saver"],
  });
  expect(fake.commands).toContainEqual({
    k: "set",
    key: "setFrameCap",
    value: ["automatic", { motionPx: 2 }],
  });

  readPageSize = { width: 120, height: 90 };
  triggerResize();
  vi.stubGlobal("devicePixelRatio", 1.5);
  resolutions[0].media.dispatchEvent(new Event("change"));
  expect(resolutions.map(({ query }) => query)).toEqual([
    "(resolution: 1dppx)",
    "(resolution: 1.5dppx)",
  ]);
  const visibility = vi.spyOn(canvas.ownerDocument, "visibilityState", "get");
  visibility.mockReturnValue("hidden");
  canvas.ownerDocument.dispatchEvent(new Event("visibilitychange"));
  visibility.mockReturnValue("visible");
  canvas.ownerDocument.dispatchEvent(new Event("visibilitychange"));
  expect(fake.commands.slice(-4)).toEqual([
    { k: "layout", css: [120, 90], dprMilli: 1000 },
    { k: "layout", css: [120, 90], dprMilli: 1500 },
    { k: "visible", visible: false },
    { k: "visible", visible: true },
  ]);
  canvas.ownerDocument.dispatchEvent(new Event("pointermove"));
  canvas.ownerDocument.dispatchEvent(new Event("keydown"));
  client.wake?.();
  expect(fake.commands.filter(({ k }) => k === "wake")).toHaveLength(1);
  await fake.event(firstFrame);
  client.wake?.();
  expect(fake.commands.filter(({ k }) => k === "wake")).toHaveLength(2);
  client.setFrameCap?.("off");
  await fake.event(firstFrame);
  client.wake?.();
  canvas.ownerDocument.dispatchEvent(new Event("wheel"));
  expect(fake.commands.filter(({ k }) => k === "wake")).toHaveLength(2);
  client.dispose();
  expect(disconnectResize).toHaveBeenCalledOnce();
  visibility.mockReturnValue("hidden");
  canvas.ownerDocument.dispatchEvent(new Event("visibilitychange"));
  expect(fake.commands.at(-1)).toEqual({ k: "dispose" });
  await fake.event({ k: "disposed", stats: EMPTY_STATS });
});

it("merges latest frame geometry, preserves optional copies and translates observer and latency clocks", async () => {
  history.replaceState(null, "", "?latProbe=1");
  const observed: unknown[] = [];
  const { client, fake, canvas } = launch({
    resourceHints: true,
    pacingObserver: {
      onTransaction(info) {
        observed.push(info);
        throw new Error("consumer failure");
      },
      onPresent(info) {
        observed.push(info);
      },
      onSlot(info) {
        observed.push(info);
      },
    },
  });
  canvas.style.objectFit = "contain";
  client.connect();
  expect(fake.commands[0]).toMatchObject({
    latProbe: true,
    observe: { pacing: true, slots: true },
  });
  await fake.event(ready(800));
  expect(client.getBackingScale?.()).toBeNull();
  expect(client.toGame(0, 0)).toBeNull();
  expect(client.clientToGame(0, 0)).toBeNull();
  expect(() => pointerTargetResolver(client)).toThrow(TypeError);
  const width = vi.spyOn(canvas, "width", "get").mockImplementation(() => {
    throw new Error("page backing read");
  });
  const height = vi.spyOn(canvas, "height", "get").mockImplementation(() => {
    throw new Error("page backing read");
  });
  const backingInfo = {
    scale: 0.2,
    backingWidth: 200,
    backingHeight: 100,
    presentationWidth: 1000,
    presentationHeight: 500,
  };
  const hint = { key: "next" } as unknown as HintEntry;
  const allTimes = Object.fromEntries(
    LAT_TIME_FIELDS.map((name, i) => [name, i]),
  );
  const latFrame = {
    ...allTimes,
    gpu_ms: 2,
    exec_issue_ms: 1.5,
    t_draw1: null,
  } as unknown as LatFrame;
  await fake.event({
    ...firstFrame,
    backingInfo,
    stats: { ...EMPTY_STATS, draws: 7 },
    hints: [hint],
    slots: [{ k: 2, t: 27, missed: true, stale: false }],
    arrivals: [{ seq: 4, frame: 2, arrivalMs: 24, tUs: 4321 }],
    present: { seqs: [4], newestSeq: 4 },
    observerOrder: ["arrival", "slot", "present"],
    lat: {
      origin: performance.timeOrigin + 800,
      messages: [],
      frames: [latFrame],
      gpu_timer: true,
    },
  });
  await fake.event({
    ...firstFrame,
    seq: 5,
    presentation: [100, 200],
    backing: [100, 200],
  });
  expect(client.cssToPresentation(25, 50)).toEqual({ x: 0, y: 100 });
  expect(client.cssToPresentation(24, 50)).toBeNull();
  expect(client.presentationToCss({ x: 0, y: 0, w: 100, h: 200 })).toEqual({
    x: 25,
    y: 0,
    w: 50,
    h: 100,
  });
  expect(width).not.toHaveBeenCalled();
  expect(height).not.toHaveBeenCalled();
  expect(client.stats().draws).toBe(7);
  expect(client.hints()).toEqual([hint]);
  expect(Object.isFrozen(client.hints())).toBe(true);
  expect(client.getBackingScale?.()).toEqual(backingInfo);
  expect(observed).toEqual([
    { seq: 4, frame: 2, arrivalMs: 824, tUs: 4321 },
    { k: 2, t: 827, missed: true, stale: false },
    { seqs: [4], newestSeq: 4, tMs: 828 },
  ]);
  const page = window as Window & {
    __latProbe(): LatRows;
    __latProbeInfo(): unknown;
  };
  expect(page.__latProbeInfo()).toEqual({
    messages: 0,
    frames: 1,
    gpu_timer: true,
  });
  expect(page.__latProbe()).toEqual({
    origin: performance.timeOrigin,
    messages: [],
    frames: [
      {
        ...Object.fromEntries(
          LAT_TIME_FIELDS.map((name, i) => [name, i + 800]),
        ),
        t_draw1: null,
        gpu_ms: 2,
        exec_issue_ms: 1.5,
      },
    ],
  });
  expect(page.__latProbe().frames).toEqual([]);
  await fake.event({ ...firstFrame, conn: 2, presentation: null });
  expect(client.getBackingScale?.()).toBeNull();
  expect(client.hints()).toEqual([]);
  expect(client.cssToPresentation(25, 50)).toBeNull();
});

it("terminates before ready and awaits final stats or the disposal deadline after transfer", async () => {
  const { callbacks } = captureTimers();
  const idle = launch();
  idle.client.dispose();
  idle.client.connect();
  expect(idle.worker).not.toHaveBeenCalled();

  const before = launch();
  before.client.connect();
  before.client.dispose();
  expect(before.fake.terminate).toHaveBeenCalledOnce();
  expect(before.fake.commands.map(({ k }) => k)).toEqual(["init"]);
  expect(transfer).not.toHaveBeenCalled();

  const live = launch();
  live.client.connect();
  await live.fake.event(ready());
  live.client.dispose();
  live.client.dispose();
  expect(live.fake.terminate).not.toHaveBeenCalled();
  expect([...callbacks.values()].map(({ ms }) => ms)).toEqual([1000]);
  await live.fake.event({
    k: "status",
    status: { kind: "ended" },
    stats: EMPTY_STATS,
  });
  expect(live.onStatus).toHaveBeenCalledTimes(1);
  await live.fake.event({
    k: "disposed",
    stats: { ...EMPTY_STATS, draws: 13 },
  });
  expect(live.client.stats().draws).toBe(13);
  expect(live.fake.terminate).toHaveBeenCalledOnce();
  expect(callbacks.size).toBe(0);

  const stalled = launch();
  stalled.client.connect();
  await stalled.fake.event(ready());
  stalled.client.dispose();
  [...callbacks.values()][0].fn();
  expect(stalled.fake.terminate).toHaveBeenCalledOnce();
});

it("forwards a stream retry but makes post-transfer worker errors terminal", async () => {
  const { client, fake, onStatus } = launch();
  client.connect();
  await fake.event(ready());
  await fake.event({
    k: "status",
    status: {
      kind: "failed",
      reason: "live-connect-failed",
      detail: "host unavailable",
    },
    stats: EMPTY_STATS,
  });
  client.connect();
  expect(fake.commands.filter(({ k }) => k === "connect")).toHaveLength(2);
  fake.onerror?.(new ErrorEvent("error", { message: "worker gone" }));
  client.connect();
  expect(onStatus.mock.calls.slice(-2)).toEqual(
    Array.from({ length: 2 }, () => [
      { kind: "failed", reason: "receiver-worker", detail: "worker gone" },
    ]),
  );
  expect(fake.commands.filter(({ k }) => k === "connect")).toHaveLength(2);
  expect(fake.terminate).toHaveBeenCalledOnce();
  expect(client.receiverThread()).toBe("worker");
  expect(client.fallbackReason()).toBeNull();
  expect(createRenderStreamClient).not.toHaveBeenCalled();
});

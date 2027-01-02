import { MessageChannel, type MessagePort } from "node:worker_threads";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import {
  createRenderStreamClient,
  EMPTY_STATS,
  pageClock,
  type RenderStreamClientOptions,
} from "../src/client";
import { RenderStreamEndpointError } from "../src/endpoint";
import { type Affine2D, IDENTITY, type ItemMeta } from "../src/extensions";
import type { HintEntry } from "../src/hints";
import { LAT_TIME_FIELDS, type LatFrame, type LatRows } from "../src/lat-probe";
import type { RenderStreamStatus } from "../src/loop";
import {
  coreItemQuery,
  POINTER_TARGET_ANNOTATION,
  POINTER_TARGET_SOURCE,
  pointerTargetResolver,
} from "../src/pointer-targets";
import { ResourceMemory } from "../src/resource-memory";
import type { SplitExtension } from "../src/worker-client";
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
import drawnProxy from "./fixtures/pick-snapshot/drawn-proxy.json";
import drawnSingular from "./fixtures/pick-snapshot/drawn-singular.json";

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
  protocol: 24 as const,
  webTransport: { url: "https://wt.example.test/stream" },
};
const offscreen = { width: 300, height: 150 };
const firstFrame: FrameSnapshot = {
  k: "frame",
  conn: 1,
  seq: 4,
  sessionId: "initial",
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
    noteLocalInput: vi.fn(),
    setDamageLimits: vi.fn(),
    setPictureTurn: vi.fn(),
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

it("resolves transcoder URLs before posting them to the receiver worker", () => {
  const { client, fake } = launch({
    textureTranscoder: { wasmUrl: "./textures/basis_transcoder.wasm" },
  });
  client.connect();
  expect(fake.commands[0]).toMatchObject({
    k: "init",
    options: {
      textureTranscoder: {
        wasmUrl: new URL("./textures/basis_transcoder.wasm", document.baseURI)
          .href,
        workerUrl: new URL("./textures/basis-worker.js", document.baseURI).href,
      },
    },
  });
});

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
    client.setPictureTurn!(1);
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
    expect(
      vi.mocked(createRenderStreamClient).mock.results[0].value.setPictureTurn,
    ).toHaveBeenCalledWith(1);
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

  it("takes a resource memory for the main receiver and refuses it in worker mode", () => {
    const resourceMemory = new ResourceMemory({ maxBytes: 1 });
    launch({ receiverThread: "main", resourceMemory });
    expect(createRenderStreamClient).toHaveBeenCalledWith(
      expect.objectContaining({ resourceMemory }),
    );
    expect(() => launch({ resourceMemory })).toThrow(
      "worker mode does not support resourceMemory",
    );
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

it.each([
  undefined,
  false,
  true,
])("posts the low-latency canvas option in worker init (lowLatencyCanvas=%s)", (lowLatencyCanvas) => {
  const options = lowLatencyCanvas === undefined ? {} : { lowLatencyCanvas };
  const { client, fake } = launch(options);
  client.connect();
  const [init] = fake.commands;
  expect(init.k).toBe("init");
  if (init.k === "init") expect(init.options).toEqual(options);
});

it.each([
  true,
  false,
])("posts local input without a page timestamp only when lowLatencyCanvas is enabled (%s)", async (lowLatencyCanvas) => {
  const { client, fake } = launch({ lowLatencyCanvas });
  client.connect();
  await fake.event(ready());
  const before = fake.commands.length;
  client.noteLocalInput?.();
  expect(fake.commands.slice(before)).toEqual(
    lowLatencyCanvas ? [{ k: "noteLocalInput" }] : [],
  );
});

it("posts the fence options and queues a gate change during worker startup", async () => {
  const { client, fake } = launch({
    lowLatencyCanvas: true,
    lowLatencyGate: false,
    measureGpuLag: true,
  });
  client.connect();
  expect(fake.commands[0]).toMatchObject({
    k: "init",
    options: {
      lowLatencyCanvas: true,
      lowLatencyGate: false,
      measureGpuLag: true,
    },
  });
  client.setLowLatencyGate?.(true);
  await fake.event(ready());
  expect(fake.commands).toContainEqual({
    k: "set",
    key: "setLowLatencyGate",
    value: [true],
  });
});

it("posts damage limits in worker init, validates the setter and queues it during startup", async () => {
  const { client, fake } = launch({ damageLimits: { callsMax: null } });
  expect(() => client.setDamageLimits?.({ regionsMax: 0 })).toThrow(
    /regionsMax must be an integer in 1\.\.64/,
  );
  expect(() =>
    client.setDamageLimits?.({ areaMax: Number.POSITIVE_INFINITY }),
  ).toThrow(TypeError);
  client.connect();
  expect(fake.commands[0]).toMatchObject({
    k: "init",
    options: { damageLimits: { callsMax: null } },
  });
  const limits = { regionsMax: 1, areaMax: 0.3 };
  client.setDamageLimits?.(limits);
  limits.regionsMax = 9;
  await fake.event(ready());
  expect(fake.commands).toContainEqual({
    k: "set",
    key: "setDamageLimits",
    value: [{ regionsMax: 1, areaMax: 0.3 }],
  });
  client.setDamageLimits?.(null);
  expect(fake.commands.at(-1)).toEqual({
    k: "set",
    key: "setDamageLimits",
    value: [null],
  });
});

it("rejects invalid damage limits before starting a worker", () => {
  expect(() => launch({ damageLimits: { callsMax: 0 } })).toThrow(
    /callsMax must be positive, Infinity or null/,
  );
});

it("forwards damage limits to the main-thread receiver in main mode", () => {
  const { client } = launch({ receiverThread: "main" });
  client.setDamageLimits?.({ regionsMax: 4 });
  expect(
    vi.mocked(createRenderStreamClient).mock.results[0]?.value.setDamageLimits,
  ).toHaveBeenCalledExactlyOnceWith({ regionsMax: 4 });
});

it("forwards local input to the main-thread receiver in main mode", () => {
  const { client } = launch({ receiverThread: "main", lowLatencyCanvas: true });
  client.connect();
  client.noteLocalInput?.();
  expect(
    vi.mocked(createRenderStreamClient).mock.results[0]?.value.noteLocalInput,
  ).toHaveBeenCalledOnce();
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
    lowLatencyCanvas: false,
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

it("forwards a background toggle after sending the off option to the worker", async () => {
  const { client, fake } = launch({ staticBackground: false });
  client.connect();
  expect(fake.commands[0]).toMatchObject({
    k: "init",
    options: { staticBackground: false },
  });
  client.setStaticBackground?.(true);
  await fake.event(ready());
  expect(fake.commands).toContainEqual({
    k: "set",
    key: "setStaticBackground",
    value: [true],
  });
  client.setStaticBackground?.(false);
  expect(fake.commands).toContainEqual({
    k: "set",
    key: "setStaticBackground",
    value: [false],
  });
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

it("reports the worker's drawn presentation after updating pointer layout", async () => {
  const onPresentation = vi.fn(() => client.cssToPresentation(50, 50));
  const { client, fake } = launch({ onPresentation });
  client.connect();
  expect(fake.commands.at(0)).toMatchObject({ k: "init" });
  await fake.event(ready());
  expect(fake.commands.find(({ k }) => k === "canvas")).toBeDefined();
  await fake.event({ ...firstFrame, seq: null, sessionId: null });
  expect(onPresentation).not.toHaveBeenCalled();
  await fake.event(firstFrame);
  expect(onPresentation).toHaveBeenLastCalledWith([1000, 500], "initial");
  expect(onPresentation).toHaveLastReturnedWith({ x: 500, y: 250 });
  await fake.event({ ...firstFrame, seq: 5 });
  expect(onPresentation).toHaveBeenCalledOnce();
  await fake.event({
    ...firstFrame,
    conn: 3,
    seq: 1,
    sessionId: "same-size",
  });
  expect(onPresentation).toHaveBeenCalledTimes(2);
  expect(onPresentation).toHaveBeenLastCalledWith([1000, 500], "same-size");
  await fake.event({
    ...firstFrame,
    conn: 4,
    seq: 1,
    sessionId: "resized",
    presentation: [300, 900],
    backing: [100, 300],
  });
  expect(onPresentation).toHaveBeenLastCalledWith([300, 900], "resized");
  expect(onPresentation).toHaveLastReturnedWith({ x: 150, y: 450 });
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
  const damageFrame = {
    t: 21,
    mode: 1,
    reason: 100,
    permille: 1000,
    regions: 1,
    drawCalls: 40,
    screenCopies: 0,
    surfacePasses: 2,
    trigger: [1, 7, 2],
  };
  const latFrame = {
    ...allTimes,
    gpu_ms: 2,
    exec_issue_ms: 1.5,
    t_draw1: null,
  } as unknown as LatFrame;
  await fake.event({
    ...firstFrame,
    backingInfo,
    stats: {
      ...EMPTY_STATS,
      draws: 7,
      lowLatencyCanvas: true,
      lowLatencyGateSkips: 2,
      lowLatencyGateInputBypasses: 1,
      lowLatencyFenceLag: { p50: 2, p95: 3, max: 4, n: 5 },
      lowLatencyFenceDropped: 6,
      damageReasonCounts: { 4: 2, 100: 1 },
      damageFrames: [damageFrame],
    },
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
  expect(client.stats()).toMatchObject({
    draws: 7,
    lowLatencyCanvas: true,
    lowLatencyGateSkips: 2,
    lowLatencyGateInputBypasses: 1,
    lowLatencyFenceLag: { p50: 2, p95: 3, max: 4, n: 5 },
    lowLatencyFenceDropped: 6,
    damageReasonCounts: { 4: 2, 100: 1 },
    damageFrames: [damageFrame],
  });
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

it("picks the held picture through DOM layout and clears it at a new connection", async () => {
  const onHeldFrame = vi.fn<NonNullable<Setup["onHeldFrame"]>>();
  const { client, fake, canvas } = launch({ onHeldFrame, holdAtSeq: 9 });
  canvas.style.objectFit = "contain";
  client.connect();
  expect(fake.commands[0]).toMatchObject({ observe: { hits: true } });
  await fake.event(ready());
  const expected = {
    item: 21,
    point: { x: 28, y: 19 },
    drawn: { x: 32, y: 22 },
  };
  let heldPoint: ReturnType<typeof client.clientToGame> = null;
  onHeldFrame.mockImplementation(() => {
    heldPoint = client.clientToGame(20, 26.25);
  });
  const { u32, f32 } = drawnProxy;
  await fake.event({
    ...firstFrame,
    seq: 9,
    presentation: [160, 120],
    backing: [160, 120],
    pick: {
      order: "drawn",
      ratio: [1, 1],
      u32: Uint32Array.from(u32),
      f32: Float32Array.from(f32),
    },
  });
  await fake.event({
    k: "held-frame",
    frame: {
      seq: 9,
      hostFrame: 10,
      width: 1,
      height: 1,
      rgba: new Uint8Array(4),
    },
  });
  expect(onHeldFrame).toHaveBeenCalledOnce();
  expect(heldPoint).toEqual(expected);
  expect(client.toGame(32, 22)).toEqual(expected);
  expect(client.clientToGame(20, 12)).toBeNull();
  await fake.event({
    ...firstFrame,
    seq: 9,
    presentation: [160, 120],
    backing: [160, 120],
  });
  expect(client.clientToGame(20, 26.25)).toEqual(expected);
  await fake.event({ ...firstFrame, conn: 2 });
  expect(client.toGame(32, 22)).toBeNull();
});

it("resolves worker targets against the same held frame as the live main query", async () => {
  const parent = 20;
  const meta: ItemMeta = {
    id: parent,
    node: true,
    path: ".",
    scene: "res://control.tscn",
    instanceId: "18446744073709551615",
    groups: [],
    meta: {},
  };
  const query = {
    ...coreItemQuery(() => ({
      queryItem: (id) =>
        id === 22 ? [parent, 1, 0] : [-1, 1, 1, 2, 0, 0, 4, 10, 6],
      hitTest: (x, y) => (x === 32 && y === 22 ? 22 : null),
      queryChildren: () => new Uint32Array(0),
      itemVisible: () => true,
      queryControlRect: () => [],
      querySubtreeRect: () => [],
    })),
    meta: (id: number) => (id === parent ? meta : null),
  };
  let drawnSeq = 9;
  vi.mocked(createRenderStreamClient).mockImplementation((options) => ({
    ...mainStub(options),
    [POINTER_TARGET_SOURCE]: () => ({
      cssToPresentation: (x: number, y: number) =>
        y < 12.5 || y > 87.5 ? null : { x: x * 1.6, y: (y - 12.5) * 1.6 },
      query: () => query,
      effective: (id: number): Affine2D =>
        id === parent ? [1, 0, 0, 1, 8, -4] : IDENTITY,
      drawnSeq: () => drawnSeq,
    }),
  }));
  const climb = vi.fn((hit: number) => (hit === 22 ? parent : null));
  const main = launch({
    receiverThread: "main",
    setup: () => ({
      extensions: [],
      pointerTargets: { climb },
    }),
  });
  const resolveMain = pointerTargetResolver(main.client);
  const { client, fake, canvas, setup } = launch({ holdAtSeq: 9 });
  canvas.style.objectFit = "contain";
  client.connect();
  await fake.event(ready());
  expect(() => pointerTargetResolver(client)).toThrow(
    "declare pointerTargets in the worker setup",
  );
  await fake.event({ k: "pointer-targets" });
  expect(setup).not.toHaveBeenCalled();
  const resolveWorker = pointerTargetResolver(client);
  expect(resolveWorker(20, 26.25)).toBeNull();

  const frame: FrameSnapshot = {
    ...firstFrame,
    seq: drawnSeq,
    presentation: [160, 120],
    backing: [160, 120],
  };
  await fake.event({
    ...frame,
    pick: {
      order: "drawn",
      ratio: [1, 1],
      u32: Uint32Array.from(drawnSingular.u32),
      f32: Float32Array.from(drawnSingular.f32),
    },
    annotations: {
      "scenewire.pointerTarget": [
        [
          22,
          {
            key: parent,
            identity: {
              item: parent,
              path: ".",
              scene: meta.scene,
              instanceId: meta.instanceId,
            },
            inv: [0.5, 0, 0, 0.25, -9, -0.5],
          },
        ],
      ],
    },
  });
  expect(client.clientToGame(20, 26.25)).toBeNull();
  expect(resolveWorker(20, 26.25)).toEqual({
    key: parent,
    identity: {
      item: parent,
      path: ".",
      scene: meta.scene,
      instanceId: meta.instanceId,
    },
    local: { x: 7, y: 5 },
    frame: 9,
  });
  for (const [x, y] of [
    [20, 26.25],
    [20, 12],
    [50, 50],
  ])
    expect(resolveWorker(x, y)).toEqual(resolveMain(x, y));
  expect(climb).toHaveBeenCalledWith(22, query);
  drawnSeq = 10;
  await fake.event({ ...frame, seq: drawnSeq });
  expect(resolveWorker(20, 26.25)).toEqual(resolveMain(20, 26.25));

  await fake.event({ ...frame, conn: 2 });
  expect(resolveWorker(20, 26.25)).toBeNull();
});

it("maps turned worker pointer targets to the frame snapshot's drawn sequence and updates hello layout", async () => {
  const { client, fake, canvas } = launch();
  readPageSize = { width: 160, height: 120 };
  canvas.getBoundingClientRect = () => new DOMRect(0, 0, 120, 160);
  canvas.style.objectFit = "contain";
  expect(() => client.setPictureTurn!(4 as never)).toThrow(TypeError);
  client.setPictureTurn!(1);
  client.connect();
  expect(fake.commands[0]).toMatchObject({
    k: "init",
    layout: { css: [160, 120] },
  });
  await fake.event(ready());
  await fake.event({ k: "pointer-targets" });
  await fake.event({
    ...firstFrame,
    seq: 1,
    present: { seqs: [], newestSeq: 2 },
    presentation: [160, 120],
    backing: [160, 120],
    pick: {
      order: "drawn",
      ratio: [1, 1],
      u32: Uint32Array.from(drawnSingular.u32),
      f32: Float32Array.from(drawnSingular.f32),
    },
    annotations: {
      [POINTER_TARGET_ANNOTATION]: [
        [22, { key: 22, identity: { item: 22 }, inv: IDENTITY }],
      ],
    },
  });

  expect(client.cssToPresentation(98, 32)).toEqual({ x: 32, y: 22 });
  expect(client.presentationToCss({ x: 32, y: 22, w: 16, h: 8 })).toEqual({
    x: 90,
    y: 32,
    w: 8,
    h: 16,
  });
  expect(pointerTargetResolver(client)(98, 32)?.frame).toBe(1);
  readPageSize = { width: 320, height: 240 };
  canvas.getBoundingClientRect = () => new DOMRect(0, 0, 320, 240);
  client.setPictureTurn!(2);
  expect(fake.commands.at(-1)).toEqual({
    k: "layout",
    css: [320, 240],
    dprMilli: 1000,
  });
  expect(client.cssToPresentation(256, 196)).toEqual({ x: 32, y: 22 });
  expect(pointerTargetResolver(client)(256, 196)?.frame).toBe(1);
});

it("forwards test context commands only to the adopted worker", async () => {
  const { client, fake } = launch();
  client.testContext("lose-context");
  client.connect();
  await fake.event(ready());
  client.testContext("lose-context");
  client.testContext("restore-context");
  client.dispose();
  client.testContext("lose-context");
  expect(fake.commands.filter(({ k }) => k === "test")).toEqual([
    { k: "test", op: "lose-context" },
    { k: "test", op: "restore-context" },
  ]);
});

it("opts out of hit snapshots", () => {
  const { client, fake } = launch({ hits: false });
  client.connect();
  expect(fake.commands[0]).toMatchObject({ observe: { hits: false } });
  expect(fake.commands[0]).not.toHaveProperty("options.hits");
});

it("merges split publications and replacements before notifying worker readers", async () => {
  const error = vi.spyOn(console, "error").mockImplementation(() => {});
  const { client, fake } = launch();
  const seen: unknown[] = [];
  const unsubscribe = client.onPublished((id) => {
    seen.push([id, client.published(id), client.hitAnnotation(id, 21)]);
  });
  const pending = { raised: true };
  client.control("card", pending);
  pending.raised = false;
  client.connect();
  await fake.event(ready());
  expect(fake.commands.find(({ k }) => k === "control")).toEqual({
    k: "control",
    ext: "card",
    msg: { raised: true },
  });
  expect(fake.commands.at(-1)?.k).toBe("connect");
  client.control("card", () => {});
  client.control("card", () => {});
  expect(error).toHaveBeenCalledOnce();
  expect(client.receiverThread()).toBe("worker");
  client.control("card", { raised: true });
  expect(fake.commands.at(-1)).toEqual({
    k: "control",
    ext: "card",
    msg: { raised: true },
  });
  await fake.event({
    ...firstFrame,
    published: { card: { raised: true } },
    annotations: {
      card: [
        [21, "hit"],
        [22, "another"],
      ],
    },
  });
  expect(seen).toEqual([["card", { raised: true }, "hit"]]);
  await fake.event({ ...firstFrame, annotations: { card: [[22, false]] } });
  expect(client.hitAnnotation("card", 21)).toBeNull();
  expect(client.hitAnnotation("card", 22)).toBe(false);
  expect(client.published("card")).toEqual({ raised: true });
  unsubscribe();
  await fake.event({
    ...firstFrame,
    published: { card: null },
    annotations: {},
  });
  expect(seen).toHaveLength(1);
  expect(client.published("card")).toBeNull();
  expect(client.hitAnnotation("card", 22)).toBeNull();
  await fake.event({ ...firstFrame, conn: 2 });
  expect(client.published("card")).toBeUndefined();
});

it.each([
  "main",
  "fallback",
] as const)("adapts split hooks in %s mode with live, on-demand hit annotations", (modeOfReceiver) => {
  const error = vi.spyOn(console, "error").mockImplementation(() => {});
  const query = coreItemQuery(() => null);
  vi.mocked(createRenderStreamClient).mockImplementation((options) => ({
    ...mainStub(options),
    [POINTER_TARGET_SOURCE]: () => ({
      cssToPresentation: () => null,
      query: () => query,
      effective: () => IDENTITY,
      drawnSeq: () => 4,
    }),
  }));
  let mode = "initial";
  const extension: SplitExtension = {
    id: "card",
    beforeDraw: vi.fn(),
    publish: vi.fn(({ seq }) =>
      mode === "initial" ? { mode, seq } : undefined,
    ),
    annotateHit: vi.fn((id) => `${id}:${mode}`),
    onControl: vi.fn((message) => {
      mode = String(message);
    }),
  };
  const brokenPublish = vi.fn(() => () => "uncloneable");
  const onPresent = vi.fn();
  if (modeOfReceiver === "fallback")
    vi.stubGlobal("OffscreenCanvas", undefined);
  const { client, fake } = launch({
    receiverThread: modeOfReceiver === "main" ? "main" : "worker",
    setup: () => ({
      extensions: [extension, { id: "broken", publish: brokenPublish }],
    }),
    pacingObserver: { onPresent },
  });
  const onPublished = vi.fn();
  client.onPublished(onPublished);
  const options = vi.mocked(createRenderStreamClient).mock.calls[0][0];
  expect(client.receiverThread()).toBe("main");
  expect(options.extensions?.[0]).toBe(extension);
  const draw = { seqs: [4], newestSeq: 4, tMs: 10 };
  options.pacingObserver?.onPresent?.(draw);
  expect(onPresent).toHaveBeenCalledWith(draw);
  expect(onPublished).toHaveBeenCalledExactlyOnceWith("card");
  expect(client.published("card")).toEqual({ mode: "initial", seq: 4 });
  expect(extension.annotateHit).not.toHaveBeenCalled();
  expect(client.hitAnnotation("card", 21)).toBe("21:initial");
  expect(extension.annotateHit).toHaveBeenCalledWith(
    21,
    query,
    expect.objectContaining({ seq: 4, now: 10 }),
  );
  client.control("card", "updated");
  expect(extension.onControl).toHaveBeenCalledExactlyOnceWith("updated");
  expect(client.hitAnnotation("card", 21)).toBe("21:updated");
  options.pacingObserver?.onPresent?.({ ...draw, tMs: 11 });
  expect(client.published("card")).toEqual({ mode: "initial", seq: 4 });
  expect(onPublished).toHaveBeenCalledOnce();
  expect(error).toHaveBeenCalledOnce();
  expect(brokenPublish).toHaveBeenCalledOnce();
  expect(fake.commands).toEqual([]);
});

it("keeps hints posted before the first frame and exposes final latency rows after disposal", async () => {
  history.replaceState(null, "", "?latProbe=1");
  const { client, fake } = launch({ resourceHints: "integrator" });
  client.connect();
  expect(fake.commands[0]).toMatchObject({
    k: "init",
    options: { resourceHints: "integrator" },
  });
  await fake.event(ready(800));
  await fake.event({
    k: "status",
    status: { kind: "streaming", firstFrame: false },
    stats: EMPTY_STATS,
  });
  const hint = { hash: "next" } as HintEntry;
  await fake.event({ k: "hints", conn: 1, hints: [hint] });
  expect(client.hints()).toEqual([hint]);
  await fake.event(firstFrame);
  expect(client.hints()).toEqual([hint]);

  const page = window as Window & { __latProbe?: () => LatRows };
  const lat = (seq: number) => ({
    origin: performance.timeOrigin + 800,
    gpu_timer: false,
    messages: [{ seq, t_handler: 15 }] as LatRows["messages"],
    frames: [],
  });
  await fake.event({
    k: "status",
    status: { kind: "ended" },
    stats: EMPTY_STATS,
    lat: lat(1),
  });
  expect(page.__latProbe?.().messages).toMatchObject([
    { seq: 1, t_handler: 815 },
  ]);
  client.dispose();
  await fake.event({ ...firstFrame, lat: lat(2) });
  await fake.event({ k: "disposed", stats: EMPTY_STATS, lat: lat(3) });
  expect(page.__latProbe?.().messages).toMatchObject([
    { seq: 2, t_handler: 815 },
    { seq: 3, t_handler: 815 },
  ]);
  expect(page.__latProbe).toBeUndefined();
});

it.each([
  { change: "none", expected: 5 },
  { change: "before connect", expected: 6 },
  { change: "during startup", expected: 6 },
])("sends only the latest pre-connect echo run on adoption (change: $change)", async ({
  change,
  expected,
}) => {
  const { client, fake } = launch();
  client.setInputEcho?.(5);
  if (change === "before connect") client.setInputEcho?.(6);
  client.connect();
  if (change === "during startup") client.setInputEcho?.(6);
  await fake.event(ready());
  expect(
    fake.commands.filter((c) => c.k === "set" && c.key === "setInputEcho"),
  ).toEqual([{ k: "set", key: "setInputEcho", value: [expected] }]);
});

it.each([
  0, 6,
])("ignores queued samples after switching to run %i", async (run) => {
  const onInputPresented = vi.fn();
  const { client, fake } = launch({ onInputPresented });
  client.connect();
  client.setInputEcho?.(5);
  await fake.event(ready(800));
  await fake.event({ k: "echo-ready", streamId: "ab", run: 5 });
  client.setInputEcho?.(run);
  await fake.event({
    k: "input-presented",
    run: 5,
    seq: 1,
    tapUs: 200000,
    presentUs: 285000,
    basis: "estimate",
    sendUs: null,
  });
  expect(onInputPresented).not.toHaveBeenCalled();
});

it("stops minting input echo tags when the worker fails", async () => {
  const { client, fake } = launch();
  client.connect();
  client.setInputEcho?.(5);
  await fake.event(ready());
  await fake.event({ k: "echo-ready", streamId: "ab", run: 5 });
  expect(client.nextTapEcho?.()).toEqual({ stream_id: "ab", run: 5, seq: 1 });
  fake.onerror?.(new ErrorEvent("error", { message: "worker gone" }));
  expect(client.nextTapEcho?.()).toBeNull();
});

it("waits for fresh echo readiness only when the endpoint changes", async () => {
  const { client, fake } = launch();
  client.connect();
  client.setInputEcho?.(5);
  await fake.event(ready());
  await fake.event({ k: "echo-ready", streamId: "ab", run: 5 });
  client.setEndpoint({ ...endpoint });
  expect(client.nextTapEcho?.()).toEqual({ stream_id: "ab", run: 5, seq: 1 });
  client.setEndpoint({ ...endpoint, url: "../new" });
  expect(client.nextTapEcho?.()).toBeNull();
  await fake.event({ k: "echo-ready", streamId: null, run: 5 });
  expect(client.nextTapEcho?.()).toBeNull();
  await fake.event({ k: "echo-ready", streamId: "cd", run: 5 });
  expect(client.nextTapEcho?.()).toEqual({ stream_id: "cd", run: 5, seq: 1 });
});

it("mints input echo tags on the page and translates the worker clock both ways", async () => {
  const onInputPresented = vi.fn();
  const { client, fake } = launch({ onInputPresented });
  client.connect();
  expect(fake.commands[0]).toMatchObject({ k: "init" });
  expect((fake.commands[0] as { options: object }).options).not.toHaveProperty(
    "onInputPresented",
  );
  client.setInputEcho?.(5);
  expect(client.nextTapEcho?.(100)).toBeNull();
  await fake.event(ready(800));
  expect(fake.commands).toContainEqual({
    k: "set",
    key: "setInputEcho",
    value: [5],
  });
  // No ready record yet, then a stale run's.
  expect(client.nextTapEcho?.(1000)).toBeNull();
  await fake.event({ k: "echo-ready", streamId: "ab", run: 4 });
  expect(client.nextTapEcho?.(1000)).toBeNull();
  await fake.event({ k: "echo-ready", streamId: "ab", run: 5 });
  expect(client.nextTapEcho?.(1000, 1002)).toEqual({
    stream_id: "ab",
    run: 5,
    seq: 1,
  });
  expect(client.nextTapEcho?.(1010)).toEqual({
    stream_id: "ab",
    run: 5,
    seq: 2,
  });
  // Page times move to the worker's clock (its origin is 800 ms later).
  expect(fake.commands.filter((c) => c.k === "echo-tap")).toEqual([
    { k: "echo-tap", streamId: "ab", run: 5, seq: 1, tapMs: 200, sendMs: 202 },
    { k: "echo-tap", streamId: "ab", run: 5, seq: 2, tapMs: 210, sendMs: null },
  ]);
  // And samples come back on the page's.
  await fake.event({
    k: "input-presented",
    run: 5,
    seq: 1,
    tapUs: 200000,
    presentUs: 285000,
    basis: "presented",
    sendUs: 202000,
  });
  expect(onInputPresented).toHaveBeenCalledWith(
    5,
    1,
    1000000,
    1085000,
    "presented",
    1002000,
  );
  // A new session or run clears the stream until its ready record.
  await fake.event({ k: "echo-ready", streamId: null, run: 5 });
  expect(client.nextTapEcho?.(1020)).toBeNull();
  client.setInputEcho?.(0);
  expect(fake.commands.at(-1)).toEqual({
    k: "set",
    key: "setInputEcho",
    value: [0],
  });
  expect(() => client.setInputEcho?.(-1)).toThrow(TypeError);
  expect(() => client.nextTapEcho?.(Number.NaN)).toThrow(TypeError);
});

// @vitest-environment node

import { afterEach, beforeEach, expect, it, vi } from "vitest";
import { STAT_FIELDS } from "../src/abi";
import { CONTEXT_ATTRIBUTES } from "../src/client";
import { loadCore } from "../src/loader";
import { type RenderStreamStatus, StreamLoop } from "../src/loop";
import {
  createOffscreenClient,
  type Layout,
  type OffscreenClientOptions,
} from "../src/offscreen-client";
import {
  type SplitExtension,
  startRenderStreamWorker,
} from "../src/worker-entry";
import type { Command, Event as WorkerEvent } from "../src/worker-protocol";
import { scriptedEnv } from "./loader-env";

vi.mock("../src/loader", { spy: true });

const core = {
  glueUrl: "https://example.test/rs_gsw_wasm_client.js",
  wasmUrl: "https://example.test/rs_gsw_wasm_bg.wasm",
};
const endpoint = {
  url: "ws://example.test/render-stream",
  resourceBase: "https://example.test/resources",
  token: null,
  protocol: 24 as const,
};

class WorkerCanvas extends EventTarget {
  static created: WorkerCanvas[] = [];

  constructor(
    public width: number,
    public height: number,
  ) {
    super();
    WorkerCanvas.created.push(this);
  }

  get ownerDocument(): never {
    throw new ReferenceError("the worker canvas has no ownerDocument");
  }

  getContext = vi.fn<
    () => Pick<
      WebGL2RenderingContext,
      | "getSupportedExtensions"
      | "getExtension"
      | "getContextAttributes"
      | "MAX_TEXTURE_SIZE"
      | "getParameter"
    > | null
  >(() => null);
}

beforeEach(() => {
  WorkerCanvas.created = [];
  vi.stubGlobal("OffscreenCanvas", WorkerCanvas);
  vi.stubGlobal(
    "globalThis",
    new Proxy(globalThis, {
      get(target, key, receiver) {
        if (key === "window" || key === "document")
          throw new ReferenceError(`${key} is not defined`);
        return Reflect.get(target, key, receiver);
      },
    }),
  );
});

afterEach(() => {
  vi.useRealTimers();
  vi.unstubAllGlobals();
  vi.resetAllMocks();
});

function mockCore(
  construct: (canvas: OffscreenCanvas, options: string) => void,
  free = vi.fn(),
  setMaxTextureSide = vi.fn(),
) {
  const { glueModule } = scriptedEnv();
  const mod = glueModule.default();
  class Core extends mod.GswRs {
    constructor(canvas: OffscreenCanvas, options: string) {
      super();
      construct(canvas, options);
    }
    set_max_texture_side = setMaxTextureSide;
    transcode_failed_current() {
      return "";
    }
    override free() {
      free();
    }
  }
  vi.mocked(loadCore).mockResolvedValue({
    mod: { ...mod, GswRs: Core } as unknown as Awaited<
      ReturnType<typeof loadCore>
    >["mod"],
    memory: new WebAssembly.Memory({ initial: 1 }),
  });
}

it.each([
  false,
  true,
])("probes WebGL2 with a fresh offscreen canvas when the core refuses it (lowLatencyCanvas=%s)", async (lowLatencyCanvas) => {
  mockCore(() => {
    throw new Error("canvas refused");
  });
  const canvas = new WorkerCanvas(300, 150);
  const { promise, resolve } = Promise.withResolvers<RenderStreamStatus>();
  const client = createOffscreenClient({
    canvas: canvas as unknown as OffscreenCanvas,
    layout: () => ({ css: [300, 150], dprMilli: 1000 }),
    core,
    endpoint,
    lowLatencyCanvas,
    onStatus(status) {
      if (status.kind === "failed") resolve(status);
    },
  });
  try {
    client.connect();
    expect(await promise).toMatchObject({
      kind: "failed",
      reason: "no-webgl2",
      detail: "this browser gives no WebGL2 context",
    });
    const [, probe] = WorkerCanvas.created;
    expect(WorkerCanvas.created).toHaveLength(2);
    expect([probe.width, probe.height]).toEqual([1, 1]);
    const attributes = lowLatencyCanvas
      ? { ...CONTEXT_ATTRIBUTES, desynchronized: true }
      : CONTEXT_ATTRIBUTES;
    expect(probe.getContext.mock.calls).toEqual([["webgl2", attributes]]);
    // Once for the texture offer, before the core adopts the context, and once to release it.
    expect(canvas.getContext.mock.calls).toEqual([["webgl2", attributes]]);
    client.dispose();
    expect(canvas.getContext.mock.calls).toEqual([
      ["webgl2", attributes],
      ["webgl2", attributes],
    ]);
  } finally {
    client.dispose();
  }
});

it("frees the constructed core when the adopted canvas has no WebGL2", async () => {
  const canvas = new WorkerCanvas(300, 150);
  const construct = vi.fn();
  const free = vi.fn();
  mockCore(construct, free);
  vi.stubGlobal("location", new URL("https://example.test/worker.js"));
  const socket = vi.fn(() => {});
  vi.stubGlobal("WebSocket", socket);
  const { promise, resolve } = Promise.withResolvers<RenderStreamStatus>();
  const client = createOffscreenClient({
    canvas: canvas as unknown as OffscreenCanvas,
    layout: () => ({ css: [300, 150], dprMilli: 1000 }),
    core,
    endpoint,
    onStatus(status) {
      if (status.kind === "failed") resolve(status);
    },
  });
  try {
    client.connect();
    expect(await promise).toMatchObject({
      kind: "failed",
      reason: "no-webgl2",
      detail: "this browser gives no WebGL2 context",
    });
    expect(construct).toHaveBeenCalledWith(canvas, expect.any(String));
    expect(free).toHaveBeenCalledOnce();
    expect(socket).not.toHaveBeenCalled();
  } finally {
    client.dispose();
  }
  expect(free).toHaveBeenCalledOnce();
});

function scriptTextureWorker() {
  const workerInit = Promise.withResolvers<TextureWorker>();
  const postMessage = vi.fn();
  const terminate = vi.fn();
  class TextureWorker {
    onmessage: ((message: { data: unknown }) => void) | null = null;
    readonly postMessage = (message: unknown) => {
      postMessage(message);
      workerInit.resolve(this);
    };
    readonly terminate = terminate;
  }
  vi.stubGlobal("Worker", TextureWorker);
  return { workerInit, postMessage, terminate };
}

const textureStartupCases = [false, true].flatMap((lowLatencyCanvas) =>
  (["disabled", "ready", "error", "timeout"] as const).map((startup) => ({
    lowLatencyCanvas,
    startup,
  })),
);

it.each(
  textureStartupCases,
)("negotiates each hello in a worker (lowLatencyCanvas=$lowLatencyCanvas, transcoder=$startup)", async ({
  lowLatencyCanvas,
  startup,
}) => {
  const sockets: Socket[] = [];
  class Socket {
    static readonly OPEN = 1;
    static readonly CLOSED = 3;
    readonly readyState = Socket.OPEN;
    readonly send = vi.fn<(text: string) => void>();
    readonly close = vi.fn();
    onopen: (() => void) | null = null;

    constructor() {
      sockets.push(this);
    }
  }
  const requestFrame = vi.fn(() => 42);
  const cancelFrame = vi.fn();
  vi.stubGlobal("location", new URL("https://example.test/worker.js"));
  vi.stubGlobal("WebSocket", Socket);
  vi.stubGlobal("requestAnimationFrame", requestFrame);
  vi.stubGlobal("cancelAnimationFrame", cancelFrame);

  const { workerInit, postMessage, terminate } = scriptTextureWorker();
  const build = vi.fn();
  const setMaxTextureSide = vi.fn();
  mockCore(build, vi.fn(), setMaxTextureSide);
  const canvas = new WorkerCanvas(900, 600);
  canvas.getContext.mockReturnValue({
    getContextAttributes: () => ({ desynchronized: lowLatencyCanvas }),
    MAX_TEXTURE_SIZE: 0x0d33,
    getParameter: () => 4096,
    getSupportedExtensions: () => ["WEBGL_compressed_texture_etc"],
    getExtension: () => null,
  });
  let layout: Layout = { css: [420, 280], dprMilli: 1250 };
  const readLayout = vi.fn(() => layout);
  const coreLoadTimeoutMs = 100;
  vi.useFakeTimers();
  const client = createOffscreenClient({
    canvas: canvas as unknown as OffscreenCanvas,
    core,
    coreLoadTimeoutMs,
    endpoint,
    lowLatencyCanvas,
    carrier: "websocket",
    pacing: "saver",
    frameCap: "automatic",
    layout: readLayout,
    ...(startup === "disabled"
      ? {}
      : { textureTranscoder: { wasmUrl: "/basis_transcoder.wasm" } }),
  });
  try {
    client.connect();
    if (startup !== "disabled") {
      const worker = await workerInit.promise;
      expect(postMessage).toHaveBeenCalledWith({
        type: "init",
        wasmUrl: "https://example.test/basis_transcoder.wasm",
      });
      expect(sockets).toHaveLength(0);
      if (startup === "timeout") {
        await vi.advanceTimersByTimeAsync(coreLoadTimeoutMs);
        // A late reply cannot enable the option once startup has timed out.
        worker.onmessage?.({ data: { type: "ready" } });
      } else {
        worker.onmessage?.({ data: { type: startup } });
      }
    }
    await vi.waitFor(() => expect(sockets).toHaveLength(1));
    const encodings =
      startup === "ready" ? "block,uastc,decoded" : "block,decoded";
    expect(build).toHaveBeenCalledWith(canvas, expect.any(String));
    const startOptions = JSON.parse(build.mock.calls[0][1]);
    expect(startOptions.texture_encodings).toBe(encodings);
    expect(setMaxTextureSide).toHaveBeenCalledExactlyOnceWith(4096);
    expect(startOptions.variant_policy).toBe(
      startup === "ready" ? "upgrade" : undefined,
    );
    expect(requestFrame).toHaveBeenCalledOnce();
    expect(readLayout).not.toHaveBeenCalled();
    sockets[0].onopen?.();
    expect(JSON.parse(sockets[0].send.mock.calls[0][0])).toMatchObject({
      presentation_css_w: 420,
      presentation_css_h: 280,
      dpr_milli: 1250,
      presentation_backing_w: 900,
      presentation_backing_h: 600,
      texture_encodings: encodings,
    });

    layout = { css: [360, 240], dprMilli: 2000 };
    client.setEndpoint({ ...endpoint, url: `${endpoint.url}/next` });
    expect(sockets).toHaveLength(2);
    expect(readLayout).toHaveBeenCalledOnce();
    sockets[1].onopen?.();
    expect(JSON.parse(sockets[1].send.mock.calls[0][0])).toMatchObject({
      presentation_css_w: 360,
      presentation_css_h: 240,
      dpr_milli: 2000,
      texture_encodings: encodings,
      presentation_backing_w: 900,
      presentation_backing_h: 600,
    });
    expect(readLayout).toHaveBeenCalledTimes(2);
    expect(canvas.getContext).toHaveBeenCalledOnce();
    client.testContext("lose-context");
    client.testContext("restore-context");
    expect(postMessage).toHaveBeenCalledTimes(startup === "disabled" ? 0 : 1);
  } finally {
    client.dispose();
  }
  expect(terminate).toHaveBeenCalledTimes(startup === "disabled" ? 0 : 1);
  expect(cancelFrame).toHaveBeenCalledWith(42);
  const attributes = lowLatencyCanvas
    ? { ...CONTEXT_ATTRIBUTES, desynchronized: true }
    : CONTEXT_ATTRIBUTES;
  expect(canvas.getContext.mock.calls).toEqual([
    ["webgl2", attributes],
    ["webgl2", attributes],
    ["webgl2", attributes],
  ]);
});

it.each([
  [false, false],
  [true, true],
  [true, false],
  [false, false, true],
] as const)("reports stats in the worker for lowLatencyCanvas=%s, actual=%s, measureGpuLag=%s", async (lowLatencyCanvas, actual, measureGpuLag?: boolean) => {
  class GlCanvas extends WorkerCanvas {
    constructor(width: number, height: number) {
      super(width, height);
      this.getContext.mockReturnValue({
        getContextAttributes: () => ({
          desynchronized: width === 1 ? lowLatencyCanvas : actual,
        }),
        MAX_TEXTURE_SIZE: 0x0d33,
        getParameter: () => 4096,
        getSupportedExtensions: () => [],
        getExtension: () => null,
      });
    }
  }
  vi.stubGlobal("OffscreenCanvas", GlCanvas);
  vi.stubGlobal("location", new URL("https://example.test/worker.js"));
  const socket = vi.fn(
    class {
      close() {}
    },
  );
  vi.stubGlobal("WebSocket", socket);
  vi.stubGlobal(
    "requestAnimationFrame",
    vi.fn(() => 42),
  );
  vi.stubGlobal("cancelAnimationFrame", vi.fn());
  vi.stubGlobal("onmessage", null);
  vi.stubGlobal("close", vi.fn());
  const ready = Promise.withResolvers<void>();
  const postMessage = vi.fn((event: WorkerEvent) => {
    if (event.k === "ready") ready.resolve();
  });
  vi.stubGlobal("postMessage", postMessage);
  mockCore(vi.fn());
  startRenderStreamWorker(() => ({ extensions: [] }));
  const send = (data: Command) =>
    globalThis.onmessage?.({ data } as MessageEvent);
  try {
    send({
      k: "init",
      v: 1,
      core,
      endpoint,
      options: { lowLatencyCanvas, measureGpuLag },
      layout: { css: [300, 150], dprMilli: 1000 },
      latProbe: false,
      observe: { pacing: false, slots: false, hits: false },
      init: null,
    });
    await ready.promise;
    const [probe] = WorkerCanvas.created;
    const canvas = new GlCanvas(300, 150);
    send({ k: "canvas", canvas: canvas as unknown as OffscreenCanvas });
    expect(canvas.getContext).not.toHaveBeenCalled();
    send({ k: "connect" });
    await vi.waitFor(() => expect(socket).toHaveBeenCalledOnce());

    const attributes = lowLatencyCanvas
      ? { ...CONTEXT_ATTRIBUTES, desynchronized: true }
      : CONTEXT_ATTRIBUTES;
    expect(probe.getContext.mock.calls).toEqual([["webgl2", attributes]]);
    expect(canvas.getContext.mock.calls).toEqual([["webgl2", attributes]]);
    expect(postMessage).toHaveBeenNthCalledWith(
      2,
      expect.objectContaining({
        k: "status",
        stats: expect.objectContaining({ lowLatencyCanvas: false }),
      }),
    );
    expect(postMessage).toHaveBeenNthCalledWith(
      3,
      expect.objectContaining({
        k: "status",
        stats: expect.objectContaining({
          lowLatencyCanvas: actual,
          ...(actual ? { lowLatencyGateSkips: 0 } : {}),
          ...(actual || measureGpuLag
            ? {
                lowLatencyFenceLag: { p50: 0, p95: 0, max: 0, n: 0 },
                lowLatencyFenceDropped: 0,
              }
            : {}),
        }),
      }),
    );
    const connected = postMessage.mock.calls[2]?.[0];
    if (connected?.k === "status" && !actual) {
      expect(connected.stats).not.toHaveProperty("lowLatencyGateSkips");
      if (!measureGpuLag) {
        expect(connected.stats).not.toHaveProperty("lowLatencyFenceLag");
        expect(connected.stats).not.toHaveProperty("lowLatencyFenceDropped");
      }
    }
    const setLowLatencyGate = vi.spyOn(
      StreamLoop.prototype,
      "setLowLatencyGate",
    );
    const noteLocalInput = vi.spyOn(StreamLoop.prototype, "noteLocalInput");
    try {
      send({ k: "noteLocalInput" });
      expect(noteLocalInput.mock.calls).toEqual([[]]);
      send({ k: "set", key: "setLowLatencyGate", value: [false] });
      expect(setLowLatencyGate).toHaveBeenCalledExactlyOnceWith(false);
    } finally {
      noteLocalInput.mockRestore();
      setLowLatencyGate.mockRestore();
    }
  } finally {
    send({ k: "dispose" });
  }
});

it.each([
  [false, false],
  [false, true],
  [true, true],
] as const)("holds offscreen draws until context restore (lowLatencyCanvas=%s, transcoder=%s)", async (lowLatencyCanvas, transcode) => {
  const sockets: Socket[] = [];
  class Socket {
    static readonly OPEN = 1;
    static readonly CLOSED = 3;
    readonly readyState = Socket.OPEN;
    readonly send = vi.fn();
    readonly close = vi.fn();
    onopen: (() => void) | null = null;
    onmessage: ((message: { data: ArrayBuffer }) => void) | null = null;

    constructor() {
      sockets.push(this);
    }
  }
  let frame: FrameRequestCallback | undefined;
  vi.stubGlobal("location", new URL("https://example.test/worker.js"));
  vi.stubGlobal("WebSocket", Socket);
  vi.stubGlobal("requestAnimationFrame", (next: FrameRequestCallback) => {
    frame = next;
    return 1;
  });
  vi.stubGlobal("cancelAnimationFrame", vi.fn());
  const { workerInit, terminate } = scriptTextureWorker();
  const memory = new WebAssembly.Memory({ initial: 1 });
  const statsOffset = 1024;
  const stats = new Uint32Array(memory.buffer, statsOffset, STAT_FIELDS.length);
  stats[STAT_FIELDS.indexOf("seq")] = 7;
  stats[STAT_FIELDS.indexOf("frame")] = 10;
  const mod = scriptedEnv().glueModule.default();
  const setOverrides = vi.fn((_ids: Uint32Array, _values: Float32Array) => 0);
  const draw = vi.fn(() => 0);
  class GswRs extends mod.GswRs {
    set_overrides = setOverrides;
    draw = draw;
    stats_ptr() {
      return statsOffset;
    }
    particles_sync() {
      return "";
    }
    restore_missing() {
      return "";
    }
    transcode_failed_current() {
      return "";
    }
    session_meta() {
      return JSON.stringify({
        session_id: "session",
        stream: { stream_id: "stream" },
        viewport: { presentation_size: [300, 150] },
        resources: { fetch: "inline" },
      });
    }
  }
  class LiveCoding extends mod.LiveCoding {
    decode_rx(_core: unknown, length: number) {
      return length;
    }
  }
  const canvas = new WorkerCanvas(300, 150);
  const lost = new Event("webglcontextlost", { cancelable: true });
  const restored = new Event("webglcontextrestored");
  const glExtension = {
    loseContext: vi.fn(() => canvas.dispatchEvent(lost)),
    restoreContext: vi.fn(() => canvas.dispatchEvent(restored)),
  };
  const gl = {
    getContextAttributes: () => ({ desynchronized: lowLatencyCanvas }),
    MAX_TEXTURE_SIZE: 0x0d33,
    getParameter: () => 4096,
    getSupportedExtensions: () => ["WEBGL_compressed_texture_etc"],
    getExtension: () => glExtension,
    SYNC_GPU_COMMANDS_COMPLETE: 0x9117,
    fenceSync: vi.fn(() => null),
    flush: vi.fn(),
  };
  canvas.getContext.mockReturnValue(gl);
  const removeListener = vi.spyOn(canvas, "removeEventListener");
  const designWidths: (number | undefined)[] = [];
  let designWidth: number | undefined;
  const extension: SplitExtension = {
    id: "shift",
    onSession(session) {
      designWidth = session.presentation?.[0];
    },
    beforeDraw({ overrides }) {
      designWidths.push(designWidth);
      overrides.translate(21, 8, 2);
    },
  };
  const onStatus = vi.fn<(status: RenderStreamStatus) => void>();
  const client = createOffscreenClient(
    {
      canvas: canvas as unknown as OffscreenCanvas,
      core,
      endpoint,
      carrier: "websocket",
      lowLatencyCanvas,
      applyOn: "frame",
      onStatus,
      layout: () => ({ css: [300, 150], dprMilli: 1000 }),
      ...(transcode
        ? { textureTranscoder: { wasmUrl: "/basis_transcoder.wasm" } }
        : {}),
    },
    {
      mod: { ...mod, GswRs, LiveCoding } as unknown as Awaited<
        ReturnType<typeof loadCore>
      >["mod"],
      memory,
    },
    [extension],
  );
  try {
    client.connect();
    if (transcode) {
      const worker = await workerInit.promise;
      worker.onmessage?.({ data: { type: "ready" } });
    }
    await vi.waitFor(() => expect(sockets).toHaveLength(1));
    const socket = sockets[0];
    socket.onopen?.();
    expect(JSON.parse(socket.send.mock.calls[0][0]).texture_encodings).toBe(
      transcode ? "block,uastc,decoded" : "block,decoded",
    );
    socket.onmessage?.({ data: Uint8Array.of(1).buffer });
    socket.onmessage?.({ data: Uint8Array.of(2).buffer });
    expect(client.readDrawState().sessionId).toBeNull();
    frame?.(performance.now());
    expect(client.readDrawState()).toMatchObject({
      sessionId: "session",
      presentation: [300, 150],
    });
    expect(onStatus.mock.calls.map(([status]) => status)).toEqual([
      { kind: "connecting" },
      { kind: "connecting" },
      { kind: "streaming", firstFrame: false },
      { kind: "streaming", firstFrame: true },
    ]);
    expect(designWidths).toEqual([300]);
    expect(setOverrides).toHaveBeenCalledOnce();
    const [ids, values] = setOverrides.mock.calls[0];
    expect([...ids]).toEqual([21]);
    expect([...values.subarray(0, 6)]).toEqual([1, 0, 0, 1, 8, 2]);
    expect(draw).toHaveBeenCalledOnce();
    expect(setOverrides.mock.invocationCallOrder[0]).toBeLessThan(
      draw.mock.invocationCallOrder[0],
    );

    client.testContext("lose-context");
    expect(glExtension.loseContext).toHaveBeenCalledOnce();
    expect(lost.defaultPrevented).toBe(true);
    stats[STAT_FIELDS.indexOf("seq")] = 8;
    socket.onmessage?.({ data: Uint8Array.of(3).buffer });
    frame?.(performance.now());
    expect(draw).toHaveBeenCalledOnce();

    // Keep the extension acquired before loss so the test can restore the context.
    canvas.getContext.mockReturnValue({
      getContextAttributes: () => null,
      MAX_TEXTURE_SIZE: 0x0d33,
      getParameter: () => 4096,
      getSupportedExtensions: () => [],
      getExtension: () => null,
    });
    client.testContext("restore-context");
    expect(glExtension.restoreContext).toHaveBeenCalledOnce();
    frame?.(performance.now());
    expect(draw).toHaveBeenCalledTimes(2);
    expect(onStatus).toHaveBeenLastCalledWith({
      kind: "streaming",
      firstFrame: true,
    });
    expect(gl.fenceSync).toHaveBeenCalledTimes(lowLatencyCanvas ? 2 : 0);
    expect(terminate).not.toHaveBeenCalled();
  } finally {
    client.dispose();
  }
  expect(terminate).toHaveBeenCalledTimes(transcode ? 1 : 0);
  expect(removeListener).toHaveBeenCalledWith(
    "webglcontextlost",
    expect.any(Function),
  );
  expect(removeListener).toHaveBeenCalledWith(
    "webglcontextrestored",
    expect.any(Function),
  );
});

it.each([
  ["on", true, true],
  ["off", false, false],
  ["omitted", undefined, false],
] as const)("handles the latency probe option %s in a worker", (_, latProbe, enabled) => {
  const search = vi.fn(() => "?latProbe=1");
  vi.stubGlobal("location", {
    get search() {
      return search();
    },
  });
  vi.stubGlobal("__latProbe", undefined);
  vi.stubGlobal("__latProbeInfo", undefined);
  const client = createOffscreenClient({
    canvas: new WorkerCanvas(300, 150) as unknown as OffscreenCanvas,
    core,
    endpoint,
    layout: () => ({ css: [300, 150], dprMilli: 1000 }),
    ...(latProbe === undefined ? {} : { latProbe }),
  });
  try {
    expect(client.takeLatencyRows()).toEqual(
      enabled
        ? {
            origin: performance.timeOrigin,
            messages: [],
            frames: [],
            gpu_timer: false,
          }
        : null,
    );
    expect(search).not.toHaveBeenCalled();
    expect(Reflect.get(globalThis, "__latProbe")).toBeUndefined();
    expect(Reflect.get(globalThis, "__latProbeInfo")).toBeUndefined();
  } finally {
    client.dispose();
  }
});

it("requires a probe-enabled core when measuring an offscreen client", async () => {
  const construct = vi.fn(() => {
    throw new Error("unexpected core construction");
  });
  mockCore(construct);
  const { promise, resolve } = Promise.withResolvers<RenderStreamStatus>();
  const client = createOffscreenClient({
    canvas: new WorkerCanvas(300, 150) as unknown as OffscreenCanvas,
    core,
    endpoint,
    latProbe: true,
    layout: () => ({ css: [300, 150], dprMilli: 1000 }),
    onStatus(status) {
      if (status.kind === "failed") resolve(status);
    },
  });
  try {
    client.connect();
    expect(await promise).toMatchObject({
      kind: "failed",
      reason: "core-load-failed",
      detail: "latProbe requires a probe-enabled wasm build",
    });
    expect(construct).not.toHaveBeenCalled();
  } finally {
    client.dispose();
  }
});

it.each([
  ["transport", vi.fn()],
  ["extensions", [{ id: "page" }]],
  ["recorder", {}],
  ["audio", {}],
])("refuses the page-bound %s option", (key, value) => {
  const options = {
    canvas: new WorkerCanvas(300, 150),
    core,
    endpoint,
    layout: () => ({ css: [300, 150], dprMilli: 1000 }),
    [key]: value,
  };
  expect(() =>
    createOffscreenClient(options as unknown as OffscreenClientOptions),
  ).toThrow(TypeError);
});

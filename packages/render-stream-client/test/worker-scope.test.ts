// @vitest-environment node

import { afterEach, beforeEach, expect, it, vi } from "vitest";
import { loadCore } from "../src/loader";
import type { RenderStreamStatus } from "../src/loop";
import {
  createOffscreenClient,
  type Layout,
  type OffscreenClientOptions,
} from "../src/offscreen-client";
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
  protocol: 12 as const,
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
      "getSupportedExtensions" | "getExtension"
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
  vi.unstubAllGlobals();
  vi.resetAllMocks();
});

function mockCore(
  construct: (canvas: OffscreenCanvas) => void,
  free = vi.fn(),
) {
  const { glueModule } = scriptedEnv();
  const mod = glueModule.default();
  class Core extends mod.GswRs {
    constructor(canvas: OffscreenCanvas) {
      super();
      construct(canvas);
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

it("probes WebGL2 with a fresh offscreen canvas when the core refuses the canvas", async () => {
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
    expect(probe.getContext).toHaveBeenCalledWith("webgl2", expect.any(Object));
    expect(canvas.getContext).not.toHaveBeenCalled();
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
    expect(construct).toHaveBeenCalledWith(canvas);
    expect(free).toHaveBeenCalledOnce();
    expect(socket).not.toHaveBeenCalled();
  } finally {
    client.dispose();
  }
  expect(free).toHaveBeenCalledOnce();
});

it("connects without a page and reads current layout for each hello", async () => {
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

  const build = vi.fn();
  mockCore(build);
  const canvas = new WorkerCanvas(900, 600);
  canvas.getContext.mockReturnValue({
    getSupportedExtensions: () => [],
    getExtension: () => null,
  });
  let layout: Layout = { css: [420, 280], dprMilli: 1250 };
  const readLayout = vi.fn(() => layout);
  const client = createOffscreenClient({
    canvas: canvas as unknown as OffscreenCanvas,
    core,
    endpoint,
    carrier: "websocket",
    pacing: "saver",
    frameCap: "automatic",
    layout: readLayout,
  });
  try {
    client.connect();
    await vi.waitFor(() => expect(sockets).toHaveLength(1));
    expect(build).toHaveBeenCalledWith(canvas);
    expect(requestFrame).toHaveBeenCalledOnce();
    expect(readLayout).not.toHaveBeenCalled();
    sockets[0].onopen?.();
    expect(JSON.parse(sockets[0].send.mock.calls[0][0])).toMatchObject({
      presentation_css_w: 420,
      presentation_css_h: 280,
      dpr_milli: 1250,
      presentation_backing_w: 900,
      presentation_backing_h: 600,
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
      presentation_backing_w: 900,
      presentation_backing_h: 600,
    });
    expect(readLayout).toHaveBeenCalledTimes(2);
  } finally {
    client.dispose();
  }
  expect(cancelFrame).toHaveBeenCalledWith(42);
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

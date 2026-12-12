import { afterEach, describe, expect, it, vi } from "vitest";
import { ACCEPT_END, STAT_FIELDS } from "../src/abi";
import { CONTEXT_ATTRIBUTES } from "../src/client";
import { type RenderStreamDamageLimits, WasmStreamCore } from "../src/core";
import type { RenderStreamProtocol } from "../src/endpoint";
import type { RenderStreamExtension } from "../src/extensions";
import {
  createRenderStreamClient,
  pointerTargetResolver,
  RenderStreamEndpointError,
} from "../src/index";
import type { LoaderEnv } from "../src/loader";
import { type RenderStreamStatus, StreamLoop } from "../src/loop";
import type {
  RenderStreamTransportEvents,
  RenderStreamTransportFactory,
} from "../src/transport";
import { after, freshCore, scriptedEnv, stall, streamOf } from "./loader-env";

// The client's loader, on a scripted env when a test sets one (else the page's: jsdom refuses it).
const loader = vi.hoisted(() => ({
  env: undefined as Partial<LoaderEnv> | undefined,
}));
vi.mock("../src/loader", async (importOriginal) => {
  const real = await importOriginal<typeof import("../src/loader")>();
  return {
    ...real,
    loadCore: (
      core: Parameters<typeof real.loadCore>[0],
      o: Parameters<typeof real.loadCore>[1],
    ) => real.loadCore(core, { ...o, env: loader.env ?? o.env }),
  };
});

afterEach(() => {
  loader.env = undefined;
  vi.useRealTimers();
});

const endpoint = {
  url: "ws://127.0.0.1:1/render-stream",
  resourceBase: "",
  token: null,
  protocol: 12 as const,
};
const core = {
  glueUrl: "/core/rs_gsw_wasm_client.js",
  wasmUrl: "/core/rs_gsw_wasm_bg.wasm",
};

describe("createRenderStreamClient", () => {
  it.each([
    [undefined, null],
    [false, { desynchronized: false }],
    [false, { desynchronized: true }],
    [true, { desynchronized: true }],
    [true, {}],
    [false, { desynchronized: false }, true],
    [true, { desynchronized: false }, true],
  ] as const)("reports the canvas and fence stats for lowLatencyCanvas=%s, attributes=%j, measureGpuLag=%s", async (lowLatencyCanvas, actual: WebGLContextAttributes | null, measureGpuLag?: boolean) => {
    vi.useFakeTimers();
    const { env, glueModule } = scriptedEnv();
    loader.env = env;
    const setRespecifyItems = vi.fn();
    Object.assign(glueModule.default().GswRs.prototype, {
      set_respecify_items: setRespecifyItems,
    });
    const canvas = document.createElement("canvas");
    const loseContext = vi.fn();
    const getContext = vi.spyOn(canvas, "getContext").mockReturnValue({
      getContextAttributes: () => actual,
      MAX_TEXTURE_SIZE: 0x0d33,
      getParameter: () => 4096,
      getSupportedExtensions: () => [],
      getExtension: () => ({ loseContext }),
    } as unknown as WebGL2RenderingContext);
    const transport = vi.fn(() => ({
      send() {},
      close() {},
      fetchResource: () => stall<never>(),
    }));
    const client = createRenderStreamClient({
      canvas,
      core: freshCore(),
      endpoint,
      transport,
      ...(measureGpuLag === undefined ? {} : { measureGpuLag }),
      ...(lowLatencyCanvas === undefined ? {} : { lowLatencyCanvas }),
    });
    try {
      expect(client.stats().lowLatencyCanvas).toBe(false);
      expect(client.stats().lowLatencyGateSkips).toBeUndefined();
      expect(client.stats()).not.toHaveProperty("lowLatencyFenceLag");
      expect(client.stats()).not.toHaveProperty("lowLatencyFenceDropped");
      expect(getContext).not.toHaveBeenCalled();
      client.connect();
      await vi.advanceTimersByTimeAsync(0);
      expect(transport).toHaveBeenCalledOnce();
      expect(client.stats().lowLatencyCanvas).toBe(
        actual?.desynchronized ?? false,
      );
      const active = lowLatencyCanvas && actual?.desynchronized === true;
      const stats = client.stats();
      expect(stats.lowLatencyGateSkips).toBe(active ? 0 : undefined);
      if (active || measureGpuLag) {
        expect(stats.lowLatencyFenceLag).toEqual({
          p50: 0,
          p95: 0,
          max: 0,
          n: 0,
        });
        expect(stats.lowLatencyFenceDropped).toBe(0);
      } else {
        expect(stats).not.toHaveProperty("lowLatencyFenceLag");
        expect(stats).not.toHaveProperty("lowLatencyFenceDropped");
      }
      expect(getContext).toHaveBeenCalledOnce();
      expect(getContext).toHaveBeenCalledBefore(transport);
      const granted = actual?.desynchronized === true;
      expect(setRespecifyItems.mock.calls).toEqual(granted ? [[true]] : []);
      canvas.dispatchEvent(new Event("webglcontextlost", { cancelable: true }));
      canvas.dispatchEvent(new Event("webglcontextrestored"));
      expect(setRespecifyItems.mock.calls).toEqual(
        granted ? [[true], [true]] : [],
      );
      client.dispose();
      const attributes = lowLatencyCanvas
        ? { ...CONTEXT_ATTRIBUTES, desynchronized: true }
        : CONTEXT_ATTRIBUTES;
      expect(getContext.mock.calls).toEqual([
        ["webgl2", attributes],
        ["webgl2", attributes],
      ]);
      expect(loseContext).toHaveBeenCalledOnce();
    } finally {
      client.dispose();
      getContext.mockRestore();
    }
  });

  it("accepts saver with an automatic frame cap and rejects explicit credit knobs", () => {
    const options = {
      canvas: document.createElement("canvas"),
      core,
      endpoint,
    };
    for (const knob of [
      { creditWindow: 1 as const },
      { creditStage: "applied" as const },
    ]) {
      expect(() =>
        createRenderStreamClient({ ...options, ...knob, pacing: "saver" }),
      ).toThrow("pacing owns creditWindow and creditStage");
      const c = createRenderStreamClient({ ...options, ...knob });
      expect(() => c.setPacing!("saver")).toThrow(
        "setPacing conflicts with explicit credit knobs",
      );
      c.dispose();
    }
    const c = createRenderStreamClient({
      ...options,
      pacing: "saver",
      frameCap: "automatic",
    });
    expect(c.stats()).toMatchObject({
      pacing: "saver",
      creditStage: "applied",
      saverDisplayHz: null,
      saverCapacityHz: null,
    });
    expect(() => c.setPacing!("invalid" as never)).toThrow(
      'pacing must be "fidelity", "balanced" or "saver"',
    );
    c.dispose();
  });
  it("validates pacing and reserves explicit credit knobs", () => {
    const options = {
      canvas: document.createElement("canvas"),
      core,
      endpoint,
    };
    for (const pacing of ["fast", "", null, 1])
      expect(() =>
        createRenderStreamClient({ ...options, pacing: pacing as never }),
      ).toThrow(TypeError);
    for (const knob of [
      { creditWindow: 1 as const },
      { creditStage: "applied" as const },
    ]) {
      expect(() =>
        createRenderStreamClient({ ...options, ...knob, pacing: "balanced" }),
      ).toThrow(TypeError);
      const client = createRenderStreamClient({ ...options, ...knob });
      expect(() => client.setPacing!("balanced")).toThrow(TypeError);
      client.dispose();
      expect(() => client.setPacing!("balanced")).not.toThrow();
    }
    const client = createRenderStreamClient({
      ...options,
      endpoint: { ...endpoint, protocol: 18 },
      pacing: "balanced",
    });
    expect(client.stats()).toMatchObject({
      pacing: "balanced",
      pacingFallback: false,
      creditStage: "submitted",
      creditWindowGranted: null,
      starvedCycleShare: null,
      draws: 0,
    });
    expect(() => client.setPacing!("bad" as never)).toThrow(TypeError);
    client.setPacing!("fidelity");
    expect(client.stats().creditStage).toBe("applied");
    expect(() =>
      client.setEndpoint({ ...endpoint, protocol: 17 }),
    ).not.toThrow();
    client.dispose();
  });

  it("accepts /18 windows 1..8 and rejects invalid windows or an explicit large downgrade", () => {
    const canvas = document.createElement("canvas");
    for (const creditWindow of [1, 2, 3, 4, 5, 6, 7, 8] as const) {
      const client = createRenderStreamClient({
        canvas,
        core,
        endpoint: { ...endpoint, protocol: 18 },
        creditWindow,
      });
      if (creditWindow > 2)
        expect(() => client.setEndpoint({ ...endpoint, protocol: 16 })).toThrow(
          /creditWindow/,
        );
      client.dispose();
    }
    for (const creditWindow of [0, 9, 1.5, NaN, Infinity])
      expect(() =>
        createRenderStreamClient({
          canvas,
          core,
          endpoint: { ...endpoint, protocol: 18 },
          creditWindow: creditWindow as never,
        }),
      ).toThrow(/creditWindow/);
  });

  it("refuses bad extensions (TAG2), a bad credit window and a bad descriptor", () => {
    const canvas = document.createElement("canvas");
    // An extension that wants identities needs /13; ids are unique and non-empty.
    expect(() =>
      createRenderStreamClient({
        canvas,
        core,
        endpoint,
        extensions: [{ id: "x", wants: { groups: ["g"] } }],
      }),
    ).toThrow(/protocol 13/);
    expect(() =>
      createRenderStreamClient({
        canvas,
        core,
        endpoint,
        extensions: [{ id: "x" }, { id: "x" }],
      }),
    ).toThrow(/unique/);
    createRenderStreamClient({
      canvas,
      core,
      endpoint,
      extensions: [{ id: "x" }],
    }).dispose();
    expect(() =>
      createRenderStreamClient({
        canvas,
        core,
        endpoint,
        creditWindow: 3 as never,
      }),
    ).toThrow(/creditWindow/);
    expect(() =>
      createRenderStreamClient({
        canvas,
        core,
        endpoint: { ...endpoint, protocol: 9 as never },
      }),
    ).toThrow(RenderStreamEndpointError);
    expect(() =>
      createRenderStreamClient({
        canvas,
        core,
        endpoint,
        carrier: "quic" as never,
      }),
    ).toThrow(/carrier/);
    for (const coreLoadTimeoutMs of [0, -1, Number.NaN, Infinity, 2 ** 31])
      expect(() =>
        createRenderStreamClient({ canvas, core, endpoint, coreLoadTimeoutMs }),
      ).toThrow(/coreLoadTimeoutMs/);
    for (const carrier of ["auto", "websocket", "webtransport"] as const)
      createRenderStreamClient({ canvas, core, endpoint, carrier }).dispose();
  });

  it.each([
    "prefetchMaxInFlight",
    "prefetchBudgetBytes",
  ] as const)("validates %s as a non-negative safe integer", (option) => {
    const canvas = document.createElement("canvas");
    for (const value of [
      -1,
      0.5,
      Number.NaN,
      Infinity,
      Number.MAX_SAFE_INTEGER + 1,
    ])
      expect(() =>
        createRenderStreamClient({ canvas, core, endpoint, [option]: value }),
      ).toThrow(`${option} must be a non-negative safe integer`);
    for (const value of [0, 1, 64 << 20])
      createRenderStreamClient({
        canvas,
        core,
        endpoint,
        [option]: value,
      }).dispose();
  });

  it.each([
    11, 12,
  ] as const)("refuses v2 wants on /%i at construction", (protocol) => {
    for (const field of ["instance_id", "mouse_filter"] as const) {
      expect(() =>
        createRenderStreamClient({
          canvas: document.createElement("canvas"),
          core,
          endpoint: { ...endpoint, protocol },
          extensions: [{ id: "v2", wants: { fields: [field] } }],
        }),
      ).toThrow(TypeError);
    }
  });

  it("dispose is idempotent, before or after connect, and silences the client", async () => {
    const canvas = document.createElement("canvas");
    const statuses: RenderStreamStatus[] = [];
    const a = createRenderStreamClient({
      canvas,
      core,
      endpoint,
      onStatus: (s) => statuses.push(s),
    });
    a.dispose();
    a.dispose();
    a.connect();
    expect(statuses).toEqual([]);
    expect(a.stats()).toEqual({
      lowLatencyCanvas: false,
      damageModeCounts: [0, 0, 0, 0],
      damageUsP50: null,
      damagePermilleP50: null,
      damageRegionsP50: null,
      applied: 0,
      appliesPerSec: 0,
      creditRttMsP50: null,
      heapBytes: 0,
      carrier: null,
    });

    const b = createRenderStreamClient({
      canvas,
      core,
      endpoint,
      onStatus: (s) => statuses.push(s),
    });
    b.connect(); // the core load is in flight (and fails in jsdom)
    b.dispose();
    b.dispose();
    await new Promise((r) => setTimeout(r, 20));
    expect(statuses).toEqual([{ kind: "connecting" }]);
  });

  it("reports a core that cannot load as core-load-failed", async () => {
    const canvas = document.createElement("canvas");
    const statuses: RenderStreamStatus[] = [];
    // The failed load is the event to wait for: how long jsdom takes to refuse the core varies
    // with machine load (a fixed 20 ms sleep failed about 1 run in 3).
    let failed: () => void = () => {};
    const ended = new Promise<void>((r) => {
      failed = r;
    });
    const c = createRenderStreamClient({
      canvas,
      core,
      endpoint,
      onStatus: (s) => {
        statuses.push(s);
        if (s.kind === "failed") failed();
      },
    });
    c.connect();
    await ended;
    expect(statuses.at(-1)).toMatchObject({
      kind: "failed",
      reason: "core-load-failed",
    });
    c.dispose();
  });

  describe("the core load deadline", () => {
    const MS = 5000;

    function mount(
      steps: Parameters<typeof scriptedEnv>[0],
      /** null: the option left out. */
      coreLoadTimeoutMs: number | null = MS,
    ) {
      vi.useFakeTimers();
      const s = scriptedEnv(steps);
      loader.env = s.env;
      const statuses: RenderStreamStatus[] = [];
      const connects: string[] = [];
      const transport: RenderStreamTransportFactory = (e, sub) => {
        connects.push(`${e.url} ${sub}`);
        return {
          send() {},
          close() {},
          fetchResource: () => stall(),
        };
      };
      const c = createRenderStreamClient({
        canvas: document.createElement("canvas"),
        core: freshCore(),
        endpoint,
        transport,
        coreLoadTimeoutMs: coreLoadTimeoutMs ?? undefined,
        onStatus: (st) => statuses.push(st),
      });
      return { s, c, statuses, connects };
    }

    it.each([
      ["build fetch", { build: stall }],
      ["wasm fetch", { wasm: stall }],
      ["wasm hash", { digest: stall }],
      ["wasm compile", { compile: stall }],
      ["glue import", { glue: stall }],
      ["core init", { init: stall }],
    ] as const)("a stalled %s is core-load-failed at the deadline", async (step, steps) => {
      const { s, c, statuses, connects } = mount(steps);
      c.connect();
      await vi.advanceTimersByTimeAsync(MS - 1);
      expect(statuses).toEqual([{ kind: "connecting" }]);
      await vi.advanceTimersByTimeAsync(1);
      expect(statuses).toEqual([
        { kind: "connecting" },
        {
          kind: "failed",
          reason: "core-load-failed",
          detail: `timeout after ${MS} ms in ${step}`,
        },
      ]);
      expect(s.counts.cores).toBe(0);
      expect(connects).toEqual([]);
      c.dispose();
    });

    it("a body that stalls part-way, hashed as it arrives, is a stalled wasm fetch", async () => {
      const { c, statuses } = mount({
        subtle: false,
        body: () => streamOf([new Uint8Array(4)], "stall").stream,
      });
      c.connect();
      await vi.advanceTimersByTimeAsync(MS);
      expect(statuses.at(-1)).toEqual({
        kind: "failed",
        reason: "core-load-failed",
        detail: `timeout after ${MS} ms in wasm fetch`,
      });
      c.dispose();
    });

    it("defaults to 30 s", async () => {
      const { c, statuses } = mount({ wasm: stall }, null);
      c.connect();
      await vi.advanceTimersByTimeAsync(29_999);
      expect(statuses).toEqual([{ kind: "connecting" }]);
      await vi.advanceTimersByTimeAsync(1);
      expect(statuses.at(-1)).toEqual({
        kind: "failed",
        reason: "core-load-failed",
        detail: "timeout after 30000 ms in wasm fetch",
      });
      c.dispose();
    });

    it("dispose mid-load reports nothing more and installs nothing, however late the load", async () => {
      let compile: (m: WebAssembly.Module) => void = () => {};
      const { s, c, statuses, connects } = mount({
        compile: () => new Promise((r) => (compile = r)),
      });
      c.connect();
      await vi.advanceTimersByTimeAsync(100);
      const wasmFetch = s.fetches.find((f) => f.url.endsWith(".wasm"));
      c.dispose();
      await vi.advanceTimersByTimeAsync(0);
      expect(wasmFetch?.signal?.aborted).toBe(true);
      compile({} as WebAssembly.Module);
      await vi.advanceTimersByTimeAsync(MS * 2);
      expect(statuses).toEqual([{ kind: "connecting" }]);
      expect(s.counts).toEqual({ glues: 0, cores: 0 });
      expect(connects).toEqual([]);
    });

    it("a load that ends just inside the deadline connects", async () => {
      const { s, c, statuses, connects } = mount({
        wasm: () =>
          after(MS - 1, new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]).buffer),
      });
      c.connect();
      await vi.advanceTimersByTimeAsync(MS - 1);
      expect(s.counts).toEqual({ glues: 1, cores: 1 });
      expect(connects).toEqual([
        "ws://127.0.0.1:1/render-stream render-stream.12",
      ]);
      // Past the core deadline nothing fails: the connect deadline is the loop's now.
      await vi.advanceTimersByTimeAsync(2);
      expect(statuses.every((st) => st.kind === "connecting")).toBe(true);
      c.dispose();
    });

    it("connect after a timeout loads again", async () => {
      let wasm: () => Promise<ArrayBuffer> = stall;
      const { s, c, statuses, connects } = mount({ wasm: () => wasm() });
      c.connect();
      await vi.advanceTimersByTimeAsync(MS);
      expect(statuses.at(-1)).toMatchObject({ reason: "core-load-failed" });
      wasm = async () => new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0]).buffer;
      c.connect();
      await vi.advanceTimersByTimeAsync(0);
      expect(s.counts.cores).toBe(1);
      expect(connects).toHaveLength(1);
      c.dispose();
    });
  });
});

describe("endpoint protocol changes", () => {
  function mount(
    protocol: RenderStreamProtocol,
    extensions: RenderStreamExtension[] = [],
    resourceHints?: boolean,
    viewports?: boolean,
    staticParticles?: boolean,
    transparentClear?: boolean,
    staticShaders?: boolean,
    damageRedraw?: boolean,
    drawBatching?: boolean | number,
    coverTiles?: boolean,
    backingScale?: number,
    loadingPlaceholder?: "white" | "none" | "preview",
    loadingPreview?: { page?: 16 | 32 | 64; region?: 0 | 16 | 32 },
    damageLimits?: RenderStreamDamageLimits | null,
  ) {
    vi.useFakeTimers();
    const memory = new WebAssembly.Memory({ initial: 1 });
    const s = scriptedEnv({ init: async () => ({ memory }) });
    const base = s.glueModule.default();
    const instances: GswRs[] = [];
    let refuse = false;
    class GswRs extends base.GswRs {
      readonly options: {
        live_protocol: number;
        viewports?: boolean;
        transparent_clear?: boolean;
        coverTiles?: boolean;
        backing?: string;
      };
      readonly free = vi.fn();
      readonly set_window = vi.fn();
      readonly set_cover_tiles = vi.fn();
      readonly set_damage_limits = vi.fn();
      private backingScale = 1;
      readonly set_backing_scale = vi.fn((scale: number) => {
        this.backingScale = scale;
        this.canvas.width = Math.max(1, Math.floor(300 * scale));
        this.canvas.height = Math.max(1, Math.floor(150 * scale));
      });
      backing_info() {
        return JSON.stringify({
          scale: this.backingScale,
          backing_w: this.canvas.width,
          backing_h: this.canvas.height,
          presentation_w: 300,
          presentation_h: 150,
        });
      }
      set_static_shaders: ((on: boolean) => void) | undefined = vi.fn();
      set_draw_batching: ((mask: number) => void) | undefined = vi.fn();
      readonly reapply = vi.fn(() => 1);
      readonly payloads = new Set<string>();
      readonly live_reset = vi.fn((keep: boolean) => {
        if (!keep) this.payloads.clear();
      });
      readonly live_accept = vi.fn(() => 0);
      readonly particles_sync = () => "";
      readonly take_removed = () => new Uint32Array();
      readonly to_game = vi.fn((x: number, y: number) => [7, x, y]);
      readonly hit_test = vi.fn(() => -1);
      constructor(
        readonly canvas: HTMLCanvasElement,
        options: string,
      ) {
        super();
        if (refuse) throw new Error("rebuild refused");
        this.options = JSON.parse(options);
        instances.push(this);
      }
      rx() {
        expect(this.free).not.toHaveBeenCalled();
        return 0;
      }
      live_session(_len: number, offered: number) {
        return offered === this.options.live_protocol ? 0 : -1;
      }
      session_meta() {
        return JSON.stringify({
          session_id: "s",
          stream: { stream_id: "st" },
          viewport: { presentation_size: [300, 150] },
          resources: { fetch: "inline" },
        });
      }
    }
    class LiveCoding extends base.LiveCoding {
      decode_rx(_g: unknown, len: number) {
        return len;
      }
    }
    s.glueModule.default = () =>
      ({ ...base, GswRs, LiveCoding }) as ReturnType<
        typeof s.glueModule.default
      >;
    loader.env = s.env;
    const statuses: RenderStreamStatus[] = [];
    const onPresentation = vi.fn();
    const connections: {
      events: RenderStreamTransportEvents;
      sub: string;
      builtFor: number;
      send: ReturnType<typeof vi.fn>;
      close: ReturnType<typeof vi.fn>;
    }[] = [];
    const transport: RenderStreamTransportFactory = (_e, sub, events) => {
      const conn = {
        events,
        sub,
        builtFor: instances.at(-1)?.options.live_protocol ?? 0,
        send: vi.fn(),
        close: vi.fn(),
      };
      connections.push(conn);
      return {
        send: conn.send,
        close: conn.close,
        fetchResource: () => stall(),
      };
    };
    const canvas = document.createElement("canvas");
    Object.defineProperties(canvas, {
      clientWidth: { value: 300 },
      clientHeight: { value: 150 },
    });
    const c = createRenderStreamClient({
      canvas,
      core: freshCore(),
      endpoint: { ...endpoint, protocol },
      extensions,
      transport,
      applyOn: "frame",
      ...(resourceHints !== undefined ? { resourceHints } : {}),
      ...(staticParticles !== undefined ? { staticParticles } : {}),
      ...(staticShaders !== undefined ? { staticShaders } : {}),
      ...(damageRedraw !== undefined ? { damageRedraw } : {}),
      ...(damageLimits !== undefined ? { damageLimits } : {}),
      ...(drawBatching !== undefined ? { drawBatching } : {}),
      ...(coverTiles !== undefined ? { coverTiles } : {}),
      ...(backingScale !== undefined ? { backingScale } : {}),
      ...(loadingPlaceholder !== undefined ? { loadingPlaceholder } : {}),
      ...(loadingPreview !== undefined ? { loadingPreview } : {}),
      ...(viewports !== undefined ? { viewports } : {}),
      ...(transparentClear !== undefined ? { transparentClear } : {}),
      onStatus: (st) => statuses.push(st),
      onPresentation,
    });
    function open() {
      const conn = connections.at(-1);
      if (!conn) throw new Error("no connection");
      conn.events.open();
      conn.events.message(new Uint8Array([1]).buffer);
      return conn;
    }
    function draw(conn: ReturnType<typeof open>) {
      const stats = new Uint32Array(memory.buffer, 0, STAT_FIELDS.length);
      stats[STAT_FIELDS.indexOf("seq")] = 1;
      conn.events.message(new Uint8Array([1]).buffer);
      vi.advanceTimersToNextFrame();
    }
    return {
      c,
      canvas,
      instances,
      connections,
      statuses,
      onPresentation,
      memory,
      open,
      draw,
      refuseBuild: (on: boolean) => {
        refuse = on;
      },
    };
  }

  it("updates extension geometry before draw and reports each drawn session's presentation", async () => {
    const geometry: unknown[] = [];
    let designWidth: number | undefined;
    const h = mount(12, [
      {
        id: "geometry",
        onSession(session) {
          geometry.push([session.sessionId, session.presentation]);
          designWidth = session.presentation?.[0];
        },
        beforeDraw() {
          geometry.push(designWidth);
        },
      },
    ]);
    h.canvas.getBoundingClientRect = () => new DOMRect(0, 0, 300, 150);
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    const first = h.open();
    const g = h.instances[0];
    const stats = new Uint32Array(h.memory.buffer, 0, STAT_FIELDS.length);
    stats[STAT_FIELDS.indexOf("seq")] = 1;
    const record = new Uint8Array([1]).buffer;
    expect(h.onPresentation).not.toHaveBeenCalled();
    expect(h.c.toGame(150, 75)).toBeNull();
    first.events.message(record);
    vi.advanceTimersToNextFrame();
    await Promise.resolve();
    expect(h.onPresentation.mock.calls, JSON.stringify(h.statuses)).toEqual([
      [[300, 150], "s"],
    ]);
    expect(geometry).toEqual([["s", [300, 150]], 300]);
    expect(h.c.cssToPresentation(150, 75)).toEqual({ x: 150, y: 75 });
    expect(h.c.clientToGame(150, 75)?.item).toBe(7);

    first.events.close(4000, "presentation");
    expect(h.c.toGame(150, 75)).toBeNull();
    expect(h.c.clientToGame(150, 75)).toBeNull();
    const sessionMeta = vi.spyOn(g, "session_meta").mockReturnValue(
      JSON.stringify({
        session_id: "undrawn",
        viewport: { presentation_size: [900, 600] },
      }),
    );
    const undrawn = h.open();
    undrawn.events.message(record);
    expect(h.c.clientToGame(150, 75)).toBeNull();
    undrawn.events.close(4000, "presentation");
    sessionMeta.mockReturnValue(
      JSON.stringify({
        session_id: "same-size",
        viewport: { logical_size: [300, 150] },
      }),
    );
    const sameSize = h.open();
    sameSize.events.message(record);
    expect(h.onPresentation).toHaveBeenCalledOnce();
    expect(h.c.clientToGame(150, 75)).toBeNull();
    vi.advanceTimersToNextFrame();
    await Promise.resolve();
    expect(h.onPresentation).toHaveBeenLastCalledWith([300, 150], "same-size");
    expect(h.c.clientToGame(150, 75)?.item).toBe(7);

    sameSize.events.close(4000, "presentation");
    sessionMeta.mockReturnValue(
      JSON.stringify({
        session_id: "resized",
        viewport: { presentation_size: [900, 600], logical_size: [300, 150] },
      }),
    );
    const replacement = h.open();
    expect(h.onPresentation).toHaveBeenCalledTimes(2);
    expect(h.c.cssToPresentation(150, 75)).toEqual({ x: 150, y: 75 });
    replacement.events.message(record);
    vi.advanceTimersToNextFrame();
    await Promise.resolve();
    expect(h.onPresentation.mock.calls).toEqual([
      [[300, 150], "s"],
      [[300, 150], "same-size"],
      [[900, 600], "resized"],
    ]);
    expect(geometry).toEqual([
      ["s", [300, 150]],
      300,
      ["undrawn", [900, 600]],
      ["same-size", [300, 150]],
      300,
      ["resized", [900, 600]],
      900,
    ]);
    expect(h.c.cssToPresentation(150, 75)).toEqual({ x: 450, y: 300 });

    replacement.events.close(4000, "presentation");
    h.open().events.message(record);
    vi.advanceTimersToNextFrame();
    await Promise.resolve();
    expect(h.onPresentation).toHaveBeenCalledTimes(3);
    h.c.dispose();
  });

  it("waits for the replacement draw before resolving a pointer target", async () => {
    const beforeDraw = vi.fn(() => resolveTarget(150, 75));
    const h = mount(12, [{ id: "pick", beforeDraw }]);
    const resolveTarget = pointerTargetResolver(h.c);
    h.canvas.getBoundingClientRect = () => new DOMRect(0, 0, 300, 150);
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    const first = h.open();
    const g = h.instances[0];
    h.draw(first);
    g.hit_test.mockReturnValue(7);
    expect(resolveTarget(150, 75)?.key).toBe(7);
    g.hit_test.mockClear();

    first.events.close(4000, "presentation");
    const replacement = h.open();
    const beforeTransaction = resolveTarget(150, 75);
    h.draw(replacement);
    expect(beforeDraw).toHaveBeenCalledTimes(2);
    expect(beforeDraw).toHaveLastReturnedWith(null);
    expect(beforeTransaction).toBeNull();
    expect(g.hit_test).not.toHaveBeenCalled();
    expect(resolveTarget(150, 75)?.key).toBe(7);
    h.c.dispose();
  });

  it.each([
    [12, 13, false, [12, 13]],
    [13, 14, false, [13, 14]],
    [13, 14, true, [14]],
    [14, 13, false, [14, 13]],
    [16, 18, false, [16, 18]],
    [18, 16, false, [18, 16]],
  ] as const)("switches /%i to /%i (v2 wants: %s) at the connection boundary", async (from, to, wants, built) => {
    const h = mount(
      from,
      wants ? [{ id: "v2", wants: { fields: ["instance_id"] } }] : [],
    );
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    h.open();
    h.instances[0].payloads.add("resident");
    h.c.setEndpoint({ ...endpoint, protocol: to, presentation: [900, 600] });
    expect(h.instances.map((g) => g.options.live_protocol)).toEqual(built);
    expect(h.connections.at(-1)).toMatchObject({
      sub: `render-stream.${to}`,
      builtFor: to,
    });
    const conn = h.open();
    expect(JSON.parse(conn.send.mock.calls[0][0])).toMatchObject({
      protocol: `render-stream/${to}`,
      credit_window: to >= 18 ? 8 : 2,
    });
    expect(h.instances[0].free).toHaveBeenCalledTimes(built.length - 1);
    expect(h.instances.every((g) => g.canvas === h.canvas)).toBe(true);
    if (built.length > 1) {
      expect(h.instances[1].set_window).toHaveBeenCalledWith(900, 600);
      expect(h.instances[1].payloads.size).toBe(0);
    } else expect(h.instances[0].payloads.has("resident")).toBe(true);
    h.c.dispose();
  });

  it.each([
    [13, undefined, 13],
    [15, undefined, 13],
    [15, false, 13],
    [13, true, 15],
    [14, true, 15],
    [15, true, 15],
    [16, undefined, 16],
    [16, false, 16],
    [16, true, 16],
    [18, undefined, 18],
    [18, false, 18],
    [18, true, 18],
  ] as const)("endpoint /%i with resourceHints %s offers, builds and says /%i", async (protocol, hints, spoken) => {
    const h = mount(protocol, [], hints);
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    expect(h.connections[0]).toMatchObject({
      sub: `render-stream.${spoken}`,
      builtFor: spoken,
    });
    const conn = h.open();
    expect(JSON.parse(conn.send.mock.calls[0][0]).protocol).toBe(
      `render-stream/${spoken}`,
    );
    expect(JSON.parse(conn.send.mock.calls[0][0]).credit_window).toBe(
      spoken >= 18 ? 8 : 2,
    );
    expect(h.c.hints()).toEqual([]);
    const st = h.c.stats();
    expect("hintsReceived" in st).toBe(hints === true);
    h.c.dispose();
  });

  it("offers exactly render-stream.16 to a /16 endpoint, v2 wants and hints included", async () => {
    const h = mount(
      16,
      [{ id: "v2", wants: { fields: ["instance_id"] } }],
      true,
    );
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    expect(h.connections).toHaveLength(1);
    expect(h.connections[0]).toMatchObject({
      sub: "render-stream.16",
      builtFor: 16,
    });
    const conn = h.open();
    const hello = JSON.parse(conn.send.mock.calls[0][0]);
    expect(hello.protocol).toBe("render-stream/16");
    expect(hello.item_meta.fields).toEqual(["instance_id"]);
    expect("hintsReceived" in h.c.stats()).toBe(true);
    h.c.dispose();
  });

  it("builds the core with viewports on unless the option says false", async () => {
    for (const [option, built] of [
      [undefined, undefined],
      [true, undefined],
      [false, false],
    ] as const) {
      const h = mount(16, [], undefined, option);
      h.c.connect();
      await vi.advanceTimersByTimeAsync(0);
      expect(h.instances[0].options.viewports).toBe(built);
      // The offer and the hello are the same either way.
      expect(h.connections[0].sub).toBe("render-stream.16");
      expect(JSON.parse(h.open().send.mock.calls[0][0]).protocol).toBe(
        "render-stream/16",
      );
      h.c.dispose();
    }
    expect(() => mount(16, [], undefined, "no" as never)).toThrow(
      /viewports must be a boolean/,
    );
  });

  it("passes transparentClear only when enabled, including after a protocol rebuild", async () => {
    let defaultHello: unknown;
    for (const option of [undefined, false, true]) {
      const h = mount(13, [], undefined, undefined, undefined, option);
      h.c.connect();
      await vi.advanceTimersByTimeAsync(0);
      expect(h.instances[0].options.transparent_clear).toBe(
        option ? true : undefined,
      );
      expect(h.connections[0].sub).toBe("render-stream.13");
      const hello = JSON.parse(h.open().send.mock.calls[0][0]);
      if (option === undefined) defaultHello = hello;
      else expect(hello).toEqual(defaultHello);
      h.c.setEndpoint({ ...endpoint, protocol: 16 });
      expect(h.instances[1].options.transparent_clear).toBe(
        option ? true : undefined,
      );
      h.c.dispose();
    }
    expect(() =>
      mount(13, [], undefined, undefined, undefined, "yes" as never),
    ).toThrow(/transparentClear must be a boolean/);
  });

  it("drawBatching validates boolean/u32 options and forwards runtime masks", async () => {
    const set = vi.spyOn(WasmStreamCore.prototype, "setDrawBatching");
    try {
      for (const value of [undefined, false, true, 0, 1, 15, 0xffff_ffff]) {
        const h = mount(
          13,
          [],
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          value,
        );
        h.c.connect();
        await vi.advanceTimersByTimeAsync(0);
        if (value === undefined) {
          expect(set).not.toHaveBeenCalled();
          expect(h.instances[0].set_draw_batching).not.toHaveBeenCalled();
          h.c.setEndpoint({ ...endpoint, protocol: 14 });
          expect(set).not.toHaveBeenCalled();
          expect(h.instances[1].set_draw_batching).not.toHaveBeenCalled();
          // Explicit false must override an unknown executor default, then survive rebuilding.
          h.c.setDrawBatching?.(false);
          expect(h.instances[1].set_draw_batching).toHaveBeenLastCalledWith(0);
          h.c.setEndpoint(endpoint);
          expect(h.instances[2].set_draw_batching).toHaveBeenLastCalledWith(0);
        } else {
          expect(h.instances[0].set_draw_batching).toHaveBeenLastCalledWith(
            typeof value === "number" ? value : value ? 1 : 0,
          );
        }
        const instance = h.instances.at(-1)!;
        h.c.setDrawBatching?.(true);
        expect(instance.set_draw_batching).toHaveBeenLastCalledWith(1);
        h.c.setDrawBatching?.(false);
        expect(instance.set_draw_batching).toHaveBeenLastCalledWith(0);
        h.c.dispose();
        const calls = set.mock.calls.length;
        h.c.setDrawBatching?.(1);
        expect(set).toHaveBeenCalledTimes(calls);
        set.mockClear();
      }
      for (const bad of [-1, 1.5, NaN, Infinity, 0x1_0000_0000, "yes"]) {
        expect(() =>
          mount(
            13,
            [],
            undefined,
            undefined,
            undefined,
            undefined,
            undefined,
            undefined,
            bad as never,
          ),
        ).toThrow(/drawBatching must be a boolean or u32 mask/);
      }
    } finally {
      set.mockRestore();
    }
  });

  it("drawBatching survives replacement, retries frame settling and supports older glue", async () => {
    const cores: WasmStreamCore[] = [];
    const original = WasmStreamCore.prototype.setDrawBatching;
    const set = vi
      .spyOn(WasmStreamCore.prototype, "setDrawBatching")
      .mockImplementation(function (this: WasmStreamCore, mask: number) {
        cores.push(this);
        original.call(this, mask);
      });
    try {
      const h = mount(13);
      h.c.setDrawBatching?.(true);
      h.c.connect();
      await vi.advanceTimersByTimeAsync(0);
      expect(h.instances[0].set_draw_batching).toHaveBeenLastCalledWith(1);
      const core = cores[0],
        g = h.instances[0];
      h.c.setDrawBatching?.(0);
      g.reapply.mockReturnValueOnce(0);
      expect(core.settleParticles(1)).toBe(false);
      expect(core.settleParticles(1)).toBe(true);
      expect(core.settleParticles(1)).toBe(false);
      h.c.setDrawBatching?.(15);
      h.c.setEndpoint({ ...endpoint, protocol: 14 });
      expect(h.instances[1].set_draw_batching).toHaveBeenLastCalledWith(15);
      h.instances[1].set_draw_batching = undefined;
      expect(() => h.c.setDrawBatching?.(false)).not.toThrow();
      expect(() => h.c.setDrawBatching?.(-1)).toThrow(/drawBatching/);
      h.c.dispose();
    } finally {
      set.mockRestore();
    }
  });

  it("staticShaders defaults off, validates and forwards creation and runtime toggles", async () => {
    const set = vi.spyOn(WasmStreamCore.prototype, "setStaticShaders");
    try {
      for (const on of [undefined, false, true]) {
        const h = mount(13, [], undefined, undefined, undefined, undefined, on);
        h.c.connect();
        await vi.advanceTimersByTimeAsync(0);
        expect(set).toHaveBeenLastCalledWith(on ?? false);
        expect(h.instances[0].set_static_shaders).toHaveBeenLastCalledWith(
          on ?? false,
        );
        expect(typeof h.c.setStaticShaders).toBe("function");
        expect(() => h.c.setStaticShaders?.("yes" as never)).toThrow(
          /staticShaders must be a boolean/,
        );
        h.c.setStaticShaders?.(true);
        expect(h.instances[0].set_static_shaders).toHaveBeenLastCalledWith(
          true,
        );
        h.c.setStaticShaders?.(false);
        expect(h.instances[0].set_static_shaders).toHaveBeenLastCalledWith(
          false,
        );
        h.c.dispose();
        const calls = set.mock.calls.length;
        h.c.setStaticShaders?.(true);
        expect(set).toHaveBeenCalledTimes(calls);
      }
      expect(() =>
        mount(
          13,
          [],
          undefined,
          undefined,
          undefined,
          undefined,
          "no" as never,
        ),
      ).toThrow(/staticShaders must be a boolean/);
    } finally {
      set.mockRestore();
    }
  });

  it("staticShaders persists before connection and through replacement wasm instances", async () => {
    const h = mount(13);
    h.c.setStaticShaders?.(true);
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    expect(h.instances[0].set_static_shaders).toHaveBeenLastCalledWith(true);
    h.c.setEndpoint({ ...endpoint, protocol: 14 });
    expect(h.instances).toHaveLength(2);
    expect(h.instances[1].set_static_shaders).toHaveBeenLastCalledWith(true);
    h.c.setStaticShaders?.(false);
    h.c.setEndpoint({ ...endpoint, protocol: 13 });
    expect(h.instances[2].set_static_shaders).toHaveBeenLastCalledWith(false);
    h.c.dispose();
  });

  it("reapplies shader toggles on frame settling, retries pending work, and tolerates older glue", async () => {
    const h = mount(13);
    const settle = WasmStreamCore.prototype.settleParticles;
    const apply = WasmStreamCore.prototype.apply;
    const cores: WasmStreamCore[] = [];
    const originalSet = WasmStreamCore.prototype.setStaticShaders;
    const set = vi
      .spyOn(WasmStreamCore.prototype, "setStaticShaders")
      .mockImplementation(function (this: WasmStreamCore, on: boolean) {
        cores.push(this);
        originalSet.call(this, on);
      });
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    const c = cores[0];
    const g = h.instances[0];
    expect(settle.call(c, 1)).toBe(false);
    h.c.setStaticShaders?.(true);
    g.reapply.mockReturnValueOnce(0);
    expect(settle.call(c, 1)).toBe(false);
    expect(settle.call(c, 1)).toBe(true);
    expect(settle.call(c, 1)).toBe(false);
    h.c.setStaticShaders?.(false);
    expect(settle.call(c, 1)).toBe(true);
    g.set_static_shaders = undefined;
    expect(() => h.c.setStaticShaders?.(true)).not.toThrow();
    // A host apply also consumes the pending toggle, avoiding an extra reapply.
    apply.call(c, 1);
    expect(settle.call(c, 1)).toBe(false);
    h.c.dispose();
    set.mockRestore();
  });

  it("backing scale validates, dedupes, wakes and survives creation and rebuilds", async () => {
    const make = (scale?: number) =>
      mount(
        13,
        [],
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        scale,
      );
    for (const initial of [undefined, 1, 0.5]) {
      const h = make(initial);
      expect(h.c.getBackingScale?.()).toBeNull();
      h.c.connect();
      await vi.advanceTimersByTimeAsync(0);
      const g = h.instances[0];
      expect(g.options.backing).toBe(initial === 0.5 ? "0.5" : undefined);
      expect(h.c.getBackingScale?.()).toMatchObject({ scale: initial ?? 1 });
      const loop = (h.c as unknown as { loop: { wake(): void } }).loop;
      const wake = vi.spyOn(loop, "wake");
      const before = g.set_backing_scale.mock.calls.length;
      h.c.setBackingScale?.(0.25);
      expect(g.set_backing_scale).toHaveBeenCalledTimes(before + 1);
      expect(wake).toHaveBeenCalledTimes(1);
      expect(h.c.getBackingScale?.()).toEqual({
        scale: 0.25,
        backingWidth: 75,
        backingHeight: 37,
        presentationWidth: 300,
        presentationHeight: 150,
      });
      h.c.setBackingScale?.(0.25);
      expect(g.set_backing_scale).toHaveBeenCalledTimes(before + 1);
      expect(wake).toHaveBeenCalledTimes(1);
      h.draw(h.open());
      expect(h.c.toGame(240, 120)).toEqual({
        item: 7,
        point: { x: 240, y: 120 },
        drawn: { x: 240, y: 120 },
      });
      expect(g.to_game).toHaveBeenLastCalledWith(240, 120);
      for (const invalid of [0, -0.1, 1.1, NaN, Infinity, "0.5", null]) {
        expect(() => h.c.setBackingScale?.(invalid as number)).toThrow(
          TypeError,
        );
      }
      h.c.setEndpoint({ ...endpoint, protocol: 14 });
      await vi.advanceTimersByTimeAsync(0);
      expect(h.instances.at(-1)?.options.backing).toBe("0.25");
      expect(h.instances.at(-1)?.set_backing_scale).toHaveBeenLastCalledWith(
        0.25,
      );
      h.c.dispose();
      expect(h.c.getBackingScale?.()).toBeNull();
      const calls = h.instances.at(-1)?.set_backing_scale.mock.calls.length;
      h.c.setBackingScale?.(1);
      expect(h.instances.at(-1)?.set_backing_scale).toHaveBeenCalledTimes(
        calls ?? 0,
      );
    }
    const h = make();
    h.c.setBackingScale?.(0.5);
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    expect(h.instances[0].options.backing).toBe("0.5");
    h.c.dispose();
    for (const invalid of [0, -1, 1.1, NaN, Infinity, "0.5", null]) {
      expect(() => make(invalid as number)).toThrow(/backingScale/);
    }
  });

  it("loadingPlaceholder validates and reaches core creation and protocol rebuilds", async () => {
    const make = (value?: "white" | "none") =>
      mount(
        13,
        [],
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        value,
      );
    for (const invalid of ["invalid", "", null, true, 1, {}])
      expect(() => make(invalid as never)).toThrow(/loadingPlaceholder/);
    for (const value of [undefined, "white", "none"] as const) {
      const h = make(value);
      h.c.connect();
      await vi.advanceTimersByTimeAsync(0);
      expect(h.instances[0].options.loading_placeholder).toBe(
        value === "none" ? "none" : undefined,
      );
      const conn = h.open();
      expect(JSON.parse(conn.send.mock.calls[0][0])).not.toHaveProperty(
        "loading_placeholder",
      );
      expect(JSON.parse(conn.send.mock.calls[0][0])).not.toHaveProperty(
        "loadingPlaceholder",
      );
      h.c.setEndpoint({ ...endpoint, protocol: 14 });
      await vi.advanceTimersByTimeAsync(0);
      expect(h.instances.at(-1)?.options.loading_placeholder).toBe(
        value === "none" ? "none" : undefined,
      );
      h.c.dispose();
    }
  });

  it("preview requests its sizes in the hello and core and rejects protocol downgrades", async () => {
    for (const sizes of [undefined, {}, { page: 16, region: 0 }] as const) {
      const h = mount(
        21,
        [],
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        "preview",
        sizes,
      );
      h.c.connect();
      await vi.advanceTimersByTimeAsync(0);
      const expected = { page: sizes?.page ?? 64, region: sizes?.region ?? 32 };
      expect(h.instances[0].options.loading_previews).toEqual(expected);
      expect(h.instances[0].options.loading_placeholder).toBe("preview");
      const conn = h.open();
      expect(JSON.parse(conn.send.mock.calls[0][0]).loading_previews).toEqual(
        expected,
      );
      expect(() => h.c.setEndpoint({ ...endpoint, protocol: 20 })).toThrow(
        /protocol 21/,
      );
      h.c.dispose();
    }
    expect(() =>
      mount(
        20,
        [],
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        "preview",
      ),
    ).toThrow(/protocol 21/);
  });

  it("coverTiles validates, dedupes, wakes and persists before creation and rebuilds", async () => {
    const set = vi.spyOn(WasmStreamCore.prototype, "setCoverTiles");
    try {
      for (const initial of [undefined, false, true]) {
        const h = mount(
          13,
          [],
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          initial,
        );
        // Change before the core exists: creation must receive the stored value.
        h.c.setCoverTiles?.(false);
        h.c.connect();
        await vi.advanceTimersByTimeAsync(0);
        expect(h.instances[0].options.coverTiles).toBe(false);
        expect(h.instances[0].set_cover_tiles).toHaveBeenLastCalledWith(false);
        const calls = set.mock.calls.length;
        h.c.setCoverTiles?.(false);
        expect(set).toHaveBeenCalledTimes(calls);
        const loop = (h.c as unknown as { loop: { wake(): void } }).loop;
        const wake = vi.spyOn(loop, "wake");
        h.c.setCoverTiles?.(true);
        expect(set).toHaveBeenLastCalledWith(true);
        expect(h.instances[0].set_cover_tiles).toHaveBeenLastCalledWith(true);
        expect(wake).toHaveBeenCalledTimes(1);
        h.c.setCoverTiles?.(true);
        expect(wake).toHaveBeenCalledTimes(1);
        expect(() => h.c.setCoverTiles?.("yes" as never)).toThrow(TypeError);
        h.c.setCoverTiles?.(false);
        h.c.setEndpoint({ ...endpoint, protocol: 14 });
        await vi.advanceTimersByTimeAsync(0);
        expect(h.instances.at(-1)?.options.coverTiles).toBe(false);
        expect(h.instances.at(-1)?.set_cover_tiles).toHaveBeenLastCalledWith(
          false,
        );
        h.c.dispose();
        const disposedCalls = set.mock.calls.length;
        h.c.setCoverTiles?.(true);
        expect(set).toHaveBeenCalledTimes(disposedCalls);
      }
      expect(() =>
        mount(
          13,
          [],
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          "no" as never,
        ),
      ).toThrow(/coverTiles must be a boolean/);
    } finally {
      set.mockRestore();
    }
  });

  it("damageLimits stays unset by default, validates and reaches creation and runtime", async () => {
    const set = vi.spyOn(WasmStreamCore.prototype, "setDamageLimits");
    const at = (
      damageLimits: RenderStreamDamageLimits | null | undefined,
    ): ReturnType<typeof mount> =>
      mount(
        13,
        [],
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        true,
        undefined,
        undefined,
        undefined,
        undefined,
        undefined,
        damageLimits,
      );
    try {
      for (const unset of [undefined, null, {}]) {
        const plain = at(unset);
        plain.c.connect();
        await vi.advanceTimersByTimeAsync(0);
        expect(set).not.toHaveBeenCalled();
        expect(plain.instances[0].set_damage_limits).not.toHaveBeenCalled();
        plain.c.dispose();
      }

      const h = at({ callsMax: null });
      h.c.connect();
      await vi.advanceTimersByTimeAsync(0);
      expect(set).toHaveBeenLastCalledWith({
        callsMax: Number.POSITIVE_INFINITY,
      });
      const g = h.instances[0];
      expect(g.set_damage_limits).toHaveBeenLastCalledWith(
        undefined,
        undefined,
        Number.POSITIVE_INFINITY,
      );
      h.c.setDamageLimits?.({ regionsMax: 1, areaMax: 0.3, callsMax: 2 });
      expect(g.set_damage_limits).toHaveBeenLastCalledWith(1, 0.3, 2);
      const calls = set.mock.calls.length;
      h.c.setDamageLimits?.({ callsMax: 2, areaMax: 0.3, regionsMax: 1 });
      expect(set).toHaveBeenCalledTimes(calls);
      expect(() => h.c.setDamageLimits?.({ regionsMax: 65 })).toThrow(
        TypeError,
      );
      expect(() => h.c.setDamageLimits?.({ callsMax: 0 })).toThrow(
        /callsMax must be positive, Infinity or null/,
      );
      expect(g.set_damage_limits).toHaveBeenLastCalledWith(1, 0.3, 2);
      h.c.setDamageLimits?.(null);
      expect(g.set_damage_limits).toHaveBeenLastCalledWith(
        undefined,
        undefined,
        undefined,
      );
      h.c.dispose();
      const disposed = set.mock.calls.length;
      h.c.setDamageLimits?.({ regionsMax: 2 });
      expect(set).toHaveBeenCalledTimes(disposed);
      expect(() => at({ regionsMax: 0 })).toThrow(
        /regionsMax must be an integer in 1\.\.64/,
      );
    } finally {
      set.mockRestore();
    }
  });

  it("damageRedraw validates and reaches creation, runtime and protocol rebuilds", async () => {
    const set = vi.spyOn(WasmStreamCore.prototype, "setDamageRedraw");
    try {
      for (const on of [undefined, false, true]) {
        const h = mount(
          13,
          [],
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          on,
        );
        h.c.connect();
        await vi.advanceTimersByTimeAsync(0);
        expect(set).toHaveBeenLastCalledWith(on ?? false);
        expect(h.instances[0].options.damage_redraw).toBe(
          on ? true : undefined,
        );
        h.c.setDamageRedraw?.(true);
        expect(set).toHaveBeenLastCalledWith(true);
        h.c.setEndpoint({ ...endpoint, protocol: 14 });
        h.c.setDamageRedraw?.(false);
        expect(set).toHaveBeenLastCalledWith(false);
        expect(() => h.c.setDamageRedraw?.("yes" as never)).toThrow(
          /damageRedraw must be a boolean/,
        );
        h.c.dispose();
        const calls = set.mock.calls.length;
        h.c.setDamageRedraw?.(true);
        expect(set).toHaveBeenCalledTimes(calls);
      }
      expect(() =>
        mount(
          13,
          [],
          undefined,
          undefined,
          undefined,
          undefined,
          undefined,
          "no" as never,
        ),
      ).toThrow(/damageRedraw must be a boolean/);
    } finally {
      set.mockRestore();
    }
  });

  it("staticParticles reaches the core at creation, runtime, and after a protocol rebuild", async () => {
    const set = vi.spyOn(WasmStreamCore.prototype, "setStaticParticles");
    try {
      for (const on of [undefined, false, true]) {
        const h = mount(13, [], undefined, undefined, on);
        h.c.connect();
        await vi.advanceTimersByTimeAsync(0);
        expect(set).toHaveBeenLastCalledWith(on ?? false);
        expect(typeof h.c.setStaticParticles).toBe("function");
        h.c.setStaticParticles?.(true);
        expect(set).toHaveBeenLastCalledWith(true);
        h.c.setEndpoint({ ...endpoint, protocol: 14 });
        h.c.setStaticParticles?.(false);
        expect(set).toHaveBeenLastCalledWith(false);
        h.c.dispose();
        const calls = set.mock.calls.length;
        h.c.setStaticParticles?.(true);
        expect(set).toHaveBeenCalledTimes(calls);
      }
      expect(() => mount(13, [], undefined, undefined, "no" as never)).toThrow(
        /staticParticles must be a boolean/,
      );
    } finally {
      set.mockRestore();
    }
  });

  it("resets saver on visible, removes the listener on preset change and disposal", async () => {
    const reset = vi.spyOn(StreamLoop.prototype, "resetSaver");
    try {
      const h = mount(18);
      h.c.setPacing!("saver");
      h.c.connect();
      await vi.advanceTimersByTimeAsync(0);
      h.open();
      reset.mockClear();
      vi.spyOn(document, "visibilityState", "get").mockReturnValue("hidden");
      document.dispatchEvent(new Event("visibilitychange"));
      expect(reset).not.toHaveBeenCalled();
      vi.spyOn(document, "visibilityState", "get").mockReturnValue("visible");
      document.dispatchEvent(new Event("visibilitychange"));
      expect(reset).toHaveBeenCalledTimes(1);
      h.c.setPacing!("fidelity");
      reset.mockClear();
      document.dispatchEvent(new Event("visibilitychange"));
      expect(reset).not.toHaveBeenCalled();
      h.c.setPacing!("saver");
      h.c.dispose();
      reset.mockClear();
      document.dispatchEvent(new Event("visibilitychange"));
      expect(reset).not.toHaveBeenCalled();
    } finally {
      vi.restoreAllMocks();
    }
  });

  it("stores pacing before core load, then changes the live hello without rebuilding wasm", async () => {
    const h = mount(18);
    h.c.setPacing!("balanced");
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    h.open();
    expect(JSON.parse(h.connections[0].send.mock.calls[0][0])).toMatchObject({
      credit_window: 3,
      credit_stage: "submitted",
    });
    h.instances[0].payloads.add("resident");
    h.c.setPacing!("fidelity");
    expect(h.connections[0].close).toHaveBeenCalledExactlyOnceWith(
      1000,
      "pacing changed",
    );
    expect(h.instances).toHaveLength(1);
    expect(h.instances[0].payloads.has("resident")).toBe(true);
    h.open();
    expect(JSON.parse(h.connections[1].send.mock.calls[0][0])).toMatchObject({
      credit_window: 8,
      credit_stage: "applied",
    });
    expect(h.c.stats()).toMatchObject({
      pacing: "fidelity",
      creditStage: "applied",
    });
    expect(h.statuses.filter((s) => s.kind === "connecting")).toHaveLength(2); // loader + initial loop connect
    h.c.dispose();
  });

  it("frameCap: validated, switched at runtime, and woken by input on the canvas's document", async () => {
    const canvas = document.createElement("canvas");
    expect(() =>
      createRenderStreamClient({
        canvas,
        core,
        endpoint,
        frameCap: "sometimes" as never,
      }),
    ).toThrow(/frameCap must be "off" or "automatic"/);
    expect(() =>
      createRenderStreamClient({
        canvas,
        core,
        endpoint,
        frameCapBounds: { animationPx: "fast" as never },
      }),
    ).toThrow(/frameCapBounds\.animationPx/);
    const wake = vi.spyOn(StreamLoop.prototype, "wake");
    const setCap = vi.spyOn(StreamLoop.prototype, "setFrameCap");
    try {
      const h = mount(13);
      h.c.connect();
      await vi.advanceTimersByTimeAsync(0);
      h.open();
      expect(h.c.stats()).toMatchObject({
        frameCap: "off",
        frameCapEngaged: false,
        cappedFrames: 0,
        skippedFrames: 0,
      });
      expect(typeof h.c.setFrameCap).toBe("function");
      expect(typeof h.c.wake).toBe("function");
      // Off: no listener, and wake() does nothing.
      document.dispatchEvent(new Event("pointerdown"));
      h.c.wake?.();
      expect(wake).not.toHaveBeenCalled();
      h.c.setFrameCap?.("automatic");
      expect(setCap).toHaveBeenLastCalledWith("automatic", undefined);
      // Bounds go to the loop as given; a bad one is refused before anything changes.
      h.c.setFrameCap?.("automatic", { animationPx: 32 });
      expect(setCap).toHaveBeenLastCalledWith("automatic", { animationPx: 32 });
      expect(() => h.c.setFrameCap?.("automatic", { motionPx: -1 })).toThrow(
        /frameCapBounds\.motionPx/,
      );
      expect(h.c.stats().frameCap).toBe("automatic");
      for (const t of ["pointerdown", "touchstart", "keydown", "wheel"])
        document.dispatchEvent(new Event(t));
      expect(wake).toHaveBeenCalledTimes(4);
      h.c.wake?.();
      expect(wake).toHaveBeenCalledTimes(5);
      expect(() => h.c.setFrameCap?.("fast" as never)).toThrow(/frameCap/);
      h.c.setFrameCap?.("off");
      document.dispatchEvent(new Event("keydown"));
      expect(wake).toHaveBeenCalledTimes(5);
      h.c.setFrameCap?.("automatic");
      h.c.dispose();
      document.dispatchEvent(new Event("keydown"));
      expect(wake).toHaveBeenCalledTimes(5);
    } finally {
      wake.mockRestore();
      setCap.mockRestore();
    }
  });

  it("leaves the 13 to 15 hints offers alone and switches /15 to /16 at the connection boundary", async () => {
    const h = mount(15, [], true);
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    h.open();
    h.c.setEndpoint({ ...endpoint, protocol: 16 });
    expect(h.instances.map((g) => g.options.live_protocol)).toEqual([15, 16]);
    expect(h.connections.at(-1)).toMatchObject({
      sub: "render-stream.16",
      builtFor: 16,
    });
    h.c.dispose();
  });

  it("refuses resourceHints below protocol 13, at creation and on setEndpoint", async () => {
    expect(() => mount(12, [], true)).toThrow(
      /resourceHints needs protocol 13/,
    );
    const h = mount(13, [], true);
    expect(() => h.c.setEndpoint({ ...endpoint, protocol: 12 })).toThrow(
      /resourceHints needs protocol 13/,
    );
    h.c.dispose();
  });

  it("keeps the core and payloads for URL-only changes and a transport backoff reconnect", async () => {
    const h = mount(13);
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    h.open();
    h.instances[0].payloads.add("resident");
    h.c.setEndpoint({
      ...endpoint,
      protocol: 13,
      url: "ws://127.0.0.1:2/render-stream",
    });
    const conn = h.open();
    conn.events.close(1006, "dropped");
    await vi.advanceTimersByTimeAsync(20);
    expect(h.statuses.at(-1)).toEqual({
      kind: "reconnecting",
      attempt: 1,
      inMs: 1000,
    });
    await vi.advanceTimersByTimeAsync(1000);
    h.open();
    expect(h.connections).toHaveLength(3);
    expect(
      h.connections.every(
        (c) => c.builtFor === 13 && c.sub === "render-stream.13",
      ),
    ).toBe(true);
    expect(h.instances).toHaveLength(1);
    expect(h.instances[0].free).not.toHaveBeenCalled();
    expect(h.instances[0].live_reset).toHaveBeenCalledWith(true);
    expect(h.instances[0].payloads.has("resident")).toBe(true);
    h.c.dispose();
  });

  it("defers an idle client's new protocol until connect", async () => {
    const h = mount(12);
    h.c.setEndpoint({ ...endpoint, protocol: 13 });
    expect(h.instances).toHaveLength(0);
    expect(h.connections).toHaveLength(0);
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    expect(h.instances.map((g) => g.options.live_protocol)).toEqual([13]);
    expect(h.connections[0]).toMatchObject({
      sub: "render-stream.13",
      builtFor: 13,
    });
    h.c.dispose();
  });

  it("defers an ended client's new protocol while keeping its live core until connect", async () => {
    const h = mount(12);
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    const conn = h.open();
    h.instances[0].live_accept.mockReturnValue(ACCEPT_END);
    conn.events.message(new Uint8Array([2]).buffer);
    await vi.advanceTimersByTimeAsync(20);
    expect(conn.close).toHaveBeenCalledWith(1000, "end seen");
    conn.events.close(1000, "end seen");
    await vi.advanceTimersByTimeAsync(20);
    expect(h.statuses.at(-1)).toEqual({ kind: "ended" });
    h.c.setEndpoint({ ...endpoint, protocol: 13 });
    expect(h.instances.map((g) => g.options.live_protocol)).toEqual([12]);
    expect(h.instances[0].free).not.toHaveBeenCalled();
    expect(h.connections).toHaveLength(1);
    h.c.connect();
    expect(h.instances.map((g) => g.options.live_protocol)).toEqual([12, 13]);
    expect(h.instances[0].free).toHaveBeenCalledTimes(1);
    expect(h.connections.at(-1)).toMatchObject({
      sub: "render-stream.13",
      builtFor: 13,
    });
    h.open();
    h.c.dispose();
  });

  it.each([
    [false, false],
    [false, true],
    [true, false],
    [true, true],
  ])("stops after a rebuild failure (no WebGL2: %s, extension: %s), and connect can retry", async (noWebgl, extension) => {
    const error = vi.spyOn(console, "error").mockImplementation(() => {});
    const h = mount(
      12,
      extension
        ? [
            {
              id: "filters",
              onSession: (s) => {
                s.mouseFilter(7, "stop");
                s.pickOrder("tree");
              },
            },
          ]
        : [],
    );
    h.c.connect();
    await vi.advanceTimersByTimeAsync(0);
    const conn = h.open();
    h.draw(conn);
    expect(h.c.clientToGame(1, 1)?.item, JSON.stringify(h.statuses)).toBe(7);
    conn.events.message(new Uint8Array([2]).buffer);
    const probe = vi
      .spyOn(HTMLCanvasElement.prototype, "getContext")
      .mockReturnValue(
        noWebgl
          ? null
          : ({
              getExtension: () => null,
            } as unknown as WebGL2RenderingContext),
      );
    try {
      h.refuseBuild(true);
      expect(() =>
        h.c.setEndpoint({ ...endpoint, protocol: 13 }),
      ).not.toThrow();
      expect(h.statuses.at(-1)).toMatchObject({
        kind: "failed",
        reason: noWebgl ? "no-webgl2" : "core-load-failed",
      });
      expect(h.instances[0].free).toHaveBeenCalledTimes(1);
      expect(h.connections).toHaveLength(1);
      expect(h.c.toGame(1, 1)).toBeNull();
      expect(h.c.clientToGame(1, 1)).toBeNull();
      expect(pointerTargetResolver(h.c)(1, 1)).toBeNull();
      expect(error).not.toHaveBeenCalled();
      expect(vi.getTimerCount()).toBe(0);
      await vi.advanceTimersByTimeAsync(20_000);
      expect(h.connections).toHaveLength(1);
      h.refuseBuild(false);
      h.c.connect();
      expect(h.instances.map((g) => g.options.live_protocol)).toEqual([12, 13]);
      expect(h.connections.at(-1)).toMatchObject({
        sub: "render-stream.13",
        builtFor: 13,
      });
      h.draw(h.open());
      expect(h.c.clientToGame(1, 1)?.item).toBe(7);
      expect(h.instances[1].to_game).toHaveBeenCalledWith(1, 1);
      expect(pointerTargetResolver(h.c)(1, 1)).toBeNull();
      expect(h.instances[1].hit_test).toHaveBeenCalledWith(1, 1);
      expect(error).not.toHaveBeenCalled();
      h.c.dispose();
      expect(h.instances.map((g) => g.free.mock.calls.length)).toEqual([1, 1]);
    } finally {
      probe.mockRestore();
      error.mockRestore();
    }
  });
});

describe("lowLatencyContext", () => {
  type Gl = {
    attrs: WebGLContextAttributes;
    format: number;
    storage: ReturnType<typeof vi.fn> | undefined;
    extensions: string[];
  };
  async function start(options: Record<string, unknown>, gl: Partial<Gl> = {}) {
    vi.useFakeTimers();
    const { env } = scriptedEnv();
    loader.env = env;
    const canvas = document.createElement("canvas");
    const state: Gl = {
      attrs: { desynchronized: true, alpha: true },
      format: 0x8058,
      storage: vi.fn((format: number) => {
        state.format = format;
      }),
      extensions: [],
      ...gl,
    };
    const context = {
      getContextAttributes: () => state.attrs,
      MAX_TEXTURE_SIZE: 0x0d33,
      NO_ERROR: 0,
      getError: () => 0,
      getParameter: () => 4096,
      getSupportedExtensions: () => [],
      getExtension: (name: string) =>
        name === "WEBGL_lose_context"
          ? { loseContext() {} }
          : state.extensions.includes(name)
            ? {}
            : null,
      drawingBufferWidth: 640,
      drawingBufferHeight: 360,
      get drawingBufferFormat() {
        return state.format;
      },
      ...(state.storage ? { drawingBufferStorage: state.storage } : {}),
    };
    const getContext = vi
      .spyOn(canvas, "getContext")
      .mockReturnValue(context as unknown as WebGL2RenderingContext);
    const client = createRenderStreamClient({
      canvas,
      core: freshCore(),
      endpoint,
      transport: () => ({
        send() {},
        close() {},
        fetchResource: () => stall<never>(),
      }),
      lowLatencyCanvas: true,
      ...options,
    } as Parameters<typeof createRenderStreamClient>[0]);
    client.connect();
    await vi.advanceTimersByTimeAsync(0);
    return { client, canvas, getContext, state };
  }

  it("asks for an opaque canvas and reports what was granted", async () => {
    const { client, getContext } = await start(
      { lowLatencyContext: { alpha: false } },
      { attrs: { desynchronized: true, alpha: false } },
    );
    try {
      expect(getContext.mock.calls[0]).toEqual([
        "webgl2",
        { ...CONTEXT_ATTRIBUTES, desynchronized: true, alpha: false },
      ]);
      expect(client.stats().lowLatencyContext).toEqual({
        requested: { alpha: false },
        desynchronized: true,
        alpha: false,
        drawingBufferFormat: "rgba8",
        drawingBufferSize: [640, 360],
        issues: [],
      });
    } finally {
      client.dispose();
    }
  });

  it("keeps alpha for transparentClear and says why", async () => {
    const { client, getContext } = await start({
      lowLatencyContext: { alpha: false },
      transparentClear: true,
    });
    try {
      expect(getContext.mock.calls[0]?.[1]).toEqual({
        ...CONTEXT_ATTRIBUTES,
        desynchronized: true,
      });
      expect(client.stats().lowLatencyContext?.issues).toEqual([
        "alpha:false refused: transparentClear needs alpha",
      ]);
    } finally {
      client.dispose();
    }
  });

  it("requests the drawing buffer and requests it again after a context restore", async () => {
    const { client, canvas, state } = await start(
      { lowLatencyContext: { drawingBuffer: "rgba16f" } },
      { extensions: ["EXT_color_buffer_half_float"] },
    );
    try {
      expect(state.storage?.mock.calls).toEqual([[0x881a, 640, 360]]);
      expect(client.stats().lowLatencyContext).toMatchObject({
        drawingBufferFormat: "rgba16f",
        issues: [],
      });
      state.format = 0x8058;
      canvas.dispatchEvent(new Event("webglcontextlost", { cancelable: true }));
      canvas.dispatchEvent(new Event("webglcontextrestored"));
      expect(state.storage?.mock.calls).toHaveLength(2);
      expect(client.stats().lowLatencyContext?.drawingBufferFormat).toBe(
        "rgba16f",
      );
    } finally {
      client.dispose();
    }
  });

  it.each([
    [
      "rgba16f" as const,
      { extensions: [] },
      "rgba16f needs EXT_color_buffer_half_float or EXT_color_buffer_float",
    ],
    [
      "srgb8a8" as const,
      { storage: undefined },
      "drawingBufferStorage unsupported",
    ],
    [
      "srgb8a8" as const,
      { storage: vi.fn() },
      "drawingBufferStorage left rgba8",
    ],
  ])("records an unapplied %s request (%j)", async (drawingBuffer, gl, issue) => {
    const { client } = await start(
      { lowLatencyContext: { drawingBuffer } },
      gl,
    );
    try {
      expect(client.stats().lowLatencyContext).toMatchObject({
        drawingBufferFormat: "rgba8",
        issues: [issue],
      });
    } finally {
      client.dispose();
    }
  });

  it("ignores the request without lowLatencyCanvas and rejects bad values", async () => {
    const { client, getContext, state } = await start({
      lowLatencyCanvas: false,
      lowLatencyContext: { alpha: false, drawingBuffer: "rgba16f" },
    });
    try {
      expect(getContext.mock.calls[0]?.[1]).toEqual(CONTEXT_ATTRIBUTES);
      expect(state.storage).not.toHaveBeenCalled();
      expect(client.stats()).not.toHaveProperty("lowLatencyContext");
    } finally {
      client.dispose();
    }
    for (const lowLatencyContext of [
      { alpha: 0 },
      { drawingBuffer: "rgb565" },
      null,
    ])
      expect(() =>
        createRenderStreamClient({
          canvas: document.createElement("canvas"),
          core,
          endpoint,
          lowLatencyContext,
        } as unknown as Parameters<typeof createRenderStreamClient>[0]),
      ).toThrow(/lowLatencyContext/);
  });
});

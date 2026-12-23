import { afterEach, describe, expect, it, vi } from "vitest";
import { probeAstc } from "../src/astc-probe";
import { createRenderStreamClient } from "../src/index";
import { loadCore } from "../src/loader";
import { createOffscreenClient } from "../src/offscreen-client";
import { ENDPOINT, flush, harness, session, tx } from "./fakes";
import { scriptedEnv } from "./loader-env";

vi.mock("../src/loader", { spy: true });

const ASTC = "WEBGL_compressed_texture_astc";
const ETC = "WEBGL_compressed_texture_etc";
const LOST = 0x9242;

/** A context listing `extensions` whose compressed uploads leave `error`, with the errors `stale`
 * left by earlier calls. */
function context(extensions: string[], error = 0, stale: number[] = []) {
  const errors = [...stale];
  const gl = {
    MAX_TEXTURE_SIZE: 0x0d33,
    TEXTURE_BINDING_2D: 0x8069,
    TEXTURE_2D: 0x0de1,
    NO_ERROR: 0,
    CONTEXT_LOST_WEBGL: LOST,
    getContextAttributes: () => ({}),
    getParameter: (name: number) => (name === 0x8069 ? "bound" : 4096),
    getSupportedExtensions: () => extensions,
    getExtension: (name: string) =>
      extensions.includes(name)
        ? {}
        : name === "WEBGL_lose_context"
          ? { loseContext() {} }
          : null,
    isContextLost: () => false,
    createTexture: () => "scratch",
    bindTexture: vi.fn(),
    deleteTexture: vi.fn(),
    compressedTexImage2D: vi.fn((..._args: unknown[]) => {
      if (error !== 0) errors.push(error);
    }),
    getError: vi.fn(() => errors.shift() ?? 0),
  };
  return gl as typeof gl & WebGL2RenderingContext;
}

afterEach(() => {
  vi.unstubAllGlobals();
  vi.restoreAllMocks();
});

describe("probeAstc", () => {
  it.each([
    [0, true],
    [0x0500, false],
    [0x0505, false],
    [LOST, true],
  ])("reads its own error (%s → %s) and leaves the binding as it was", (error, ok) => {
    const gl = context([ASTC], error);
    expect(probeAstc(gl)).toBe(ok);
    // One read finds no stale error, one answers for the upload.
    expect(gl.getError).toHaveBeenCalledTimes(2);
    const [upload] = gl.compressedTexImage2D.mock.calls;
    expect(upload.slice(0, 6)).toEqual([0x0de1, 0, 0x93b0, 4, 4, 0]);
    expect(upload[6]).toHaveLength(16);
    expect(gl.bindTexture.mock.calls).toEqual([
      [0x0de1, "scratch"],
      [0x0de1, "bound"],
    ]);
    expect(gl.deleteTexture).toHaveBeenCalledExactlyOnceWith("scratch");
  });

  it("does not take an earlier call's errors for its own", () => {
    const stale = [0x0502, 0x0500];
    expect(probeAstc(context([ASTC], 0, stale))).toBe(true);
    expect(probeAstc(context([ASTC], 0x0502, stale))).toBe(false);
  });

  it("stops reading stale errors after a bound", () => {
    const gl = context([ASTC], 0, Array(100).fill(0x0502));
    expect(probeAstc(gl)).toBe(false);
    expect(gl.getError).toHaveBeenCalledTimes(9);
  });

  it("uploads nothing without the extension", () => {
    const gl = context([]);
    expect(probeAstc(gl)).toBe(false);
    expect(gl.compressedTexImage2D).not.toHaveBeenCalled();
  });
});

/** The core options and the hello of one client on `gl`. */
async function offer(
  kind: "main" | "worker",
  gl: ReturnType<typeof context>,
  options: {
    directAstc?: boolean;
    transcoder?: boolean;
    oldCore?: boolean;
    beforeOpen?: () => void;
  },
) {
  const { glueModule } = scriptedEnv();
  const mod = glueModule.default();
  let start = "";
  class Core extends mod.GswRs {
    constructor(_canvas: unknown, json: string) {
      super();
      start = json;
    }
    transcode_failed_current() {
      return "";
    }
  }
  if (!options.oldCore) Object.assign(Core.prototype, { stop_astc: () => 0 });
  vi.mocked(loadCore).mockResolvedValue({
    mod: { ...mod, GswRs: Core },
    memory: new WebAssembly.Memory({ initial: 1 }),
  } as unknown as Awaited<ReturnType<typeof loadCore>>);
  vi.stubGlobal(
    "Worker",
    class {
      onmessage: ((m: { data: unknown }) => void) | null = null;
      postMessage() {
        queueMicrotask(() => this.onmessage?.({ data: { type: "ready" } }));
      }
      terminate() {}
    },
  );
  const sent: string[] = [];
  let socket: { onopen: (() => void) | null } | undefined;
  vi.stubGlobal(
    "WebSocket",
    class {
      static readonly OPEN = 1;
      static readonly CLOSED = 3;
      readonly readyState = 1;
      onopen: (() => void) | null = null;
      constructor() {
        socket = this;
      }
      send(text: string) {
        sent.push(text);
      }
      close() {}
    },
  );
  const canvas = Object.assign(new EventTarget(), {
    width: 640,
    height: 360,
    getContext: () => gl,
    ownerDocument: document,
    getBoundingClientRect: () => ({ width: 640, height: 360 }),
  });
  const common = {
    core: { glueUrl: "/core.js", wasmUrl: "/core.wasm" },
    endpoint: {
      url: "ws://127.0.0.1:1/render-stream",
      resourceBase: "",
      token: null,
      protocol: 24 as const,
    },
    carrier: "websocket" as const,
    ...(options.directAstc === undefined
      ? {}
      : { directAstc: options.directAstc }),
    ...(options.transcoder
      ? { textureTranscoder: { wasmUrl: "/basis_transcoder.wasm" } }
      : {}),
  };
  const client =
    kind === "main"
      ? createRenderStreamClient({
          ...common,
          canvas: canvas as unknown as HTMLCanvasElement,
        })
      : createOffscreenClient({
          ...common,
          canvas: canvas as unknown as OffscreenCanvas,
          layout: () => ({ css: [640, 360], dprMilli: 1000 }),
        });
  try {
    client.connect();
    await vi.waitFor(() => expect(socket).toBeDefined());
    options.beforeOpen?.();
    socket?.onopen?.();
    return { core: JSON.parse(start), hello: JSON.parse(sent[0]) };
  } finally {
    client.dispose();
  }
}

describe.each(["main", "worker"] as const)("%s client ASTC offer", (kind) => {
  it.each([
    [
      "with ASTC",
      {},
      [ETC, ASTC],
      "block,astc,astcmax4096,decoded",
      "etc2,astc",
    ],
    [
      "with a transcoder",
      { transcoder: true },
      [ETC, ASTC],
      "block,astc,astcmax4096,uastc,decoded",
      "etc2,astc",
    ],
    ["without ASTC", {}, [ETC], "block,decoded", "etc2"],
    [
      "without ASTC, with a transcoder",
      { transcoder: true },
      [ETC],
      "block,uastc,decoded",
      "etc2",
    ],
    [
      "switched off",
      { directAstc: false },
      [ETC, ASTC],
      "block,decoded",
      "etc2,astc",
    ],
    [
      "switched off without compressed formats",
      { directAstc: false },
      [],
      "decoded",
      "none",
    ],
    ["without compressed formats", {}, [], "decoded", "none"],
    [
      "on a core without support",
      { oldCore: true },
      [ETC, ASTC],
      "block,decoded",
      "etc2,astc",
    ],
  ] as const)("%s", async (_name, options, extensions, encodings, formats) => {
    const { core, hello } = await offer(
      kind,
      context([...extensions]),
      options,
    );
    expect(hello.texture_encodings).toBe(encodings);
    expect(hello.gpu_formats).toBe(formats);
    expect(core.texture_encodings).toBe(encodings);
    expect(core).not.toHaveProperty("gpu_format_mask");
    // Proofs follow the option, not the GPU: a block-only context culls with them too.
    const on =
      !("directAstc" in options && !options.directAstc) &&
      !("oldCore" in options);
    expect(core.opacity_maps).toBe(on ? true : undefined);
  });

  it.each([
    [8192, 8192],
    // A lost context answers null; the last known limit stands.
    [null, 4096],
  ])("states the limit the context has when the socket opens (%s)", async (now, stated) => {
    const gl = context([ETC, ASTC]);
    const read = gl.getParameter;
    const { hello } = await offer(kind, gl, {
      beforeOpen: () => {
        gl.getParameter = ((name: number) =>
          name === gl.MAX_TEXTURE_SIZE
            ? now
            : read(name)) as typeof gl.getParameter;
      },
    });
    expect(hello.texture_encodings).toBe(`block,astc,astcmax${stated},decoded`);
  });

  it("masks ASTC everywhere when the probe upload fails", async () => {
    const gl = context([ETC, ASTC], 0x0502);
    const { core, hello } = await offer(kind, gl, {});
    expect(gl.compressedTexImage2D).toHaveBeenCalledOnce();
    expect(hello.texture_encodings).toBe("block,decoded");
    expect(hello.gpu_formats).toBe("etc2");
    expect(core).toMatchObject({
      texture_encodings: "block,decoded",
      gpu_format_mask: "astc",
    });
  });
});

describe("the texture limit in the loop", () => {
  function limitLoop(initial = 8192) {
    let side: number | undefined = initial;
    const h = harness(2, {
      directAstc: true,
      canvas: () => ({
        backing: [640, 360],
        css: [640, 360],
        dprMilli: 1000,
        gpuFormats: "etc2,astc",
        maxTextureSide: side,
      }),
    });
    const setMaxTextureSide = vi.fn();
    Object.assign(h.core, { setMaxTextureSide });
    h.loop.connect();
    h.last().on.open();
    const hello = () => h.last().sent[0].texture_encodings;
    return { h, hello, setMaxTextureSide, set: (n?: number) => (side = n) };
  }

  it("states and selects under the limit read when each socket opens", async () => {
    const { h, hello, setMaxTextureSide, set } = limitLoop();
    expect(hello()).toBe("block,astc,astcmax8192,decoded");
    expect(setMaxTextureSide).toHaveBeenLastCalledWith(8192);
    set(4096);
    h.loop.setEndpoint({ ...ENDPOINT, token: "next" });
    h.last().on.open();
    expect(hello()).toBe("block,astc,astcmax4096,decoded");
    expect(setMaxTextureSide).toHaveBeenLastCalledWith(4096);
  });

  it("selects under no larger limit than the hello stated, before its session and not after", () => {
    const { h, hello, setMaxTextureSide, set } = limitLoop(4096);
    expect(hello()).toBe("block,astc,astcmax4096,decoded");
    set(8192);
    h.loop.contextLost();
    h.loop.contextRestored();
    h.clock.frame();
    expect(setMaxTextureSide.mock.calls).toEqual([[4096], [4096]]);
    // The next hello states the larger one.
    h.loop.setEndpoint({ ...ENDPOINT, token: "next" });
    h.last().on.open();
    expect(hello()).toBe("block,astc,astcmax8192,decoded");
    expect(setMaxTextureSide).toHaveBeenLastCalledWith(8192);
    // A smaller one applies at once.
    set(2048);
    h.loop.contextLost();
    h.loop.contextRestored();
    h.clock.frame();
    expect(setMaxTextureSide).toHaveBeenLastCalledWith(2048);
  });

  it("applies a restored context's limit before fetching any resident body", async () => {
    const { h, setMaxTextureSide, set } = limitLoop();
    const t = h.last();
    t.on.message(session());
    t.on.message(tx(1));
    h.clock.frame();
    let fallback: { refused: string[]; replacements: string[] } | undefined;
    setMaxTextureSide.mockImplementation(() => {
      fallback = { refused: ["full"], replacements: ["reduced"] };
    });
    Object.assign(h.core, {
      takeUploadFallback: () => {
        const f = fallback;
        fallback = undefined;
        return f;
      },
    });
    const missing = vi.spyOn(h.core, "restoreMissing");
    setMaxTextureSide.mockClear();
    set(4096);
    h.loop.contextLost();
    h.clock.frame();
    expect(setMaxTextureSide).not.toHaveBeenCalled();
    h.loop.contextRestored();
    h.clock.frame();
    expect(setMaxTextureSide).toHaveBeenCalledExactlyOnceWith(4096);
    expect(setMaxTextureSide).toHaveBeenCalledBefore(missing);
    await flush();
    h.clock.frame();
    expect(t.gets.map((g) => g.path.split("/").at(-1))).toEqual(["reduced"]);
  });
});

describe("rejected ASTC in the loop", () => {
  function astcLoop(probe: () => boolean) {
    const h = harness(2, { directAstc: true, probeAstc: probe });
    let stopped = false;
    let fallback: { refused: string[]; replacements: string[] } | undefined;
    const reject = () => {
      stopped = true;
      fallback = { refused: ["astc"], replacements: ["decoded"] };
    };
    Object.assign(h.core, {
      astcStopped: () => stopped,
      stopAstc: vi.fn(reject),
      takeUploadFallback: () => {
        const f = fallback;
        fallback = undefined;
        return f;
      },
    });
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session());
    return { h, reject };
  }

  it("fetches decoded once after a rejected upload and drops ASTC from later hellos", async () => {
    const { h, reject } = astcLoop(() => true);
    const t = h.last();
    t.on.message(tx(1));
    reject();
    h.clock.frame();
    expect(t.gets.map((g) => g.path)).toEqual(["/resources/sha256/decoded"]);
    expect(t.acks()).toContain("applied 1");
    t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    h.clock.frame();
    expect(h.core.calls).toContain("take decoded");
    expect(h.core.calls.at(-1)).toMatch(/^draw/);
    expect(t.gets).toHaveLength(1);
    expect(h.statuses.some((s) => s.kind === "failed")).toBe(false);
  });

  it.each([
    true,
    false,
  ])("probes again after a context restore (ok %s), before any restore fetch", async (ok) => {
    const probe = vi.fn(() => ok);
    const { h } = astcLoop(probe);
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    expect(probe).not.toHaveBeenCalled();
    h.core.missing = ["aa"];
    const missing = vi.spyOn(h.core, "restoreMissing");
    h.loop.contextLost();
    h.loop.contextRestored();
    h.clock.frame();
    t.gets.find((g) => g.path.endsWith("aa"))?.resolve(200);
    await flush();
    h.clock.frame();
    h.clock.frame();
    expect(probe).toHaveBeenCalledOnce();
    expect(probe).toHaveBeenCalledBefore(missing);
    expect(t.gets.map((g) => g.path.split("/").at(-1))).toEqual(
      ok ? ["aa"] : ["aa", "decoded"],
    );
  });

  // The core answers whether anything left residency, so the loop asks before every idle redraw.
  it.each([
    ["an awaited page left residency", true],
    ["the probe failed with its fallback cached", false],
  ])("revisits before an idle restore redraw when %s", async (_name, ok) => {
    const { h } = astcLoop(() => ok);
    const stopAstc = vi.fn();
    Object.assign(h.core, { stopAstc, takeUploadFallback: () => undefined });
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    const before = h.core.calls.length;
    h.loop.contextLost();
    h.loop.contextRestored();
    h.clock.frame();
    expect(stopAstc).toHaveBeenCalledTimes(ok ? 0 : 1);
    expect(h.core.calls.slice(before)).toEqual(["revisit 1", "redraw 1"]);
    expect(t.gets).toHaveLength(0);
  });

  it("leaves the re-lowering to a transaction waiting through the restore", async () => {
    const { h } = astcLoop(() => true);
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    h.loop.contextLost();
    t.on.message(tx(2, ["bb"]));
    const before = h.core.calls.length;
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.core.calls.slice(before)).not.toContain("revisit 1");
  });
});

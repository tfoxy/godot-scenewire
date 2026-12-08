import { afterEach, expect, it, vi } from "vitest";
import { ACCEPT_NEEDS_PAYLOADS, STAT_FIELDS } from "../src/abi";
import { createRenderStreamClient } from "../src/client";
import { loadCore } from "../src/loader";
import type { RenderStreamStatus } from "../src/loop";
import { createOffscreenClient } from "../src/offscreen-client";
import { scriptedEnv } from "./loader-env";

vi.mock("../src/loader", { spy: true });

afterEach(() => {
  vi.unstubAllGlobals();
  vi.restoreAllMocks();
});

const uastc = "ab".repeat(32);
const decoded = "cd".repeat(32);
const core = {
  glueUrl: "https://example.test/rs_gsw_wasm_client.js",
  wasmUrl: "https://example.test/rs_gsw_wasm_bg.wasm",
};
const endpoint = {
  url: "ws://example.test/render-stream",
  resourceBase: "https://example.test",
  token: null,
  protocol: 12 as const,
};

type Outcome =
  | "success"
  | "invalid"
  | "reset"
  | "failure"
  | "restore"
  | "restore-failure";

for (const scope of ["page", "receiver worker"] as const) {
  it.each([
    "success",
    "failure",
    "invalid",
    "reset",
    "restore",
    "restore-failure",
  ] as const)(`handles a KTX2 %s in the ${scope}`, async (outcome) => {
    await play(scope, outcome);
  });
}

async function play(
  scope: "page" | "receiver worker",
  outcome: Outcome,
): Promise<void> {
  let socket!: Socket;
  class Socket {
    static readonly OPEN = 1;
    static readonly CLOSED = 3;
    readonly readyState = Socket.OPEN;
    readonly send = vi.fn();
    readonly close = vi.fn();
    onopen: (() => void) | null = null;
    onmessage: ((event: { data: ArrayBuffer }) => void) | null = null;
    constructor() {
      socket = this;
    }
  }
  let frame!: FrameRequestCallback;
  vi.stubGlobal("requestAnimationFrame", (request: FrameRequestCallback) => {
    frame = request;
    return 1;
  });
  vi.stubGlobal("cancelAnimationFrame", vi.fn());
  vi.stubGlobal("WebSocket", Socket);

  let worker!: TextureWorker;
  class TextureWorker {
    onmessage: ((event: { data: unknown }) => void) | null = null;
    onerror: ((event: { message: string }) => void) | null = null;
    terminate = vi.fn();
    postMessage = vi.fn((r: { type: string }) => {
      if (r.type === "init")
        queueMicrotask(() => this.onmessage?.({ data: { type: "ready" } }));
    });
    constructor() {
      worker = this;
    }
  }
  vi.stubGlobal("Worker", TextureWorker);

  const memory = new WebAssembly.Memory({ initial: 1 });
  const stats = new Uint32Array(memory.buffer, 128, STAT_FIELDS.length);
  const bytes = new Uint8Array(memory.buffer);
  bytes.fill(0xab, 512, 544);
  bytes[544] = 3;
  const body = new ArrayBuffer(32);
  const header = new DataView(body);
  header.setUint32(20, 7, true); // BC rejects this width
  header.setUint32(24, 8, true);
  const get = vi.fn(
    async (url: string) =>
      new Response(url.endsWith(uastc) ? body : Uint8Array.of(42)),
  );
  vi.stubGlobal("fetch", get);
  const staged = new Set<string>();
  const verify = vi.fn((_len: number, _hash: string) =>
    outcome === "invalid" ? -1 : 0,
  );
  const stageCompressed = vi.fn((_len: number, hash: string) => {
    staged.add(hash);
    return 0;
  });
  const take = vi.fn((h: string) => (staged.delete(h) ? 0 : -1));
  const apply = vi.fn(() => 0);
  const paint = vi.fn(() => 0);
  const restoreVerify = vi.fn((_len: number, _hash: string) => 0);
  const restoreStage = vi.fn(
    (_len: number, _hash: string, _format: string) => 0,
  );
  const restoreUnavailable = vi.fn((_hash: string) => 1);
  let restoring = false;
  const fallback = vi.fn((_hash: string) => decoded);
  const base = scriptedEnv().glueModule.default();
  const setMaxTextureSide = vi.fn();
  class Core extends base.GswRs {
    set_max_texture_side = setMaxTextureSide;
    rx = () => 0;
    alloc_payload = () => 1024;
    particles_sync = () => "";
    needed_count = () => 1;
    needed_ptr = () => 512;
    needed_kinds_ptr = () => 544;
    stats_ptr = () => 128;
    check_fetch = () => "";
    names_mask = (hashes: string) => new Uint8Array(hashes.length / 64).fill(1);
    error = () => "resource-hash: KTX2 hash mismatch";
    is_ktx2 = (hash: string) => !restoring && hash === uastc;
    is_restore_ktx2 = (hash: string) => restoring && hash === uastc;
    stage_restore_ktx2 = restoreVerify;
    stage_restore_transcoded = restoreStage;
    restore_unavailable = restoreUnavailable;
    restore_missing = () => (restoring ? uastc : "");
    draw = paint;
    is_staged = (hash: string) => staged.has(hash);
    stage_ktx2 = verify;
    stage_transcoded = stageCompressed;
    // Existing streams remain the staging path for decoded bodies.
    stream_begin = () => 1;
    stream_chunk_ptr = () => 1024;
    stream_commit = () => 0;
    stream_finish = () => {
      staged.add(decoded);
      return 0;
    };
    restore_take = take;
    revisit = vi.fn(() => 1);
    apply = apply;
    live_accept = () => {
      const seq = bytes[0];
      stats[STAT_FIELDS.indexOf("seq")] = seq;
      stats[STAT_FIELDS.indexOf("frame")] = seq;
      return seq === 1 ? ACCEPT_NEEDS_PAYLOADS : 0;
    };
    session_meta = () =>
      JSON.stringify({
        session_id: "session",
        stream: { stream_id: "stream" },
        viewport: { presentation_size: [300, 150] },
        resources: { fetch: "http", http_path: "/r/" },
      });
    delivery_json = () => '{"gpu_formats":"bptc,etc2"}';
    transcode_failed_current(hash: string) {
      return fallback(hash);
    }
  }
  class LiveCoding extends base.LiveCoding {
    decode_rx(_g: unknown, len: number) {
      return len;
    }
  }
  const loaded = {
    mod: { ...base, GswRs: Core, LiveCoding } as unknown as Awaited<
      ReturnType<typeof loadCore>
    >["mod"],
    memory,
  };
  vi.mocked(loadCore).mockResolvedValue(loaded);
  const canvas = document.createElement("canvas");
  const maxTextureSize = 0x0d33;
  const getParameter = vi.fn(() => 4096);
  vi.spyOn(canvas, "getContext").mockReturnValue({
    MAX_TEXTURE_SIZE: maxTextureSize,
    getContextAttributes: () => ({ desynchronized: false }),
    getParameter,
    getSupportedExtensions: () => ["WEBGL_compressed_texture_etc"],
    getExtension: () => null,
  } as unknown as WebGL2RenderingContext);
  const onStatus = vi.fn<(status: RenderStreamStatus) => void>();
  const options = {
    core,
    endpoint,
    carrier: "websocket" as const,
    fetchInWorker: false,
    textureTranscoder: {
      wasmUrl: "https://example.test/basis_transcoder.wasm",
    },
    onStatus,
  };
  const client =
    scope === "page"
      ? createRenderStreamClient({ ...options, canvas })
      : createOffscreenClient(
          {
            ...options,
            canvas: canvas as unknown as OffscreenCanvas,
            layout: () => ({ css: [300, 150], dprMilli: 1000 }),
          },
          loaded,
        );
  const send = (value: number) =>
    socket.onmessage?.({ data: Uint8Array.of(value).buffer });
  const draw = () => frame(performance.now());
  const message = () => worker.postMessage.mock.calls.at(-1)?.[0];
  const transcodeResult = (id: number) =>
    worker.onmessage?.({
      data: {
        type: "result",
        id,
        ok: true,
        target: 1,
        data: new ArrayBuffer(id === 2 ? 368 : 16),
        level0Bytes: id === 2 ? 256 : 16,
      },
    });
  try {
    client.connect();
    await vi.waitFor(() => expect(socket).toBeDefined());
    expect(getParameter).toHaveBeenCalledExactlyOnceWith(maxTextureSize);
    expect(setMaxTextureSide).toHaveBeenCalledExactlyOnceWith(4096);
    socket.onopen?.();
    send(0); // session
    send(1); // this transaction needs UASTC
    draw();
    await vi.waitFor(() => expect(verify).toHaveBeenCalledWith(32, uastc));
    if (outcome === "invalid") {
      await vi.waitFor(() => {
        draw();
        expect(onStatus).toHaveBeenLastCalledWith(
          expect.objectContaining({ reason: "resource-hash-mismatch" }),
        );
      });
      expect(worker.postMessage).toHaveBeenCalledTimes(1); // init only
      expect(fallback).not.toHaveBeenCalled();
      return;
    }
    await vi.waitFor(() =>
      expect(message()).toMatchObject({
        type: "transcode",
        id: 1,
        families: 8,
      }),
    );
    expect(verify.mock.invocationCallOrder[0]).toBeLessThan(
      worker.postMessage.mock.invocationCallOrder[1],
    );
    send(2); // unrelated transaction applies while the worker is busy
    draw();
    expect(apply).toHaveBeenCalledTimes(2);
    if (outcome === "failure") {
      worker.onerror?.({ message: "worker crashed" });
      await vi.waitFor(() => {
        draw();
        expect(get.mock.calls.map(([url]) => url.split("/").at(-1))).toEqual([
          uastc,
          decoded,
        ]);
      });
      await vi.waitFor(() => {
        draw();
        expect(take).toHaveBeenCalledWith(decoded);
      });
      expect(fallback).toHaveBeenCalledExactlyOnceWith(uastc);
      expect(stageCompressed).not.toHaveBeenCalled();
    } else {
      if (outcome === "reset")
        client.setEndpoint({ ...endpoint, url: `${endpoint.url}/next` });
      transcodeResult(1);
      if (outcome !== "reset") {
        await vi.waitFor(() => {
          draw();
          expect(take).toHaveBeenCalledWith(uastc);
        });
        expect(stageCompressed).toHaveBeenCalledWith(16, uastc, "ETC2_RGBA8");
      } else {
        await new Promise((resolve) => setTimeout(resolve, 0));
        expect(stageCompressed).not.toHaveBeenCalled();
      }
      expect(fallback).not.toHaveBeenCalled();
    }
    expect(get).toHaveBeenCalledTimes(outcome === "failure" ? 2 : 1);

    if (outcome === "restore" || outcome === "restore-failure") {
      const stagedBytes = client.stats().staging?.otherTexture.bytesOutSum ?? 0;
      restoring = true; // The accepted table no longer names the last drawn KTX2.
      const drawCount = paint.mock.calls.length;
      canvas.dispatchEvent(new Event("webglcontextlost", { cancelable: true }));
      canvas.dispatchEvent(new Event("webglcontextrestored"));
      draw();
      await vi.waitFor(() =>
        expect(message()).toMatchObject({ type: "transcode", id: 2 }),
      );
      expect(get.mock.calls.map(([url]) => url.split("/").at(-1))).toEqual([
        uastc,
        uastc,
      ]);
      expect(restoreVerify).toHaveBeenCalledExactlyOnceWith(32, uastc);
      expect(paint).toHaveBeenCalledTimes(drawCount);

      if (outcome === "restore") transcodeResult(2);
      else worker.onerror?.({ message: "restore worker crashed" });
      await vi.waitFor(() => {
        draw();
        expect(paint).toHaveBeenCalledTimes(drawCount + 1);
      });
      if (outcome === "restore") {
        expect(restoreStage).toHaveBeenCalledExactlyOnceWith(
          368,
          uastc,
          "ETC2_RGBA8",
        );
        expect(client.stats().staging?.otherTexture.bytesOutSum).toBe(
          stagedBytes + 256,
        );
        expect(restoreUnavailable).not.toHaveBeenCalled();
      } else {
        expect(restoreUnavailable).toHaveBeenCalledExactlyOnceWith(uastc);
        expect(restoreStage).not.toHaveBeenCalled();
        expect(client.stats().resources?.recent).toEqual([
          expect.objectContaining({
            hash: uastc,
            restore: true,
            detail: expect.stringContaining("restore worker crashed"),
          }),
        ]);
      }
      expect(take).toHaveBeenCalledExactlyOnceWith(uastc); // Ordinary staging only.
      expect(
        onStatus.mock.calls.some(([status]) => status.kind === "failed"),
      ).toBe(false);
    }
  } finally {
    client.dispose();
  }
}

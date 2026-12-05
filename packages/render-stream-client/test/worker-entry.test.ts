// @vitest-environment node

import { MessageChannel, type MessagePort } from "node:worker_threads";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { CONTEXT_ATTRIBUTES, EMPTY_STATS, pageClock } from "../src/client";
import { loadCore } from "../src/loader";
import {
  createOffscreenClient,
  type OffscreenClientOptions,
} from "../src/offscreen-client";
import { startRenderStreamWorker } from "../src/worker-entry";
import type { Command, Event } from "../src/worker-protocol";

vi.mock("../src/loader", { spy: true });
vi.mock("../src/offscreen-client");

const init: Extract<Command, { k: "init" }> = {
  k: "init",
  v: 1,
  core: {
    wasmUrl: "https://page.test/core.wasm",
    glueUrl: "https://page.test/core.js",
  },
  endpoint: {
    url: "wss://page.test/live",
    resourceBase: "https://page.test",
    protocol: 18,
    token: null,
  },
  options: { coreLoadTimeoutMs: 123, resourceHints: true },
  layout: { css: [120, 60], dprMilli: 1000 },
  latProbe: true,
  observe: { pacing: true, slots: true, hits: false },
  init: { key: 4 },
};
const adopted = { width: 320, height: 200 } as OffscreenCanvas;
const loaded = {} as Awaited<ReturnType<typeof loadCore>>;
const loseContext = vi.fn();
const context = vi.fn(() => ({ getExtension: () => ({ loseContext }) }));
const closeScope = vi.fn();
const ports: MessagePort[] = [];
const setup = vi.fn(() => ({ extensions: [] }));
let now: number;
let host: ReturnType<typeof makeClient>;
let clientOptions: OffscreenClientOptions;

function makeClient() {
  return {
    connect: vi.fn(),
    setVisible: vi.fn(),
    wake: vi.fn(),
    setEndpoint: vi.fn(),
    setPacing: vi.fn(),
    setFrameCap: vi.fn(),
    setDrawBatching: vi.fn(),
    setDamageRedraw: vi.fn(),
    setStaticParticles: vi.fn(),
    setStaticShaders: vi.fn(),
    setCoverTiles: vi.fn(),
    setBackingScale: vi.fn(),
    getBackingScale: vi.fn(() => ({
      scale: 0.5,
      backingWidth: 320,
      backingHeight: 200,
      presentationWidth: 640,
      presentationHeight: 400,
    })),
    readDrawState: vi.fn(
      () =>
        ({
          presentation: [640, 400],
          backing: [320, 200],
          seq: 7,
        }) as ReturnType<
          ReturnType<typeof createOffscreenClient>["readDrawState"]
        >,
    ),
    hints: vi.fn(() => []),
    takeLatencyRows: vi.fn(),
    stats: vi.fn(() => EMPTY_STATS),
    dispose: vi.fn(),
    recording: () => null,
    toGame: () => null,
  };
}

beforeEach(() => {
  vi.resetAllMocks();
  now = 0;
  vi.spyOn(pageClock, "now").mockImplementation(() => now);
  context.mockImplementation(() => ({ getExtension: () => ({ loseContext }) }));
  vi.stubGlobal(
    "OffscreenCanvas",
    class {
      constructor(
        readonly width: number,
        readonly height: number,
      ) {
        expect([width, height]).toEqual([1, 1]);
      }
      getContext = context;
    },
  );
  vi.stubGlobal("requestAnimationFrame", vi.fn());
  vi.stubGlobal("onmessage", null);
  vi.stubGlobal("close", closeScope);
  vi.mocked(loadCore).mockResolvedValue(loaded);
  setup.mockReturnValue({ extensions: [] });
  host = makeClient();
  const hints: ReturnType<typeof host.hints> = [];
  host.hints.mockReturnValue(hints);
  vi.mocked(createOffscreenClient).mockImplementation((options) => {
    clientOptions = options;
    return host;
  });
});

afterEach(() => {
  for (const port of ports.splice(0)) port.close();
  vi.unstubAllGlobals();
  vi.restoreAllMocks();
});

function pair() {
  const { port1, port2 } = new MessageChannel();
  ports.push(port1, port2);
  const events: Event[] = [];
  let wait: (() => void) | undefined;
  port2.on("message", (ev: Event) => {
    events.push(ev);
    wait?.();
  });
  vi.stubGlobal("postMessage", (ev: Event, transfer?: ArrayBuffer[]) =>
    port1.postMessage(ev, transfer),
  );
  startRenderStreamWorker(setup);
  port1.on("message", (data) =>
    globalThis.onmessage?.({ data } as MessageEvent),
  );
  return {
    send(command: Command) {
      port2.postMessage(command);
    },
    async receive() {
      if (!events.length)
        await new Promise<void>((resolve) => {
          wait = resolve;
        });
      wait = undefined;
      return events.shift();
    },
  };
}

async function adopt(p: ReturnType<typeof pair>, command = init) {
  p.send(command);
  expect(await p.receive()).toEqual({
    k: "ready",
    v: 1,
    timeOrigin: performance.timeOrigin,
  });
  expect(createOffscreenClient).not.toHaveBeenCalled();
  p.send({ k: "canvas", canvas: adopted });
  await vi.waitFor(() => expect(createOffscreenClient).toHaveBeenCalledOnce());
}

it("transfers the held framebuffer bytes only when requested", async () => {
  const p = pair();
  await adopt(p, {
    ...init,
    options: { ...init.options, snapshotOnEnd: true },
    observe: { ...init.observe, heldFrame: true },
  });
  expect(clientOptions.onHeldFrame).toBeTypeOf("function");
  const rgba = Uint8Array.of(1, 2, 3, 4);
  const frame = { seq: 9, hostFrame: 10, width: 1, height: 1, rgba };
  clientOptions.onHeldFrame?.(frame);
  expect(rgba.byteLength).toBe(0);
  expect(await p.receive()).toEqual({
    k: "held-frame",
    frame: { ...frame, rgba: Uint8Array.of(1, 2, 3, 4) },
  });
});

describe("worker receiver handshake over MessageChannel", () => {
  it.each([
    ["worker-start", () => ({ ...init, v: 0 })],
    [
      "worker-core-load",
      () => {
        vi.mocked(loadCore).mockRejectedValue(new Error("bad core"));
        return init;
      },
    ],
    [
      "worker-no-raf",
      () => {
        vi.stubGlobal("requestAnimationFrame", undefined);
        return init;
      },
    ],
    [
      "no-offscreen-webgl2",
      () => {
        vi.stubGlobal(
          "OffscreenCanvas",
          class {
            getContext() {
              return null;
            }
          },
        );
        return init;
      },
    ],
  ] as const)("refuses %s without adopting a canvas", async (reason, prepare) => {
    const p = pair();
    p.send(prepare() as Command);
    expect(await p.receive()).toEqual({
      k: "refused",
      reason,
      detail: expect.any(String),
    });
    expect(createOffscreenClient).not.toHaveBeenCalled();
    expect(closeScope).toHaveBeenCalledOnce();
  });

  it("aborts preparation and acknowledges disposal during core load", async () => {
    vi.mocked(loadCore).mockImplementation(
      (_core, { signal }) =>
        new Promise((_resolve, reject) =>
          signal?.addEventListener("abort", () => reject(signal.reason), {
            once: true,
          }),
        ),
    );
    const p = pair();
    p.send(init);
    await vi.waitFor(() => expect(loadCore).toHaveBeenCalledOnce());
    p.send({ k: "dispose" });
    expect(await p.receive()).toEqual({ k: "disposed", stats: EMPTY_STATS });
    expect(vi.mocked(loadCore).mock.calls[0][1].signal?.aborted).toBe(true);
    expect(context).not.toHaveBeenCalled();
  });

  it("adopts only after loading and probing, then executes commands in order", async () => {
    const p = pair();
    await adopt(p);
    expect(context).toHaveBeenCalledWith("webgl2", CONTEXT_ATTRIBUTES);
    expect(loseContext).toHaveBeenCalledOnce();
    expect(loadCore).toHaveBeenCalledWith(init.core, {
      signal: expect.any(AbortSignal),
      timeoutMs: 123,
    });
    expect(createOffscreenClient).toHaveBeenCalledWith(
      expect.objectContaining({
        canvas: adopted,
        core: init.core,
        endpoint: init.endpoint,
        latProbe: true,
      }),
      loaded,
    );
    expect(setup).toHaveBeenCalledWith(init.init);
    expect(clientOptions.onHeldFrame).toBeUndefined();
    expect(host.connect).not.toHaveBeenCalled();
    p.send({ k: "layout", css: [71, 42], dprMilli: 2000 });
    p.send({ k: "visible", visible: true });
    p.send({
      k: "set",
      key: "setFrameCap",
      value: ["automatic", { motionPx: 3 }],
    });
    p.send({ k: "wake" });
    p.send({ k: "endpoint", endpoint: { ...init.endpoint, protocol: 19 } });
    p.send({ k: "connect" });
    p.send({ k: "dispose" });
    expect(await p.receive()).toEqual({ k: "disposed", stats: EMPTY_STATS });
    expect(clientOptions.layout()).toEqual({ css: [71, 42], dprMilli: 2000 });
    expect(host.setVisible).toHaveBeenCalledWith(true);
    expect(host.setFrameCap).toHaveBeenCalledWith("automatic", { motionPx: 3 });
    expect(host.wake).toHaveBeenCalledOnce();
    expect(host.setEndpoint).toHaveBeenCalledWith({
      ...init.endpoint,
      protocol: 19,
    });
    expect(host.connect).toHaveBeenCalledOnce();
    expect(host.dispose).toHaveBeenCalledOnce();
    expect(closeScope).toHaveBeenCalledOnce();
  });
});

it("snapshots draws after accounting, batching observers and sampling stats every 250 ms", async () => {
  const p = pair();
  await adopt(p);
  clientOptions.onStatus?.({ kind: "streaming", firstFrame: false });
  expect(await p.receive()).toMatchObject({ k: "status", stats: EMPTY_STATS });
  const observer = clientOptions.pacingObserver;
  const arrival = { seq: 7, frame: 10, arrivalMs: 9 };
  const slot = { k: 2, t: 10, missed: true, stale: false };
  const latency = { origin: 123, messages: [], frames: [], gpu_timer: true };
  observer?.onTransaction?.(arrival);
  observer?.onSlot?.(slot);
  host.takeLatencyRows.mockReturnValueOnce(latency);
  now = 250;
  observer?.onPresent?.({ seqs: [7], newestSeq: 7, tMs: 249 });
  host.stats.mockReturnValue({ ...EMPTY_STATS, draws: 1 });
  expect(await p.receive()).toEqual({
    k: "frame",
    conn: 1,
    seq: 7,
    tMs: 249,
    presentation: [640, 400],
    backing: [320, 200],
    backingInfo: host.getBackingScale(),
    hints: [],
    arrivals: [arrival],
    present: { seqs: [7], newestSeq: 7 },
    slots: [slot],
    observerOrder: ["arrival", "slot", "present"],
    lat: latency,
    stats: { ...EMPTY_STATS, draws: 1 },
  });
  now = 499;
  observer?.onPresent?.({ seqs: [], newestSeq: 7, tMs: 499 });
  const frame = await p.receive();
  expect(frame).toMatchObject({ k: "frame", conn: 1, seq: 7, tMs: 499 });
  expect(frame).not.toHaveProperty("stats");
  expect(frame).not.toHaveProperty("backingInfo");
  expect(frame).not.toHaveProperty("hints");

  clientOptions.onStatus?.({ kind: "streaming", firstFrame: false });
  expect(await p.receive()).toMatchObject({ k: "status" });
  host.readDrawState.mockReturnValue({
    seq: null,
    presentation: [640, 400],
    backing: [320, 200],
  });
  observer?.onTransaction?.({ ...arrival, seq: 8 });
  expect(await p.receive()).toMatchObject({
    k: "frame",
    conn: 2,
    seq: null,
    arrivals: [{ seq: 8 }],
  });

  host.stats.mockReturnValue({ ...EMPTY_STATS, draws: 2 });
  p.send({ k: "dispose" });
  expect(await p.receive()).toMatchObject({
    k: "disposed",
    stats: { draws: 2 },
  });
});

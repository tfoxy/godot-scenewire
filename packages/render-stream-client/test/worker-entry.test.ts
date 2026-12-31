// @vitest-environment node

import { MessageChannel, type MessagePort } from "node:worker_threads";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { CONTEXT_ATTRIBUTES, EMPTY_STATS, pageClock } from "../src/client";
import {
  BATCH_QUERY,
  type BatchItemQuery,
  type ExtensionCore,
  ExtensionHost,
  IDENTITY,
  ITEM_ROW_STRIDE,
  type ItemQuery,
  queryItemRows,
} from "../src/extensions";
import { HintTable } from "../src/hints";
import { loadCore } from "../src/loader";
import {
  createOffscreenClient,
  type OffscreenClientOptions,
} from "../src/offscreen-client";
import type { ParentEdges } from "../src/parent-edges";
import {
  coreItemQuery,
  POINTER_TARGET_ANNOTATION,
  POINTER_TARGET_SOURCE,
  type PointerTargetAnnotation,
  type PointerTargetSource,
  pointerTargetAt,
} from "../src/pointer-targets";
import { SplitExtensionHost } from "../src/split-extension";
import type { SplitExtension } from "../src/worker-entry";
import { startRenderStreamWorker } from "../src/worker-entry";
import type {
  Command,
  Event,
  RenderStreamWorkerSetup,
} from "../src/worker-protocol";
import drawnProxy from "./fixtures/pick-snapshot/drawn-proxy.json";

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
    protocol: 24,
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
const setup = vi.fn<RenderStreamWorkerSetup<unknown>>(() => ({
  extensions: [],
}));
const annotationObserver = {
  id: "scenewire.annotationObserver",
  onItemMeta: expect.any(Function),
  onItemsRemoved: expect.any(Function),
};
let now: number;
let host: ReturnType<typeof makeClient>;
let clientOptions: OffscreenClientOptions;

function makeClient() {
  const query = {
    ...coreItemQuery(() => null),
    parent: vi.fn<ItemQuery["parent"]>(() => null),
    meta: vi.fn<ItemQuery["meta"]>(() => null),
    transform: vi.fn<ItemQuery["transform"]>(() => null),
  };
  const effective = vi.fn<PointerTargetSource["effective"]>(() => IDENTITY);
  const overridesRevision = vi.fn(() => 0);
  const memoizedEffective = vi.fn(
    (_parent: ItemQuery["parent"]): PointerTargetSource["effective"] =>
      effective,
  );
  return {
    [POINTER_TARGET_SOURCE]: () => ({
      cssToPresentation: () => null,
      query: () => query,
      effective,
      overridesRevision,
      memoizedEffective,
      drawnSeq: () => 7,
    }),
    connect: vi.fn(),
    setVisible: vi.fn(),
    testContext: vi.fn(),
    wake: vi.fn(),
    setEndpoint: vi.fn(),
    setPacing: vi.fn(),
    setFrameCap: vi.fn(),
    setDrawBatching: vi.fn(),
    setDamageRedraw: vi.fn(),
    setDamageLimits: vi.fn(),
    setStaticParticles: vi.fn(),
    setStaticShaders: vi.fn(),
    setStaticBackground: vi.fn(),
    setCoverTiles: vi.fn(),
    setBackingScale: vi.fn(),
    setInputEcho: vi.fn(),
    registerTapEcho: vi.fn(() => true),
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
          sessionId: "initial",
          backing: [320, 200],
          seq: 7,
        }) as ReturnType<
          ReturnType<typeof createOffscreenClient>["readDrawState"]
        >,
    ),
    pickSnapshot:
      vi.fn<ReturnType<typeof createOffscreenClient>["pickSnapshot"]>(),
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

it("forwards input echo runs and page tags, and posts readiness and samples", async () => {
  const p = pair();
  await adopt(p);
  p.send({ k: "set", key: "setInputEcho", value: [3] });
  clientOptions.onInputEchoReady?.("ab", 3);
  p.send({
    k: "echo-tap",
    streamId: "old",
    run: 3,
    seq: 1,
    tapMs: 4,
    sendMs: null,
  });
  p.send({
    k: "echo-tap",
    streamId: "ab",
    run: 3,
    seq: 1,
    tapMs: 5.5,
    sendMs: null,
  });
  p.send({
    k: "echo-tap",
    streamId: "ab",
    run: 3,
    seq: 2,
    tapMs: 6,
    sendMs: 7,
  });
  expect(await p.receive()).toEqual({
    k: "echo-ready",
    streamId: "ab",
    run: 3,
  });
  clientOptions.onInputPresented?.(3, 1, 5500, 9000, "estimate", null);
  expect(await p.receive()).toEqual({
    k: "input-presented",
    run: 3,
    seq: 1,
    tapUs: 5500,
    presentUs: 9000,
    basis: "estimate",
    sendUs: null,
  });
  expect(host.setInputEcho).toHaveBeenCalledExactlyOnceWith(3);
  expect(host.registerTapEcho).toHaveBeenCalledTimes(2);
  expect(host.registerTapEcho).toHaveBeenNthCalledWith(1, 3, 1, 5.5, undefined);
  expect(host.registerTapEcho).toHaveBeenNthCalledWith(2, 3, 2, 6, 7);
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
      [annotationObserver],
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
    p.send({ k: "set", key: "setStaticBackground", value: [true] });
    p.send({
      k: "set",
      key: "setDamageLimits",
      value: [{ regionsMax: 2, callsMax: null }],
    });
    p.send({ k: "endpoint", endpoint: { ...init.endpoint, token: "updated" } });
    p.send({ k: "connect" });
    p.send({ k: "dispose" });
    expect(await p.receive()).toEqual({ k: "disposed", stats: EMPTY_STATS });
    expect(clientOptions.layout()).toEqual({ css: [71, 42], dprMilli: 2000 });
    expect(host.setVisible).toHaveBeenCalledWith(true);
    expect(host.setFrameCap).toHaveBeenCalledWith("automatic", { motionPx: 3 });
    expect(host.wake).toHaveBeenCalledOnce();
    expect(host.setStaticBackground).toHaveBeenCalledExactlyOnceWith(true);
    expect(host.setDamageLimits).toHaveBeenCalledExactlyOnceWith({
      regionsMax: 2,
      callsMax: null,
    });
    expect(host.setEndpoint).toHaveBeenCalledWith({
      ...init.endpoint,
      token: "updated",
    });
    expect(host.connect).toHaveBeenCalledOnce();
    expect(host.dispose).toHaveBeenCalledOnce();
    expect(closeScope).toHaveBeenCalledOnce();
  });
});

it("snapshots draws after accounting, batching observers and sampling stats every 250 ms", async () => {
  const p = pair();
  await adopt(p);
  clientOptions.onSession?.(false);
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
    sessionId: "initial",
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
  expect(host.pickSnapshot).not.toHaveBeenCalled();

  clientOptions.onSession?.(false);
  clientOptions.onStatus?.({ kind: "streaming", firstFrame: false });
  expect(await p.receive()).toMatchObject({ k: "status" });
  host.readDrawState.mockReturnValue({
    seq: null,
    sessionId: null,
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

it("keeps the drawn geometry and session ID in worker snapshots until a new frame presents", async () => {
  const p = pair();
  await adopt(p);
  const observer = clientOptions.pacingObserver;
  clientOptions.onSession?.(false);
  observer?.onPresent?.({ seqs: [7], newestSeq: 7, tMs: 10 });
  expect(await p.receive()).toMatchObject({
    k: "frame",
    conn: 1,
    seq: 7,
    sessionId: "initial",
    presentation: [640, 400],
  });

  clientOptions.onSession?.(true);
  host.readDrawState.mockReturnValue({
    seq: null,
    sessionId: null,
    presentation: [480, 640],
    backing: [240, 320],
  });
  observer?.onTransaction?.({ seq: 1, frame: 11, arrivalMs: 11 });
  expect(await p.receive()).toMatchObject({
    k: "frame",
    conn: 1,
    seq: 7,
    sessionId: "initial",
    presentation: [640, 400],
    backing: [320, 200],
    arrivals: [{ seq: 1 }],
  });

  host.readDrawState.mockReturnValue({
    seq: null,
    sessionId: "replacement",
    presentation: [480, 640],
    backing: [240, 320],
  });
  observer?.onPresent?.({ seqs: [1], newestSeq: 1, tMs: 12 });
  host.readDrawState.mockReturnValue({ ...host.readDrawState(), seq: 1 });
  expect(await p.receive()).toMatchObject({
    k: "frame",
    conn: 2,
    seq: 1,
    sessionId: "replacement",
    presentation: [480, 640],
    backing: [240, 320],
  });
});

it.each([
  { draw: "context restore with a run due", drawnSeq: 1 },
  { draw: "normal draw", drawnSeq: 2 },
])("posts the drawn sequence after a $draw", async ({ drawnSeq }) => {
  const p = pair();
  await adopt(p);
  const state = host.readDrawState();
  host.readDrawState.mockReturnValue({ ...state, seq: 1 });
  clientOptions.pacingObserver?.onPresent?.({ seqs: [], newestSeq: 2, tMs: 8 });
  host.readDrawState.mockReturnValue({ ...state, seq: drawnSeq });
  expect(await p.receive()).toMatchObject({
    k: "frame",
    seq: drawnSeq,
    present: { newestSeq: 2 },
  });
});

it("posts each draw's sequence and geometry when two presents share a task", async () => {
  const p = pair();
  await adopt(p);
  const { pacingObserver } = clientOptions;
  const state = { ...host.readDrawState(), seq: 0 };
  host.readDrawState.mockReturnValue(state);
  pacingObserver?.onPresent?.({ seqs: [1], newestSeq: 1, tMs: 8 });
  host.readDrawState.mockReturnValue({
    seq: 1,
    sessionId: "initial",
    presentation: [480, 320],
    backing: [240, 160],
  });
  pacingObserver?.onPresent?.({ seqs: [2], newestSeq: 2, tMs: 9 });
  host.readDrawState.mockReturnValue({ ...state, seq: 2 });

  expect(await p.receive()).toMatchObject({
    k: "frame",
    seq: 1,
    tMs: 8,
    presentation: [640, 400],
    backing: [320, 200],
    present: { newestSeq: 1 },
  });
  expect(await p.receive()).toMatchObject({
    k: "frame",
    seq: 2,
    tMs: 9,
    presentation: [480, 320],
    backing: [240, 160],
    present: { newestSeq: 2 },
  });
});

it("transfers changed pick buffers before delivering a held image", async () => {
  const p = pair();
  await adopt(p, {
    ...init,
    observe: { ...init.observe, hits: true, heldFrame: true },
  });
  const { pacingObserver, onHeldFrame } = clientOptions;
  const u32 = Uint32Array.of(1, 0, 1072693248, 0, 1072693248);
  const f32 = Float32Array.of();
  host.pickSnapshot.mockReturnValueOnce({
    order: "tree",
    ratio: [1, 1],
    u32,
    f32,
  });
  pacingObserver?.onPresent?.({ seqs: [7], newestSeq: 7, tMs: 7 });
  onHeldFrame?.({
    seq: 7,
    hostFrame: 10,
    width: 1,
    height: 1,
    rgba: new Uint8Array(4),
  });
  expect(await p.receive()).toMatchObject({
    k: "frame",
    pick: {
      order: "tree",
      ratio: [1, 1],
      u32: Uint32Array.of(1, 0, 1072693248, 0, 1072693248),
      f32: Float32Array.of(),
    },
  });
  expect(u32.byteLength).toBe(0);
  expect(await p.receive()).toMatchObject({ k: "held-frame" });

  pacingObserver?.onPresent?.({ seqs: [], newestSeq: 7, tMs: 8 });
  expect(await p.receive()).not.toHaveProperty("pick");
  expect(host.pickSnapshot).toHaveBeenCalledTimes(2);
});

it("runs split hooks on the worker and isolates each uncloneable hook", async () => {
  const error = vi.spyOn(console, "error").mockImplementation(() => {});
  let label = "initial";
  let broken = false;
  const publish = vi.fn<NonNullable<SplitExtension["publish"]>>(
    ({ seq, now, effective }) =>
      label === "initial" ? { seq, now, effective: effective(21) } : undefined,
  );
  const annotateHit = vi.fn<NonNullable<SplitExtension["annotateHit"]>>(
    (item, query) => {
      query.parent(100);
      return item === (label === "initial" ? 21 : 22) ? label : null;
    },
  );
  const onControl = vi.fn((message: unknown) => {
    label = String(message);
    broken = true;
  });
  const otherPublish = vi.fn(() => (broken ? () => {} : "before"));
  const otherAnnotate = vi.fn<NonNullable<SplitExtension["annotateHit"]>>(
    (_item, query) => {
      query.parent(100);
      return broken ? () => {} : "other";
    },
  );
  const extensions = [
    { id: "card", beforeDraw: vi.fn(), publish, annotateHit, onControl },
    { id: "other", publish: otherPublish, annotateHit: otherAnnotate },
  ];
  setup.mockReturnValue({ extensions });
  const p = pair();
  await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
  expect(vi.mocked(createOffscreenClient).mock.calls[0][2]).toEqual([
    ...extensions,
    annotationObserver,
  ]);
  const parent = host[POINTER_TARGET_SOURCE]().query().parent;
  host.pickSnapshot.mockReturnValueOnce({
    order: "drawn",
    ratio: [1, 1],
    u32: Uint32Array.from(drawnProxy.u32),
    f32: Float32Array.from(drawnProxy.f32),
  });
  const draw = (now: number) =>
    clientOptions.pacingObserver?.onPresent?.({
      seqs: [7],
      newestSeq: 7,
      tMs: now,
    });
  draw(8);
  expect(await p.receive()).toMatchObject({
    k: "frame",
    published: {
      card: { seq: 7, now: 8, effective: IDENTITY },
      other: "before",
    },
    annotations: {
      card: [[21, "initial"]],
      other: [
        [21, "other"],
        [22, "other"],
        [25, "other"],
      ],
    },
  });
  expect(parent.mock.calls.filter(([id]) => id === 100)).toHaveLength(1);
  expect(annotateHit.mock.calls.map(([id]) => id)).toEqual([21, 22, 25]);

  p.send({ k: "control", ext: "card", msg: "updated" });
  await vi.waitFor(() => expect(onControl).toHaveBeenCalledWith("updated"));
  draw(9);
  const next = await p.receive();
  expect(next).toMatchObject({
    k: "frame",
    annotations: { card: [[22, "updated"]] },
  });
  expect(next).not.toHaveProperty("published");
  expect(next).not.toHaveProperty("pick");
  expect(next).not.toHaveProperty("annotations.other");
  expect(parent.mock.calls.filter(([id]) => id === 100)).toHaveLength(2);
  expect(error).toHaveBeenCalledTimes(2);
  expect(otherPublish).toHaveBeenCalledTimes(2);
  const otherCalls = otherAnnotate.mock.calls.length;
  draw(10);
  expect(await p.receive()).toMatchObject({ k: "frame", seq: 7 });
  expect(otherPublish).toHaveBeenCalledTimes(2);
  expect(otherAnnotate).toHaveBeenCalledTimes(otherCalls);
  expect(error).toHaveBeenCalledTimes(2);
});

describe("worker hit annotation updates", () => {
  const annotateHit = vi.fn<NonNullable<SplitExtension["annotateHit"]>>();
  const publish = vi.fn<NonNullable<SplitExtension["publish"]>>();
  const onControl = vi.fn();
  let p: ReturnType<typeof pair>;

  function changedPick(ratio = 1) {
    const u32 = Uint32Array.from(drawnProxy.u32);
    new DataView(u32.buffer).setFloat64(4, ratio, true);
    host.pickSnapshot.mockReturnValueOnce({
      order: "drawn",
      ratio: [ratio, 1],
      u32,
      f32: Float32Array.from(drawnProxy.f32),
    });
  }

  async function draw(tMs: number) {
    clientOptions.pacingObserver?.onPresent?.({ seqs: [], newestSeq: 7, tMs });
    const frame = await p.receive();
    expect(frame?.k).toBe("frame");
    if (frame?.k !== "frame") throw new Error("expected worker frame");
    return frame;
  }

  function receiverExtensions() {
    return vi.mocked(createOffscreenClient).mock.calls[0][2] ?? [];
  }

  beforeEach(async () => {
    annotateHit.mockImplementation((item) => (item === 21 ? "initial" : null));
    publish.mockReturnValueOnce("first publication");
    setup.mockReturnValue({
      extensions: [{ id: "card", annotateHit, publish, onControl }],
    });
    p = pair();
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    host.pickSnapshot.mockReturnValue(null);
    clientOptions.onSession?.(false);
    clientOptions.onStatus?.({ kind: "streaming", firstFrame: false });
    expect(await p.receive()).toMatchObject({ k: "status" });
    changedPick();
    const first = await draw(1);
    expect(first).toHaveProperty("pick");
    expect(first.annotations).toEqual({ card: [[21, "initial"]] });
    expect(first.published).toEqual({ card: "first publication" });
    annotateHit.mockClear();
  });

  it("skips annotations on an unchanged draw and still publishes", async () => {
    publish.mockReturnValueOnce("later publication");
    const frame = await draw(2);
    expect(annotateHit).not.toHaveBeenCalled();
    expect(frame).not.toHaveProperty("annotations");
    expect(frame.published).toEqual({ card: "later publication" });
  });

  it.each([
    "pick",
    "metadata",
    "removal",
    "control",
  ] as const)("annotates exactly one draw after a %s update", async (trigger) => {
    const observer = receiverExtensions().at(-1);
    annotateHit.mockImplementation((item) => (item === 22 ? "updated" : null));
    switch (trigger) {
      case "pick":
        changedPick(2);
        break;
      case "metadata":
        expect(observer?.onItemMeta).toBeTypeOf("function");
        observer?.onItemMeta?.({ form: "delta", items: [] });
        break;
      case "removal":
        expect(observer?.onItemsRemoved).toBeTypeOf("function");
        observer?.onItemsRemoved?.(Uint32Array.of(100));
        break;
      case "control":
        p.send({ k: "control", ext: "card", msg: "updated" });
        await vi.waitFor(() => expect(onControl).toHaveBeenCalledOnce());
        break;
    }
    expect(annotateHit).not.toHaveBeenCalled();
    const next = await draw(2);
    expect(next.annotations).toEqual({ card: [[22, "updated"]] });
    if (trigger === "pick") expect(next).toHaveProperty("pick");
    else expect(next).not.toHaveProperty("pick");
    expect(annotateHit.mock.calls.map(([id]) => id)).toEqual([21, 22, 25]);

    annotateHit.mockClear();
    expect(await draw(3)).not.toHaveProperty("annotations");
    expect(annotateHit).not.toHaveBeenCalled();
  });

  it("posts an empty annotation map when a pass clears the last hit", async () => {
    annotateHit.mockReturnValue(null);
    p.send({ k: "control", ext: "card", msg: "clear" });
    await vi.waitFor(() => expect(onControl).toHaveBeenCalledOnce());
    expect((await draw(2)).annotations).toEqual({});
    expect(annotateHit).toHaveBeenCalledTimes(3);
    expect(await draw(3)).not.toHaveProperty("annotations");
  });

  it.each([
    { hasPick: true },
    { hasPick: false },
  ])("refreshes only the first draw after reconnect with pick available = $hasPick", async ({
    hasPick,
  }) => {
    clientOptions.onSession?.(false);
    clientOptions.onStatus?.({ kind: "streaming", firstFrame: false });
    expect(await p.receive()).toMatchObject({ k: "status" });
    if (hasPick) changedPick(); // The core starts the connection with an empty cache.
    const first = await draw(2);
    expect(first.conn).toBe(2);
    expect(first.annotations).toEqual(
      hasPick ? { card: [[21, "initial"]] } : {},
    );
    if (hasPick)
      expect(first.pick?.u32).toEqual(Uint32Array.from(drawnProxy.u32));
    else expect(first).not.toHaveProperty("pick");
    expect(annotateHit).toHaveBeenCalledTimes(hasPick ? 3 : 0);

    annotateHit.mockClear();
    const second = await draw(3);
    expect(second).not.toHaveProperty("pick");
    expect(second).not.toHaveProperty("annotations");
    expect(annotateHit).not.toHaveBeenCalled();
  });

  it("keeps the annotation observer out of publications, annotations and control", async () => {
    expect(receiverExtensions().at(-1)).toEqual(annotationObserver);
    p.send({ k: "control", ext: annotationObserver.id, msg: "ignored" });
    p.send({ k: "wake" });
    await vi.waitFor(() => expect(host.wake).toHaveBeenCalledOnce());
    const frame = await draw(2);
    expect(frame).not.toHaveProperty("published");
    expect(frame).not.toHaveProperty("annotations");
    expect(annotateHit).not.toHaveBeenCalled();
    expect(onControl).not.toHaveBeenCalled();
  });
});

it("rejects a setup extension using the reserved annotation observer id", async () => {
  setup.mockReturnValue({ extensions: [{ id: annotationObserver.id }] });
  const p = pair();
  p.send(init);
  expect(await p.receive()).toMatchObject({ k: "ready" });
  p.send({ k: "canvas", canvas: adopted });
  p.send({ k: "dispose" });
  expect(await p.receive()).toMatchObject({
    k: "status",
    status: { kind: "failed", detail: expect.stringContaining("is reserved") },
  });
  expect(createOffscreenClient).not.toHaveBeenCalled();
});

it.each([
  "default",
  "custom",
] as const)("annotates only picked candidates for the %s pointer climb", async (mode) => {
  const climb = vi.fn((hit: number) => (hit === 22 ? null : undefined));
  const pointerTargets = mode === "custom" ? { climb } : {};
  setup.mockReturnValue({ extensions: [], pointerTargets });
  const source = host[POINTER_TARGET_SOURCE]();
  const query = source.query();
  query.parent.mockImplementation((id) => (id === 21 || id === 22 ? 20 : null));
  query.transform.mockImplementation((id) =>
    id === 20 ? [2, 0, 0, 4, 10, 6] : null,
  );
  query.meta.mockImplementation((id) =>
    id === 20
      ? {
          id,
          node: true,
          path: ".",
          instanceId: "18446744073709551615",
          groups: [],
          meta: {},
        }
      : null,
  );
  source.effective.mockImplementation((id) =>
    id === 20 ? [1, 0, 0, 1, 8, -4] : IDENTITY,
  );
  const p = pair();
  await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
  host.pickSnapshot.mockReturnValueOnce({
    order: "drawn",
    ratio: [1, 1],
    u32: Uint32Array.from(drawnProxy.u32),
    f32: Float32Array.from(drawnProxy.f32),
  });
  clientOptions.pacingObserver?.onPresent?.({
    seqs: [7],
    newestSeq: 7,
    tMs: 8,
  });
  expect(await p.receive()).toEqual({ k: "pointer-targets" });
  const ancestor = {
    key: 20,
    identity: { item: 20, path: ".", instanceId: "18446744073709551615" },
    inv: [0.5, -0, -0, 0.25, -9, -0.5],
  };
  expect(await p.receive()).toMatchObject({
    k: "frame",
    annotations: {
      "scenewire.pointerTarget": [
        [21, ancestor],
        ...(mode === "default" ? [[22, ancestor]] : []),
        [25, { key: 25, identity: { item: 25 }, inv: [1, -0, -0, 1, -0, -0] }],
      ],
    },
  });
  if (mode === "custom")
    expect(climb.mock.calls.map(([hit]) => hit)).toEqual([21, 22, 25]);
});

it.each([
  { scenario: "after a reparent", advanceEpoch: true, reparent: true },
  { scenario: "at the same epoch", advanceEpoch: false, reparent: false },
  {
    scenario: "at a new epoch with the same chains",
    advanceEpoch: true,
    reparent: false,
  },
  {
    scenario: "after a reparent without an epoch",
    advanceEpoch: null,
    reparent: true,
  },
])("checks worker pointer target ancestry $scenario", async ({
  advanceEpoch,
  reparent,
}) => {
  const query = host[POINTER_TARGET_SOURCE]().query();
  let epoch = 1;
  let parent = 100;
  if (advanceEpoch !== null) {
    Object.assign(query, {
      [BATCH_QUERY]: {
        epoch: () => epoch,
        rows: vi.fn(),
        visibleMany: vi.fn(),
      },
    });
  }
  query.parent.mockImplementation((id) =>
    id === 21 ? parent : id === 22 ? 100 : null,
  );
  const climb = vi.fn(
    (hit: number, current: ItemQuery) => current.parent(hit) ?? undefined,
  );
  setup.mockReturnValue({ extensions: [], pointerTargets: { climb } });
  const p = pair();
  await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
  expect(await p.receive()).toEqual({ k: "pointer-targets" });
  host.pickSnapshot.mockReturnValue(null).mockReturnValueOnce({
    order: "drawn",
    ratio: [1, 1],
    u32: Uint32Array.from(drawnProxy.u32),
    f32: Float32Array.from(drawnProxy.f32),
  });
  const present = (tMs: number) =>
    clientOptions.pacingObserver?.onPresent?.({ seqs: [], newestSeq: 7, tMs });
  const target = (key: number) => ({
    annotations: {
      [POINTER_TARGET_ANNOTATION]: expect.arrayContaining([
        [21, expect.objectContaining({ key })],
      ]),
    },
  });
  present(1);
  expect(await p.receive()).toMatchObject(target(100));

  climb.mockClear();
  query.parent.mockClear();
  if (reparent) parent = 200;
  if (advanceEpoch) epoch++;
  present(2);
  const next = await p.receive();
  expect(next).not.toHaveProperty("pick");
  if (reparent) {
    expect(next).toMatchObject(target(200));
    expect(climb).toHaveBeenCalledTimes(3);
  } else {
    expect(next).not.toHaveProperty("annotations");
    expect(climb).not.toHaveBeenCalled();
  }
  if (advanceEpoch === false) {
    expect(query.parent).not.toHaveBeenCalled();
  } else {
    const walked = reparent ? [21, 200, 22, 100, 25] : [21, 100, 22, 25];
    // Without a batch query, row reads also ask for each recorded target's parent.
    if (advanceEpoch === null) walked.push(100, 25);
    expect(query.parent.mock.calls.map(([id]) => id)).toEqual(walked);
  }

  climb.mockClear();
  query.parent.mockClear();
  present(3);
  expect(await p.receive()).not.toHaveProperty("annotations");
  expect(climb).not.toHaveBeenCalled();
  if (advanceEpoch !== null) expect(query.parent).not.toHaveBeenCalled();
});

describe("worker annotation inputs outside the pick snapshot", () => {
  const batchRows =
    vi.fn<(ids: ArrayLike<number>, out: Float64Array) => void>();
  let epoch: number;
  let p: ReturnType<typeof pair>;
  let source: ReturnType<
    ReturnType<typeof makeClient>[typeof POINTER_TARGET_SOURCE]
  >;

  beforeEach(() => {
    epoch = 1;
    source = host[POINTER_TARGET_SOURCE]();
    const query = source.query();
    const publicQuery = { ...query };
    batchRows.mockImplementation((ids, out) =>
      queryItemRows(publicQuery, ids, out),
    );
    Object.assign(query, {
      [BATCH_QUERY]: {
        epoch: () => epoch,
        rows: batchRows,
        visibleMany: vi.fn(),
      },
    });
    host.pickSnapshot.mockReturnValue(null).mockReturnValueOnce({
      order: "drawn",
      ratio: [1, 1],
      u32: Uint32Array.from(drawnProxy.u32),
      f32: Float32Array.from(drawnProxy.f32),
    });
    p = pair();
  });

  async function draw(tMs: number) {
    clientOptions.pacingObserver?.onPresent?.({ seqs: [], newestSeq: 7, tMs });
    const frame = await p.receive();
    if (frame?.k !== "frame") throw new Error("expected worker frame");
    return frame;
  }

  function useOverrides() {
    const extensions = new ExtensionHost([]);
    const query = source.query();
    vi.spyOn(extensions.query, "parent").mockImplementation(
      source.query().parent,
    );
    source.effective.mockImplementation((id) =>
      extensions.overrides.effective(id),
    );
    source.overridesRevision.mockImplementation(() =>
      extensions.overridesRevision(),
    );
    source.memoizedEffective.mockImplementation((parent) =>
      extensions.memoizedEffective(parent),
    );
    Object.assign(query, {
      [BATCH_QUERY]: {
        ...(query as BatchItemQuery)[BATCH_QUERY],
        createEffectiveMemo: (parent: ItemQuery["parent"]) =>
          extensions.createEffectiveMemo(parent),
      },
    });
    return extensions.overrides;
  }

  it("batches all recorded target transforms on refresh and reuses them on held draws", async () => {
    let x = 10;
    const row = (id: number) =>
      id === 21
        ? [-1, 1, 1, 1, 0, 0, 1, x, 0, 0, 0, 0, 0, 0]
        : [-1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
    const core = {
      queryItem: vi.fn((id: number) => (id === 21 ? row(id) : [])),
      queryItems: vi.fn((ids: ArrayLike<number>, out: Float64Array) => {
        for (let k = 0; k < ids.length; k++) {
          out.set(row(ids[k]), k * ITEM_ROW_STRIDE);
        }
      }),
      queryParent: () => null,
      queryEpoch: () => epoch,
      itemMetaJson: () => "",
      setLogRemoved: vi.fn(),
      takeRemoved: () => new Uint32Array(0),
      setOverrides: vi.fn(),
      refreshOverrides: () => 0,
      itemVisible: () => false,
      itemsVisible: vi.fn(),
      queryControlRect: () => [],
      querySubtreeRect: () => [],
      queryChildren: () => new Uint32Array(0),
      hitTest: () => null,
      setHitFilters: vi.fn(),
      setPickOrder: vi.fn(),
    } satisfies ExtensionCore;
    const extensions = new ExtensionHost([]);
    extensions.bind(core);
    Object.assign(source.query(), extensions.query);

    const climb = (id: number) => (id === 21 || id === 22 ? id : null);
    setup.mockReturnValue({ extensions: [], pointerTargets: { climb } });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });
    expect(await draw(1)).toHaveProperty("annotations");
    core.queryItem.mockClear();

    x = 20;
    epoch++;
    const refreshed = await draw(2);
    expect(refreshed.annotations?.[POINTER_TARGET_ANNOTATION]).toMatchObject([
      [21, { inv: [1, -0, -0, 1, -20, -0] }],
      [22, { inv: [1, -0, -0, 1, -0, -0] }],
    ]);
    expect(core.queryItems).toHaveBeenCalledExactlyOnceWith(
      [21, 22],
      expect.any(Float64Array),
    );
    expect(core.queryItem).not.toHaveBeenCalled();
    const scratch = core.queryItems.mock.calls[0][1];

    core.queryItems.mockClear();
    expect(await draw(3)).not.toHaveProperty("annotations");
    expect(core.queryItems).not.toHaveBeenCalled();
    expect(core.queryItem).not.toHaveBeenCalled();

    epoch++;
    expect(await draw(4)).not.toHaveProperty("annotations");
    expect(core.queryItems).toHaveBeenCalledTimes(1);
    expect(core.queryItems.mock.calls[0][1]).toBe(scratch);
    expect(core.queryItem).not.toHaveBeenCalled();
    expect(host.pickSnapshot).toHaveBeenCalledTimes(4);
  });

  it.each([
    "epoch",
    "pick snapshot",
  ] as const)("retries a failed target transform batch after a changed %s", async (changed) => {
    let x = 10;
    source.query().transform.mockImplementation(() => [1, 0, 0, 1, x, 0]);
    setup.mockReturnValue({
      extensions: [],
      pointerTargets: { climb: (id) => (id === 21 ? id : null) },
    });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });
    expect(await draw(1)).toHaveProperty("annotations");

    x = 20;
    if (changed === "epoch") epoch++;
    else
      host.pickSnapshot.mockReturnValueOnce({
        order: "drawn",
        ratio: [1, 1],
        u32: Uint32Array.from(drawnProxy.u32),
        f32: Float32Array.from(drawnProxy.f32),
      });
    batchRows.mockImplementationOnce(() => {
      throw new Error("target query failed");
    });
    await expect(draw(2)).rejects.toThrow("target query failed");

    // The loop catches the observer error. The next draw flushes the failed one first.
    const failed = await draw(3);
    expect(failed.tMs).toBe(2);
    expect(failed).not.toHaveProperty("annotations");
    expect(await p.receive()).toMatchObject({
      k: "frame",
      tMs: 3,
      annotations: {
        [POINTER_TARGET_ANNOTATION]: [[21, { inv: [1, -0, -0, 1, -20, -0] }]],
      },
    });
    expect(batchRows).toHaveBeenCalledTimes(2);
    expect(await draw(4)).not.toHaveProperty("annotations");
    expect(batchRows).toHaveBeenCalledTimes(2);
  });

  it("detects a reparent in the shared tail of a deep ancestor chain", async () => {
    let root = 999;
    const query = source.query();
    query.parent.mockImplementation((id) => {
      if (id === 21) return 1000;
      if (id === 22) return 1254;
      if (id >= 1000 && id < 1255) return id + 1;
      return id === 1255 ? root : null;
    });
    const annotateHit = vi.fn<NonNullable<SplitExtension["annotateHit"]>>(
      (item, current) => {
        if (item !== 22) return null;
        const parent = current.parent(item);
        const grandparent = parent === null ? null : current.parent(parent);
        return grandparent === null ? null : current.parent(grandparent);
      },
    );
    setup.mockReturnValue({ extensions: [{ id: "tail", annotateHit }] });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect((await draw(1)).annotations).toEqual({ tail: [[22, 999]] });

    root = 888;
    epoch++;
    const next = await draw(2);
    expect(next).not.toHaveProperty("pick");
    expect(next.annotations).toEqual({ tail: [[22, 888]] });
  });

  it.each([
    "batch",
    "fallback",
  ] as const)("uses the same parent edges and annotations with the %s query", async (mode) => {
    let root = 200;
    const parent = (id: number) =>
      id === 21 || id === 22 ? 100 : id === 100 ? root : null;
    const queryParent = vi.fn(parent);
    const queryAncestry = vi.fn((ids: ArrayLike<number>, out: ParentEdges) => {
      expect(Array.from(ids)).toEqual([21, 22, 25]);
      out.begin();
      out.set(21, 100);
      out.set(100, root);
      out.set(root, null);
      out.set(22, 100);
      out.set(25, null);
      return true;
    });
    Object.assign(
      source.query(),
      coreItemQuery(() => ({
        queryItem: () => [],
        queryParent,
        queryAncestry: mode === "batch" ? queryAncestry : undefined,
        itemVisible: () => false,
        queryChildren: () => new Uint32Array(0),
        queryControlRect: () => [],
        querySubtreeRect: () => [],
        hitTest: () => null,
      })),
    );
    const annotate = vi.spyOn(SplitExtensionHost.prototype, "annotate");
    setup.mockReturnValue({
      extensions: [
        {
          id: "parents",
          annotateHit(id, query) {
            const p = query.parent(id);
            return [p, p === null ? null : query.parent(p)];
          },
        },
      ],
    });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    const first = await draw(1);
    root = 300;
    epoch++;
    const refreshed = await draw(2);
    for (const [k, [drawn, ancestor]] of (
      [
        [first, 200],
        [refreshed, 300],
      ] as const
    ).entries()) {
      expect([...annotate.mock.calls[k][2]]).toEqual([
        [21, 100],
        [100, ancestor],
        [ancestor, null],
        [22, 100],
        [25, null],
      ]);
      expect(drawn.annotations).toEqual({
        parents: [
          [21, [100, ancestor]],
          [22, [100, ancestor]],
          [25, [null, null]],
        ],
      });
    }
    if (mode === "batch") {
      expect(queryAncestry).toHaveBeenCalledTimes(2);
      expect(queryParent).not.toHaveBeenCalled();
    } else {
      expect(queryAncestry).not.toHaveBeenCalled();
      expect(queryParent.mock.calls.flat()).toEqual([
        21, 100, 200, 22, 25, 21, 100, 300, 22, 25,
      ]);
    }
  });

  it("keeps handed-out parent edges across changed epochs", async () => {
    let parent = 100;
    source
      .query()
      .parent.mockImplementation((id) => (id === 21 ? parent : null));
    const annotate = vi.spyOn(SplitExtensionHost.prototype, "annotate");
    setup.mockReturnValue({
      extensions: [
        {
          id: "parents",
          annotateHit: (id, query) => query.parent(id),
        },
      ],
    });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect((await draw(1)).annotations).toEqual({ parents: [[21, 100]] });
    const firstEdges = annotate.mock.calls[0][2];

    parent = 200;
    epoch++;
    expect((await draw(2)).annotations).toEqual({ parents: [[21, 200]] });

    parent = 300;
    epoch++;
    expect((await draw(3)).annotations).toEqual({ parents: [[21, 300]] });
    expect(firstEdges.get(21)).toBe(100);
    expect(firstEdges.get(100)).toBeNull();
    expect(firstEdges.has(300)).toBe(false);
  });

  it("detects a parent-only change after an identical ancestry refresh", async () => {
    let parent = 100;
    const query = source.query();
    query.parent.mockImplementation((id) => (id === 21 ? parent : null));
    const retained: ItemQuery[] = [];
    setup.mockReturnValue({
      extensions: [
        {
          id: "parent",
          annotateHit(item, current) {
            if (item !== 21) return null;
            retained.push(current);
            return current.parent(item);
          },
        },
      ],
    });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect((await draw(1)).annotations).toEqual({ parent: [[21, 100]] });

    epoch++;
    expect(await draw(2)).not.toHaveProperty("annotations");
    parent = 200;
    epoch++;
    expect((await draw(3)).annotations).toEqual({ parent: [[21, 200]] });
    expect(retained[0].parent(21)).toBe(100);
    expect(retained[1].parent(21)).toBe(200);

    epoch++;
    expect(await draw(4)).not.toHaveProperty("annotations");

    parent = 300;
    clientOptions.onSession?.(false);
    clientOptions.onStatus?.({ kind: "streaming", firstFrame: false });
    expect(await p.receive()).toMatchObject({ k: "status" });
    expect(retained[0].parent(21)).toBe(100);
    expect(retained[1].parent(21)).toBe(200);
  });

  it("retries the ancestry comparison after a throw with identical target transforms", async () => {
    let parent = 100;
    const query = source.query();
    query.parent.mockImplementation((id) => (id === 21 ? parent : null));
    setup.mockReturnValue({
      extensions: [],
      pointerTargets: { climb: (id) => (id === 21 ? id : null) },
    });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });
    const first = await draw(1);
    expect(first).toHaveProperty("annotations");

    parent = 200;
    epoch++;
    batchRows.mockImplementationOnce(() => {
      throw new Error("target query failed after the parent walk");
    });
    await expect(draw(2)).rejects.toThrow(
      "target query failed after the parent walk",
    );
    expect(await draw(3)).toMatchObject({ tMs: 2 });
    expect(await p.receive()).toMatchObject({
      tMs: 3,
      annotations: first.annotations,
    });

    batchRows.mockClear();
    expect(await draw(4)).not.toHaveProperty("annotations");
    expect(batchRows).not.toHaveBeenCalled();
  });

  it.each([
    { scenario: "moves a target with a compensated child", moves: true },
    { scenario: "keeps the transform and ancestry", moves: false },
  ])("checks target transforms when the scene $scenario", async ({ moves }) => {
    const overrides = useOverrides();
    overrides.translate(100, 0, 0);
    let targetX = 0;
    const query = source.query();
    query.parent.mockImplementation((id) => (id === 21 ? 100 : null));
    query.transform.mockImplementation((id) =>
      id === 100 ? [1, 0, 0, 1, targetX, 0] : null,
    );
    const climb = vi.fn((item: number, current: ItemQuery) =>
      item === 21 ? current.parent(item) : null,
    );
    setup.mockReturnValue({ extensions: [], pointerTargets: { climb } });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });
    function localX(frame: Awaited<ReturnType<typeof draw>>) {
      const hit = frame.annotations?.[POINTER_TARGET_ANNOTATION]?.[0];
      expect(hit?.[0]).toBe(21);
      return pointerTargetAt(
        hit?.[1] as PointerTargetAnnotation,
        { x: 24, y: 13 },
        frame.seq,
      ).local.x;
    }
    expect(localX(await draw(1))).toBe(24);

    climb.mockClear();
    query.transform.mockClear();
    source.effective.mockClear();
    if (moves) {
      // The child's opposite parent-space translation preserves the pick geometry.
      targetX += 20;
    }
    epoch++;
    const next = await draw(2);
    expect(next).not.toHaveProperty("pick");
    if (moves) {
      expect(localX(next)).toBe(4);
      expect(climb).toHaveBeenCalledTimes(3);
    } else {
      expect(next).not.toHaveProperty("annotations");
      expect(climb).not.toHaveBeenCalled();
      expect(query.transform.mock.calls).toEqual([[100]]);
    }

    query.parent.mockClear();
    query.transform.mockClear();
    source.effective.mockClear();
    for (const tMs of [3, 4, 5]) {
      overrides.translate(100, 0, 0);
      expect(await draw(tMs)).not.toHaveProperty("annotations");
    }
    expect(host.pickSnapshot).toHaveBeenCalledTimes(5);
    expect(query.parent).not.toHaveBeenCalled();
    expect(query.transform).not.toHaveBeenCalled();
    expect(source.effective).not.toHaveBeenCalled();
  });

  it("refreshes a pointer target moved only by an extension override at a held epoch", async () => {
    const overrides = useOverrides();
    const query = source.query();
    query.parent.mockImplementation((id) => (id === 21 ? 100 : null));
    query.transform.mockImplementation((id) =>
      id === 100 ? [1, 0, 0, 1, 0, 0] : null,
    );
    const climb = vi.fn((item: number, current: ItemQuery) =>
      item === 21 ? current.parent(item) : null,
    );
    setup.mockReturnValue({ extensions: [], pointerTargets: { climb } });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });
    function localX(frame: Awaited<ReturnType<typeof draw>>) {
      const hit = frame.annotations?.[POINTER_TARGET_ANNOTATION]?.[0];
      expect(hit?.[0]).toBe(21);
      return pointerTargetAt(
        hit?.[1] as PointerTargetAnnotation,
        { x: 24, y: 13 },
        frame.seq,
      ).local.x;
    }
    expect(localX(await draw(1))).toBe(24);

    // A compensated child override keeps the pick geometry; overrides leave the epoch alone.
    query.transform.mockClear();
    overrides.translate(100, 20, 0);
    const next = await draw(2);
    expect(next).not.toHaveProperty("pick");
    expect(localX(next)).toBe(4);
    expect(query.transform).not.toHaveBeenCalled();
    expect(await draw(3)).not.toHaveProperty("annotations");
  });

  it("compares again at a held epoch after a target loses its query transform", async () => {
    const overrides = useOverrides();
    const query = source.query();
    query.transform.mockReturnValue([1, 0, 0, 1, 8, 0]);
    setup.mockReturnValue({
      extensions: [],
      pointerTargets: { climb: (id) => (id === 21 ? id : null) },
    });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });
    const annotations = (x: number) => ({
      annotations: {
        [POINTER_TARGET_ANNOTATION]: [[21, { inv: [1, -0, -0, 1, x, -0] }]],
      },
    });
    expect(await draw(1)).toMatchObject(annotations(-8));

    query.transform.mockReturnValue(null);
    epoch++;
    expect(await draw(2)).toMatchObject(annotations(-0));
    query.transform.mockClear();
    overrides.translate(21, 13, 0);
    expect(await draw(3)).toMatchObject(annotations(-13));
    expect(query.transform).not.toHaveBeenCalled();

    query.transform.mockReturnValue([1, 0, 0, 1, 5, 0]);
    epoch++;
    expect(await draw(4)).toMatchObject(annotations(-18));
    expect(IDENTITY).toEqual([1, 0, 0, 1, 0, 0]);
    expect(source.memoizedEffective).not.toHaveBeenCalled();
  });

  it("refreshes pointer target inverses when the pick backing ratio changes at a held epoch", async () => {
    let ratio = 1;
    const query = source.query();
    query.transform.mockImplementation(() => [ratio, 0, 0, ratio, 0, 0]);
    const compareEffective = vi.fn<PointerTargetSource["effective"]>(
      () => IDENTITY,
    );
    source.memoizedEffective.mockReturnValue(compareEffective);
    const climb = (item: number) => (item === 21 || item === 22 ? item : null);
    setup.mockReturnValue({ extensions: [], pointerTargets: { climb } });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });

    function inverses(frame: Awaited<ReturnType<typeof draw>>) {
      return frame.annotations?.[POINTER_TARGET_ANNOTATION]?.map(
        ([item, target]) => [item, (target as PointerTargetAnnotation).inv],
      );
    }
    expect(inverses(await draw(1))).toEqual([
      [21, [1, -0, -0, 1, -0, -0]],
      [22, [1, -0, -0, 1, -0, -0]],
    ]);

    ratio = 0.5;
    const u32 = Uint32Array.from(drawnProxy.u32);
    const header = new DataView(u32.buffer);
    header.setFloat64(4, ratio, true);
    header.setFloat64(12, ratio, true);
    host.pickSnapshot.mockReturnValueOnce({
      order: "drawn",
      ratio: [ratio, ratio],
      u32,
      f32: Float32Array.from(drawnProxy.f32),
    });
    query.transform.mockClear();
    const next = await draw(2);
    expect(next.pick?.ratio).toEqual([ratio, ratio]);
    expect(inverses(next)).toEqual([
      [21, [2, -0, -0, 2, -0, -0]],
      [22, [2, -0, -0, 2, -0, -0]],
    ]);
    expect(compareEffective.mock.calls).toEqual([[21], [22]]);
    expect(query.transform.mock.calls).toEqual([[21], [22]]);

    query.parent.mockClear();
    query.transform.mockClear();
    expect(await draw(3)).not.toHaveProperty("annotations");
    expect(query.parent).not.toHaveBeenCalled();
    expect(query.transform).not.toHaveBeenCalled();
  });

  it("still refreshes when finite overrides compose to a NaN target transform", async () => {
    const overrides = useOverrides();
    const large = [Number.MAX_VALUE, 0, 0, 1, 0, 0] as const;
    overrides.set(100, { transform: large });
    overrides.set(200, { transform: large });
    source
      .query()
      .parent.mockImplementation((id) =>
        id === 21 ? 100 : id === 100 ? 200 : null,
      );
    const climb = (item: number) => (item === 21 ? 100 : null);
    setup.mockReturnValue({ extensions: [], pointerTargets: { climb } });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });
    expect(await draw(1)).toHaveProperty("annotations");
    const next = await draw(2);
    expect(next).not.toHaveProperty("pick");
    expect(next).toHaveProperty("annotations");
  });

  it("compares a recorded NaN as moved on a new epoch with the same parents", async () => {
    useOverrides().translate(21, 1, 0);
    source.query().transform.mockReturnValue([1, 0, 0, 1, NaN, 0]);
    setup.mockReturnValue({
      extensions: [],
      pointerTargets: { climb: (id) => (id === 21 ? id : null) },
    });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });
    expect(await draw(1)).toHaveProperty("annotations");

    epoch++;
    const next = await draw(2);
    expect(next).not.toHaveProperty("pick");
    expect(next).toHaveProperty("annotations");
    expect(await draw(3)).toHaveProperty("annotations");
  });

  it("refreshes a pointer target after a reparent above it at a new epoch", async () => {
    const overrides = useOverrides();
    overrides.translate(200, 20, 0);
    let parent = 200;
    const query = source.query();
    query.parent.mockImplementation((id) =>
      id === 21 ? 100 : id === 100 ? parent : null,
    );
    const climb = (item: number) => (item === 21 ? 100 : null);
    setup.mockReturnValue({ extensions: [], pointerTargets: { climb } });
    await adopt(p, { ...init, observe: { ...init.observe, hits: true } });
    expect(await p.receive()).toEqual({ k: "pointer-targets" });
    const first = await draw(1);
    expect(
      first.annotations?.[POINTER_TARGET_ANNOTATION]?.[0]?.[1],
    ).toMatchObject({
      key: 100,
      inv: [1, -0, -0, 1, -20, -0],
    });

    parent = 300;
    epoch++;
    const next = await draw(2);
    expect(next).not.toHaveProperty("pick");
    expect(
      next.annotations?.[POINTER_TARGET_ANNOTATION]?.[0]?.[1],
    ).toMatchObject({
      key: 100,
      inv: [1, -0, -0, 1, -0, -0],
    });
  });
});

it("forwards test context commands to the adopted canvas receiver", async () => {
  const p = pair();
  await adopt(p);
  p.send({ k: "test", op: "lose-context" });
  p.send({ k: "test", op: "restore-context" });
  p.send({ k: "dispose" });
  expect(await p.receive()).toMatchObject({ k: "disposed" });
  expect(host.testContext.mock.calls).toEqual([
    ["lose-context"],
    ["restore-context"],
  ]);
});

it("flushes worker latency rows at stream end and on disposal without another draw", async () => {
  const p = pair();
  await adopt(p);
  const lat = {
    origin: 123,
    gpu_timer: true,
    messages: [],
    frames: [{ frame: 1 }],
  } as NonNullable<ReturnType<typeof host.takeLatencyRows>>;
  host.takeLatencyRows.mockReturnValueOnce(lat);
  clientOptions.onStatus?.({ kind: "ended" });
  expect(await p.receive()).toMatchObject({
    k: "status",
    status: { kind: "ended" },
    lat,
  });
  expect(host.takeLatencyRows).toHaveBeenLastCalledWith(true);

  const final = { ...lat, frames: [{ ...lat.frames[0], frame: 2 }] };
  host.takeLatencyRows.mockReturnValueOnce(final);
  p.send({ k: "dispose" });
  expect(await p.receive()).toMatchObject({ k: "disposed", lat: final });
  expect(host.takeLatencyRows).toHaveBeenLastCalledWith(true);
  expect(host.dispose).toHaveBeenCalledOnce();
});

it("posts changing hints while the receiver makes no draws", async () => {
  const p = pair();
  await adopt(p);
  const table = new HintTable(
    () => 1,
    undefined,
    undefined,
    () => clientOptions.onHintsChanged?.(),
  );
  host.hints.mockImplementation(() => table.entries());
  const hint = {
    hash: "next",
    cause: "test",
    path: "next.png",
    priority: 1,
  } as Parameters<HintTable["hint"]>[0];
  table.hint(hint);
  expect(await p.receive()).toMatchObject({
    k: "hints",
    conn: 0,
    hints: [{ hash: "next", state: "pending" }],
  });
  table.markFetched("next");
  expect(await p.receive()).toMatchObject({
    k: "hints",
    hints: [{ hash: "next", state: "fetched" }],
  });
  table.unhint("next");
  expect(await p.receive()).toMatchObject({ k: "hints", hints: [] });
  expect(host.pickSnapshot).not.toHaveBeenCalled();
});

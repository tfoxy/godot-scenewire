// @vitest-environment node

import { MessageChannel, type MessagePort } from "node:worker_threads";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { CONTEXT_ATTRIBUTES, EMPTY_STATS, pageClock } from "../src/client";
import { IDENTITY, type ItemQuery } from "../src/extensions";
import { HintTable } from "../src/hints";
import { loadCore } from "../src/loader";
import {
  createOffscreenClient,
  type OffscreenClientOptions,
} from "../src/offscreen-client";
import {
  coreItemQuery,
  POINTER_TARGET_SOURCE,
  type PointerTargetSource,
} from "../src/pointer-targets";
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
const setup = vi.fn<RenderStreamWorkerSetup<unknown>>(() => ({
  extensions: [],
}));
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
  return {
    [POINTER_TARGET_SOURCE]: () => ({
      cssToPresentation: () => null,
      query: () => query,
      effective,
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
      [],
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
  expect(host.pickSnapshot).not.toHaveBeenCalled();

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
  expect(vi.mocked(createOffscreenClient).mock.calls[0][2]).toEqual(extensions);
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
  expect(parent).toHaveBeenCalledTimes(1);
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
  expect(parent).toHaveBeenCalledTimes(2);
  expect(error).toHaveBeenCalledTimes(2);
  expect(otherPublish).toHaveBeenCalledTimes(2);
  const otherCalls = otherAnnotate.mock.calls.length;
  draw(10);
  expect(await p.receive()).toMatchObject({ k: "frame", seq: 7 });
  expect(otherPublish).toHaveBeenCalledTimes(2);
  expect(otherAnnotate).toHaveBeenCalledTimes(otherCalls);
  expect(error).toHaveBeenCalledTimes(2);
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

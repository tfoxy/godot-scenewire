import { describe, expect, it, vi } from "vitest";
import { DrawLost } from "../src/core";
import { FRAME_CAP_QUIET_MS } from "../src/frame-cap";
import {
  type LoopOptions,
  MESSAGE_APPLY_MAX_FRAME_GAP_MS,
  MESSAGE_APPLY_MAX_UNDRAWN,
  RECONNECT_BACKOFF_MS,
} from "../src/loop";
import { PACING_TRIAL_CYCLES } from "../src/pacing";
import { ENDPOINT, flush, harness, msg, session, tx } from "./fakes";

/** Connects and opens the first connection, then delivers its session. */
/** The frame-paced loop (credit at `submitted`, apply in the frame callback) unless `pacing` says. */
function streaming(
  window: 1 | 2 = 2,
  pacing: Parameters<typeof harness>[1] = {
    creditStage: "submitted",
    applyOn: "frame",
  },
) {
  const h = harness(2, pacing);
  h.loop.connect();
  h.last().on.open();
  h.last().on.message(session(window));
  return h;
}

/** Frame-paced and waiting for every payload (`resourceHoldMs: Infinity`; the default is 0). */
const WAIT: Pick<LoopOptions, "creditStage" | "applyOn" | "resourceHoldMs"> = {
  creditStage: "submitted",
  applyOn: "frame",
  resourceHoldMs: Infinity,
};

function fakeFenceContext(desynchronized = true) {
  let nextFence = 0;
  return {
    getContextAttributes: () => ({ desynchronized }),
    SYNC_GPU_COMMANDS_COMPLETE: 0x9117,
    SYNC_STATUS: 0x9114,
    SIGNALED: 0x9119,
    fenceSync: vi.fn<(_: number, flags: number) => WebGLSync>(() => ({
      id: nextFence++,
    })),
    getSyncParameter: vi.fn<(sync: WebGLSync, pname: number) => number>(
      () => 0x9118, // UNSIGNALED
    ),
    deleteSync: vi.fn<(sync: WebGLSync) => void>(),
    flush: vi.fn(),
  } as const;
}

describe("low-latency canvas draw gate", () => {
  it("draws on every presenting callback and measures fence lag by default", () => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
    });
    const draw = vi.spyOn(h.core, "draw");
    for (const seq of [1, 2, 3, 4]) {
      h.last().on.message(tx(seq));
      h.clock.frame();
    }
    expect(draw.mock.calls).toEqual([[1], [2], [3], [4]]);
    expect(h.loop.stats().lowLatencyGateSkips).toBe(0);
    expect(gl.fenceSync).toHaveBeenCalledTimes(4);

    gl.getSyncParameter.mockReturnValue(gl.SIGNALED);
    h.clock.frame();
    expect(h.loop.stats().lowLatencyFenceLag).toEqual({
      p50: 2,
      p95: 4,
      max: 4,
      n: 4,
    });
  });

  it.each([
    false,
    true,
  ])("waits for the older fence only with a low-latency canvas (%s)", (lowLatencyCanvas) => {
    const gl = fakeFenceContext(lowLatencyCanvas);
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas,
      lowLatencyGate: true,
    });
    const t = h.last();
    const draw = vi.spyOn(h.core, "draw");
    if (!lowLatencyCanvas) {
      const before = h.loop.stats();
      h.loop.noteLocalInput();
      expect(h.loop.stats()).toEqual(before);
    }
    for (const seq of [1, 2, 3]) {
      t.on.message(tx(seq));
      h.clock.frame();
    }
    if (lowLatencyCanvas) {
      const [firstFence, secondFence] = gl.fenceSync.mock.results.map(
        (result) => result.value,
      );
      expect(draw.mock.calls).toEqual([[1], [2]]);
      expect(gl.getSyncParameter.mock.calls).toEqual([
        [firstFence, gl.SYNC_STATUS],
        [firstFence, gl.SYNC_STATUS],
        [secondFence, gl.SYNC_STATUS],
      ]);
      expect(t.acks().slice(-2)).toEqual(["received 3", "applied 3"]);
      gl.getSyncParameter.mockImplementation((sync) =>
        sync === firstFence ? gl.SIGNALED : 0x9118,
      );
      t.on.message(tx(4));
      h.clock.frame();
      expect(draw.mock.calls).toEqual([[1], [2], [4]]);
      expect(t.acks().slice(-2)).toEqual(["submitted 3", "submitted 4"]);
      expect(gl.fenceSync.mock.calls).toEqual(
        Array.from({ length: 3 }, () => [gl.SYNC_GPU_COMMANDS_COMPLETE, 0]),
      );
      expect(gl.flush).toHaveBeenCalledTimes(3);
      expect(draw).toHaveBeenCalledBefore(gl.fenceSync);
      expect(gl.fenceSync).toHaveBeenCalledBefore(gl.flush);
      expect(gl.deleteSync).toHaveBeenCalledExactlyOnceWith(firstFence);
    } else {
      expect(draw.mock.calls).toEqual([[1], [2], [3]]);
      expect(t.acks().slice(-2)).toEqual(["applied 3", "submitted 3"]);
      expect(gl.fenceSync).not.toHaveBeenCalled();
      expect(gl.flush).not.toHaveBeenCalled();
      expect(gl.getSyncParameter).not.toHaveBeenCalled();
      expect(gl.deleteSync).not.toHaveBeenCalled();
      expect(h.loop.stats().lowLatencyGateInputBypasses).toBeUndefined();
      expect(h.loop.stats()).not.toHaveProperty("lowLatencyFenceLag");
      expect(h.loop.stats()).not.toHaveProperty("lowLatencyFenceDropped");
    }
  });

  it("fences every presenting draw with the gate off and switches without reconnecting", () => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate: false,
    });
    const t = h.last();
    h.loop.noteLocalInput();
    for (const seq of [1, 2, 3, 4]) {
      t.on.message(tx(seq));
      h.clock.frame();
    }
    expect(h.loop.stats()).toMatchObject({
      draws: 4,
      lowLatencyGateSkips: 0,
      lowLatencyGateInputBypasses: 0,
    });
    expect(gl.fenceSync).toHaveBeenCalledTimes(4);

    h.loop.setLowLatencyGate(true);
    t.on.message(tx(5));
    h.clock.frame(300);
    expect(h.loop.stats()).toMatchObject({ draws: 4, lowLatencyGateSkips: 1 });
    h.loop.setLowLatencyGate(false);
    h.clock.frame();
    expect(h.loop.stats()).toMatchObject({
      draws: 5,
      lowLatencyGateSkips: 1,
      lowLatencyGateInputBypasses: 0,
    });
    expect(gl.fenceSync).toHaveBeenCalledTimes(5);
    expect(t.acks().at(-1)).toBe("submitted 5");
    expect(h.transports).toEqual([t]);
  });

  it("bypasses unsignalled fences for 300 ms after input and resets the skip count", () => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate: true,
    });
    for (const seq of [1, 2, 3]) {
      h.last().on.message(tx(seq));
      h.clock.frame(16);
    }
    expect(h.loop.stats()).toMatchObject({
      draws: 2,
      lowLatencyGateSkips: 1,
      lowLatencyGateInputBypasses: 0,
    });

    h.loop.noteLocalInput();
    h.clock.frame(299);
    expect(h.loop.stats()).toMatchObject({
      draws: 3,
      lowLatencyGateSkips: 1,
      lowLatencyGateInputBypasses: 1,
    });
    expect(h.last().acks().at(-1)).toBe("submitted 3");

    h.last().on.message(tx(4));
    h.clock.frame(1);
    for (let i = 0; i < 3; i++) h.clock.frame();
    expect(h.loop.stats()).toMatchObject({
      draws: 3,
      lowLatencyGateSkips: 5,
      lowLatencyGateInputBypasses: 1,
    });
    h.clock.frame();
    expect(h.last().acks().at(-1)).toBe("submitted 4");
  });

  it("extends the bypass with repeated input and counts only callbacks that would skip", () => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate: true,
    });
    h.loop.noteLocalInput();
    for (const seq of [1, 2]) {
      h.last().on.message(tx(seq));
      h.clock.frame(100);
    }
    gl.getSyncParameter.mockReturnValueOnce(gl.SIGNALED);
    h.last().on.message(tx(3));
    h.clock.frame(50);
    expect(h.loop.stats()).toMatchObject({
      draws: 3,
      lowLatencyGateInputBypasses: 0,
    });

    h.loop.noteLocalInput();
    h.last().on.message(tx(4));
    h.clock.frame(299);
    expect(h.loop.stats()).toMatchObject({
      draws: 4,
      lowLatencyGateSkips: 0,
      lowLatencyGateInputBypasses: 1,
    });
    h.last().on.message(tx(5));
    h.clock.frame(1);
    expect(h.loop.stats()).toMatchObject({
      draws: 4,
      lowLatencyGateSkips: 1,
      lowLatencyGateInputBypasses: 1,
    });
  });

  it("draws after four consecutive gated callbacks and can gate again", () => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate: true,
    });
    expect(h.loop.stats().lowLatencyGateSkips).toBe(0);
    for (const seq of [1, 2]) {
      h.last().on.message(tx(seq));
      h.clock.frame();
    }
    h.last().on.message(tx(3));
    for (let i = 0; i < 4; i++) h.clock.frame();
    expect(h.loop.stats()).toMatchObject({ draws: 2, lowLatencyGateSkips: 4 });
    h.clock.frame();
    expect(h.loop.stats()).toMatchObject({ draws: 3, lowLatencyGateSkips: 4 });
    expect(h.last().acks().at(-1)).toBe("submitted 3");
    h.last().on.message(tx(4));
    h.clock.frame();
    expect(h.loop.stats()).toMatchObject({ draws: 3, lowLatencyGateSkips: 5 });
  });

  it.each([
    "automatic",
    "saver",
  ] as const)("draws after four gated slots under %s pacing", (mode) => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate: true,
      ...(mode === "automatic"
        ? { frameCap: "automatic" }
        : { pacing: "saver" }),
    });
    if (mode === "saver") {
      for (let i = 0; i < 40; i++) h.clock.frame();
    }
    const t = h.last();
    const draw = vi.spyOn(h.core, "draw");
    for (const seq of [1, 2]) {
      t.on.message(tx(seq));
      h.clock.frame();
    }
    if (mode === "saver") {
      // Calibrate to divisor 2 and end on a slot the safety valve lets through.
      for (let i = 0; i < 402; i++) h.clock.frame();
      expect(h.loop.stats().saverDivisor).toBe(2);
    }
    const skipsBefore = h.loop.stats().lowLatencyGateSkips!;
    t.on.message(tx(3));
    h.clock.frame(mode === "automatic" ? FRAME_CAP_QUIET_MS : undefined);
    if (mode === "automatic") expect(h.loop.stats().frameCapEngaged).toBe(true);
    for (let i = 0; i < 9 && draw.mock.calls.length < 3; i++) h.clock.frame();
    expect(t.acks().at(-1)).toBe("submitted 3");
    expect(draw.mock.calls).toEqual([[1], [2], [3]]);
    expect(h.loop.stats().lowLatencyGateSkips).toBe(skipsBefore + 4);
  });

  it("gates a preview revisit that wakes the idle cap and draws it once ready", () => {
    const gl = fakeFenceContext();
    const h = harness(
      2,
      {
        ...WAIT,
        canvasContext: gl,
        lowLatencyCanvas: true,
        lowLatencyGate: true,
        frameCap: "automatic",
        loadingPreviews: { page: 64, region: 32 },
      },
      undefined,
      { ...ENDPOINT, protocol: 24 },
    );
    h.loop.connect();
    const t = h.last();
    t.on.open();
    t.on.message(session());
    t.on.message(tx(1));
    h.clock.frame();
    t.on.message(tx(2));
    h.clock.frame(FRAME_CAP_QUIET_MS);
    expect(h.loop.stats().frameCapEngaged).toBe(true);
    t.on.message(msg({ kind: "loading_preview" }));
    h.clock.frame();
    expect(h.loop.stats()).toMatchObject({ draws: 2, frameCapWake: "payload" });
    expect(h.core.calls.at(-1)).toBe("revisit 2");
    gl.getSyncParameter.mockReturnValue(gl.SIGNALED);
    h.clock.frame();
    expect(h.core.calls.at(-1)).toBe("draw 2");
  });

  it.each([
    "end",
    "hold",
  ] as const)("draws and reads back with unsignalled fences at %s", (mode) => {
    const gl = fakeFenceContext();
    const onHeldDraw = vi.fn();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate: true,
      ...(mode === "hold" ? { holdAtSeq: 3 } : { snapshotOnEnd: true }),
      onHeldDraw,
    });
    for (const seq of [1, 2]) {
      h.last().on.message(tx(seq));
      h.clock.frame();
    }
    if (mode === "end") h.last().on.message(msg({ kind: "end" }));
    else h.last().on.message(tx(3));
    h.clock.frame();
    const seq = mode === "end" ? 2 : 3;
    expect(h.core.calls.at(-1)).toBe(`draw ${seq}`);
    expect(onHeldDraw).toHaveBeenCalledExactlyOnceWith(seq, seq);
    expect(h.loop.stats().lowLatencyGateSkips).toBe(0);
    expect(gl.fenceSync).toHaveBeenCalledTimes(3);
    expect(gl.flush).toHaveBeenCalledTimes(3);

    gl.getSyncParameter.mockReturnValue(gl.SIGNALED);
    h.clock.frame();
    expect(h.loop.stats().lowLatencyFenceLag).toEqual({
      p50: 2,
      p95: 3,
      max: 3,
      n: 3,
    });
  });

  it("drops stale fences on context loss and fences the restore redraw", () => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate: true,
    });
    const t = h.last();
    for (const seq of [1, 2]) {
      t.on.message(tx(seq));
      h.clock.frame();
    }
    gl.getSyncParameter.mockClear();
    h.loop.contextLost();
    t.on.message(tx(3));
    h.clock.frame();
    expect(gl.fenceSync).toHaveBeenCalledTimes(2);
    expect(gl.getSyncParameter).not.toHaveBeenCalled();
    expect(gl.deleteSync).not.toHaveBeenCalled();
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.core.calls.at(-1)).toBe("redraw 2");
    h.clock.frame();
    expect(h.core.calls.at(-1)).toBe("draw 3");
    expect(gl.fenceSync).toHaveBeenCalledTimes(4);
    const [restored, next] = gl.fenceSync.mock.results
      .slice(2)
      .map((result) => result.value);
    expect(gl.getSyncParameter).toHaveBeenCalledExactlyOnceWith(
      restored,
      gl.SYNC_STATUS,
    );
    t.on.message(tx(4));
    h.clock.frame();
    expect(h.loop.stats()).toMatchObject({
      draws: 4,
      lowLatencyFenceDropped: 0,
      lowLatencyFenceLag: { n: 0 },
    });
    expect(gl.getSyncParameter.mock.calls.slice(1)).toEqual([
      [restored, gl.SYNC_STATUS],
      [next, gl.SYNC_STATUS],
    ]);
    h.loop.dispose();
    expect(gl.deleteSync.mock.calls).toEqual([[restored], [next]]);
  });

  it("excludes a GPU-gated callback from the balanced starvation trial", () => {
    const gl = fakeFenceContext();
    const h = harness(
      2,
      {
        pacing: "balanced",
        canvasContext: gl,
        lowLatencyCanvas: true,
        lowLatencyGate: true,
      },
      undefined,
      { ...ENDPOINT, protocol: 24 },
    );
    h.loop.connect();
    const t = h.last();
    t.on.open();
    t.on.message(session(3));
    for (const seq of [1, 2]) {
      t.on.message(tx(seq));
      h.clock.frame();
    }
    h.clock.frame();
    expect(h.loop.stats().lowLatencyGateSkips).toBe(1);
    t.on.message(tx(3));
    expect(h.loop.stats().starvedCycleShare).toBe(0);
  });
});

describe("GPU fence lag", () => {
  it.each([
    false,
    true,
  ])("draws through unsignalled fences on a normal canvas (measureGpuLag=%s)", (measureGpuLag) => {
    const gl = fakeFenceContext(false);
    const h = streaming(2, { ...WAIT, canvasContext: gl, measureGpuLag });
    for (const seq of [1, 2, 3]) {
      h.last().on.message(tx(seq));
      h.clock.frame();
    }
    const pending = h.loop.stats();
    expect(pending.draws).toBe(3);
    expect(pending).not.toHaveProperty("lowLatencyGateSkips");
    expect(pending).not.toHaveProperty("lowLatencyGateInputBypasses");

    gl.getSyncParameter.mockReturnValue(gl.SIGNALED);
    h.clock.frame();
    const stats = h.loop.stats();
    if (measureGpuLag) {
      expect(gl.fenceSync).toHaveBeenCalledTimes(3);
      expect(gl.flush).toHaveBeenCalledTimes(3);
      expect(gl.deleteSync).toHaveBeenCalledTimes(3);
      expect(stats).toMatchObject({
        lowLatencyFenceLag: { p50: 2, p95: 3, max: 3, n: 3 },
        lowLatencyFenceDropped: 0,
      });
    } else {
      expect(gl.fenceSync).not.toHaveBeenCalled();
      expect(gl.flush).not.toHaveBeenCalled();
      expect(gl.getSyncParameter).not.toHaveBeenCalled();
      expect(gl.deleteSync).not.toHaveBeenCalled();
      expect(stats).not.toHaveProperty("lowLatencyFenceLag");
      expect(stats).not.toHaveProperty("lowLatencyFenceDropped");
    }
  });

  it.each([
    true,
    false,
  ])("observes pending fences on callbacks without draws (gate=%s)", (lowLatencyGate) => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate,
    });
    expect(h.loop.stats().lowLatencyFenceLag).toEqual({
      p50: 0,
      p95: 0,
      max: 0,
      n: 0,
    });
    for (const seq of [1, 2]) {
      h.last().on.message(tx(seq));
      h.clock.frame();
    }
    h.clock.frame();
    gl.getSyncParameter.mockReturnValue(gl.SIGNALED);
    h.clock.frame();

    const fences = gl.fenceSync.mock.results.map((result) => result.value);
    expect(gl.getSyncParameter.mock.calls.slice(-2)).toEqual(
      fences.map((fence) => [fence, gl.SYNC_STATUS]),
    );
    expect(gl.deleteSync.mock.calls).toEqual(fences.map((fence) => [fence]));
    expect(h.loop.stats()).toMatchObject({
      draws: 2,
      lowLatencyFenceLag: { p50: 2, p95: 3, max: 3, n: 2 },
      lowLatencyFenceDropped: 0,
    });
  });

  it("reports nearest-rank percentiles over the latest 120 draws", () => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate: false,
    });
    const draw = (seq: number) => {
      h.last().on.message(tx(seq));
      h.clock.frame();
    };
    for (let seq = 1; seq <= 124; seq++) {
      gl.getSyncParameter.mockReturnValue(0x9118);
      draw(seq);
      const lag = seq <= 5 ? 8 : seq <= 117 ? 1 : seq <= 123 ? 2 : 3;
      for (let i = 1; i < lag; i++) h.clock.frame();
      gl.getSyncParameter.mockReturnValue(gl.SIGNALED);
      h.clock.frame();
    }
    expect(h.loop.stats().lowLatencyFenceLag).toEqual({
      p50: 1,
      p95: 2,
      max: 8,
      n: 120,
    });

    draw(125);
    expect(h.loop.stats().lowLatencyFenceLag).toEqual({
      p50: 1,
      p95: 2,
      max: 3,
      n: 119,
    });
    h.clock.frame();
    expect(h.loop.stats().lowLatencyFenceLag).toEqual({
      p50: 1,
      p95: 2,
      max: 3,
      n: 120,
    });
  });

  it("drops the oldest outstanding fences at capacity", () => {
    const gl = fakeFenceContext();
    const h = streaming(2, {
      ...WAIT,
      canvasContext: gl,
      lowLatencyCanvas: true,
      lowLatencyGate: false,
    });
    for (let seq = 1; seq <= 6; seq++) {
      h.last().on.message(tx(seq));
      h.clock.frame();
    }
    const fences = gl.fenceSync.mock.results.map((result) => result.value);
    expect(gl.deleteSync.mock.calls).toEqual(
      fences.slice(0, 2).map((fence) => [fence]),
    );
    expect(h.loop.stats()).toMatchObject({
      lowLatencyFenceLag: { p50: 0, p95: 0, max: 0, n: 0 },
      lowLatencyFenceDropped: 2,
    });
    gl.getSyncParameter.mockClear().mockReturnValue(gl.SIGNALED);
    h.clock.frame();
    expect(gl.getSyncParameter.mock.calls).toEqual(
      fences.slice(2).map((fence) => [fence, gl.SYNC_STATUS]),
    );
    expect(gl.deleteSync.mock.calls).toEqual(fences.map((fence) => [fence]));
    expect(h.loop.stats()).toMatchObject({
      lowLatencyFenceLag: { p50: 2, p95: 4, max: 4, n: 4 },
      lowLatencyFenceDropped: 2,
    });
  });
});

describe("render-stream client loop", () => {
  it.each([
    "frame",
    "message",
  ] as const)("holds an accepted transaction through a %s-path draw", (applyOn) => {
    const onHeldDraw = vi.fn();
    const h = harness(2, { applyOn, holdAtSeq: 2, onHeldDraw });
    const receive = vi.spyOn(h.core, "receive");
    h.loop.connect();
    const t = h.last();
    t.on.open();
    t.on.message(session(2));
    h.clock.frame();
    t.on.message(tx(1));
    t.on.message(tx(2));
    t.on.message(tx(3));
    expect(receive).toHaveBeenCalledTimes(3);
    expect(onHeldDraw).not.toHaveBeenCalled();
    h.clock.frame();
    expect(h.core.calls.at(-1)).toBe("draw 2");
    expect(onHeldDraw).toHaveBeenCalledExactlyOnceWith(2, 2);
    t.on.message(tx(4));
    h.clock.frame();
    expect(receive).toHaveBeenCalledTimes(3);
    expect(onHeldDraw).toHaveBeenCalledTimes(1);
  });

  it("draws the held transaction when balanced pacing would fall back on it", () => {
    const holdAtSeq = PACING_TRIAL_CYCLES + 1;
    const onHeldDraw = vi.fn();
    const h = harness(
      2,
      { pacing: "balanced", holdAtSeq, onHeldDraw },
      undefined,
      {
        ...ENDPOINT,
        protocol: 24,
      },
    );
    h.loop.connect();
    const t = h.last();
    t.on.open();
    t.on.message(session(3));
    t.on.message(tx(1));
    h.clock.frame();
    for (let seq = 2; seq < holdAtSeq; seq++) {
      h.clock.frame(); // A presenting callback waits for the next transaction.
      t.on.message(tx(seq));
      h.clock.frame();
    }
    expect(h.loop.stats().starvedCycleShare).toBe(1);
    h.clock.frame();
    t.on.message(tx(holdAtSeq));
    h.clock.frame();
    expect(t.closed).toEqual({ code: 1000, reason: "sequence held" });
    expect(onHeldDraw).toHaveBeenCalledExactlyOnceWith(holdAtSeq, holdAtSeq);
    t.on.close(1000, "sequence held");
    h.clock.frame();
    expect(h.transports).toHaveLength(1);
    h.loop.dispose();
  });

  it("reads the final host frame before closing a bounded stream", () => {
    const onHeldDraw = vi.fn();
    const h = harness(2, { snapshotOnEnd: true, onHeldDraw });
    h.loop.connect();
    const t = h.last();
    t.on.open();
    t.on.message(session(2));
    t.on.message(
      msg({ kind: "transaction", seq: 1, frame: 25, full: true, needed: [] }),
    );
    h.clock.frame();
    expect(onHeldDraw).not.toHaveBeenCalled();
    h.core.calls.length = 0;
    t.on.message(msg({ kind: "end" }));
    h.clock.frame();
    expect(h.core.calls).toContain("draw 1");
    expect(onHeldDraw).toHaveBeenCalledExactlyOnceWith(1, 25);
    expect(t.closed).toEqual({ code: 1000, reason: "end seen" });
  });

  it("revisits a preview arrival in the next frame without a transaction or credit", () => {
    const h = harness(
      2,
      {
        creditStage: "submitted",
        applyOn: "frame",
        loadingPreviews: { page: 64, region: 32 },
      },
      undefined,
      { ...ENDPOINT, protocol: 24 },
    );
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session(2));
    h.last().on.message(tx(1));
    h.clock.frame();
    const credit = h.last().acks().slice();
    h.core.calls.length = 0;
    h.last().on.message(msg({ kind: "loading_preview" }));
    expect(h.core.calls).not.toContain("revisit 1");
    h.clock.frame();
    expect(h.core.calls).toContain("revisit 1");
    expect(h.core.calls).toContain("draw 1");
    expect(h.last().acks()).toEqual(credit);
    h.core.calls.length = 0;
    h.clock.frame();
    expect(h.core.calls).not.toContain("revisit 1");
    expect(h.core.calls).not.toContain("draw 1");
  });

  it("reads residency only when stats are requested and tolerates a core without it", () => {
    const h = streaming();
    expect(h.loop.stats().residency).toBeUndefined();
    let reads = 0;
    const residency = {
      entries: 2,
      bytes: 64,
      glTextureBytes: 32,
      pinnedBytes: 48,
    };
    Object.assign(h.core, {
      residency: () => {
        reads++;
        return residency;
      },
    });
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(reads).toBe(0);
    expect(h.loop.stats().residency).toEqual(residency);
    expect(reads).toBe(1);
  });

  it("sends the hello on open and credits only from the frame loop", () => {
    const h = streaming();
    const t = h.last();
    expect(t.subprotocol).toBe("render-stream.24");
    expect(t.sent[0]).toMatchObject({
      type: "hello",
      protocol: "render-stream/24",
      receiver_kind: "gsw-canvas",
      credit_stage: "submitted",
      credit_window: 2,
      texture_encodings: "decoded",
      live_coding: "zstd-base,zstd",
    });
    t.on.message(tx(1));
    expect(t.acks()).toEqual(["received 1"]);
    expect(h.core.calls).not.toContain("apply 1");
    h.clock.frame();
    expect(t.acks()).toEqual(["received 1", "applied 1", "submitted 1"]);
    expect(h.core.calls.slice(-2)).toEqual(["apply 1", "draw 1"]);
    expect(h.statuses).toEqual([
      { kind: "connecting" },
      { kind: "streaming", firstFrame: false },
      { kind: "streaming", firstFrame: true },
    ]);
    // Nothing applied in a callback with nothing queued.
    h.clock.frame();
    expect(t.acks()).toHaveLength(3);
    expect(h.loop.stats().applied).toBe(1);
  });

  it("stats() counts the core's structural applies and keeps the last apply's why", () => {
    const h = streaming(2);
    const t = h.last();
    expect(h.loop.stats()).toMatchObject({
      structuralApplies: 0,
      lastApplyWhy: 0,
      backBufferItems: 0,
    });
    h.core.facts = { structural: true, why: 1, backBufferItems: 2 };
    t.on.message(tx(1));
    h.clock.frame();
    h.core.facts = { structural: false, why: 0, backBufferItems: 2 };
    t.on.message(tx(2));
    h.clock.frame();
    expect(h.loop.stats()).toMatchObject({
      applied: 2,
      structuralApplies: 1,
      lastApplyWhy: 0,
      backBufferItems: 2,
    });
    h.core.facts = { structural: true, why: 16384, backBufferItems: 2 };
    t.on.message(tx(3));
    h.clock.frame();
    expect(h.loop.stats()).toMatchObject({
      structuralApplies: 2,
      lastApplyWhy: 16384,
    });
  });

  it("stats() carries the last apply's viewport surface counts, 0 without them", () => {
    const h = streaming(2);
    const t = h.last();
    const zero = {
      surfacesRendered: 0,
      surfacesSkipped: 0,
      surfacesUnchanged: 0,
      surfacesAllocated: 0,
      surfacePixels: 0,
    };
    expect(h.loop.stats()).toMatchObject(zero);
    h.core.facts = {
      structural: false,
      why: 0,
      backBufferItems: 0,
      surfacesRendered: 2,
      surfacesSkipped: 3,
      surfacesUnchanged: 1,
      surfacesAllocated: 4,
      surfacePixels: 1550000,
    };
    t.on.message(tx(1));
    h.clock.frame();
    expect(h.loop.stats()).toMatchObject({
      surfacesRendered: 2,
      surfacesSkipped: 3,
      surfacesUnchanged: 1,
      surfacesAllocated: 4,
      surfacePixels: 1550000,
    });
    h.core.facts = { structural: false, why: 0, backBufferItems: 0 };
    t.on.message(tx(2));
    h.clock.frame();
    expect(h.loop.stats()).toMatchObject(zero);
  });

  it("stats().carrier names the open connection's carrier, else null", () => {
    const h = streaming(2);
    expect(h.loop.stats().carrier).toBeNull();
    h.last().carrier = "webtransport";
    expect(h.loop.stats().carrier).toBe("webtransport");
    h.last().on.close(1006, "gone");
    expect(h.loop.stats().carrier).toBeNull();
  });

  it("window 2: queued transactions apply in one callback, each acked in order", () => {
    const h = streaming(2);
    const t = h.last();
    t.on.message(tx(1));
    t.on.message(tx(2));
    h.clock.frame();
    expect(h.core.calls.filter((c) => c.startsWith("apply"))).toEqual([
      "apply 2",
    ]);
    expect(t.acks()).toEqual([
      "received 1",
      "received 2",
      "applied 1",
      "applied 2",
      "submitted 1",
      "submitted 2",
    ]);
    expect(h.core.calls).not.toContain("rebuild 2");
  });

  it("window 2: a transaction arriving while one fetches folds into it in place", async () => {
    const h = streaming(2, WAIT);
    const t = h.last();
    t.on.message(tx(1, ["aa"]));
    h.clock.frame(); // takes seq 1, issues the GET
    expect(t.gets.map((g) => g.path)).toEqual(["/resources/sha256/aa"]);
    t.on.message(tx(2, ["aa", "bb"], false));
    h.clock.frame();
    t.gets[0].resolve(200);
    await flush();
    h.clock.frame(); // polls aa, issues bb
    expect(t.gets.map((g) => g.path)).toEqual([
      "/resources/sha256/aa",
      "/resources/sha256/bb",
    ]);
    t.gets[1].resolve(200);
    await flush();
    h.clock.frame();
    expect(
      h.core.calls.filter((c) => /^(apply|stage|provide)/.test(c)),
    ).toEqual(["stage aa", "stage bb", "provide", "provide", "apply 2"]);
    expect(t.acks().slice(2)).toEqual([
      "applied 1",
      "applied 2",
      "submitted 1",
      "submitted 2",
    ]);
  });

  it("window 1 (the host's grant): a superseded transaction rebuilds for the newest", () => {
    const h = streaming(1);
    const t = h.last();
    t.on.message(tx(1));
    t.on.message(tx(2, [], false));
    h.clock.frame();
    expect(h.core.calls.filter((c) => /^(apply|rebuild)/.test(c))).toEqual([
      "rebuild 2",
      "apply 2",
    ]);
    expect(t.acks()).toEqual([
      "received 1",
      "received 2",
      "applied 2",
      "submitted 2",
    ]);
  });

  it("the end record: drains, closes first (1000), then reports ended", () => {
    const h = streaming();
    const t = h.last();
    t.on.message(tx(1));
    t.on.message(msg({ kind: "end" }));
    h.clock.frame(); // applies seq 1 and starts draining
    expect(t.closed).toEqual({ code: 1000, reason: "end seen" });
    t.on.close(1000, "");
    h.clock.frame();
    expect(h.statuses.at(-1)).toEqual({ kind: "ended" });
    expect(h.loop.state).toBe("ended");
    expect(h.clock.pendingFrames()).toBe(0);
  });

  it("re-hellos on consecutive presentation closes without backoff or status regression", () => {
    const h = streaming();
    h.last().on.message(tx(1));
    h.clock.frame();
    const streamingStatuses = h.statuses.slice();
    expect(streamingStatuses.at(-1)).toEqual({
      kind: "streaming",
      firstFrame: true,
    });

    h.last().on.close(4000, "presentation");
    expect(h.transports).toHaveLength(2);
    expect(h.core.calls.filter((call) => call.startsWith("reset"))).toEqual([
      "reset true",
    ]);
    // The replacement can itself close before receiving a session.
    h.last().on.open();
    h.last().on.close(4000, "presentation");
    expect(h.transports).toHaveLength(3);
    expect(h.clock.t).toBe(16.7);
    const last = h.last();
    last.on.open();
    last.on.message(session());
    expect(h.statuses).toEqual(streamingStatuses);
    last.on.message(tx(1));
    h.clock.frame();
    expect(h.statuses.slice(streamingStatuses.length)).toEqual([
      { kind: "streaming", firstFrame: true },
    ]);
    expect(last.acks()).toContain("submitted 1");
    expect(last.gets).toHaveLength(0);

    last.on.close(4000, "another reason");
    h.clock.frame();
    expect(h.statuses.at(-1)).toEqual({
      kind: "reconnecting",
      attempt: 1,
      inMs: RECONNECT_BACKOFF_MS[0],
    });
  });

  it("warm-resets before opening a presentation replacement even without a session", () => {
    const h = harness();
    h.loop.connect();
    h.last().on.close(4000, "presentation");
    expect(h.transports).toHaveLength(2);
    expect(h.core.calls.slice(-3)).toEqual(["begin", "reset true", "begin"]);
    h.last().on.open();
    h.last().on.message(session());
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(h.core.calls.at(-1)).toBe("draw 1");
  });

  it("waits for the first replacement transaction when a program finishes linking", () => {
    const onPresentation = vi.fn();
    const h = streaming(2, { onPresentation });
    h.last().on.message(tx(1));
    h.clock.frame();
    h.core.calls.length = 0;

    h.last().on.close(4000, "presentation");
    h.last().on.open();
    h.last().on.message(
      msg({
        kind: "session",
        meta: {
          session_id: "replacement",
          viewport: { presentation_size: [800, 450] },
        },
      }),
    );
    h.core.settles = [true];
    h.clock.frame();
    expect(h.core.calls).toEqual(["reset true", "begin"]);
    expect(onPresentation).not.toHaveBeenCalled();

    h.last().on.message(tx(1));
    h.clock.frame();
    expect(h.core.calls.at(-1)).toBe("draw 1");
    expect(onPresentation).toHaveBeenCalledExactlyOnceWith(
      [800, 450],
      "replacement",
    );
  });

  it("a host error text is failed host-error with its reason and detail", () => {
    const h = streaming();
    h.last().on.message(
      JSON.stringify({
        type: "error",
        reason: "window-overrun",
        detail: "too far",
      }),
    );
    expect(h.statuses.at(-1)).toEqual({
      kind: "failed",
      reason: "host-error",
      detail: "window-overrun: too far",
    });
    expect(h.last().closed?.code).toBe(1000);
  });

  it("offers canvas2d in the hello and to the core only when the descriptor does", () => {
    for (const offered of [undefined, 1, 2, 3] as const) {
      const h = harness(
        2,
        {},
        undefined,
        offered ? { ...ENDPOINT, canvas2d: offered } : ENDPOINT,
      );
      h.loop.connect();
      h.last().on.open();
      expect(h.last().sent[0]?.canvas2d).toBe(offered);
      expect(h.core.canvas2dOffers).toEqual([offered]);
    }
  });

  it("canvas2d-required (text or close 1008) is its own failure reason, not retried", () => {
    const a = streaming();
    a.last().on.message(
      JSON.stringify({
        type: "error",
        reason: "canvas2d-required",
        detail: "offer it",
      }),
    );
    expect(a.statuses.at(-1)).toEqual({
      kind: "failed",
      reason: "canvas2d-required",
      detail: "canvas2d-required: offer it",
    });
    const b = harness();
    b.loop.connect();
    b.last().on.open();
    b.last().on.close(1008, "canvas2d-required");
    b.clock.frame();
    expect(b.statuses.at(-1)).toEqual({
      kind: "failed",
      reason: "canvas2d-required",
      detail: "canvas2d-required: the host closed with 1008",
    });
  });

  it("unauthorized (text or close 1008) is live-connect-failed with detail unauthorized", () => {
    const a = harness();
    a.loop.connect();
    a.last().on.open();
    a.last().on.message(
      JSON.stringify({ type: "error", reason: "unauthorized", detail: "x" }),
    );
    expect(a.statuses.at(-1)).toEqual({
      kind: "failed",
      reason: "live-connect-failed",
      detail: "unauthorized",
    });
    const b = harness();
    b.loop.connect();
    b.last().on.open();
    b.last().on.close(1008, "unauthorized");
    b.clock.frame();
    expect(b.statuses.at(-1)).toEqual({
      kind: "failed",
      reason: "live-connect-failed",
      detail: "unauthorized",
    });
    // A refreshed descriptor and connect() start over.
    b.loop.setEndpoint({
      url: "ws://h/x",
      resourceBase: "",
      token: null,
      protocol: 24,
    });
    b.loop.connect();
    expect(b.transports).toHaveLength(2);
    expect(b.statuses.at(-1)).toEqual({ kind: "connecting" });
  });

  it("a first connection that never opens is live-connect-failed", () => {
    const h = harness();
    h.loop.connect();
    h.last().on.close(1006, "");
    h.clock.frame();
    expect(h.statuses.at(-1)).toMatchObject({
      kind: "failed",
      reason: "live-connect-failed",
    });
  });

  it("an 11 s freeze while connecting does not fail a connection that then opens", () => {
    const h = harness();
    h.loop.connect();
    // The frame callback runs before the queued open event.
    h.clock.frame(11000);
    h.last().on.open();
    h.last().on.message(session());
    expect(h.statuses.at(-1)).toEqual({ kind: "streaming", firstFrame: false });
    expect(h.transports).toHaveLength(1);
  });

  it("a connection that never opens fails once 10 s of callbacks have run", () => {
    const h = harness();
    h.loop.connect();
    for (let i = 0; i < 625; i++) h.clock.frame(16);
    expect(h.statuses.at(-1)).toEqual({ kind: "connecting" });
    h.clock.frame(16);
    expect(h.statuses.at(-1)).toEqual({
      kind: "failed",
      reason: "live-connect-failed",
      detail: "no open connection (not open in time)",
    });
  });

  it("callbacks 60 s apart count 1 s each toward the connect timeout", () => {
    const h = harness();
    h.loop.connect();
    for (let i = 0; i < 10; i++) h.clock.frame(60000);
    expect(h.statuses.at(-1)).toEqual({ kind: "connecting" });
    h.clock.frame(60000);
    expect(h.statuses.at(-1)).toMatchObject({
      kind: "failed",
      reason: "live-connect-failed",
    });
  });

  it("a close during a freeze fails in the next callback", () => {
    const h = harness();
    h.loop.connect();
    h.clock.advance(11000);
    h.last().on.close(1006, "");
    h.clock.frame();
    expect(h.statuses.at(-1)).toMatchObject({
      kind: "failed",
      reason: "live-connect-failed",
    });
  });

  it("a scheduled reconnect starts its connect total from zero", () => {
    const h = streaming();
    h.last().on.close(1006, "");
    h.clock.frame();
    h.clock.advance(RECONNECT_BACKOFF_MS[0]);
    expect(h.transports).toHaveLength(2);
    // Two attempts of 8 s each: more than 10 s together, less each.
    for (let i = 0; i < 500; i++) h.clock.frame(16);
    h.last().on.close(1006, "");
    h.clock.frame(16);
    h.clock.advance(RECONNECT_BACKOFF_MS[1]);
    expect(h.transports).toHaveLength(3);
    for (let i = 0; i < 500; i++) h.clock.frame(16);
    expect(h.loop.state).toBe("connecting");
    // Still the third attempt; it fails on its own total and backs off again.
    for (let i = 0; i < 126; i++) h.clock.frame(16);
    expect(h.statuses.at(-1)).toMatchObject({
      kind: "reconnecting",
      attempt: 3,
    });
  });

  it("1002/1008/1009 closes are host-error, never retried", () => {
    for (const code of [1002, 1008, 1009]) {
      const h = streaming();
      h.last().on.message(tx(1));
      h.clock.frame();
      h.last().on.close(code, "why");
      h.clock.frame();
      expect(h.statuses.at(-1)).toMatchObject({
        kind: "failed",
        reason: "host-error",
      });
      expect(h.transports).toHaveLength(1);
    }
  });

  it("loss reconnects as a fresh session after 1, 2, 4, 8 s, then every 10 s", () => {
    const h = streaming();
    h.last().on.message(tx(1));
    h.clock.frame();
    h.last().on.close(1006, "");
    h.clock.frame();
    expect(h.core.calls).toContain("reset true");
    const delays: number[] = [];
    for (let i = 0; i < 6; i++) {
      const s = h.statuses.at(-1);
      expect(s).toMatchObject({ kind: "reconnecting", attempt: i + 1 });
      delays.push((s as { inMs: number }).inMs);
      const before = h.transports.length;
      h.clock.advance(delays[i] - 1);
      expect(h.transports).toHaveLength(before);
      h.clock.advance(1);
      expect(h.transports).toHaveLength(before + 1);
      // The attempt does not open.
      h.last().on.close(1006, "");
      h.clock.frame();
    }
    expect(delays).toEqual([1000, 2000, 4000, 8000, 10000, 10000]);
    expect([...RECONNECT_BACKOFF_MS]).toEqual([1000, 2000, 4000, 8000, 10000]);
    // An attempt that opens and draws resets the backoff.
    h.clock.advance(10000);
    const t = h.last();
    t.on.open();
    t.on.message(session());
    expect(h.statuses.at(-1)).toEqual({ kind: "streaming", firstFrame: false });
    t.on.message(tx(5, [], true));
    h.clock.frame();
    expect(h.statuses.at(-1)).toEqual({ kind: "streaming", firstFrame: true });
    t.on.close(1006, "");
    h.clock.frame();
    expect(h.statuses.at(-1)).toEqual({
      kind: "reconnecting",
      attempt: 1,
      inMs: 1000,
    });
  });

  it("sends each ack as the JSON.stringify text of its object, keys in wire order", () => {
    const h = streaming();
    const t = h.last();
    h.clock.step = 0.37;
    t.on.message(tx(1));
    t.on.message(tx(2));
    h.clock.frame();
    t.on.message(tx(3));
    h.clock.frame();
    const acks = t.texts.filter((x) => x.startsWith('{"type":"ack"'));
    expect(acks).toHaveLength(9);
    for (const text of acks) {
      const m = JSON.parse(text);
      expect(text).toBe(
        JSON.stringify({
          type: "ack",
          stream_id: "st",
          seq: m.seq,
          stage: m.stage,
          t_us: m.t_us,
        }),
      );
      expect(Number.isInteger(m.t_us)).toBe(true);
    }
  });

  it("discards a skipped patch's echo and rebuilds for the full after one coding resync", () => {
    const h = streaming();
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    t.on.message(msg({ kind: "coding-resync", seq: 2, error: "coding: base" }));
    expect(h.core.calls).toContain("transport_skip");
    expect(t.sent.at(-1)).toEqual({
      type: "resync",
      stream_id: "st",
      seq: 2,
      reason: "coding",
    });
    t.on.message(msg({ kind: "input_echo" }));
    t.on.message(msg({ kind: "held", coding: true }));
    expect(h.core.calls.filter((c) => c === "transport_skip")).toHaveLength(2);
    expect(t.sent.filter((m) => m.type === "resync")).toHaveLength(1);
    t.on.message(msg({ kind: "input_echo" }));
    t.on.message(tx(4, [], true));
    h.clock.frame();
    expect(h.core.calls.slice(-3)).toEqual(["rebuild 4", "apply 4", "draw 4"]);
  });

  it("a GET refused for authorization (401) is fatal resource-unavailable", async () => {
    const h = streaming();
    const t = h.last();
    t.on.message(tx(1, ["aa"]));
    h.clock.frame();
    t.gets[0].resolve(401);
    await flush();
    h.clock.frame();
    expect(h.statuses.at(-1)).toMatchObject({
      kind: "failed",
      reason: "resource-unavailable",
    });
  });

  it("up to four GETs go out at once; completions in any order provide in wasm's order", async () => {
    const h = streaming(2, WAIT);
    const t = h.last();
    const need = ["a1", "a2", "a3", "a4", "a5"];
    t.on.message(tx(1, need));
    h.clock.frame();
    expect(t.gets.map((g) => g.path.split("/").at(-1))).toEqual(
      need.slice(0, 4),
    );
    for (const i of [3, 0, 2]) t.gets[i].resolve(200);
    await flush();
    h.clock.frame(); // a5 goes out
    expect(t.gets).toHaveLength(5);
    expect(h.core.calls).not.toContain("apply 1");
    t.gets[4].resolve(200);
    t.gets[1].resolve(200);
    await flush();
    h.clock.frame();
    expect(
      h.core.calls.filter((c) => /^(apply|stage|provide)/.test(c)),
    ).toEqual([
      "stage a4",
      "stage a1",
      "stage a3",
      "stage a5",
      "stage a2",
      "provide",
      "provide",
      "provide",
      "provide",
      "provide",
      "apply 1",
    ]);
  });

  it("a fatal GET (403) aborts the others in flight and fails for its transaction", async () => {
    const h = streaming();
    const t = h.last();
    t.on.message(tx(1, ["b1", "b2", "b3"]));
    h.clock.frame();
    t.gets[1].resolve(403);
    await flush();
    expect([t.gets[0].aborted, t.gets[2].aborted]).toEqual([true, true]);
    h.clock.frame();
    expect(h.statuses.at(-1)).toMatchObject({
      kind: "failed",
      reason: "resource-unavailable",
    });
  });

  it("a context loss holds the loop, and the restore redraws in place", () => {
    const h = streaming();
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    h.loop.contextLost();
    t.on.message(tx(2, [], false));
    h.clock.frame();
    expect(h.core.calls).not.toContain("apply 2");
    expect(t.acks()).toEqual([
      "received 1",
      "applied 1",
      "submitted 1",
      "received 2",
    ]);
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.core.calls.at(-1)).toBe("redraw 1");
    h.clock.frame();
    expect(h.core.calls.at(-1)).toBe("draw 2");
  });

  it("sends a lost draw's submitted once, after the restore, then tells the core", () => {
    const h = streaming(1, { creditStage: "submitted", rigid3d: 3 });
    const { calls } = Object.assign(h.core, {
      draw: () => {
        throw new DrawLost();
      },
      rigid3dSubmitted: () => calls.push(...h.last().acks().slice(2)),
    });
    h.last().on.message(tx(1));
    for (let i = 0; i < 3; i++) h.clock.frame();
    expect(h.last().acks()).toEqual(["received 1", "applied 1"]);
    expect(h.loop.stats().draws).toBe(0);
    h.loop.contextRestored();
    for (let i = 0; i < 3; i++) h.clock.frame();
    expect(calls.slice(-2)).toEqual(["redraw 1", "submitted 1"]);
  });

  it("drains release work on idle frames until empty and rearms after a draw", () => {
    const h = streaming();
    h.core.releaseStepResults = [2, 1, 0, 0];
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(h.core.releaseStepCalls).toEqual([]);
    for (let i = 0; i < 3; i++) h.clock.frame();
    expect(h.core.releaseStepCalls).toEqual([262144, 262144, 262144]);
    h.clock.frame();
    expect(h.core.releaseStepCalls).toHaveLength(3);
    h.last().on.message(tx(2, [], false));
    h.clock.frame();
    expect(h.core.releaseStepCalls).toHaveLength(3);
    h.clock.frame();
    expect(h.core.releaseStepCalls).toHaveLength(4);
  });

  it("does not drain release work during context loss or in a file session", () => {
    const h = streaming();
    h.core.releaseStepResults = [2, 0];
    h.last().on.message(tx(1));
    h.clock.frame();
    h.loop.contextLost();
    h.clock.frame();
    expect(h.core.releaseStepCalls).toEqual([]);
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.core.releaseStepCalls).toEqual([]);
    h.clock.frame();
    expect(h.core.releaseStepCalls).toEqual([262144]);
    const file = harness();
    file.loop.connect();
    file.last().on.open();
    file.last().on.message(session(2, "none"));
    file.last().on.message(tx(1));
    file.clock.frame();
    file.clock.frame();
    file.clock.frame();
    expect(file.core.releaseStepCalls).toEqual([]);
  });

  it("re-fetches released HTTP pixels after context restore", async () => {
    const h = streaming();
    const t = h.last();
    expect(h.core.setReleaseUploadedCalls).toEqual([true]);
    h.core.releaseOnDraw = ["aa"];
    t.on.message(tx(1));
    h.clock.frame();
    expect(h.core.missing).toEqual(["aa"]);
    h.loop.contextLost();
    h.loop.contextRestored();
    h.clock.frame();
    expect(t.gets).toHaveLength(1);
    expect(t.gets[0].path).toContain("aa");
    t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("take aa");
    expect(h.core.calls.at(-1)).toBe("redraw 1");
  });

  it.each([
    { code: 4000, restoreBeforeSession: false },
    { code: 1006, restoreBeforeSession: false },
    { code: 4000, restoreBeforeSession: true },
  ])("restores pixels before the first apply (close $code, restore before session $restoreBeforeSession)", async ({
    code,
    restoreBeforeSession,
  }) => {
    const h = streaming(2, WAIT);
    h.core.releaseOnDraw = ["aa"];
    h.last().on.message(tx(1));
    h.clock.frame();
    h.loop.contextLost();
    h.last().on.close(code, code === 4000 ? "presentation" : "");
    if (code === 1006) {
      h.clock.frame();
      h.clock.advance(RECONNECT_BACKOFF_MS[0]);
    }
    const replacement = h.last();
    replacement.on.open();
    if (restoreBeforeSession) h.loop.contextRestored();
    h.clock.frame();
    expect(replacement.gets).toHaveLength(0);
    expect(h.statuses.at(-1)?.kind).not.toBe("failed");
    expect(h.core.calls).toContain("reset true");

    replacement.on.message(session());
    // A session adopted after the loss starts with fresh residency and names
    // the missing hash in its first transaction.
    replacement.on.message(tx(2, restoreBeforeSession ? ["aa"] : [], true));
    if (!restoreBeforeSession) h.loop.contextRestored();
    h.clock.frame();
    expect(replacement.gets).toHaveLength(1);
    expect(replacement.gets[0].path).toContain("aa");
    expect(h.core.calls).not.toContain("apply 2");
    replacement.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    h.clock.frame();

    expect(h.core.calls).not.toContain("redraw 2");
    expect(h.core.calls.slice(-3)).toEqual([
      restoreBeforeSession ? "provide" : "take aa",
      "apply 2",
      "draw 2",
    ]);
  });

  it("re-lowers when released HTTP pixels are unavailable during restore", async () => {
    const h = streaming();
    const t = h.last();
    h.core.releaseOnDraw = ["aa"];
    t.on.message(tx(1));
    h.clock.frame();
    h.loop.contextLost();
    h.loop.contextRestored();
    h.clock.frame();
    expect(t.gets).toHaveLength(1);
    t.gets[0].resolve(404);
    await flush();
    h.clock.frame();
    expect(h.core.calls.slice(-3)).toEqual([
      "restore-unavailable aa",
      "revisit 1",
      "redraw 1",
    ]);
  });

  it("keeps pixels for a session without HTTP fetch", () => {
    const h = harness();
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session(2, "none"));
    h.core.releaseOnDraw = ["aa"];
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(h.core.setReleaseUploadedCalls).toEqual([false]);
    expect(h.core.missing).toEqual([]);
  });

  it("dispose is idempotent and silences the old connection", () => {
    const h = streaming();
    const t = h.last();
    t.on.message(tx(1, ["aa"]));
    h.clock.frame();
    const n = h.statuses.length;
    h.loop.dispose();
    h.loop.dispose();
    expect(t.closes).toBe(1);
    expect(t.closed).toEqual({ code: 1000, reason: "dispose" });
    expect(t.gets[0].aborted).toBe(true);
    expect(h.clock.pendingFrames()).toBe(0);
    t.on.message(tx(2));
    t.on.close(1006, "");
    h.loop.connect();
    expect(h.statuses).toHaveLength(n);
    expect(h.transports).toHaveLength(1);
    expect(h.loop.state).toBe("disposed");
  });
  it("PH3 defaults: credit stage applied, apply on message", () => {
    const h = streaming(2, {});
    const t = h.last();
    expect(t.sent[0]).toMatchObject({ credit_stage: "applied" });
    t.on.message(tx(1));
    h.clock.frame();
    t.on.message(tx(2, [], false));
    // Applied (acked) in onmessage; the applier runs before the frame's draw.
    expect(t.acks().at(-1)).toBe("applied 2");
    expect(h.core.calls).not.toContain("apply 2");
    h.clock.frame();
    expect(h.core.calls.slice(-2)).toEqual(["apply 2", "draw 2"]);
  });

  it("PH3 credit stage applied: the hello asks it", () => {
    const h = streaming(2, { creditStage: "applied" });
    expect(h.last().sent[0]).toMatchObject({
      credit_stage: "applied",
      credit_window: 2,
    });
  });

  it("PH3 apply on message: applies in onmessage once frames run, runs the applier and draws once at the frame", () => {
    const h = streaming(2, { applyOn: "message", creditStage: "applied" });
    const t = h.last();
    t.on.message(tx(1));
    // No frame callback yet on this loop: the first transaction waits for one.
    expect(h.core.calls).not.toContain("apply 1");
    h.clock.frame();
    expect(t.acks()).toEqual(["received 1", "applied 1", "submitted 1"]);
    const prepares = h.core.prepareApplies;
    t.on.message(tx(2, [], false));
    t.on.message(tx(3, [], false));
    expect(h.core.calls.filter((c) => /^(apply|draw)/.test(c))).toEqual([
      "apply 1",
      "draw 1",
    ]);
    expect(t.acks().slice(3)).toEqual([
      "received 2",
      "applied 2",
      "received 3",
      "applied 3",
    ]);
    h.clock.frame();
    // Two transactions between frame callbacks: one run of the applier (and of its glue).
    expect(h.core.calls.filter((c) => /^(apply|draw)/.test(c))).toEqual([
      "apply 1",
      "draw 1",
      "apply 3",
      "draw 3",
    ]);
    expect(h.core.prepareApplies).toBe(prepares + 1);
    expect(t.acks().slice(7)).toEqual(["submitted 2", "submitted 3"]);
    expect(h.loop.stats().applied).toBe(3);
    // A frame with nothing applied draws nothing.
    h.clock.frame();
    expect(h.core.calls.at(-1)).toBe("draw 3");
  });

  it("PH3 apply on message: no frame callback for the gap (a hidden page) holds the apply", () => {
    const h = streaming(2, { applyOn: "message", creditStage: "applied" });
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    h.clock.t += MESSAGE_APPLY_MAX_FRAME_GAP_MS + 1;
    t.on.message(tx(2, [], false));
    expect(h.core.calls).not.toContain("apply 2");
    expect(t.acks().at(-1)).toBe("received 2");
    h.clock.frame();
    expect(t.acks().slice(-2)).toEqual(["applied 2", "submitted 2"]);
  });

  it("PH3 apply on message: a transaction with payloads fetches at once and applies at a frame", async () => {
    const h = streaming(2, { applyOn: "message", resourceHoldMs: Infinity });
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    t.on.message(tx(2, ["aa"], false));
    expect(t.gets.map((g) => g.path)).toEqual(["/resources/sha256/aa"]);
    expect(h.core.calls).not.toContain("apply 2");
    t.on.message(tx(3, [], false)); // folds into the pending one
    expect(h.core.calls).not.toContain("apply 3");
    t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls.filter((c) => /^(apply|draw)/.test(c))).toEqual([
      "apply 1",
      "draw 1",
      "apply 3",
      "draw 3",
    ]);
    expect(t.acks().slice(-4)).toEqual([
      "applied 2",
      "applied 3",
      "submitted 2",
      "submitted 3",
    ]);
  });

  it("PH3 apply on message: a context loss holds applies; the restore redraw acks the undrawn", () => {
    const h = streaming(2, { applyOn: "message", creditStage: "applied" });
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    t.on.message(tx(2, [], false));
    h.loop.contextLost();
    t.on.message(tx(3, [], false));
    expect(h.core.calls).not.toContain("apply 3");
    h.clock.frame();
    // Nothing runs while lost; 3, accepted meanwhile, is in the core's prepared state, so the
    // due run waits for it: the restore redraws the last run's state.
    expect(h.core.calls).not.toContain("apply 2");
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.core.calls.slice(-2)).toEqual(["draw 1", "redraw 2"]);
    expect(t.acks().filter((a) => a.startsWith("submitted"))).toEqual([
      "submitted 1",
    ]);
    h.clock.frame();
    expect(h.core.calls.slice(-2)).toEqual(["apply 3", "draw 3"]);
    expect(t.acks().filter((a) => a.startsWith("submitted"))).toEqual([
      "submitted 1",
      "submitted 2",
      "submitted 3",
    ]);
  });

  it("J1: a callback that only draws a transaction applied in onmessage settles no particles (one apply per frame)", () => {
    const h = streaming(2, { applyOn: "message", creditStage: "applied" });
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    // Its payload is already staged: the run goes in onmessage, leaving 2 applied and undrawn.
    h.core.staged.add("aa");
    t.on.message(tx(2, ["aa"], false));
    expect(h.core.calls).toContain("apply 2");
    h.core.logPolls = true;
    h.core.particleSettles = [true];
    h.core.calls.length = 0;
    h.clock.frame();
    expect(h.core.calls).toEqual(["poll-programs", "draw 2"]);
    // The next idle callback settles.
    h.core.calls.length = 0;
    h.clock.frame();
    expect(h.core.calls).toEqual([
      "poll-programs",
      "settle-particles 2",
      "draw 2",
    ]);
  });

  it("PH3 apply on message: past the undrawn cap, arrivals wait for the frame callback", () => {
    const h = streaming(2, { applyOn: "message", creditStage: "applied" });
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    const n = MESSAGE_APPLY_MAX_UNDRAWN;
    for (let s = 2; s < 2 + n + 2; s++) t.on.message(tx(s, [], false));
    const applies = () => h.core.calls.filter((c) => c.startsWith("apply"));
    // The first `n` apply at once (the applier waits for the frame); the rest wait, unacked
    // `applied` (no credit), for the frame.
    expect(applies()).toHaveLength(1);
    expect(t.acks().filter((a) => a.startsWith("applied"))).toHaveLength(1 + n);
    h.clock.frame();
    // The frame applies the newest waiting one (the older ones fold into it): one run, one draw.
    expect(applies()).toEqual(["apply 1", `apply ${1 + n + 2}`]);
    expect(h.core.calls.at(-1)).toBe(`draw ${1 + n + 2}`);
    expect(t.acks().filter((a) => a.startsWith("submitted"))).toHaveLength(
      1 + n + 2,
    );
  });

  it("applied transactions a hidden page leaves undrawn run with the next arrivals at the frame", () => {
    const h = streaming(2, { applyOn: "message", creditStage: "applied" });
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    t.on.message(tx(2, [], false));
    expect(t.acks().at(-1)).toBe("applied 2");
    // The page hides: no frame callback, so the next arrival gets no credit.
    h.clock.t += MESSAGE_APPLY_MAX_FRAME_GAP_MS + 1;
    t.on.message(tx(3, [], false));
    expect(t.acks().at(-1)).toBe("received 3");
    expect(h.core.calls).not.toContain("apply 2");
    h.clock.frame();
    expect(h.core.calls.filter((c) => /^(apply|draw)/.test(c))).toEqual([
      "apply 1",
      "draw 1",
      "apply 3",
      "draw 3",
    ]);
    expect(t.acks().slice(-3)).toEqual([
      "applied 3",
      "submitted 2",
      "submitted 3",
    ]);
  });

  it("an applied transaction waits, undrawn, with a later one holding for its payloads", async () => {
    const h = streaming(2, { applyOn: "message", resourceHoldMs: Infinity });
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    t.on.message(tx(2, [], false));
    t.on.message(tx(3, ["aa"], false));
    expect(t.acks().filter((a) => a.startsWith("applied"))).toEqual([
      "applied 1",
      "applied 2",
    ]);
    // The core's prepared state holds 2 and 3: nothing runs or draws until 3's payload is in.
    h.clock.frame();
    expect(h.core.calls.filter((c) => /^(apply|draw)/.test(c))).toEqual([
      "apply 1",
      "draw 1",
    ]);
    expect(t.acks()).not.toContain("submitted 2");
    t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    const runs = h.core.calls.filter((c) => /^(apply|draw)/.test(c));
    expect(runs).toEqual(["apply 1", "draw 1", "apply 3", "draw 3"]);
    expect(t.acks().slice(-3)).toEqual([
      "applied 3",
      "submitted 2",
      "submitted 3",
    ]);
  });

  it("a deferred payload arriving while a run is due goes in with that run (no revisit)", async () => {
    const h = streaming(2, { applyOn: "message", resourceHoldMs: 0 });
    const t = h.last();
    t.on.message(tx(1, ["aa"]));
    h.clock.frame();
    // The hold is 0: 1 applied without "aa", which stays deferred and in flight.
    expect(h.core.calls).toContain("defer aa");
    t.on.message(tx(2, [], false));
    expect(t.acks().at(-1)).toBe("applied 2");
    t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).not.toContain("revisit 2");
    expect(h.core.calls.slice(-2)).toEqual(["apply 2", "draw 2"]);
  });

  it("a transaction queued during a context loss, naming an uncached payload, is fetched before the due run", async () => {
    const h = streaming(2, {
      applyOn: "message",
      creditStage: "applied",
      resourceHoldMs: Infinity,
    });
    h.core.enforceProvided = true;
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    t.on.message(tx(2, [], false));
    expect(t.acks().at(-1)).toBe("applied 2");
    h.loop.contextLost();
    t.on.message(tx(3, ["aa"], false));
    h.clock.frame();
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.loop.state).toBe("streaming");
    // The restore redraws the last run's state; nothing runs before 3's payload is in.
    expect(h.core.calls).not.toContain("apply 2");
    expect(t.acks()).not.toContain("submitted 2");
    // The next callback takes 3: its fetch starts, and nothing runs or draws without it.
    h.clock.frame();
    expect(h.loop.state).toBe("streaming");
    expect(h.core.calls).not.toContain("apply 2");
    expect(t.gets.map((g) => g.path)).toEqual(["/resources/sha256/aa"]);
    t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.loop.state).toBe("streaming");
    const runs = h.core.calls.filter((c) => /^(apply|draw)/.test(c));
    expect(runs).toEqual(["apply 1", "draw 1", "apply 3", "draw 3"]);
    expect(h.core.calls.indexOf("provide")).toBeLessThan(
      h.core.calls.indexOf("apply 3"),
    );
    expect(t.acks().slice(-3)).toEqual([
      "applied 3",
      "submitted 2",
      "submitted 3",
    ]);
  });

  it("a payload-free transaction queued during a context loss is taken before the due run", () => {
    const h = streaming(2, { applyOn: "message", creditStage: "applied" });
    h.core.enforceProvided = true;
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    t.on.message(tx(2, [], false));
    h.loop.contextLost();
    t.on.message(tx(3, [], false));
    h.clock.frame();
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.core.calls).not.toContain("apply 2");
    h.clock.frame();
    const runs = h.core.calls.filter((c) => /^(apply|draw|redraw)/.test(c));
    // The redraw shows the last run's state (labelled with the newest applied seq).
    expect(runs).toEqual([
      "apply 1",
      "draw 1",
      "redraw 2",
      "apply 3",
      "draw 3",
    ]);
    expect(t.acks().filter((a) => a.startsWith("submitted"))).toEqual([
      "submitted 1",
      "submitted 2",
      "submitted 3",
    ]);
  });

  it("PH3: the acks of one apply, and of one draw, share their t_us (a fold is one instant)", () => {
    const h = streaming(2);
    const t = h.last();
    h.clock.step = 0.3;
    t.on.message(tx(1));
    t.on.message(tx(2, [], false));
    h.clock.frame();
    const at = (stage: string) =>
      t.sent
        .filter((m) => m.type === "ack" && m.stage === stage)
        .map((m) => m.t_us);
    expect(at("applied")).toHaveLength(2);
    expect(new Set(at("applied")).size).toBe(1);
    expect(new Set(at("submitted")).size).toBe(1);
    expect(new Set(at("received")).size).toBe(2);
  });
});

describe("rolling damage diagnostics", () => {
  it("counts successful draws and reports medians over the last second", () => {
    const h = streaming();
    const d = { mode: 1, us: 200, permille: 1000, regions: 1 };
    Object.assign(h.core, { damageStats: () => d });
    expect(h.loop.stats()).toMatchObject({
      damageModeCounts: [0, 0, 0, 0],
      damageUsP50: null,
    });
    for (let seq = 1; seq <= 3; seq++) {
      d.mode = seq;
      d.us = [200, 40, 0][seq - 1];
      d.permille = [1000, 256, 0][seq - 1];
      d.regions = [1, 8, 0][seq - 1];
      h.last().on.message(tx(seq));
      h.clock.frame();
    }
    expect(h.loop.stats()).toMatchObject({
      damageModeCounts: [0, 1, 1, 1],
      damageUsP50: 40,
      damagePermilleP50: 256,
      damageRegionsP50: 1,
    });
    h.clock.t += 1001;
    expect(h.loop.stats()).toMatchObject({
      damageModeCounts: [0, 0, 0, 0],
      damageUsP50: null,
      damagePermilleP50: null,
      damageRegionsP50: null,
    });
    h.loop.dispose();
  });

  it("counts full reasons over the window and keeps the newest frames in order", () => {
    const h = streaming();
    const d = {
      mode: 1,
      us: 0,
      permille: 1000,
      regions: 1,
      reason: 0,
      drawCalls: 0,
      screenCopies: 0,
      surfacePasses: 0,
      triggerKind: 0,
      triggerId: 0,
      triggerDetail: 0,
    };
    Object.assign(h.core, { damageStats: () => d });
    expect(h.loop.stats()).toMatchObject({
      damageReasonCounts: {},
      damageFrames: [],
    });
    const plan: [mode: number, reason: number, permille: number][] = [
      [1, 1, 1000],
      [2, 0, 40],
      [1, 100, 1000],
      [1, 4, 1000],
      [3, 0, 0],
      [1, 100, 1000],
    ];
    const t0 = h.clock.t;
    plan.forEach(([mode, reason, permille], k) => {
      Object.assign(d, {
        mode,
        reason,
        permille,
        regions: mode === 2 ? 2 : mode === 1 ? 1 : 0,
        drawCalls: 10 + k,
        screenCopies: reason === 4 ? 3 : 0,
        surfacePasses: reason === 100 ? 2 : 0,
        // Surface passes name their first surface; a reader names its draw and item row.
        triggerKind: reason === 100 ? 1 : reason === 4 ? 3 : 0,
        triggerId: reason === 100 ? 70 + k : reason === 4 ? 5 : 0,
        triggerDetail: reason === 100 ? 2 : reason === 4 ? 9 : 0,
      });
      h.last().on.message(tx(k + 1));
      h.clock.frame();
    });
    const stats = h.loop.stats();
    expect(stats.damageModeCounts).toEqual([0, 4, 1, 1]);
    expect(stats.damageReasonCounts).toEqual({ 1: 1, 4: 1, 100: 2 });
    expect(stats.damageFrames?.map((f) => [f.mode, f.reason])).toEqual(
      plan.map(([mode, reason]) => [mode, reason]),
    );
    expect(stats.damageFrames?.[1]).toEqual({
      t: stats.damageFrames?.[1].t,
      mode: 2,
      reason: 0,
      permille: 40,
      regions: 2,
      drawCalls: 11,
      screenCopies: 0,
      surfacePasses: 0,
      trigger: [0, 0, 0],
    });
    expect(stats.damageFrames?.[3]).toMatchObject({
      screenCopies: 3,
      trigger: [3, 5, 9],
    });
    expect(stats.damageFrames?.map((f) => f.trigger)).toEqual([
      [0, 0, 0],
      [0, 0, 0],
      [1, 72, 2],
      [3, 5, 9],
      [0, 0, 0],
      [1, 75, 2],
    ]);
    expect(stats.damageFrames?.[5]).toMatchObject({ surfacePasses: 2 });
    const times = stats.damageFrames?.map((f) => f.t) ?? [];
    expect(times[0]).toBeGreaterThan(t0);
    expect(times).toEqual([...times].sort((a, b) => a - b));
    // The histogram follows the one-second window; the frames do not.
    h.clock.t += 1001;
    expect(h.loop.stats()).toMatchObject({ damageReasonCounts: {} });
    expect(h.loop.stats().damageFrames).toHaveLength(plan.length);
    h.loop.dispose();
  });

  it("samples a draw before its present observer runs, at the present's time", () => {
    const seen: { tMs: number; last: number | undefined; n: number }[] = [];
    let h: ReturnType<typeof streaming> | undefined;
    h = streaming(2, {
      creditStage: "submitted",
      applyOn: "frame",
      pacingObserver: {
        onPresent({ tMs }) {
          const frames = h?.loop.stats().damageFrames ?? [];
          seen.push({ tMs, last: frames.at(-1)?.t, n: frames.length });
          // A slow observer must not move the draw's sample.
          if (h) h.clock.t += 5;
        },
      },
    });
    Object.assign(h.core, {
      damageStats: () => ({ mode: 1, us: 0, permille: 1000, regions: 1 }),
    });
    for (let seq = 1; seq <= 3; seq++) {
      h.last().on.message(tx(seq));
      h.clock.frame();
    }
    expect(seen).toHaveLength(3);
    seen.forEach((s, i) => {
      expect(s.n).toBe(i + 1);
      expect(s.last).toBe(s.tMs);
    });
    expect(h.loop.stats().damageFrames?.map((f) => f.t)).toEqual(
      seen.map((s) => s.tMs),
    );
    h.loop.dispose();
  });

  it("wraps the frame list at 128 entries, oldest first", () => {
    const h = streaming();
    const d = {
      mode: 1,
      us: 0,
      permille: 1000,
      regions: 1,
      reason: 2,
      drawCalls: 0,
    };
    Object.assign(h.core, { damageStats: () => d });
    for (let seq = 1; seq <= 300; seq++) {
      d.drawCalls = seq;
      h.last().on.message(tx(seq));
      h.clock.frame(1);
    }
    const stats = h.loop.stats();
    const calls = stats.damageFrames?.map((f) => f.drawCalls);
    expect(calls).toHaveLength(128);
    expect(calls?.[0]).toBe(173);
    expect(calls?.[127]).toBe(300);
    expect(calls).toEqual(Array.from({ length: 128 }, (_, i) => 173 + i));
    // A core without the newer counters reports zeros.
    expect(stats.damageFrames?.[0]).toMatchObject({
      screenCopies: 0,
      surfacePasses: 0,
      trigger: [0, 0, 0],
    });
    expect(stats.damageReasonCounts).toEqual({ 2: 256 });
    h.loop.dispose();
  });

  it("keeps a bounded ring when more than 256 draws fit the window", () => {
    const h = streaming();
    Object.assign(h.core, {
      damageStats: () => ({ mode: 2, us: 5, permille: 25, regions: 4 }),
    });
    for (let seq = 1; seq <= 300; seq++) {
      h.last().on.message(tx(seq));
      h.clock.frame(1);
    }
    expect(h.loop.stats()).toMatchObject({
      damageModeCounts: [0, 0, 256, 0],
      damageUsP50: 5,
    });
    h.loop.dispose();
  });
});

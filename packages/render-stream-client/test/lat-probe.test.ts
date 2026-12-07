// @vitest-environment node
import { afterEach, describe, expect, it, vi } from "vitest";
import {
  LAT_TIME_FIELDS,
  LatProbe,
  type LatRows,
  latProbeEnabled,
} from "../src/lat-probe";
import { harness, session, tx } from "./fakes";

afterEach(() => {
  vi.unstubAllGlobals();
});

function stubFrameTiming() {
  const timing = {
    now: vi.fn(() => 1),
    timeOrigin: 123,
    mark: vi.fn(),
    clearMarks: vi.fn(),
  };
  vi.stubGlobal("performance", timing);
  return timing;
}

function gpuMock(results: number[]) {
  let next = 0;
  const ready = new Set<number>();
  const state = { ready, disjoint: false };
  const gl = {
    QUERY_RESULT_AVAILABLE: 1,
    QUERY_RESULT: 2,
    getExtension: () => ({ TIME_ELAPSED_EXT: 3, GPU_DISJOINT_EXT: 4 }),
    isContextLost: () => false,
    createQuery: () => ({ index: next++ }),
    beginQuery: vi.fn(),
    endQuery: vi.fn(),
    deleteQuery: vi.fn(),
    getParameter: () => state.disjoint,
    getQueryParameter: (query: { index: number }, field: number) =>
      field === 1 ? ready.has(query.index) : results[query.index],
  };
  return { gl, state };
}

describe("latency probe", () => {
  it("leaves methods and globals untouched with the gate off", () => {
    vi.stubGlobal("location", { search: "?latProbe=0" });
    expect(latProbeEnabled()).toBe(false);
    vi.stubGlobal("__latProbe", undefined);
    const h = harness();
    const receive = h.core.receive;
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session());
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(h.core.receive).toBe(receive);
    expect((globalThis as { __latProbe?: unknown }).__latProbe).toBeUndefined();
  });
  it("records folded seqs, event timestamps, rAF apply and clears rows", () => {
    vi.stubGlobal("location", { search: "?latProbe=1" });
    expect(latProbeEnabled()).toBe(true);
    let t = 100;
    const probe = new LatProbe(() => ++t);
    const mark = vi.fn();
    vi.stubGlobal("performance", {
      now: () => ++t,
      timeOrigin: 123,
      mark,
      clearMarks: vi.fn(),
    });
    const options = {
      latProbe: probe,
      applyOn: "frame" as const,
      creditStage: "submitted" as const,
    };
    const h = harness(2, options);
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session(), 90);
    h.last().on.message(tx(1), 91);
    h.last().on.message(tx(2), 92);
    h.clock.frame();
    const rows = probe.drain();
    expect(rows.messages).toHaveLength(3);
    expect(rows.messages[1]).toMatchObject({
      seq: 1,
      ev_ts: 91,
      applied_in_message: false,
      t_apply0: null,
      t_apply1: null,
    });
    expect(rows.messages[1]?.t_accept_end).toBeTypeOf("number");
    expect(rows.frames).toHaveLength(1);
    expect(rows.frames[0]).toMatchObject({
      frame: 1,
      seqs: [1, 2],
      gpu_ms: null,
      cover_ms: null,
    });
    for (const key of [
      "raf_ts",
      "t_frame_start",
      "t_apply0",
      "t_apply1",
      "t_before_draw1",
      "t_draw0",
      "t_draw1",
      "t_task_end",
    ] as const)
      expect(rows.frames[0]?.[key], key).toBeTypeOf("number");
    expect(mark.mock.calls).toEqual([["lat:f1:s"], ["lat:f1:e"]]);
    expect(probe.drain()).toEqual({ origin: 123, messages: [], frames: [] });
  });
  it("lists every absolute timestamp field for clock translation", () => {
    vi.stubGlobal("performance", { timeOrigin: 123, mark: vi.fn() });
    const p = new LatProbe(() => 1);
    p.beginMessage(new ArrayBuffer(1));
    p.beginFrame();
    const keys = new Set([
      ...Object.keys(p.message ?? {}),
      ...Object.keys(p.frame ?? {}),
    ]);
    const timestamps = [...keys].filter(
      (key) => key.startsWith("t_") || key.endsWith("_ts"),
    );
    expect([...LAT_TIME_FIELDS].sort()).toEqual(timestamps.sort());
  });
  it("installs page readers for the drain and probe status", () => {
    const page: {
      __latProbe?: () => LatRows;
      __latProbeInfo?: () => {
        messages: number;
        frames: number;
        gpu_timer: boolean;
      };
    } = {};
    vi.stubGlobal("window", page);
    vi.stubGlobal("__latProbe", undefined);
    vi.stubGlobal("__latProbeInfo", undefined);
    const p = new LatProbe(() => 1);
    p.beginMessage("abc", 0);
    p.endMessage();

    expect(page.__latProbeInfo?.()).toEqual({
      messages: 1,
      frames: 0,
      gpu_timer: false,
    });
    expect(page.__latProbe?.()).toMatchObject({
      origin: performance.timeOrigin,
      messages: [{ bytes: 3, ev_ts: 0 }],
      frames: [],
    });
    expect(p.drain()).toEqual({
      origin: performance.timeOrigin,
      messages: [],
      frames: [],
    });
  });
  it("bounds message storage and preserves receipt order", () => {
    const p = new LatProbe(() => 1);
    for (let seq = 0; seq < 8200; seq++) {
      p.beginMessage(new ArrayBuffer(1));
      p.accept(seq);
      p.endMessage();
    }
    const rows = p.drain().messages;
    expect(rows).toHaveLength(8192);
    expect(rows[0]?.seq).toBe(8);
    expect(rows[8191]?.seq).toBe(8199);
  });
  it("records message-path applies without inventing rAF apply timestamps", () => {
    let t = 0;
    const p = new LatProbe(() => ++t);
    p.beginMessage(new ArrayBuffer(2), 0);
    p.accept(7);
    p.applyStart();
    p.applyEnd();
    p.endMessage();
    const m = p.drain().messages[0];
    expect(m).toMatchObject({
      seq: 7,
      applied_in_message: true,
      t_apply0: 3,
      t_apply1: 4,
    });
  });
  it("polls GPU queries later, associates their frame, discards disjoint results", () => {
    const { gl, state } = gpuMock([2500000, 5000000, 7000000]);
    const p = new LatProbe(() => 1);
    p.bindGl(gl as unknown as WebGL2RenderingContext);
    p.beginFrame(1);
    p.gpuStart();
    p.gpuStart();
    p.gpuEnd();
    p.phases([0.1, 0.2, 0.3, 0.4, 5]);
    p.drawStart();
    p.drawEnd();
    p.endFrame();
    expect(gl.beginQuery).toHaveBeenCalledTimes(1);
    state.ready.add(0);
    p.beginFrame(2);
    p.gpuStart();
    p.gpuEnd();
    p.gpuStart();
    p.gpuEnd();
    p.drawStart();
    p.drawEnd();
    p.endFrame();
    state.ready.add(1);
    const { frames: rows } = p.drain();
    expect(rows).toHaveLength(1);
    expect(rows[0]).toMatchObject({
      cover_ms: 0.1,
      exec_prep_ms: 0.2,
      exec_issue_ms: 0.3,
      exec_blit_ms: 0.4,
      calls: 5,
      gpu_ms: 2.5,
    });
    state.disjoint = true;
    expect(p.drain().frames).toMatchObject([{ frame: 2, gpu_ms: null }]);
    expect(gl.deleteQuery).toHaveBeenCalledTimes(3);
  });
  it("summarizes two draws from one callback in one row", () => {
    const { gl, state } = gpuMock([2000000, 3000000]);
    let t = 0;
    const p = new LatProbe(() => t);
    p.bindGl(gl as unknown as WebGL2RenderingContext);
    p.beginFrame();
    t = 2;
    p.beforeDraw([1]);
    t = 3;
    p.drawStart();
    p.gpuStart();
    p.gpuEnd();
    p.phases([1, 2, 3, 4, 5]);
    t = 4;
    p.drawEnd();
    t = 5;
    p.beforeDraw([2]);
    t = 6;
    p.drawStart();
    p.gpuStart();
    p.gpuEnd();
    p.phases([10, 20, 30, 40, 50]);
    t = 7;
    p.drawEnd();
    p.endFrame();
    state.ready.add(0);
    state.ready.add(1);

    const { frames } = p.drain();
    expect(frames).toHaveLength(1);
    expect(frames[0]).toMatchObject({
      seqs: [1, 2],
      t_before_draw1: 2,
      t_draw0: 3,
      t_draw1: 7,
      first_cover_ms: 1,
      first_exec_prep_ms: 2,
      first_calls: 5,
      cover_ms: 11,
      exec_prep_ms: 22,
      exec_issue_ms: 33,
      exec_blit_ms: 44,
      calls: 55,
      gpu_ms: 5,
    });
    expect(gl.beginQuery).toHaveBeenCalledTimes(2);
  });
  it("drains a frame only once all of its GPU queries finish", () => {
    const { gl, state } = gpuMock([2000000, 3000000]);
    const p = new LatProbe(() => 1);
    p.bindGl(gl as unknown as WebGL2RenderingContext);
    p.beginFrame();
    p.drawStart();
    p.gpuStart();
    p.gpuEnd();
    p.drawEnd();
    p.drawStart();
    p.gpuStart();
    p.gpuEnd();
    p.drawEnd();
    p.endFrame();
    state.ready.add(0);
    expect(p.drain().frames).toEqual([]);
    state.ready.add(1);
    expect(p.drain().frames).toMatchObject([{ frame: 1, gpu_ms: 5 }]);
    expect(p.drain().frames).toEqual([]);
  });
  it("emits ordered frame marks without clearing them below the default cap", () => {
    const { mark, clearMarks } = stubFrameTiming();
    const p = new LatProbe();
    const expectedMarks: string[][] = [];
    for (let serial = 1; serial <= 300; serial++) {
      p.beginFrame();
      p.endFrame();
      expectedMarks.push([`lat:f${serial}:s`], [`lat:f${serial}:e`]);
    }
    expect(mark.mock.calls).toEqual(expectedMarks);
    expect(clearMarks).not.toHaveBeenCalled();
  });
  it("clears only the oldest frame's two marks per endFrame past the cap", () => {
    const { clearMarks } = stubFrameTiming();
    const p = new LatProbe(() => 1, { markRetainFrames: 2 });
    for (let serial = 1; serial <= 2; serial++) {
      p.beginFrame();
      p.endFrame();
      expect(clearMarks).not.toHaveBeenCalled();
    }
    p.drain();
    expect(clearMarks).not.toHaveBeenCalled();

    for (let oldest = 1; oldest <= 3; oldest++) {
      clearMarks.mockClear();
      p.beginFrame();
      expect(clearMarks).not.toHaveBeenCalled();
      p.endFrame();
      expect(clearMarks.mock.calls).toEqual([
        [`lat:f${oldest}:s`],
        [`lat:f${oldest}:e`],
      ]);
      p.drain();
      expect(clearMarks).toHaveBeenCalledTimes(2);
    }
  });
  it("ends no frame when none has begun", () => {
    const { now, mark, clearMarks } = stubFrameTiming();
    const p = new LatProbe();
    p.endFrame();
    expect(now).not.toHaveBeenCalled();
    expect(mark).not.toHaveBeenCalled();
    expect(clearMarks).not.toHaveBeenCalled();
  });
});

it("finalizes rows with unfinished GPU queries without dropping them or reporting a partial GPU time", () => {
  const { gl, state } = gpuMock([1000000, 2000000]);
  const p = new LatProbe(() => 1);
  p.bindGl(gl as unknown as WebGL2RenderingContext);
  p.beginFrame(1);
  p.gpuStart();
  p.gpuEnd();
  p.gpuStart();
  p.gpuEnd();
  p.drawStart();
  p.drawEnd();
  p.endFrame();
  state.ready.add(0);
  expect(p.drain().frames).toEqual([]);
  expect(p.drain(true).frames).toMatchObject([{ frame: 1, gpu_ms: null }]);
  expect(gl.deleteQuery).toHaveBeenCalledTimes(2);
  expect(p.drain().frames).toEqual([]);
});

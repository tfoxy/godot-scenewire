import assert from "node:assert/strict";
import { test } from "vitest";
import { FrameGpuTimer } from "./gpu-timer";

function fakeGl(extension = true) {
  let next = 0;
  let disjoint = false;
  let available = false;
  const queries = new Set<WebGLQuery>();
  const gl = {
    QUERY_RESULT_AVAILABLE: 1,
    QUERY_RESULT: 2,
    getExtension: () =>
      extension ? { TIME_ELAPSED_EXT: 3, GPU_DISJOINT_EXT: 4 } : null,
    createQuery() {
      const q = { id: next++ } as WebGLQuery;
      queries.add(q);
      return q;
    },
    deleteQuery(q: WebGLQuery) {
      queries.delete(q);
    },
    getParameter: () => disjoint,
    getQueryParameter: (_q: WebGLQuery, field: number) =>
      field === 1 ? available : 1250000,
    beginQuery: () => {},
    endQuery: () => {},
    isContextLost: () => false,
  } as unknown as WebGL2RenderingContext;
  return {
    gl,
    queries,
    ready: () => {
      available = true;
    },
    disjoint: () => {
      disjoint = true;
    },
  };
}

test("GPU samples retain their original seq across delayed query readback", async () => {
  const f = fakeGl();
  const timer = new FrameGpuTimer(f.gl, async () => {
    f.ready();
    return 0;
  });
  timer.begin(7, 80);
  timer.end();
  timer.poll();
  assert.equal(timer.samples.length, 0);
  timer.begin(8, 82);
  timer.end();
  const result = await timer.finish();
  assert.deepEqual(result.samples, [
    { index: 7, seq: 80, gpu_us: 1250 },
    { index: 8, seq: 82, gpu_us: 1250 },
  ]);
  assert.deepEqual(result.summary, { n: 2, mean: 1250, p50: 1250, p95: 1250 });
  assert.equal(f.queries.size, 0);
});

test("disjoint invalidates pending queries instead of publishing their times", async () => {
  const f = fakeGl();
  const timer = new FrameGpuTimer(f.gl);
  timer.begin(1, 3);
  timer.end();
  f.disjoint();
  timer.poll();
  const result = await timer.finish();
  assert.equal(result.disjoint_discarded, 1);
  assert.deepEqual(result.samples, []);
  assert.equal(result.summary.mean, null);
  assert.equal(f.queries.size, 0);
});

test("absent extension reports unavailable and never manufactures zero samples", async () => {
  const f = fakeGl(false);
  const timer = new FrameGpuTimer(f.gl);
  timer.begin(1, 1);
  timer.end();
  timer.poll();
  const result = await timer.finish();
  assert.equal(result.status, "unavailable");
  assert.deepEqual(result.samples, []);
  assert.deepEqual(result.summary, { n: 0, mean: null, p50: null, p95: null });
  assert.equal(f.queries.size, 0);
});

test("query ring is bounded and a stalled GPU cannot block finish", async () => {
  const f = fakeGl();
  let polls = 0;
  const timer = new FrameGpuTimer(f.gl, async () => ++polls);
  for (let i = 0; i < 10; i++) {
    timer.begin(i, i);
    timer.end();
  }
  assert.equal(f.queries.size, 8);
  const result = await timer.finish();
  assert.equal(result.ring_full_discarded, 2);
  assert.equal(result.pending_discarded, 8);
  assert.equal(polls, 120);
  assert.equal(f.queries.size, 0);
});

test("bench GPU queries and fences use the CPU sequence window", async () => {
  // Run the production record loop with a fake WASM adapter and GL context.
  const { readFileSync } = await import("node:fs");
  const { transformSync } = await import("esbuild");
  const source = readFileSync(
    new URL("./bench-rs.ts", import.meta.url),
    "utf8",
  );
  const loop = source.slice(
    source.indexOf("    for (let i = 1; i < recordCount; i++)"),
    source.indexOf("    if (!finishedWindow) await finishWindow();"),
  );
  const f = fakeGl();
  f.ready();
  const gpuTimer = new FrameGpuTimer(f.gl, async () => 0);
  let seq = 0;
  let clock = 0;
  const cpu: { seq: number }[] = [];
  const completed: number[] = [];
  const gs = {
    accept: (i: number) => {
      seq = i;
      return 0;
    },
    apply: () => 0,
    draw: () => 0,
    digest: () => {},
    poll_fence: () => 1,
    reset_ablation_totals: () => {},
  };
  const stats = () => ({ seq, executed_calls: 1, expected_calls: 1 });
  const script = transformSync(
    `async function run(env) {
    const {gs, stats, gpuTimer, samples, gpuComplete, nowUs, performance} = env;
    const multi = false, fastForward = false;
    let executionOff = false, prefixRestored = false;
    const recordCount = 7, replayWindow = {from: 3, to: 5}, userTimings = false, ACCEPT_TRANSACTION = 0,
      ACCEPT_RESOURCE = 1, ACCEPT_END = 2, ACCEPT_NEEDS_PAYLOADS = 3;
    const nextFrame = async () => performance.now();
    const resolvePrograms = async () => {};
    const memory = {buffer: new ArrayBuffer(0)}, profile = false, arm = 'gsw-rs',
      shotFrames = new Set(), shotSeqs = new Set(), isWarmup = false;
    const rafTimes = [], longGaps = [];
    let lastRaf = -1, prevWorkMs = 0, fenceDrawEnd = -1,
      enteredWindow = false, t0 = 0, error = null, parityViolations = 0;
    ${loop}
    if (error) throw new Error(error);
  }`,
    { loader: "ts", target: "es2022" },
  ).code;
  await new Function(`${script}; return run;`)()({
    gs,
    stats,
    gpuTimer,
    samples: cpu,
    gpuComplete: completed,
    nowUs: () => ++clock * 1000,
    performance: { now: () => ++clock },
  });
  const result = await gpuTimer.finish();
  assert.deepEqual(
    cpu.map((s) => s.seq),
    [3, 4, 5],
  );
  assert.deepEqual(
    result.samples.map((s) => s.seq),
    [3, 4, 5],
  );
  assert.equal(completed.length, cpu.length - 1);
});

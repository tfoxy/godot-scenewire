import { mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { join } from "node:path";
import { afterEach, describe, expect, it, vi } from "vitest";
import { buildSite, parseArgs, waitTracedBench } from "../gate7-bench";
import { frameBudget } from "./frame-budget";
import {
  startCdpTrace,
  TRACE_CATEGORIES,
  type TraceConnection,
} from "./frame-budget-trace";

const dirs: string[] = [];
afterEach(async () => {
  vi.useRealTimers();
  for (const dir of dirs.splice(0))
    await rm(dir, { recursive: true, force: true });
});

describe("CDP trace stream", () => {
  it("subscribes before ending, streams text/base64 chunks, and stops idempotently", async () => {
    const dir = await mkdtemp(join(process.cwd(), ".local/trace-test-"));
    dirs.push(dir);
    const calls: string[] = [];
    let listener: ((p: { stream?: string }) => void) | undefined;
    let reads = 0;
    const connection: TraceConnection = {
      async send(method, params) {
        calls.push(method);
        if (method === "Tracing.start")
          expect(params).toMatchObject({
            transferMode: "ReturnAsStream",
            traceConfig: { includedCategories: TRACE_CATEGORIES },
          });
        if (method === "Tracing.end") listener?.({ stream: "trace-handle" });
        if (method === "IO.read")
          return reads++ === 0
            ? { data: '{"traceEvents":', eof: false }
            : {
                data: Buffer.from("[]}").toString("base64"),
                base64Encoded: true,
                eof: true,
              };
        return {};
      },
      onComplete(fn) {
        listener = fn;
        return () => {
          calls.push("off");
        };
      },
      async dispose() {
        calls.push("dispose");
      },
    };
    const trace = await startCdpTrace(connection, join(dir, "trace.json"));
    await Promise.all([trace.stop(), trace.stop()]);
    expect(JSON.parse(await readFile(join(dir, "trace.json"), "utf8"))).toEqual(
      { traceEvents: [] },
    );
    expect(calls).toEqual([
      "Tracing.start",
      "Tracing.end",
      "IO.read",
      "IO.read",
      "off",
      "IO.close",
      "dispose",
    ]);
  });

  it("detaches on a refused start", async () => {
    let disposed = false;
    await expect(
      startCdpTrace(
        {
          async send() {
            throw new Error("trace already active");
          },
          onComplete() {
            throw new Error("unused");
          },
          async dispose() {
            disposed = true;
          },
        },
        "unused",
      ),
    ).rejects.toThrow("trace already active");
    expect(disposed).toBe(true);
  });
});

// Exercise the gate driver against a fake page/CDP seam; no browser or quiet lock.
it("starts at a measured seq threshold and stops promptly when the page is done", async () => {
  const dir = await mkdtemp(join(process.cwd(), ".local/trace-driver-test-"));
  dirs.push(dir);
  vi.useFakeTimers();
  const states = [
    { state: "running", detail: "warmup", seq: 100, warmup: true },
    { state: "running", detail: "repeat", seq: 9, warmup: false },
    { state: "running", detail: "repeat", seq: 10, warmup: false },
    { state: "done", detail: "done", seq: 20, warmup: false },
  ];
  let polls = 0;
  const fixture = await readFile(
    new URL("../test/fixtures/frame-budget.json", import.meta.url),
    "utf8",
  );
  const stop = vi.fn(async () => {
    await writeFile(join(dir, "trace.json"), fixture);
  });
  const startTrace = vi.fn(async () => {
    expect(polls).toBe(3);
    return { stop };
  });
  const result = waitTracedBench(
    {
      evaluate: async <T>() => states[polls++] as T,
      close: async () => {},
      startTrace,
    },
    { traceSeconds: 5, traceFromSeq: 10 },
    dir,
    "fake",
  );
  await vi.advanceTimersByTimeAsync(149);
  expect(startTrace).toHaveBeenCalledTimes(1);
  expect(stop).not.toHaveBeenCalled();
  await vi.advanceTimersByTimeAsync(2);
  expect(stop).toHaveBeenCalled();
  await result;
  expect(
    JSON.parse(await readFile(join(dir, "frame-budget.json"), "utf8")).frames,
  ).toHaveLength(2);
  expect(await readFile(join(dir, "frame-budget.json"), "utf8")).toBe(
    `${JSON.stringify(frameBudget(JSON.parse(fixture)), null, 2)}\n`,
  );
});

it("stops at the trace bound when the page never finishes", async () => {
  const dir = await mkdtemp(join(process.cwd(), ".local/trace-bound-test-"));
  dirs.push(dir);
  vi.useFakeTimers();
  const started = Date.now();
  const stop = vi.fn(async () => {});
  const result = waitTracedBench(
    {
      evaluate: async <T>() =>
        ({ state: "running", detail: "repeat", seq: 10, warmup: false }) as T,
      close: async () => {},
      startTrace: async () => ({ stop }),
    },
    { traceSeconds: 5, traceFromSeq: 10 },
    dir,
    "unfinished",
  );
  const timeout = expect(result).rejects.toThrow("timed out after 1800000 ms");
  await vi.advanceTimersByTimeAsync(4999);
  expect(stop).not.toHaveBeenCalled();
  await vi.advanceTimersByTimeAsync(1);
  expect(stop).toHaveBeenCalledTimes(1);
  // Keep the page unfinished, without simulating thirty minutes of polling.
  vi.setSystemTime(started + 30 * 60_000 + 1);
  await vi.advanceTimersByTimeAsync(50);
  await timeout;
});

it("fails explicitly if a measured repeat never reaches the trace threshold", async () => {
  await expect(
    waitTracedBench(
      {
        evaluate: async <T>() =>
          ({ state: "done", detail: "done", seq: 9, warmup: false }) as T,
        close: async () => {},
        startTrace: async () => {
          throw new Error("must not start");
        },
      },
      { traceSeconds: 5, traceFromSeq: 10 },
      "unused",
      "fake",
    ),
  ).rejects.toThrow("trace threshold seq 10 was never reported");
});

it("rejects a sequence window starting at zero in the gate driver", () => {
  expect(() =>
    parseArgs([
      "--arm",
      "gsw-rs",
      "--inputs",
      "unused",
      "--out",
      "unused",
      "--from",
      "0",
      "--to",
      "3",
    ]),
  ).toThrow(/from/);
});

it("keeps the legacy URL byte-identical and forwards new options", async () => {
  const { pageUrl } = await import("../gate7-bench");
  const argv = ["--arm", "gsw-rs", "--inputs", "unused", "--out", "unused"];
  const input = {
    name: "fixture",
    recording: "unused",
    store: null,
    transactions: null,
    source: "test",
  };
  expect(
    pageUrl(
      parseArgs(argv),
      "http://localhost",
      "nonce",
      input,
      "gsw-rs",
      1,
      3,
    ),
  ).toBe(
    "http://localhost/rs.html?mode=bench&arm=gsw-rs&input=inputs%2Ffixture.rs2&store=inputs%2Ffixture-store&name=fixture&nonce=nonce&warmup=1&repeats=3",
  );
  const dir = await mkdtemp(join(process.cwd(), ".local/args-test-"));
  dirs.push(dir);
  const arms = '[{"name":"A","policy":"pinned"},{"name":"B"}]';
  await writeFile(join(dir, "arms.json"), arms);
  const args = parseArgs([
    ...argv,
    "--windows",
    "1-3,5-8",
    "--arms-json",
    join(dir, "arms.json"),
    "--extra-query",
    "backing=0.5&policy=quantised%3A20",
  ]);
  const url = pageUrl(args, "http://localhost", "nonce", input, "gsw-rs", 1, 3);
  const q = new URL(url).searchParams;
  expect(q.get("windows")).toBe("1-3,5-8");
  expect(q.get("arms")).toBe(arms);
  expect(url).toMatch(/&backing=0.5&policy=quantised%3A20$/);
  expect(() => parseArgs([...argv, "--windows", "3-4,1-2"])).toThrow(/window/);
  expect(() => parseArgs([...argv, "--windows", "1-2", "--from", "1"])).toThrow(
    /window/,
  );
  expect(() =>
    parseArgs([
      ...argv,
      "--extra-query",
      "arms=%5B%7B%22name%22%3A%22A%22%2C%22ablate%22%3A1%7D%5D",
    ]),
  ).toThrow(/ablate/);
});

it("starts one trace before releasing replay and writes each window's budget", async () => {
  const dir = await mkdtemp(join(process.cwd(), ".local/window-trace-test-"));
  dirs.push(dir);
  const fixture = JSON.parse(
    await readFile(
      new URL("../test/fixtures/frame-budget.json", import.meta.url),
      "utf8",
    ),
  );
  fixture.traceEvents.push(
    ...[0, 1].flatMap((w) => [
      {
        ph: "I",
        name: `rs-bench:w:0:${w}:start`,
        pid: 1,
        tid: 11,
        ts: 1100 + w * 10000,
      },
      {
        ph: "I",
        name: `rs-bench:w:0:${w}:end`,
        pid: 1,
        tid: 11,
        ts: 11100 + w * 10000,
      },
    ]),
  );
  const order: string[] = [];
  let stopped = false;
  const stop = async () => {
    if (stopped) return;
    stopped = true;
    order.push("stop");
    await writeFile(join(dir, "trace.json"), JSON.stringify(fixture));
  };
  await waitTracedBench(
    {
      startTrace: async () => {
        order.push("start");
        return { stop };
      },
      evaluate: async <T>(expression: string) => {
        order.push(expression.includes("TraceReady") ? "release" : "wait");
        return { state: "done", detail: "done" } as T;
      },
      close: async () => {},
    },
    { traceSeconds: 0.001, traceFromSeq: 0 },
    dir,
    "windows",
    true,
  );
  expect(order).toEqual(["start", "release", "wait", "stop"]);
  for (const w of [0, 1]) {
    const report = JSON.parse(
      await readFile(join(dir, `frame-budget.0-${w}.json`), "utf8"),
    );
    expect(report.frames).toHaveLength(1);
    expect(report.summary.measured_s).toBe(0.01);
  }
  await expect(readFile(join(dir, "frame-budget.json"))).rejects.toThrow(
    /ENOENT/,
  );
});

it("bundles fresh worktree sources through the development condition", async () => {
  const dir = await mkdtemp(join(process.cwd(), ".local/site-test-"));
  dirs.push(dir);
  const build = join(dir, "build");
  await mkdir(join(build, "gsw-rs"), { recursive: true });
  await writeFile(join(build, "gsw-rs", "rs_gsw_wasm_bg.wasm"), "");
  const recording = join(dir, "recording.rs2");
  await writeFile(recording, "");
  const args = parseArgs([
    "--arm",
    "gsw-rs",
    "--inputs",
    "unused",
    "--out",
    dir,
    "--rs-build",
    build,
  ]);
  const site = await buildSite(args, [
    {
      name: "fixture",
      recording,
      store: null,
      transactions: null,
      source: "test",
    },
  ]);
  expect(await readFile(join(site, "bench-rs.js"), "utf8")).toContain(
    "packages/effects/src/shaders/",
  );
});

it("rejects interleave before judging two rounds with two windows or policy arms", async () => {
  const dir = await mkdtemp(join(process.cwd(), ".local/interleave-test-"));
  dirs.push(dir);
  const arms = join(dir, "arms.json");
  await writeFile(arms, '[{"name":"A","policy":"pinned"}]');
  // A second window failing R4 must never be hidden by the first row of a round.
  const base = [
    "--interleave",
    "gsw-rs-base,gsw-rs",
    "--rounds",
    "2",
    "--inputs",
    "unused",
    "--out",
    dir,
  ];
  for (const extra of [
    ["--windows", "1-2,3-4"],
    ["--arms-json", arms],
    ["--extra-query", "windows=1-2,3-4"],
    ["--extra-query", "arms=%5B%7B%22name%22%3A%22A%22%7D%5D"],
  ]) {
    expect(() => parseArgs([...base, ...extra])).toThrow(
      /--interleave.*windows.*arms/,
    );
  }
});

import {
  mkdir,
  mkdtemp,
  readdir,
  readFile,
  rm,
  writeFile,
} from "node:fs/promises";
import { join } from "node:path";
import { gunzipSync, gzipSync } from "node:zlib";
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
            streamCompression: "none",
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
    const trace = await startCdpTrace(connection, join(dir, "trace.json"), {
      compression: "none",
    });
    const [metrics, repeatedMetrics] = await Promise.all([
      trace.stop(),
      trace.stop(),
    ]);
    expect(metrics).toEqual(repeatedMetrics);
    expect(metrics.end_ms).toBeGreaterThanOrEqual(0);
    expect(metrics.read_ms).toBeGreaterThanOrEqual(0);
    expect(metrics.bytes).toBe(Buffer.byteLength('{"traceEvents":[]}'));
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

  it("writes base64 gzip chunks unchanged and reports compressed bytes by default", async () => {
    const dir = await mkdtemp(join(process.cwd(), ".local/gzip-trace-test-"));
    dirs.push(dir);
    const json = JSON.stringify({ traceEvents: [{ name: "rs-bench:draw" }] });
    const gzip = gzipSync(json);
    const chunks = [gzip.subarray(0, 7), gzip.subarray(7)];
    let listener: ((p: { stream?: string }) => void) | undefined;
    const log = vi.spyOn(console, "error").mockImplementation(() => {});
    try {
      const trace = await startCdpTrace(
        {
          async send(method, params) {
            if (method === "Tracing.start")
              expect(params).toMatchObject({ streamCompression: "gzip" });
            if (method === "Tracing.end") listener?.({ stream: "gzip-handle" });
            if (method === "IO.read")
              return {
                data: chunks.shift()!.toString("base64"),
                base64Encoded: true,
                eof: chunks.length === 0,
              };
            return {};
          },
          onComplete(fn) {
            listener = fn;
            return () => {};
          },
          async dispose() {},
        },
        join(dir, "trace.json"),
      );
      expect(trace.path).toBe(join(dir, "trace.json.gz"));
      const metrics = await trace.stop();
      expect(metrics.bytes).toBe(gzip.length);
      const saved = await readFile(trace.path);
      expect(saved).toEqual(gzip);
      expect(gunzipSync(saved).toString("utf8")).toBe(json);
      expect(log).toHaveBeenCalledWith(expect.stringContaining("gzip bytes"));
    } finally {
      log.mockRestore();
    }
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
it.each([
  { repeats: 1, compression: "gzip" as const },
  { repeats: 2, compression: "gzip" as const },
  { repeats: 1, compression: "none" as const },
  { repeats: 2, compression: "none" as const },
])("starts a single-window trace with $repeats repeats and $compression compression", async ({
  repeats,
  compression,
}) => {
  const dir = await mkdtemp(join(process.cwd(), ".local/single-trace-test-"));
  dirs.push(dir);
  const fixture = JSON.parse(
    await readFile(
      new URL("../test/fixtures/frame-budget.json", import.meta.url),
      "utf8",
    ),
  );
  const start = 1100;
  const end = 11100;
  fixture.traceEvents.push(
    ...Array.from({ length: repeats }, (_, repeat) => [
      {
        ph: "I",
        name: `rs-bench:w:${repeat}:0:start`,
        pid: 1,
        tid: 11,
        ts: start + repeat * 10000,
      },
      {
        ph: "I",
        name: `rs-bench:w:${repeat}:0:end`,
        pid: 1,
        tid: 11,
        ts: end + repeat * 10000,
      },
    ]).flat(),
  );
  const order: string[] = [];
  let stopped = false;
  await waitTracedBench(
    {
      startTrace: async (path, options) => {
        expect(options).toEqual({ compression });
        order.push("start");
        const outputPath = path + (compression === "gzip" ? ".gz" : "");
        return {
          path: outputPath,
          stop: async () => {
            if (stopped) return;
            stopped = true;
            order.push("stop");
            await writeFile(
              outputPath,
              compression === "gzip"
                ? gzipSync(JSON.stringify(fixture))
                : JSON.stringify(fixture),
            );
          },
        };
      },
      evaluate: async <T>(expression: string) => {
        order.push(expression.includes("TraceReady") ? "release" : "wait");
        return { state: "done", detail: "done" } as T;
      },
      close: async () => {},
    },
    dir,
    "single window",
    false,
    compression,
  );
  expect(order).toEqual(["start", "release", "wait", "stop"]);
  expect(
    (await readdir(dir)).filter((name) => name.startsWith("frame-budget")),
  ).toEqual(
    repeats === 1
      ? ["frame-budget.json"]
      : ["frame-budget.0-0.json", "frame-budget.1-0.json"],
  );
  for (let repeat = 0; repeat < repeats; repeat++) {
    const name =
      repeats === 1 ? "frame-budget.json" : `frame-budget.${repeat}-0.json`;
    expect(await readFile(join(dir, name), "utf8")).toBe(
      `${JSON.stringify(frameBudget(fixture, { start: start + repeat * 10000, end: end + repeat * 10000, renderer: "1:11" }), null, 2)}\n`,
    );
  }
});

it.each([
  "0",
  "10",
])("refuses the removed --trace-from-seq option (%s)", (seq) => {
  expect(() =>
    parseArgs([
      "--arm",
      "gsw-rs",
      "--inputs",
      "unused",
      "--out",
      "unused",
      "--trace-seconds",
      "5",
      "--trace-from-seq",
      seq,
    ]),
  ).toThrow(
    "--trace-from-seq removed: traces start before the replay; use --from/--to",
  );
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
  const windowArgs = [...argv, "--from", "10", "--to", "20"];
  const untraced = pageUrl(
    parseArgs(windowArgs),
    "http://localhost",
    "nonce",
    input,
    "gsw-rs",
    0,
    1,
  );
  expect(untraced).toBe(
    "http://localhost/rs.html?mode=bench&arm=gsw-rs&input=inputs%2Ffixture.rs2&store=inputs%2Ffixture-store&name=fixture&nonce=nonce&warmup=0&repeats=1&from=10&to=20",
  );
  const traced = parseArgs([...windowArgs, "--trace-seconds", "5"]);
  expect(
    new URL(
      pageUrl(traced, "http://localhost", "nonce", input, "gsw-rs", 0, 1),
    ).searchParams.get("trace-ready"),
  ).toBe("1");
  expect(
    new URL(
      pageUrl(traced, "http://localhost", "nonce", input, "gsw-rs", 1, 0),
    ).searchParams.has("trace-ready"),
  ).toBe(false);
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
    await writeFile(
      join(dir, "trace.json.gz"),
      gzipSync(JSON.stringify(fixture)),
    );
  };
  await waitTracedBench(
    {
      startTrace: async (path) => {
        order.push("start");
        return { path: `${path}.gz`, stop };
      },
      evaluate: async <T>(expression: string) => {
        order.push(expression.includes("TraceReady") ? "release" : "wait");
        return { state: "done", detail: "done" } as T;
      },
      close: async () => {},
    },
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

it("defaults trace compression to gzip and accepts only gzip or none", () => {
  const base = ["--arm", "gsw-rs", "--inputs", "unused", "--out", "unused"];
  expect(parseArgs(base).traceCompression).toBe("gzip");
  for (const compression of ["gzip", "none"])
    expect(
      parseArgs([...base, "--trace-compression", compression]).traceCompression,
    ).toBe(compression);
  for (const compression of ["zip", "", "GZIP"])
    expect(() =>
      parseArgs([...base, "--trace-compression", compression]),
    ).toThrow(/trace-compression.*gzip.*none/);
  expect(() => parseArgs([...base, "--trace-compression"])).toThrow(
    /needs a value/,
  );
});

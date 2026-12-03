import { spawn } from "node:child_process";
import { createHash } from "node:crypto";
import {
  mkdir,
  mkdtemp,
  readdir,
  readFile,
  rm,
  writeFile,
} from "node:fs/promises";
import { join, resolve } from "node:path";
import { gunzipSync, gzipSync } from "node:zlib";
import { afterEach, describe, expect, it, vi } from "vitest";
import { buildSite, parseArgs, waitTracedBench } from "../gate7-bench";
import { frameBudget } from "./frame-budget";
import {
  startCdpTrace,
  TRACE_CATEGORIES,
  type TraceConnection,
} from "./frame-budget-trace";
import { postGate7Leg } from "./gate7-leg-post";

const dirs: string[] = [];
afterEach(async () => {
  vi.useRealTimers();
  for (const dir of dirs.splice(0))
    await rm(dir, { recursive: true, force: true });
});

describe("CDP trace stream", () => {
  it("passes an explicit category selection to CDP without changing defaults", async () => {
    const send = vi.fn(async () => ({}));
    const categories = ["devtools.timeline", "blink.user_timing"];
    await startCdpTrace(
      { send, onComplete: () => () => {}, dispose: async () => {} },
      "unused",
      { categories },
    );
    expect(send).toHaveBeenCalledExactlyOnceWith("Tracing.start", {
      traceConfig: {
        recordMode: "recordContinuously",
        includedCategories: categories,
      },
      transferMode: "ReturnAsStream",
      streamFormat: "proto",
      streamCompression: "gzip",
    });
    expect(TRACE_CATEGORIES).toEqual([
      "toplevel",
      "devtools.timeline",
      "gpu",
      "viz",
      "disabled-by-default-devtools.timeline.frame",
      "blink.user_timing",
    ]);
  });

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
      format: "json",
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
        { format: "json" },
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
  const categories = ["devtools.timeline", "blink.user_timing"];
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
        expect(options).toEqual({ compression, categories });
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
    categories,
    "json",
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
    "gzip",
    undefined,
    "json",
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
    "packages/render-stream-client/src/godot/shaders/",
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

it("accepts a non-empty comma category list and leaves defaults to the trace collector", () => {
  const base = ["--arm", "gsw-rs", "--inputs", "unused", "--out", "unused"];
  expect(parseArgs(base).traceCategories).toBeUndefined();
  expect(
    parseArgs([
      ...base,
      "--trace-categories",
      "devtools.timeline, blink.user_timing",
    ]).traceCategories,
  ).toEqual(["devtools.timeline", "blink.user_timing"]);
  for (const value of ["", " ", ",", "gpu,", ",gpu", "gpu,,viz", "--profile"])
    expect(() => parseArgs([...base, "--trace-categories", value])).toThrow(
      /trace-categories/,
    );
  expect(() => parseArgs([...base, "--trace-categories"])).toThrow(
    /needs a value/,
  );
});

it("rejects exclusion entries in bench trace categories as offline-only", () => {
  const base = ["--arm", "gsw-rs", "--inputs", "unused", "--out", "unused"];
  for (const categories of ["-gpu", "gpu,-viz", "gpu, -viz", "-", "gpu,--viz"])
    expect(() =>
      parseArgs([...base, "--trace-categories", categories]),
    ).toThrow(/trace-categories.*exclusions are offline-only/);
});

it.each([
  "-gpu",
  "gpu, -viz",
  ["gpu", "-viz"],
  ["gpu", " -viz"],
])("rejects exclusion entries in rig trace_categories: %j", async (categories) => {
  const dir = await mkdtemp(
    join(process.cwd(), ".local/category-exclusion-leg-"),
  );
  dirs.push(dir);
  const stub = join(dir, "bench.cjs");
  await writeFile(
    stub,
    `#!/usr/bin/env node
require('node:fs').writeFileSync(require('node:path').join(process.env.RIG_LEG_DIR, 'bench-started'), '');
process.exit(7);
`,
    { mode: 0o755 },
  );
  const child = spawn(
    process.execPath,
    [
      "--conditions=development",
      "--import",
      "tsx",
      resolve("experiments/render-stream/scripts/lib/rig-gate7-leg.ts"),
    ],
    {
      cwd: process.cwd(),
      detached: true,
      stdio: "ignore",
      env: {
        ...process.env,
        GATE7_BENCH_CMD: stub,
        RIG_LEG_DIR: dir,
        RIG_LEG_JSON: JSON.stringify({
          args: {
            input: "unused",
            rs_build: "unused",
            from: 10,
            to: 20,
            gate7_env: "desktop",
            trace_categories: categories,
          },
        }),
      },
    },
  );
  const code = await new Promise((ok, fail) => {
    child.once("error", fail);
    child.once("exit", ok);
  });
  expect(code).toBe(1);
  expect(
    JSON.parse(await readFile(join(dir, "leg-result.json"), "utf8")),
  ).toEqual({
    ok: false,
    notes: [
      "trace_categories takes includes only; exclusions are offline-only",
    ],
  });
  expect(await readdir(dir)).not.toContain("bench-started");
});

it.each([
  undefined,
  "devtools.timeline,blink.user_timing",
  ["devtools.timeline", "blink.user_timing"],
])("forwards leg trace_categories to the bench argv: %j", async (categories) => {
  const dir = await mkdtemp(join(process.cwd(), ".local/category-leg-"));
  dirs.push(dir);
  const stub = join(dir, "bench.cjs");
  await writeFile(
    stub,
    `#!/usr/bin/env node
require('node:fs').writeFileSync(require('node:path').join(process.env.RIG_LEG_DIR, 'argv.json'), JSON.stringify(process.argv.slice(2)));
process.exit(7);
`,
    { mode: 0o755 },
  );
  const format =
    categories === undefined
      ? undefined
      : Array.isArray(categories)
        ? "proto"
        : "json";
  const child = spawn(
    process.execPath,
    [
      "--conditions=development",
      "--import",
      "tsx",
      resolve("experiments/render-stream/scripts/lib/rig-gate7-leg.ts"),
    ],
    {
      cwd: process.cwd(),
      detached: true,
      stdio: "ignore",
      env: {
        ...process.env,
        GATE7_BENCH_CMD: stub,
        RIG_LEG_DIR: dir,
        RIG_LEG_JSON: JSON.stringify({
          args: {
            input: "unused",
            rs_build: "unused",
            from: 10,
            to: 20,
            gate7_env: "desktop",
            trace_seconds: 1,
            trace_categories: categories,
            trace_format: format,
          },
        }),
      },
    },
  );
  const code = await new Promise((ok, fail) => {
    child.once("error", fail);
    child.once("exit", ok);
  });
  expect(code).toBe(7); // Stub deliberately fails after capturing argv; no browser or device.
  const argv: string[] = JSON.parse(
    await readFile(join(dir, "argv.json"), "utf8"),
  );
  if (format === undefined) expect(argv).not.toContain("--trace-format");
  else
    expect(
      argv.slice(
        argv.indexOf("--trace-format"),
        argv.indexOf("--trace-format") + 2,
      ),
    ).toEqual(["--trace-format", format]);
  if (categories === undefined)
    expect(argv).not.toContain("--trace-categories");
  else
    expect(
      argv.slice(
        argv.indexOf("--trace-categories"),
        argv.indexOf("--trace-categories") + 2,
      ),
    ).toEqual(["--trace-categories", "devtools.timeline,blink.user_timing"]);
});

it.each([
  "gzip",
  "none",
] as const)("collects proto %s bytes with matching CDP params and file name", async (compression) => {
  const dir = await mkdtemp(join(process.cwd(), ".local/proto-cdp-"));
  dirs.push(dir);
  const proto = Buffer.from([0x0a, 0x03, 0xff, 0x00, 0x80]);
  const data = compression === "gzip" ? gzipSync(proto) : proto;
  let listener: ((p: { stream?: string }) => void) | undefined;
  const send = vi.fn(async (method: string) => {
    if (method === "Tracing.end") listener?.({ stream: "proto-handle" });
    if (method === "IO.read")
      return { data: data.toString("base64"), base64Encoded: true, eof: true };
    return {};
  });
  const log = vi.spyOn(console, "error").mockImplementation(() => {});
  try {
    const trace = await startCdpTrace(
      {
        send,
        onComplete(fn) {
          listener = fn;
          return () => {};
        },
        dispose: async () => {},
      },
      join(dir, "trace.json"),
      { format: "proto", compression },
    );
    expect(send).toHaveBeenCalledWith("Tracing.start", {
      traceConfig: {
        recordMode: "recordContinuously",
        includedCategories: TRACE_CATEGORIES,
      },
      transferMode: "ReturnAsStream",
      streamFormat: "proto",
      streamCompression: compression,
    });
    expect(trace.path).toBe(
      join(dir, `trace.pb${compression === "gzip" ? ".gz" : ""}`),
    );
    expect((await trace.stop()).bytes).toBe(data.length);
    expect(await readFile(trace.path)).toEqual(data);
    expect(log).toHaveBeenCalledWith(expect.stringContaining("proto"));
    expect(log).toHaveBeenCalledWith(expect.stringContaining("end→complete"));
  } finally {
    log.mockRestore();
  }
});

it("defaults trace format to proto and validates json or proto", () => {
  const base = ["--arm", "gsw-rs", "--inputs", "unused", "--out", "unused"];
  expect(parseArgs(base).traceFormat).toBe("proto");
  for (const format of ["json", "proto"])
    expect(parseArgs([...base, "--trace-format", format]).traceFormat).toBe(
      format,
    );
  for (const format of ["", "protobuf", "JSON"])
    expect(() => parseArgs([...base, "--trace-format", format])).toThrow(
      /trace-format.*json.*proto/,
    );
  expect(() => parseArgs([...base, "--trace-format"])).toThrow(/needs a value/);
});

it.each([
  false,
  true,
])("analyzes the default proto trace after stopping replay (multi=%s)", async (multi) => {
  const dir = await mkdtemp(join(process.cwd(), ".local/proto-bench-"));
  dirs.push(dir);
  const fixture = JSON.parse(
    await readFile(
      new URL("../test/fixtures/frame-budget.json", import.meta.url),
      "utf8",
    ),
  );
  fixture.traceEvents.push(
    { ph: "I", name: "rs-bench:w:0:0:start", pid: 1, tid: 11, ts: 1100 },
    { ph: "I", name: "rs-bench:w:0:0:end", pid: 1, tid: 11, ts: 21100 },
  );
  const script = `#!/usr/bin/env node
const fs = require('node:fs');
if (process.argv[2] !== 'json' || !fs.readFileSync(process.argv[3]).equals(Buffer.from([255,128]))) process.exit(1);
fs.writeFileSync(process.argv[4], ${JSON.stringify(JSON.stringify(fixture))});
`;
  const converter = {
    path: join(dir, "converter.cjs"),
    sha256: createHash("sha256").update(script).digest("hex"),
  };
  await writeFile(converter.path, script, { mode: 0o755 });
  const order: string[] = [];
  await waitTracedBench(
    {
      startTrace: async (path, options) => {
        expect(path).toBe(join(dir, "trace.pb"));
        expect(options).toEqual({ compression: "gzip", format: "proto" });
        order.push("start");
        return {
          path: `${path}.gz`,
          stop: async () => {
            order.push("stop");
            await writeFile(`${path}.gz`, gzipSync(Buffer.from([0xff, 0x80])));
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
    "proto probe",
    multi,
    "gzip",
    undefined,
    undefined,
    converter,
  );
  expect(order).toEqual(["start", "release", "wait", "stop"]);
  const report = JSON.parse(
    await readFile(
      join(dir, multi ? "frame-budget.0-0.json" : "frame-budget.json"),
      "utf8",
    ),
  );
  const expected = frameBudget(fixture, {
    start: 1100,
    end: 21100,
    renderer: "1:11",
  });
  expect(report.frames).toEqual(expected.frames);
  expect(report.phase_measures).toEqual(expected.phase_measures);
  expect(report.summary.swaps).toEqual(expected.summary.swaps);
  expect(report.summary.dropped).toEqual(expected.summary.dropped);
  expect(report.frames).toHaveLength(2);
});

it.each([
  { trace: [], preflight: false },
  { trace: ["--trace-seconds", "1"], preflight: true },
  {
    trace: ["--trace-seconds", "1", "--trace-format", "json"],
    preflight: false,
  },
])("checks the converter at startup only for proto tracing: $trace", async ({
  trace,
  preflight,
}) => {
  const dir = await mkdtemp(join(process.cwd(), ".local/trace-startup-"));
  dirs.push(dir);
  const child = spawn(
    process.execPath,
    [
      "--conditions=development",
      "--import",
      "tsx",
      resolve("experiments/render-stream/scripts/gate7-bench.ts"),
      "--arm",
      "gsw-rs",
      "--inputs",
      join(dir, "missing-input.json"),
      "--out",
      join(dir, "out"),
      ...trace,
    ],
    {
      env: { ...process.env, GSW_TRACECONV: join(dir, "missing-converter") },
      stdio: ["ignore", "pipe", "pipe"],
    },
  );
  let stderr = "";
  child.stderr.on("data", (data) => {
    stderr += String(data);
  });
  const code = await new Promise((ok, fail) => {
    child.once("error", fail);
    child.once("exit", ok);
  });
  expect(code).toBe(1);
  if (preflight) {
    expect(stderr).toContain("fetch-traceconv.py");
    expect(stderr).not.toContain("missing-input.json");
  } else {
    expect(stderr).toContain("missing-input.json");
    expect(stderr).not.toContain("fetch-traceconv.py");
  }
});

it.each([
  "gzip",
  "none",
] as const)("post-processes a proto %s leg with single and per-window frame-budget files", async (compression) => {
  const dir = await mkdtemp(join(process.cwd(), ".local/proto-post-"));
  dirs.push(dir);
  const page = join(dir, "run/g7x-pages/fixture-gsw-rs-r1");
  await mkdir(page, { recursive: true });
  const proto = Buffer.from([0x0a, 0x03, 0xff, 0x00, 0x80]);
  const data = compression === "gzip" ? gzipSync(proto) : proto;
  await writeFile(
    join(page, `trace.pb${compression === "gzip" ? ".gz" : ""}`),
    data,
  );
  const result = {
    results: [
      { repeat: 0, harness_valid: true, measured_s: 2 },
      {
        repeat: 1,
        harness_valid: false,
        harness_reasons: ["watchdog stall"],
        measured_s: 10,
      },
    ],
  };
  await writeFile(join(page, "result.json"), JSON.stringify(result));
  const budgets = [
    "frame-budget.json",
    "frame-budget.0-0.json",
    "frame-budget.1-0.json",
  ];
  for (const name of budgets)
    await writeFile(join(page, name), JSON.stringify({ marker: name }));
  const verdict = await postGate7Leg(dir, true);
  for (const name of budgets)
    expect(await readFile(join(dir, name), "utf8")).toBe(
      JSON.stringify({ marker: name }),
    );
  expect(verdict.ok).toBe(true);
  expect(verdict.measured_s).toBe(2);
  expect(verdict.notes).toEqual([expect.stringContaining("watchdog stall")]);
  const saved = await readFile(join(dir, "trace.pb.gz"));
  if (compression === "gzip") expect(saved).toEqual(data);
  expect(gunzipSync(saved)).toEqual(proto);
  expect(JSON.parse(await readFile(join(dir, "result.json"), "utf8"))).toEqual(
    result,
  );
  expect(
    (await readdir(dir)).filter((name) => name.startsWith("trace.json")),
  ).toEqual([]);
});

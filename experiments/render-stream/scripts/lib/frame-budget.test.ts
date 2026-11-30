import { createHash } from "node:crypto";
import { readFileSync } from "node:fs";
import { mkdir, mkdtemp, rm, writeFile } from "node:fs/promises";
import { join } from "node:path";
import { gzipSync } from "node:zlib";
import { describe, expect, it } from "vitest";
import { frameBudget, readTrace, type TraceEvent } from "./frame-budget";

const fixture = JSON.parse(
  readFileSync(
    new URL("../test/fixtures/frame-budget.json", import.meta.url),
    "utf8",
  ),
);

describe("frame budget", () => {
  it("clips and unions GPU tasks at frame boundaries, without nested double counting", () => {
    const report = frameBudget(fixture);
    expect(report.frames).toHaveLength(2); // last rAF has no complete interval
    expect(report.frames[0]).toMatchObject({
      interval_ms: 10,
      raf_ms: 6,
      decode_ms: 1,
      provide_ms: 0.5,
      program_ms: 0.5,
      apply_ms: 1,
      draw_ms: 2,
      gpu_task_ms: 6,
      gpu_idle_ms: 4,
      swaps: 1,
      dropped: 0,
    });
    expect(report.frames[1]).toMatchObject({
      interval_ms: 10,
      raf_ms: 4,
      decode_ms: 0,
      gpu_task_ms: 4,
      gpu_idle_ms: 6,
      swaps: 0,
      dropped: 1,
    });
    expect(report.summary.gpu_task_ms).toEqual({
      n: 2,
      mean: 5,
      p50: 4,
      p95: 6,
    });
    expect(report.summary.swaps).toMatchObject({ n: 2, mean: 0.5 });
  });

  it("selects the renderer carrying bench timings, and accepts synchronous measures", () => {
    const extra: TraceEvent[] = [
      {
        ph: "M",
        name: "thread_name",
        pid: 9,
        tid: 91,
        args: { name: "CrRendererMain" },
      },
      {
        ph: "X",
        name: "FireAnimationFrame",
        pid: 9,
        tid: 91,
        ts: 2000,
        dur: 300,
      },
      { ph: "B", name: "rs-bench:decode", pid: 1, tid: 11, ts: 11000 },
      { ph: "E", pid: 1, tid: 11, ts: 12000 },
    ];
    expect(
      frameBudget({ traceEvents: [...fixture.traceEvents, ...extra] }).frames[1]
        .decode_ms,
    ).toBe(1);
  });

  it("refuses an ambiguous renderer or an incomplete trace", () => {
    expect(() => frameBudget({ traceEvents: [] })).toThrow(/rAF/);
    const events = fixture.traceEvents.filter(
      (e: TraceEvent) => !e.name?.startsWith("rs-bench:"),
    );
    events.push(
      {
        ph: "M",
        name: "thread_name",
        pid: 9,
        tid: 91,
        args: { name: "CrRendererMain" },
      },
      {
        ph: "X",
        name: "FireAnimationFrame",
        pid: 9,
        tid: 91,
        ts: 2000,
        dur: 300,
      },
    );
    expect(() => frameBudget({ traceEvents: events })).toThrow(/renderer/i);
  });
});

it("splits windows by marks without including prefix, gap or repeat boundaries", async () => {
  const { windowFrameBudgets } = await import("./frame-budget");
  const mark = (name: string, ts: number): TraceEvent => ({
    ph: "I",
    cat: "blink.user_timing",
    name,
    pid: 1,
    tid: 11,
    ts,
  });
  const traceEvents = [
    ...fixture.traceEvents,
    ...fixture.traceEvents
      .filter((e: TraceEvent) => e.ph !== "M")
      .map((e: TraceEvent) => ({ ...e, ts: e.ts! + 100000 })),
    {
      ph: "X",
      name: "FireAnimationFrame",
      pid: 1,
      tid: 11,
      ts: 51000,
      dur: 30000,
    },
    mark("rs-bench:w:1:0:start", 1100),
    mark("rs-bench:w:1:0:end", 21100),
    mark("rs-bench:w:1:1:start", 101100),
    mark("rs-bench:w:1:1:end", 121100),
  ];
  const reports = windowFrameBudgets({ traceEvents });
  expect(
    reports.map((r) => [
      r.repeat,
      r.window,
      r.frames.length,
      r.summary.measured_s,
    ]),
  ).toEqual([
    [1, 0, 2, 0.02],
    [1, 1, 2, 0.02],
  ]);
  expect(reports[0].frames).toEqual(frameBudget(fixture).frames);
  expect(reports[1].summary).toEqual(reports[0].summary);
  expect(reports[0].phase_measures).toEqual(
    frameBudget(fixture).phase_measures,
  );
  expect(() =>
    windowFrameBudgets({
      traceEvents: traceEvents.filter((e) => e.name !== "rs-bench:w:1:1:end"),
    }),
  ).toThrow(/incomplete window/);
});

it("keeps the legacy frame-budget JSON byte-identical", () => {
  const json = `${JSON.stringify(frameBudget(fixture), null, 2)}\n`;
  expect(createHash("sha256").update(json).digest("hex")).toBe(
    "4ea59a57e0a8faca8af0b4d2f21b8bb2621ed42cffeb6f7482355d9ca46d50f9",
  );
});

it("reads plain and gzip traces by magic bytes regardless of filename", async () => {
  const scratch = join(process.cwd(), ".local");
  await mkdir(scratch, { recursive: true });
  const dir = await mkdtemp(join(scratch, "read-trace-"));
  try {
    const json = JSON.stringify(fixture);
    const plain = join(dir, "plain.json.gz");
    const compressed = join(dir, "gzip.json");
    await writeFile(plain, json);
    await writeFile(compressed, gzipSync(json));
    expect(await readTrace(plain)).toEqual(fixture);
    expect(await readTrace(compressed)).toEqual(await readTrace(plain));
    await writeFile(compressed, Buffer.from([0x1f, 0x8b, 0x00]));
    await expect(readTrace(compressed)).rejects.toThrow();
  } finally {
    await rm(dir, { recursive: true, force: true });
  }
});

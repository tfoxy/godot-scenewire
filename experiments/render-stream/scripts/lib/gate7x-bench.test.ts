import {
  mkdir,
  mkdtemp,
  readdir,
  readFile,
  rm,
  writeFile,
} from "node:fs/promises";
import { join } from "node:path";
import { afterEach, describe, expect, it, vi } from "vitest";
import { parseArgs, runRustProtocol } from "../gate7-bench";
import type { RoundResult, RsBenchJson } from "./gate7x-bench";
import * as bench from "./gate7x-bench";

type PageRow = RsBenchJson["results"][number] & {
  window?: number;
  arm?: string;
  measured_s?: number;
};

function pageRow(overrides: Partial<PageRow> = {}): PageRow {
  return {
    repeat: 0,
    warmup: false,
    error: null,
    heap_bytes: 1000,
    parity_violations: 0,
    digest_pending: 0,
    raf: { tp_ms: 16 },
    gpu_complete_ms: { count: 0, p50: 0, p95: 0 },
    watchdog: { hiddenMs: 0, hides: 0, longGaps: [], tpMs: 16 },
    samples: [],
    ...overrides,
  };
}

const stall = {
  hiddenMs: 0,
  hides: 0,
  longGaps: [{ gapMs: 400, prevWorkMs: 10 }],
  tpMs: 16,
};

function pageJson(results: PageRow[], multi = false) {
  return {
    schema: "render-stream-gate7x-rs-bench/1" as const,
    arm: "gsw-rs" as const,
    input: { name: "scene-full", records: 10 },
    page: { crossOriginIsolated: true, timer_resolution_us: 5 },
    ...(multi ? { windows: [{ from: 1, to: 3 }], arms: [{ name: "A" }] } : {}),
    results,
  };
}

function row(overrides: Partial<RoundResult> = {}): RoundResult {
  return {
    ...bench.summarizeRsPage(pageJson([pageRow()]), 1)[0],
    ...overrides,
  };
}

function stalled(overrides: Partial<RoundResult> = {}): RoundResult {
  return {
    ...bench.summarizeRsPage(pageJson([pageRow({ watchdog: stall })]), 1)[0],
    ...overrides,
  };
}

describe("pageRetryDecision", () => {
  it("re-runs a single invalid row", () => {
    const invalid = stalled();
    expect(bench.pageRetryDecision([invalid])).toMatchObject({
      rerun: true,
      dropped: [invalid],
    });
  });

  it("keeps eight valid rows when one of nine stalls, without mutating rows", () => {
    const rows = Array.from({ length: 9 }, (_, repeat) =>
      repeat === 4 ? stalled({ repeat }) : row({ repeat }),
    );
    const before = structuredClone(rows);
    expect(bench.pageRetryDecision(rows)).toMatchObject({
      rerun: false,
      dropped: [rows[4]],
    });
    expect(rows).toEqual(before);
  });

  it("re-runs when an arms_json arm has no valid repeat", () => {
    expect(
      bench.pageRetryDecision([
        row({ policy_arm: "A" }),
        stalled({ policy_arm: "B" }),
        row({ policy_arm: "A" }),
        stalled({ policy_arm: "B" }),
      ]).rerun,
    ).toBe(true);
  });

  it("re-runs any measured page error even if its cell has a valid repeat", () => {
    const failed = bench.summarizeRsPage(
      pageJson([pageRow({ error: "record-digest-complete: pending" })]),
      1,
    )[0];
    expect(bench.pageRetryDecision([row(), failed])).toMatchObject({
      rerun: true,
      dropped: [failed],
      reason: expect.stringContaining("record-digest-complete: pending"),
    });
  });

  it("keeps all-valid rows with no dropped rows", () => {
    expect(bench.pageRetryDecision([row(), row()])).toMatchObject({
      rerun: false,
      dropped: [],
    });
  });

  it("re-runs when one of two windows has no valid repeat", () => {
    expect(
      bench.pageRetryDecision([
        row({ window: 0 }),
        stalled({ window: 1 }),
        stalled({ window: 1 }),
      ]).rerun,
    ).toBe(true);
  });

  it("groups by both window and arm, with defaults for legacy rows", () => {
    expect(
      bench.pageRetryDecision([
        row({ window: 0, policy_arm: "A" }),
        row({ window: 1, policy_arm: "B" }),
        stalled({ window: 1, policy_arm: "A" }),
      ]).rerun,
    ).toBe(true);
    expect(
      bench.pageRetryDecision([row(), stalled({ policy_arm: "gsw-rs" })]).rerun,
    ).toBe(false);
  });
});

it("omits invalid rows and all-invalid groups from tableRows", () => {
  const valid = row({ values: { decode_us: [1000] } });
  const invalid = stalled({ values: { decode_us: [900000] } });
  expect(bench.tableRows([valid, invalid])).toEqual(bench.tableRows([valid]));
  expect(bench.tableRows([invalid])).toEqual([]);
});

const dirs: string[] = [];
afterEach(async () => {
  vi.restoreAllMocks();
  for (const dir of dirs.splice(0))
    await rm(dir, { recursive: true, force: true });
});

it.each([
  {
    failure: "stall",
    expectedPages: 1,
    arm: "gsw-rs",
    trace: true,
    multi: true,
    compression: "gzip",
  },
  {
    failure: "stall",
    expectedPages: 1,
    arm: "gsw-rs",
    trace: true,
    multi: true,
    compression: "none",
  },
  {
    failure: "stall",
    expectedPages: 1,
    arm: "gsw-rs",
    trace: false,
    multi: false,
  },
  {
    failure: "empty-arm",
    expectedPages: 2,
    arm: "gsw-rs",
    trace: false,
    multi: true,
  },
  {
    failure: "error",
    expectedPages: 2,
    arm: "gsw-rs",
    trace: false,
    multi: true,
  },
  {
    failure: "stall",
    expectedPages: 2,
    arm: "gsw-ts",
    trace: false,
    multi: false,
  },
])("copies row verdicts for $arm/$failure (trace=$trace, multi=$multi)", async ({
  failure,
  expectedPages,
  arm,
  trace,
  multi,
  compression,
}) => {
  const log = vi.spyOn(console, "log").mockImplementation(() => {});
  const dir = await mkdtemp(join(process.cwd(), ".local/g7x-retry-test-"));
  dirs.push(dir);
  const evidence = join(dir, "evidence");
  await mkdir(join(evidence, "nonce"), { recursive: true });
  const armsFile = join(dir, "arms.json");
  await writeFile(armsFile, '[{"name":"A"},{"name":"B"}]');
  const args = parseArgs([
    "--arm",
    arm,
    "--inputs",
    "unused.json",
    "--out",
    dir,
    "--warmup",
    "1",
    "--repeats",
    "3",
    ...(trace
      ? ["--trace-seconds", "1", "--trace-compression", compression ?? "gzip"]
      : []),
    ...(multi ? ["--windows", "1-3", "--arms-json", armsFile] : []),
  ]);
  let opened = 0;
  let original = "";
  const close = vi.fn(async () => {});
  await runRustProtocol(
    args,
    [
      {
        name: "scene-full",
        recording: "unused.rs2",
        store: null,
        transactions: 3,
        source: "test",
      },
    ],
    async () => {
      opened++;
      const raw = pageJson(
        [
          pageRow({ repeat: 0, warmup: true, watchdog: stall }),
          ...Array.from({ length: 3 }, (_, i) =>
            pageRow({
              repeat: i + 1,
              ...(multi
                ? {
                    window: 0,
                    arm: failure === "empty-arm" && i === 1 ? "B" : "A",
                    measured_s: 1,
                  }
                : {}),
              ...(i === 1
                ? failure === "error"
                  ? { error: "replay window missing" }
                  : { watchdog: stall }
                : {}),
            }),
          ),
        ],
        multi,
      );
      original = JSON.stringify(raw);
      await writeFile(
        join(
          evidence,
          "nonce",
          `bench-scene-full${arm === "gsw-ts" ? "" : "-gsw-rs"}.json`,
        ),
        original,
      );
      return {
        evaluate: async <T>(expression: string) =>
          (expression === "Date.now()"
            ? Date.now() + 50
            : { state: "done", detail: "done" }) as T,
        close,
        startTrace: async (path: string, options) => {
          expect(options).toEqual({ compression });
          return {
            path,
            stop: async () => {
              const fixture = JSON.parse(
                await readFile(
                  new URL(
                    "../test/fixtures/frame-budget.json",
                    import.meta.url,
                  ),
                  "utf8",
                ),
              );
              fixture.traceEvents.push(
                {
                  ph: "I",
                  name: "rs-bench:w:1:0:start",
                  pid: 1,
                  tid: 11,
                  ts: 1100,
                },
                {
                  ph: "I",
                  name: "rs-bench:w:1:0:end",
                  pid: 1,
                  tid: 11,
                  ts: 11100,
                },
              );
              await writeFile(path, JSON.stringify(fixture));
            },
          };
        },
      };
    },
    "http://localhost",
    "nonce",
    evidence,
    "desktop",
  );
  expect(opened).toBe(expectedPages);
  expect(close).toHaveBeenCalledTimes(expectedPages);
  const stem = `scene-full-${arm}-r1`;
  const pageFiles = (await readdir(join(dir, "g7x-pages"))).filter((name) =>
    name.endsWith(".json"),
  );
  expect(pageFiles.sort()).toEqual(
    (expectedPages === 1
      ? [`${stem}.json`]
      : [`${stem}.json`, `${stem}-rerun.json`]
    ).sort(),
  );
  for (const name of pageFiles) {
    const copied = JSON.parse(
      await readFile(join(dir, "g7x-pages", name), "utf8"),
    );
    expect(copied.clock).toEqual({
      offset_ms: expect.any(Number),
      rtt_ms: expect.any(Number),
    });
    expect(copied.results[0]).not.toHaveProperty("harness_valid");
    expect(
      copied.results
        .slice(1)
        .map((r: { harness_valid: boolean }) => r.harness_valid),
    ).toEqual([true, false, true]);
    expect(copied.results[2].harness_reasons).toEqual(
      expect.arrayContaining([
        failure === "error"
          ? "replay window missing"
          : expect.stringContaining("rAF gap(s)"),
      ]),
    );
    if (trace)
      expect(
        JSON.parse(
          await readFile(join(dir, "g7x-pages", stem, "result.json"), "utf8"),
        ),
      ).toEqual(copied);
  }
  expect(
    await readFile(
      join(
        evidence,
        "nonce",
        `bench-scene-full${arm === "gsw-ts" ? "" : "-gsw-rs"}.json`,
      ),
      "utf8",
    ),
  ).toBe(original);
  const summary = JSON.parse(
    await readFile(join(dir, "g7x-bench-desktop.json"), "utf8"),
  );
  expect(summary.results.map((r: { valid: boolean }) => r.valid)).toEqual([
    true,
    false,
    true,
  ]);
  if (arm === "gsw-rs" && expectedPages === 1) {
    expect(log.mock.calls.flat().join("\n")).toMatch(
      /gate7-bench: scene-full gsw-rs round 1: dropped 1 stalled row\(s\): repeat 2\/window (?:0|page)\/arm (?:A|gsw-rs): .*rAF gap/,
    );
  }
});

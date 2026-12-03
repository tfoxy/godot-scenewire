import { readFileSync } from "node:fs";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { join } from "node:path";
import { gzipSync } from "node:zlib";
import { afterEach, expect, it } from "vitest";
import { readTrace, type TraceEvent } from "./frame-budget";
import {
  categoryCensus,
  compareBudgets,
  filterTrace,
  recorded,
  traceCategoryCli,
} from "./frame-budget-filter";

const fixture = JSON.parse(
  readFileSync(
    new URL("../test/fixtures/frame-budget.json", import.meta.url),
    "utf8",
  ),
) as { traceEvents: TraceEvent[] };
// The analysis fixture omits categories on most events; supply realistic categories here.
function trace(windows = false) {
  const traceEvents = fixture.traceEvents.map((e) => ({
    ...e,
    cat:
      e.cat ??
      (e.ph === "M"
        ? "__metadata"
        : e.name?.startsWith("rs-bench:")
          ? "blink.user_timing"
          : e.name === "FireAnimationFrame"
            ? "devtools.timeline"
            : e.pid === 2
              ? "toplevel"
              : "viz"),
  }));
  traceEvents.push({
    ph: "X",
    cat: "unread",
    name: "ignored",
    pid: 8,
    tid: 8,
    ts: 0,
    dur: 1,
  });
  if (windows)
    for (const [suffix, ts] of [
      ["start", 1100],
      ["end", 21100],
    ] as const)
      traceEvents.push({
        ph: "I",
        cat: "blink.user_timing",
        name: `rs-bench:w:0:0:${suffix}`,
        pid: 1,
        tid: 11,
        ts,
      });
  return { traceEvents, metadata: { description: "preserve envelope" } };
}
const categories = [
  "devtools.timeline",
  "blink.user_timing",
  "toplevel",
  "viz",
];
const dirs: string[] = [];
afterEach(async () => {
  for (const dir of dirs.splice(0))
    await rm(dir, { recursive: true, force: true });
});

it("records any included category, even when another category is excluded", () => {
  expect(recorded("gpu,viz", ["viz"])).toBe(true);
  expect(recorded("gpu,viz", ["viz", "-viz", "-gpu"])).toBe(true);
  expect(recorded("gpu,viz", ["toplevel"])).toBe(false);
  expect(recorded(undefined, ["viz"])).toBe(false);
  expect(recorded("gpu", ["-gpu"])).toBe(false);
  expect(recorded("viz", ["-gpu"])).toBe(true);
});

it("requires explicit disabled-by-default categories, while ordinary wildcards work", () => {
  const disabled = "disabled-by-default-devtools.timeline.frame";
  expect(recorded("devtools.timeline", ["devtools.*"])).toBe(true);
  expect(recorded(disabled, ["*"])).toBe(false);
  expect(recorded(disabled, ["disabled-by-default-*"])).toBe(false);
  expect(recorded(disabled, [disabled])).toBe(true);
  expect(recorded(`${disabled},viz`, ["viz"])).toBe(true);
});

it("keeps metadata and a non-empty trace with the expected events in order", () => {
  const input = trace();
  const output = filterTrace(input, categories);
  expect(output.traceEvents.length).toBeGreaterThan(0);
  expect(output.traceEvents).toEqual(
    input.traceEvents.filter((e) => e.cat !== "unread"),
  );
  expect(output.metadata).toEqual(input.metadata);
  expect(filterTrace(input, ["nonexistent"]).traceEvents).toEqual(
    input.traceEvents.filter((e) => e.ph === "M"),
  );
  expect(input.traceEvents.at(-1)?.cat).toBe("unread");
});

it("counts UTF-8 serialized event bytes by exact category and each distinct single category", () => {
  const e: TraceEvent = {
    ph: "I",
    cat: "gpu,viz,gpu",
    pid: 1,
    tid: 1,
    name: "é",
  };
  const other = { ...e, cat: "viz" };
  const census = categoryCensus({ traceEvents: [e, other] });
  const bytes = Buffer.byteLength(JSON.stringify(e));
  const total = bytes + Buffer.byteLength(JSON.stringify(other));
  expect(census.totalBytes).toBe(total);
  expect(census.exact[0]).toEqual({
    category: e.cat,
    events: 1,
    bytes,
    share: bytes / total,
  });
  expect(census.single[0]).toEqual({
    category: "viz",
    events: 2,
    bytes: total,
    share: 1,
  });
  expect(census.single[1].events).toBe(1);
});

it.each([
  false,
  true,
])("compares budgets byte-for-byte (window marks: %s)", (windows) => {
  expect(compareBudgets(trace(windows), categories)).toBeNull();
  expect(
    compareBudgets(
      trace(windows),
      categories.filter((c) => c !== "viz"),
    ),
  ).toMatch(/\$.*dropped/);
  expect(
    compareBudgets(
      trace(windows),
      categories.filter((c) => c !== "devtools.timeline"),
    ),
  ).toMatch(/\$.*rAF/);
});

it("reports lost or malformed window marks instead of silently falling back", () => {
  expect(
    compareBudgets(
      trace(true),
      categories.filter((c) => c !== "blink.user_timing"),
    ),
  ).toMatch(/\$.*window/);
  const input = trace(true);
  input.traceEvents.pop();
  expect(() => compareBudgets(input, categories)).toThrow(/incomplete window/);
});

it.each([
  false,
  true,
])("filters plain/gzip input to streamed plain/gzip output (gzip: %s)", async (gzip) => {
  const dir = await mkdtemp(join(process.cwd(), ".local/category-filter-"));
  dirs.push(dir);
  const input = join(dir, gzip ? "input.json.gz" : "input.json");
  const out = join(dir, gzip ? "output.json.gz" : "output.json");
  const json = JSON.stringify(trace());
  await writeFile(input, gzip ? gzipSync(json) : json);
  expect(
    await traceCategoryCli([
      "filter",
      input,
      out,
      "--categories",
      categories.join(","),
    ]),
  ).toBe(0);
  expect(await readTrace(out)).toEqual(filterTrace(trace(), categories));
  expect((await readTrace(out)).traceEvents.length).toBeGreaterThan(2);
  if (gzip)
    expect((await readFile(out)).subarray(0, 2)).toEqual(
      Buffer.from([0x1f, 0x8b]),
    );
});

it("prints identical or the first differing path and returns the CLI exit status", async () => {
  const dir = await mkdtemp(join(process.cwd(), ".local/category-equiv-"));
  dirs.push(dir);
  const input = join(dir, "trace.json");
  await writeFile(input, JSON.stringify(trace(true)));
  const lines: string[] = [];
  const log = (line: string) => {
    lines.push(line);
  };
  expect(
    await traceCategoryCli(
      ["equiv", input, "--categories", categories.join(",")],
      log,
    ),
  ).toBe(0);
  expect(lines).toEqual(["identical"]);
  expect(
    await traceCategoryCli(
      ["equiv", input, "--categories", "devtools.timeline,toplevel,viz"],
      log,
    ),
  ).toBe(1);
  expect(lines.at(-1)).toMatch(/different at \$/);
  lines.length = 0;
  expect(await traceCategoryCli(["census", input], log)).toBe(0);
  expect(lines.join("\n")).toMatch(/exact cat.*events.*bytes.*share/s);
  expect(lines.join("\n")).toMatch(/single category.*events.*bytes.*share/s);
  expect(lines.join("\n")).toContain("%");
});

it.each([
  "",
  " ",
  ",",
  "gpu,",
  ",gpu",
  "gpu,,viz",
])("rejects empty category selections: %j", async (value) => {
  await expect(
    traceCategoryCli(["equiv", "unused", "--categories", value]),
  ).rejects.toThrow(/categories/);
});

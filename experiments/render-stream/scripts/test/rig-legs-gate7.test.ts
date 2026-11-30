import { execFileSync } from "node:child_process";
import { mkdirSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { join, relative } from "node:path";
import { expect, it, onTestFinished } from "vitest";
import { gate7Legs } from "../lib/rig-legs-gate7";

const base = [
  "--input",
  "inputs.json",
  "--rs-build",
  "build",
  "--window",
  "10-20",
];

function armsFile(contents: string) {
  const scratch = join(process.cwd(), ".local");
  mkdirSync(scratch, { recursive: true });
  const dir = mkdtempSync(join(scratch, "gate7-arms-"));
  onTestFinished(() => rmSync(dir, { recursive: true, force: true }));
  const file = join(dir, "arms.json");
  writeFileSync(file, contents);
  return relative(process.cwd(), file);
}

it("emits balanced candidate/base/base/candidate lanes and consecutive blocks", () => {
  const legs = gate7Legs([
    ...base,
    "--legs-per-arm",
    "4",
    "--block-size",
    "3",
    "--id-prefix",
    "lane",
    "--load-arm",
    'candidate={"rs_sabotage":["drop-draws"]}',
  ]);
  expect(legs.map((leg) => leg.arm)).toEqual([
    "candidate",
    "base",
    "base",
    "candidate",
    "candidate",
    "base",
    "base",
    "candidate",
  ]);
  expect(legs.map((leg) => leg.block)).toEqual([
    "lane-block-1",
    "lane-block-1",
    "lane-block-1",
    "lane-block-2",
    "lane-block-2",
    "lane-block-2",
    "lane-block-3",
    "lane-block-3",
  ]);
  expect(legs.map((leg) => leg.id)).toEqual(
    Array.from({ length: 8 }, (_, i) => `lane-${i + 1}`),
  );
  for (const leg of legs) {
    expect(leg.id).toMatch(/^[A-Za-z0-9][A-Za-z0-9._-]*$/);
    expect(leg.args.rs_sabotage).toEqual(
      leg.arm === "candidate" ? ["drop-draws"] : undefined,
    );
  }
});

it("emits each load-time candidate paired with base, including odd counts", () => {
  const legs = gate7Legs([
    ...base,
    "--legs-per-arm",
    "3",
    "--load-arm",
    'one={"extra_query":"backing=0.71"}',
    "--load-arm",
    'two={"rs_sabotage":"drop-draws"}',
  ]);
  expect(legs.map((leg) => leg.arm)).toEqual([
    "one",
    "base",
    "base",
    "one",
    "one",
    "base",
    "two",
    "base",
    "base",
    "two",
    "two",
    "base",
  ]);
});

it("uses adapter-shaped args and keeps ff with load-time query overrides", () => {
  const arms = armsFile('[{"name":"A"}]');
  const legs = gate7Legs([
    ...base,
    "--repeats",
    "2",
    "--ff",
    "--arms-json",
    arms,
    "--trace-seconds",
    "30",
    "--shot-seqs",
    "10,20",
    "--load-arm",
    'scaled={"extra_query":"backing=0.71"}',
  ]);
  expect(legs).toHaveLength(4);
  for (const leg of legs) {
    expect(leg.args).toEqual({
      input: "inputs.json",
      rs_build: "build",
      from: 10,
      to: 20,
      windows: "10-20",
      repeats: 2,
      arms_json: arms,
      trace_seconds: 30,
      shot_seqs: [10, 20],
      extra_query: leg.arm === "scaled" ? "ff=1&backing=0.71" : "ff=1",
    });
    expect(
      Number.isInteger(leg.args.from) && Number.isInteger(leg.args.to),
    ).toBe(true);
    expect(leg.args.to).toBeGreaterThanOrEqual(leg.args.from);
    expect(leg.args.repeats).toBeGreaterThan(0);
  }
});

it.each([
  undefined,
  1,
  2,
])("runs every arm for each requested cycle (%s)", (repeats) => {
  const arms = armsFile('[{"name":"A"},{"name":"B"}]');
  const legs = gate7Legs([
    ...base,
    "--arms-json",
    arms,
    ...(repeats === undefined ? [] : ["--repeats", String(repeats)]),
  ]);
  expect(legs.map((leg) => leg.args.repeats)).toEqual([
    (repeats ?? 1) * 2,
    (repeats ?? 1) * 2,
  ]);
});

it("expands each load arm using its final arms_json file", () => {
  const two = armsFile('[{"name":"A"},{"name":"B"}]');
  const three = armsFile('[{"name":"A"},{"name":"B"},{"name":"C"}]');
  const legs = gate7Legs([
    ...base,
    "--arms-json",
    two,
    "--repeats",
    "2",
    "--load-arm",
    `candidate=${JSON.stringify({ arms_json: three })}`,
  ]);
  expect(legs.map((leg) => leg.args.repeats)).toEqual([6, 4, 4, 6]);
  expect(legs.map((leg) => leg.args.arms_json)).toEqual([
    three,
    two,
    two,
    three,
  ]);
});

it("expands arms_json supplied only by a load arm", () => {
  const arms = armsFile('[{"name":"A"},{"name":"B"},{"name":"C"}]');
  const legs = gate7Legs([
    ...base,
    "--repeats",
    "2",
    "--load-arm",
    `candidate=${JSON.stringify({ arms_json: arms })}`,
  ]);
  expect(legs.map((leg) => leg.args.repeats)).toEqual([6, 2, 2, 6]);
});

it.each([
  "[]",
  "{}",
  "null",
  "invalid json",
])("rejects an arms_json file without a non-empty JSON array (%s)", (contents) => {
  const arms = armsFile(contents);
  expect(() => gate7Legs([...base, "--arms-json", arms])).toThrow(
    /arms_json.*non-empty JSON array/,
  );
});

it("rejects missing arm files, including load-arm overrides", () => {
  const missing = `${armsFile("[]")}.missing`;
  expect(() => gate7Legs([...base, "--arms-json", missing])).toThrow(
    /arms_json.*ENOENT/,
  );
  expect(() =>
    gate7Legs([
      ...base,
      "--load-arm",
      `candidate=${JSON.stringify({ arms_json: missing })}`,
    ]),
  ).toThrow(/arms_json.*ENOENT/);
});

it("preserves ff when a load arm supplies an empty query", () => {
  const legs = gate7Legs([
    ...base,
    "--ff",
    "--load-arm",
    'candidate={"extra_query":""}',
  ]);
  expect(legs.every((leg) => leg.args.extra_query === "ff=1")).toBe(true);
});

it("emits base-only legs without load arms", () => {
  const legs = gate7Legs([...base, "--legs-per-arm", "1"]);
  expect(legs).toHaveLength(1);
  expect(legs[0]).toMatchObject({
    arm: "base",
    args: { windows: "10-20", repeats: 1 },
  });
  expect(legs[0].args).not.toHaveProperty("extra_query");
});

it.each([
  ["--window", "20-10"],
  ["--window", "0-10"],
  ["--window", "1.5-10"],
  ["--window", "1-2,3-4"],
  ["--repeats", "0"],
  ["--repeats", "1.5"],
  ["--legs-per-arm", "0"],
  ["--block-size", "0"],
  ["--id-prefix", "bad/id"],
  ["--trace-seconds", "NaN"],
  ["--trace-seconds", "-1"],
  ["--trace-compression", "zip"],
  ["--load-arm", 'bad={"trace_compression":"zip"}'],
  ["--shot-seqs", "1,no"],
  ["--load-arm", "broken"],
  ["--load-arm", "bad=[]"],
  ["--load-arm", "base={}"],
  ["--load-arm", 'bad={"repeats":0}'],
  ["--load-arm", 'bad={"from":30}'],
  ["--load-arm", 'bad={"extra_query":3}'],
  ["--load-arm", 'bad={"shot_seqs":3}'],
  ["--wat", "1"],
])("rejects invalid option %s=%s", (flag, value) => {
  expect(() => gate7Legs([...base, flag, value])).toThrow();
});

it("rejects missing arguments and duplicate load-arm names", () => {
  expect(() => gate7Legs([])).toThrow();
  expect(() => gate7Legs([...base, "--trace-seconds"])).toThrow();
  expect(() =>
    gate7Legs([...base, "--load-arm", "one={}", "--load-arm", "one={}"]),
  ).toThrow();
});

it("prints only rig JSONL from the development-condition CLI", () => {
  const output = execFileSync(
    process.execPath,
    [
      "--conditions=development",
      "--import",
      "tsx",
      "experiments/render-stream/scripts/rig-legs-gate7.ts",
      ...base,
      "--legs-per-arm",
      "1",
    ],
    { encoding: "utf8" },
  );
  expect(output).toBe(
    `${JSON.stringify(gate7Legs([...base, "--legs-per-arm", "1"])[0])}\n`,
  );
});

it.each([
  "gzip",
  "none",
])("forwards trace compression %s to every leg", (compression) => {
  const legs = gate7Legs([...base, "--trace-compression", compression]);
  expect(legs.every((leg) => leg.args.trace_compression === compression)).toBe(
    true,
  );
  expect(
    gate7Legs(base).every((leg) => !("trace_compression" in leg.args)),
  ).toBe(true);
});

it("allows a load arm to override trace compression", () => {
  const legs = gate7Legs([
    ...base,
    "--trace-compression",
    "gzip",
    "--load-arm",
    'plain={"trace_compression":"none"}',
  ]);
  for (const leg of legs)
    expect(leg.args.trace_compression).toBe(
      leg.arm === "plain" ? "none" : "gzip",
    );
});

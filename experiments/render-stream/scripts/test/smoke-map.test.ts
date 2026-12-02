import { execFileSync } from "node:child_process";
import { fileURLToPath } from "node:url";
import { expect, it } from "vitest";

const repo = fileURLToPath(new URL("../../../../", import.meta.url));
const planner = fileURLToPath(new URL("../lib/smoke-plan.py", import.meta.url));
const map = fileURLToPath(new URL("../smoke-map.json", import.meta.url));

it.each([
  "experiments/render-stream/scripts/lib/scratch-dir.ts",
  "experiments/render-stream/scripts/lib/scratch-dir.test.ts",
  "experiments/render-stream/scripts/lib/self-test-temp.test.ts",
])("limits scratch tooling validation to pure and package tests: %s", (path) => {
  const plan = JSON.parse(
    execFileSync("python3", [planner, "--map", map, "--repo", repo, path], {
      encoding: "utf8",
    }),
  ) as { unmatched: string[]; targets: string[] };
  expect(plan.unmatched).toEqual([]);
  expect(plan.targets).toEqual(["pnpm-test", "pure"]);
});

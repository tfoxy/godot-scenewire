import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";
import { describe, expect, it } from "vitest";
import { readEarlyGlobals, wrongColours } from "../lib/early-globals";

const expected = fileURLToPath(
  new URL(
    "../../fixtures/canvas-inputs/early-globals/expected.json",
    import.meta.url,
  ),
);

const runner = fileURLToPath(
  new URL("../run-native-globals.sh", import.meta.url),
);

describe("early globals checks", () => {
  it.each([
    ["no recording", []],
    ["three arguments", ["recording", "/out", "more"]],
    ["an option for the out directory", ["recording", "--sabotage"]],
  ])("the native replay refuses %s", (_, args) => {
    const run = spawnSync("bash", [runner, ...args], { encoding: "utf8" });
    expect(run.stderr).toContain("usage: run-native-globals.sh");
    expect(run.status).toBe(2);
  });

  it("reads each area's middle and the patched area", async () => {
    const { spots, beforePatch, afterPatch, tolerance } =
      await readEarlyGlobals(expected);
    expect(tolerance).toBe(1);
    expect(spots[0]).toEqual({
      name: "color",
      x: 40,
      y: 40,
      rgb: [191, 64, 128],
    });
    expect(afterPatch).toBe(spots[0]);
    expect(beforePatch.rgb).toEqual([64, 128, 191]);
  });

  it("accepts a colour within the tolerance and names a wrong one", async () => {
    const { spots, beforePatch, afterPatch, tolerance } =
      await readEarlyGlobals(expected);
    const right = spots.map((s) => [...s.rgb, 255]);
    expect(wrongColours(spots, right, tolerance)).toEqual([]);
    const near = spots.map((s) => [s.rgb[0] + 1, s.rgb[1], s.rgb[2]]);
    expect(wrongColours(spots, near, tolerance)).toEqual([]);
    // The patch that did not arrive.
    expect(wrongColours([afterPatch], [beforePatch.rgb], tolerance)).toEqual([
      "color: [64,128,191], not [191,64,128]",
    ]);
    expect(wrongColours([afterPatch], [[193, 64, 128]], tolerance)).toEqual([
      "color: [193,64,128], not [191,64,128]",
    ]);
    expect(wrongColours([afterPatch], [], tolerance)).toHaveLength(1);
  });
});

// The checks of the early-load globals scene (fixtures/canvas-inputs/early-globals), shared by the
// browser client's replay and the native receiver's.
import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import type { Rgb } from "./canvas-mips-checks";

/** A pixel that must have a colour. */
export interface Spot {
  name: string;
  x: number;
  y: number;
  rgb: Rgb;
}

/** The frame at which early-globals/globals.gd changes only `rs_color`. */
export const PATCH_FRAME = 39;
/** The `color` area's colour until then. */
const BEFORE_PATCH: Rgb = [64, 128, 191];

export interface EarlyGlobals {
  tolerance: number;
  /** The middle of every area, with its colour after the last change. */
  spots: Spot[];
  /** The `color` area in the frame before `PATCH_FRAME`, and in that frame. */
  beforePatch: Spot;
  afterPatch: Spot;
}

export async function readEarlyGlobals(path: string): Promise<EarlyGlobals> {
  const expected = JSON.parse(await readFile(path, "utf8")) as {
    tolerance: number;
    areas: Array<{
      name: string;
      rect: [number, number, number, number];
      rgb: Rgb;
    }>;
  };
  const spots: Spot[] = expected.areas.map(({ name, rect, rgb }) => ({
    name,
    x: rect[0] + Math.floor(rect[2] / 2),
    y: rect[1] + Math.floor(rect[3] / 2),
    rgb,
  }));
  const color = spots.find((s) => s.name === "color");
  assert.ok(color, "expected.json has no color area");
  return {
    tolerance: expected.tolerance,
    spots,
    beforePatch: { ...color, rgb: BEFORE_PATCH },
    afterPatch: color,
  };
}

/** One line per spot whose colour, `seen[i]` for `spots[i]`, is more than `tolerance` off in a
 * channel. A spot without a seen colour is wrong. */
export function wrongColours(
  spots: readonly Spot[],
  seen: ReadonlyArray<ReadonlyArray<number>>,
  tolerance: number,
): string[] {
  return spots.flatMap(({ name, rgb }, at) => {
    const got = seen[at]?.slice(0, 3) ?? [];
    return rgb.every(
      (v, i) => Math.abs(v - (got[i] ?? Number.NaN)) <= tolerance,
    )
      ? []
      : [`${name}: ${JSON.stringify(got)}, not ${JSON.stringify(rgb)}`];
  });
}

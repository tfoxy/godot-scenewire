import { describe, expect, it } from "vitest";
import type { PickSnapshot } from "../src/core";
import { pickAt, pickItemAt } from "../src/pick-walk";
import drawnProxy from "./fixtures/pick-snapshot/drawn-proxy.json";
import drawnRaised from "./fixtures/pick-snapshot/drawn-raised.json";
import drawnSingular from "./fixtures/pick-snapshot/drawn-singular.json";
import drawnUnfiltered from "./fixtures/pick-snapshot/drawn-unfiltered.json";
import tree from "./fixtures/pick-snapshot/tree.json";
import treeRaised from "./fixtures/pick-snapshot/tree-raised.json";

describe.each([
  ["drawn-proxy", drawnProxy],
  ["drawn-raised", drawnRaised],
  ["drawn-singular", drawnSingular],
  ["drawn-unfiltered", drawnUnfiltered],
  ["tree", tree],
  ["tree-raised", treeRaised],
] as const)("rs-core pick snapshot %s", (_name, vector) => {
  const snapshot: PickSnapshot = {
    order: vector.order === "tree" ? "tree" : "drawn",
    ratio: [vector.ratio[0], vector.ratio[1]],
    u32: Uint32Array.from(vector.u32),
    f32: Float32Array.from(vector.f32),
  };
  it.each(vector.cases)("matches rs-core at $point", ({
    point,
    pick,
    toGame,
  }) => {
    const [x, y] = point;
    expect(pickItemAt(snapshot, x, y)).toBe(pick);
    const got = pickAt(snapshot, x, y);
    if (toGame === null) {
      expect(got).toBeNull();
      return;
    }
    expect(got).toEqual({
      item: pick,
      point: { x: toGame[1], y: toGame[2] },
      drawn: { x, y },
    });
  });
});

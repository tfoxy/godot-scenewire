// biome-ignore-all lint/complexity/useLiteralKeys: TypeScript allows bracket access to private fields in tests.
import { describe, expect, it } from "vitest";
import { ITEM_WALK_LIMIT } from "../src/extensions";
import { ParentEdges } from "../src/parent-edges";

describe("ParentEdges", () => {
  it("only answers for the current generation", () => {
    const edges = new ParentEdges();
    edges.begin();
    edges.set(1, 2);
    expect(edges.get(1)).toBe(2);
    expect(edges.has(1)).toBe(true);

    edges.begin();
    expect(edges.get(1)).toBeUndefined();
    expect(edges.has(1)).toBe(false);
    expect(edges.size).toBe(0);
    expect([...edges]).toEqual([]);
  });

  it("keeps first-visit order and the last parent for each id", () => {
    const edges = new ParentEdges();
    edges.begin();
    edges.set(1, 2);
    edges.set(2, 3);

    edges.begin();
    edges.set(2, 3);
    edges.set(1, 2);
    edges.set(2, 4);

    expect(edges.size).toBe(2);
    expect(edges.keyAt(0)).toBe(2);
    expect(edges.keyAt(1)).toBe(1);
    expect([...edges.keys()]).toEqual([2, 1]);
    expect([...edges]).toEqual([
      [2, 4],
      [1, 2],
    ]);
  });

  it("distinguishes a null parent from an absent edge", () => {
    const edges = new ParentEdges();
    edges.begin();
    edges.set(1, null);

    expect(edges.get(1)).toBeNull();
    expect(edges.has(1)).toBe(true);
    expect(edges.get(2)).toBeUndefined();
    expect(edges.has(2)).toBe(false);
  });

  it("clears retained slots after exceeding the walk limit", () => {
    const edges = new ParentEdges();
    edges.begin();
    for (let id = 0; id < ITEM_WALK_LIMIT; id++) edges.set(id, null);

    edges.begin();
    expect(edges["slots"].size).toBe(ITEM_WALK_LIMIT);
    edges.set(ITEM_WALK_LIMIT, 0);
    expect(edges.get(ITEM_WALK_LIMIT)).toBe(0);

    edges.begin();
    expect(edges["slots"].size).toBe(0);
    expect(edges["parents"]).toHaveLength(0);
    expect(edges["generations"]).toHaveLength(0);
    expect(edges["order"]).toHaveLength(0);
    expect(edges.has(ITEM_WALK_LIMIT)).toBe(false);
    edges.set(ITEM_WALK_LIMIT, null);
    expect([...edges]).toEqual([[ITEM_WALK_LIMIT, null]]);
  });

  it("keeps storage stable across 1,000 refills of the same 200 ids", () => {
    const edges = new ParentEdges();
    for (let generation = 0; generation < 1_000; generation++) {
      edges.begin();
      for (let id = 0; id < 200; id++) edges.set(id, generation);
    }

    expect(edges.size).toBe(200);
    expect(edges.get(199)).toBe(999);
    expect(edges["slots"].size).toBe(200);
    expect(edges["parents"]).toHaveLength(200);
    expect(edges["generations"]).toHaveLength(200);
    expect(edges["order"]).toHaveLength(200);

    edges.begin();
    expect(edges.size).toBe(0);
    expect(edges["slots"].size).toBe(200);
    expect(edges["parents"]).toHaveLength(200);
    expect(edges["generations"]).toHaveLength(200);
    expect(edges["order"]).toHaveLength(200);
  });
});

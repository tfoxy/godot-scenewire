// ResourceMemory: the limit, the use order and the buffers it holds.

import { describe, expect, it } from "vitest";
import { holds, keep, ResourceMemory, recall } from "../src/resource-memory";

const file = (n: number, fill = 1) => new Uint8Array(n).fill(fill);

describe("ResourceMemory", () => {
  it("keeps a body that covers its buffer without copying it", () => {
    const memory = new ResourceMemory({ maxBytes: 100 });
    const body = file(4);
    memory[keep]("a", body);
    expect(memory[recall]("a")).toBe(body.buffer);
    expect(memory.bytes).toBe(4);
  });

  it("copies a partial view, so the rest of its buffer is not held", () => {
    const memory = new ResourceMemory({ maxBytes: 100 });
    const whole = new Uint8Array([9, 1, 2, 3, 9]);
    memory[keep]("a", whole.subarray(1, 4));
    const held = memory[recall]("a") as ArrayBuffer;
    expect([...new Uint8Array(held)]).toEqual([1, 2, 3]);
    expect(held).not.toBe(whole.buffer);
    expect(memory.bytes).toBe(3);
  });

  it("drops the least recently used files above the limit", () => {
    const memory = new ResourceMemory({ maxBytes: 10 });
    memory[keep]("a", file(4));
    memory[keep]("b", file(4));
    memory[recall]("a"); // b is now the oldest
    memory[keep]("c", file(4));
    expect(["a", "b", "c"].map((h) => memory[holds](h))).toEqual([
      true,
      false,
      true,
    ]);
    expect(memory.bytes).toBe(8);
    memory[keep]("d", file(10));
    expect(["a", "c", "d"].map((h) => memory[holds](h))).toEqual([
      false,
      false,
      true,
    ]);
    expect(memory.bytes).toBe(10);
  });

  it("does not keep a file over the limit, and evicts nothing for it", () => {
    const memory = new ResourceMemory({ maxBytes: 10 });
    memory[keep]("a", file(4));
    memory[keep]("big", file(11));
    expect(memory[holds]("big")).toBe(false);
    expect(memory[holds]("a")).toBe(true);
    expect(memory.bytes).toBe(4);
  });

  it("counts a hash once", () => {
    const memory = new ResourceMemory({ maxBytes: 10 });
    const first = file(4);
    memory[keep]("a", first);
    memory[keep]("a", file(4));
    expect(memory.bytes).toBe(4);
    expect(memory[recall]("a")).toBe(first.buffer);
  });

  it.each([holds, recall])("forgets a body that was detached", (ask) => {
    const memory = new ResourceMemory({ maxBytes: 10 });
    const body = file(4);
    memory[keep]("a", body);
    structuredClone(body.buffer, { transfer: [body.buffer] });
    expect(memory[ask]("a")).toBeFalsy();
    expect(memory.bytes).toBe(0);
  });

  it("frees everything on clear and can be filled again", () => {
    const memory = new ResourceMemory({ maxBytes: 10 });
    memory[keep]("a", file(4));
    memory[keep]("b", file(4));
    memory.clear();
    expect(memory.bytes).toBe(0);
    expect(memory[holds]("a")).toBe(false);
    memory[keep]("a", file(4));
    expect(memory.bytes).toBe(4);
  });

  it("refuses a limit that is not a length", () => {
    for (const maxBytes of [-1, Number.NaN, undefined, "1"])
      expect(
        () => new ResourceMemory({ maxBytes: maxBytes as number }),
      ).toThrow(TypeError);
    expect(() => new ResourceMemory({ maxBytes: 0 })).not.toThrow();
  });
});

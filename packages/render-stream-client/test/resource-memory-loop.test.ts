// One ResourceMemory given to one receiver after the other, through the stream loop.

import { describe, expect, it } from "vitest";
import { createRecorder } from "../src/recorder";
import { holds, ResourceMemory, recall } from "../src/resource-memory";
import { FakeCore, flush, harness, session, tx } from "./fakes";

const NAME = "ab".repeat(32);

/** A receiver that accepted one transaction needing `NAME`. */
async function receiver(
  options: Parameters<typeof harness>[1],
  core = new FakeCore(),
) {
  const h = harness(2, options, core);
  h.loop.connect();
  h.last().on.open();
  h.last().on.message(session());
  h.last().on.message(tx(1, [NAME]));
  h.clock.frame();
  return h;
}

const applied = async (h: Awaited<ReturnType<typeof receiver>>) => {
  for (let i = 0; i < 3; i++) {
    await flush();
    h.clock.frame();
  }
  expect(h.loop.stats().applied).toBe(1);
};

describe("a resource memory across receivers", () => {
  it("answers the second receiver with no request", async () => {
    const resourceMemory = new ResourceMemory({ maxBytes: 1000 });
    const first = await receiver({ resourceMemory });
    first.last().gets[0].resolve(200);
    await applied(first);
    expect(resourceMemory.bytes).toBe(4);
    expect(first.loop.stats()).toMatchObject({
      resourceMemoryHits: 0,
      resourceMemoryHitBytes: 0,
    });
    first.loop.dispose();

    const second = await receiver({ resourceMemory });
    await applied(second);
    expect(second.last().gets).toEqual([]);
    expect(second.core.calls).toContain(`stage ${NAME}`);
    expect(second.loop.stats()).toMatchObject({
      resourceMemoryHits: 1,
      resourceMemoryHitBytes: 4,
    });
  });

  it("asks again without one", async () => {
    const first = await receiver({});
    first.last().gets[0].resolve(200);
    await applied(first);
    const second = await receiver({});
    expect(second.last().gets).toHaveLength(1);
    expect(second.loop.stats()).not.toHaveProperty("resourceMemoryHits");
  });

  it("gives a recording its own copy, on the first fetch and on a held file", async () => {
    const resourceMemory = new ResourceMemory({ maxBytes: 1000 });
    for (const first of [true, false]) {
      const recorder = createRecorder({});
      const h = await receiver({ resourceMemory, recorder });
      if (first) h.last().gets[0].resolve(200);
      await applied(h);
      const recorded = recorder.export().resources.get(NAME) as Uint8Array;
      expect(recorded.byteLength).toBe(4);
      expect(recorded.buffer).not.toBe(resourceMemory[recall](NAME));
      structuredClone(recorded.buffer, {
        transfer: [recorded.buffer as ArrayBuffer],
      });
      expect(resourceMemory[recall](NAME)?.byteLength).toBe(4);
    }
  });

  it.each([
    "staged",
    "invalid",
    "failed",
  ] as const)("keeps a transcoded file by its check: %s", async (kind) => {
    const resourceMemory = new ResourceMemory({ maxBytes: 1000 });
    const core = Object.assign(new FakeCore(), {
      isKtx2: () => true,
      stageKtx2: async () =>
        kind === "staged"
          ? { kind, texture: { level0Bytes: 4, format: "RGBA8" } }
          : { kind, error: "no" },
    });
    const h = await receiver(
      { resourceMemory, textureTranscoder: {} as never },
      core,
    );
    h.last().gets[0].resolve(200);
    for (let i = 0; i < 3; i++) {
      await flush();
      h.clock.frame();
    }
    expect(resourceMemory[holds](NAME)).toBe(kind === "staged");
  });
});

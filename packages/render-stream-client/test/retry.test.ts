import { describe, expect, it } from "vitest";
import type { CoreMessage, Needed } from "../src/core";
import { ENDPOINT, FakeCore, flush, harness, msg, session, tx } from "./fakes";

function setup(
  resourceHints = true,
  hold = 10000,
  creditWindow: 1 | 2 = 2,
  needed: Needed[] = [{ hash: "a", kind: 0 }],
  core = new FakeCore(),
) {
  const h = harness(
    creditWindow,
    {
      resourceHints,
      resourceHoldMs: hold,
      applyOn: "frame",
      clientFlipbooks: needed.some((n) => n.flipbookOnly),
    },
    core,
    { ...ENDPOINT, protocol: 24 },
  );
  h.loop.connect();
  const t = h.last();
  t.on.open();
  t.on.message(session(creditWindow));
  t.on.message(
    msg({ kind: "transaction", seq: 1, frame: 1, full: true, needed }),
  );
  h.clock.frame();
  return { ...h, t };
}

// Frame() advances 16.7 ms; place the callback exactly at the requested loop-clock time.
function frameAt(h: ReturnType<typeof setup>, at: number) {
  h.clock.t = at - 16.7;
  h.clock.frame();
}

async function exhaustFast(h: ReturnType<typeof setup>) {
  for (const [i, delay] of [250, 500, 1000].entries()) {
    const at = h.clock.t;
    h.t.gets[i].resolve(503);
    await flush();
    frameAt(h, at + delay);
  }
  h.t.gets[3].resolve(503);
  await flush();
  h.clock.frame();
}

describe("proof GET priority", () => {
  it.each([
    true,
    false,
  ])("serves later folded textures before queued proofs (hints %s)", async (hints) => {
    const h = setup(hints);
    const needed = [
      ...["a", "b", "c", "d"].map((hash) => ({ hash, kind: 0 })),
      { hash: "proof1", kind: 4 },
      { hash: "proof2", kind: 4 },
    ];
    h.t.on.message(
      msg({ kind: "transaction", seq: 2, frame: 2, full: false, needed }),
    );
    h.clock.frame();
    expect(h.t.gets).toHaveLength(4);
    h.t.on.message(
      msg({
        kind: "transaction",
        seq: 3,
        frame: 3,
        full: false,
        needed: [
          ...needed,
          { hash: "texture1", kind: 0 },
          { hash: "texture2", kind: 0 },
        ],
      }),
    );
    for (let i = 0; i < 4; i++) {
      h.t.gets[i].resolve(200);
      await flush();
      h.clock.frame();
    }
    expect(h.t.gets.map((g) => g.path.split("/").at(-1))).toEqual([
      "a",
      "b",
      "c",
      "d",
      "texture1",
      "texture2",
      "proof1",
      "proof2",
    ]);
    h.loop.dispose();
  });

  it("keeps a reintroduced proof behind a later folded texture", async () => {
    const p = { hash: "p", kind: 4 };
    const h = setup(true, 100, 2, [p]);
    h.clock.frame(100);
    expect(h.core.calls).toContain("draw 1");
    h.core.unnamed.add("p");
    h.t.on.message(tx(2, ["b", "d", "e"]));
    h.clock.frame();
    h.core.unnamed.delete("p");
    const drawing = ["b", "d", "e"].map((hash) => ({ hash, kind: 0 }));
    h.t.on.message(
      msg({
        kind: "transaction",
        seq: 3,
        frame: 3,
        full: false,
        needed: [...drawing, p],
      }),
    );
    h.t.gets[0].resolve(404);
    await flush();
    h.clock.frame();
    h.t.on.message(
      msg({
        kind: "transaction",
        seq: 4,
        frame: 4,
        full: false,
        needed: [...drawing, p, { hash: "c", kind: 0 }],
      }),
    );
    h.clock.frame();
    expect(h.t.gets.map((g) => g.path.split("/").at(-1))).toEqual([
      "p",
      "b",
      "d",
      "e",
      "c",
    ]);
    h.t.gets[1].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.t.gets[5].path).toMatch(/\/p$/);
    h.loop.dispose();
  });
});

describe("temporary GET retry", () => {
  it.each([
    true,
    false,
  ])("retries at 250/500/1000 ms and stages a later success (hints %s)", async (hints) => {
    const h = setup(hints);
    for (const [i, delay] of [250, 500, 1000].entries()) {
      const failedAt = h.clock.t;
      h.t.gets[i].resolve(503);
      await flush();
      frameAt(h, failedAt + delay - 1);
      expect(h.t.gets).toHaveLength(i + 1);
      expect(h.loop.stats().resources?.found).toBe(0);
      frameAt(h, failedAt + delay);
      expect(h.t.gets).toHaveLength(i + 2);
      expect(h.loop.stats().getRetries).toBe(hints ? i + 1 : undefined);
    }
    h.t.gets[3].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("apply 1");
    expect(h.core.calls.indexOf("provide")).toBeLessThan(
      h.core.calls.indexOf("apply 1"),
    );
    expect(h.loop.stats().resources?.found).toBe(0);
    h.loop.dispose();
  });

  it("reports unavailable after three retries, cancels the slow wait on leaving and resets for a new naming", async () => {
    const h = setup(true, 0);
    for (const [i, delay] of [250, 500, 1000].entries()) {
      const at = h.clock.t;
      h.t.gets[i].resolve(503);
      await flush();
      frameAt(h, at + delay);
    }
    h.t.gets[3].resolve(503);
    await flush();
    h.clock.frame();
    expect(h.loop.stats().resources).toMatchObject({
      found: 1,
      unavailable: 1,
      temporary: 1,
    });
    expect(h.loop.stats().getRetries).toBe(3);
    h.t.on.message(tx(2, ["a"]));
    frameAt(h, h.clock.t + 2200);
    expect(h.t.gets).toHaveLength(5);
    h.t.gets[4].resolve(503);
    await flush();
    h.clock.frame();
    expect(h.loop.stats().resources).toMatchObject({
      found: 1,
      unavailable: 1,
    });
    h.core.unnamed.add("a");
    h.t.on.message(tx(3));
    h.clock.frame();
    h.clock.advance(10000);
    expect(h.t.gets).toHaveLength(5);
    h.core.unnamed.delete("a");
    h.t.on.message(tx(4, ["a"]));
    h.clock.frame();
    expect(h.t.gets).toHaveLength(6);
    const at = h.clock.t;
    h.t.gets[5].resolve(503);
    await flush();
    frameAt(h, at + 250);
    expect(h.t.gets).toHaveLength(7);
    h.loop.dispose();
  });

  it("drops a retry when the accepted state no longer names it", async () => {
    const h = setup(true, 0);
    h.t.gets[0].resolve(503);
    await flush();
    h.clock.frame();
    h.core.unnamed.add("a");
    h.t.on.message(tx(2));
    h.clock.frame();
    frameAt(h, 2000);
    expect(h.t.gets).toHaveLength(1);
    expect(h.loop.stats().resources?.found).toBe(0);
    expect(h.loop.stats().getRetries).toBe(0);
    h.loop.dispose();
  });

  it("does not bypass the backoff when a newer transaction needs the same hash", async () => {
    const h = setup(true, 0);
    const at = h.clock.t;
    h.t.gets[0].resolve(503);
    await flush();
    h.t.on.message(tx(2, ["a"]));
    h.clock.frame();
    expect(h.t.gets).toHaveLength(1);
    frameAt(h, at + 250);
    expect(h.t.gets).toHaveLength(2);
    h.loop.dispose();
  });

  it("keeps the hints-off window-1 backoff across supersession", async () => {
    const h = setup(false, 10000, 1);
    h.core.rebuildNeeded = [{ hash: "a", kind: 0 }];
    const at = h.clock.t;
    h.t.gets[0].resolve(503);
    await flush();
    h.t.on.message(tx(2, ["a"]));
    h.clock.frame();
    expect(h.t.gets).toHaveLength(1);
    frameAt(h, at + 249);
    expect(h.t.gets).toHaveLength(1);
    frameAt(h, at + 250);
    expect(h.t.gets).toHaveLength(2);
    h.t.gets[1].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("apply 2");
    expect(h.loop.stats().getRetries).toBeUndefined();
    h.loop.dispose();
  });

  it("keeps slow hints-off window-1 retries across repeated supersessions", async () => {
    const h = setup(false, 10000, 1);
    h.core.rebuildNeeded = [{ hash: "a", kind: 0 }];
    let seq = 1;
    for (const [i, delay] of [250, 500, 1000].entries()) {
      const at = h.clock.t;
      h.t.gets[i].resolve(503);
      await flush();
      h.t.on.message(tx(++seq, ["a"]));
      frameAt(h, at + delay / 2);
      expect(h.t.gets).toHaveLength(i + 1);
      h.t.on.message(tx(++seq, ["a"]));
      frameAt(h, at + delay - 1);
      expect(h.t.gets).toHaveLength(i + 1);
      frameAt(h, at + delay);
      expect(h.t.gets).toHaveLength(i + 2);
    }
    h.t.gets[3].resolve(503);
    await flush();
    h.clock.frame();
    expect(h.loop.stats().resources).toMatchObject({
      unavailable: 1,
      temporary: 1,
    });
    h.t.on.message(tx(++seq, ["a"]));
    frameAt(h, h.clock.t + 5000);
    expect(h.t.gets).toHaveLength(5);
    expect(h.loop.stats().resources?.unavailable).toBe(1);
    h.t.gets[4].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("take a");
    expect(h.loop.stats().resources?.unavailable).toBe(0);
    h.loop.dispose();
  });

  it("recovers a joining viewer when the host is busy for 30 seconds, using frame callbacks", async () => {
    const needed: Needed[] = [
      { hash: "a", kind: 0 },
      { hash: "proof", kind: 4 },
      { hash: "book", kind: 0, flipbookOnly: true },
    ];
    const h = setup(true, 0, 2, needed);
    let answered = 0;
    const answer = async (status: number) => {
      const gets = h.t.gets.slice(answered);
      expect(new Set(gets.map((g) => g.path)).size).toBe(gets.length);
      for (const g of gets) g.resolve(status);
      answered += gets.length;
      await flush();
    };
    for (const delay of [250, 500, 1000]) {
      await answer(503);
      frameAt(h, h.clock.t + delay);
    }
    await answer(503);
    h.clock.frame();
    expect(h.core.calls).toContain("draw 1");
    expect(h.loop.stats().resources).toMatchObject({
      found: 3,
      temporary: 3,
      unavailable: 3,
    });
    expect(answered).toBe(12);
    // A paused page resumes its due demand on the first returning frame.
    h.clock.frame(1999);
    expect(h.t.gets).toHaveLength(12);
    h.clock.advance(201);
    expect(h.t.gets).toHaveLength(12);
    h.clock.frame();
    expect(h.t.gets).toHaveLength(15);
    await answer(503);
    h.clock.frame();
    h.clock.frame(3999);
    expect(h.t.gets).toHaveLength(15);
    h.clock.frame(401);
    expect(h.t.gets).toHaveLength(18);
    await answer(503);
    while (h.clock.t < 35000) {
      h.clock.frame(250);
      await answer(h.clock.t < 30000 ? 503 : 200);
    }
    h.clock.frame();
    for (const n of needed) expect(h.core.calls).toContain(`take ${n.hash}`);
    expect(h.core.calls).toContain("revisit 1");
    expect(h.core.calls.at(-1)).toBe("draw 1");
    expect(h.loop.stats().resources).toMatchObject({
      found: 3,
      temporary: 3,
      unavailable: 0,
    });
    expect(h.t.gets.length).toBeGreaterThan(18);
    h.loop.dispose();
  });

  it("a slow retry does not hold a later transaction for another texture", async () => {
    const h = setup(true, Infinity);
    await exhaustFast(h);
    expect(h.core.calls).toContain("apply 1");
    h.t.on.message(tx(2, ["a", "b"]));
    h.clock.frame();
    expect(h.t.gets).toHaveLength(5);
    expect(h.t.gets[4].path).toMatch(/\/b$/);
    h.t.gets[4].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("draw 2");
    h.loop.dispose();
  });

  it.each([
    404, 410, 401, 403,
  ])("a slow retry's HTTP %i is final", async (status) => {
    const h = setup(true, 0);
    await exhaustFast(h);
    h.clock.frame(2200);
    expect(h.t.gets).toHaveLength(5);
    h.t.gets[4].resolve(status);
    await flush();
    h.clock.frame();
    h.clock.advance(30000);
    h.clock.frame();
    expect(h.t.gets).toHaveLength(5);
    if (status < 404) expect(h.statuses.at(-1)?.kind).toBe("failed");
    else
      expect(h.loop.stats().resources).toMatchObject({
        unavailable: 1,
        missing: 1,
      });
    h.loop.dispose();
  });

  it.each([
    "dispose",
    "reconnect",
  ])("cancels the slow retry wait on %s", async (op) => {
    const h = setup(true, 0);
    await exhaustFast(h);
    if (op === "dispose") h.loop.dispose();
    else {
      h.t.on.close(1006, "lost");
      // A hidden page has not yet processed the close at a frame callback.
      h.clock.advance(30000);
      h.clock.frame();
    }
    h.clock.advance(30000);
    expect(h.t.gets).toHaveLength(4);
    h.loop.dispose();
  });

  it.each([
    false,
    true,
  ])("does not let an older naming's slow GET failure suppress a new naming (intervening frame %s)", async (interveningFrame) => {
    const h = setup(true, 0);
    await exhaustFast(h);
    h.clock.frame(2200);
    expect(h.t.gets).toHaveLength(5);
    h.core.unnamed.add("a");
    h.t.on.message(tx(2));
    if (interveningFrame) h.clock.frame();
    h.core.unnamed.delete("a");
    h.t.on.message(tx(3, ["a"]));
    h.clock.frame();
    expect(h.t.gets).toHaveLength(5);
    h.t.gets[4].resolve(404);
    await flush();
    h.clock.frame();
    h.clock.frame();
    expect(h.t.gets).toHaveLength(6);
    h.t.gets[5].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("take a");
    expect(h.loop.stats().resources).toMatchObject({
      found: 1,
      unavailable: 0,
      missing: 0,
    });
    h.loop.dispose();
  });

  it("drops a hints-off window-1 retry without an unavailable finding when superseded out", async () => {
    const h = setup(false, 10000, 1);
    h.t.gets[0].resolve(503);
    await flush();
    h.core.unnamed.add("a");
    h.t.on.message(tx(2));
    h.clock.frame();
    frameAt(h, 2000);
    expect(h.t.gets).toHaveLength(1);
    expect(h.loop.stats().resources).toMatchObject({
      unavailable: 0,
      found: 0,
    });
    expect(h.core.calls).toContain("apply 2");
    h.loop.dispose();
  });

  it.each([404, 410, 401, 403])("never retries HTTP %i", async (status) => {
    const h = setup();
    h.t.gets[0].resolve(status);
    await flush();
    h.clock.frame();
    frameAt(h, 10000);
    expect(h.t.gets).toHaveLength(1);
    expect(h.loop.stats().getRetries).toBe(0);
    if (status < 404) expect(h.statuses.at(-1)?.kind).toBe("failed");
    else {
      h.t.on.message(tx(2, ["a"]));
      h.clock.frame();
      h.clock.advance(30000);
      h.clock.frame();
      expect(h.t.gets).toHaveLength(1);
      expect(h.loop.stats().resources).toMatchObject({
        missing: 1,
        unavailable: 1,
      });
    }
    h.loop.dispose();
  });

  it("retries a folded payload still named by the accepted state", async () => {
    const h = setup();
    h.t.on.message(tx(2, ["b"]));
    h.clock.frame();
    const at = h.clock.t;
    h.t.gets[0].resolve(503);
    h.t.gets[1].resolve(200);
    await flush();
    frameAt(h, at + 250);
    expect(h.t.gets.map((g) => g.path.split("/").at(-1))).toEqual([
      "a",
      "b",
      "a",
    ]);
    h.t.gets[2].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("take a");
    expect(h.core.calls).toContain("apply 2");
    h.loop.dispose();
  });

  it("retries a resident payload during context restore", async () => {
    const h = setup(true, 0);
    h.t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    h.loop.contextLost();
    h.core.missing = ["a"];
    h.loop.contextRestored();
    h.clock.frame();
    const at = h.clock.t;
    h.t.gets[1].resolve(503);
    await flush();
    frameAt(h, at + 249);
    expect(h.t.gets).toHaveLength(2);
    frameAt(h, at + 250);
    expect(h.t.gets).toHaveLength(3);
    h.t.gets[2].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("redraw 1");
    expect(h.loop.stats().resources?.found).toBe(0);
    expect(h.loop.stats().getRetries).toBe(1);
    h.loop.dispose();
  });

  it("redraws after an exhausted restore fetch and later recovers the unavailable texture", async () => {
    const h = setup(true, 0);
    h.t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    h.loop.contextLost();
    h.core.missing = ["a"];
    h.loop.contextRestored();
    h.clock.frame();
    for (const [i, delay] of [250, 500, 1000].entries()) {
      const at = h.clock.t;
      h.t.gets[i + 1].resolve(503);
      await flush();
      frameAt(h, at + delay);
    }
    h.t.gets[4].resolve(503);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("restore-unavailable a");
    expect(h.core.calls).toContain("redraw 1");
    expect(h.loop.stats().resources).toMatchObject({
      found: 1,
      unavailable: 1,
      recent: [{ hash: "a", reason: "temporary", restore: true }],
    });
    h.clock.frame(2200);
    expect(h.t.gets).toHaveLength(6);
    h.t.gets[5].resolve(503);
    await flush();
    h.clock.frame();
    h.clock.frame(4400);
    expect(h.t.gets).toHaveLength(7);
    h.t.gets[6].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("take a");
    expect(h.core.calls.at(-1)).toBe("draw 1");
    expect(h.loop.stats().resources).toMatchObject({
      found: 1,
      unavailable: 0,
    });
    h.loop.dispose();
  });

  it("a restore shares an outstanding demand for the same resident hash", async () => {
    const h = setup(true, Infinity);
    h.t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    h.core.staged.delete("a"); // The real core consumed the staged body on the first apply.
    h.t.on.message(tx(2, ["a"]));
    h.clock.frame();
    expect(h.t.gets).toHaveLength(2);
    h.loop.contextLost();
    h.core.missing = ["a"];
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.t.gets).toHaveLength(2);
    expect(h.core.calls).toContain("redraw 1");
    h.t.gets[1].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("draw 2");
    expect(h.t.gets).toHaveLength(2);
    h.loop.dispose();
  });

  it("uses a pending staged body only once across restore and apply", async () => {
    // The real core consumes a staged body on either provide or take.
    class SingleUseCore extends FakeCore {
      private due: string[] = [];
      override receive(data: ArrayBuffer, sessionSeen: boolean): CoreMessage {
        const m = super.receive(data, sessionSeen);
        if (m.kind === "transaction") this.due = m.needed.map((n) => n.hash);
        return m;
      }
      override deferPayload(hash: string): string | null {
        this.due.shift();
        return super.deferPayload(hash);
      }
      override provideStaged(): string | null {
        super.provideStaged();
        return this.staged.delete(this.due.shift() ?? "")
          ? null
          : "resource-unverified";
      }
      override takeStaged(hash: string): string | null {
        if (!this.staged.has(hash)) return "resource-unverified";
        return super.takeStaged(hash);
      }
    }
    const h = setup(
      true,
      Infinity,
      2,
      [{ hash: "a", kind: 0 }],
      new SingleUseCore(),
    );
    h.t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    h.t.on.message(tx(2, ["a", "b"]));
    h.clock.frame();
    // The resident a is missing from the store, and the host is busy. Its slow
    // retry recovers while b still keeps the transaction pending.
    for (const [index, delay] of [
      [1, 250],
      [3, 500],
      [4, 1000],
    ] as const) {
      const at = h.clock.t;
      h.t.gets[index].resolve(503);
      await flush();
      frameAt(h, at + delay);
    }
    h.t.gets[5].resolve(503);
    await flush();
    h.clock.frame();
    h.clock.frame(2200);
    h.t.gets[6].resolve(200);
    await flush();
    h.clock.frame(); // a is in pending.bodies, b is still in flight.
    expect(h.core.staged.has("a")).toBe(true);
    h.loop.contextLost();
    h.core.missing = ["a"];
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.t.gets).toHaveLength(7);
    expect(h.core.calls).toContain("redraw 1");
    h.t.gets[2].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("draw 2");
    expect(h.statuses.at(-1)?.kind).toBe("streaming");
    h.loop.dispose();
  });

  it.each([
    false,
    true,
  ])("a restore failure from an old naming cannot suppress a new one (backoff %s)", async (backoff) => {
    const h = setup(true, 0);
    h.t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    h.loop.contextLost();
    h.core.missing = ["a"];
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.t.gets).toHaveLength(2);
    if (backoff) {
      h.t.gets[1].resolve(503);
      await flush();
    }
    h.core.unnamed.add("a");
    h.t.on.message(tx(2));
    h.clock.frame(300);
    expect(h.t.gets).toHaveLength(2);
    h.core.unnamed.delete("a");
    h.t.on.message(tx(3, ["a"]));
    if (!backoff) {
      h.t.gets[1].resolve(404);
      await flush();
    }
    h.clock.frame();
    h.clock.frame();
    expect(h.t.gets).toHaveLength(3);
    h.t.gets[2].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("draw 3");
    expect(h.loop.stats().resources).toMatchObject({
      unavailable: 0,
      found: 0,
    });
    expect(h.statuses.at(-1)?.kind).toBe("streaming");
    h.loop.dispose();
  });

  it("a transaction folded during restore shares the restore GET", async () => {
    const h = setup(true, Infinity);
    h.core.enforceProvided = true;
    h.t.gets[0].resolve(200);
    await flush();
    h.clock.frame();
    h.t.on.message(tx(2, ["b"]));
    h.clock.frame();
    h.loop.contextLost();
    h.core.missing = ["a"];
    h.loop.contextRestored();
    h.clock.frame();
    expect(h.t.gets.map((g) => g.path.split("/").at(-1))).toEqual([
      "a",
      "b",
      "a",
    ]);
    h.t.on.message(tx(3, ["b", "a"]));
    h.t.gets[1].resolve(200);
    await flush();
    h.clock.frame();
    h.t.gets[2].resolve(200);
    await flush();
    h.clock.frame();
    h.clock.frame();
    expect(h.core.calls).toContain("draw 3");
    expect(h.t.gets).toHaveLength(3);
    expect(h.statuses.at(-1)?.kind).toBe("streaming");
    h.loop.dispose();
  });

  it("a new naming during backoff starts afresh without inheriting an old retry", async () => {
    const h = setup(true, 0);
    h.t.gets[0].resolve(503);
    await flush();
    h.core.unnamed.add("a");
    h.t.on.message(tx(2));
    h.core.unnamed.delete("a");
    h.t.on.message(tx(3, ["a"]));
    h.clock.frame();
    h.clock.frame();
    expect(h.t.gets).toHaveLength(2);
    expect(h.loop.stats().getRetries).toBe(0);
    const at = h.clock.t;
    h.t.gets[1].resolve(503);
    await flush();
    frameAt(h, at + 250);
    expect(h.t.gets).toHaveLength(3);
    expect(h.loop.stats().getRetries).toBe(1);
    h.loop.dispose();
  });

  it("clears pending retries on reconnect", async () => {
    const h = setup(true, 0);
    h.t.gets[0].resolve(503);
    await flush();
    h.clock.frame();
    h.t.on.close(1006, "lost");
    h.clock.frame();
    h.clock.advance(1000);
    const t = h.last();
    t.on.open();
    t.on.message(session());
    h.clock.frame();
    expect(h.t.gets).toHaveLength(1);
    expect(t.gets).toHaveLength(0);
    h.loop.dispose();
  });
});

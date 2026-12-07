import { describe, expect, it } from "vitest";
import { FRAME_CAP_QUIET_MS } from "../src/frame-cap";
import { clientHello, clientProtocol } from "../src/hello";
import type { LoopOptions } from "../src/loop";
import { ENDPOINT, FakeCore, flush, harness, msg, session, tx } from "./fakes";

class FlipbookCore extends FakeCore {
  ticks: { now: number; picture: boolean }[] = [];
  private index = 0;
  private anchor = 0;
  flipbookTick(now: number, picture: boolean): number {
    this.ticks.push({ now, picture });
    if (picture) {
      this.anchor = now;
      return 6;
    }
    const index = Math.floor((now - this.anchor) / 100) % 2;
    const changed = index !== this.index;
    this.index = index;
    return changed ? 7 : 6;
  }
}

function streaming(
  optIn = true,
  fetch = "http",
  resourceHoldMs = Infinity,
  options: Partial<LoopOptions> = {},
) {
  const core = new FlipbookCore();
  const h = harness(
    2,
    { clientFlipbooks: optIn, applyOn: "frame", resourceHoldMs, ...options },
    core,
    { ...ENDPOINT, protocol: 22 },
  );
  h.loop.connect();
  h.last().on.open();
  h.last().on.message(session(2, fetch));
  return {
    ...h,
    core,
    draws: () => core.calls.filter((c) => c.startsWith("draw")),
  };
}

describe("client flip-books", () => {
  it("appends the opt-in after loading previews and requires /22", () => {
    const facts = {
      protocol: 22 as const,
      creditWindow: 2 as const,
      token: null,
      backing: [640, 360] as [number, number],
      css: [640, 360] as [number, number],
      dprMilli: 1000,
      gpuFormats: "none",
      clientTweens: true,
    };
    const previews = { page: 64, region: 32 };
    const hello = clientHello({ ...facts, clientFlipbooks: true }, previews);
    expect(hello).toEqual({
      ...clientHello(facts, previews),
      client_flipbooks: true,
    });
    expect(Object.keys(hello).slice(-3)).toEqual([
      "client_tweens",
      "loading_previews",
      "client_flipbooks",
    ]);
    expect(() => clientProtocol(21, null, false, false, true)).toThrow(
      "protocol 22",
    );
  });

  it("redraws once per index change without returning extra credits", () => {
    const h = streaming();
    h.last().on.message(msg({ kind: "flipbook" }));
    h.last().on.message(tx(1));
    h.clock.frame();
    const acks = h.last().acks().slice();
    h.clock.frame(99);
    expect(h.draws()).toHaveLength(1);
    h.clock.frame(1);
    expect(h.draws()).toHaveLength(2);
    h.clock.frame(99);
    expect(h.draws()).toHaveLength(2);
    h.clock.frame(1);
    expect(h.draws()).toHaveLength(3);
    expect(h.last().acks()).toEqual(acks);
  });

  it("does no flip-book work for a client that did not opt in", () => {
    const h = streaming(false);
    h.last().on.message(tx(1));
    h.clock.frame();
    h.clock.frame(100);
    expect(h.core.ticks).toEqual([]);
    expect(h.draws()).toHaveLength(1);
  });

  it("does no animation work before an opted-in client receives a begin", () => {
    const h = streaming();
    h.last().on.message(tx(1));
    h.clock.frame();
    h.clock.frame(100);
    h.last().on.message(tx(2));
    h.clock.frame();
    h.clock.frame(100);
    expect(h.core.ticks).toEqual([]);
    expect(h.draws()).toHaveLength(2);
  });

  it("pauses animation sampling while a newer accepted picture waits", () => {
    const h = streaming();
    h.last().on.message(msg({ kind: "flipbook" }));
    h.last().on.message(tx(1));
    h.clock.frame();
    h.last().on.message(tx(2, ["bb"]));
    h.clock.frame(100);
    expect(h.core.ticks).toHaveLength(1);
    expect(h.draws()).toHaveLength(1);
  });

  it("does not hold the picture while a frame texture is fetched", async () => {
    const h = streaming();
    h.last().on.message(
      msg({
        kind: "transaction",
        seq: 1,
        frame: 1,
        full: true,
        needed: [{ hash: "aa", kind: 0, flipbookOnly: true }],
      }),
    );
    h.clock.frame();
    expect(h.last().gets).toHaveLength(1);
    expect(h.core.calls).toContain("defer aa");
    expect(h.draws()).toHaveLength(1);
    h.last().gets[0].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("revisit 1");
    expect(h.draws()).toHaveLength(2);
  });

  it.each([
    { label: "unselected", flipbookOnly: true, redraw: false },
    { label: "selected", flipbookOnly: true, redraw: true },
    { label: "captured", flipbookOnly: undefined, redraw: true },
  ])("honors core redraw decisions for a $label payload", async (leg) => {
    const h = streaming(true, "http", 0);
    h.core.revisitResult = leg.redraw;
    h.last().on.message(msg({ kind: "flipbook" }));
    h.last().on.message(
      msg({
        kind: "transaction",
        seq: 1,
        frame: 1,
        full: true,
        needed: [{ hash: "aa", kind: 0, flipbookOnly: leg.flipbookOnly }],
      }),
    );
    h.clock.frame();
    expect(h.draws()).toHaveLength(1);
    h.last().gets[0].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.core.calls).toContain("take aa");
    expect(h.core.calls).toContain("revisit 1");
    expect(h.draws()).toHaveLength(leg.redraw ? 2 : 1);
  });

  it("keeps the captured command drawable in an inline-only session", () => {
    const h = streaming(true, "none");
    h.core.enforceProvided = true;
    h.last().on.message(msg({ kind: "flipbook" }));
    h.last().on.message(
      msg({
        kind: "transaction",
        seq: 1,
        frame: 1,
        full: true,
        needed: [{ hash: "aa", kind: 0, flipbookOnly: true }],
      }),
    );
    h.clock.frame();
    expect(h.last().gets).toHaveLength(0);
    expect(h.core.calls).toContain("defer aa");
    expect(h.draws()).toHaveLength(1);
    h.last().on.message(msg({ kind: "resource" }));
    h.clock.frame();
    expect(h.core.calls).toContain("revisit 1");
  });

  it("keeps a queued apply on its scheduled slot when an inline frame arrives", () => {
    const h = streaming(true, "none", Infinity, { frameCap: "automatic" });
    h.core.revisitResult = false;
    h.last().on.message(msg({ kind: "flipbook" }));
    h.last().on.message(tx(1));
    h.clock.frame(FRAME_CAP_QUIET_MS);
    expect(h.loop.stats().frameCapEngaged).toBe(true);
    expect(h.draws()).toHaveLength(1);

    h.last().on.message(tx(2));
    h.last().on.message(msg({ kind: "resource" }));
    h.clock.frame();
    expect(h.last().acks()).toContain("applied 2");
    expect(h.draws()).toHaveLength(1);

    h.clock.frame();
    expect(h.draws()).toHaveLength(2);
    expect(h.last().acks()).toContain("submitted 2");
  });

  it("waits on a frame fetch if a later captured command needs the same payload", async () => {
    const h = streaming();
    h.last().on.message(
      msg({
        kind: "transaction",
        seq: 1,
        frame: 1,
        full: true,
        needed: [{ hash: "aa", kind: 0, flipbookOnly: true }],
      }),
    );
    h.clock.frame();
    expect(h.draws()).toHaveLength(1);
    h.last().on.message(tx(2, ["aa"]));
    h.clock.frame();
    expect(h.draws()).toHaveLength(1);
    expect(h.last().gets).toHaveLength(1);
    h.last().gets[0].resolve(200);
    await flush();
    h.clock.frame();
    expect(h.draws()).toHaveLength(2);
  });
});

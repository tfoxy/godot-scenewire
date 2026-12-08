// The extension API over the loop, against a scripted core.

import { describe, expect, it, vi } from "vitest";
import type { CoreMessage } from "../src/core";
import {
  type Affine2D,
  type ExtensionCore,
  type ExtensionFrame,
  ExtensionHost,
  type ExtensionSession,
  IDENTITY,
  ITEM_ROW_STRIDE,
  type ItemAncestryQuery,
  type ItemMetaBatch,
  type ItemQuery,
  invertAffine,
  mergeWants,
  mulAffine,
  mulAffineInto,
  QUERY_ANCESTRY,
  queryEpoch,
  queryItemRows,
  queryVisibleMany,
  type RenderStreamExtension,
} from "../src/extensions";
import { clientHello } from "../src/hello";
import { ParentEdges } from "../src/parent-edges";
import { coreItemQuery } from "../src/pointer-targets";
import { ENDPOINT, FakeCore, harness, msg, session, tx } from "./fakes";

const E13 = { ...ENDPOINT, protocol: 13 as const };

/** A scripted core with the extension calls: records carry their JSON, queries a small tree
 * (1 > 2 > 3, item 2 at (10, 20)). */
class ExtCore extends FakeCore implements ExtensionCore {
  record = "";
  removed: number[] = [];
  logRemoved = false;
  tables: { ids: number[]; vals: number[] }[] = [];
  /** The mouse filters as last copied in (id → code), and how often. */
  hitFilters = new Map<number, number>();
  hitFilterCopies = 0;
  /** The pick orders copied in, in order. */
  pickOrders: string[] = [];
  refreshes = 0;
  override receive(data: ArrayBuffer, sessionSeen: boolean): CoreMessage {
    const m = JSON.parse(new TextDecoder().decode(data)) as CoreMessage & {
      record?: unknown;
    };
    if (m.kind === "item_meta") this.record = JSON.stringify(m.record);
    return super.receive(data, sessionSeen);
  }
  override apply(seq: number): void {
    super.apply(seq);
  }
  itemMetaJson(): string {
    return this.record;
  }
  setLogRemoved(on: boolean): void {
    this.logRemoved = on;
  }
  takeRemoved(): Uint32Array {
    const r = Uint32Array.from(this.removed);
    this.removed = [];
    return r;
  }
  setOverrides(ids: Uint32Array, vals: Float32Array): void {
    this.calls.push(`overrides ${ids.length}`);
    this.tables.push({ ids: [...ids], vals: [...vals] });
  }
  refreshOverrides(): number {
    this.refreshes++;
    return 2;
  }
  queryItem(id: number): ArrayLike<number> {
    const parent = { 1: -1, 2: 1, 3: 2 }[id];
    if (parent === undefined) return [];
    const x = id >= 2 ? 10 : 0;
    const y = id >= 2 ? 20 : 0;
    return [parent, 1, 1, 1, 0, 0, 1, x, y, 1, x, y, 4, 4];
  }
  queryControlRect(id: number): ArrayLike<number> {
    return id === 2 ? [10, 20, 12, 8] : [];
  }
  querySubtreeRect(): ArrayLike<number> {
    return [0, 0, 14, 24];
  }
  itemVisible(id: number): boolean {
    return id >= 1 && id <= 3; // the whole tree is visible
  }
  queryItems(ids: ArrayLike<number>, out: Float64Array): void {
    for (let k = 0; k < ids.length; k++) {
      const f = this.queryItem(ids[k]);
      out.fill(0, k * 14, k * 14 + 14);
      if (f.length === 0) out[k * 14] = -1;
      else for (let i = 0; i < 14; i++) out[k * 14 + i] = f[i];
    }
  }
  itemsVisible(ids: ArrayLike<number>, out: Uint8Array): void {
    for (let k = 0; k < ids.length; k++)
      out[k] = this.itemVisible(ids[k]) ? 1 : 0;
  }
  epoch = 1;
  queryEpoch(): number {
    return this.epoch;
  }
  queryChildren(id: number): Uint32Array {
    return Uint32Array.from(id < 3 ? [id + 1] : []);
  }
  hitTest(x: number, y: number): number | null {
    if (x < 10 || x >= 14 || y < 20 || y >= 24) return null;
    // Item 3 is drawn over item 2 (same rect); an IGNORE item lets the point through (the
    // core's pick is rs-core's, tested there; this fake only shows the filters arrived).
    // Under "tree" (with filters) only an input item answers, children first.
    if (this.pickOrders.at(-1) === "tree" && this.hitFilters.size > 0) {
      for (const id of [3, 2, 1]) if (this.hitFilters.get(id) === 1) return id;
      return null;
    }
    for (const id of [3, 2]) if (this.hitFilters.get(id) !== 2) return id;
    return null;
  }
  setPickOrder(order: "drawn" | "tree"): void {
    this.pickOrders.push(order);
  }
  setHitFilters(ids: Uint32Array, filters: Uint8Array): void {
    this.hitFilters = new Map([...ids].map((id, k) => [id, filters[k]]));
    this.hitFilterCopies++;
  }
}

const full = {
  type: "item_meta",
  form: "full",
  grant: { fields: ["scene", "path"], groups: ["a", "b"], meta_keys: ["k"] },
  strings_from: 0,
  strings: ["res://s.tscn", ".", "Label"],
  items: [[1, 0, 1, 3, null], [2, 0, 2, 1, 2], [3]],
};
const delta = {
  type: "item_meta",
  form: "delta",
  grant: null,
  strings_from: 3,
  strings: ["Art"],
  items: [[4, 0, 3, 2, null]],
};
const meta = (record: unknown) =>
  msg({ kind: "item_meta", record } as unknown as CoreMessage);

function setup(exts: RenderStreamExtension[]) {
  const core = new ExtCore();
  const ext = new ExtensionHost(exts);
  ext.bind(core);
  const h = harness(
    2,
    { creditStage: "applied", applyOn: "frame", ext },
    core,
    E13,
  );
  h.loop.connect();
  h.last().on.open();
  h.last().on.message(session(2));
  return { ...h, core, ext };
}

describe("render-stream client extensions (TAG2)", () => {
  it("the hello is the pure hello without a request, and carries the merged one last", () => {
    const facts = {
      protocol: 13 as const,
      creditWindow: 2 as const,
      token: null,
      backing: [640, 360] as [number, number],
      css: [640, 360] as [number, number],
      dprMilli: 1000,
      gpuFormats: "none",
    };
    const pure = JSON.stringify(clientHello(facts));
    expect(JSON.stringify(clientHello({ ...facts, itemMeta: null }))).toBe(
      pure,
    );
    // An extension list with no wants asks nothing: the loop's hello is the pure one.
    const h = setup([{ id: "draw-only", beforeDraw: () => {} }]);
    expect(JSON.stringify(h.last().sent[0])).toBe(
      JSON.stringify(clientHello({ ...facts, creditStage: "applied" })),
    );
    const merged = mergeWants([
      { id: "a", wants: { fields: ["path", "scene"], groups: ["x"] } },
      {
        id: "b",
        wants: { fields: ["class"], groups: ["y", "x"], metaKeys: ["k"] },
      },
      { id: "c" },
    ]);
    expect(merged).toEqual({
      fields: ["class", "scene", "path"],
      groups: ["x", "y"],
      meta_keys: ["k"],
    });
    const asked = setup([
      { id: "a", wants: { fields: ["scene"], groups: ["g"] } },
    ]);
    const hello = asked.last().sent[0];
    expect(Object.keys(hello).at(-1)).toBe("item_meta");
    expect(hello.item_meta).toEqual({
      fields: ["scene"],
      groups: ["g"],
      meta_keys: [],
    });
    expect(() =>
      clientHello({ ...facts, protocol: 12, itemMeta: merged }),
    ).toThrow(/13/);
  });

  it.each([
    [[], "render-stream.13", []],
    [
      [{ id: "tag1", wants: { fields: ["path"] } }],
      "render-stream.13",
      ["path"],
    ],
    [
      [{ id: "v2", wants: { fields: ["instance_id"] } }],
      "render-stream.14",
      ["instance_id"],
    ],
    [
      [{ id: "v2", wants: { fields: ["mouse_filter"] } }],
      "render-stream.14",
      ["mouse_filter"],
    ],
    [
      [
        {
          id: "v2",
          wants: { fields: ["mouse_filter", "path", "instance_id", "class"] },
        },
      ],
      "render-stream.14",
      ["class", "path", "instance_id", "mouse_filter"],
    ],
  ] as const)("offers one protocol for extensions %j", (extensions, offer, fields) => {
    const h = setup([...extensions]);
    expect(h.last().subprotocol).toBe(offer);
    expect(h.last().sent[0].protocol).toBe(offer.replace(".", "/"));
    expect(h.last().sent[0].item_meta).toEqual(
      fields.length
        ? {
            fields,
            groups: [],
            meta_keys: [],
          }
        : undefined,
    );
    h.loop.dispose();
  });

  it("offers an explicit /14 endpoint even without wants", () => {
    const h = harness(2, {}, new FakeCore(), { ...E13, protocol: 14 });
    h.loop.connect();
    h.last().on.open();
    expect(h.last().subprotocol).toBe("render-stream.14");
    expect(h.last().sent[0].protocol).toBe("render-stream/14");
    h.last().on.message(session());
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(h.core.calls).toContain("draw 1");
    h.loop.dispose();
  });

  it("receipt: onSession with the grant, rows resolved, deltas appended, groups shared", () => {
    const sessions: ExtensionSession[] = [];
    const batches: ItemMetaBatch[] = [];
    const h = setup([
      {
        id: "m",
        wants: {
          fields: ["scene", "path"],
          groups: ["a", "b"],
          metaKeys: ["k"],
        },
        onSession: (s) => sessions.push(s),
        onItemMeta: (b) => batches.push(b),
      },
    ]);
    const t = h.last();
    t.on.message(meta(full));
    expect(sessions).toMatchObject([
      {
        sessionId: "s",
        streamId: "st",
        itemMeta: {
          fields: ["scene", "path"],
          groups: ["a", "b"],
          metaKeys: ["k"],
        },
      },
    ]);
    expect(batches[0].form).toBe("full");
    expect(batches[0].items[0]).toEqual({
      id: 1,
      node: true,
      scene: "res://s.tscn",
      path: ".",
      groups: ["a", "b"],
      meta: { k: null },
    });
    expect(batches[0].items[1].meta).toEqual({ k: "Label" });
    expect(batches[0].items[1].groups).toEqual(["a"]);
    expect(batches[0].items[2]).toEqual({
      id: 3,
      node: false,
      groups: [],
      meta: {},
    });
    t.on.message(tx(1));
    t.on.message(meta(delta));
    expect(batches[1].items[0].path).toBe("Art");
    expect(h.ext.query.meta(4)?.groups).toEqual(["b"]);
    // One frozen array per group mask, shared by every row with that mask.
    t.on.message(tx(2));
    t.on.message(
      meta({
        ...delta,
        strings_from: 4,
        strings: [],
        items: [[5, 0, 3, 2, null]],
      }),
    );
    expect(h.ext.query.meta(5)?.groups).toBe(h.ext.query.meta(4)?.groups);
    expect(Object.isFrozen(batches[0].items[0].groups)).toBe(true);
    // No extra acks: a record is not a transaction.
    expect(t.acks()).toEqual(["received 1", "received 2"]);
  });

  it("a refused session announces itemMeta null at its first transaction", () => {
    const sessions: ExtensionSession[] = [];
    const h = setup([
      { id: "m", wants: { groups: ["g"] }, onSession: (s) => sessions.push(s) },
    ]);
    h.last().on.message(tx(1));
    h.last().on.message(tx(2));
    expect(sessions).toMatchObject([
      { sessionId: "s", streamId: "st", itemMeta: null },
    ]);
  });

  it("removals reach onItemsRemoved at apply and leave the tables", () => {
    const removed: number[][] = [];
    const h = setup([
      {
        id: "m",
        wants: {
          fields: ["scene", "path"],
          groups: ["a", "b"],
          metaKeys: ["k"],
        },
        onItemsRemoved: (ids) => removed.push([...ids]),
        beforeDraw: (f) => f.overrides.translate(2, 0, -5),
      },
    ]);
    expect(h.core.logRemoved).toBe(true);
    const t = h.last();
    t.on.message(meta(full));
    t.on.message(tx(1));
    h.clock.frame();
    expect(h.ext.overrides.size).toBe(1);
    h.core.removed = [2, 3];
    t.on.message(tx(2));
    h.clock.frame();
    expect(removed).toEqual([[2, 3]]);
    expect(h.ext.query.meta(2)).toBeNull();
    expect(h.ext.query.meta(1)).not.toBeNull();
  });

  it("beforeDraw runs before each draw; a dirty table is copied once, a clean one never", () => {
    const frames: (number | null)[] = [];
    let lift = -119;
    const h = setup([
      {
        id: "lift",
        beforeDraw: (f) => {
          frames.push(f.seq);
          f.overrides.translate(2, 0, lift);
        },
      },
    ]);
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    expect(frames).toEqual([1]);
    expect(h.core.calls.slice(-3)).toEqual([
      "apply 1",
      "overrides 1",
      "draw 1",
    ]);
    expect(h.core.tables[0]).toEqual({
      ids: [2],
      vals: [1, 0, 0, 1, 0, -119, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0],
    });
    t.on.message(tx(2));
    h.clock.frame();
    // The same values again: nothing copied.
    expect(h.core.tables).toHaveLength(1);
    lift = -100;
    t.on.message(tx(3));
    h.clock.frame();
    expect(h.core.tables).toHaveLength(2);
    expect(h.core.refreshes).toBe(2);
  });

  it("override-redraw: 20 animated frames redraw 20 times with no transaction and no ack", () => {
    let step = 0;
    const seqs: (number | null)[] = [];
    const h = setup([
      {
        id: "anim",
        beforeDraw: (f: ExtensionFrame) => {
          seqs.push(f.seq);
          if (step < 20) {
            step++;
            f.overrides.translate(2, 0, (-119 * step) / 20);
            f.requestRedraw();
          }
        },
      },
    ]);
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    const acks = t.acks().length;
    for (let k = 0; k < 25; k++) h.clock.frame();
    expect(h.ext.redraws).toBe(20);
    expect(seqs.filter((s) => s === null)).toHaveLength(20);
    expect(t.acks()).toHaveLength(acks);
    expect(h.core.calls.filter((c) => c === "draw 1")).toHaveLength(21);
    expect(h.core.tables.at(-1)?.vals[5]).toBe(-119);
  });

  it("a session's requestRedraw wakes the loop with no transaction", () => {
    let session: ExtensionSession | null = null;
    const seqs: (number | null)[] = [];
    const h = setup([
      {
        id: "w",
        onSession: (s) => (session = s),
        beforeDraw: (f) => seqs.push(f.seq),
      },
    ]);
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    h.clock.frame();
    expect(seqs).toEqual([1]);
    (session as ExtensionSession | null)?.requestRedraw();
    h.clock.frame();
    h.clock.frame();
    expect(seqs).toEqual([1, null]);
    expect(h.ext.redraws).toBe(1);
  });

  it("a module's error is not the stream's", () => {
    const h = setup([
      {
        id: "bad",
        beforeDraw: () => {
          throw new Error("boom");
        },
      },
    ]);
    const err = console.error;
    console.error = () => {};
    try {
      h.last().on.message(tx(1));
      h.clock.frame();
    } finally {
      console.error = err;
    }
    expect(h.ext.errors).toBe(1);
    expect(h.last().acks()).toEqual(["received 1", "applied 1", "submitted 1"]);
  });

  it("the table: translate, scaleAbout, setGlobal and the effective composition", () => {
    const core = new ExtCore();
    const ext = new ExtensionHost([{ id: "x" }]);
    ext.bind(core);
    const o = ext.overrides;
    o.translate(1, 0, -10);
    o.scaleAbout(2, 2, 2, 10, 20);
    // E(3) = O(2) · O(1): nearest first.
    expect(o.effective(3)).toEqual(
      mulAffine([2, 0, 0, 2, -10, -20], [1, 0, 0, 1, 0, -10]),
    );
    // setGlobal draws item 3 at the given global transform through its ancestors' overrides.
    const want: Affine2D = [1, 0, 0, 1, 100, 50];
    o.setGlobal(3, want);
    const drawn = mulAffine(o.effective(3), ext.query.transform(3) as Affine2D);
    for (const [i, v] of drawn.entries()) expect(v).toBeCloseTo(want[i], 9);
    expect(mulAffine(invertAffine(want), want)).toEqual([1, 0, 0, 1, 0, 0]);
    o.set(1, { visible: false });
    expect(o.get(1)).toEqual({
      transform: [1, 0, 0, 1, 0, 0],
      modulate: [1, 1, 1, 1],
      visible: false,
      frozen: false,
      raise: false,
      clipOutset: [0, 0, 0, 0],
    });
    expect(() => o.translate(1, Number.NaN, 0)).toThrow(/non-finite/);
    o.clearAll();
    expect(o.size).toBe(0);
  });

  it("memoizes shared override ancestry with the table's exact multiplication order", () => {
    const ext = new ExtensionHost([]);
    const parents = new Map([
      [5, 4],
      [4, 2],
      [3, 2],
      [2, 1],
    ]);
    const parent = (id: number) => parents.get(id) ?? null;
    vi.spyOn(ext.query, "parent").mockImplementation(parent);
    ext.overrides.set(1, { transform: [0.3, 0, 0, 1, 8, 2] });
    ext.overrides.set(2, { transform: [0.2, 0, 0, 1, -3, 4] });
    ext.overrides.set(3, { transform: [0.1, 0, 0, 1, 5, 6] });

    // Read the shared suffix first so the next target exposes reassociation.
    const lookup = vi.fn(parent);
    const effective = ext.memoizedEffective(lookup);
    for (const target of [4, 5, 3])
      expect(effective(target)).toEqual(ext.overrides.effective(target));
    expect(lookup.mock.calls.flat()).toEqual([4, 2, 1, 5, 3]);
  });

  it("writes the exact affine product into reusable storage", () => {
    let seed = 1337;
    function next() {
      seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
      return seed / 0x100000000;
    }
    function component() {
      return (next() - 0.5) * 2 ** Math.floor(next() * 2047 - 1023);
    }
    function transform(): Affine2D {
      return [
        component(),
        component(),
        component(),
        component(),
        component(),
        component(),
      ];
    }
    const edges: Affine2D[] = [
      IDENTITY,
      [0, -0, 0, -0, -0, 0],
      [-0, -0, -0, -0, -0, -0],
      [NaN, 1, 2, 3, 4, 5],
      [
        Number.MAX_VALUE,
        -Number.MAX_VALUE,
        Number.MIN_VALUE,
        Infinity,
        -Infinity,
        1,
      ],
    ];
    const out: [...Affine2D] = [0, 0, 0, 0, 0, 0];
    for (const a of edges) {
      for (const b of edges) {
        mulAffineInto(out, a, b);
        expect(out).toEqual(mulAffine(a, b));
      }
    }
    for (let n = 0; n < 500; n++) {
      const a = transform();
      const b = transform();
      mulAffineInto(out, a, b);
      expect(out).toEqual(mulAffine(a, b));
    }
  });

  it("resets a reusable effective memo and folds past cached ancestors with overrides", () => {
    const ext = new ExtensionHost([]);
    const parents = new Map([
      [7, 6],
      [6, 4],
      [5, 4],
      [4, 3],
      [3, 2],
      [2, 1],
    ]);
    const parent = vi.fn((id: number) => parents.get(id) ?? null);
    vi.spyOn(ext.query, "parent").mockImplementation(parent);
    ext.overrides.set(1, { transform: [0.3, 0, 0, 1, 8, 2] });
    ext.overrides.set(3, { transform: [0.2, 0, 0, 1, -3, 4] });
    ext.overrides.set(7, { transform: [0.1, 0, 0, 1, 5, 6] });
    const memo = ext.createEffectiveMemo(parent);

    function check(targets: number[]) {
      const previous = ext.memoizedEffective((id) => parents.get(id) ?? null);
      const expected = targets.map((id) => ext.overrides.effective(id));
      parent.mockClear();
      for (const [index, id] of targets.entries()) {
        expect(memo.effective(id)).toEqual(previous(id));
        expect(memo.effective(id)).toEqual(expected[index]);
      }
    }
    check([4, 5, 6, 7]);
    expect(parent.mock.calls.flat()).toEqual([4, 3, 2, 1, 5, 6, 7]);

    parents.set(6, 1);
    ext.overrides.clear(7);
    ext.overrides.translate(6, 12, 9);
    memo.reset();
    check([7, 4, 6, 5]);
    expect(parent.mock.calls.flat()).toEqual([7, 6, 1, 4, 3, 2, 5]);
  });

  it("rereads cached parents and override products after reset", () => {
    const ext = new ExtensionHost([]);
    let parentId = 2;
    const parent = vi.fn((id: number) => (id === 1 ? parentId : null));
    const memo = ext.createEffectiveMemo(parent);
    ext.overrides.translate(2, 10, 0);
    ext.overrides.translate(3, 20, 0);
    expect(memo.effective(1)[4]).toBe(10);
    expect(memo.effective(3)[4]).toBe(20);

    parentId = 3;
    ext.overrides.translate(3, 30, 0);
    parent.mockClear();
    memo.reset();
    expect(memo.effective(1)[4]).toBe(30);
    expect(memo.effective(3)[4]).toBe(30);
    expect(parent.mock.calls).toEqual([[1], [3]]);
  });

  it("evicts memo storage after ID churn and still computes the same products", () => {
    const ext = new ExtensionHost([]);
    const memo = ext.createEffectiveMemo((id) => (id === 0 ? null : 0));
    ext.overrides.translate(0, 4, 0);
    const walkLimit = 1 << 16;
    // Inspect storage because eviction itself has no observable effect on results.
    const slotCount = () =>
      (Reflect.get(memo, "slots") as ReadonlyMap<number, number>).size;
    for (let id = 1; id <= walkLimit; id++) {
      if (id === walkLimit) {
        memo.reset();
        expect(slotCount()).toBe(walkLimit);
      }
      if (memo.effective(id)[4] !== 4)
        throw new Error(`wrong product for ${id}`);
    }
    expect(slotCount()).toBe(walkLimit + 1);
    memo.reset();
    expect(slotCount()).toBe(0);
    expect(memo.effective(walkLimit)[4]).toBe(4);
    expect(memo.effective(1)[4]).toBe(4);
  });

  it("reuses packed override buffers at the same size and sends exact lengths after shrinking", () => {
    const ext = new ExtensionHost([]);
    const core = new ExtCore();
    const setOverrides = vi.spyOn(core, "setOverrides");
    // A draw hook is unnecessary when the test changes the table directly.
    ext.bind(core);
    ext.overrides.translate(1, 10, 20);
    ext.overrides.translate(2, 30, 40);
    ext.beforeDraw(1, 10);
    ext.overrides.translate(1, 50, 60);
    ext.beforeDraw(2, 20);
    expect(setOverrides.mock.calls[1][0]).toBe(setOverrides.mock.calls[0][0]);
    expect(setOverrides.mock.calls[1][1]).toBe(setOverrides.mock.calls[0][1]);
    expect(core.tables[0].vals.slice(4, 6)).toEqual([10, 20]);
    expect(core.tables[1].vals.slice(4, 6)).toEqual([50, 60]);

    // A JavaScript caller can supply fewer components than the tuple type.
    ext.overrides.set(1, { transform: [1, 0, 0, 1] as unknown as Affine2D });
    ext.beforeDraw(3, 30);
    expect(core.tables[2].vals.slice(4, 6)).toEqual([0, 0]);

    ext.overrides.clear(1);
    ext.beforeDraw(4, 40);
    expect(core.tables[3].ids).toEqual([2]);
    expect(core.tables[3].vals).toEqual(core.tables[0].vals.slice(16));
  });

  it("keeps the override walk limit when a cached suffix would exceed it", () => {
    const ext = new ExtensionHost([]);
    const limit = 1 << 16;
    const parent = (id: number) => (id < limit ? id + 1 : null);
    vi.spyOn(ext.query, "parent").mockImplementation(parent);
    ext.overrides.translate(limit, 10, 20);
    const effective = ext.memoizedEffective(parent);
    expect(effective(1)).toEqual(ext.overrides.effective(1));
    expect(effective(0)).toEqual(IDENTITY);
    expect(effective(0)).toEqual(ext.overrides.effective(0));
  });

  it("advances the override revision only for actual removals when dropping items", () => {
    const core = new ExtCore();
    const ext = new ExtensionHost([{ id: "x", onItemsRemoved() {} }]);
    ext.bind(core);
    ext.overrides.translate(2, 10, 20);
    const beforeDrop = ext.overridesRevision();
    core.removed = [3];
    ext.applied();
    expect(ext.overridesRevision()).toBe(beforeDrop);
    core.removed = [2];
    ext.applied();
    expect(ext.overridesRevision()).toBe(beforeDrop + 1);
    expect(ext.overrides.get(2)).toBeNull();
  });

  it("advances the override revision when a session reset or disposal clears entries", () => {
    const core = new ExtCore();
    const ext = new ExtensionHost([]);
    ext.bind(core);
    ext.overrides.translate(2, 10, 20);
    const beforeSession = ext.overridesRevision();
    ext.beginSession("new-session", "stream");
    expect(ext.overridesRevision()).toBe(beforeSession + 1);
    ext.beforeDraw(null, 0);
    expect(core.tables).toEqual([]);

    ext.overrides.translate(2, 10, 20);
    const beforeDispose = ext.overridesRevision();
    ext.dispose();
    expect(ext.overridesRevision()).toBe(beforeDispose + 1);
    expect(ext.overrides.size).toBe(0);
  });

  it("setGlobal falls back to the host transform only when the display query is absent", () => {
    const host = new ExtensionHost([]);
    host.bind(new ExtCore());
    const want: Affine2D = [1, 0, 0, 1, 100, 50];
    host.overrides.translate(1, 5, 0);

    host.query.displayedTransform = () => null;
    host.overrides.setGlobal(2, want);
    expect(host.overrides.get(2)).toBeNull();

    delete host.query.displayedTransform;
    host.overrides.setGlobal(2, want);
    expect(host.overrides.get(2)?.transform).toEqual([1, 0, 0, 1, 85, 30]);
  });

  it("clipOutset packs four edges per 16-float row and set replaces it", () => {
    const h = setup([
      {
        id: "clip",
        beforeDraw: (f) => {
          f.overrides.set(2, { clipOutset: [3, 5, 7, 11] });
          f.overrides.translate(2, 10, 20);
          f.overrides.freeze(2, true);
          f.overrides.set(3, {});
        },
      },
    ]);
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(h.ext.overrides.get(2)?.clipOutset).toEqual([3, 5, 7, 11]);
    expect(h.core.tables[0]).toEqual({
      ids: [2, 3],
      vals: [
        1, 0, 0, 1, 10, 20, 1, 1, 1, 1, 1, 1, 3, 5, 7, 11, 1, 0, 0, 1, 0, 0, 1,
        1, 1, 1, 1, 0, 0, 0, 0, 0,
      ],
    });
    h.ext.overrides.set(2, {});
    expect(h.ext.overrides.get(2)?.clipOutset).toEqual([0, 0, 0, 0]);
    expect(() =>
      h.ext.overrides.set(2, { clipOutset: [0, 0, Infinity, 0] }),
    ).toThrow(/non-finite/);
  });

  it("freeze sets the frozen flag and packs it as the 12th value", () => {
    const core = new ExtCore();
    const ext = new ExtensionHost([{ id: "x" }]);
    ext.bind(core);
    const o = ext.overrides;
    o.freeze(2, true);
    expect(o.get(2)).toEqual({
      transform: [1, 0, 0, 1, 0, 0],
      modulate: [1, 1, 1, 1],
      visible: true,
      frozen: true,
      raise: false,
      clipOutset: [0, 0, 0, 0],
    });
    o.freeze(2, false);
    expect(o.get(2)?.frozen).toBe(false);
    // The packed table carries 16 floats: 6 affine (identity), 4 modulate (white), 1 visible,
    // 1 frozen, 4 clip outsets.
    const h = setup([
      { id: "f", beforeDraw: (f) => f.overrides.freeze(2, true) },
    ]);
    const t = h.last();
    t.on.message(tx(1));
    h.clock.frame();
    expect(h.core.tables[0]).toEqual({
      ids: [2],
      vals: [1, 0, 0, 1, 0, 0, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0],
    });
  });

  it("cache and freeze select one hold mode, preserving the other override values", () => {
    const core = new ExtCore();
    const ext = new ExtensionHost([{ id: "cache" }]);
    ext.bind(core);
    const o = ext.overrides;
    o.set(2, {
      transform: [1, 0, 0, 1, 12, 34],
      modulate: [0.5, 1, 0.25, 1],
      visible: false,
      clipOutset: [3, 5, 7, 11],
    });
    const before = o.get(2);
    for (const [mode, on, packed] of [
      ["cache", true, 2],
      ["freeze", true, 1],
      ["cache", true, 2],
      ["cache", false, 0],
      ["cache", true, 2],
      ["freeze", false, 0],
    ] as const) {
      o[mode](2, on);
      ext.beforeDraw(1, 0);
      expect(core.tables.at(-1)?.vals).toEqual([
        1,
        0,
        0,
        1,
        12,
        34,
        0.5,
        1,
        0.25,
        1,
        0,
        packed,
        3,
        5,
        7,
        11,
      ]);
      expect(o.get(2)).toEqual({ ...before, frozen: packed !== 0 });
    }
    o.cache(2, false);
    const copies = ext.copies;
    ext.beforeDraw(1, 0);
    expect(ext.copies).toBe(copies); // Identical values stay clean.
    o.cache(2, true);
    o.translate(2, 56, 78);
    ext.beforeDraw(1, 0);
    expect(core.tables.at(-1)?.vals[11]).toBe(2);
    o.set(2, {});
    ext.beforeDraw(1, 0);
    expect(core.tables.at(-1)?.vals[11]).toBe(0);
    o.cache(2, true);
    o.clear(2);
    ext.beforeDraw(1, 0);
    expect(core.tables.at(-1)).toEqual({ ids: [], vals: [] });
    o.cache(2, true);
    o.freeze(3, true);
    o.clearAll();
    ext.beforeDraw(1, 0);
    expect(core.tables.at(-1)).toEqual({ ids: [], vals: [] });
  });

  it("packs raise with the hold mode and preserves it across partial updates", () => {
    const core = new ExtCore();
    const host = new ExtensionHost([]);
    host.bind(core);
    const o = host.overrides;
    const draw = () => host.beforeDraw(null, 0);
    const packed = () => core.tables.at(-1)?.vals[11];

    o.set(2, { raise: true });
    draw();
    expect(o.get(2)?.raise).toBe(true);
    expect(core.tables[0].vals).toHaveLength(16);
    expect(packed()).toBe(4);
    o.set(2, { raise: true });
    draw();
    expect(host.copies).toBe(1);

    o.translate(2, 5, 10);
    o.setGlobal(2, [1, 0, 0, 1, 35, 40]);
    expect(o.get(2)?.transform).toEqual([1, 0, 0, 1, 25, 20]);
    expect(o.get(2)?.raise).toBe(true);
    o.freeze(2, true);
    draw();
    expect(packed()).toBe(5);
    o.cache(2, true);
    draw();
    expect(packed()).toBe(6);
    o.freeze(2, false);
    draw();
    expect(packed()).toBe(4);

    o.set(2, { transform: o.get(2)?.transform });
    draw();
    expect(o.get(2)?.raise).toBe(false);
    expect(packed()).toBe(0);
  });

  it("bind re-sends retained cached and frozen entries once, and an empty bind stays clean", () => {
    const ext = new ExtensionHost([{ id: "cache" }]);
    const first = new ExtCore();
    ext.bind(first);
    ext.beforeDraw(1, 0);
    expect(first.tables).toEqual([]);
    ext.overrides.cache(2, true);
    ext.overrides.freeze(3, true);
    ext.beforeDraw(1, 0);
    const next = new ExtCore();
    ext.bind(next);
    ext.beforeDraw(2, 0);
    ext.beforeDraw(2, 0);
    expect(next.tables).toEqual(first.tables);
    expect(next.refreshes).toBe(1);
    ext.overrides.clearAll();
    ext.bind(next); // A pending clear must still reach an already populated core.
    ext.beforeDraw(2, 0);
    expect(next.tables.at(-1)).toEqual({ ids: [], vals: [] });
  });

  it("invalidateStatic delegates on demand and is harmless with an older or unbound core", () => {
    const ext = new ExtensionHost([{ id: "cache" }]);
    expect(ext.overrides.invalidateStatic(2)).toBe(false);
    const core = new ExtCore();
    ext.bind(core);
    expect(ext.overrides.invalidateStatic(2)).toBe(false);
    const invalidated: number[] = [];
    Object.assign(core, {
      invalidateStatic: (id: number) => {
        invalidated.push(id);
        return true;
      },
    });
    expect(ext.overrides.invalidateStatic(2)).toBe(true);
    expect(invalidated).toEqual([2]);
    ext.beforeDraw(1, 0);
    expect(core.tables).toEqual([]);
  });

  it("two modules changing the same id warn once per pair; disjoint ids and one module never", () => {
    const warn = console.warn;
    const warnings: string[] = [];
    console.warn = (m: string) => warnings.push(m);
    try {
      const core = new ExtCore();
      let k = 0;
      const host = new ExtensionHost([
        { id: "a", beforeDraw: (f) => f.overrides.translate(2, 0, ++k) },
        { id: "b", beforeDraw: (f) => f.overrides.set(3, { visible: false }) },
      ]);
      host.bind(core);
      host.beforeDraw(1, 0);
      host.beforeDraw(2, 0);
      expect(warnings).toEqual([]);
      const clash = new ExtensionHost([
        { id: "a", beforeDraw: (f) => f.overrides.translate(2, 0, ++k) },
        { id: "b", beforeDraw: (f) => f.overrides.set(2, { visible: false }) },
      ]);
      clash.bind(core);
      clash.beforeDraw(1, 0);
      clash.beforeDraw(2, 0);
      expect(warnings).toHaveLength(2); // a -> b, then b -> a; each pair once
      expect(warnings[0]).toMatch(/"a" and "b" both write item 2/);
      expect(warnings[1]).toMatch(/"b" and "a" both write item 2/);
      // One drawing module: nothing is tracked.
      const solo = new ExtensionHost([
        {
          id: "s",
          beforeDraw: (f) => {
            f.overrides.translate(2, 0, ++k);
            f.overrides.set(2, { visible: false });
          },
        },
      ]);
      solo.bind(core);
      solo.beforeDraw(1, 0);
      expect(warnings).toHaveLength(2);
    } finally {
      console.warn = warn;
    }
  });

  it("an item read twice in one beforeDraw dispatch is one core query; outside it, each read asks", () => {
    let queries = 0;
    class Counting extends ExtCore {
      override queryItem(id: number): ArrayLike<number> {
        queries++;
        return super.queryItem(id);
      }
    }
    const core = new Counting();
    const host = new ExtensionHost([
      {
        id: "q",
        beforeDraw: (f) => {
          expect(f.query.transform(3)).toEqual([1, 0, 0, 1, 10, 20]);
          expect(f.query.rect(3)).toEqual({ x: 10, y: 20, w: 4, h: 4 });
          expect(f.query.visible(3)).toBe(true);
          expect(f.query.parent(2)).toBe(1);
        },
      },
    ]);
    host.bind(core);
    host.beforeDraw(1, 0);
    expect(queries).toBe(2); // item 3 once, item 2 once
    host.query.transform(3);
    host.query.rect(3);
    expect(queries).toBe(4);
  });

  it("mouseFilter reaches the core's pick lazily, and removed items lose theirs", () => {
    let session: ExtensionSession | null = null;
    const h = setup([
      {
        id: "filters",
        wants: { fields: ["scene", "path"] },
        onSession: (s) => {
          session = s;
        },
      },
    ]);
    const t = h.last();
    t.on.message(meta(full));
    t.on.message(tx(1));
    h.clock.frame();
    expect(h.ext.query.hitTest(11, 21)).toBe(3);
    expect(h.core.hitFilterCopies).toBe(0); // no filter: never copied
    // Not copied when set (no work until a hit test needs it), then once, packed.
    expect(session).not.toBeNull();
    session!.mouseFilter(3, "ignore");
    session!.mouseFilter(3, "ignore");
    session!.mouseFilter(2, "stop");
    session!.mouseFilter(1, "pass");
    expect(h.core.hitFilterCopies).toBe(0);
    expect(h.core.logRemoved).toBe(true); // removals must reach the filters
    expect(h.ext.query.hitTest(11, 21)).toBe(2);
    expect(h.ext.query.hitTest(12, 22)).toBe(2);
    expect([...h.core.hitFilters]).toEqual([
      [3, 2],
      [2, 1],
      [1, 1],
    ]);
    expect(h.core.hitFilterCopies).toBe(1);
    // A removed item loses its filter.
    h.core.removed = [3];
    t.on.message(tx(2));
    h.clock.frame();
    expect(h.ext.query.hitTest(11, 21)).toBe(3);
    expect([...h.core.hitFilters.keys()]).toEqual([2, 1]);
    // null clears one; a new session starts with none.
    session!.mouseFilter(3, "ignore");
    session!.mouseFilter(3, null);
    expect(h.ext.query.hitTest(11, 21)).toBe(3);
    session!.mouseFilter(3, "ignore");
    expect(h.ext.query.hitTest(11, 21)).toBe(2);
    h.ext.beginSession("s2", "st2");
    expect(h.ext.query.hitTest(11, 21)).toBe(3);
    expect(h.core.hitFilters.size).toBe(0);
    // Bad ids are ignored.
    session!.mouseFilter(-1, "ignore");
    session!.mouseFilter(1.5, "ignore");
    expect(h.ext.query.hitTest(11, 21)).toBe(3);
    expect(h.core.hitFilters.size).toBe(0);
  });

  it("pickOrder reaches the core lazily with the filters, per session, and costs nothing unset", () => {
    let session: ExtensionSession | null = null;
    const h = setup([
      {
        id: "tree",
        wants: { fields: ["scene", "path"] },
        onSession: (s) => {
          session = s;
        },
      },
    ]);
    const t = h.last();
    t.on.message(meta(full));
    t.on.message(tx(1));
    h.clock.frame();
    // No pickOrder call, no copy: the session keeps the topmost-drawn reading.
    session!.mouseFilter(3, "pass");
    expect(h.ext.query.hitTest(11, 21)).toBe(3);
    expect(h.core.pickOrders).toEqual([]);
    session!.mouseFilter(2, "stop");
    session!.mouseFilter(3, null);
    expect(h.ext.query.hitTest(11, 21)).toBe(3); // item 3 unstated counts as drawn
    // "tree": copied once, before the next hit test (not when set), unstated items pass.
    session!.pickOrder("tree");
    session!.pickOrder("tree");
    expect(h.core.pickOrders).toEqual([]);
    expect(h.ext.query.hitTest(11, 21)).toBe(2);
    expect(h.ext.query.hitTest(12, 22)).toBe(2);
    expect(h.core.pickOrders).toEqual(["tree"]);
    // Bad values are ignored; "drawn" goes back.
    (session as unknown as { pickOrder(o: string): void }).pickOrder("z");
    expect(h.ext.query.hitTest(11, 21)).toBe(2);
    session!.pickOrder("drawn");
    expect(h.ext.query.hitTest(11, 21)).toBe(3);
    expect(h.core.pickOrders).toEqual(["tree", "drawn"]);
    // A fresh core gets the order again; a new session starts at "drawn".
    session!.pickOrder("tree");
    const fresh = new ExtCore();
    h.ext.bind(fresh);
    fresh.hitFilters = new Map([[2, 1]]);
    expect(h.ext.query.hitTest(11, 21)).toBe(2);
    expect(fresh.pickOrders).toEqual(["tree"]);
    h.ext.beginSession("s2", "st2");
    h.ext.query.hitTest(11, 21);
    expect(fresh.pickOrders).toEqual(["tree", "drawn"]);
  });

  describe("item_meta v2 host filters", () => {
    const fullV2 = {
      type: "item_meta",
      form: "full",
      grant: {
        fields: ["instance_id", "mouse_filter"],
        groups: [],
        meta_keys: [],
      },
      strings_from: 0,
      strings: [],
      items: [
        [2, "18446744073709551615", 0],
        [3, "9007199254740993", 2],
      ],
    };
    const restamp = (items: (number | string | null)[][]) => ({
      ...fullV2,
      form: "delta",
      grant: null,
      items,
    });

    it("decodes inline ObjectIDs, all filter bits, nulls and no-node rows only when granted", () => {
      const h = setup([
        { id: "v2", wants: { fields: ["instance_id", "mouse_filter"] } },
      ]);
      h.last().on.message(
        meta({
          ...fullV2,
          items: [
            ...[0, 1, 2, 4, 5, 6].map((v) => [
              v + 10,
              "18446744073709551615",
              v,
            ]),
            [20, null, null],
            [21],
          ],
        }),
      );
      for (const v of [0, 1, 2, 4, 5, 6]) {
        expect(h.ext.query.meta(v + 10)).toMatchObject({
          instanceId: "18446744073709551615",
          mouseFilter: ["stop", "pass", "ignore"][v & 3],
          hasPointOverride: v >= 4,
        });
      }
      expect(h.ext.query.meta(20)).toMatchObject({
        instanceId: null,
        mouseFilter: null,
        hasPointOverride: false,
      });
      expect(h.ext.query.meta(21)).toEqual({
        id: 21,
        node: false,
        groups: [],
        meta: {},
      });
      h.last().on.message(meta(full));
      expect(h.ext.query.meta(2)).not.toHaveProperty("instanceId");
      expect(h.ext.query.meta(2)).not.toHaveProperty("mouseFilter");
      expect(h.ext.query.meta(2)).not.toHaveProperty("hasPointOverride");
    });

    it("keeps interned fields, groups and meta aligned around the inline v2 columns", () => {
      const h = setup([
        {
          id: "v2",
          wants: {
            fields: [
              "class",
              "script",
              "scene",
              "path",
              "instance_id",
              "mouse_filter",
            ],
            groups: ["input"],
            metaKeys: ["key"],
          },
        },
      ]);
      h.last().on.message(
        meta({
          ...fullV2,
          grant: {
            fields: [
              "class",
              "script",
              "scene",
              "path",
              "instance_id",
              "mouse_filter",
            ],
            groups: ["input"],
            meta_keys: ["key"],
          },
          strings: [
            "Control",
            "res://input.gd",
            "res://scene.tscn",
            "Button",
            "value",
          ],
          items: [[2, 0, 1, 2, 3, "18446744073709551615", 5, 1, 4]],
        }),
      );
      expect(h.ext.query.meta(2)).toEqual({
        id: 2,
        node: true,
        class: "Control",
        script: "res://input.gd",
        scene: "res://scene.tscn",
        path: "Button",
        instanceId: "18446744073709551615",
        mouseFilter: "pass",
        hasPointOverride: true,
        groups: ["input"],
        meta: { key: "value" },
      });
    });

    it("host values override statements; statements still apply without a v2 row", () => {
      let session!: ExtensionSession;
      const h = setup([
        {
          id: "v2",
          wants: { fields: ["mouse_filter"] },
          onSession: (s) => {
            session = s;
            s.mouseFilter(2, "ignore");
            s.mouseFilter(3, "stop");
            s.mouseFilter(1, "pass");
            s.mouseFilter(4, "stop");
            s.mouseFilter(5, "stop");
          },
        },
      ]);
      h.last().on.message(
        meta({ ...fullV2, items: [...fullV2.items, [4, null, null], [5]] }),
      );
      h.last().on.message(tx(1));
      h.clock.frame();
      expect(h.core.hitFilters).toEqual(
        new Map([
          [1, 1],
          [2, 1],
          [3, 2],
          [4, 2],
          [5, 2],
        ]),
      );
      expect(h.ext.query.hitTest(11, 21)).toBe(2);
      expect(h.core.hitFilterCopies).toBe(1);
      // Later consumer statements cannot displace a host value either.
      session.mouseFilter(2, "pass");
      session.mouseFilter(3, "ignore");
      h.clock.frame();
      h.ext.query.hitTest(11, 21);
      expect(h.core.hitFilterCopies).toBe(1);
      expect(h.core.logRemoved).toBe(true);
    });

    it("restamps reach the next frame and rebuild at most once in a frame", () => {
      const h = setup([{ id: "v2", wants: { fields: ["mouse_filter"] } }]);
      const t = h.last();
      t.on.message(meta(fullV2));
      t.on.message(tx(1));
      h.clock.frame();
      expect(h.ext.query.hitTest(11, 21)).toBe(2);
      expect(h.core.hitFilterCopies).toBe(1);
      t.on.message(
        meta(
          restamp([
            [2, "18446744073709551615", 2],
            [3, "9007199254740993", 1],
          ]),
        ),
      );
      t.on.message(tx(2));
      // Hit tests between frames use the table already copied for this frame.
      h.ext.query.hitTest(11, 21);
      h.ext.flushHitFilters();
      expect(h.core.hitFilterCopies).toBe(1);
      h.clock.frame();
      expect(h.ext.query.hitTest(11, 21)).toBe(3);
      expect(h.core.hitFilterCopies).toBe(2);
      expect(h.ext.query.meta(2)?.mouseFilter).toBe("ignore");
      expect(h.ext.query.meta(3)?.mouseFilter).toBe("pass");
      // An unchanged restamp, a clean redraw and repeated hit tests copy nothing.
      t.on.message(meta(restamp([[3, "9007199254740993", 1]])));
      t.on.message(tx(3));
      h.clock.frame();
      h.ext.beforeDraw(null, 50);
      h.ext.query.hitTest(11, 21);
      expect(h.core.hitFilterCopies).toBe(2);
    });

    it("resumes dirty host-fed copies on idle frame callbacks without a redraw", () => {
      let session!: ExtensionSession;
      const h = setup([
        {
          id: "v2",
          wants: { fields: ["mouse_filter"] },
          onSession: (s) => {
            session = s;
          },
        },
      ]);
      h.last().on.message(meta(fullV2));
      h.last().on.message(tx(1));
      h.clock.frame();
      session.mouseFilter(1, "stop");
      h.ext.query.hitTest(11, 21);
      expect(h.core.hitFilterCopies).toBe(1);
      h.clock.frame(); // no transaction and no requested redraw
      h.ext.query.hitTest(11, 21);
      expect(h.core.hitFilterCopies).toBe(2);
      expect(h.core.hitFilters.get(1)).toBe(1);
      expect(h.core.calls.filter((c) => c.startsWith("draw "))).toEqual([
        "draw 1",
      ]);
    });

    it("defaults to tree order before onSession; drawn explicitly overrides it", () => {
      const h = setup([
        {
          id: "v2",
          wants: { fields: ["mouse_filter"] },
          onSession: (s) => s.pickOrder("drawn"),
        },
      ]);
      h.last().on.message(
        meta({ ...fullV2, items: [[2, "18446744073709551615", 0]] }),
      );
      h.last().on.message(tx(1));
      h.clock.frame();
      expect(h.ext.query.hitTest(11, 21)).toBe(3); // unstated child still counts as drawn
      expect(h.core.pickOrders).not.toContain("tree");
      h.last().on.message(
        meta({ ...fullV2, items: [[2, "18446744073709551615", 0]] }),
      );
      h.last().on.message(tx(2, [], true));
      h.clock.frame();
      expect(h.ext.query.hitTest(11, 21)).toBe(3);
      expect(h.core.pickOrders).not.toContain("tree");
      expect(h.core.hitFilterCopies).toBe(1); // an identical full leaves the filter table clean
      const tree = setup([{ id: "v2", wants: { fields: ["mouse_filter"] } }]);
      tree
        .last()
        .on.message(
          meta({ ...fullV2, items: [[2, "18446744073709551615", 0]] }),
        );
      tree.last().on.message(tx(1));
      tree.clock.frame();
      expect(tree.ext.query.hitTest(11, 21)).toBe(2);
      expect(tree.core.pickOrders).toEqual(["tree"]);
      tree.ext.beginSession("s2", "st2");
      tree.ext.transaction();
      expect(tree.ext.query.hitTest(11, 21)).toBe(3);
      expect(tree.core.pickOrders).toEqual(["tree", "drawn"]);
      expect(tree.core.hitFilters.size).toBe(0);
    });

    it("full replaces host filters, removals drop both sources and a new session resets them", () => {
      const h = setup([
        {
          id: "v2",
          wants: { fields: ["mouse_filter"] },
          onSession: (s) => {
            s.mouseFilter(2, "ignore");
            s.mouseFilter(1, "stop");
          },
        },
      ]);
      h.last().on.message(meta(fullV2));
      h.last().on.message(tx(1));
      h.clock.frame();
      h.last().on.message(
        meta({ ...fullV2, items: [[3, "9007199254740993", 0]] }),
      );
      h.last().on.message(tx(2, [], true));
      h.clock.frame();
      expect(h.core.hitFilters).toEqual(
        new Map([
          [1, 1],
          [2, 2],
          [3, 1],
        ]),
      );
      h.core.removed = [1, 2, 3];
      h.last().on.message(tx(3));
      h.clock.frame();
      expect(h.core.hitFilters.size).toBe(0);
      expect(h.ext.query.meta(3)).toBeNull();
      h.ext.beginSession("s2", "st2");
      h.ext.flushHitFilters();
      expect(h.core.hitFilters.size).toBe(0);
      expect(h.core.pickOrders.at(-1)).toBe("drawn");
    });

    it("an instance-only grant keeps drawn order and consumer filter behavior", () => {
      const h = setup([
        {
          id: "instance",
          wants: { fields: ["instance_id"] },
          onSession: (s) => s.mouseFilter(2, "stop"),
        },
      ]);
      h.last().on.message(
        meta({
          ...fullV2,
          grant: { fields: ["instance_id"], groups: [], meta_keys: [] },
          items: [[2, "18446744073709551615"]],
        }),
      );
      h.last().on.message(tx(1));
      h.clock.frame();
      expect(h.ext.query.hitTest(11, 21)).toBe(3);
      expect(h.ext.query.meta(2)?.instanceId).toBe("18446744073709551615");
      expect(h.ext.query.meta(2)).not.toHaveProperty("mouseFilter");
      expect(h.core.pickOrders).toEqual([]);
    });
  });

  it("query.hitTest asks the core on demand and is null before it is bound", () => {
    const core = new ExtCore();
    const ext = new ExtensionHost([{ id: "x" }]);
    expect(ext.query.hitTest(11, 21)).toBeNull();
    ext.bind(core);
    expect(ext.query.hitTest(11, 21)).toBe(3);
    expect(ext.query.hitTest(0, 0)).toBeNull();
    // Nothing was computed by binding or by a table edit.
    ext.overrides.translate(1, 0, -10);
    expect(core.calls).toEqual([]);
  });
});

describe("render-stream client item queries (I1/I2)", () => {
  it("controlRect reads the core's Control box independently of command bounds", () => {
    const host = new ExtensionHost([]);
    expect(host.query.controlRect(2)).toBeNull();
    host.bind(new ExtCore());
    expect(host.query.controlRect(2)).toEqual({ x: 10, y: 20, w: 12, h: 8 });
    expect(host.query.rect(2)).toEqual({ x: 10, y: 20, w: 4, h: 4 });
    expect(host.query.controlRect(3)).toBeNull();
    expect(host.query.controlRect(99)).toBeNull();
    host.bind(null);
    expect(host.query.controlRect(2)).toBeNull();
  });

  /** The public calls alone, over the same core: what any hand-made `ItemQuery` gives. */
  function plain(core: ExtCore): ItemQuery {
    const host = new ExtensionHost([]);
    host.bind(core);
    const q = host.query;
    return {
      parent: q.parent,
      children: q.children,
      transform: q.transform,
      rect: q.rect,
      controlRect: q.controlRect,
      subtreeRect: q.subtreeRect,
      visible: q.visible,
      meta: q.meta,
      hitTest: q.hitTest,
    };
  }

  it("prefers the parent query and can fall back to the item row", () => {
    const core = new ExtCore();
    const queryItem = vi.spyOn(core, "queryItem");
    const queryParent = vi.fn((id: number) => (id === 3 ? 2 : null));
    const host = new ExtensionHost([]);
    host.bind(core);
    const bare = coreItemQuery(() => core);
    for (const query of [host.query, bare]) {
      expect([query.parent(3), query.parent(1), query.parent(99)]).toEqual([
        2,
        null,
        null,
      ]);
    }
    expect(queryItem.mock.calls).toEqual([[3], [1], [99], [3], [1], [99]]);

    queryItem.mockClear();
    Object.assign(core, { queryParent });
    for (const query of [host.query, bare]) {
      expect([query.parent(3), query.parent(1), query.parent(99)]).toEqual([
        2,
        null,
        null,
      ]);
    }
    expect(queryItem).not.toHaveBeenCalled();
    expect(queryParent.mock.calls).toEqual([[3], [1], [99], [3], [1], [99]]);
  });

  it("forwards ancestry queries to the currently bound core", () => {
    const core = new ExtCore();
    const host = new ExtensionHost([]);
    const query = host.query as ItemAncestryQuery;
    const ids = [3, 99];
    const out = new ParentEdges();
    expect(query[QUERY_ANCESTRY]?.(ids, out)).toBe(false);
    const queryAncestry = vi.fn(() => true);
    Object.assign(core, { queryAncestry });
    host.bind(core);
    expect(query[QUERY_ANCESTRY]?.(ids, out)).toBe(true);
    expect(queryAncestry).toHaveBeenCalledExactlyOnceWith(ids, out);
    host.bind(null);
    expect(query[QUERY_ANCESTRY]?.(ids, out)).toBe(false);
  });

  it("visible reads the core's visibility walk, not the item query", () => {
    let queries = 0;
    class Counting extends ExtCore {
      override queryItem(id: number): ArrayLike<number> {
        queries++;
        return super.queryItem(id);
      }
    }
    const host = new ExtensionHost([]);
    expect(host.query.visible(3)).toBe(false); // no core yet
    host.bind(new Counting());
    expect(host.query.visible(3)).toBe(true);
    expect(host.query.visible(99)).toBe(false);
    expect(queries).toBe(0);
  });

  it("the batch helpers answer what the single calls answer, in one core call", () => {
    let batches = 0;
    class Counting extends ExtCore {
      override queryItems(ids: ArrayLike<number>, out: Float64Array): void {
        batches++;
        super.queryItems(ids, out);
      }
      override itemsVisible(ids: ArrayLike<number>, out: Uint8Array): void {
        batches++;
        super.itemsVisible(ids, out);
      }
    }
    const core = new Counting();
    const host = new ExtensionHost([]);
    host.bind(core);
    const ids = [3, 99, 1, 2];
    const vis = queryVisibleMany(host.query, ids);
    expect([...vis]).toEqual([1, 0, 1, 1]);
    const rows = queryItemRows(host.query, ids);
    expect(batches).toBe(2);
    expect(rows).toHaveLength(ids.length * ITEM_ROW_STRIDE);
    // The fallback (a query with no batch path) reads the same rows id by id.
    const p = plain(core);
    expect([...queryVisibleMany(p, ids)]).toEqual([...vis]);
    expect([...queryItemRows(p, ids)]).toEqual([...rows]);
    expect(batches).toBe(2);
    expect([...rows.subarray(0, ITEM_ROW_STRIDE)]).toEqual([
      2, 1, 1, 1, 0, 0, 1, 10, 20, 1, 10, 20, 4, 4,
    ]);
    expect(rows[ITEM_ROW_STRIDE]).toBe(-1); // 99: no such item
    expect([
      ...rows.subarray(ITEM_ROW_STRIDE + 1, 2 * ITEM_ROW_STRIDE),
    ]).toEqual(new Array(ITEM_ROW_STRIDE - 1).fill(0));
    // A big enough `out` is reused; a short one is replaced.
    const out = new Uint8Array(8);
    expect(queryVisibleMany(host.query, ids, out)).toBe(out);
    expect(queryVisibleMany(host.query, ids, new Uint8Array(1))).toHaveLength(
      4,
    );
    const rowsOut = new Float64Array(4 * ITEM_ROW_STRIDE);
    expect(queryItemRows(host.query, ids, rowsOut)).toBe(rowsOut);
  });

  it("the epoch follows the core's, starts past the last on a new core, and is null elsewhere", () => {
    const host = new ExtensionHost([]);
    expect(queryEpoch(host.query)).toBe(0);
    const a = new ExtCore();
    host.bind(a);
    const e1 = queryEpoch(host.query)!;
    expect(queryEpoch(host.query)).toBe(e1);
    a.epoch = 5;
    const e2 = queryEpoch(host.query)!;
    expect(e2).toBeGreaterThan(e1);
    host.bind(new ExtCore()); // epoch 1 again inside the new core
    expect(queryEpoch(host.query)!).toBeGreaterThan(e2);
    expect(queryEpoch(plain(a))).toBeNull();
  });

  it("the dispatch memo keeps its own copy when the core's scratch row is overwritten", () => {
    const scratch = new Float64Array(ITEM_ROW_STRIDE);
    class Scratch extends ExtCore {
      override queryItem(id: number): ArrayLike<number> {
        const f = super.queryItem(id);
        if (f.length === 0) return f;
        scratch.set(f);
        return scratch;
      }
    }
    const core = new Scratch();
    const seen: unknown[] = [];
    const host = new ExtensionHost([
      {
        id: "m",
        beforeDraw: (f) => {
          seen.push(f.query.transform(3));
          core.queryItem(1); // another reader of the same scratch (a pointer resolver)
          seen.push(f.query.rect(3));
        },
      },
    ]);
    host.bind(core);
    host.beforeDraw(1, 0);
    expect(seen).toEqual([[1, 0, 0, 1, 10, 20], { x: 10, y: 20, w: 4, h: 4 }]);
  });
});

it("exposes the displayed tween base used by setGlobal independently of the accepted host pose", () => {
  class TweenBaseCore extends ExtCore {
    sampleX = 60;

    queryDisplayedTransform(id: number): Affine2D | null {
      return id === 2 ? [1, 0, 0, 1, this.sampleX, 20] : null;
    }
  }
  let hostTransform: Affine2D | null = null;
  const ext = new ExtensionHost([
    {
      id: "target",
      beforeDraw(frame) {
        hostTransform = frame.query.transform(2);
        const tweenBase: Affine2D = [1, 0, 0, 1, 60, 20];
        expect(frame.query.displayedTransform?.(2)).toEqual(tweenBase);
        frame.overrides.translate(1, 5, 0);
        frame.overrides.setGlobal(2, [1, 0, 0, 1, 100, 80]);
        expect(frame.query.displayedTransform?.(2)).toEqual(tweenBase);
        expect(frame.query.displayedTransform?.(99)).toBeNull();
      },
    },
  ]);
  const core = new TweenBaseCore();
  ext.bind(core);
  ext.beforeDraw(1, 0);
  expect(ext.errors).toBe(0);
  expect(hostTransform).toEqual([1, 0, 0, 1, 10, 20]);
  const table = core.tables.at(-1)!;
  const offset = table.ids.indexOf(2) * 16;
  const own = table.vals.slice(offset, offset + 6) as unknown as Affine2D;
  expect(
    mulAffine(own, mulAffine([1, 0, 0, 1, 5, 0], [1, 0, 0, 1, 60, 20])),
  ).toEqual([1, 0, 0, 1, 100, 80]);
  const epoch = queryEpoch(ext.query);
  core.sampleX = 70;
  expect(queryEpoch(ext.query)).toBe(epoch);
  expect(ext.query.displayedTransform?.(2)).toEqual([1, 0, 0, 1, 70, 20]);
});

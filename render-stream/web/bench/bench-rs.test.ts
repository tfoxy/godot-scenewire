import { afterAll, beforeAll, describe, expect, it, vi } from "vitest";
import type { GswRsModule } from "./bench-rs";
import { runOracle } from "./oracle";

let readReplayWindow: typeof import("./bench-rs").readReplayWindow;
let readStaticRoots: typeof import("./bench-rs").readStaticRoots;
beforeAll(async () => {
  // Import the real bench in idle mode, without starting wasm or touching a browser.
  vi.stubGlobal("location", { search: "?mode=idle" });
  vi.stubGlobal("document", { getElementById: () => null });
  ({ readReplayWindow, readStaticRoots } = await import("./bench-rs"));
});
afterAll(() => vi.unstubAllGlobals());

describe("cached static roots", () => {
  it("keeps default-off absent and accepts comma-separated u32 ids", () => {
    expect(readStaticRoots(new URLSearchParams())).toBeNull();
    expect(
      readStaticRoots(new URLSearchParams("static-root=5066,4294967295")),
    ).toEqual(new Uint32Array([5066, 4294967295]));
  });
  it.each([
    "",
    "1,",
    "-1",
    "1.5",
    "4294967296",
    "1,1",
    "NaN",
  ])("rejects invalid static-root %s", (value) => {
    expect(() =>
      readStaticRoots(new URLSearchParams({ "static-root": value })),
    ).toThrow(/static-root/);
  });
});

it.each([
  null,
  "5066,7",
])("registers static roots %s at the first compared draw, after the prefix", async (roots) => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const events: string[] = [];
  const tables: { ids: number[]; values: number[] }[] = [];
  let seq = 0;
  let uploaded: unknown;
  const staticCache = { roots: [{ root: 5066, state: "baked", bakes: 1 }] };
  class FakeRs {
    rx() {
      return 1024;
    }
    live_session() {
      return 0;
    }
    live_accept() {
      seq++;
      new Uint32Array(memory.buffer, 0, 3).set([0, seq, seq]);
      return seq === 4 ? 2 : 0;
    }
    stats_ptr() {
      return 0;
    }
    enable_damage_oracle() {}
    set_draw_batching() {}
    set_damage_redraw() {}
    pending_shaders() {
      return 0;
    }
    damage_oracle_compare(on: boolean) {
      events.push(`compare:${seq}:${on}`);
    }
    set_overrides(ids: Uint32Array, values: Float32Array) {
      events.push(`cache:${seq}`);
      tables.push({ ids: [...ids], values: [...values] });
      return 0;
    }
    static_cache_json() {
      events.push("static-stats");
      return JSON.stringify(staticCache);
    }
    apply() {
      events.push(`apply:${seq}`);
      return 0;
    }
    draw() {
      return 0;
    }
    damage_oracle_json() {
      return JSON.stringify({ mismatched: 0 });
    }
    free() {}
  }
  const query = new URLSearchParams({
    input: "/patch.rs",
    store: "/store",
    nonce: "test",
    "apply-every": "1",
    "from-seq": "2",
    "to-seq": "3",
  });
  if (roots) query.set("static-root", roots);
  vi.stubGlobal("location", { search: `?${query}` });
  vi.stubGlobal("window", {});
  vi.stubGlobal("document", {
    getElementById: () => ({}),
    createElement: () => ({}),
    body: { append() {} },
  });
  vi.stubGlobal("requestAnimationFrame", (callback: () => void) =>
    queueMicrotask(callback),
  );
  vi.stubGlobal("fetch", async (url: string, options?: RequestInit) => {
    if (options?.method === "PUT") {
      uploaded = JSON.parse(String(options.body));
      return new Response();
    }
    return new Response(
      url === "/patch.rs"
        ? new Uint8Array([
            71,
            82,
            83,
            79,
            13,
            10,
            26,
            10,
            ...new Uint8Array(20),
          ])
        : new Uint8Array(4),
    );
  });
  await runOracle({
    default: async () => ({ memory }),
    GswRs: FakeRs,
  } as unknown as GswRsModule);
  expect(events.filter((event) => event.startsWith("compare:"))).toEqual([
    "compare:1:false",
    "compare:2:true",
    "compare:3:true",
  ]);
  if (roots) {
    expect(tables).toEqual([
      {
        ids: [5066, 7],
        values: Array(2)
          .fill([1, 0, 0, 1, 0, 0, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0])
          .flat(),
      },
    ]);
    expect(events.indexOf("cache:2")).toBeLessThan(events.indexOf("apply:2"));
    expect(uploaded).toEqual({ mismatched: 0, static_cache: staticCache });
  } else {
    expect(tables).toEqual([]);
    expect(events).not.toContain("static-stats");
    expect(uploaded).toEqual({ mismatched: 0 });
  }
});

describe("replay seq window", () => {
  it("keeps the legacy replay path when no window is supplied", () => {
    expect(readReplayWindow(new URLSearchParams())).toBeNull();
  });
  it("uses inclusive seq bounds, with an optional open end", () => {
    expect(readReplayWindow(new URLSearchParams("from=1500&to=1800"))).toEqual({
      from: 1500,
      to: 1800,
    });
    expect(readReplayWindow(new URLSearchParams("from=1500"))).toEqual({
      from: 1500,
      to: null,
    });
    expect(readReplayWindow(new URLSearchParams("to=3"))).toEqual({
      from: 1,
      to: 3,
    });
  });
  it.each([
    "from=-1",
    "from=0",
    "to=0",
    "from=1.5",
    "from=NaN",
    "from=1800&to=1500",
    "to=Infinity",
    "from=",
  ])("rejects invalid window %s", (q) => {
    expect(() => readReplayWindow(new URLSearchParams(q))).toThrow(/window/);
  });
});

it.each(
  [
    ...[
      { warm: "2" },
      { warm: "2", warmupPasses: 1, arms: true },
      { warm: "0" },
      { warm: "2", ff: false },
      { warm: "-1" },
      { warm: "1.5" },
      { warm: "NaN" },
      { warm: "" },
      { warm: "2", windows: "1500-1504,1508-1512", arms: true },
      { warm: "2", windows: "1500-1504,1505-1509", resource: true },
      { warm: "20", windows: "1500-1504,1508-1512" },
      { warm: "2", toOnly: true },
      { warm: "2", windowed: false },
      { memo: "1" },
      { memo: "1", memoHit: false },
      { memo: "0" },
      {},
      { memo: "1", ff: false },
      { memo: "1", oldBuild: "memo_stage" },
      { memo: "" },
      { oldBuild: "memo_stage" },
      { oldBuild: "set_prefix_memo" },
      { ff: false },
      ...["corrupt-payload", "verify-in-frame", "skip-payload-hash"].map(
        (sabotage) => ({ sabotage }),
      ),
      ...["corrupt-payload", "verify-in-frame", "skip-payload-hash"].map(
        (sabotage) => ({ memo: "1", sabotage }),
      ),
    ].map((row) => ({
      repeats: 2,
      windowed: true,
      ff: true,
      missing: "skip",
      staging: true,
      ...row,
    })),
    { core: "product", repeats: 1, windowed: true },
    { core: "product", repeats: 2, windowed: true, ff: true },
    { staticRoot: "5066,7", windowed: true, ff: true, repeats: 2 },
    { staticRoot: "5066", windowed: true, resource: true, repeats: 1 },
    { staticRoot: "5066", windowed: false, repeats: 1 },
    { repeats: 1, windowed: true, policy: "quantised:20" },
    {
      repeats: 1,
      windowed: true,
      gpuFormatMask: "bptc,s3tc,etc2,astc",
    },
    { repeats: 1, windowed: true, traceReady: true },
    { repeats: 1, windowed: true, groupSink: "0" },
    { repeats: 1, windowed: true, groupSink: "1" },
    { repeats: 2, windowed: true, groupPassInventory: true },
    {
      repeats: 2,
      windowed: true,
      windows: "1500-1502,1505-1507",
      ff: true,
      gaps: true,
    },
    { repeats: 2, windowed: true, ff: true },
    { repeats: 1, windowed: true, ff: true, pendingFence: true },
    { repeats: 1, windowed: true, ff: true, oldBuild: "set_no_execute" },
    { repeats: 1, windowed: true, ff: true, oldBuild: "resync_executor" },
    { repeats: 1, windowed: true, ff: true, resyncFailure: true },
    { repeats: 1, windowed: true, ff: true, missing: "skip", staging: true },
    { repeats: 1, windowed: true, ff: true, resource: true },
    { repeats: 1, windowed: true, ff: true, toOnly: true },
    { repeats: 1, windowed: false, ff: true },
    { repeats: 2, windowed: true, windows: "1500-1502,1505-1507", ff: true },
    {
      repeats: 1,
      windowed: true,
      windows: "1500-1502,1503-1505",
      ff: true,
      resource: true,
    },
    {
      repeats: 2,
      windowed: true,
      windows: "1500-1502,1505-1507",
      arms: true,
      ablate: true,
    },
    {
      repeats: 1,
      windowed: true,
      windows: "1500-1502,1503-1505",
      resource: true,
    },
    { repeats: 4, windowed: true, arms: true },
    {
      repeats: 4,
      windowed: true,
      windows: "1500-1502",
      arms: true,
      abba: true,
    },
    { repeats: 2, windowed: true, windows: "1500-1502,1505-1507", arms: true },
    {
      repeats: 1,
      windowed: true,
      arms: true,
      policyOnly: true,
      oldBuild: "set_ablate",
    },
    {
      repeats: 1,
      windowed: true,
      windows: "1807-1809,1810-1812",
      incomplete: true,
    },
    { repeats: 2, windowed: false, arms: true },
    {
      repeats: 1,
      windowed: true,
      policy: '{"shader_time":"pinned","damage":"static"}',
    },
    { repeats: 1, windowed: true },
    { repeats: 2, windowed: true },
    { repeats: 2, windowed: true, litLink: true },
    { repeats: 1, windowed: false },
    { repeats: 1, windowed: true, resource: true },
    { repeats: 1, windowed: true, toOnly: true },
    ...[false, true].flatMap((staging) => [
      { repeats: 1, windowed: true, missing: "fatal", staging },
      { repeats: 2, windowed: true, missing: "skip", staging },
    ]),
  ].map((row) => ({
    core: null,
    staticRoot: null,
    warmupPasses: 0,
    warm: null,
    memo: null,
    gpuFormatMask: null,
    groupSink: null,
    groupPassInventory: false,
    memoHit: true,
    sabotage: "",
    traceReady: false,
    gaps: false,
    oldBuild: "",
    resyncFailure: false,
    pendingFence: false,
    ff: false,
    ablate: false,
    incomplete: false,
    windows: null,
    arms: false,
    abba: false,
    policyOnly: false,
    policy: null,
    litLink: false,
    missing: "none",
    staging: false,
    resource: false,
    toOnly: false,
    ...row,
  })),
)("replays with repeats=$repeats, window=$windowed, resource=$resource, toOnly=$toOnly", async ({
  repeats,
  core,
  staticRoot,
  warmupPasses,
  warm,
  memo,
  gpuFormatMask,
  groupSink,
  groupPassInventory,
  memoHit,
  sabotage,
  traceReady,
  gaps,
  ff,
  oldBuild,
  resyncFailure,
  pendingFence,
  windowed,
  missing,
  staging,
  resource,
  toOnly,
  policy,
  windows,
  arms,
  abba,
  policyOnly,
  ablate,
  incomplete,
  litLink,
}) => {
  const from = toOnly ? 1 : 1500;
  const to = toOnly ? 3 : 1800;
  const measured = to - from + 1;
  const { runBench } = await import("./bench-rs");
  const memory = new WebAssembly.Memory({ initial: 1 });
  const stats = new Uint32Array(memory.buffer, 0, 40);
  const policies: string[] = [];
  let resets = 0;
  let frames = 0;
  let draws = 0;
  let noExecute = false;
  const executedSeqs: number[] = [];
  const passDraws: number[][] = [];
  const passRestores: number[][] = [];
  let digested: number[] = [];
  let lastDigested = 0;
  let verified = 0;
  const savedPayloads = new Set<string>();
  const resyncSeqs: number[] = [];
  let appliedSeq = 0;
  const staticSets: number[] = [];
  let restored = false;
  let drainPolls = 0;
  let linking = 0;
  let linkPolls = 0;
  let toggles = 0;
  let deferred = 0;
  let provided = 0;
  let staged = 0;
  let allocations = 0;
  let memoEnabled = false;
  let repeatMemoHits = 0;
  const memoCalls: number[] = [];
  const effectiveStaging = staging && sabotage !== "verify-in-frame";
  const memoOn =
    memo !== "0" &&
    ff &&
    staging &&
    oldBuild !== "memo_stage" &&
    oldBuild !== "set_prefix_memo" &&
    !["corrupt-payload", "verify-in-frame", "skip-payload-hash"].includes(
      sabotage,
    );
  let ablationResets = 0;
  let ablationDrawStart = 0;
  const ablationSeqs: number[] = [];
  const events: string[] = [];
  const restoreFlow: string[] = [];
  const shotPaths: string[] = [];
  const shotEvidence: { seq: number; group_passes: unknown }[] = [];
  const groupPasses = [{ surface: 0, back_buffer_passes: 1, target_passes: 2 }];
  let uploaded:
    | {
        window: { from: number; to: number };
        repeats: number;
        warm?: { frames: number; ms: number };
        missing_skipped?: string[];
        results: {
          prefix_memo?: { enabled: boolean; payload_hits: number };
          ablation?: { draws: number };
          arm?: string;
          window?: number;
          measured_s?: number;
          repeat: number;
          raf: { intervals: number };
          watchdog: {
            longGaps: {
              gapMs: number;
              prevWorkMs: number;
              frame: number;
              seq: number;
              at_ms: number;
              epoch_ms: number;
            }[];
          };
          error: string | null;
          samples: { seq: number }[];
          shots: { frame: number; seq: number; path: string }[];
          measured: { frames: number };
        }[];
      }
    | undefined;
  class FakeRs {
    constructor(_canvas: HTMLCanvasElement, options: string) {
      const parsed = JSON.parse(options);
      expect(parsed.digest).toBe(core === "product" ? "none" : "deferred");
      if (core === "product") expect(parsed.log).toBe("summary");
      else expect(parsed).not.toHaveProperty("log");
      expect(parsed.groupSink).toBe(groupSink !== "0");
      expect(parsed.groupPassInventory).toBe(groupPassInventory);
      if (gpuFormatMask !== null)
        expect(parsed.gpu_format_mask).toBe(gpuFormatMask);
      else expect(parsed).not.toHaveProperty("gpu_format_mask");
    }
    alloc_recording() {
      return 256;
    }
    load() {
      return 1810;
    }
    reset() {
      resets++;
      passDraws.push([]);
      passRestores.push([]);
      digested = [];
      lastDigested = 0;
      verified = 0;
      repeatMemoHits = 0;
      events.push("reset");
      stats.fill(0);
      return 0;
    }
    start() {
      return 0;
    }
    accept(index: number) {
      // Real recordings start transaction seqs at 1; resources retain the previous seq.
      stats[1] = index - (resource && index >= 1501 ? 1 : 0);
      stats[2] = index;
      if (resource && index === 1501) return 1;
      return missing === "none" ? 0 : 3;
    }
    needed_count() {
      return 2;
    }
    needed_ptr() {
      // A missing hash followed by an available one verifies cursor alignment.
      new Uint8Array(memory.buffer, 256, 32).fill(0);
      new Uint8Array(memory.buffer, 288, 32).fill(1);
      return 256;
    }
    defer_payload(hash: string) {
      expect(hash).toBe("00".repeat(32));
      deferred++;
      return 0;
    }
    alloc_payload() {
      allocations++;
      return 512;
    }
    provide() {
      provided++;
      return 0;
    }
    provide_staged() {
      provided++;
      return 0;
    }
    pending_shaders() {
      return 0;
    }
    set_ablate(selector: string) {
      events.push(`ablate:${selector}`);
    }
    set_policy(json: string) {
      policies.push(json);
      events.push(`policy:${json}`);
    }
    reset_ablation_totals() {
      restoreFlow.push(`enter:${stats[1]}`);
      ablationResets++;
      ablationSeqs.push(stats[1]);
      ablationDrawStart = draws;
    }
    ablation_json() {
      return JSON.stringify({ draws: draws - ablationDrawStart });
    }
    set_prefix_memo(on: boolean) {
      memoEnabled = on;
    }
    memo_stage(hash: string) {
      expect(hash).toBe("01".repeat(32));
      expect(noExecute).toBe(true);
      if (warm === null) expect(stats[1]).toBeLessThan(from);
      memoCalls.push(stats[1]);
      const hit = memoHit && (warm === null || savedPayloads.has(hash));
      if (hit) {
        repeatMemoHits++;
        verified++;
      }
      return Number(hit);
    }
    prefix_memo_json() {
      return JSON.stringify({
        enabled: memoEnabled,
        payload_hits: repeatMemoHits,
      });
    }
    set_no_execute(off: boolean) {
      noExecute = off;
      toggles++;
    }
    resync_executor() {
      if (resyncFailure) return -1;
      expect(noExecute).toBe(false);
      // Resync the last unmeasured transaction, then drain it before window entry.
      expect(appliedSeq).toBe(stats[1]);
      restoreFlow.push(`restore:${stats[1]}`);
      resyncSeqs.push(stats[1]);
      passRestores.at(-1)!.push(stats[1]);
      restored = true;
      return 0;
    }
    set_overrides(ids: Uint32Array, values: Float32Array) {
      staticSets.push(stats[1]);
      expect(noExecute).toBe(false);
      expect([...ids]).toEqual(staticRoot!.split(",").map(Number));
      for (let k = 0; k < ids.length; k++)
        expect([...values.slice(k * 16, (k + 1) * 16)]).toEqual([
          1, 0, 0, 1, 0, 0, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0,
        ]);
      return 0;
    }
    static_cache_json() {
      return '{"roots":[{"root":5066,"state":"baked","bakes":1}]}';
    }
    linking_programs() {
      return linking;
    }
    poll_programs() {
      linkPolls++;
      linking--;
      return Number(linking === 0);
    }
    apply() {
      // A program that the draw before asked for is settled, so this one is lit.
      expect(linking).toBe(0);
      appliedSeq = stats[1];
      return 0;
    }
    draw() {
      draws++;
      if (litLink && stats[1] === 2) linking = 2;
      if (!noExecute) {
        executedSeqs.push(stats[1]);
        if (!restored) passDraws.at(-1)!.push(stats[1]);
      }
      if (restored) {
        restoreFlow.push(`draw:${stats[1]}`);
        drainPolls = Number(pendingFence);
        expect(noExecute).toBe(false);
        restored = false;
      }
      return 0;
    }
    stats_ptr() {
      return 0;
    }
    digest() {
      expect(core).not.toBe("product");
      if (stats[2] > lastDigested) {
        digested.push(stats[2]);
        lastDigested = stats[2];
      }
      return 0;
    }
    poll_fence() {
      restoreFlow.push(`fence:${stats[1]}`);
      if (drainPolls > 0) {
        drainPolls--;
        return 0;
      }
      return 1;
    }
    payload_verify_json() {
      return JSON.stringify({ verified });
    }
    evidence_json() {
      return JSON.stringify({
        record_digests: digested,
        ...(groupPassInventory ? { group_passes: groupPasses } : {}),
      });
    }
    shot() {
      return 512;
    }
    target_width() {
      return 1;
    }
    target_height() {
      return 1;
    }
    error() {
      return "resync_executor requires viewport clear=Always (surface 5)";
    }
    free() {}
  }
  if (oldBuild)
    Object.defineProperty(FakeRs.prototype, oldBuild, { value: undefined });
  if (staging)
    Object.defineProperty(FakeRs.prototype, "stage_payload", {
      value: (_length: number, hash: string) => {
        expect(hash).toBe("01".repeat(32));
        staged++;
        verified++;
        if (memoEnabled && noExecute) savedPayloads.add(hash);
        return 0;
      },
    });
  vi.stubGlobal("window", {});
  vi.stubGlobal("self", { crossOriginIsolated: true });
  vi.stubGlobal("navigator", { userAgent: "fake" });
  vi.stubGlobal("document", {
    visibilityState: "visible",
    addEventListener() {},
    removeEventListener() {},
    getElementById: () => null,
  });
  vi.stubGlobal("requestAnimationFrame", (callback: (ts: number) => void) => {
    restoreFlow.push(`raf:${stats[1]}`);
    frames++;
    if (gaps) {
      clockMs += [1500, 1501, 1505].includes(stats[1]) ? 400 : 16;
    }
    queueMicrotask(() => callback(performance.now()));
  });
  vi.stubGlobal("fetch", async (_url: string, options?: RequestInit) => {
    if (options?.method === "PUT") {
      if (_url.endsWith(".rgba")) shotPaths.push(_url);
      else if (_url.endsWith(".rgba.json"))
        shotEvidence.push(JSON.parse(String(options.body)));
      else uploaded = JSON.parse(String(options.body));
    }
    if (_url.endsWith("index.jsonl"))
      return new Response(JSON.stringify({ hash: "01".repeat(32) }));
    return new Response(new Uint8Array(4));
  });
  const mark = vi.spyOn(performance, "mark");
  const measure = vi.spyOn(performance, "measure");
  let clockMs = 0;
  const now =
    warm !== null
      ? vi.spyOn(performance, "now").mockReturnValue(0)
      : gaps
        ? vi.spyOn(performance, "now").mockImplementation(() => clockMs)
        : null;
  try {
    const query = `input=/recording&nonce=test&warmup=${warmupPasses}&repeats=${repeats}${windowed ? `${toOnly ? "" : `&from=${from}`}&to=${to}&prof=1` : ""}${missing !== "none" ? "&store=/store" : ""}${missing === "skip" ? "&missing=skip" : ""}`;
    const params = new URLSearchParams(query);
    if (core !== null) params.set("core", core);
    if (staticRoot !== null) params.set("static-root", staticRoot);
    params.set(
      "shot-seqs",
      windows
        ? windows
            .split(",")
            .map((s) => s.split("-")[0])
            .join(",")
        : String(windowed ? from : 1),
    );
    if (traceReady) {
      params.set("trace-ready", "1");
    }
    if (ff) params.set("ff", "1");
    if (warm !== null) params.set("warm", warm);
    if (memo !== null) params.set("memo", memo);
    if (gpuFormatMask !== null) params.set("gpu-format-mask", gpuFormatMask);
    if (groupSink !== null) params.set("groupsink", groupSink);
    if (groupPassInventory) params.set("group-pass-inventory", "1");
    if (sabotage) params.set("sabotage", sabotage);
    if (ablate) params.set("ablate", "drop:noop");
    if (policy !== null) params.set("policy", policy);
    if (windows) {
      params.delete("from");
      params.delete("to");
      params.set("windows", windows);
    }
    const armOrder = abba ? ["A", "B", "B", "A"] : ["A", "B"];
    if (arms)
      params.set(
        "arms",
        JSON.stringify(
          armOrder.map((name) =>
            name === "A"
              ? {
                  name,
                  policy: "pinned",
                  ...(policyOnly ? {} : { ablate: "drop:text" }),
                }
              : { name },
          ),
        ),
      );
    const module = {
      default: async () => ({ memory }),
      GswRs: FakeRs,
    } as unknown as import("./bench-rs").GswRsModule;
    const invalidWarm =
      warm !== null &&
      (warm === "" || !Number.isSafeInteger(Number(warm)) || Number(warm) < 0);
    if (invalidWarm || (Number(warm) > 0 && !ff)) {
      await expect(runBench(params, module)).rejects.toThrow(
        invalidWarm ? "warm must be a nonnegative integer" : "warm needs ff=1",
      );
      expect(uploaded).toBeUndefined();
      return;
    }
    let baseline: typeof uploaded;
    let baselineMarks: typeof mark.mock.calls = [];
    let baselineMeasures: typeof measure.mock.calls = [];
    if (warm !== null) {
      const coldParams = new URLSearchParams(params);
      coldParams.delete("warm");
      await runBench(coldParams, module);
      baseline = uploaded;
      baselineMarks = [...mark.mock.calls];
      baselineMeasures = [...measure.mock.calls];
      mark.mockClear();
      measure.mockClear();
      passDraws.length = 0;
      passRestores.length = 0;
      savedPayloads.clear();
      uploaded = undefined;
    }
    const run = runBench(params, module);
    if (["set_no_execute", "resync_executor"].includes(oldBuild) && ff) {
      await expect(run).rejects.toThrow(
        "ff=1 needs a build with set_no_execute and resync_executor",
      );
      expect(uploaded).toBeUndefined();
      return;
    }
    if (traceReady) {
      await vi.waitFor(() => {
        expect(window.__bench).toEqual({
          state: "running",
          detail: "waiting for trace",
        });
      });
      expect(frames).toBe(0);
      expect(mark).not.toHaveBeenCalled();
      window.__benchTraceReady = true;
    }
    await run;
    if (warm !== null) {
      const n = Number(warm);
      if (n > 0) {
        const bounds = windows
          ? windows.split(",").map((s) => s.split("-").map(Number))
          : [[windowed ? from : 1, windowed ? to : 1809]];
        expect(passDraws[warmupPasses]).toEqual(
          bounds.flatMap(([a, b]) =>
            Array.from({ length: Math.min(n, b - a + 1) }, (_, i) => a + i),
          ),
        );
        expect(passRestores[warmupPasses]).toEqual(
          bounds.filter(([a]) => a > 1).map(([a]) => a - 1),
        );
        expect(passDraws).toHaveLength(warmupPasses + repeats + 1);
        expect(uploaded?.warm).toEqual({ frames: n, ms: 0 });
        expect(savedPayloads.size).toBe(1);
        expect(uploaded?.results[warmupPasses].prefix_memo?.payload_hits).toBe(
          windowed ? from - 1 : 0,
        );
      } else {
        expect(passDraws).toHaveLength(repeats);
        expect(uploaded).not.toHaveProperty("warm");
      }
      // Memo hit counters change because the warm pass seeds the cache. All measured
      // samples, payload verification, evidence/digests, shots and timings stay identical.
      const withoutMemo = (page: typeof uploaded) =>
        JSON.parse(JSON.stringify(page), (key, value) =>
          key === "prefix_memo" || key === "warm" ? undefined : value,
        );
      expect(withoutMemo(uploaded)).toEqual(withoutMemo(baseline));
      expect(mark.mock.calls).toEqual(baselineMarks);
      expect(measure.mock.calls).toEqual(baselineMeasures);
      return;
    }
    expect(linkPolls).toBe(litLink ? 2 * repeats : 0);
    if (gaps) {
      expect(uploaded?.results.map((row) => row.watchdog.longGaps)).toEqual(
        Array.from({ length: repeats }, (_, repeat) => {
          // Setup + prefix drain take two ticks; each measured window then starts at zero.
          const firstWindowStart = repeat * 1296 + 32;
          return [
            [
              {
                gapMs: 400,
                prevWorkMs: 0,
                frame: 0,
                seq: 1501,
                at_ms: 416,
                epoch_ms: performance.timeOrigin + firstWindowStart + 416,
              },
              {
                gapMs: 400,
                prevWorkMs: 0,
                frame: 1,
                seq: 1502,
                at_ms: 816,
                epoch_ms: performance.timeOrigin + firstWindowStart + 816,
              },
            ],
            [
              {
                gapMs: 400,
                prevWorkMs: 0,
                frame: 0,
                seq: 1506,
                at_ms: 416,
                epoch_ms:
                  performance.timeOrigin + firstWindowStart + 816 + 16 + 416,
              },
            ],
          ];
        }).flat(),
      );
    }
    if (resyncFailure) {
      expect(uploaded?.results[0].error).toBe(
        `record ${from - 1}: resync: resync_executor requires viewport clear=Always (surface 5)`,
      );
      expect(uploaded?.results[0].samples).toEqual([]);
      expect(executedSeqs).toEqual([]);
      return;
    }
    if (ff) {
      const bounds = windows
        ? windows.split(",").map((s) => s.split("-").map(Number))
        : [[windowed ? from : 1, windowed ? to : 1809]];
      const measuredSeqs = bounds.flatMap(([a, b]) =>
        Array.from({ length: b - a + 1 }, (_, i) => a + i),
      );
      const entries = bounds
        .filter(
          ([a], index) =>
            a > 1 && (index === 0 || bounds[index - 1][1] < a - 1),
        )
        .map(([a]) => a - 1);
      expect(executedSeqs).toEqual(
        Array.from({ length: repeats }, () =>
          [...measuredSeqs, ...entries].sort((a, b) => a - b),
        ).flat(),
      );
      for (const seq of entries) {
        const restore = restoreFlow.indexOf(`restore:${seq}`);
        expect(
          restoreFlow.slice(restore, restore + 5 + 2 * Number(pendingFence)),
        ).toEqual([
          `restore:${seq}`,
          `draw:${seq}`,
          `raf:${seq}`,
          `fence:${seq}`,
          ...(pendingFence ? [`raf:${seq}`, `fence:${seq}`] : []),
          `enter:${seq}`,
        ]);
      }
      expect(resyncSeqs).toEqual(
        Array.from({ length: repeats }, () => entries).flat(),
      );
    } else {
      expect(toggles).toBe(0);
      expect(resyncSeqs).toEqual([]);
    }
    if (!arms)
      expect(policies).toEqual(
        policy === null
          ? []
          : [(await import("./bench-rs")).renderPolicyJson(policy)],
      );
    if (missing === "fatal") {
      expect(uploaded?.results[0].error).toBe(
        `record 1: payload ${"00".repeat(32)} not in the store`,
      );
      expect(uploaded?.results[0].samples).toHaveLength(0);
      expect(deferred).toBe(0);
      expect(provided).toBe(0);
      return;
    }
    if (incomplete) {
      expect(uploaded?.results).toHaveLength(2);
      expect(uploaded?.results[0].error).toBeNull();
      expect(uploaded?.results[1].error).toBe(
        "replay window 1810..1812 is not fully present in the recording",
      );
      expect(uploaded?.results[1].measured).toEqual({
        first_seq: null,
        last_seq: null,
        frames: 0,
      });
      return;
    }
    if (missing === "skip") {
      expect(uploaded?.missing_skipped).toEqual(["00".repeat(32)]);
      expect(deferred).toBe(1800 * repeats);
      expect(provided).toBe(1800 * repeats);
      const hits = memoOn && memoHit ? (from - 1) * repeats : 0;
      expect(staged).toBe(effectiveStaging ? 1800 * repeats - hits : 0);
      expect(allocations).toBe(1800 * repeats - hits);
      expect(memoEnabled).toBe(memoOn);
      expect(memoCalls).toEqual(
        memoOn
          ? Array.from({ length: repeats }, () =>
              Array.from({ length: from - 1 }, (_, i) => i + 1),
            ).flat()
          : [],
      );
      for (const result of uploaded?.results ?? []) {
        if (memoOn)
          expect(result.prefix_memo).toEqual({
            enabled: true,
            payload_hits: memoHit ? from - 1 : 0,
          });
        else expect(result).not.toHaveProperty("prefix_memo");
      }
    } else expect(uploaded).not.toHaveProperty("missing_skipped");
    expect(uploaded?.repeats).toBe(repeats);
    const allShots = uploaded!.results.flatMap((row) => row.shots);
    for (const row of uploaded!.results) {
      for (const shot of row.shots) {
        expect(shot.path).toBe(
          windows || arms
            ? `shot-input-r${row.repeat}-w${row.window}-f${shot.frame}.rgba`
            : `shot-input-f${shot.frame}.rgba`,
        );
      }
    }
    if (windows || arms)
      expect(new Set(allShots.map((s) => s.path)).size).toBe(allShots.length);
    expect(shotPaths).toHaveLength(allShots.length);
    expect(
      shotEvidence.map(({ seq, group_passes }) => ({ seq, group_passes })),
    ).toEqual(
      groupPassInventory
        ? allShots.map(({ seq }) => ({ seq, group_passes: groupPasses }))
        : [],
    );
    if (windows || arms) {
      const bounds = windows
        ? windows.split(",").map((s) => s.split("-").map(Number))
        : windowed
          ? [[from, to]]
          : [[1, 1809]];
      expect(uploaded?.results).toHaveLength(repeats * bounds.length);
      expect(resets).toBe(repeats);
      expect(ablationResets).toBe(repeats * bounds.length);
      const rowKeys = ["arm", "window", "measured_s"];
      for (const [index, result] of (uploaded?.results ?? []).entries()) {
        const w = index % bounds.length;
        const r = Math.floor(index / bounds.length);
        const [first, last] = bounds[w];
        expect(result.error).toBeNull();
        expect(result.repeat).toBe(r);
        expect(result.arm).toBe(
          arms ? armOrder[r % armOrder.length] : "gsw-rs",
        );
        expect(result).toHaveProperty("ablation");
        expect(result.window).toBe(w);
        if (ablate)
          expect(result.ablation).toEqual({ draws: last - first + 1 });
        expect(result.measured).toEqual({
          first_seq: first,
          last_seq: last,
          frames: last - first + 1,
        });
        expect(result.samples.map((s) => s.seq)).toEqual(
          Array.from({ length: last - first + 1 }, (_, i) => first + i),
        );
        const marks = mark.mock.calls.filter(([name]) =>
          name.startsWith(`rs-bench:w:${r}:${w}:`),
        );
        expect(result.measured_s).toBe(
          (marks[1][1]!.startTime! - marks[0][1]!.startTime!) / 1000,
        );
        expect(result.raf.intervals).toBe(
          last - first + Number(resource && first <= 1500 && last > 1500),
        );
        expect(Object.keys(result)).toEqual(expect.arrayContaining(rowKeys));
      }
      expect(ablationSeqs).toEqual(
        Array.from({ length: repeats }, () =>
          bounds.map(([first]) => first - 1),
        ).flat(),
      );
      expect(draws).toBe(bounds.at(-1)![1] * repeats);
      expect(frames).toBe(
        (1 +
          bounds.reduce((n, [a, b]) => n + b - a + 1, 0) +
          Number(resource) +
          (ff
            ? bounds.filter(
                ([a], index) =>
                  a > 1 && (index === 0 || bounds[index - 1][1] < a - 1),
              ).length
            : 0)) *
          repeats,
      );
      expect(mark.mock.calls.map(([name]) => name)).toEqual(
        Array.from({ length: repeats }, (_, r) =>
          bounds.flatMap((_, w) => [
            `rs-bench:w:${r}:${w}:start`,
            `rs-bench:w:${r}:${w}:end`,
          ]),
        ).flat(),
      );
      if (arms) {
        let previousSelector = ablate ? "drop:noop" : "";
        const expectedEvents = Array.from({ length: repeats }, (_, r) => {
          const isA = armOrder[r % armOrder.length] === "A";
          const selector =
            !policyOnly && isA ? "drop:text" : ablate ? "drop:noop" : "";
          const ablateEvents =
            selector || previousSelector ? [`ablate:${selector}`] : [];
          previousSelector = selector;
          return [
            "reset",
            `policy:${isA ? '{"shader_time":"pinned"}' : "{}"}`,
            ...ablateEvents,
          ];
        }).flat();
        expect(events).toEqual(expectedEvents);
        if (abba)
          expect(events.filter((e) => e.startsWith("ablate:"))).toEqual([
            "ablate:drop:text",
            "ablate:",
            "ablate:drop:text",
          ]);
      }
      return;
    }
    expect(mark.mock.calls.map(([name]) => name)).toEqual(
      traceReady ? ["rs-bench:w:0:0:start", "rs-bench:w:0:0:end"] : [],
    );
    expect(Object.keys(uploaded ?? {})).toEqual([
      "schema",
      "arm",
      "input",
      "page",
      "warmup",
      "repeats",
      ...(missing === "skip" ? ["missing_skipped"] : []),
      ...(windowed ? ["window"] : []),
      "sabotage",
      "results",
    ]);
    if (windowed) expect(uploaded?.window).toEqual({ from, to });
    else expect(uploaded).not.toHaveProperty("window");
    expect(staticSets).toEqual(
      staticRoot === null
        ? []
        : Array.from({ length: repeats }, () => (windowed ? from : 1)),
    );
    expect(uploaded?.results).toHaveLength(repeats);
    for (const result of uploaded?.results ?? []) {
      expect(result.error).toBeNull();
      expect(result).toHaveProperty("core", core ?? "bench");
      expect(Object.keys(result)).toEqual([
        "core",
        "canvas",
        "repeat",
        "warmup",
        "error",
        "wall_ms",
        "heap_bytes",
        "parity_violations",
        "digest_pending",
        "staging",
        "staging_build",
        "payload_verify",
        ...(memoOn ? ["prefix_memo"] : []),
        ...(staticRoot === null ? [] : ["static_cache"]),
        "raf",
        "gpu_complete_ms",
        "watchdog",
        "shots",
        "evidence",
        ...(windowed ? ["measured"] : []),
        "samples",
      ]);
      if (windowed) expect(result.measured.frames).toBe(measured);
      else expect(result).not.toHaveProperty("measured");
      expect(result.samples.map((s) => s.seq)).toEqual(
        Array.from(
          { length: windowed ? measured : 1809 },
          (_, i) => (windowed ? from : 1) + i,
        ),
      );
    }
    expect(resets).toBe(repeats);
    expect(draws).toBe((windowed ? to : 1809) * repeats); // prefix really applied/drew again after each reset
    expect(frames).toBe(
      (litLink ? repeats : 0) + // one wait for the link in each repeat
        (windowed
          ? measured +
            Number(resource) +
            1 +
            (1 + Number(pendingFence)) * Number(ff && from > 1)
          : 1810) *
          repeats,
    ); // one setup rAF plus the measured window
    expect(measure).toHaveBeenCalledTimes(
      windowed ? 5 * (measured + Number(resource)) * repeats : 0,
    ); // every paced accept has all five timings; the prefix has none
    if (windowed) {
      const decodes = measure.mock.calls.filter(
        ([name]) => name === "rs-bench:decode",
      );
      expect(
        decodes.map(
          ([, options]) => (options as PerformanceMeasureOptions).detail.seq,
        ),
      ).toEqual(
        Array.from({ length: repeats }, () =>
          Array.from(
            { length: measured + Number(resource) },
            (_, i) => from + i - (resource && i >= 1 ? 1 : 0),
          ),
        ).flat(),
      );
    }
  } finally {
    now?.mockRestore();
    measure.mockRestore();
    mark.mockRestore();
  }
});

describe("render policy query", () => {
  it.each([
    [null, null],
    ["live", '{"shader_time":"live"}'],
    ["pinned", '{"shader_time":"pinned"}'],
    ["quantised:20", '{"shader_time":{"quantised":20}}'],
    [
      '{"shader_time":{"quantised":30},"damage":"stepped"}',
      '{"shader_time":{"quantised":30},"damage":"stepped"}',
    ],
  ])("normalises %s", async (value, expected) => {
    const { renderPolicyJson } = await import("./bench-rs");
    expect(renderPolicyJson(value)).toBe(expected);
  });
  it.each([
    "",
    "quantised:-1",
    "quantised:20.5",
    "quantised:65536",
    "[]",
    "null",
    "{",
  ])("rejects %s", async (value) => {
    const { renderPolicyJson } = await import("./bench-rs");
    expect(() => renderPolicyJson(value)).toThrow(/policy/);
  });
});

describe("multi-window and arm queries", () => {
  it("parses sorted disjoint inclusive windows", async () => {
    const { readReplayWindows } = await import("./bench-rs");
    expect(readReplayWindows(new URLSearchParams())).toBeNull();
    expect(
      readReplayWindows(new URLSearchParams("windows=1-2,3-4,8-8")),
    ).toEqual([
      { from: 1, to: 2 },
      { from: 3, to: 4 },
      { from: 8, to: 8 },
    ]);
  });
  it.each([
    "",
    "3-4,1-2",
    "1-3,3-4",
    "1-4,2-3",
    "0-2",
    "1-",
    "1-2,",
    "1.5-2",
    "3-2",
    "1-9007199254740992",
  ])("rejects windows %s", async (value) => {
    const { readReplayWindows } = await import("./bench-rs");
    expect(() =>
      readReplayWindows(new URLSearchParams({ windows: value })),
    ).toThrow(/window/);
  });
  it("rejects ambiguous bounds", async () => {
    const { readReplayWindows } = await import("./bench-rs");
    expect(() =>
      readReplayWindows(new URLSearchParams("windows=1-2&from=1")),
    ).toThrow(/window/);
  });
  it("validates arm policy shorthand and JSON", async () => {
    const { readReplayArms } = await import("./bench-rs");
    expect(readReplayArms(null)).toBeNull();
    expect(
      readReplayArms(
        '[{"name":"A","policy":"pinned"},{"name":"B","policy":{"damage":"static"}},{"name":"A"}]',
      ),
    ).toEqual([
      { name: "A", policy: '{"shader_time":"pinned"}', ablate: null },
      { name: "B", policy: '{"damage":"static"}', ablate: null },
      { name: "A", policy: null, ablate: null },
    ]);
  });
  it("accepts arm selectors, including an explicit empty selection", async () => {
    const { readReplayArms } = await import("./bench-rs");
    expect(
      readReplayArms(
        '[{"name":"A","ablate":"drop:text"},{"name":"B","ablate":""}]',
      ),
    ).toEqual([
      { name: "A", policy: null, ablate: "drop:text" },
      { name: "B", policy: null, ablate: "" },
    ]);
  });
  it.each([
    "",
    "{}",
    "[]",
    "null",
    "[null]",
    '[{"policy":"live"}]',
    '[{"name":""}]',
    '[{"name":1}]',
    '[{"name":"A","policy":null}]',
    '[{"name":"A","policy":[]}]',
    '[{"name":"A","policy":"bad"}]',
    '[{"name":"A","backing":1}]',
    '[{"name":"A","ablate":1}]',
  ])("rejects arms %s", async (value) => {
    const { readReplayArms } = await import("./bench-rs");
    expect(() => readReplayArms(value)).toThrow(/arm|policy/);
  });
});

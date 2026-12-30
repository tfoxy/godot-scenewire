// Gate 7x Rust-arm bench page. The `gsw-rs` and
// `gsw-rs-inline` arms of gate7-bench.ts: one recording replayed through `rs-gsw-wasm` (the
// render-stream core and the canvas-items executor in ONE wasm module), one transaction per rAF,
// exactly as web/bench/bench.ts replays it through the TypeScript decoder (`gsw-ts`).
//
// ?mode=oracle: streamed partial/full pixel comparison, driven by scripts/damage-oracle.ts.
// ?mode=bench&arm=gsw-rs|gsw-rs-inline|gsw-rs-base&input=<url>&store=<dir url>&name=<input>
//   &nonce=<leg nonce>&warmup=1&repeats=1[&from=<seq>&to=<seq>][&shot-frames=10,60,...][&sabotage=drop-draws,...][&prof=1][&ablate=drop:shader:<hash>][&gpu-timer=1]
// Opt-in: &windows=600-780,781-960 and &arms=<JSON [{name,policy?,ablate?}]>.
// &core=product uses digest:none and log:summary, matching the product client. Default: bench.
// &static-root=<id>[,<id>] caches through set_overrides at the first window transaction.
// &ff=1 skips executor work in unmeasured spans, restoring and draining before window entry.
// &gpu-format-mask=bptc,s3tc,etc2,astc masks delivery formats for payload-mix comparisons.
// With &ff=1, verified payloads and record digests are reused across repeats in the prefix.
// &memo=0 disables this reuse.
// &warm=N (positive integer, requires &ff=1) draws N paced frames per window once before measurement.
// A hit was verified earlier in this page load against the same hash, not on this repeat.
// Verification sabotages disable the memo; measured-frame staging and digests are unchanged.
// Tracing uses trace-ready=1 to wait for the host and mark measured windows.
// `gsw-rs-base` (G7o2) is `gsw-rs` on a second build (gate7-bench.ts --rs-build-base, served at
// /gsw-rs-base/): the before arm of a before/after comparison. `prof=1` (G7o2) turns the core's
// phase timers on (`prof_enable`) and adds each sample's `phases` (µs per core phase, `prof_take`);
// a profiled page is diagnostics, never a budget arm.
// Per transaction (Q14c): the whole recording is in wasm memory before the loop (step 1, outside
// every timer); then
//   decode_us   accept(i): framing, meta, validation, resolve, payload references (the record
//               digest too for gsw-rs-inline, D31);
//   provide_us  each payload the transaction needs into the store. On a build with G7o2's
//               staging, the payload was verified (SHA-256 against the needed hash) and decoded
//               when it arrived (`stage_payload`, timed as payload_verify_us, outside total_us),
//               and this is the move from the stage (`provide_staged`); on an earlier build (the
//               `gsw-rs-base` arm) it is the in-frame copy, verify and decode (`provide`).
//               Prefetched bytes either way, so no I/O is timed;
//   program_us  G7s: custom shaders the transaction names first, transpiled and compiled once per
//               code hash (using the client's shared shader program preparation);
//   apply_us    apply(): the retained state to the packed list's dirty ranges;
//   draw_us     draw(): texture ops, dirty uploads, the GL draws and the blit, until it returns;
//   total_us    one wall timer over all of the above (the JS↔wasm boundary included);
//   evidence_hash_us  gsw-rs only: the deferred record digest (D31), right after the frame's timed
//               window, outside total_us.
//   payload_verify_us G7o2: the fetch completion's verify and decode of the transaction's needed
//               payloads (`stage_payload`), outside total_us. The bench's fetcher holds every
//               payload already, so its completion runs synchronously between accept and provide;
//               the receiver page runs it in the fetch's own completion, between frames.
// Each repeat records `payload_verify` (lib.rs `payload_verify_json`), which
// `payload-verified-before-use` judges. Shell sabotages: `corrupt-payload` flips one byte of
// every payload copy before staging (must be refused before use), `verify-in-frame` provides
// through the in-frame path on a staging build.
// Opt-in ablate=drop:noop,plain:shader:* forwards the shared selector. Each repeat's
// ablation rows count original commands/draws selected (including draws cover already removes).
// Report-only: gpu_complete_ms, a fenceSync after the blit polled on later frames (no timer query
// on phones). Per repeat: T_p (rAF median), the wasm heap, the watchdog. shot-frames reads the
// RGB10_A2 target back (RGBA/UNSIGNED_BYTE) after the transaction of each listed host frame and
// PUTs the raw bytes (`shot-<name>-f<frame>.rgba`, W×H×4, rows top-down) for the pace checks.

import {
  type ProgramHost,
  resolvePrograms,
} from "../../../packages/render-stream-client/src/programs";

import { FrameGpuTimer } from "./gpu-timer";
import { readReplayArms, readReplayWindows, renderPolicyJson } from "./policy";
import { readStaticRoots } from "./static-roots";

export { readReplayArms, readReplayWindows, renderPolicyJson } from "./policy";
export { readStaticRoots } from "./static-roots";

interface BenchState {
  state: "running" | "done" | "error";
  detail: string;
  error?: string;
}

declare global {
  interface Window {
    __bench?: BenchState;
    __benchTraceProgress?: { seq: number; warmup: boolean };
    __benchTraceReady?: boolean;
  }
}

/** The wasm-bindgen surface of `rs-gsw-wasm` (render-stream/web/gsw-rs/src/lib.rs). */
export interface GswRs extends ProgramHost {
  alloc_recording(len: number): number;
  load(len: number): number;
  reset(): number;
  start(): number;
  accept(index: number): number;
  needed_count(): number;
  needed_ptr(): number;
  alloc_payload(len: number): number;
  provide(len: number): number;
  /** G7o2 (absent from builds before it). */
  stage_payload?(len: number, hash: string): number;
  provide_staged?(): number;
  defer_payload?(hash: string): number;
  payload_verify_json?(): string;
  set_policy?(json: string): void;
  set_overrides?(ids: Uint32Array, values: Float32Array): number;
  static_cache_json?(): string;
  apply(): number;
  draw(): number;
  ablation_json(): string;
  set_ablate?(selector: string): void;
  set_no_execute?(off: boolean): void;
  set_prefix_memo?(on: boolean): void;
  memo_stage?(hash: string): number;
  prefix_memo_json?(): string;
  resync_executor?(): number;
  reset_ablation_totals?(): void;
  stats_ptr(): number;
  digest(): number;
  poll_fence(): number;
  /** Links begun and not settled, and the call that settles them (absent from older builds). */
  linking_programs?(): number;
  poll_programs?(): number;
  shot(): number;
  target_width(): number;
  target_height(): number;
  evidence_json(): string;
  free(): void;
}

export interface GswRsModule {
  default(init: {
    module_or_path: BufferSource;
  }): Promise<{ memory: WebAssembly.Memory }>;
  /** G7o2 diagnostics (absent from builds before it). */
  prof_enable?(on: boolean): void;
  prof_take?(): Float64Array;
  prof_names?(): string;
  GswRs: {
    new (canvas: HTMLCanvasElement, options: string): GswRs;
    prototype: GswRs;
  };
}

/** accept() codes (lib.rs `ACCEPT_*`). */
const ACCEPT_TRANSACTION = 0;
const ACCEPT_RESOURCE = 1;
const ACCEPT_END = 2;
const ACCEPT_NEEDS_PAYLOADS = 3;

/** The stats block's u32 slots (lib.rs `Stats`, `#[repr(C)]`, all u32). */
const STAT_FIELDS = [
  "status",
  "seq",
  "frame",
  "needed",
  "structural",
  "relowered",
  "rows_written",
  "lowered_draws",
  "assembly_skips",
  "emitted_draws",
  "expected_calls",
  "executed_calls",
  "merged_draws",
  "texture_uploads",
  "texture_upload_bytes",
  "item_bytes",
  "vertex_bytes",
  "index_bytes",
  "parity_violations",
  "accepted_records",
  "digests_pending",
  "vertices",
  "indices",
  "draws",
  "encoding",
  "stream",
  "why",
  "back_buffer_items",
  "surfaces_rendered",
  "surfaces_skipped",
  "surfaces_unchanged",
  "surfaces_allocated",
  "surface_pixels",
  "slot_calls",
  "slot_bytes",
  "slot_fallbacks",
  "use_programs",
] as const;
type StatName = (typeof STAT_FIELDS)[number];

const params = new URLSearchParams(location.search);
const statusEl = document.getElementById("status");
const canvas = document.getElementById("frame") as HTMLCanvasElement;

function setState(state: BenchState): void {
  window.__bench = state;
  if (statusEl) statusEl.textContent = `${state.state}: ${state.detail}`;
}

const nowUs = (): number => performance.now() * 1000;
const nextFrame = (): Promise<number> =>
  new Promise((res) => requestAnimationFrame(res));

async function put(nonce: string, name: string, body: BodyInit): Promise<void> {
  const res = await fetch(`/evidence/${nonce}/${name}`, {
    method: "PUT",
    body,
  });
  if (!res.ok) throw new Error(`PUT ${name}: ${res.status}`);
}

function median(values: number[]): number {
  if (values.length === 0) return 0;
  const s = [...values].sort((a, b) => a - b);
  const m = s.length >> 1;
  return s.length % 2 ? s[m] : (s[m - 1] + s[m]) / 2;
}

function percentile(values: number[], p: number): number {
  if (values.length === 0) return 0;
  const s = [...values].sort((a, b) => a - b);
  return s[Math.min(s.length - 1, Math.max(0, Math.ceil(p * s.length) - 1))];
}

function timerResolutionUs(): number {
  let best = Number.POSITIVE_INFINITY;
  let last = performance.now();
  for (let i = 0; i < 20000; i++) {
    const t = performance.now();
    if (t > last) {
      best = Math.min(best, t - last);
      last = t;
    }
  }
  return Math.round(best * 1000 * 1000) / 1000;
}

function makeWatchdog() {
  let hiddenMs = 0;
  let hides = 0;
  let hiddenSince: number | null =
    document.visibilityState === "visible" ? null : performance.now();
  const onChange = () => {
    if (document.visibilityState !== "visible") {
      hides++;
      hiddenSince = performance.now();
    } else if (hiddenSince !== null) {
      hiddenMs += performance.now() - hiddenSince;
      hiddenSince = null;
    }
  };
  document.addEventListener("visibilitychange", onChange);
  return {
    stop(): { hiddenMs: number; hides: number } {
      document.removeEventListener("visibilitychange", onChange);
      const open = hiddenSince === null ? 0 : performance.now() - hiddenSince;
      return { hiddenMs: hiddenMs + open, hides };
    },
  };
}

const hex = (bytes: Uint8Array): string =>
  Array.from(bytes, (b) => b.toString(16).padStart(2, "0")).join("");

/** Every payload of a store directory, by hash (prefetched: no I/O inside a timer). */
async function prefetchStore(store: string): Promise<Map<string, Uint8Array>> {
  const out = new Map<string, Uint8Array>();
  const res = await fetch(`${store}/index.jsonl`);
  if (!res.ok) return out;
  const ext: Record<string, string> = {
    "texture-2d": "grt",
    "mesh-surface": "grm",
    "shader-code": "grp",
  };
  const lines = (await res.text()).split("\n").filter(Boolean);
  await Promise.all(
    lines.map(async (line) => {
      const entry = JSON.parse(line) as { hash: string; type?: string };
      const e = ext[entry.type ?? "texture-2d"] ?? "grt";
      const r = await fetch(`${store}/sha256/${entry.hash}.${e}`);
      if (r.ok) out.set(entry.hash, new Uint8Array(await r.arrayBuffer()));
    }),
  );
  return out;
}

interface Sample {
  index: number;
  kind: string;
  seq: number;
  frame: number;
  total_us: number;
  decode_us: number;
  provide_us: number;
  program_us: number;
  apply_us: number;
  draw_us: number;
  evidence_hash_us: number;
  /** G7o2: the payloads' verify and decode on arrival, outside total_us. */
  payload_verify_us: number;
  /** G7o2 `prof=1` only: µs per core phase (`prof_names()`). */
  phases?: Record<string, number>;
  /** G7o2 `prof=1` only: the phases of payload_verify_us. */
  verify_phases?: Record<string, number>;
  provided: number;
  structural: number;
  executed_calls: number;
  expected_calls: number;
  lowered_draws: number;
  assembly_skips: number;
  merged_draws: number;
  item_bytes: number;
  vertex_bytes: number;
  index_bytes: number;
  texture_upload_bytes: number;
}

/** Inclusive transaction seq bounds. Null keeps the original whole-recording path. */
export function readReplayWindow(
  params: URLSearchParams,
): { from: number; to: number | null } | null {
  if (!params.has("from") && !params.has("to")) return null;
  const from = Number(params.get("from") ?? "1");
  const to = params.has("to") ? Number(params.get("to")) : null;
  if (
    params.get("from") === "" ||
    params.get("to") === "" ||
    !Number.isSafeInteger(from) ||
    from < 1 ||
    (to !== null && (!Number.isSafeInteger(to) || to < from))
  )
    throw new Error("replay window needs positive integer from <= to");
  return { from, to };
}

export async function runBench(
  benchParams = params,
  moduleOverride?: GswRsModule,
): Promise<void> {
  const arm = benchParams.get("arm") ?? "gsw-rs";
  if (arm !== "gsw-rs" && arm !== "gsw-rs-inline" && arm !== "gsw-rs-base")
    throw new Error(
      `arm must be gsw-rs, gsw-rs-inline or gsw-rs-base (got ${arm})`,
    );
  const core = benchParams.get("core") === "product" ? "product" : "bench";
  const digestNone = core === "product";
  const wasmDir = arm === "gsw-rs-base" ? "gsw-rs-base" : "gsw-rs";
  // A build without timers (an earlier base) runs unprofiled.
  const userTimings = benchParams.get("prof") === "1";
  let profile = userTimings;
  const input = benchParams.get("input");
  const store = benchParams.get("store");
  const name = benchParams.get("name") ?? "input";
  const nonce = benchParams.get("nonce") ?? "";
  const warmup = Number(benchParams.get("warmup") ?? "1");
  const repeats = Number(benchParams.get("repeats") ?? "1");
  const replayWindows = readReplayWindows(benchParams);
  const replayArms = readReplayArms(benchParams.get("arms"));
  const multi = replayWindows !== null || replayArms !== null;
  const traceReady = benchParams.get("trace-ready") === "1";
  const marked = multi || traceReady;
  const staticRoots = readStaticRoots(benchParams);
  const staticValues = staticRoots
    ? new Float32Array(staticRoots.length * 16)
    : null;
  if (staticValues) {
    for (let k = 0; k < staticValues.length; k += 16)
      staticValues.set([1, 0, 0, 1, 0, 0, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0], k);
  }
  const fastForward = benchParams.get("ff") === "1";
  const warmFrames = Number(benchParams.get("warm") ?? "0");
  if (
    benchParams.get("warm") === "" ||
    !Number.isSafeInteger(warmFrames) ||
    warmFrames < 0
  )
    throw new Error("warm must be a nonnegative integer");
  if (warmFrames > 0 && !fastForward) throw new Error("warm needs ff=1");
  const singleWindow = readReplayWindow(benchParams);
  const windows = replayWindows ?? [
    singleWindow ?? (multi ? { from: 1, to: null } : null),
  ];
  const missing = benchParams.get("missing") ?? "fail";
  if (missing !== "fail" && missing !== "skip")
    throw new Error("missing must be fail or skip");
  const skipMissing = missing === "skip";
  const missingSkipped = new Set<string>();
  const sabotage = (benchParams.get("sabotage") ?? "")
    .split(",")
    .filter(Boolean);
  const shotFrames = new Set(
    (benchParams.get("shot-frames") ?? "")
      .split(",")
      .filter(Boolean)
      .map(Number),
  );
  const shotSeqs = new Set(
    (benchParams.get("shot-seqs") ?? "").split(",").filter(Boolean).map(Number),
  );
  if (!input || !nonce) throw new Error("bench needs ?input= and ?nonce=");
  const corrupt = sabotage.includes("corrupt-payload");
  const backing = benchParams.has("backing")
    ? Number(benchParams.get("backing"))
    : null;
  if (
    backing !== null &&
    (!Number.isFinite(backing) || backing < 0 || backing > 1)
  )
    throw new Error("backing must be in 0..1");

  setState({ state: "running", detail: "loading rs-gsw-wasm" });
  const mod =
    moduleOverride ??
    ((await import(
      /* @vite-ignore */ `${location.origin}/${wasmDir}/rs_gsw_wasm.js`
    )) as GswRsModule);
  const wasmBytes = await (
    await fetch(`/${wasmDir}/rs_gsw_wasm_bg.wasm`)
  ).arrayBuffer();
  const exports = await mod.default({ module_or_path: wasmBytes });
  if (!mod.prof_enable) profile = false;
  const profNames = profile ? (mod.prof_names?.() ?? "").split(",") : [];
  mod.prof_enable?.(profile);
  const memory = exports.memory;
  const takePhases = (): Record<string, number> => {
    const v = mod.prof_take?.() ?? new Float64Array();
    const out: Record<string, number> = {};
    profNames.forEach((k, j) => {
      out[k] = v[j];
    });
    return out;
  };

  setState({ state: "running", detail: `fetching ${input}` });
  const data = new Uint8Array(await (await fetch(input)).arrayBuffer());
  const payloads = store ? await prefetchStore(store) : new Map();

  // G7o2: verify payloads on arrival when the build can (`gsw-rs-base` on an earlier build cannot).
  const stagingBuild = typeof mod.GswRs.prototype.stage_payload === "function";
  const staging = stagingBuild && !sabotage.includes("verify-in-frame");
  const gs = new mod.GswRs(
    canvas,
    JSON.stringify({
      digest: digestNone
        ? "none"
        : arm === "gsw-rs-inline"
          ? "inline"
          : "deferred",
      ...(digestNone ? { log: "summary" } : {}),
      sabotage,
      ablate: benchParams.get("ablate") ?? "",
      groupSink: benchParams.get("groupsink") !== "0",
      groupPassInventory: benchParams.get("group-pass-inventory") === "1",
      ...(backing !== null ? { backing: String(backing) } : {}),
      format: "rgb10a2",
      ...(benchParams.has("gpu-format-mask")
        ? { gpu_format_mask: benchParams.get("gpu-format-mask") }
        : {}),
    }),
  );
  if (fastForward && (!gs.set_no_execute || !gs.resync_executor))
    throw new Error(
      "ff=1 needs a build with set_no_execute and resync_executor",
    );
  const memoOn =
    fastForward &&
    benchParams.get("memo") !== "0" &&
    staging &&
    typeof gs.memo_stage === "function" &&
    typeof gs.set_prefix_memo === "function" &&
    !sabotage.some((name) =>
      ["corrupt-payload", "verify-in-frame", "skip-payload-hash"].includes(
        name,
      ),
    );
  if (memoOn) gs.set_prefix_memo!(true);
  const policy = renderPolicyJson(benchParams.get("policy"));
  if (policy !== null && !replayArms) {
    if (!gs.set_policy) throw new Error("build lacks set_policy");
    gs.set_policy(policy);
  }
  // Step 1 (Q14c, file mode): the recording enters wasm memory ONCE, outside every timer.
  const ptr = gs.alloc_recording(data.length);
  new Uint8Array(memory.buffer, ptr, data.length).set(data);
  const recordCount = gs.load(data.length);
  if (recordCount < 0) throw new Error(`load: ${gs.error()}`);

  // Re-derived whenever memory grew (growth detaches views, Q14c step 5).
  let statsView: Uint32Array | null = null;
  let statsBuffer: ArrayBuffer | null = null;
  const stats = (): Record<StatName, number> => {
    if (statsBuffer !== memory.buffer || !statsView) {
      statsBuffer = memory.buffer;
      statsView = new Uint32Array(
        memory.buffer,
        gs.stats_ptr(),
        STAT_FIELDS.length,
      );
    }
    const out = {} as Record<StatName, number>;
    STAT_FIELDS.forEach((k, i) => {
      out[k] = (statsView as Uint32Array)[i];
    });
    return out;
  };

  if (traceReady) {
    setState({ state: "running", detail: "waiting for trace" });
    while (!window.__benchTraceReady)
      await new Promise((resolve) => setTimeout(resolve, 10));
  }
  const repeatResults: unknown[] = [];
  let activeAblate = benchParams.get("ablate") ?? "";
  let warm: { frames: number; ms: number } | undefined;
  const warmPasses = Number(warmFrames > 0 && repeats > 0);
  for (let pass = 0; pass < warmup + repeats + warmPasses; pass++) {
    const isWarmPass = warmPasses > 0 && pass === warmup;
    const r = pass - Number(warmPasses > 0 && pass > warmup);
    const isWarmup = r < warmup || isWarmPass;
    const warmStart = isWarmPass ? performance.now() : 0;
    setState({
      state: "running",
      detail: isWarmPass
        ? `${name} ${arm} warm ${warmFrames}`
        : `${name} ${arm} ${isWarmup ? "warmup" : "repeat"} ${isWarmup ? r + 1 : r - warmup + 1}`,
    });
    if (gs.reset() < 0) throw new Error(`reset: ${gs.error()}`);
    const repeatArm = replayArms?.[r % replayArms.length];
    if (repeatArm) {
      if (!gs.set_policy) throw new Error("build lacks set_policy");
      gs.set_policy(repeatArm.policy ?? policy ?? "{}");
      const selector = repeatArm.ablate ?? benchParams.get("ablate") ?? "";
      if (selector || activeAblate) {
        if (!gs.set_ablate) throw new Error("build lacks set_ablate");
        gs.set_ablate(selector);
        activeAblate = selector;
      }
    }
    let staticRegistered = false;
    let executionOff = false;
    let prefixRestored = false;
    if (fastForward) gs.set_no_execute!(false);
    if (gs.start() < 0) throw new Error(`start: ${gs.error()}`);
    if (backing !== null) {
      const css = canvas.getBoundingClientRect();
      canvas.style.width = `${css.width}px`;
      canvas.style.height = `${css.height}px`;
    }
    await nextFrame();
    let windowIndex = 0;
    let replayWindow = windows[windowIndex];
    let watchdog = isWarmPass ? null : makeWatchdog();
    let warmPacedFrames = 0;
    let t0 = performance.now();
    let samples: Sample[] = [];
    let gpuTimer =
      !isWarmPass && benchParams.get("gpu-timer") === "1"
        ? new FrameGpuTimer(canvas.getContext("webgl2"))
        : null;
    let rafTimes: number[] = [];
    let longGaps: {
      gapMs: number;
      prevWorkMs: number;
      frame: number;
      seq: number;
      at_ms: number;
      epoch_ms: number;
    }[] = [];
    let gpuComplete: number[] = [];
    let fenceDrawEnd = -1;
    let prevWorkMs = 0;
    let lastRaf = -1;
    let error: string | null = null;
    let parityViolations = 0;
    let shots: { frame: number; seq: number; path: string }[] = [];
    let enteredWindow = false;
    let measuredFirst: number | null = null;
    let measuredLast: number | null = null;
    let finishedWindow = false;
    const advanceWindow = () => {
      finishedWindow = false;
      windowIndex++;
      replayWindow = windows[windowIndex];
      watchdog = isWarmPass ? null : makeWatchdog();
      warmPacedFrames = 0;
      t0 = performance.now();
      samples = [];
      gpuTimer =
        !isWarmPass && benchParams.get("gpu-timer") === "1"
          ? new FrameGpuTimer(canvas.getContext("webgl2"))
          : null;
      rafTimes = [];
      longGaps = [];
      gpuComplete = [];
      fenceDrawEnd = -1;
      prevWorkMs = 0;
      lastRaf = -1;
      error = null;
      parityViolations = 0;
      shots = [];
      enteredWindow = false;
      measuredFirst = null;
      measuredLast = null;
    };
    const finishWindow = async () => {
      if (marked && !isWarmup && measuredLast !== null) {
        performance.mark(`rs-bench:w:${r}:${windowIndex}:end`, {
          startTime: measuredLast,
        });
        performance.clearMarks(`rs-bench:w:${r}:${windowIndex}:end`);
      }
      if (
        replayWindow &&
        !error &&
        (samples.length === 0 ||
          samples[0].seq !== replayWindow.from ||
          (replayWindow.to !== null && samples.at(-1)?.seq !== replayWindow.to))
      )
        error = `replay window ${replayWindow.from}..${replayWindow.to ?? "end"} is not fully present in the recording`;
      // record-digest-complete (D31): every accepted record has its digest before evidence.
      let digestPending = 0;
      if (!error && !digestNone) {
        gs.digest();
        digestPending = stats().digests_pending;
        if (digestPending > 0)
          error = `record-digest-complete: ${digestPending} accepted record(s) without a digest`;
      }
      const gpu = gpuTimer ? await gpuTimer.finish() : null;
      const vis = watchdog!.stop();
      repeatResults.push({
        ...(multi
          ? {
              arm: repeatArm?.name ?? arm,
              window: windowIndex,
              measured_s:
                measuredFirst === null || measuredLast === null
                  ? 0
                  : (measuredLast - measuredFirst) / 1000,
            }
          : {}),
        ...(multi || benchParams.has("ablate")
          ? { ablation: JSON.parse(gs.ablation_json()) }
          : {}),
        ...(gpu ? { gpu } : {}),
        core,
        canvas: {
          width: canvas?.width,
          height: canvas?.height,
          css_width: canvas?.style.width,
          css_height: canvas?.style.height,
          backing,
        },
        repeat: r,
        warmup: isWarmup,
        error,
        wall_ms: performance.now() - t0,
        heap_bytes: memory.buffer.byteLength,
        parity_violations: parityViolations,
        digest_pending: digestPending,
        staging,
        staging_build: stagingBuild,
        payload_verify: gs.payload_verify_json
          ? JSON.parse(gs.payload_verify_json())
          : null,
        ...(memoOn ? { prefix_memo: JSON.parse(gs.prefix_memo_json!()) } : {}),
        ...(staticRoots
          ? { static_cache: JSON.parse(gs.static_cache_json!()) }
          : {}),
        raf: {
          tp_ms: median(rafTimes),
          p95_ms: percentile(rafTimes, 0.95),
          max_ms: rafTimes.length ? Math.max(...rafTimes) : 0,
          intervals: rafTimes.length,
        },
        gpu_complete_ms: {
          count: gpuComplete.length,
          p50: median(gpuComplete),
          p95: percentile(gpuComplete, 0.95),
        },
        watchdog: {
          hiddenMs: vis.hiddenMs,
          hides: vis.hides,
          longGaps,
          tpMs: median(rafTimes),
        },
        shots,
        evidence: isWarmup ? null : JSON.parse(gs.evidence_json()),
        ...(replayWindow
          ? {
              measured: {
                first_seq: samples[0]?.seq ?? null,
                last_seq: samples.at(-1)?.seq ?? null,
                frames: samples.length,
              },
            }
          : {}),
        samples,
      });
      finishedWindow = true;
    };
    for (let i = 1; i < recordCount; i++) {
      // File-mode transactions are consecutive. Resources between transactions retain seq.
      // Use the next transaction's seq to pace the boundary without accepting it early.
      const previousSeq = replayWindow ? stats().seq : 0;
      if (
        replayWindow &&
        replayWindow.to !== null &&
        enteredWindow &&
        previousSeq >= replayWindow.to
      ) {
        if (!multi || windowIndex + 1 === windows.length) break;
        if (!isWarmPass) await finishWindow();
        if (error) break;
        advanceWindow();
      }
      const inReplayWindow =
        !replayWindow || previousSeq + 1 >= replayWindow.from;
      const paced =
        inReplayWindow && (!isWarmPass || warmPacedFrames < warmFrames);
      if (fastForward && !paced && !executionOff) {
        executionOff = true;
        gs.set_no_execute!(true);
      }
      if (replayWindow && inReplayWindow && !enteredWindow) {
        if (prefixRestored) {
          // Let the last prefix draw submit and finish before starting any window timers.
          await nextFrame();
          while (gs.poll_fence() === 0) await nextFrame();
          prefixRestored = false;
        }
        t0 = performance.now();
        gs.reset_ablation_totals?.();
        fenceDrawEnd = -1;
        enteredWindow = true;
      }
      const ts = paced ? await nextFrame() : 0;
      const cbStart = performance.now();
      gpuTimer?.poll();
      if (paced && !isWarmPass) {
        if (lastRaf >= 0 && ts - lastRaf > 250)
          longGaps.push({
            gapMs: ts - lastRaf,
            prevWorkMs,
            frame: rafTimes.length,
            seq: i, // Record index about to be accepted (includes resource records).
            at_ms: ts - t0,
            epoch_ms: performance.timeOrigin + ts,
          });
        if (lastRaf >= 0) rafTimes.push(ts - lastRaf);
        lastRaf = ts;
        // gpu_complete (report-only): the previous frame's fence, polled before this frame's work.
        if (fenceDrawEnd >= 0 && gs.poll_fence() === 1) {
          gpuComplete.push(performance.now() - fenceDrawEnd);
          fenceDrawEnd = -1;
        }
      }
      const a = nowUs();
      let code = gs.accept(i);
      const decodeUs = nowUs() - a;
      let provideUs = 0;
      let provideStart = a + decodeUs;
      let verifyUs = 0;
      let verifyPhases: Record<string, number> | undefined;
      let provided = 0;
      if (code === ACCEPT_NEEDS_PAYLOADS) {
        const n = gs.needed_count();
        const hashes = new Uint8Array(
          memory.buffer,
          gs.needed_ptr(),
          32 * n,
        ).slice();
        const names: string[] = [];
        for (let k = 0; k < n; k++)
          names.push(hex(hashes.subarray(32 * k, 32 * k + 32)));
        if (skipMissing) {
          // Deferring removes the hash from the core's needed queue, so later provides keep
          // their cursor aligned and apply can leave the unavailable resource cold.
          for (let k = names.length - 1; k >= 0; k--) {
            const h = names[k];
            if (payloads.has(h)) continue;
            if (!gs.defer_payload)
              throw new Error("missing=skip needs a build with defer_payload");
            if (gs.defer_payload(h) < 0) {
              error = `record ${i}: defer ${h}: ${gs.error()}`;
              break;
            }
            missingSkipped.add(h);
            names.splice(k, 1);
          }
          if (error) break;
        }
        // G7o2: the fetch completion verifies and decodes each payload as it arrives, ahead of
        // the frame that applies it (outside total_us).
        const v0 = nowUs();
        if (staging) {
          for (const h of names) {
            if (memoOn && executionOff && gs.memo_stage!(h) === 1) continue;
            let bytes = payloads.get(h);
            if (!bytes) {
              error = `record ${i}: payload ${h} not in the store`;
              break;
            }
            if (corrupt) {
              bytes = bytes.slice();
              bytes[bytes.length - 1] ^= 0x01;
            }
            const pp = gs.alloc_payload(bytes.length);
            new Uint8Array(memory.buffer, pp, bytes.length).set(bytes);
            if (
              (gs.stage_payload as (l: number, h: string) => number)(
                bytes.length,
                h,
              ) < 0
            ) {
              error = `record ${i}: stage ${h}: ${gs.error()}`;
              break;
            }
          }
        }
        verifyUs = nowUs() - v0;
        if (profile && staging) verifyPhases = takePhases();
        if (error) break;
        const p0 = nowUs();
        provideStart = p0;
        for (const h of names) {
          if (staging) {
            if ((gs.provide_staged as () => number)() < 0) {
              error = `record ${i}: provide ${h}: ${gs.error()}`;
              break;
            }
          } else {
            let bytes = payloads.get(h);
            if (!bytes) {
              error = `record ${i}: payload ${h} not in the store`;
              break;
            }
            if (corrupt) {
              bytes = bytes.slice();
              bytes[bytes.length - 1] ^= 0x01;
            }
            const pp = gs.alloc_payload(bytes.length);
            new Uint8Array(memory.buffer, pp, bytes.length).set(bytes);
            if (gs.provide(bytes.length) < 0) {
              error = `record ${i}: provide ${h}: ${gs.error()}`;
              break;
            }
          }
          provided++;
        }
        provideUs = nowUs() - p0;
        if (error) break;
        code = ACCEPT_TRANSACTION;
      }
      if (code < 0) {
        error = `record ${i}: ${gs.error()}`;
        break;
      }
      let applyUs = 0;
      let drawUs = 0;
      let programUs = 0;
      let programStart = a;
      let applyStart = a;
      let drawStart = a;
      if (code === ACCEPT_TRANSACTION) {
        // G7s: custom shaders this transaction names first, transpiled and compiled once per code
        // hash (inside the frame's total, as in the receiver page).
        const q0 = nowUs();
        programStart = q0;
        try {
          await resolvePrograms(gs, memory, null);
        } catch (e) {
          error = `record ${i}: programs: ${e instanceof Error ? e.message : String(e)}`;
          break;
        }
        programUs = nowUs() - q0;
        // Register AFTER the unmeasured prefix and BEFORE this frame's apply. The bake
        // then clones this transaction's shader TIME, including on the first shot.
        if (staticRoots && !staticRegistered && inReplayWindow) {
          if (!gs.set_overrides || !gs.static_cache_json)
            throw new Error(
              "static-root needs set_overrides and static_cache_json",
            );
          if (gs.set_overrides(staticRoots, staticValues!) < 0) {
            error = `record ${i}: static-root: ${gs.error()}`;
            break;
          }
          staticRegistered = true;
        }
        const b = nowUs();
        applyStart = b;
        if (gs.apply() < 0) {
          error = `record ${i}: apply: ${gs.error()}`;
          break;
        }
        // Execute the restore on the LAST unmeasured transaction. The next window
        // starts only after this draw and its fence drain, with ordinary incremental inputs.
        const restoreWindow =
          isWarmPass &&
          replayWindow?.to === stats().seq &&
          windows[windowIndex + 1]?.from === stats().seq + 1
            ? windows[windowIndex + 1]
            : replayWindow;
        if (
          fastForward &&
          executionOff &&
          restoreWindow &&
          stats().seq === restoreWindow.from - 1
        ) {
          // Retire any earlier frame's fence so this restore draw gets its own fence.
          while (gs.poll_fence() === 0) await nextFrame();
          gs.set_no_execute!(false);
          executionOff = false;
          if (gs.resync_executor!() < 0) {
            error = `record ${i}: resync: ${gs.error()}`;
            break;
          }
          prefixRestored = true;
        }
        const gpuSeq = gpuTimer ? stats().seq : 0;
        const inWindow =
          !replayWindow ||
          (gpuSeq >= replayWindow.from &&
            (replayWindow.to === null || gpuSeq <= replayWindow.to));
        const c = nowUs();
        drawStart = c;
        if (inWindow) gpuTimer?.begin(i, gpuSeq);
        const drawResult = gs.draw();
        if (inWindow) gpuTimer?.end();
        if (drawResult < 0) {
          error = `record ${i}: draw: ${gs.error()}`;
          break;
        }
        const d = nowUs();
        applyUs = c - b;
        drawUs = d - c;
        fenceDrawEnd = performance.now();
      }
      const total = nowUs() - a - verifyUs;
      const phases = profile ? takePhases() : undefined;
      // Lit programs link in the driver's background, and items stay unlit until the page settles
      // them. Outside the timed phases, so the next transaction draws the lit picture.
      while (gs.poll_programs && gs.linking_programs?.()) {
        const settled = gs.poll_programs();
        if (settled < 0 || settled >>> 16) {
          error = `record ${i}: program link: ${gs.error()}`;
          break;
        }
        if (gs.linking_programs()) await nextFrame();
      }
      if (error) break;
      // D31: the deferred record digest, after the frame's timed window, once per frame.
      let evidenceUs = 0;
      if (!digestNone && arm !== "gsw-rs-inline") {
        const e0 = nowUs();
        gs.digest();
        evidenceUs = nowUs() - e0;
      }
      const st = stats();
      if (
        code === ACCEPT_TRANSACTION &&
        st.executed_calls !== st.expected_calls
      )
        parityViolations++;
      if (userTimings && paced && !isWarmPass) {
        // Numeric bounds reuse the existing wall timers; diagnostics add no marks when off.
        const detail = { seq: st.seq, repeat: r, warmup: isWarmup };
        const measure = (phase: string, start: number, duration: number) =>
          performance.measure(`rs-bench:${phase}`, {
            start: start / 1000,
            duration: duration / 1000,
            detail,
          });
        measure("decode", a, decodeUs);
        // Payload verification sits between decode and provide, outside the bench total.
        measure("provide", provideStart, provideUs);
        measure("program", programStart, programUs);
        measure("apply", applyStart, applyUs);
        measure("draw", drawStart, drawUs);
        window.__benchTraceProgress = { seq: st.seq, warmup: isWarmup };
        // CDP has consumed these entries; do not retain a recording's worth in the JS timeline.
        for (const phase of ["decode", "provide", "program", "apply", "draw"])
          performance.clearMeasures(`rs-bench:${phase}`);
      }
      // Replay the prefix through the same accept/provide/program/apply/draw/digest path,
      // without rAF waits or samples. A window measures transactions, not resource records.
      if (
        replayWindow &&
        (code !== ACCEPT_TRANSACTION ||
          st.seq < replayWindow.from ||
          (replayWindow.to !== null && st.seq > replayWindow.to))
      )
        continue;
      if (isWarmPass) {
        if (code === ACCEPT_TRANSACTION && paced) warmPacedFrames++;
        window.__benchTraceProgress = { seq: st.seq, warmup: true };
        continue;
      }
      if (
        code === ACCEPT_TRANSACTION &&
        (shotFrames.has(st.frame) || shotSeqs.has(st.seq)) &&
        !isWarmup
      ) {
        const sp = gs.shot();
        const w = gs.target_width();
        const h = gs.target_height();
        const path = multi
          ? `shot-${name}-r${r}-w${windowIndex}-f${st.frame}.rgba`
          : `shot-${name}-f${st.frame}.rgba`;
        await put(
          nonce,
          path,
          new Uint8Array(memory.buffer, sp, w * h * 4).slice(),
        );
        if (benchParams.get("group-pass-inventory") === "1") {
          await put(
            nonce,
            `${path}.json`,
            JSON.stringify({
              seq: st.seq,
              ...JSON.parse(gs.evidence_json()),
            }),
          );
        }
        shots.push({ frame: st.frame, seq: st.seq, path });
      }
      if (marked) {
        if (measuredFirst === null) {
          measuredFirst = cbStart;
          if (!isWarmup) {
            performance.mark(`rs-bench:w:${r}:${windowIndex}:start`, {
              startTime: cbStart,
            });
            performance.clearMarks(`rs-bench:w:${r}:${windowIndex}:start`);
          }
        }
        measuredLast = cbStart;
      }
      samples.push({
        index: i,
        kind:
          code === ACCEPT_TRANSACTION
            ? "transaction"
            : code === ACCEPT_RESOURCE
              ? "resource"
              : code === ACCEPT_END
                ? "end"
                : String(code),
        seq: st.seq,
        frame: st.frame,
        total_us: total,
        decode_us: decodeUs,
        provide_us: provideUs,
        program_us: programUs,
        apply_us: applyUs,
        draw_us: drawUs,
        evidence_hash_us: evidenceUs,
        payload_verify_us: verifyUs,
        ...(phases ? { phases } : {}),
        ...(verifyPhases ? { verify_phases: verifyPhases } : {}),
        provided,
        structural: st.structural,
        executed_calls: st.executed_calls,
        expected_calls: st.expected_calls,
        lowered_draws: st.lowered_draws,
        assembly_skips: st.assembly_skips,
        merged_draws: st.merged_draws,
        item_bytes: st.item_bytes,
        vertex_bytes: st.vertex_bytes,
        index_bytes: st.index_bytes,
        texture_upload_bytes: st.texture_upload_bytes,
      });
      prevWorkMs = performance.now() - cbStart;
    }
    if (isWarmPass) {
      if (error) throw new Error(`warm pass: ${error}`);
      warm = { frames: warmFrames, ms: performance.now() - warmStart };
      continue;
    }
    if (!finishedWindow) await finishWindow();
    // An exhausted recording can end exactly at a completed window. Still check the next
    // requested window, so it cannot disappear from an otherwise successful result.
    if (multi && !error && windowIndex + 1 < windows.length) {
      advanceWindow();
      await finishWindow();
    }
    if (error) break;
  }
  setState({ state: "running", detail: "uploading results" });
  await put(
    nonce,
    `bench-${name}-${arm}.json`,
    JSON.stringify({
      schema: "render-stream-gate7x-rs-bench/1",
      arm,
      input: { url: input, name, bytes: data.length, records: recordCount },
      page: {
        userAgent: navigator.userAgent,
        crossOriginIsolated: self.crossOriginIsolated === true,
        timer_resolution_us: timerResolutionUs(),
        devicePixelRatio: window.devicePixelRatio,
        // The browser build's architecture and bitness (a 32-bit renderer runs wasm i64 as pairs).
        architecture: await (
          navigator as Navigator & {
            userAgentData?: {
              getHighEntropyValues(h: string[]): Promise<unknown>;
            };
          }
        ).userAgentData
          ?.getHighEntropyValues(["architecture", "bitness", "platformVersion"])
          .catch(() => null),
      },
      warmup,
      repeats,
      ...(warm ? { warm } : {}),
      ...(skipMissing ? { missing_skipped: [...missingSkipped].sort() } : {}),
      ...(multi
        ? {
            ...(replayWindows ? { windows: replayWindows } : {}),
            ...(replayArms ? { arms: replayArms } : {}),
          }
        : singleWindow
          ? { window: singleWindow }
          : {}),
      sabotage,
      ...(benchParams.has("ablate")
        ? { ablation: JSON.parse(gs.ablation_json()) }
        : {}),
      results: repeatResults,
    }),
  );
  if (benchParams.has("ablate")) console.info("ablation", gs.ablation_json());
  gs.free();
  setState({
    state: "done",
    detail: `${name} ${arm}: ${repeatResults.length} runs`,
  });
}

(params.get("mode") === "idle"
  ? Promise.resolve()
  : params.get("mode") === "oracle"
    ? import("./oracle").then(({ runOracle }) => runOracle())
    : runBench()
).catch((e: unknown) => {
  const message = e instanceof Error ? e.message : String(e);
  setState({ state: "error", detail: message, error: message });
});

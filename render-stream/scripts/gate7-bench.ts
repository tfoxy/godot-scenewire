#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Gate 7 decode/apply microbench driver. One
// command per receiver arm and environment, called by run-gate7.sh's g7-bench group (and directly
// by G7m):
//
//   gate7-bench.ts --arm native --inputs <inputs.json> --out <dir> --binary <template> \
//       --receiver-dir <receiver/>                                   # desktop native, headless
//       [--core rust] [--core-ext <rs_core.gdextension>] [--taskset <cpus>]
//                                            # G7xn: RS_RECEIVER_CORE_EXT; G7gd: rust only
//   gate7-bench.ts --arm gsw-ts --inputs <inputs.json> --out <dir>      # desktop Chromium (D9)
//   gate7-bench.ts --arm gsw-ts --env device --device g31 --inputs <inputs.json> --out <dir> [--probes]
//   gate7-bench.ts --arm web --inputs <inputs.json> --out <dir>        # desktop Chromium, web export
//   gate7-bench.ts --arm web --env device --device g31 --inputs <inputs.json> --out <dir>
//       [--core rust]            # G7xw: the `Web (rust core)` bundle, legs named `-web-rs`
//                                # (G7gd removed the GDScript core: `rust` is the only value)
//   gate7-bench.ts --arm gsw-rs|gsw-rs-inline [--rs-build <dir>] ...  # G7x: rs-gsw-wasm (Q14c)
//   gate7-bench.ts --arm gsw-basis --basis-store <store> --out <dir> [--env device --device g31]
//       [--basis-copies K]   # G8kb: GSW's KTX2 transcoder worker (ms/Mpx per D14 target) and the
//                            # GPU memory of K copies of each texture as decoded RGBA8 vs its
//                            # transcode (web/bench/basis.html; G8kb)
//   gate7-bench.ts --interleave gsw-ts,gsw-rs,gsw-rs-inline --rounds 5 ...  # G7x's bench protocol
//   gate7-bench.ts --interleave gsw-rs-base,gsw-rs --rs-build-base <dir> ...  # G7o2: before/after
//       [--windows a-b,c-d --arms-json <file> --extra-query 'k=v&...']
//       [--static-root <id>[,<id>]] # cache through overrides at the first window frame
//       [--ablate <selector>] # the page's shared ablation selector, e.g. drop:noop,plain:shader:*
//       [--backing <scale>]  # scale in (0, 1]; canvas backing scale (CSS stretched); the fill-proportional share
//       [--trace-seconds N] # Trace before replay through page done, split on measured-window marks
//       [--trace-compression gzip|none] # CDP stream compression (default gzip)
//       [--warm-frames N] # Rust replay: warm N frames per window before measuring (needs ff=1)
//       [--trace-format json|proto] # Default proto; pinned host traceconv supplies JSON for analysis
//       [--trace-categories a,b,c] # CDP included categories (default collector categories)
//       [--missing skip] # Rust replay: leave absent store payloads cold
//       [--profile]   # G7o2: the core's phase timers on in every Rust page (diagnostics only)
// `gsw-ts` is the TypeScript arm (G7x renamed it; G7a retired its `gsw` alias: since G7a the GSW
// receiver is the Rust core, so `gsw` alone no longer names this arm).
//
// Every arm replays each input of inputs.json (render-stream-gate7-bench-inputs/1) once as a warmup
// and then `--repeats` (5) times, one record per frame:
//   native: receiver.gd file mode (`--headless`, one record per _process, exactly G6c's replay) with
//           RS_RECEIVER_PERF_OUT and RS_RECEIVER_LOG=summary: rs_perf's decode_us and apply_us. The
//           warmup run fills a fresh cache; the repeats run warm on it.
//   gsw:    web/bench/ bundled by esbuild (platform browser), served cross-origin isolated by
//           browser-harness.ts's HarnessServer; decode/hash/validate/resolve per record per rAF.
//           Desktop: launchHarnessBrowser + checkBrowserProvenance (D9). Device: openHarnessDevice
//           + checkDeviceProvenance (D24, Q13b), the device sampler, and the watchdog per repeat.
//           Rust keeps valid repeats, retrying once on page errors or an empty window/arm cell;
//           TypeScript retries the whole input once. Optional probes cover Q13a/Q13b.
//   web:    the G7e web export of receiver/ (build-web-receiver.sh, reused/cached by source sha256),
//           one fresh page per warmup/repeat at receiver.html?env=<base64url JSON>, the SAME file-mode
//           replay as native (RS_RECEIVER_RECORDING/_STORE_DIR mapped to same-origin URLs the harness
//           serves, RS_RECEIVER_OUT/_PERF_OUT in-memory paths RsIo PUTs to RS_RECEIVER_EVIDENCE_URL at
//           exit, Q4) rather than a second, embedded-recording build: G7e's HTTPClient source-fetch
//           path already generalizes to this, so no new export mode is needed. The canvas size must
//           equal the session's logical_size (a browser is never "headless", so receiver.gd's hard
//           viewport-mismatch check applies, unlike native/GSW) -- every bench input is the project's
//           640x360 default except gate6-hd's own 1920x1080 fixture (WEB_CANVAS_SIZE below). Device:
//           one self-contained rAF probe (the same web/bench/ page GSW uses, mode=probe) measures this
//           run's T_p for the decision rule, since the GDScript receiver reports no rAF timing itself.
// Leg names (the g7-bench vocabulary): native-bench-<input>, ctl-bench-<input>-<gsw|web>,
// dev-bench-<input>-<gsw|web>-<device>. Each leg writes <out>/<leg>/summary.json; the arm writes
// <out>/<arm-env>.json. A harness refusal (browser-provenance, device-provenance,
// device-unavailable, device-orientation) is recorded as `harness-refused`, exit 3.

import { spawn, spawnSync } from "node:child_process";
import { randomBytes } from "node:crypto";
import {
  copyFileSync,
  cpSync,
  existsSync,
  mkdirSync,
  readdirSync,
  readFileSync,
  statSync,
  symlinkSync,
  writeFileSync,
} from "node:fs";
import { mkdir, readFile, rm, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

import { build } from "esbuild";
import { readReplayArms, readReplayWindows } from "../web/bench/policy";
import {
  BACKGROUND_THROTTLING_ARGS,
  BROWSER_LAUNCH_ARGS,
  checkBrowserProvenance,
  checkDeviceProvenance,
  type DeviceHarness,
  type DeviceId,
  type HarnessEnv,
  HarnessRefusal,
  HarnessServer,
  HarnessUsageError,
  launchHarnessBrowser,
  loadDeviceTable,
  openHarnessDevice,
  resolveDeviceSelection,
  startHarnessTrace,
} from "./lib/browser-harness";
import { probeDeviceAdb } from "./lib/device-probes";
import { DeviceSampler } from "./lib/device-sampler";
import { readTrace, windowFrameBudgets } from "./lib/frame-budget";
import {
  type TraceConverter,
  type TraceOptions,
  verifyTraceConverter,
} from "./lib/frame-budget-trace";
import {
  type BenchInputSummary,
  decide,
  type GswBenchJson,
  type NativePerfJson,
  summarizeGswBench,
  summarizeNativeBench,
} from "./lib/gate7-bench-summary";
import { base64url } from "./lib/gate7-web-legs";
import {
  ARMS_7X,
  type Arm7x,
  judge,
  pageRetryDecision,
  planInterleaved,
  type RoundResult,
  type RsBenchJson,
  summarizeRsPage,
  summarizeTsPage,
  tableRows,
} from "./lib/gate7x-bench";
import { buildBasisTranscoder, buildGswBundle } from "./lib/gsw-bundle";
import { type QuietHold, quietAcquire } from "./lib/quiet-lock";

const SCRIPT_DIR = dirname(fileURLToPath(import.meta.url));
const BENCH_DIR = join(SCRIPT_DIR, "..", "web", "bench");

export interface BenchInput {
  name: string;
  recording: string;
  store: string | null;
  transactions: number | null;
  source: string;
}

interface Args {
  arm: "native" | "gsw-ts" | "gsw-rs" | "gsw-rs-inline" | "web" | "gsw-basis";
  /** G8kb (--arm gsw-basis): a basis-uastc resource store (its sha256/*.ktx2 are the inputs) and
   * the copies of each texture the GPU-memory arms upload. */
  basisStore: string | undefined;
  basisCopies: number;
  /** The gpu arms, in order (default none,decoded,uastc,decoded,uastc). A driver's freed texture
   * memory is pooled for the page's GPU process, so a clean per-delivery delta needs the arm first
   * on a fresh Chrome: one invocation per delivery. */
  basisDeliveries: string[];
  /** A native gate 8 basis receiver leg (g8ku/receiver-upgrade): its recording, store and shot
   * seqs replayed by the real GSW receiver on this browser, under upgrade and under decoded. */
  basisReceiver: string | undefined;
  /** G7x: the arms of the interleaved rounds (empty: the single `arm`). */
  interleave: Arm7x[];
  rounds: number;
  /** G7x: the built rs-core output (scripts/build-rs-core.sh), for the Rust arms. */
  rsBuild: string;
  /** G7o2: a second (earlier) rs-core build, the `gsw-rs-base` arm's. */
  rsBuildBase: string | undefined;
  /** G7o2: `prof=1` on every Rust page (per-sample core phases; never a budget run). */
  profile: boolean;
  traceSeconds: number;
  traceCompression: "gzip" | "none";
  traceFormat: "json" | "proto";
  traceCategories: string[] | undefined;
  fromSeq: number | undefined;
  toSeq: number | undefined;
  windows: string | undefined;
  armsJson: string | undefined;
  extraQuery: string | undefined;
  staticRoot: string | undefined;
  /** The Rust page's `ablate=` selector (shared ablation); unset leaves the URL untouched. */
  ablate: string | undefined;
  /** The Rust page's `backing=` canvas backing scale in (0, 1]; unset leaves the URL untouched. */
  backing: number | undefined;
  missing: "fail" | "skip";
  /** G7x: Rust-arm sabotages (drop-draws, stale-item-row, digest-skip, skip-payload-hash). */
  rsSabotage: string[];
  /** G7x: host frames whose RGB10_A2 target the Rust arm reads back (pace checks). */
  shotFrames: number[];
  /** G7x: transaction seqs to shoot likewise (the scene's settle seqs). */
  shotSeqs: number[];
  env: HarnessEnv;
  device: string | undefined;
  inputs: string;
  out: string;
  warmup: number;
  warmFrames: number | undefined;
  repeats: number;
  binary: string | undefined;
  receiverDir: string | undefined;
  probes: boolean;
  holdSeconds: number;
  adbBin: string | undefined;
  only: string[];
  /** /G7o1; `gsw` only, ignored by `native` and `web` (the Godot receiver
   * decides: inline natively, deferred on the web export). */
  recordDigest: "inline" | "deferred";
  /** G7xn: the native arm's receiver core; its legs are `native-rs-bench-*`. G7xw: also the web
   * arm's (build-web-receiver.sh); its legs are `*-web-rs[-<id>]`. G7gd: always `rust`, the only
   * core (kept as a field so the arm and leg reports keep their `core`). */
  core: "rust";
  /** G7xn: RS_RECEIVER_CORE_EXT for `--core rust` (default: the receiver's own). */
  coreExt: string | undefined;
  /** G7xn: run each native receiver under `taskset -c <cpus>` (a quieter, comparable core). */
  taskset: string | undefined;
  /** G7o2: a second (earlier) web bundle; each warmup/repeat then runs it and the current one
   * back to back (legs `*-web-rs-base`), the web export's before/after arms. */
  webBundleBase: string | undefined;
}

export function parseArgs(argv: string[]): Args {
  const a: Args = {
    arm: "gsw-ts",
    interleave: [],
    rounds: 5,
    rsBuildBase: undefined,
    profile: false,
    traceSeconds: 0,
    traceCompression: "gzip",
    traceFormat: "proto",
    traceCategories: undefined,
    fromSeq: undefined,
    toSeq: undefined,
    windows: undefined,
    armsJson: undefined,
    extraQuery: undefined,
    staticRoot: undefined,
    ablate: undefined,
    backing: undefined,
    missing: "fail",
    webBundleBase: undefined,
    rsBuild: join(
      SCRIPT_DIR,
      "..",
      "..",
      "..",
      "artifacts",
      "render-stream",
      "rs-core",
      "latest",
    ),
    rsSabotage: [],
    shotFrames: [],
    shotSeqs: [],
    env: "desktop",
    device: undefined,
    inputs: "",
    out: "",
    warmup: 1,
    warmFrames: undefined,
    repeats: 5,
    binary: undefined,
    receiverDir: undefined,
    probes: false,
    holdSeconds: 30,
    adbBin: undefined,
    only: [],
    recordDigest: "inline",
    core: "rust",
    coreExt: undefined,
    taskset: undefined,
    basisStore: undefined,
    basisCopies: 32,
    basisDeliveries: ["none", "decoded", "uastc", "decoded", "uastc"],
    basisReceiver: undefined,
  };
  for (let i = 0; i < argv.length; i++) {
    const v = () => {
      const x = argv[++i];
      if (x === undefined)
        throw new HarnessUsageError(`${argv[i - 1]} needs a value`);
      return x;
    };
    switch (argv[i]) {
      case "--":
        break;
      case "--arm": {
        const arm = v();
        if (
          arm !== "native" &&
          arm !== "gsw-ts" &&
          arm !== "gsw-rs" &&
          arm !== "gsw-rs-inline" &&
          arm !== "web" &&
          arm !== "gsw-basis"
        )
          throw new HarnessUsageError(
            `--arm must be native, gsw-ts, gsw-rs, gsw-rs-inline, web or gsw-basis (got ${arm}; G7a retired the gsw alias)`,
          );
        a.arm = arm;
        break;
      }
      case "--interleave": {
        const list = v()
          .split(",")
          .map((x) => x.trim())
          .filter(Boolean);
        for (const x of list)
          if (!(ARMS_7X as readonly string[]).includes(x))
            throw new HarnessUsageError(
              `--interleave takes ${ARMS_7X.join(",")} (got ${x})`,
            );
        a.interleave = list as Arm7x[];
        a.arm = "gsw-ts";
        break;
      }
      case "--rounds":
        a.rounds = Number(v());
        break;
      case "--rs-build":
        a.rsBuild = resolve(v());
        break;
      case "--basis-store":
        a.basisStore = resolve(v());
        break;
      case "--basis-copies":
        a.basisCopies = Number(v());
        break;
      case "--basis-receiver":
        a.basisReceiver = resolve(v());
        break;
      case "--basis-deliveries": {
        const list = v().split(",").filter(Boolean);
        for (const d of list)
          if (!["none", "decoded", "uastc"].includes(d))
            throw new HarnessUsageError(
              `--basis-deliveries takes none, decoded, uastc (got ${d})`,
            );
        a.basisDeliveries = list;
        break;
      }
      case "--rs-build-base":
        a.rsBuildBase = resolve(v());
        break;
      case "--windows":
        a.windows = v();
        break;
      case "--arms-json":
        a.armsJson = readFileSync(resolve(v()), "utf8");
        break;
      case "--static-root":
        a.staticRoot = v();
        break;
      case "--extra-query":
        a.extraQuery = v();
        break;
      case "--ablate":
        a.ablate = v();
        break;
      case "--backing": {
        const raw = v();
        const backing = raw.trim() === "" ? Number.NaN : Number(raw);
        if (!Number.isFinite(backing) || backing <= 0 || backing > 1)
          throw new HarnessUsageError(
            `--backing must be a number greater than 0 and at most 1 (got ${raw})`,
          );
        a.backing = backing;
        break;
      }
      case "--from":
        a.fromSeq = Number(v());
        break;
      case "--missing": {
        const mode = v();
        if (mode !== "fail" && mode !== "skip")
          throw new HarnessUsageError("--missing takes fail or skip");
        a.missing = mode;
        break;
      }
      case "--to":
        a.toSeq = Number(v());
        break;
      case "--trace-compression": {
        const compression = v();
        if (compression !== "gzip" && compression !== "none")
          throw new HarnessUsageError("--trace-compression takes gzip or none");
        a.traceCompression = compression;
        break;
      }
      case "--trace-format": {
        const format = v();
        if (format !== "json" && format !== "proto")
          throw new HarnessUsageError("--trace-format takes json or proto");
        a.traceFormat = format;
        break;
      }
      case "--trace-categories": {
        const categories = v()
          .split(",")
          .map((category) => category.trim());
        if (categories.some((category) => category.startsWith("-")))
          throw new HarnessUsageError(
            "--trace-categories takes includes only; exclusions are offline-only",
          );
        if (
          categories.some((category) => !category || category.startsWith("--"))
        )
          throw new HarnessUsageError(
            "--trace-categories needs a non-empty comma list",
          );
        a.traceCategories = categories;
        break;
      }
      case "--trace-seconds":
        a.traceSeconds = Number(v());
        break;
      case "--trace-from-seq":
        throw new HarnessUsageError(
          "--trace-from-seq removed: traces start before the replay; use --from/--to",
        );
      case "--profile":
        a.profile = true;
        break;
      case "--web-bundle-base":
        a.webBundleBase = resolve(v());
        break;
      case "--rs-sabotage":
        a.rsSabotage = v()
          .split(",")
          .map((x) => x.trim())
          .filter(Boolean);
        break;
      case "--shot-frames":
        a.shotFrames = v().split(",").filter(Boolean).map(Number);
        break;
      case "--shot-seqs":
        a.shotSeqs = v().split(",").filter(Boolean).map(Number);
        break;
      case "--env": {
        const env = v();
        if (env !== "desktop" && env !== "device")
          throw new HarnessUsageError(
            `--env must be desktop or device (got ${env})`,
          );
        a.env = env;
        break;
      }
      case "--device":
        a.device = v();
        break;
      case "--inputs":
        a.inputs = resolve(v());
        break;
      case "--out":
        a.out = resolve(v());
        break;
      case "--warmup":
        a.warmup = Number(v());
        break;
      case "--warm-frames":
        a.warmFrames = Number(v());
        if (!Number.isSafeInteger(a.warmFrames) || a.warmFrames < 1)
          throw new HarnessUsageError("--warm-frames needs a positive integer");
        break;
      case "--repeats":
        a.repeats = Number(v());
        break;
      case "--binary":
        a.binary = resolve(v());
        break;
      case "--receiver-dir":
        a.receiverDir = resolve(v());
        break;
      case "--probes":
        a.probes = true;
        break;
      case "--hold-seconds":
        a.holdSeconds = Number(v());
        break;
      case "--adb":
        a.adbBin = v();
        break;
      case "--only":
        a.only = v()
          .split(",")
          .map((s) => s.trim())
          .filter(Boolean);
        break;
      case "--record-digest": {
        const rd = v();
        if (rd !== "inline" && rd !== "deferred")
          throw new HarnessUsageError(
            `--record-digest must be inline or deferred (got ${rd})`,
          );
        a.recordDigest = rd;
        break;
      }
      case "--core": {
        const core = v();
        if (core !== "rust")
          throw new HarnessUsageError(
            `--core must be rust (got ${core}); G7gd removed the GDScript core`,
          );
        a.core = core;
        break;
      }
      case "--core-ext":
        a.coreExt = resolve(v());
        break;
      case "--taskset":
        a.taskset = v();
        break;
      default:
        throw new HarnessUsageError(`unknown argument ${argv[i]}`);
    }
  }
  if (a.arm === "gsw-basis") {
    if (!a.basisStore || !a.out)
      throw new HarnessUsageError(
        "--arm gsw-basis needs --basis-store and --out",
      );
  } else if (!a.inputs || !a.out)
    throw new HarnessUsageError("--inputs and --out are required");
  if (a.arm === "native" && a.env === "device")
    throw new HarnessUsageError(
      "the native arm runs on the desktop only (--env desktop)",
    );
  if (a.arm !== "native" && a.taskset)
    throw new HarnessUsageError("--taskset is a native-arm option");
  if (!Number.isFinite(a.traceSeconds) || a.traceSeconds < 0)
    throw new HarnessUsageError(
      "--trace-seconds needs a nonnegative finite number",
    );
  if (
    a.traceSeconds > 0 &&
    (!usesRustArm(a) || a.interleave.includes("gsw-ts"))
  )
    throw new HarnessUsageError(
      "tracing needs a Rust bench arm (gsw-rs, gsw-rs-inline or gsw-rs-base)",
    );
  if (
    a.missing === "skip" &&
    (!usesRustArm(a) || a.interleave.includes("gsw-ts"))
  )
    throw new HarnessUsageError("--missing skip needs Rust bench arms");
  if (a.fromSeq !== undefined || a.toSeq !== undefined) {
    if (!usesRustArm(a) || a.interleave.includes("gsw-ts"))
      throw new HarnessUsageError("--from/--to need Rust bench arms");
    if (
      (a.fromSeq !== undefined &&
        (!Number.isSafeInteger(a.fromSeq) || a.fromSeq < 1)) ||
      (a.toSeq !== undefined &&
        (!Number.isSafeInteger(a.toSeq) || a.toSeq < (a.fromSeq ?? 1)))
    )
      throw new HarnessUsageError(
        "--from/--to need positive integer from <= to",
      );
  }
  if (
    a.warmFrames !== undefined &&
    (!usesRustArm(a) || a.interleave.includes("gsw-ts"))
  )
    throw new HarnessUsageError("--warm-frames needs Rust bench arms");
  const extra = new URLSearchParams(a.extraQuery);
  const query = new URLSearchParams(extra);
  if (a.windows !== undefined) query.set("windows", a.windows);
  if (a.armsJson !== undefined) query.set("arms", a.armsJson);
  if (a.fromSeq !== undefined) query.set("from", String(a.fromSeq));
  if (a.toSeq !== undefined) query.set("to", String(a.toSeq));
  try {
    readReplayWindows(query);
    readReplayArms(query.get("arms"));
  } catch (e) {
    throw new HarnessUsageError(e instanceof Error ? e.message : String(e));
  }
  if (
    (a.windows !== undefined ||
      a.armsJson !== undefined ||
      a.extraQuery !== undefined ||
      a.staticRoot !== undefined ||
      a.ablate !== undefined ||
      a.backing !== undefined) &&
    (!usesRustArm(a) || a.interleave.includes("gsw-ts"))
  )
    throw new HarnessUsageError(
      "--windows/--arms-json/--extra-query/--static-root/--ablate/--backing need Rust bench arms",
    );
  if (a.interleave.length > 0 && (query.has("windows") || query.has("arms")))
    throw new HarnessUsageError(
      "--interleave cannot be combined with windows or arms",
    );
  return a;
}

export function benchLegName(
  armIn: Args["arm"] | Arm7x | "web-rs" | "web-rs-base" | "web-base",
  env: HarnessEnv,
  input: string,
  device: string | null,
): string {
  // G7a: the TypeScript arm's legs are named `-gsw-ts` (G7d's `-gsw` names retired with the alias).
  const arm = armIn;
  if (arm === "native") return `native-bench-${input}`;
  return env === "device"
    ? `dev-bench-${input}-${arm}-${device}`
    : `ctl-bench-${input}-${arm}`;
}

function loadInputs(path: string, only: string[]): BenchInput[] {
  const parsed = JSON.parse(readFileSync(path, "utf8")) as {
    schema?: string;
    inputs?: BenchInput[];
  };
  if (parsed.schema !== "render-stream-gate7-bench-inputs/1" || !parsed.inputs)
    throw new HarnessUsageError(
      `${path} is not render-stream-gate7-bench-inputs/1`,
    );
  return parsed.inputs.filter(
    (i) => only.length === 0 || only.includes(i.name),
  );
}

// ------------------------------------------------------------------------------------------ native

/** One bench arm's exclusive quiet hold (lib/quiet-lock.ts):
 * nested, and so free, when run-gate7.sh or `quiet.sh exclusive --` already holds it. */
function benchQuietHold(args: Args): Promise<QuietHold> {
  return quietAcquire(
    "exclusive",
    `g7-bench:${args.arm}-${args.env}${args.device ? `-${args.device}` : ""}`,
    { log: join(args.out, "quiet-lock.jsonl") },
  );
}

function strippedEnv(extra: Record<string, string>): Record<string, string> {
  const env: Record<string, string> = {};
  for (const [k, v] of Object.entries(process.env)) {
    if (v === undefined) continue;
    if (k === "DISPLAY" || k === "WAYLAND_DISPLAY" || /^(GRC|RS)_/.test(k))
      continue;
    env[k] = v;
  }
  return { ...env, ...extra };
}

function runProcess(
  argv: string[],
  env: Record<string, string>,
  dir: string,
  timeoutMs: number,
): Promise<number | null> {
  mkdirSync(dir, { recursive: true });
  return new Promise((res) => {
    const child = spawn(argv[0], argv.slice(1), {
      env,
      stdio: ["ignore", "pipe", "pipe"],
    });
    const chunks: Buffer[] = [];
    child.stdout.on("data", (c: Buffer) => chunks.push(c));
    child.stderr.on("data", (c: Buffer) => chunks.push(c));
    const timer = setTimeout(() => child.kill("SIGKILL"), timeoutMs);
    child.on("close", async (code) => {
      clearTimeout(timer);
      await writeFile(join(dir, "stdout.log"), Buffer.concat(chunks));
      await writeFile(join(dir, "exit-code.txt"), `${code ?? "null"}\n`);
      res(code);
    });
  });
}

async function runNativeArm(
  args: Args,
  inputs: BenchInput[],
): Promise<BenchInputSummary[]> {
  if (!args.binary || !args.receiverDir)
    throw new HarnessUsageError(
      "--arm native needs --binary and --receiver-dir",
    );
  const binary = args.binary;
  const receiverDir = args.receiverDir;
  const summaries: BenchInputSummary[] = [];
  for (const input of inputs) {
    const leg =
      args.core === "rust"
        ? `native-rs-bench-${input.name}`
        : benchLegName("native", "desktop", input.name, null);
    const legDir = join(args.out, leg);
    const cache = join(legDir, "cache");
    await rm(cache, { recursive: true, force: true });
    const perRepeat: {
      repeat: number;
      perf: NativePerfJson | null;
      exit: number | null;
    }[] = [];
    for (let r = 0; r < args.warmup + args.repeats; r++) {
      const dir = join(
        legDir,
        r < args.warmup ? `warmup-${r}` : `repeat-${r - args.warmup}`,
      );
      const env = strippedEnv({
        RS_RECEIVER_RECORDING: input.recording,
        RS_RECEIVER_OUT: join(dir, "applied.json"),
        RS_RECEIVER_CACHE_DIR: cache,
        RS_RECEIVER_CACHE_MODE: r === 0 ? "fresh" : "warm",
        RS_RECEIVER_PERF_OUT: join(dir, "perf.json"),
        RS_RECEIVER_LOG: "summary",
        ...(input.store ? { RS_RECEIVER_STORE_DIR: input.store } : {}),
        ...(args.profile ? { RS_RECEIVER_PERF_SAMPLES: "1" } : {}),
        ...(args.core === "rust" && args.coreExt
          ? { RS_RECEIVER_CORE_EXT: args.coreExt }
          : {}),
      });
      const argv = [
        ...(args.taskset ? ["taskset", "-c", args.taskset] : []),
        binary,
        "--headless",
        "--path",
        receiverDir,
      ];
      await mkdir(dir, { recursive: true });
      await writeFile(join(dir, "argv.txt"), `${argv.join("\n")}\n`);
      await writeFile(
        join(dir, "env.txt"),
        `${Object.entries(env)
          .filter(([k]) => k.startsWith("RS_"))
          .map(([k, v]) => `${k}=${v}`)
          .join("\n")}\n`,
      );
      const t0 = Date.now();
      const exit = await runProcess(argv, env, dir, 300_000);
      console.log(
        `gate7-bench: ${leg} ${r < args.warmup ? "warmup" : `repeat ${r - args.warmup}`} exit=${exit} ${Date.now() - t0} ms`,
      );
      if (r < args.warmup) continue;
      const perfPath = join(dir, "perf.json");
      perRepeat.push({
        repeat: r - args.warmup,
        perf: existsSync(perfPath)
          ? (JSON.parse(await readFile(perfPath, "utf8")) as NativePerfJson)
          : null,
        exit,
      });
    }
    const summary = summarizeNativeBench(input.name, perRepeat);
    await writeLegSummary(
      legDir,
      leg,
      summary,
      decide(summary, "desktop", null),
      {
        kind: "native",
        binary,
        core: args.core,
        taskset: args.taskset ?? null,
      },
    );
    summaries.push(summary);
  }
  return summaries;
}

// ------------------------------------------------------------------------------------------ gsw

/** G8kb: the basis bench page, GSW's transcoder worker and wasm (lib/gsw-bundle.ts's build), and
 * the store's KTX2 files with a manifest. */
async function buildBasisSite(args: Args, site: string): Promise<void> {
  copyFileSync(join(BENCH_DIR, "basis.html"), join(site, "basis.html"));
  for (const [entry, outfile] of [
    [join(BENCH_DIR, "basis-bench.ts"), "basis-bench.js"],
    [join(BENCH_DIR, "..", "basis-transcoder", "worker.ts"), "basis-worker.js"],
  ] as const)
    await build({
      entryPoints: [entry],
      bundle: true,
      platform: "browser",
      format: "esm",
      target: "es2022",
      conditions: ["development"],
      outfile: join(site, outfile),
      logLevel: "warning",
    });
  const transcoder = buildBasisTranscoder();
  await mkdir(join(site, "basis"), { recursive: true });
  copyFileSync(
    join(transcoder, "basis_transcoder.wasm"),
    join(site, "basis", "basis_transcoder.wasm"),
  );
  copyFileSync(
    join(transcoder, "build.json"),
    join(args.out, "basis-transcoder-build.json"),
  );
  const dir = join(args.basisStore ?? "", "sha256");
  const files = existsSync(dir)
    ? readdirSync(dir)
        .filter((f) => f.endsWith(".ktx2"))
        .sort()
    : [];
  if (files.length === 0)
    throw new HarnessUsageError(
      `--basis-store ${args.basisStore}: no sha256/*.ktx2`,
    );
  await mkdir(join(site, "inputs", "basis"), { recursive: true });
  // G8kb2: where the store holds the source pixels (a decoded .grt payload of the same size), the
  // quality mode measures against them too: its last width*height*channels bytes, copied as .src.
  const indexPath = join(args.basisStore ?? "", "index.jsonl");
  const stored = existsSync(indexPath)
    ? readFileSync(indexPath, "utf8")
        .split("\n")
        .filter(Boolean)
        .map(
          (l) =>
            JSON.parse(l) as {
              hash: string;
              format: string;
              width: number;
              height: number;
            },
        )
    : [];
  const manifest = files.map((f) => {
    copyFileSync(join(dir, f), join(site, "inputs", "basis", f));
    const head = readFileSync(join(dir, f)).subarray(20, 28);
    const w = head.readUInt32LE(0);
    const h = head.readUInt32LE(4);
    const src = stored.find(
      (e) =>
        e.width === w &&
        e.height === h &&
        (e.format === "RGBA8" || e.format === "RGB8") &&
        existsSync(join(dir, `${e.hash}.grt`)),
    );
    let source: { file: string; channels: number } | null = null;
    if (src) {
      const channels = src.format === "RGB8" ? 3 : 4;
      const raw = readFileSync(join(dir, `${src.hash}.grt`));
      if (
        raw.length >= w * h * channels &&
        raw.length - w * h * channels < 256
      ) {
        const name = `${f.replace(/\.ktx2$/, "")}.src`;
        writeFileSync(
          join(site, "inputs", "basis", name),
          raw.subarray(raw.length - w * h * channels),
        );
        source = { file: name, channels };
      }
    }
    return {
      name: f.replace(/\.ktx2$/, ""),
      file: f,
      bytes: statSync(join(dir, f)).size,
      source,
    };
  });
  await writeFile(
    join(site, "inputs", "basis", "manifest.json"),
    `${JSON.stringify(manifest)}\n`,
  );
  if (args.basisReceiver) {
    // The real GSW receiver (its bundle) and the native leg's recording and store.
    await buildGswBundle(join(site, "gsw-bundle"), args.rsBuild);
    const env = Object.fromEntries(
      readFileSync(join(args.basisReceiver, "env.txt"), "utf8")
        .split("\n")
        .filter((l) => l.includes("="))
        .map((l) => [l.slice(0, l.indexOf("=")), l.slice(l.indexOf("=") + 1)]),
    );
    const rec = env.RS_RECEIVER_RECORDING;
    const store = env.RS_RECEIVER_STORE_DIR;
    if (!rec || !store)
      throw new HarnessUsageError(
        `${args.basisReceiver}/env.txt names no recording or store`,
      );
    await mkdir(join(site, "receiver-input"), { recursive: true });
    copyFileSync(rec, join(site, "receiver-input", "recording.rs9"));
    cpSync(store, join(site, "receiver-input", "store"), { recursive: true });
    await writeFile(
      join(site, "receiver-input", "leg.json"),
      `${JSON.stringify({ native_leg: args.basisReceiver, shot_seqs: env.RS_RECEIVER_SHOT_SEQS ?? null })}\n`,
    );
  }
}

export async function buildSite(
  args: Args,
  inputs: BenchInput[],
): Promise<string> {
  const site = join(args.out, "site");
  await mkdir(join(site, "inputs"), { recursive: true });
  copyFileSync(join(BENCH_DIR, "index.html"), join(site, "index.html"));
  const result = await build({
    entryPoints: [join(BENCH_DIR, "bench.ts")],
    bundle: true,
    platform: "browser",
    format: "esm",
    conditions: ["development"],
    target: "es2022",
    outfile: join(site, "bench.js"),
    metafile: true,
    logLevel: "warning",
  });
  const nodeImports = Object.keys(result.metafile?.inputs ?? {}).filter((p) =>
    p.startsWith("node:"),
  );
  if (nodeImports.length > 0)
    throw new Error(
      `bench bundle pulls node: modules: ${nodeImports.join(", ")}`,
    );
  for (const input of inputs)
    copyFileSync(input.recording, join(site, "inputs", `${input.name}.rs2`));
  if (args.arm === "gsw-basis") await buildBasisSite(args, site);
  if (usesRustArm(args)) {
    // G7x: the Rust arm's page, its rs-gsw-wasm build, and each input's payload store (the
    // page prefetches it before its timed loop; Q14c's fetcher then copies each payload once).
    copyFileSync(join(BENCH_DIR, "rs.html"), join(site, "rs.html"));
    await build({
      entryPoints: [join(BENCH_DIR, "bench-rs.ts")],
      bundle: true,
      platform: "browser",
      format: "esm",
      conditions: ["development"],
      target: "es2022",
      outfile: join(site, "bench-rs.js"),
      logLevel: "warning",
    });
    const wasmDir = join(args.rsBuild, "gsw-rs");
    if (!existsSync(join(wasmDir, "rs_gsw_wasm_bg.wasm")))
      throw new HarnessUsageError(
        `no rs-gsw-wasm build at ${wasmDir} (run scripts/build-rs-core.sh)`,
      );
    cpSync(wasmDir, join(site, "gsw-rs"), { recursive: true });
    if (args.interleave.includes("gsw-rs-base")) {
      const baseDir = join(args.rsBuildBase ?? "", "gsw-rs");
      if (
        !args.rsBuildBase ||
        !existsSync(join(baseDir, "rs_gsw_wasm_bg.wasm"))
      )
        throw new HarnessUsageError(
          `the gsw-rs-base arm needs --rs-build-base <an rs-core build> (got ${args.rsBuildBase ?? "none"})`,
        );
      cpSync(baseDir, join(site, "gsw-rs-base"), { recursive: true });
    }
    for (const input of inputs)
      if (input.store)
        cpSync(input.store, join(site, "inputs", `${input.name}-store`), {
          recursive: true,
        });
  }
  return site;
}

function usesRustArm(args: Args): boolean {
  return (
    args.arm === "gsw-rs" ||
    args.arm === "gsw-rs-inline" ||
    args.interleave.some((a) => a !== "gsw-ts")
  );
}

/** G7x: the TypeScript (gsw-ts) or Rust (gsw-rs, gsw-rs-inline) page URL for one input. */
export function pageUrl(
  args: Args,
  origin: string,
  nonce: string,
  input: BenchInput,
  arm: Arm7x,
  warmup: number,
  repeats: number,
): string {
  if (arm === "gsw-ts")
    return `${origin}/index.html?mode=bench&input=inputs/${input.name}.rs2&name=${input.name}&nonce=${nonce}&warmup=${warmup}&repeats=${repeats}&record-digest=${args.recordDigest}`;
  const q = new URLSearchParams({
    mode: "bench",
    arm,
    input: `inputs/${input.name}.rs2`,
    store: `inputs/${input.name}-store`,
    name: input.name,
    nonce,
    warmup: String(warmup),
    repeats: String(repeats),
  });
  if (args.warmFrames !== undefined) q.set("warm", String(args.warmFrames));
  if (args.fromSeq !== undefined) q.set("from", String(args.fromSeq));
  if (args.toSeq !== undefined) q.set("to", String(args.toSeq));
  if (args.missing === "skip") q.set("missing", "skip");
  if (args.rsSabotage.length) q.set("sabotage", args.rsSabotage.join(","));
  if (args.profile || args.traceSeconds > 0) q.set("prof", "1");
  if (args.shotFrames.length) q.set("shot-frames", args.shotFrames.join(","));
  if (args.shotSeqs.length) q.set("shot-seqs", args.shotSeqs.join(","));
  if (args.windows !== undefined) q.set("windows", args.windows);
  if (args.armsJson !== undefined) q.set("arms", args.armsJson);
  if (args.staticRoot !== undefined) q.set("static-root", args.staticRoot);
  if (args.ablate !== undefined) q.set("ablate", args.ablate);
  if (args.backing !== undefined) q.set("backing", String(args.backing));
  const url = `${origin}/rs.html?${q.toString()}${args.extraQuery ? `&${args.extraQuery}` : ""}`;
  return repeats > 0 && args.traceSeconds > 0 ? `${url}&trace-ready=1` : url;
}

/**
 * G7x's bench protocol: per input, a warmup page per arm, then
 * `rounds` rounds of every arm, each on a fresh page (each page runs one in-page warmup pass,
 * then one measured pass). A single `--arm gsw-rs`/`gsw-rs-inline` run is one page with
 * `--warmup`/`--repeats`. Writes `<out>/g7x-bench.json` (every measured round and R2-R4).
 */
export async function runRustProtocol(
  args: Args,
  inputs: BenchInput[],
  openPage: (url: string) => Promise<BenchPage>,
  origin: string,
  nonce: string,
  evidence: string,
  envLabel: string,
  /** G7o2: the device sampler's per-page mark (cpufreq and conditions between pages). */
  mark: (label: string) => Promise<void> = async () => {},
  traceConverter?: TraceConverter,
): Promise<void> {
  const arms: Arm7x[] =
    args.interleave.length > 0 ? args.interleave : [args.arm as Arm7x];
  const plan =
    args.interleave.length > 0
      ? planInterleaved(
          inputs.map((i) => i.name),
          arms,
          args.rounds,
        )
      : inputs.map((i) => ({ input: i.name, arm: arms[0], round: 1 }));
  const results: RoundResult[] = [];
  const pagesDir = join(args.out, "g7x-pages");
  await mkdir(pagesDir, { recursive: true });
  for (const step of plan) {
    const input = inputs.find((i) => i.name === step.input) as BenchInput;
    const single = args.interleave.length === 0;
    const warmup = single ? args.warmup : 1;
    const repeats = single ? args.repeats : step.round === 0 ? 0 : 1;
    let got: RoundResult[] = [];
    let t0 = Date.now();
    // Keep valid Rust repeats; a page error or a cell with no valid repeat re-runs the page
    // once, with both attempts kept. The TypeScript arm retains its whole-page retry.
    for (let attempt = 0; attempt < 2; attempt++) {
      const label = `${step.input} ${step.arm} ${step.round === 0 ? "warmup" : `round ${step.round}`}${attempt ? " (re-run)" : ""}`;
      await mark(`${label} before`);
      t0 = Date.now();
      const resultStem = `${input.name}-${step.arm}-r${step.round}${attempt ? "-rerun" : ""}`;
      const traceDir = join(pagesDir, resultStem);
      if (args.traceSeconds > 0) await mkdir(traceDir, { recursive: true });
      const url = pageUrl(
        args,
        origin,
        nonce,
        input,
        step.arm,
        warmup,
        repeats,
      );
      const query = new URL(url).searchParams;
      const multi = query.has("windows") || query.has("arms");
      const page = await openPage(url);
      let clock: { offset_ms: number; rtt_ms: number };
      try {
        const hostBefore = Date.now();
        const pageNow = await page.evaluate<number>("Date.now()");
        const hostAfter = Date.now();
        clock = {
          offset_ms: pageNow - (hostBefore + hostAfter) / 2,
          rtt_ms: hostAfter - hostBefore,
        };
        if (args.traceSeconds > 0 && step.round !== 0)
          await waitTracedBench(
            page,
            traceDir,
            label,
            multi,
            args.traceCompression,
            args.traceCategories,
            args.traceFormat,
            traceConverter,
          );
        else await waitBench(page, 30 * 60_000, label);
      } finally {
        await page.close().catch(() => {});
      }
      await mark(`${label} after`);
      const file =
        step.arm === "gsw-ts"
          ? `bench-${input.name}.json`
          : `bench-${input.name}-${step.arm}.json`;
      const raw = JSON.parse(
        await readFile(join(evidence, nonce, file), "utf8"),
      );
      raw.clock = clock;
      got =
        step.arm === "gsw-ts"
          ? summarizeTsPage(raw, step.round)
          : summarizeRsPage(raw as RsBenchJson, step.round);
      const rows = raw.results.filter(
        (row: { warmup: boolean }) => !row.warmup,
      );
      for (const [i, result] of got.entries()) {
        const row = rows[i];
        result.repeat = row.repeat;
        row.harness_valid = result.valid;
        row.harness_reasons = result.reasons;
      }
      if (raw.windows || raw.arms) {
        for (const [i, result] of got.entries()) {
          const row = rows[i];
          Object.assign(result, {
            repeat: row.repeat,
            window: row.window,
            policy_arm: row.arm,
            measured_s: row.measured_s,
          });
        }
      }
      await writeFile(
        join(pagesDir, `${resultStem}.json`),
        JSON.stringify(raw),
      );
      if (args.traceSeconds > 0)
        await writeFile(join(traceDir, "result.json"), JSON.stringify(raw));
      const retry =
        step.arm === "gsw-ts"
          ? {
              rerun: got.some((g) => !g.valid),
              dropped: [],
              reason: got.flatMap((g) => g.reasons).join("; "),
            }
          : pageRetryDecision(got);
      if (step.round === 0) break;
      if (!retry.rerun) {
        if (retry.dropped.length > 0)
          console.log(
            `gate7-bench: ${label}: dropped ${retry.dropped.length} stalled row(s): ${retry.dropped
              .map(
                (g) =>
                  `repeat ${g.repeat}/window ${g.window ?? "page"}/arm ${g.policy_arm ?? g.arm}: ${g.reasons.join("; ")}`,
              )
              .join("; ")}`,
          );
        break;
      }
      if (attempt === 1) break;
      console.log(
        `gate7-bench: ${label}: invalid (${retry.reason}), re-running once`,
      );
    }
    const label = `${step.input} ${step.arm} ${step.round === 0 ? "warmup" : `round ${step.round}`}`;
    if (step.round === 0) continue;
    if (single) for (const [k, g] of got.entries()) g.round = k + 1;
    results.push(...got);
    for (const g of got)
      console.log(
        `gate7-bench: ${label}: ${g.valid ? "valid" : `INVALID (${g.reasons.join("; ")})`} T_p ${g.tp_ms?.toFixed(2)} ms; ${Object.entries(
          g.phases,
        )
          .map(
            ([k, v]) =>
              `${k.replace("_us", "")} ${(v.p50_us / 1000).toFixed(3)}/${(v.p95_us / 1000).toFixed(3)}`,
          )
          .join(" ")} (${((Date.now() - t0) / 1000).toFixed(1)} s)`,
      );
  }
  const rounds = args.interleave.length > 0 ? args.rounds : args.repeats;
  const judgements = args.interleave.length > 0 ? judge(results, rounds) : [];
  const slim = results.map(({ values: _values, ...rest }) => rest);
  await writeFile(
    join(args.out, `g7x-bench-${envLabel}.json`),
    `${JSON.stringify({ schema: "render-stream-gate7x-bench/1", env: envLabel, arms, rounds, results: slim, judgements, table: tableRows(results) }, null, 2)}\n`,
  );
  await writeFile(
    join(args.out, `g7x-bench-${envLabel}-values.json`),
    JSON.stringify(results),
  );
  for (const row of tableRows(results)) console.log(`gate7-bench: ${row}`);
  for (const j of judgements)
    console.log(
      `gate7-bench: ${j.rule} ${j.input}: ${j.pass ? "PASS" : "FAIL"}${j.required ? "" : " (stretch)"}: ${j.detail}`,
    );
}

interface BenchPage {
  startTrace?(
    path: string,
    options?: TraceOptions,
  ): Promise<{
    path: string;
    stop(): Promise<unknown>;
  }>;
  evaluate<T>(expression: string): Promise<T>;
  close(): Promise<void>;
}

async function waitBench(
  page: BenchPage,
  timeoutMs: number,
  label: string,
): Promise<void> {
  const deadline = Date.now() + timeoutMs;
  let last = "";
  for (;;) {
    const state = await page
      .evaluate<{
        state: string;
        detail: string;
        seq?: number;
        warmup?: boolean;
      } | null>("window.__bench ?? null")
      .catch(() => null);
    if (state) {
      if (state.detail !== last) {
        last = state.detail;
        console.log(`gate7-bench: ${label}: ${state.state}: ${state.detail}`);
      }
      if (state.state === "done") return;
      if (state.state === "error")
        throw new Error(`${label}: page error: ${state.detail}`);
    }
    if (Date.now() > deadline)
      throw new Error(
        `${label}: timed out after ${timeoutMs} ms (last: ${last})`,
      );
    await new Promise((r) => setTimeout(r, 500));
  }
}

export async function waitTracedBench(
  page: BenchPage,
  dir: string,
  label: string,
  multi = false,
  compression: "gzip" | "none" = "gzip",
  categories?: string[],
  format: "json" | "proto" = "proto",
  converter?: TraceConverter,
): Promise<void> {
  if (!page.startTrace)
    throw new Error("bench page has no browser-target CDP trace connection");
  const trace = await page.startTrace(
    join(dir, format === "proto" ? "trace.pb" : "trace.json"),
    {
      compression,
      ...(format === "json" ? {} : { format }),
      ...(categories === undefined ? {} : { categories }),
    },
  );
  try {
    await page.evaluate("window.__benchTraceReady = true");
    await waitBench(page, 30 * 60_000, label);
  } finally {
    await trace.stop();
  }
  const reports = windowFrameBudgets(await readTrace(trace.path, converter));
  // Multiple repeats use window-style filenames while keeping legacy single-window budget contents.
  const numbered = multi || reports.length > 1;
  for (const report of reports) {
    const {
      repeat,
      window,
      summary: { measured_s: _measured, ...summary },
      ...budget
    } = report;
    await writeFile(
      join(
        dir,
        numbered
          ? `frame-budget.${repeat}-${window}.json`
          : "frame-budget.json",
      ),
      `${JSON.stringify(multi ? report : { ...budget, summary }, null, 2)}\n`,
    );
  }
}

async function writeLegSummary(
  legDir: string,
  leg: string,
  summary: BenchInputSummary,
  decision: ReturnType<typeof decide>,
  provenance: unknown,
): Promise<void> {
  await mkdir(legDir, { recursive: true });
  await writeFile(
    join(legDir, "summary.json"),
    `${JSON.stringify({ schema: "render-stream-gate7-bench-leg/1", leg, status: "success", summary, decision, provenance }, null, 2)}\n`,
  );
  const fmt = (x: number | undefined) =>
    x === undefined ? "-" : (x / 1000).toFixed(3);
  const p = summary.phases;
  console.log(
    `gate7-bench: ${leg}: ${(
      [
        "decode",
        "hash",
        "validate",
        "resolve",
        "apply",
        "total",
        "evidence_hash",
      ] as const
    )
      .filter((k) => p[k])
      .map((k) => `${k} p50/p95 ${fmt(p[k]?.p50_us)}/${fmt(p[k]?.p95_us)} ms`)
      .join(", ")}; ${decision.verdict}: ${decision.detail}`,
  );
}

async function runGswArm(
  args: Args,
  inputs: BenchInput[],
): Promise<BenchInputSummary[]> {
  const table = loadDeviceTable();
  const sel = resolveDeviceSelection(args.env, args.device, table);
  const site = await buildSite(args, inputs);
  const nonce = randomBytes(8).toString("hex");
  const evidence = join(args.out, "evidence");
  const server = new HarnessServer({
    staticRoot: site,
    evidenceRoot: evidence,
    allowedLegNonces: [nonce],
    crossOriginIsolated: true,
  });
  server.enableWebSocketEcho("/echo");
  server.enableTicker("/tick");
  const { port, origin } = await server.start();
  // Measurement isolation: the timed part holds the exclusive quiet lock (after the builds).
  const hold = await benchQuietHold(args);
  const summaries: BenchInputSummary[] = [];
  let closeDriver: () => Promise<unknown> = async () => {};
  try {
    let openPage: (url: string) => Promise<BenchPage>;
    let provenance: unknown;
    let device: DeviceHarness | null = null;
    let sampler: DeviceSampler | null = null;
    if (sel.env === "desktop") {
      const launchArgs = [
        ...BROWSER_LAUNCH_ARGS,
        ...BACKGROUND_THROTTLING_ARGS,
      ];
      const launched = await launchHarnessBrowser();
      closeDriver = () => launched.browser.close();
      const context = await launched.browser.newContext({
        viewport: { width: 640, height: 360 },
      });
      const probe = await context.newPage();
      await probe.goto(`${origin}/index.html?mode=idle`);
      const prov = await checkBrowserProvenance(probe, launched, launchArgs, {
        DISPLAY: undefined,
        WAYLAND_DISPLAY: undefined,
      });
      await probe.close();
      provenance = {
        kind: "browser-provenance",
        ...prov,
        processes: prov.processes.length,
      };
      if (!prov.ok)
        throw new HarnessRefusal("browser-provenance", prov.reasons.join("; "));
      openPage = async (url) => {
        const page = await context.newPage();
        await page.goto(url);
        return {
          evaluate: (e) => page.evaluate(e),
          close: () => page.close(),
          startTrace: (path, options) =>
            startHarnessTrace(launched.browser, path, {
              format: args.traceFormat,
              ...options,
            }),
        };
      };
    } else {
      const entry = sel.entry;
      const id = sel.id as DeviceId;
      if (!entry) throw new HarnessUsageError("no device entry");
      if (
        entry.attendance === "operator-attended" &&
        process.env.RS_GATE7_OPERATOR_ATTENDED !== id
      )
        throw new HarnessRefusal(
          "device-unavailable",
          `${id} is operator-attended (D28): set RS_GATE7_OPERATOR_ATTENDED=${id} only with the user's go-ahead in this session`,
        );
      device = await openHarnessDevice({
        id,
        entry,
        serverPort: port,
        adbBin: args.adbBin,
        onProgress: (m) => console.log(`gate7-bench: device: ${m}`),
      });
      const harness = device;
      closeDriver = async () => {
        const settings = await harness.close();
        await writeFile(
          join(args.out, `session-settings-${id}.json`),
          `${JSON.stringify(settings, null, 2)}\n`,
        );
      };
      const probe = await harness.openPage(`${origin}/index.html?mode=idle`);
      const facts = await harness.facts(probe);
      await probe.close();
      const prov = checkDeviceProvenance(entry, facts);
      provenance = {
        kind: "device-provenance",
        ...prov,
        isolation: harness.browser.targets.isolation,
      };
      await writeFile(
        join(args.out, `device-provenance-${id}.json`),
        `${JSON.stringify(provenance, null, 2)}\n`,
      );
      if (!prov.ok)
        throw new HarnessRefusal(
          prov.refusal ?? "device-provenance",
          prov.reasons.join("; "),
        );
      if (args.probes) {
        const adbProbes = await probeDeviceAdb(harness.browser.adb, id, entry);
        await writeFile(
          join(args.out, `device-adb-probes-${id}.json`),
          `${JSON.stringify(adbProbes, null, 2)}\n`,
        );
        const page = await harness.openPage(
          `${origin}/index.html?mode=probe&nonce=${nonce}&hold=${args.holdSeconds}`,
        );
        await waitBench(
          page,
          180_000 + args.holdSeconds * 1000,
          `probes-${id}`,
        );
        await page.close();
      }
      // Q13b "Samplers": the renderer and GPU PIDs come from CDP SystemInfo.getProcessInfo
      // (browser target) where the phone answers it (a device probe); else `pidof` (the browser
      // process only).
      const processInfo = await harness.browser.client
        .send<{ processInfo: { type: string; id: number }[] }>(
          "SystemInfo.getProcessInfo",
          {},
          { flat: true, timeoutMs: 10_000 },
        )
        .then((r) => ({ ok: true as const, processes: r.processInfo ?? [] }))
        .catch((e: Error) => ({ ok: false as const, error: e.message }));
      await writeFile(
        join(args.out, `device-cdp-processes-${id}.json`),
        `${JSON.stringify(processInfo, null, 2)}\n`,
      );
      const chromePackage = entry.chrome_package;
      sampler = new DeviceSampler(harness.browser.adb, {
        chromePackage,
        clusters: entry.cpu_clusters,
        pids: async () => {
          if (processInfo.ok) {
            const ids = processInfo.processes
              .filter(
                (p) =>
                  p.type === "renderer" ||
                  p.type === "GPU" ||
                  p.type === "browser",
              )
              .map((p) => p.id)
              .filter((pid) => pid > 0);
            if (ids.length > 0) return ids;
          }
          const text = await harness.browser.adb
            .shell(`pidof ${chromePackage}`)
            .catch(() => "");
          return text
            .trim()
            .split(/\s+/)
            .filter((x) => /^\d+$/.test(x))
            .map(Number);
        },
      });
      sampler.start();
      openPage = async (url) => {
        const page = await harness.openPage(url);
        return {
          evaluate: (e) => page.evaluate(e),
          close: () => page.close(),
          startTrace: (path, options) =>
            startHarnessTrace(harness.browser, path, {
              format: args.traceFormat,
              ...options,
            }),
        };
      };
    }
    if (sel.env === "desktop" && args.probes) {
      const page = await openPage(
        `${origin}/index.html?mode=probe&nonce=${nonce}&hold=${args.holdSeconds}`,
      );
      await waitBench(
        page,
        180_000 + args.holdSeconds * 1000,
        "probes-desktop",
      );
      await page.close();
    }
    if (args.arm === "gsw-basis") {
      await runBasisBench(
        args,
        openPage,
        origin,
        device,
        sel.entry?.chrome_package ?? null,
        sel.id ?? null,
        nonce,
      );
      if (sampler) {
        const timeline = await sampler.stop();
        await writeFile(
          join(args.out, `device-timeline-${sel.id}.json`),
          `${JSON.stringify(timeline, null, 2)}\n`,
        );
      }
      return summaries;
    }
    if (usesRustArm(args) || args.interleave.length > 0) {
      await runRustProtocol(
        args,
        inputs,
        openPage,
        origin,
        nonce,
        evidence,
        `${sel.env}${sel.id ? `-${sel.id}` : ""}`,
        async (label) => {
          await sampler?.mark(label).catch(() => {});
        },
      );
    }
    for (const input of usesRustArm(args) || args.interleave.length > 0
      ? []
      : inputs) {
      const leg = benchLegName("gsw-ts", sel.env, input.name, sel.id);
      const legDir = join(args.out, leg);
      let summary: BenchInputSummary | null = null;
      const attempts: BenchInputSummary[] = [];
      for (let attempt = 0; attempt < 2; attempt++) {
        const url = `${origin}/index.html?mode=bench&input=inputs/${input.name}.rs2&name=${input.name}&nonce=${nonce}&warmup=${args.warmup}&repeats=${args.repeats}&record-digest=${args.recordDigest}`;
        const page = await openPage(url);
        try {
          await waitBench(
            page,
            30 * 60_000,
            `${leg}${attempt ? " (re-run)" : ""}`,
          );
        } finally {
          await page.close().catch(() => {});
        }
        const raw = JSON.parse(
          await readFile(
            join(evidence, nonce, `bench-${input.name}.json`),
            "utf8",
          ),
        ) as GswBenchJson;
        await mkdir(legDir, { recursive: true });
        await writeFile(
          join(legDir, attempt ? "raw-rerun.json" : "raw.json"),
          JSON.stringify(raw),
        );
        summary = summarizeGswBench(raw);
        attempts.push(summary);
        // TypeScript keeps the whole-page watchdog retry; invalid repeats are never read as slow.
        if (summary.repeats.every((r) => r.valid)) break;
        console.log(
          `gate7-bench: ${leg}: ${summary.repeats.filter((r) => !r.valid).length} invalid repeat(s), re-running once`,
        );
      }
      if (!summary) continue;
      if (attempts.length > 1)
        summary.notes.push(
          `re-run after an invalid repeat (first attempt: ${attempts[0].repeats
            .filter((r) => !r.valid)
            .map((r) => r.watchdog_reasons.join("; "))
            .join(" | ")})`,
        );
      await writeLegSummary(
        legDir,
        leg,
        summary,
        decide(summary, sel.env, summary.tp_ms),
        provenance,
      );
      summaries.push(summary);
    }
    if (sampler) {
      const timeline = await sampler.stop();
      await writeFile(
        join(args.out, `device-samples-${sel.id}.json`),
        `${JSON.stringify(timeline, null, 2)}\n`,
      );
    }
  } finally {
    await closeDriver().catch((e) => console.error(`gate7-bench: close: ${e}`));
    await server.stop();
    await hold.release();
  }
  return summaries;
}

// ------------------------------------------------------------------------------------------ web

// receiver.gd:771-775 (Q4 "Shell" item 6): a browser is never DisplayServer "headless", so the
// hard viewport-mismatch check applies there, unlike native/GSW -- the canvas must equal the
// session's logical_size. Every bench input but gate6-hd's own fixture (run-gate7.sh
// HD_FIXTURE_DIR, : 1920x1080) replays at the receiver project's 640x360
// default.
const WEB_CANVAS_SIZE: Readonly<Record<string, [number, number]>> = {
  "hd-patch": [1920, 1080],
};
const DEFAULT_WEB_CANVAS: [number, number] = [640, 360];
const WEB_REPLAY_TIMEOUT_MS = 180_000;

/** build-web-receiver.sh (G7e, D5): reuses a cached bundle by the receiver/ source sha256, or
 * builds one (8 to 10 s). Called once per gate7-bench.ts invocation, not per repeat. G7xw:
 * the `Web (rust core)` bundle, the only one since G7gd. */
function buildWebBundle(core: Args["core"]): {
  bundleDir: string;
  buildSha256: string;
} {
  const script = join(SCRIPT_DIR, "build-web-receiver.sh");
  const result = spawnSync("bash", [script, "--core", core], {
    encoding: "utf8",
    stdio: ["ignore", "pipe", "inherit"],
    maxBuffer: 64 * 1024 * 1024,
  });
  if (result.status !== 0)
    throw new Error(`build-web-receiver.sh exited ${result.status ?? "null"}`);
  const bundleDir = result.stdout.trim().split("\n").filter(Boolean).pop();
  if (!bundleDir)
    throw new Error("build-web-receiver.sh printed no bundle directory");
  const manifest = JSON.parse(
    readFileSync(join(bundleDir, "build.json"), "utf8"),
  ) as { pck: { sha256: string } };
  return { bundleDir, buildSha256: manifest.pck.sha256 };
}

function ensureStaticLink(target: string, link: string): void {
  if (existsSync(link)) return;
  symlinkSync(target, link);
}

interface WebPageProbesJson {
  schema: string;
  raf: { tp_ms: number };
}

/**
 * Q13a/Q13b: the GDScript receiver reports no rAF timing of its own, so the device's T_p for the
 * decision rule comes from the same self-contained probe page the GSW arm uses (web/bench/,
 * mode=probe), read once per gate7-bench.ts invocation -- a property of this browser/device, not
 * of which receiver bundle is loaded. Returns null on any failure (desktop's early-signal verdict
 * does not need T_p; a device decision without it is then visibly "no measured T_p" rather than a
 * guessed budget).
 */
async function probeTpMs(
  origin: string,
  openPage: (url: string) => Promise<BenchPage>,
  server: HarnessServer,
  evidenceRoot: string,
): Promise<number | null> {
  const nonce = randomBytes(8).toString("hex");
  const dir = join(evidenceRoot, nonce);
  server.addLeg(nonce, dir);
  try {
    const page = await openPage(
      `${origin}/site/index.html?mode=probe&nonce=${nonce}&hold=0`,
    );
    try {
      await waitBench(page, 60_000, "web-tp-probe");
    } finally {
      await page.close().catch(() => {});
    }
    const raw = await readFile(join(dir, "page-probes.json"), "utf8").catch(
      () => null,
    );
    if (!raw) return null;
    return (JSON.parse(raw) as WebPageProbesJson).raf?.tp_ms ?? null;
  } catch (error) {
    console.error(`gate7-bench: web-tp-probe: ${error}`);
    return null;
  } finally {
    server.removeLeg(nonce);
  }
}

// Window.__rsShell is declared by lib/gate7-web-legs.ts (imported above); re-declaring it here
// with a narrower shape would conflict (TS2717), so waitWebExit only reads the fields it needs.

async function waitWebExit(
  page: BenchPage,
  timeoutMs: number,
): Promise<{ exit: number | null; error: string | null }> {
  const deadline = Date.now() + timeoutMs;
  for (;;) {
    const state = await page
      .evaluate<{ exit: { code: number } | null; error: string | null } | null>(
        "window.__rsShell ? { exit: window.__rsShell.exit, error: window.__rsShell.error } : null",
      )
      .catch(() => null);
    if (state?.exit) return { exit: state.exit.code, error: null };
    if (state?.error) return { exit: null, error: state.error };
    if (Date.now() > deadline) return { exit: null, error: "timed out" };
    await new Promise((r) => setTimeout(r, 100));
  }
}

/**
 * The G7e web export of receiver/, replayed exactly as native's file mode (one record per
 * `_process`, RS_RECEIVER_PERF_OUT + RS_RECEIVER_LOG=summary -- the same GDScript, so the same
 * rs_perf.gd perf.json shape), but served over HTTP and run one fresh page per warmup/repeat
 * instead of one fresh process: RS_RECEIVER_RECORDING and RS_RECEIVER_STORE_DIR are same-origin
 * URLs the harness serves (Q4 rs_io.gd `prepare_sources`, already proven by G7e's gate 0 web
 * legs), and RS_RECEIVER_OUT/_PERF_OUT are in-memory paths RsIo PUTs to RS_RECEIVER_EVIDENCE_URL
 * at exit. No new "--bench" export or embedded-recording entry scene is needed: G7e's HTTPClient
 * source-fetch path already generalizes to this.
 */
async function runWebArm(
  args: Args,
  inputs: BenchInput[],
): Promise<BenchInputSummary[]> {
  const { bundleDir, buildSha256 } = buildWebBundle(args.core);
  const webArm = args.core === "rust" ? "web-rs" : "web";
  // G7o2: the before bundle, run beside the current one in every warmup/repeat slot.
  const bundles: {
    arm: "web" | "web-rs" | "web-base" | "web-rs-base";
    link: string;
    sha256: string;
  }[] = [];
  if (args.webBundleBase) {
    const manifest = JSON.parse(
      readFileSync(join(args.webBundleBase, "build.json"), "utf8"),
    ) as { pck: { sha256: string } };
    bundles.push({
      arm: webArm === "web-rs" ? "web-rs-base" : "web-base",
      link: "web-bundle-base",
      sha256: manifest.pck.sha256,
    });
  }
  bundles.push({ arm: webArm, link: "web-bundle", sha256: buildSha256 });
  const table = loadDeviceTable();
  const sel = resolveDeviceSelection(args.env, args.device, table);
  await mkdir(args.out, { recursive: true });
  ensureStaticLink(bundleDir, join(args.out, "web-bundle"));
  if (args.webBundleBase)
    ensureStaticLink(args.webBundleBase, join(args.out, "web-bundle-base"));
  const assets = join(args.out, "web-assets");
  for (const input of inputs) {
    const dir = join(assets, input.name);
    await mkdir(dir, { recursive: true });
    copyFileSync(input.recording, join(dir, "recording.rs2"));
    if (input.store) ensureStaticLink(input.store, join(dir, "store"));
  }
  await buildSite(args, inputs); // reused only for the rAF probe page below (mode=probe)
  const evidence = join(args.out, "evidence");
  const server = new HarnessServer({
    staticRoot: args.out,
    evidenceRoot: evidence,
    allowedLegNonces: [],
    // G7xw: cross-origin isolated like the gsw arm, so the engine's Time.get_ticks_usec()
    // (performance.now()) resolves to 5 us instead of Chrome's coarsened 100 us; G7m's web numbers
    // (tens of ms) were taken without it. Every bundle file is same-origin.
    crossOriginIsolated: true,
  });
  server.enableWebSocketEcho("/echo");
  server.enableTicker("/tick");
  const { port, origin } = await server.start();
  // Measurement isolation: the timed part holds the exclusive quiet lock (after the builds).
  const hold = await benchQuietHold(args);
  const summaries: BenchInputSummary[] = [];
  let closeDriver: () => Promise<unknown> = async () => {};
  try {
    let openPage: (url: string) => Promise<BenchPage>;
    let provenance: unknown;
    let sampler: DeviceSampler | null = null;
    if (sel.env === "desktop") {
      const launchArgs = [
        ...BROWSER_LAUNCH_ARGS,
        ...BACKGROUND_THROTTLING_ARGS,
      ];
      const launched = await launchHarnessBrowser();
      closeDriver = () => launched.browser.close();
      const context = await launched.browser.newContext({
        viewport: { width: 640, height: 360 },
      });
      const probe = await context.newPage();
      await probe.goto(`${origin}/site/index.html?mode=idle`);
      const prov = await checkBrowserProvenance(probe, launched, launchArgs, {
        DISPLAY: undefined,
        WAYLAND_DISPLAY: undefined,
      });
      await probe.close();
      provenance = {
        kind: "browser-provenance",
        ...prov,
        processes: prov.processes.length,
      };
      if (!prov.ok)
        throw new HarnessRefusal("browser-provenance", prov.reasons.join("; "));
      openPage = async (url) => {
        const page = await context.newPage();
        await page.goto(url);
        return { evaluate: (e) => page.evaluate(e), close: () => page.close() };
      };
    } else {
      const entry = sel.entry;
      const id = sel.id as DeviceId;
      if (!entry) throw new HarnessUsageError("no device entry");
      if (
        entry.attendance === "operator-attended" &&
        process.env.RS_GATE7_OPERATOR_ATTENDED !== id
      )
        throw new HarnessRefusal(
          "device-unavailable",
          `${id} is operator-attended (D28): set RS_GATE7_OPERATOR_ATTENDED=${id} only with the user's go-ahead in this session`,
        );
      const device = await openHarnessDevice({
        id,
        entry,
        serverPort: port,
        adbBin: args.adbBin,
        onProgress: (m) => console.log(`gate7-bench: device: ${m}`),
      });
      closeDriver = async () => {
        const settings = await device.close();
        await writeFile(
          join(args.out, `session-settings-${id}-web.json`),
          `${JSON.stringify(settings, null, 2)}\n`,
        );
      };
      const probe = await device.openPage(
        `${origin}/site/index.html?mode=idle`,
      );
      const facts = await device.facts(probe);
      await probe.close();
      const prov = checkDeviceProvenance(entry, facts);
      provenance = {
        kind: "device-provenance",
        ...prov,
        isolation: device.browser.targets.isolation,
      };
      await writeFile(
        join(args.out, `device-provenance-${id}-web.json`),
        `${JSON.stringify(provenance, null, 2)}\n`,
      );
      if (!prov.ok)
        throw new HarnessRefusal(
          prov.refusal ?? "device-provenance",
          prov.reasons.join("; "),
        );
      const processInfo = await device.browser.client
        .send<{ processInfo: { type: string; id: number }[] }>(
          "SystemInfo.getProcessInfo",
          {},
          { flat: true, timeoutMs: 10_000 },
        )
        .then((r) => ({ ok: true as const, processes: r.processInfo ?? [] }))
        .catch((e: Error) => ({ ok: false as const, error: e.message }));
      await writeFile(
        join(args.out, `device-cdp-processes-${id}-web.json`),
        `${JSON.stringify(processInfo, null, 2)}\n`,
      );
      const chromePackage = entry.chrome_package;
      sampler = new DeviceSampler(device.browser.adb, {
        chromePackage,
        clusters: entry.cpu_clusters,
        pids: async () => {
          if (processInfo.ok) {
            const ids = processInfo.processes
              .filter(
                (p) =>
                  p.type === "renderer" ||
                  p.type === "GPU" ||
                  p.type === "browser",
              )
              .map((p) => p.id)
              .filter((pid) => pid > 0);
            if (ids.length > 0) return ids;
          }
          const text = await device.browser.adb
            .shell(`pidof ${chromePackage}`)
            .catch(() => "");
          return text
            .trim()
            .split(/\s+/)
            .filter((x) => /^\d+$/.test(x))
            .map(Number);
        },
      });
      sampler.start();
      openPage = async (url) => {
        const page = await device.openPage(url);
        return { evaluate: (e) => page.evaluate(e), close: () => page.close() };
      };
    }
    const tpMs =
      sel.env === "device"
        ? await probeTpMs(origin, openPage, server, evidence)
        : null;
    for (const input of inputs) {
      const [w, h] = WEB_CANVAS_SIZE[input.name] ?? DEFAULT_WEB_CANVAS;
      const perBundle = bundles.map((b) => ({
        ...b,
        leg: benchLegName(b.arm, sel.env, input.name, sel.id),
        perRepeat: [] as {
          repeat: number;
          perf: NativePerfJson | null;
          exit: number | null;
        }[],
      }));
      for (let r = 0; r < args.warmup + args.repeats; r++)
        for (const b of perBundle) {
          const { leg, perRepeat } = b;
          const legDir = join(args.out, leg);
          const buildSha256 = b.sha256;
          const dir = join(
            legDir,
            r < args.warmup ? `warmup-${r}` : `repeat-${r - args.warmup}`,
          );
          await mkdir(dir, { recursive: true });
          const nonce = randomBytes(8).toString("hex");
          server.addLeg(nonce, dir);
          const env: Record<string, string> = {
            RS_RECEIVER_RECORDING: `/web-assets/${input.name}/recording.rs2`,
            RS_RECEIVER_OUT: "/out/applied.json",
            RS_RECEIVER_PERF_OUT: "/out/perf.json",
            RS_RECEIVER_LOG: "summary",
            RS_RECEIVER_EVIDENCE_URL: `/evidence/${nonce}`,
            RS_RECEIVER_BUILD_SHA256: buildSha256,
            // G7o3: --profile lists each transaction's timings in perf.json (diagnostics only).
            ...(args.profile ? { RS_RECEIVER_PERF_SAMPLES: "1" } : {}),
            // G7o3: --rs-sabotage reaches the web arm's receiver the same way as native/gsw's
            // (RS_RECEIVER_SABOTAGE), so `verify-in-frame` can be checked on the web export too.
            ...(args.rsSabotage.length
              ? { RS_RECEIVER_SABOTAGE: args.rsSabotage.join(",") }
              : {}),
            ...(input.store
              ? { RS_RECEIVER_STORE_DIR: `/web-assets/${input.name}/store` }
              : {}),
          };
          const pageConfig = {
            env,
            engine_args: [] as string[],
            canvas: [w, h] as [number, number],
            sabotage: null as string | null,
          };
          await writeFile(
            join(dir, "page-config.json"),
            `${JSON.stringify(pageConfig, null, 2)}\n`,
          );
          const url = `${origin}/${b.link}/receiver.html?env=${base64url(JSON.stringify(pageConfig))}`;
          const repeatLabel = `${leg} ${r < args.warmup ? "warmup" : `repeat ${r - args.warmup}`}`;
          await sampler?.mark(`${repeatLabel} before`).catch(() => {});
          const t0 = Date.now();
          const page = await openPage(url);
          let result: { exit: number | null; error: string | null };
          try {
            result = await waitWebExit(page, WEB_REPLAY_TIMEOUT_MS);
          } finally {
            await page.close().catch(() => {});
          }
          server.removeLeg(nonce);
          await sampler?.mark(`${repeatLabel} after`).catch(() => {});
          console.log(
            `gate7-bench: ${leg} ${r < args.warmup ? "warmup" : `repeat ${r - args.warmup}`} exit=${result.exit} ${result.error ? `error=${result.error} ` : ""}${Date.now() - t0} ms`,
          );
          if (r < args.warmup) continue;
          const perfPath = join(dir, "perf.json");
          perRepeat.push({
            repeat: r - args.warmup,
            perf: existsSync(perfPath)
              ? (JSON.parse(await readFile(perfPath, "utf8")) as NativePerfJson)
              : null,
            exit: result.exit,
          });
        }
      for (const { leg, perRepeat } of perBundle) {
        const summary = summarizeNativeBench(input.name, perRepeat, "web");
        await writeLegSummary(
          join(args.out, leg),
          leg,
          summary,
          decide(summary, sel.env, tpMs),
          provenance,
        );
        summaries.push(summary);
      }
    }
    if (sampler) {
      const timeline = await sampler.stop();
      await writeFile(
        join(args.out, `device-samples-${sel.id}-${webArm}.json`),
        `${JSON.stringify(timeline, null, 2)}\n`,
      );
    }
  } finally {
    await closeDriver().catch((e) => console.error(`gate7-bench: close: ${e}`));
    await server.stop();
    await hold.release();
  }
  return summaries;
}

// ------------------------------------------------------------------------------------ G8kb basis

/** The phone's battery and thermal state (a good guest records what it found and left). */
async function deviceCondition(
  device: DeviceHarness,
): Promise<Record<string, unknown>> {
  const adb = device.browser.adb;
  const battery = await adb.shell("dumpsys battery").catch(() => "");
  const pick = (re: RegExp) => re.exec(battery)?.[1] ?? null;
  const thermal = await adb.shell("dumpsys thermalservice").catch(() => "");
  return {
    at: new Date().toISOString(),
    battery_level: pick(/^\s*level: (\d+)/m),
    battery_temperature_decic: pick(/^\s*temperature: (\d+)/m),
    battery_status: pick(/^\s*status: (\d+)/m),
    usb_powered: pick(/^\s*USB powered: (\w+)/m),
    thermal_status: /Thermal Status: (\d+)/.exec(thermal)?.[1] ?? null,
  };
}

/** Chrome's graphics memory on the phone: the GPU process's `dumpsys meminfo` graphics rows (the
 * driver's memtrack: WebGL textures live in the GPU process) and `dumpsys gfxinfo <package>`'s GPU
 * memory lines (the browser's own HWUI). */
async function gpuMemory(
  device: DeviceHarness,
  chromePackage: string,
): Promise<Record<string, unknown>> {
  const adb = device.browser.adb;
  const pid =
    (
      await adb
        .shell(`pidof ${chromePackage}:privileged_process0`)
        .catch(() => "")
    )
      .trim()
      .split(/\s+/)[0] ?? "";
  const meminfo = pid
    ? await adb.shell(`dumpsys meminfo ${pid}`).catch(() => "")
    : "";
  const row = (name: string) => {
    const m = new RegExp(`^\\s*${name}\\s+(\\d+)`, "m").exec(meminfo);
    return m ? Number(m[1]) : null;
  };
  const graphics = /^\s*Graphics:\s+(\d+)/m.exec(meminfo);
  const gfx = await adb
    .shell(`dumpsys gfxinfo ${chromePackage}`)
    .catch(() => "");
  const gfxLines = gfx
    .split("\n")
    .filter((l) =>
      /GPU memory|GPU Caches|Total CPU memory|^\s*(Other|Image|Layer|Texture)/i.test(
        l,
      ),
    )
    .map((l) => l.trim());
  // The driver's own allocations are not in a process's memtrack on every phone (some GPU drivers
  // report only EGL surfaces there), so the system's view too: /proc/meminfo and dumpsys meminfo's
  // RAM summary (Used RAM's kernel share holds GPU buffers).
  const proc = await adb.shell("cat /proc/meminfo").catch(() => "");
  const kb = (name: string) => {
    const m = new RegExp(`^${name}:\\s+(\\d+) kB`, "m").exec(proc);
    return m ? Number(m[1]) : null;
  };
  const summary = await adb.shell("dumpsys meminfo -S").catch(() => "");
  const ram = (name: string) => {
    const m = new RegExp(`${name}:\\s+([\\d,]+)K`).exec(summary);
    return m ? Number(m[1].replace(/,/g, "")) : null;
  };
  const kernel =
    /Used RAM:\s+[\d,]+K \([\d,]+K used pss \+\s+([\d,]+)K kernel\)/.exec(
      summary,
    );
  return {
    gpu_pid: pid || null,
    mem_available_kb: kb("MemAvailable"),
    mem_free_kb: kb("MemFree"),
    used_ram_kb: ram("Used RAM"),
    used_ram_kernel_kb: kernel ? Number(kernel[1].replace(/,/g, "")) : null,
    lost_ram_kb: ram("Lost RAM"),
    egl_mtrack_kb: row("EGL mtrack"),
    gl_mtrack_kb: row("GL mtrack"),
    graphics_kb: graphics ? Number(graphics[1]) : null,
    total_pss_kb: /TOTAL PSS:\s+(\d+)/.exec(meminfo)
      ? Number(/TOTAL PSS:\s+(\d+)/.exec(meminfo)?.[1])
      : null,
    gfxinfo: gfxLines,
  };
}

/**
 * G8kb's bench: basis.html's transcode mode once
 * (warmup + repeats per D14 target), then its gpu mode per delivery (none, decoded, uastc, none
 * again), each held resident while the GPU process's graphics memory is sampled (device only).
 * Real time: nothing here is a fast-frames leg.
 */
async function runBasisBench(
  args: Args,
  openPage: (url: string) => Promise<BenchPage>,
  origin: string,
  device: DeviceHarness | null,
  chromePackage: string | null,
  deviceId: string | null,
  evidenceNonce: string,
): Promise<void> {
  const label = `gsw-basis-${args.env}${deviceId ? `-${deviceId}` : ""}`;
  const result: Record<string, unknown> = {
    schema: "render-stream-g8kb-basis-bench/1",
    env: args.env,
    device: deviceId,
    basis_store: args.basisStore,
    copies: args.basisCopies,
    warmup: args.warmup,
    repeats: args.repeats,
    started_at: new Date().toISOString(),
  };
  const conditions: unknown[] = [];
  if (device)
    conditions.push({ when: "before", ...(await deviceCondition(device)) });
  const page = await openPage(
    `${origin}/basis.html?mode=transcode&warmup=${args.warmup}&repeats=${args.repeats}`,
  );
  try {
    await waitBench(page, 30 * 60_000, `${label} transcode`);
    result.transcode = await page.evaluate("window.__bench.result");
  } finally {
    await page.close();
  }
  if (device)
    conditions.push({
      when: "after-transcode",
      ...(await deviceCondition(device)),
    });
  {
    // G8kb2: the context's own GL decode of each transcode against the UASTC decode and the source.
    const q = await openPage(`${origin}/basis.html?mode=quality`);
    try {
      await waitBench(q, 10 * 60_000, `${label} quality`);
      result.quality = await q.evaluate("window.__bench.result");
    } finally {
      await q.close();
    }
  }
  const gpu: unknown[] = [];
  for (const delivery of args.basisDeliveries) {
    const p = await openPage(
      `${origin}/basis.html?mode=gpu&delivery=${delivery}&copies=${args.basisCopies}`,
    );
    try {
      const until = async (want: string) => {
        const deadline = Date.now() + 10 * 60_000;
        for (;;) {
          const st = await p
            .evaluate<{
              state: string;
              detail: string;
              result?: unknown;
            } | null>("window.__bench ?? null")
            .catch(() => null);
          if (st?.state === want) return st;
          if (st?.state === "error")
            throw new Error(`${label} gpu ${delivery}: ${st.detail}`);
          if (Date.now() > deadline)
            throw new Error(
              `${label} gpu ${delivery}: timed out (${st?.detail ?? "no state"})`,
            );
          await new Promise((r) => setTimeout(r, 250));
        }
      };
      const sample = async () => {
        await new Promise((r) => setTimeout(r, 3000));
        const memory: unknown[] = [];
        if (device && chromePackage)
          for (let k = 0; k < 3; k++) {
            memory.push(await gpuMemory(device, chromePackage));
            await new Promise((r) => setTimeout(r, 1000));
          }
        return memory;
      };
      // The same page before and after its uploads: memory a previous page left behind (the
      // driver frees lazily) cancels out of the delta.
      if (delivery !== "none") await until("baseline");
      const before = delivery !== "none" ? await sample() : [];
      if (delivery !== "none") await p.evaluate("window.__go()");
      const st = await until("holding");
      const memory = await sample();
      console.log(
        `gate7-bench: ${label} gpu ${delivery}: ${JSON.stringify(memory[0] ?? st.result).slice(0, 240)}`,
      );
      gpu.push({ delivery, page: st.result, before, memory });
    } finally {
      await p.close();
    }
    await new Promise((r) => setTimeout(r, 3000));
  }
  result.gpu = gpu;
  if (args.basisReceiver) {
    // The real GSW receiver on this browser (file mode, gl.rs uploads): upgrade (the phone's
    // default policy) transcodes every uastc variant in its worker; decoded never lists uastc.
    const leg = JSON.parse(
      readFileSync(
        join(args.out, "site", "receiver-input", "leg.json"),
        "utf8",
      ),
    ) as { shot_seqs: string | null };
    const receivers: unknown[] = [];
    for (const [arm, extra] of [
      ["uastc", { RS_RECEIVER_VARIANT_POLICY: "upgrade" }],
      ["decoded", { RS_RECEIVER_TEXTURE_ENCODINGS: "block,decoded" }],
    ] as const) {
      const env = {
        RS_RECEIVER_RECORDING: "/receiver-input/recording.rs9",
        RS_RECEIVER_STORE_DIR: "/receiver-input/store",
        RS_RECEIVER_OUT: "/receiver-out/applied.json",
        RS_RECEIVER_TRANSCODE_LOG: "1",
        ...(leg.shot_seqs ? { RS_RECEIVER_SHOT_SEQS: leg.shot_seqs } : {}),
        ...extra,
        RS_RECEIVER_EVIDENCE_URL: `/evidence/${evidenceNonce}`,
      };
      const config = {
        env,
        engine_args: [],
        canvas: [640, 360],
        sabotage: null,
      };
      const url = `${origin}/gsw-bundle/receiver.html?env=${Buffer.from(JSON.stringify(config), "utf8").toString("base64").replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "")}`;
      const p = await openPage(url);
      try {
        const deadline = Date.now() + 10 * 60_000;
        let exit: { code: number } | null = null;
        while (!exit) {
          exit = await p
            .evaluate<{ code: number } | null>("window.__rsShell?.exit ?? null")
            .catch(() => null);
          if (!exit && Date.now() > deadline)
            throw new Error(`${label} receiver ${arm}: no exit in 10 min`);
          if (!exit) await new Promise((r) => setTimeout(r, 500));
        }
        await new Promise((r) => setTimeout(r, 3000));
        const memory =
          device && chromePackage
            ? await gpuMemory(device, chromePackage)
            : null;
        const dir = join(args.out, `receiver-${arm}`);
        await rm(dir, { recursive: true, force: true });
        cpSync(join(args.out, "evidence", evidenceNonce), dir, {
          recursive: true,
        });
        await rm(join(args.out, "evidence", evidenceNonce), {
          recursive: true,
          force: true,
        });
        receivers.push({ arm, exit_code: exit.code, memory, evidence: dir });
        console.log(`gate7-bench: ${label} receiver ${arm}: exit ${exit.code}`);
      } finally {
        await p.close();
      }
    }
    result.receivers = receivers;
  }
  if (device)
    conditions.push({ when: "after", ...(await deviceCondition(device)) });
  result.conditions = conditions;
  result.finished_at = new Date().toISOString();
  await writeFile(
    join(args.out, `${label}.bench.json`),
    `${JSON.stringify(result, null, 2)}\n`,
  );
}

// ------------------------------------------------------------------------------------------ main

async function main(): Promise<void> {
  const args = parseArgs(process.argv.slice(2));
  if (args.traceSeconds > 0 && args.traceFormat === "proto")
    await verifyTraceConverter();
  await mkdir(args.out, { recursive: true });
  const inputs =
    args.arm === "gsw-basis" ? [] : loadInputs(args.inputs, args.only);
  const armName =
    args.arm === "web" && args.core === "rust" ? "web-rs" : args.arm;
  const armLabel = `${armName}-${args.env}${args.device ? `-${args.device}` : ""}`;
  const arm: Record<string, unknown> = {
    schema: "render-stream-gate7-bench-arm/1",
    arm: args.arm,
    core: args.arm === "native" || args.arm === "web" ? args.core : null,
    env: args.env,
    device: args.device ?? null,
    inputs: inputs.map((i) => i.name),
    warmup: args.warmup,
    repeats: args.repeats,
    ...(args.fromSeq !== undefined || args.toSeq !== undefined
      ? { window: { from: args.fromSeq ?? 1, to: args.toSeq ?? null } }
      : {}),
    // D31/G7o1; meaningful for `gsw` only -- native and web stay inline (D31).
    record_digest: args.recordDigest,
    started_at: new Date().toISOString(),
  };
  try {
    const summaries =
      args.arm === "native"
        ? await benchQuietHold(args).then(async (hold) => {
            try {
              return await runNativeArm(args, inputs);
            } finally {
              await hold.release();
            }
          })
        : args.arm === "web"
          ? await runWebArm(args, inputs)
          : await runGswArm(args, inputs);
    arm.status = "success";
    arm.legs = summaries.map((s) =>
      args.arm === "native" && args.core === "rust"
        ? `native-rs-bench-${s.input}`
        : benchLegName(armName, args.env, s.input, args.device ?? null),
    );
  } catch (error) {
    if (error instanceof HarnessUsageError) throw error;
    if (error instanceof HarnessRefusal) {
      arm.status = "harness-refused";
      arm.reason = error.reason;
      arm.detail = error.detail;
      console.error(
        `gate7-bench: harness-refused: ${error.reason}: ${error.detail}`,
      );
      process.exitCode = 3;
    } else {
      arm.status = "error";
      arm.detail = error instanceof Error ? error.message : String(error);
      console.error(error);
      process.exitCode = 1;
    }
  }
  arm.finished_at = new Date().toISOString();
  await writeFile(
    join(args.out, `${armLabel}.json`),
    `${JSON.stringify(arm, null, 2)}\n`,
  );
}

if (
  process.argv[1] &&
  resolve(process.argv[1]) === fileURLToPath(import.meta.url)
) {
  main().catch((error) => {
    if (error instanceof HarnessUsageError) {
      console.error(`gate7-bench: ${error.message}`);
      process.exitCode = 2;
      return;
    }
    console.error(error);
    process.exitCode = 1;
  });
}

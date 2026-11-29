// Gate 7 adapters for gates 1 to 6: the
// web-export receiver replays EVERY file receiver leg of a native source run of each gate, and each
// gate's OWN checker judges the result, unforked.
//
// Three things make this generic rather than a hand-written table per gate:
//
// 1. Discovery. A file receiver leg is any directory of the source run whose env.txt sets
//    RS_RECEIVER_RECORDING (and not RS_RECEIVER_URL, which is a live leg, G7l's) and whose argv
//    launched the pinned release template on the receiver project. Three kinds are not replayed,
//    each typed with its reason (never silently): `native-only-trace` (the leg exists to strace the
//    native process, which a browser cannot), `native-only-editor` (a support leg on the debug
//    editor, e.g. gate 1's receiver-typecheck), and `live-derived` (a replay of a live leg's own
//    received tap; it belongs to the live groups, G7l).
// 2. The view. `<out>/<gate>/web-view/` mirrors the source run, every entry a symlink to the
//    source, except each replayed leg, which links to its web leg directory. Its legs.json names
//    only the gate's file-leg groups (`viewGroups`), so the live groups' checks (G7l's, and the
//    ones that write report sets into their legs) never run here. The gate's own CLI checker
//    (`check-gate<N>.ts --out <view>`) then judges the view exactly as it judges a native run.
// 3. Which checks are the web's. The same checker also judges `native-view/` (the same view with
//    no leg replaced) and `blank-view/` (every replayed leg replaced by an empty directory). A check
//    whose verdict or detail changes between those two reads a replayed leg; that set, and only
//    it, is reported `<id>@web`. Every other check judges only the source run's captures,
//    references and native-only legs (D11, D21), so it is not repeated. The classification is
//    written to `<out>/<gate>/classification.json` for review.
//
// Gate 7's own checks are added per gate: source-run-valid, browser-provenance, console-clean,
// evidence-complete, applied-equals-native, compositor-equals-readback (on the gate's honest full
// legs whose last shot is of the state the canvas shows at exit), and P-W1's per-shot web-vs-
// native triangulation (Q7: report only, but every non-zero diff is listed).

import {
  existsSync,
  lstatSync,
  readdirSync,
  readFileSync,
  statSync,
  symlinkSync,
} from "node:fs";
import { mkdir, rm, writeFile } from "node:fs/promises";
import { basename, dirname, join, relative, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import {
  ciRendererAllowance,
  type LegProvenance,
  legProvenanceProblems,
  provenanceCriterion,
  provenancePassDetail,
} from "./browser-renderer";
import { decodePngRgba } from "./gate-minus1-checks";
import { diffRgba } from "./gate0-checks";
import {
  appliedCore,
  CHECKER_WRITES,
  dropCrossCoreDetail,
  filesUnder,
  type Gate7Check,
  type Gate7GroupResult,
  jsonDiffPaths,
  mk,
  nativeOnly,
  normalizeApplied,
  readJson,
  type SourceProvenance,
  sha256File,
  sourceProvenanceProblems,
  viewHoldsWrite,
} from "./gate7-adapters";
import { JUDGE_CHILD_TIMEOUT_MS, judgeSpawnSync } from "./gate7-judge-child";
import { timeJudge } from "./gate7-judge-timing";
import {
  particleCells,
  particleFlakeEvidence,
  typeLavapipeParticleFlake,
} from "./gate7-web-flakes";
import { legRecording, type WebLegSpec } from "./gate7-web-legs";
import {
  resolveRecording,
  statesEqual,
  wireVersionOf,
} from "./render-stream-2";

/** R3: the CI-only software-renderer allowance this checker runs under (null: the NVIDIA default). */
const ciAllowance = ciRendererAllowance();

const SCRIPT_DIR = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const REPO_ROOT = resolve(SCRIPT_DIR, "..", "..", "..");

export interface GateDef {
  /** The source run's gate key (`--source <gate>=<dir>`). */
  gate: string;
  /** The gate 7 leg group. */
  group: string;
  /** The gate's own CLI checker under scripts/. */
  checker: string;
  /** The source groups whose legs are file legs (Q8); the view's legs.json names only these
   * (intersected with what the source ran). */
  viewGroups: readonly string[];
  /** run-gate<N>.sh's --legs for a source run made by run-gate7.sh --make-sources. */
  sourceLegs: string;
  runner: string;
}

/** G8g: gate 8's file-leg groups, in run-gate8.sh's order (the source run's --legs). */
export const GATE8_FILE_GROUPS: readonly string[] = [
  "g8t",
  "g8a",
  "g8h",
  "g8f",
  "g8m",
  // P3-CT: images drawn only through a CanvasTexture's diffuse (fixtures/gate8-ct)
  "g8c",
  // CG1: clip_children, CanvasGroup and BackBufferCopy on /10 (fixtures/gate8-cg)
  "g8cg",
  // W11e: render-stream/11 (W11d's native receiver legs on W11b's captures and W11c's receiver
  // sabotages), so g8w11's native checks judge the web export's replay of them (`@web`)
  "g8w11",
  // PM2: /11 multimesh (fixtures/gate8-mm): g8mm's native receiver legs, the /10 negative control
  // and the receiver sabotages, so mm-reference and its catches judge the web export (`@web`)
  "g8mm",
  // PM6a: /12 GPU particles (fixtures/gate8-pt): g8pt's native receiver legs and the receiver
  // sabotages, so pt-lifecycle, pt-outside-exact, pt-replay and their catches judge the web export
  "g8pt",
];

/** Q8's file-leg groups per gate; the live groups (g1c, g1d, g2c, g2e, g5f, g55f, g6l) are G7l's
 * and G7g's, the rate, soak and report groups (g6s, g6c, g6p, g6z) G7r's, G7k's and G7p's. */
export const GATE7B_GATES: readonly GateDef[] = [
  {
    gate: "gate1",
    group: "g7-1",
    checker: "check-gate1.ts",
    viewGroups: ["g1a", "g1b"],
    sourceLegs: "g1a,g1b",
    runner: "run-gate1.sh",
  },
  {
    gate: "gate2",
    group: "g7-2",
    checker: "check-gate2.ts",
    viewGroups: ["g2a", "g2b", "g2d"],
    sourceLegs: "g2a,g2b,g2d",
    runner: "run-gate2.sh",
  },
  {
    gate: "gate3",
    group: "g7-3",
    checker: "check-gate3.ts",
    viewGroups: ["g3a", "g3b", "g3c", "g3d"],
    sourceLegs: "g3a,g3b,g3c,g3d",
    runner: "run-gate3.sh",
  },
  {
    gate: "gate4",
    group: "g7-4",
    checker: "check-gate4.ts",
    viewGroups: ["g4a", "g4b", "g4c", "g4d", "g4e", "g4f"],
    sourceLegs: "g4a,g4b,g4c,g4d,g4e,g4f",
    runner: "run-gate4.sh",
  },
  {
    gate: "gate5",
    group: "g7-5",
    checker: "check-gate5.ts",
    viewGroups: ["g5b", "g5c", "g5d", "g5e", "g5g"],
    sourceLegs: "g5b,g5c,g5d,g5e,g5g",
    runner: "run-gate5.sh",
  },
  {
    gate: "gate55",
    group: "g7-55",
    checker: "check-gate55.ts",
    viewGroups: ["g55b", "g55c", "g55d", "g55e"],
    sourceLegs: "g55b,g55c,g55d,g55e",
    runner: "run-gate55.sh",
  },
  {
    gate: "gate6",
    group: "g7-6",
    checker: "check-gate6.ts",
    viewGroups: ["g6a", "g6h", "g6b"],
    sourceLegs: "g6a,g6h,g6b",
    runner: "run-gate6.sh",
  }, // G8g: gate 8's file groups (g8t's decode and g8f's floats on gate8-tex, g8a with G8r's lazy
  // resources on gate8-adopt, g8h on gate8-size, g8m on gate8-mat). g8l (its live legs) is the
  // live half's (lib/gate7-live.ts); decode-cost is a timing group and judges no receiver leg.
  {
    gate: "gate8",
    group: "g7-8",
    checker: "check-gate8.ts",
    viewGroups: GATE8_FILE_GROUPS,
    sourceLegs: GATE8_FILE_GROUPS.join(","),
    runner: "run-gate8.sh",
  },
];

export function gateDefForGroup(group: string): GateDef | undefined {
  return GATE7B_GATES.find((g) => g.group === group);
}

export type ExcludedReason =
  | "native-only-trace"
  | "native-only-editor"
  | "native-only-warm-cache"
  | "live-derived"
  | "web-judged-in-gate8";

/** Source groups only g7-8's GSW half replays (lib/gate7-gsw-g8.ts GATE8_LEGS). G8kb excluded both
 * texture-delivery groups (g8kp, g8ku) for the web export's dishonest /9 uploads; G8kwh fixed those
 * and replays g8kp's legs again. g8ku stays out by design: the web export keeps the non-4-aligned
 * `npot` texture decoded (WebGL's BC alignment rule) where every native g8ku receiver uploads its
 * BC7 transcode, so its applied.json and that region differ from the native leg's. Gate 8 replays
 * those legs in the web export itself (g8ku-web/{web,web-fallback,web-pending}) and judges them
 * with web-aware checks (delivery-web, delivery-pixels-web, delivery-fallback, delivery-pending).
 * `g8l/basis` (a source made with every gate 8 group, e.g. a native gate 8 run reused from the
 * source cache, holds g8l's native file replays) is the same fixture at /9: its replay of the
 * host's sink differs from native the same way; g7-8's live half judges the web export's basis leg
 * (live-replay-equals-live-g8l-basis@web). W11d's g8w11 native legs (render-stream/11) joined the
 * web half with W11e (GATE8_FILE_GROUPS). Entries are source leg-path prefixes. */
export const GSW_ONLY_SOURCE_GROUPS: readonly string[] = ["g8ku", "g8l/basis"];

/** G8kwh: a /9 delivery leg whose native and
 * web receivers state different gpu_formats (each its own context's: a CI runner's llvmpipe GL has
 * ASTC, its ANGLE-on-lavapipe WebGL does not) makes different D3 choices by design, so its
 * applied.json and the textures' pixels differ from native. A description, or null when both state
 * the same families (or a leg states none: below /9). */
export function deliveryContextDiffers(
  nApplied: unknown,
  wApplied: unknown,
): string | null {
  const formats = (doc: unknown): string | undefined =>
    (
      doc as {
        receiver?: { texture_delivery?: { gpu_formats?: unknown } };
      } | null
    )?.receiver?.texture_delivery?.gpu_formats as string | undefined;
  const n = formats(nApplied);
  const w = formats(wApplied);
  if (typeof n !== "string" || typeof w !== "string" || n === w) return null;
  return `native states gpu_formats ${n}, web ${w}`;
}

export interface DiscoveredLeg {
  leg: string;
  nativeDir: string;
  /** The native leg ran --headless (D11: a browser always renders). */
  headless: boolean;
  /** The native leg's --resolution, if any (the presentation size; the web canvas). */
  resolution: string | null;
  sabotage: string | null;
  excluded: ExcludedReason | null;
  excludedDetail: string;
}

function readLines(path: string): string[] {
  try {
    return readFileSync(path, "utf8").split("\n");
  } catch {
    return [];
  }
}

function envOf(dir: string): Map<string, string> {
  const env = new Map<string, string>();
  for (const line of readLines(join(dir, "env.txt"))) {
    if (line === "" || line.startsWith("#")) continue;
    const eq = line.indexOf("=");
    if (eq > 0) env.set(line.slice(0, eq), line.slice(eq + 1));
  }
  return env;
}

function legDirs(root: string, prefix = ""): string[] {
  const out: string[] = [];
  const here = join(root, prefix);
  let entries: string[];
  try {
    entries = readdirSync(here).sort();
  } catch {
    return out;
  }
  if (
    prefix !== "" &&
    entries.includes("argv.txt") &&
    entries.includes("env.txt")
  )
    out.push(prefix);
  for (const e of entries) {
    const rel = prefix === "" ? e : `${prefix}/${e}`;
    const abs = join(root, rel);
    let st: ReturnType<typeof lstatSync>;
    try {
      st = lstatSync(abs);
    } catch {
      continue;
    }
    if (!st.isDirectory() || st.isSymbolicLink()) continue;
    if (
      e === "shots" ||
      e === "diff" ||
      e === "cache" ||
      e === "store" ||
      e === "evidence"
    )
      continue;
    out.push(...legDirs(root, rel));
  }
  return out;
}

/** Every file receiver leg of a native source run (header, 1). */
export function discoverFileReceiverLegs(sourceDir: string): DiscoveredLeg[] {
  const all = legDirs(sourceDir);
  // Received taps of the source's live receivers (live-derived file legs replay one of them).
  const liveTaps = new Set<string>();
  for (const rel of all) {
    const env = envOf(join(sourceDir, rel));
    if (!env.has("RS_RECEIVER_URL")) continue;
    for (const f of filesUnder(join(sourceDir, rel))) {
      if (f.endsWith(".rs2") && !f.includes("/"))
        liveTaps.add(sha256File(join(sourceDir, rel, f)));
    }
  }
  const out: DiscoveredLeg[] = [];
  for (const rel of all) {
    const dir = join(sourceDir, rel);
    const env = envOf(dir);
    if (!env.has("RS_RECEIVER_RECORDING") || env.has("RS_RECEIVER_URL"))
      continue;
    // W11e: a planned launch that never ran natively (g8w11's GSW legs write their env.txt and
    // argv.txt to <leg>/plan, as a native leg's would be, and replay only in GSW) is not a leg.
    if (
      !existsSync(join(dir, "exit-code.txt")) &&
      !existsSync(join(dir, "applied.json"))
    )
      continue;
    const argv = readLines(join(dir, "argv.txt")).filter((l) => l !== "");
    const pathIdx = argv.indexOf("--path");
    const project = pathIdx >= 0 ? (argv[pathIdx + 1] ?? "") : "";
    if (basename(project) !== "receiver") continue;
    const resIdx = argv.indexOf("--resolution");
    const leg: DiscoveredLeg = {
      leg: rel,
      nativeDir: dir,
      headless: argv.includes("--headless"),
      resolution: resIdx >= 0 ? (argv[resIdx + 1] ?? null) : null,
      sabotage: env.get("RS_RECEIVER_SABOTAGE") ?? null,
      excluded: null,
      excludedDetail: "",
    };
    const recording = legRecording(dir);
    if (basename(argv[0] ?? "") !== "linux_release.x86_64") {
      leg.excluded = "native-only-editor";
      leg.excludedDetail = `launched ${basename(argv[0] ?? "?")}, not the release template (a native support leg)`;
    } else if (
      existsSync(join(dir, "strace.txt")) ||
      existsSync(join(dir, "strace-status.txt"))
    ) {
      leg.excluded = "native-only-trace";
      leg.excludedDetail =
        "the leg straces the native receiver process (D11: its checks read strace.txt; a browser has no such trace)";
    } else if (GSW_ONLY_SOURCE_GROUPS.some((g) => rel.startsWith(`${g}/`))) {
      leg.excluded = "web-judged-in-gate8";
      leg.excludedDetail =
        "G8kwh: by design the web export keeps gate8-basis's non-4-aligned npot texture decoded (WebGL refuses a BC level 0 that is not 4-aligned) where the native receiver uploads its BC7 transcode, so applied.json and that region differ from the native leg; gate 8 replays g8ku's receiver legs in the web export itself (g8ku-web/) and judges them there (delivery-web, delivery-pixels-web, delivery-fallback, delivery-pending), and g7-8's live half runs the web export's g8l basis leg";
    } else if (env.get("RS_RECEIVER_CACHE_MODE") === "warm") {
      leg.excluded = "native-only-warm-cache";
      leg.excludedDetail =
        "replays onto another leg's receiver-side disk cache (RS_RECEIVER_CACHE_MODE=warm); Q4: RS_RECEIVER_CACHE_DIR is native only and the web's cache is the browser's HTTP cache (G7k's startup-warm legs)";
    } else if (existsSync(recording) && liveTaps.has(sha256File(recording))) {
      leg.excluded = "live-derived";
      leg.excludedDetail =
        "replays a live receiver's received tap: a live group's leg (G7l)";
    }
    out.push(leg);
  }
  return out;
}

/** The legs whose compositor screenshot is taken: the honest full-sink receivers of each fixture
 * (a leg named `receiver` or ending `/receiver`, no sabotage) and every honest HD presentation leg
 * (`--resolution`, no sabotage, not patch/inline). */
function wantsCompositor(leg: DiscoveredLeg): boolean {
  if (leg.sabotage || leg.headless) return false;
  if (leg.leg.includes("sabotage")) return false;
  // W13d: g8pt's headless-shim emitters keep simulating after the last transaction (the browser
  // draws on), so the screenshot taken at exit is never the last shot's frame.
  if (leg.leg.startsWith("g8pt/headless-shim")) return false;
  const name = basename(leg.leg);
  if (name === "receiver") return true;
  return leg.resolution !== null && !/patch|inline|at-logical/.test(name);
}

/** W11e: a /11 applied.json's memory-cache occupancy (`w11`'s most entries and most beyond
 * |names| + |C|, the cache's own release count and bytes; each transaction's `w11.store_entries`)
 * is the receiver's memory policy, not what it applied: WX's lazy store forgets an uploaded payload
 * of 64 KiB or more, which the native cache keeps, so the web holds fewer entries and finds fewer
 * of the rule's releases still in memory. native-store-bounded@web judges the bound itself.
 * Mutates the normalized document; a no-op below /11 (no `w11` key). */
export function dropMemoryCacheOccupancy(
  normalized: Record<string, unknown>,
): void {
  const w11 = normalized.w11 as Record<string, unknown> | null | undefined;
  if (w11 && typeof w11 === "object")
    for (const k of [
      "store_max_entries",
      "store_max_excess",
      "cache_released",
      "cache_released_bytes",
    ])
      delete w11[k];
  const txs = normalized.transactions;
  if (Array.isArray(txs))
    for (const t of txs) {
      const tw = (t as { w11?: Record<string, unknown> } | null)?.w11;
      if (tw && typeof tw === "object") delete tw.store_entries;
    }
}

/** The web leg specs for a gate's source run, under `<webRoot>` (= `<out>/<gate>/web`). */
export function webLegSpecs(
  sourceDir: string,
  webRoot: string,
): { specs: WebLegSpec[]; discovered: DiscoveredLeg[] } {
  const discovered = discoverFileReceiverLegs(sourceDir);
  const specs: WebLegSpec[] = discovered
    .filter((d) => d.excluded === null)
    .map((d) => ({
      leg: d.leg,
      nativeDir: d.nativeDir,
      webDir: join(webRoot, d.leg),
      compositor: wantsCompositor(d),
    }));
  return { specs, discovered };
}

/** WRP: the legs whose web replay pins the lazy store's wait. g8pt's
 * deferred-cmbt fetches a payload mid-stream (J_LATE_SHADER's shader, seq 4) while emitters made
 * earlier simulate on the receiver's own clock, so any frame drawn during that wait moves every
 * later shot. */
export const WAIT_PROBE_LEGS: readonly string[] = [
  "g8pt/deferred-cmbt/receiver",
];
/** The probes' RS_RECEIVER_FETCH_DELAY_MS: before each store GET, about three frames at 60 fps. */
export const WAIT_PROBE_DELAY_MS = "50";

/** WRP: two more replays of each WAIT_PROBE_LEGS leg the source has, under `<probeRoot>`
 * (= `<out>/<gate>/web-probe`), kept out of the views and the repeat: `wait` delays every store
 * GET (the mid-stream fetch completes after the injected delay), and
 * `sabotage-draw-during-wait` does the same on the pre-WRP receiver, which keeps drawing while it waits. Each id keeps its gate 8 group's
 * prefix (`g8pt/wait/...`), so it runs in the same leg shard as the leg it is judged against. */
export function webProbeSpecs(
  discovered: readonly DiscoveredLeg[],
  probeRoot: string,
): WebLegSpec[] {
  const out: WebLegSpec[] = [];
  for (const d of discovered) {
    if (d.excluded !== null || !WAIT_PROBE_LEGS.includes(d.leg)) continue;
    for (const probe of waitProbeIds(d.leg))
      out.push({
        leg: probe.leg,
        nativeDir: d.nativeDir,
        webDir: join(probeRoot, probe.leg),
        extraEnv: {
          RS_RECEIVER_FETCH_DELAY_MS: WAIT_PROBE_DELAY_MS,
          ...(probe.sabotage ? { RS_RECEIVER_SABOTAGE: probe.sabotage } : {}),
        },
      });
  }
  return out;
}

/** WRP: a probed leg's two probe ids (`g8pt/deferred-cmbt/receiver` ->
 * `g8pt/wait/deferred-cmbt/receiver` and `g8pt/sabotage-draw-during-wait/deferred-cmbt/receiver`). */
export function waitProbeIds(
  leg: string,
): { leg: string; sabotage: string | null }[] {
  const at = leg.indexOf("/");
  const group = leg.slice(0, at);
  const rest = leg.slice(at + 1);
  return [
    { leg: `${group}/wait/${rest}`, sabotage: null },
    {
      leg: `${group}/sabotage-draw-during-wait/${rest}`,
      sabotage: "draw-during-wait",
    },
  ];
}

/** WRP: the longest wait, in process frames, of a transaction after the first that fetched
 * something (its process_frame less the previous transaction's), or null when none did. */
export function midStreamFetchWait(applied: {
  transactions?: {
    process_frame?: number | null;
    resources?: { fetched?: number } | null;
  }[];
}): number | null {
  const txs = applied.transactions ?? [];
  let most: number | null = null;
  for (let i = 1; i < txs.length; i++) {
    const a = txs[i - 1].process_frame;
    const b = txs[i].process_frame;
    if ((txs[i].resources?.fetched ?? 0) <= 0) continue;
    if (typeof a !== "number" || typeof b !== "number") continue;
    most = Math.max(most ?? 0, b - a);
  }
  return most;
}

const WAIT_INVISIBLE_ID = "web-wait-invisible@web";
const WAIT_CATCHES_ID = "web-wait-invisible-catches-draw-during-wait@web";

/** WRP's two rows over each probed leg (webProbeSpecs). web-wait-invisible@web: with every store
 * GET delayed, a verified mid-stream directory row records the configured delay phase before
 * GET issuance and is written after completion. Every shot still equals that run's byte for
 * byte (the replay draws no frame while it waits).
 * web-wait-invisible-catches-draw-during-wait@web: on the pre-WRP receiver, under the same
 * injected delay, at least one shot differs. Frame counts across independent runs are diagnostic:
 * scheduler stalls can make an undelayed run take more process frames than a delayed one. A run the smoke tier skipped leaves both failing with a
 * `skipped-by-tier` detail (the tier verdict excuses it); no probed leg, no rows. */
export async function waitProbeChecks(
  legs: readonly {
    leg: string;
    webDir: string;
    waitDir: string;
    sabotageDir: string;
  }[],
): Promise<Gate7Check[]> {
  if (legs.length === 0) return [];
  const invisible: string[] = [];
  const caught: string[] = [];
  let skipped: string | null = null;
  let shots = 0;
  type Applied = {
    status?: string;
    transactions?: {
      seq?: number;
      process_frame?: number | null;
      resources?: { fetched?: number } | null;
    }[];
    fetches?: {
      seq?: number;
      source?: string;
      verified?: boolean;
      delay_us?: number;
    }[];
  };
  for (const l of legs) {
    for (const d of [l.webDir, l.waitDir, l.sabotageDir])
      if (existsSync(join(d, "skipped-by-tier.txt")))
        skipped ??= `skipped-by-tier: ${relative(dirname(l.webDir), d) || l.leg} was not run by the smoke tier`;
    if (skipped) continue;
    const base = await readJson<Applied>(join(l.webDir, "applied.json"));
    const wait = await readJson<Applied>(join(l.waitDir, "applied.json"));
    const sab = await readJson<Applied>(join(l.sabotageDir, "applied.json"));
    if (base?.status !== "ok") {
      const why = `${l.leg}: its web run has no ok applied.json`;
      invisible.push(why);
      caught.push(why);
      continue;
    }
    const baseWait = midStreamFetchWait(base);
    if (baseWait === null) {
      const why = `${l.leg}: no transaction after the first fetched anything, so there is no wait to probe`;
      invisible.push(why);
      caught.push(why);
      continue;
    }
    const probe = async (
      applied: Applied | undefined,
      dir: string,
      out: string[],
      name: string,
    ): Promise<number | null> => {
      if (applied?.status !== "ok") {
        out.push(`${l.leg} (${name}): no ok applied.json`);
        return null;
      }
      const w = midStreamFetchWait(applied);
      const midStream = (applied.transactions ?? [])
        .slice(1)
        .filter((t) => (t.resources?.fetched ?? 0) > 0);
      const fetched = midStream.reduce(
        (n, t) => n + (t.resources?.fetched ?? 0),
        0,
      );
      const seqs = new Set(midStream.map((t) => t.seq));
      const completed = (applied.fetches ?? []).filter((f) => seqs.has(f.seq));
      // delay_us records the configured delay, not elapsed time. The lazy-store GET is
      // issued after that delay phase; its directory row is appended after completion.
      // Check that ordering evidence rather than the relative scheduling of two runs.
      if (
        w === null ||
        fetched === 0 ||
        completed.length !== fetched ||
        midStream.some(
          (t) =>
            completed.filter((f) => f.seq === t.seq).length !==
            t.resources?.fetched,
        ) ||
        completed.some(
          (f) =>
            f.source !== "directory" ||
            f.verified !== true ||
            f.delay_us !== Number(WAIT_PROBE_DELAY_MS) * 1000,
        )
      ) {
        out.push(
          `${l.leg} (${name}): no complete verified mid-stream directory fetch evidence after the configured delay phase (${WAIT_PROBE_DELAY_MS} ms)`,
        );
        return null;
      }
      let differing = 0;
      for (const f of filesUnder(join(l.webDir, "shots"))) {
        if (name === "wait") shots++;
        const a = await decodePngRgba(join(l.webDir, "shots", f));
        const b = await decodePngRgba(join(dir, "shots", f));
        if (!a || !b || a.width !== b.width || a.height !== b.height) {
          differing++;
          if (name === "wait")
            out.push(
              `${l.leg}: shots/${f} missing or unreadable with the GETs delayed`,
            );
          continue;
        }
        const px = diffRgba(
          a.data,
          b.data,
          a.width,
          a.height,
        ).mismatched_pixels;
        if (px > 0) {
          differing++;
          if (name === "wait")
            out.push(
              `${l.leg}: shots/${f}: ${px} px differ with the GETs delayed (wait ${w} frames, the web run's ${baseWait})`,
            );
        }
      }
      return differing;
    };
    await probe(wait, l.waitDir, invisible, "wait");
    const differing = await probe(
      sab,
      l.sabotageDir,
      caught,
      "draw-during-wait",
    );
    if (differing === 0)
      caught.push(
        `${l.leg}: every shot equals the leg's own web run on the draw-during-wait receiver, so the probe would not see a frame drawn while waiting`,
      );
  }
  const crit = `WRP (results/p3/wrp.md): ${WAIT_PROBE_LEGS.join(", ")} replayed with RS_RECEIVER_FETCH_DELAY_MS=${WAIT_PROBE_DELAY_MS} records a verified mid-stream directory fetch after GET completion, with the configured delay phase before GET issuance`;
  if (skipped)
    return [
      {
        id: WAIT_INVISIBLE_ID,
        criterion: crit,
        passed: false,
        gating: true,
        detail: skipped,
      },
      {
        id: WAIT_CATCHES_ID,
        criterion: crit,
        passed: false,
        gating: true,
        detail: skipped,
      },
    ];
  return [
    mk(
      WAIT_INVISIBLE_ID,
      `${crit}, and every shot still equals its web run byte for byte: no frame is drawn while a transaction waits`,
      invisible,
      `${legs.length} leg(s), ${shots} shots identical under the injected delay`,
    ),
    mk(
      WAIT_CATCHES_ID,
      `${crit}, and on the draw-during-wait receiver (frames keep drawing while it waits) a shot differs`,
      caught,
      "the draw-during-wait receiver changes a shot under the injected delay",
    ),
  ];
}

/** Builds `viewDir` (header, 2): the source with each `replaced` leg linked to its target. */
export async function buildMirrorView(
  sourceDir: string,
  replaced: ReadonlyMap<string, string>,
  viewDir: string,
  viewGroups: readonly string[],
  relocated: readonly string[] = [],
): Promise<void> {
  await rm(viewDir, { recursive: true, force: true });
  await mkdir(viewDir, { recursive: true });
  // A `relocated` leg (a native strace leg) is a real directory in the view: its files are links,
  // except strace.txt, which is copied with the source run's absolute path rewritten to the view's
  // (the trace recorded where the native process opened its recording; the checkers expect the
  // run they judge). Evidence relocation only: no other byte changes.
  const relocate = async (r: string): Promise<void> => {
    await mkdir(join(viewDir, r), { recursive: true });
    for (const f of readdirSync(join(sourceDir, r))) {
      if (f === "strace.txt")
        await writeFile(
          join(viewDir, r, f),
          readFileSync(join(sourceDir, r, f), "utf8")
            .split(resolve(sourceDir))
            .join(viewDir),
        );
      else symlinkSync(join(sourceDir, r, f), join(viewDir, r, f));
    }
  };
  const keys = [...replaced.keys(), ...relocated];
  const walk = async (rel: string): Promise<void> => {
    for (const entry of readdirSync(join(sourceDir, rel))) {
      const r = rel === "" ? entry : `${rel}/${entry}`;
      if (rel === "" && (entry === "result.json" || entry === "legs.json"))
        continue;
      // The checker's own outputs are the view's (CHECKER_WRITES): never written through a link.
      if (CHECKER_WRITES.some((re) => re.test(r))) continue;
      const target = replaced.get(r);
      if (target !== undefined) {
        symlinkSync(target, join(viewDir, r));
        continue;
      }
      if (relocated.includes(r)) {
        await relocate(r);
        continue;
      }
      const src = join(sourceDir, r);
      if (
        (keys.some((k) => k.startsWith(`${r}/`)) ||
          viewHoldsWrite(CHECKER_WRITES, r)) &&
        statSync(src).isDirectory()
      ) {
        await mkdir(join(viewDir, r), { recursive: true });
        await walk(r);
      } else {
        symlinkSync(src, join(viewDir, r));
      }
    }
  };
  await walk("");
  const legs = await readJson<{
    groups_run?: string[];
    groups_landed?: string[];
  }>(join(sourceDir, "legs.json"));
  const run = (legs?.groups_run ?? []).filter((g) => viewGroups.includes(g));
  await writeFile(
    join(viewDir, "legs.json"),
    `${JSON.stringify({ ...(legs ?? {}), groups_run: run })}\n`,
  );
}

export interface CheckerCheck {
  id: string;
  criterion?: string;
  passed: boolean;
  status?: string;
  detail?: string;
}

interface CheckerReport {
  gate_passed?: boolean;
  checks?: CheckerCheck[];
  legs?: Record<
    string,
    {
      result_class?: string;
      expected_class?: string | null;
      exit_code?: number | null;
    }
  >;
}

/** Runs the gate's own CLI checker on `viewDir` and returns its result.json. */
export async function runChecker(
  def: GateDef,
  viewDir: string,
  timeoutMs: number = JUDGE_CHILD_TIMEOUT_MS,
): Promise<CheckerReport> {
  const detail = {
    gate: def.gate,
    checker: def.checker,
    view: viewDir,
    exit_code: "pending",
  };
  return timeJudge(join(viewDir, ".."), "runChecker", detail, async () => {
    const r = judgeSpawnSync(
      "mise",
      [
        "exec",
        "--",
        "pnpm",
        "exec",
        "tsx",
        "--conditions=development",
        join(SCRIPT_DIR, def.checker),
        "--out",
        viewDir,
      ],
      {
        cwd: REPO_ROOT,
        encoding: "utf8",
        maxBuffer: 512 * 1024 * 1024,
        env: {
          ...process.env,
          RS_JUDGE_OUT: process.env.RS_JUDGE_OUT ?? join(viewDir, "..", ".."),
          DISPLAY: undefined,
          WAYLAND_DISPLAY: undefined,
        },
      },
      { group: def.group, view: viewDir, checker: def.checker },
      join(viewDir, "..", ".."),
      timeoutMs,
    );
    detail.exit_code = String(r.status);
    await writeFile(
      join(viewDir, "checker.log"),
      `${r.stdout ?? ""}\n--- stderr ---\n${r.stderr ?? ""}\nexit ${r.status}\n`,
    );
    const report = await readJson<CheckerReport>(join(viewDir, "result.json"));
    if (!report)
      throw new Error(
        `${def.checker} wrote no result.json for ${viewDir} (exit ${r.status}): ${(r.stderr ?? "").slice(-2000)}`,
      );
    return report;
  });
}

/** A check's verdict with the view's own directory replaced by `<run>`: details that quote a path
 * through the view must not look receiver-dependent just because the views live apart. */
function verdictKey(c: CheckerCheck | undefined, viewDir: string): string {
  if (!c) return "<absent>";
  return JSON.stringify({
    passed: c.passed,
    status: c.status ?? null,
    detail: c.detail ?? null,
  })
    .split(viewDir)
    .join("<run>");
}

/** Checks a web leg's evidence cannot answer, by construction (D11/Q4), each with the source-cited
 * reason. Filled from G7b's measured runs only; a check listed here is reported `not-applicable`
 * (non-gating) with its reason, never dropped. */
export const NOT_APPLICABLE_AT_WEB: Readonly<
  Record<string, Readonly<Record<string, string>>>
> = {
  gate2: {
    "fresh-cache":
      "Q4: RS_RECEIVER_CACHE_DIR is native only; a web leg has no receiver-side cache directory to start empty and end holding its fetches (applied.json cache.mode is `http-cache`)",
    "warm-cache":
      "Q4: receiver-warm replays onto receiver-cold's disk cache, which the web does not have (that leg is not replayed: native-only-warm-cache)",
  },
};

export interface Gate7bInput {
  def: GateDef;
  sourceDir: string;
  gateOut: string;
  /** Q4 bundle provenance (no-source-scene is judged once, by g7-0's adapter, and here per gate). */
  bundleDir: string;
  current: SourceProvenance;
}

export interface Gate7bClassification {
  schema: "render-stream-gate7b-classification/1";
  gate: string;
  view_groups: string[];
  legs: {
    leg: string;
    replayed: boolean;
    excluded: ExcludedReason | null;
    detail: string;
    headless: boolean;
    resolution: string | null;
    sabotage: string | null;
  }[];
  web_checks: string[];
  source_only_checks: string[];
  raw_failing_web_checks: string[];
  shots: LegShotClasses[];
}

// --- P-W1's mismatch classes (G7b finding) ----------------------------
//
// The root viewport's render target is RGB10_A2 on both platforms (texture_storage.cpp:2144-2149),
// but `texture_2d_get` reads it back two different ways (texture_storage.cpp:1104-1198):
//   native (desktop GL): glGetTexImage(GL_RGBA, GL_UNSIGNED_BYTE) on the 10-bit texture, which the
//     NVIDIA driver converts by dropping the two low bits: n = floor(v / 4);
//   web (GLES): a shader copy into an RGBA8 texture, then glReadPixels: the GPU's float-to-unorm8
//     conversion of v / 1023, w = round(v * 255 / 1023).
// So one rendered 10-bit value v can read back as different bytes. A channel pair (n, w) is
// `readback`-consistent when some v gives both. Alpha is 2 bits and reads back 0/85/170/255 on both
// paths, so it must be equal. A pixel that is not readback-consistent but differs by at most 1 level
// in every colour channel is `delta1` (Q7's band: translucent blends and AA-feather vertex-colour
// interpolation, where ANGLE/Vulkan converts the source colour to the target's levels before
// blending, so v itself can differ by one 10-bit level).
// Anything else is `other`: unexplained, and it fails.

const READBACK_CONSISTENT: Uint8Array = (() => {
  const t = new Uint8Array(256 * 256);
  for (let v = 0; v < 1024; v++)
    t[Math.floor(v / 4) * 256 + Math.round((v * 255) / 1023)] = 1;
  return t;
})();

export interface ShotClasses {
  pixels: number;
  identical: number;
  readback: number;
  delta1: number;
  other: number;
  /** The largest channel delta among `other` pixels (0 when there are none). */
  other_max_delta: number;
}

export function classifyShot(native: Uint8Array, web: Uint8Array): ShotClasses {
  const out: ShotClasses = {
    pixels: native.length / 4,
    identical: 0,
    readback: 0,
    delta1: 0,
    other: 0,
    other_max_delta: 0,
  };
  for (let i = 0; i < native.length; i += 4) {
    if (
      native[i] === web[i] &&
      native[i + 1] === web[i + 1] &&
      native[i + 2] === web[i + 2] &&
      native[i + 3] === web[i + 3]
    ) {
      out.identical++;
      continue;
    }
    let readback = native[i + 3] === web[i + 3];
    let small = readback;
    let maxDelta = Math.abs(native[i + 3] - web[i + 3]);
    for (let c = 0; c < 3; c++) {
      const n = native[i + c];
      const w = web[i + c];
      if (n === w) continue;
      if (READBACK_CONSISTENT[n * 256 + w] !== 1) readback = false;
      const d = Math.abs(n - w);
      if (d > 1) small = false;
      if (d > maxDelta) maxDelta = d;
    }
    if (readback) out.readback++;
    else if (small) out.delta1++;
    else {
      out.other++;
      if (maxDelta > out.other_max_delta) out.other_max_delta = maxDelta;
    }
  }
  return out;
}

export interface LegShotClasses {
  leg: string;
  shot: string;
  classes: ShotClasses | null;
  problem?: string;
  /** PM6a: differing pixels inside the leg's approximate regions (`approximateRegions`), which
   * are not classified: the web shot takes the native pixel there before `classifyShot`. */
  approximate?: number;
}

/** PM6a (render-stream-12.md "As built (PM6a)"): the regions of a leg's shots whose pixels are
 * declared approximate between two receivers, as [x0, y0, x1, y1] inclusive, or null. g8pt's GPU
 * particles simulate on each receiver's own GPU, so web and native agree there only within g8pt's own banded checks (pt-lifecycle@web,
 * pt-coverage@web); everywhere else P-W1's classes still hold (pt-outside-exact@web judges the
 * rest exactly against the reference). */
export function approximateRegions(
  leg: string,
): [number, number, number, number][] | null {
  // PFB: gate8-ptc's particles hold still (one particle, no velocity), so its legs are exact.
  // W13d: g8pt's headless-pump legs replay gate8-mm (multimeshes from the host's buffers, no GPU
  // particles), whose cells are not gate8-pt's regions: exact under P-W1's classes too.
  if (
    !leg.startsWith("g8pt/") ||
    leg.startsWith("g8pt/ptc/") ||
    leg.startsWith("g8pt/headless-pump")
  )
    return null;
  const expected = JSON.parse(
    readFileSync(
      join(SCRIPT_DIR, "..", "fixtures", "gate8-pt", "expected.json"),
      "utf8",
    ),
  ) as {
    pixels?: { regions?: Record<string, [number, number, number, number]> };
  };
  return Object.values(expected.pixels?.regions ?? {});
}

/** Copies `native`'s pixels into `web` inside `regions`; returns how many differed there. */
export function maskApproximate(
  native: Uint8Array,
  web: Uint8Array,
  width: number,
  regions: readonly [number, number, number, number][],
): number {
  let n = 0;
  for (const [x0, y0, x1, y1] of regions)
    for (let y = y0; y <= y1; y++)
      for (let x = x0; x <= x1; x++) {
        const i = (y * width + x) * 4;
        if (i + 3 >= web.length) continue;
        if (
          web[i] !== native[i] ||
          web[i + 1] !== native[i + 1] ||
          web[i + 2] !== native[i + 2] ||
          web[i + 3] !== native[i + 3]
        ) {
          n++;
          web.set(native.subarray(i, i + 4), i);
        }
      }
  return n;
}

/** Every shot of a web leg against its native leg's. */
export async function classifyLegShots(
  leg: string,
  nativeDir: string,
  webDir: string,
): Promise<LegShotClasses[]> {
  const out: LegShotClasses[] = [];
  const approx = approximateRegions(leg);
  for (const f of filesUnder(join(nativeDir, "shots"))) {
    if (!f.endsWith(".png")) continue;
    const a = await decodePngRgba(join(nativeDir, "shots", f));
    const b = await decodePngRgba(join(webDir, "shots", f));
    if (!a || !b || a.width !== b.width || a.height !== b.height) {
      out.push({
        leg,
        shot: f,
        classes: null,
        problem: b ? "unreadable or size differs" : "missing on web",
      });
      continue;
    }
    if (approx) {
      const web = new Uint8Array(b.data);
      const approximate = maskApproximate(a.data, web, a.width, approx);
      out.push({
        leg,
        shot: f,
        classes: classifyShot(a.data, web),
        approximate,
      });
      continue;
    }
    out.push({ leg, shot: f, classes: classifyShot(a.data, b.data) });
  }
  return out;
}

/** The banded leg (Q7 "As built", G7b): the web leg's own files, except each shot whose every
 * differing pixel is `readback` or `delta1`, which is the native shot instead (the gate's budgets
 * then judge N's pixels, which W equals within the recorded band). A shot with any `other` pixel
 * (or, PM6a, any approximate one) stays the web's own, so the gate's own check sees it. */
async function buildBandedLeg(
  webDir: string,
  nativeDir: string,
  bandedDir: string,
  shots: readonly LegShotClasses[],
): Promise<void> {
  await mkdir(bandedDir, { recursive: true });
  // PM6a: a shot with approximate pixels stays the web's own, so g8pt's banded checks judge the
  // web export's particles, not the native shot.
  const substitute = new Set(
    shots
      .filter(
        (s) => s.classes !== null && s.classes.other === 0 && !s.approximate,
      )
      .map((s) => `shots/${s.shot}`),
  );
  for (const f of filesUnder(webDir)) {
    if (f.startsWith("diff/")) continue;
    const to = join(bandedDir, f);
    await mkdir(dirname(to), { recursive: true });
    symlinkSync(substitute.has(f) ? join(nativeDir, f) : join(webDir, f), to);
  }
}

/** The resolved state at `seq`, for the compositor's "same frame" test. */
function resolvedStates(
  recordingPath: string,
): Map<number, unknown> | undefined {
  try {
    const data = new Uint8Array(readFileSync(recordingPath));
    // G8g: a gate 8 recording names its version by its magic (GRS8, GRS9, ...), /8 through /19
    // (g8vp records /16); older recordings are tried newest first.
    const wire = wireVersionOf(data);
    const versions = wire >= 8 ? [wire] : ([6, 5, 4, 3, 2] as const);
    for (const version of versions) {
      try {
        const r = resolveRecording(data, version);
        return new Map(r.transactions.map((t) => [t.seq, t.state]));
      } catch {}
    }
  } catch {}
  return undefined;
}

/** compositor-equals-readback for one web leg (Q7; same rule as g7-0's, on resolved states). */
async function compositorVerdict(
  legDir: string,
): Promise<{ applicable: boolean; problems: string[]; note: string }> {
  const applied = await readJson<{
    shots?: { seq?: number }[];
    transactions?: { seq?: number }[];
  }>(join(legDir, "applied.json"));
  const screenshot = join(legDir, "compositor", "screenshot.png");
  if (!applied)
    return { applicable: true, problems: ["applied.json missing"], note: "" };
  if (!existsSync(screenshot))
    return {
      applicable: true,
      problems: ["no compositor screenshot"],
      note: "",
    };
  const shots = applied.shots ?? [];
  const last = shots[shots.length - 1];
  const tx = applied.transactions ?? [];
  const lastSeq = tx[tx.length - 1]?.seq;
  if (!last?.seq || !lastSeq)
    return {
      applicable: false,
      problems: [],
      note: "no shot or no transaction",
    };
  const states = resolvedStates(legRecording(legDir));
  if (!states)
    return {
      applicable: true,
      problems: ["recording does not resolve"],
      note: "",
    };
  if (!statesEqual(states.get(last.seq), states.get(lastSeq)))
    return {
      applicable: false,
      problems: [],
      note: `the last shot (seq ${last.seq}) is not of the state shown at exit (seq ${lastSeq})`,
    };
  const shot = await decodePngRgba(
    join(legDir, "shots", `seq-${last.seq}.png`),
  );
  const comp = await decodePngRgba(screenshot);
  if (!shot || !comp)
    return {
      applicable: true,
      problems: ["unreadable shot or screenshot"],
      note: "",
    };
  if (shot.width !== comp.width || shot.height !== comp.height)
    return {
      applicable: true,
      problems: [
        `screenshot ${comp.width}x${comp.height} vs shot ${shot.width}x${shot.height}`,
      ],
      note: "",
    };
  for (let i = 3; i < shot.data.length; i += 4)
    if (shot.data[i] !== 255)
      return {
        applicable: false,
        problems: [],
        note: "the last shot is not opaque",
      };
  const d = diffRgba(shot.data, comp.data, shot.width, shot.height);
  return {
    applicable: true,
    problems:
      d.mismatched_pixels === 0
        ? []
        : [
            `${d.mismatched_pixels} px differ (max channel delta ${d.max_channel_delta})`,
          ],
    note: `${shot.width}x${shot.height} seq ${last.seq}`,
  };
}

/** One gate's `g7-<N>@web` group. The web legs must already be in `<gateOut>/web/`. */
export async function checkGateWeb(
  input: Gate7bInput,
): Promise<Gate7GroupResult & { classification: Gate7bClassification }> {
  const { def, sourceDir, gateOut } = input;
  const webRoot = join(gateOut, "web");
  const { specs, discovered } = webLegSpecs(sourceDir, webRoot);
  const checks: Gate7Check[] = [];

  // 2 and 3: the three views and the checker on each.
  const webMap = new Map(specs.map((s) => [s.leg, s.webDir]));
  const blankRoot = join(gateOut, "blank-legs");
  await rm(blankRoot, { recursive: true, force: true });
  const blankMap = new Map<string, string>();
  for (const s of specs) {
    const d = join(blankRoot, s.leg);
    await mkdir(d, { recursive: true });
    blankMap.set(s.leg, d);
  }
  // P-W1's classes per shot, and the banded legs (Q7's band, recorded "As built").
  const shotClasses: LegShotClasses[] = [];
  const bandedRoot = join(gateOut, "banded-legs");
  await rm(bandedRoot, { recursive: true, force: true });
  const bandedMap = new Map<string, string>();
  for (const s of specs) {
    const classes = await timeJudge(
      gateOut,
      "classifyLegShots",
      { leg: s.leg },
      () => classifyLegShots(s.leg, s.nativeDir, s.webDir),
    );
    shotClasses.push(...classes);
    const d = join(bandedRoot, s.leg);
    await buildBandedLeg(s.webDir, s.nativeDir, d, classes);
    bandedMap.set(s.leg, d);
  }
  const views = {
    native: join(gateOut, "native-view"),
    blank: join(gateOut, "blank-view"),
    web: join(gateOut, "web-view"),
    banded: join(gateOut, "banded-view"),
  };
  const traced = discovered
    .filter((d) => d.excluded === "native-only-trace")
    .map((d) => d.leg);
  await timeJudge(gateOut, "buildMirrorViews", { gate: def.gate }, async () => {
    await buildMirrorView(
      sourceDir,
      new Map(),
      views.native,
      def.viewGroups,
      traced,
    );
    await buildMirrorView(
      sourceDir,
      blankMap,
      views.blank,
      def.viewGroups,
      traced,
    );
    await buildMirrorView(sourceDir, webMap, views.web, def.viewGroups, traced);
    await buildMirrorView(
      sourceDir,
      bandedMap,
      views.banded,
      def.viewGroups,
      traced,
    );
  });
  const native = await runChecker(def, views.native);
  const blank = await runChecker(def, views.blank);
  const web = await runChecker(def, views.web);
  const banded = await runChecker(def, views.banded);
  const byId = (r: CheckerReport) =>
    new Map((r.checks ?? []).map((c) => [c.id, c]));
  const nById = byId(native);
  const bById = byId(blank);
  const wById = byId(web);
  const bandById = byId(banded);
  const ids = [...new Set([...nById.keys(), ...bById.keys()])];
  const webIds = ids.filter(
    (id) =>
      verdictKey(nById.get(id), views.native) !==
      verdictKey(bById.get(id), views.blank),
  );
  const sourceOnly = ids.filter((id) => !webIds.includes(id));
  const na = NOT_APPLICABLE_AT_WEB[def.gate] ?? {};
  const rawFailing: string[] = [];
  for (const id of webIds) {
    const n = nById.get(id);
    const w = wById.get(id);
    const band = bandById.get(id);
    if (w && !w.passed) rawFailing.push(id);
    if (na[id] !== undefined) {
      checks.push({
        id: `${id}@web`,
        criterion: n?.criterion ?? "gate's own check",
        passed: w?.passed === true,
        gating: false,
        detail: `not-applicable: ${na[id]}; web ${w?.passed ? "passes" : "fails"}: ${w?.detail ?? ""}`,
      });
      continue;
    }
    const notRun = band?.status === "not-run" && n?.status !== "not-run";
    const rawNote =
      w && !w.passed && band?.passed
        ? ` [raw web shots FAIL, passes only under the recorded readback/delta1 band: ${(w.detail ?? "").slice(0, 300)}]`
        : "";
    checks.push({
      id: `${id}@web`,
      criterion: n?.criterion ?? band?.criterion ?? "gate's own check",
      passed: band !== undefined && band.passed === true && !notRun,
      gating: true,
      detail:
        band === undefined
          ? "the checker did not report it on the web view"
          : `${band.detail ?? ""}${rawNote}${n && !n.passed ? ` (native also fails: ${n.detail ?? ""})` : ""}`,
    });
  }
  checks.push({
    id: "raw-web-checks@web",
    criterion:
      "Q7 P-W1 (report only): the gate's own checks on the RAW web shots (no band); every one listed here fails only on pixels, and pw1-classes@web says which class",
    passed: rawFailing.length === 0,
    gating: false,
    detail:
      rawFailing.length === 0
        ? `all ${webIds.length} web checks pass on the raw web shots`
        : `${webIds.length - rawFailing.length}/${webIds.length} pass raw; failing raw: ${rawFailing.join(", ")}`,
  });
  {
    const totals = { shots: 0, identical: 0, readback: 0, delta1: 0, other: 0 };
    const pxTotals = { readback: 0, delta1: 0, other: 0, approximate: 0 };
    const problems: string[] = [];
    const refusedOther: string[] = [];
    let otherMax = 0;
    // A leg whose web receiver typed a web-only refusal (`web-*` in applied.json `unsupported`)
    // differs from native by design; its `other` pixels are attributed to the refusal (and its own
    // leg-class and reference checks fail on them), never to the pixel band.
    // G8kwh: so does a delivery leg whose two receivers state different gpu_formats
    // (delivery-context-differs@web).
    const refusedLegs = new Set<string>();
    for (const sp of specs) {
      const w = await readJson<{ unsupported?: { reason?: string }[] }>(
        join(sp.webDir, "applied.json"),
      );
      if ((w?.unsupported ?? []).some((u) => u.reason?.startsWith("web-")))
        refusedLegs.add(sp.leg);
      const n = await readJson<unknown>(join(sp.nativeDir, "applied.json"));
      if (deliveryContextDiffers(n, w)) refusedLegs.add(sp.leg);
    }
    for (const s of shotClasses) {
      totals.shots++;
      if (!s.classes) {
        problems.push(`${s.leg}/${s.shot}: ${s.problem}`);
        continue;
      }
      const c = s.classes;
      pxTotals.approximate += s.approximate ?? 0;
      pxTotals.readback += c.readback;
      pxTotals.delta1 += c.delta1;
      pxTotals.other += c.other;
      if (c.other > 0 && refusedLegs.has(s.leg)) {
        totals.other++;
        refusedOther.push(`${s.leg}/${s.shot} ${c.other} px`);
      } else if (c.other > 0) {
        totals.other++;
        otherMax = Math.max(otherMax, c.other_max_delta);
        problems.push(
          `${s.leg}/${s.shot}: ${c.other} px unexplained (max delta ${c.other_max_delta})`,
        );
      } else if (c.delta1 > 0) totals.delta1++;
      else if (c.readback > 0) totals.readback++;
      else totals.identical++;
    }
    checks.push(
      mk(
        "pw1-classes@web",
        "Q7/G7b: every differing web pixel is explained: `readback` (one 10-bit value read back by glGetTexImage natively and by the GLES copy shader on the web) or `delta1` (at most one level per colour channel, alpha equal); no `other` pixel",
        problems,
        `${totals.shots} shots: ${totals.identical} identical, ${totals.readback} readback-only, ${totals.delta1} with delta1 px; pixels readback ${pxTotals.readback}, delta1 ${pxTotals.delta1}, other ${pxTotals.other}${pxTotals.approximate > 0 ? `, approximate ${pxTotals.approximate} (PM6a: g8pt's emitter regions)` : ""}${refusedOther.length > 0 ? ` (all on web-refused legs: ${refusedOther.length} shots, e.g. ${refusedOther.slice(0, 3).join(", ")})` : ""}`,
      ),
    );
  }

  // D21 source-run-valid: the native view passes every web check, every replayed leg is in its
  // expected class natively, and the source was made on this build.
  {
    const problems: string[] = [];
    for (const id of webIds) {
      const n = nById.get(id);
      if (!n?.passed && na[id] === undefined)
        problems.push(`native ${id} fails: ${(n?.detail ?? "").slice(0, 200)}`);
    }
    const src = await readJson<SourceProvenance>(
      join(sourceDir, "gate7-source.json"),
    );
    if (!src)
      problems.push(
        "source gate7-source.json missing (make it with run-gate7.sh --make-sources or gate7-tool.ts source-provenance)",
      );
    else problems.push(...sourceProvenanceProblems(src, input.current));
    checks.push(
      mk(
        `source-run-valid@web`,
        "D21: the source run passes every check the web legs answer (natively, on the same view), and was made from the same inputs (content key: template, capture library, calibration, receiver core and the source-shaping files; lib/source-key.ts)",
        problems,
        `source valid on ${webIds.length} web checks, same build`,
      ),
    );
  }

  // Per-leg gate 7 checks.
  const prov: string[] = [];
  const consoleBad: string[] = [];
  const missing: string[] = [];
  const appliedDiff: string[] = [];
  const webRefusals: string[] = [];
  const contextDiffers: string[] = [];
  const pw1 = { shots: 0, identical: 0, differing: [] as string[] };
  const startup: Record<string, unknown>[] = [];
  const compositorProblems: string[] = [];
  const compositorNotes: string[] = [];
  let compositorApplied = 0;
  for (const spec of specs) {
    const p = await readJson<LegProvenance>(
      join(spec.webDir, "provenance.json"),
    );
    const pp = legProvenanceProblems(p, ciAllowance);
    if (pp.length) prov.push(`${spec.leg}: ${pp.join(", ")}`);
    let consoleText = "";
    try {
      consoleText = readFileSync(join(spec.webDir, "console.jsonl"), "utf8");
    } catch {
      consoleBad.push(`${spec.leg}: console.jsonl missing`);
    }
    for (const line of consoleText.split("\n").filter(Boolean)) {
      const m = JSON.parse(line) as { type: string; text: string };
      if (m.type === "pageerror" || /SHADER ERROR|WebGL: /.test(m.text))
        consoleBad.push(`${spec.leg}: ${m.type}: ${m.text.slice(0, 160)}`);
    }
    const nativeFiles = filesUnder(spec.nativeDir).filter(
      (f) => !nativeOnly(f),
    );
    for (const f of nativeFiles)
      if (!existsSync(join(spec.webDir, f))) missing.push(`${spec.leg}/${f}`);
    const nApplied = await readJson<unknown>(
      join(spec.nativeDir, "applied.json"),
    );
    const wApplied = await readJson<unknown>(join(spec.webDir, "applied.json"));
    const leg = discovered.find((d) => d.leg === spec.leg);
    if (!nApplied || !wApplied) {
      if (nApplied || wApplied)
        appliedDiff.push(
          `${spec.leg}: applied.json missing on ${nApplied ? "web" : "native"}`,
        );
    } else {
      // Evidence paths quoted inside values (a failure detail naming a store file) are where,
      // not what: the native source and leg paths become the web's URL paths first.
      const nativeText = JSON.stringify(nApplied)
        .split(resolve(spec.nativeDir))
        .join(`/${relative(dirname(dirname(webRoot)), spec.webDir)}`)
        .split(resolve(sourceDir))
        .join(`/sources/${def.gate}`);
      const crossCore = appliedCore(nApplied) !== appliedCore(wApplied);
      const strip = (doc: unknown): unknown => {
        const n = normalizeApplied(doc) as Record<string, unknown>;
        // D11: a --headless native leg has a headless viewport block; a browser always renders.
        if (leg?.headless) delete n.viewport;
        // G7xw: a rust web leg against a gdscript native leg (an older source run since G7gd)
        // compares failure seq and reason.
        if (crossCore) dropCrossCoreDetail(n);
        dropMemoryCacheOccupancy(n);
        return n;
      };
      const diffs = jsonDiffPaths(
        strip(JSON.parse(nativeText)),
        strip(wApplied),
      );
      // A web-only typed refusal (reason `web-*`, e.g. rs_applier.gd's web-index-region-update)
      // changes applied.json by design: the leg is reported under web-refusals@web instead.
      const refusals = (
        ((
          wApplied as {
            unsupported?: {
              reason?: string;
              name?: string;
              seq?: number | null;
            }[];
          }
        ).unsupported ?? []) as {
          reason?: string;
          name?: string;
          seq?: number | null;
        }[]
      ).filter(
        (u) => typeof u.reason === "string" && u.reason.startsWith("web-"),
      );
      const context = deliveryContextDiffers(nApplied, wApplied);
      if (context)
        contextDiffers.push(
          `${spec.leg}: ${context}; applied.json differs at ${diffs.join(" | ") || "nothing else"}`,
        );
      else if (refusals.length > 0)
        webRefusals.push(
          `${spec.leg}: ${refusals.length} refused (${[...new Set(refusals.map((u) => `${u.name} ${u.reason}`))].join(", ")}, first seq ${refusals[0].seq}); applied.json differs at ${diffs.join(" | ") || "nothing else"}`,
        );
      else if (diffs.length > 0)
        appliedDiff.push(`${spec.leg}: ${diffs.join(" | ")}`);
    }
    for (const s of shotClasses.filter((x) => x.leg === spec.leg)) {
      pw1.shots++;
      if (!s.classes) pw1.differing.push(`${spec.leg}/${s.shot}: ${s.problem}`);
      else if (s.classes.identical === s.classes.pixels) pw1.identical++;
      else
        pw1.differing.push(
          `${spec.leg}/${s.shot}: ${s.classes.pixels - s.classes.identical} px (readback ${s.classes.readback}, delta1 ${s.classes.delta1}, other ${s.classes.other})`,
        );
    }
    if (spec.compositor) {
      const v = await compositorVerdict(spec.webDir);
      if (v.applicable) {
        compositorApplied++;
        for (const p of v.problems)
          compositorProblems.push(`${spec.leg}: ${p}`);
        if (v.problems.length === 0)
          compositorNotes.push(`${spec.leg} ${v.note}`);
      } else compositorNotes.push(`${spec.leg} not applicable: ${v.note}`);
    }
    const timings = await readJson<{
      wall_ms?: number;
      wasm_heap_bytes?: number | null;
    }>(join(spec.webDir, "timings.json"));
    startup.push({
      leg: spec.leg,
      wall_ms: timings?.wall_ms ?? null,
      wasm_heap_bytes: timings?.wasm_heap_bytes ?? null,
    });
  }
  checks.push(
    mk(
      "browser-provenance@web",
      provenanceCriterion("web", ciAllowance),
      prov,
      provenancePassDetail(specs.length, ciAllowance),
    ),
  );
  checks.push(
    mk(
      "console-clean@web",
      "Q6: no web leg logged a SHADER ERROR, a `WebGL: ` error or an uncaught page error",
      consoleBad,
      `${specs.length} legs clean`,
    ),
  );
  checks.push(
    mk(
      "evidence-complete@web",
      "Q8: every file a native receiver leg writes (applied.json, shots, state dumps, logs, exit code) exists for its web leg by the same name",
      missing,
      `${specs.length} legs complete`,
    ),
  );
  checks.push(
    mk(
      "applied-equals-native@web",
      "G7e/Q4: each web leg's applied.json equals its native leg's on every field except timings, evidence paths, process frames, `receiver`, `cache` (the web's HTTP cache) and `display_server`; for a --headless native leg, also `viewport` (D11)",
      appliedDiff,
      `${specs.length} legs equal native`,
    ),
  );
  checks.push({
    id: "delivery-context-differs@web",
    criterion:
      "G8kwh (report): /9 delivery legs whose native and web receivers state different gpu_formats (each its own context's families, D3); their applied.json and texture pixels differ from native by design, and gate 8's own web legs judge the web export's choices and pixels (delivery-select-web, delivery-pixels-web)",
    passed: contextDiffers.length === 0,
    gating: false,
    detail: contextDiffers.length === 0 ? "none" : contextDiffers.join("; "),
  });
  checks.push({
    id: "web-refusals@web",
    criterion:
      "Q4/G7b (report): legs where the web receiver typed a web-only refusal (reason `web-*`) instead of making an engine call that fails on WebGL 2; their applied.json differs from native by design and their own leg classes say what that cost",
    passed: webRefusals.length === 0,
    gating: false,
    detail: webRefusals.length === 0 ? "none" : webRefusals.join("; "),
  });
  checks.push(
    mk(
      "compositor-equals-readback@web",
      "Q7: on the gate's honest full and HD legs, the CDP screenshot of the canvas equals the receiver's own readback of the same opaque frame, channel 0",
      compositorApplied === 0 ? ["no leg was applicable"] : compositorProblems,
      `${compositorApplied} legs exact (${compositorNotes.join("; ")})`,
    ),
  );
  checks.push(
    mk(
      "pw1-web-equals-native@web",
      "Q7 P-W1 (report only): every web shot equals its native shot byte for byte",
      pw1.differing,
      `${pw1.identical}/${pw1.shots} shots identical`,
      false,
    ),
  );
  // Q7: a band needs a same-build W repeat that is identical. Every leg with a non-identical shot
  // was replayed a second time (gate7-tool.ts web-legs --repeat-differing) into web-repeat/.
  {
    const differingLegs = [
      ...new Set(
        shotClasses
          .filter((s) => !s.classes || s.classes.identical !== s.classes.pixels)
          .map((s) => s.leg),
      ),
    ];
    const problems: string[] = [];
    let compared = 0;
    for (const leg of differingLegs) {
      const first = join(webRoot, leg);
      const again = join(gateOut, "web-repeat", leg);
      if (!existsSync(join(again, "shots"))) {
        problems.push(`${leg}: no repeat`);
        continue;
      }
      for (const f of filesUnder(join(first, "shots"))) {
        compared++;
        const a = await decodePngRgba(join(first, "shots", f));
        const b = await decodePngRgba(join(again, "shots", f));
        if (
          !a ||
          !b ||
          a.width !== b.width ||
          diffRgba(a.data, b.data, a.width, a.height).mismatched_pixels > 0
        )
          problems.push(`${leg}/shots/${f} differs between the two web runs`);
      }
    }
    checks.push(
      mk(
        "web-repeat-identical@web",
        "Q7: every web leg whose shots differ from native was replayed again on the same build, and every shot of the repeat is byte-identical to the first run",
        problems,
        differingLegs.length === 0
          ? "no web shot differs from native, no repeat needed"
          : `${differingLegs.length} legs repeated, ${compared} shots identical`,
      ),
    );
  }
  // WRP: the wait probes of the probed legs this source has (webProbeSpecs).
  checks.push(
    ...(await waitProbeChecks(
      specs
        .filter((s) => WAIT_PROBE_LEGS.includes(s.leg))
        .map((s) => {
          const [wait, sabotage] = waitProbeIds(s.leg);
          return {
            leg: s.leg,
            webDir: s.webDir,
            waitDir: join(gateOut, "web-probe", wait.leg),
            sabotageDir: join(gateOut, "web-probe", sabotage.leg),
          };
        }),
    )),
  );
  const excluded = discovered.filter((d) => d.excluded !== null);
  checks.push({
    id: "legs-not-replayed@web",
    criterion:
      "D11/Q8 (report): file receiver legs of the source that the web does not replay, each typed",
    passed: true,
    gating: false,
    detail:
      excluded.length === 0
        ? "none"
        : excluded.map((d) => `${d.leg}: ${d.excluded}`).join("; "),
  });

  // SWO: the CI lavapipe particle flake (lib/gate7-web-flakes.ts), typed on its evidence only.
  let typedChecks: Gate7Check[] = checks;
  const allowance = ciRendererAllowance();
  if (def.gate === "gate8" && allowance) {
    const expected = await readJson<{
      pixels?: Parameters<typeof particleCells>[0];
    }>(
      join(
        REPO_ROOT,
        "experiments",
        "render-stream",
        "fixtures",
        "gate8-mm",
        "expected.json",
      ),
    );
    const cells = particleCells(expected?.pixels ?? {});
    const ev = await particleFlakeEvidence(
      webRoot,
      join(gateOut, "web-repeat"),
      Object.values(cells),
    );
    typedChecks = typeLavapipeParticleFlake(
      checks,
      ev,
      allowance,
      Object.keys(cells),
    );
  }

  const classification: Gate7bClassification = {
    schema: "render-stream-gate7b-classification/1",
    gate: def.gate,
    view_groups: [...def.viewGroups],
    legs: discovered.map((d) => ({
      leg: d.leg,
      replayed: d.excluded === null,
      excluded: d.excluded,
      detail: d.excludedDetail,
      headless: d.headless,
      resolution: d.resolution,
      sabotage: d.sabotage,
    })),
    web_checks: webIds,
    source_only_checks: sourceOnly,
    raw_failing_web_checks: rawFailing,
    shots: shotClasses,
  };
  await writeFile(
    join(gateOut, "classification.json"),
    `${JSON.stringify(classification, null, 2)}\n`,
  );
  return {
    group: def.group,
    kind: "web",
    passed: typedChecks.every((c) => c.passed || !c.gating),
    checks: typedChecks,
    pw1,
    startup,
    classification,
  };
}

/** Relative helper for the CLI's log lines. */
export function relToRepo(path: string): string {
  return relative(REPO_ROOT, path);
}

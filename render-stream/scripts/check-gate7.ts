#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Write the shared core and native receiver checks to result.json.

// GRT4b: node:crypto behind the decoders' hash seam (lib/node-hash.ts), before anything decodes.
import "./lib/node-hash";
import { spawnSync } from "node:child_process";
import { existsSync, statSync } from "node:fs";
import { readFile } from "node:fs/promises";
import { dirname, isAbsolute, join, relative, resolve, sep } from "node:path";
import { fileURLToPath } from "node:url";
import {
  currentBuildProvenance,
  type SourceProvenance,
  sourceProvenanceProblems,
} from "./lib/gate7-adapters";
import { timeJudge } from "./lib/gate7-judge-timing";
import {
  type BenchTableRow,
  type Gate7Check,
  runGate7BenchChecks,
  runGate7DevChecks,
} from "./lib/gate7d-checks";
import { checkG7pKind, type G7pKindResult } from "./lib/gate7p-checks";
import { checkG7rKind, type G7rKindResult } from "./lib/gate7r-checks";
import { PINNED_LINUX_TEMPLATE } from "./lib/source-key";

const HERE = dirname(fileURLToPath(import.meta.url));
const ROOT = resolve(HERE, "..", "..");
const SOURCE_GROUPS = [
  "g7-0",
  "g7-1",
  "g7-2",
  "g7-3",
  "g7-4",
  "g7-5",
  "g7-55",
  "g7-6",
  "g7-8",
] as const;

/** Native source, replay, live and manifest checks. */
export const ALL_GROUPS = [
  ...SOURCE_GROUPS,
  "g7-r",
  "g7-dev",
  "g7-bench",
  "g7-p",
  "g7-z",
] as const;
export const LANDED_GROUPS: readonly string[] = [
  ...SOURCE_GROUPS,
  "g7-r",
  "g7-dev",
  "g7-bench",
  "g7-p",
  "g7-z",
];
export interface Gate7Report {
  schema: "render-stream-gate7-report/1";
  generated_at: string;
  gate_passed: boolean;
  groups: { requested: string[]; landed: string[]; not_run: string[] };
  /** G7d: the run's environment (run-gate7.sh run.json). */
  env: { env: string; device: string | null; receiver: string | null } | null;
  /** G7d: each landed group's checks. */
  group_checks: Record<string, Gate7Check[]>;
  /** G7d: the bench's per-receiver, per-input, per-phase table (g7-bench). */
  bench_table: BenchTableRow[];
  results: (G7rKindResult | G7pKindResult)[];
}

interface Args {
  out: string;
  legs: string[];
  sources: Record<string, string>;
  extension: string;
  calibration: string | undefined;
  /** Restrict to the named receiver kind. */
  receiver: string | undefined;
  /** Judge the native live runs. */
  live: boolean;
  /** G7p: the credit windows the matrix ran (`--g7p-windows 1,2`). */
  g7pWindows: (1 | 2)[];
  /** G7z: the evidence root the quoted runs are relative to (`--evidence-root`). */
  evidenceRoot: string | undefined;
  /** G7p: report ids the run declares it ran (`--g7p-scenarios a,b`); unset: the full matrix. */
  g7pScenarios: string[] | undefined;
}

function parseArgs(argv: string[]): Args {
  let out: string | undefined;
  let legsArg = "";
  const sources: Record<string, string> = {};
  let g7pWindows: (1 | 2)[] = [1, 2];
  let g7pScenarios: string[] | undefined;
  let evidenceRoot: string | undefined;
  let receiver: string | undefined;
  let live = false;
  let extension = join(
    ROOT,
    "render-stream/capture/build/render_stream_capture.gdextension",
  );
  let calibration: string | undefined;
  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === "--out") {
      out = argv[++i];
    } else if (argv[i] === "--legs") {
      legsArg = argv[++i] ?? "";
    } else if (argv[i] === "--source") {
      for (const pair of (argv[++i] ?? "").split(",").filter(Boolean)) {
        const eq = pair.indexOf("=");
        if (eq > 0) sources[pair.slice(0, eq)] = resolve(pair.slice(eq + 1));
      }
    } else if (argv[i] === "--extension") {
      extension = resolve(argv[++i]);
    } else if (argv[i] === "--calibration") {
      calibration = resolve(argv[++i]);
    } else if (argv[i] === "--receiver") {
      receiver = argv[++i] || undefined;
      if (receiver !== "native")
        throw new Error("check-gate7: --receiver must be native");
    } else if (argv[i] === "--live") {
      live = true;
    } else if (argv[i] === "--evidence-root") {
      evidenceRoot = resolve(argv[++i] ?? "");
    } else if (argv[i] === "--g7p-scenarios") {
      g7pScenarios = (argv[++i] ?? "").split(",").filter(Boolean);
    } else if (argv[i] === "--g7p-windows") {
      g7pWindows = (argv[++i] ?? "")
        .split(",")
        .filter(Boolean)
        .map((w) => (w === "2" ? 2 : 1));
    }
  }
  if (!out) throw new Error("check-gate7: --out <evidence dir> is required");
  const legs = legsArg
    .split(",")
    .map((s) => s.trim())
    .filter(Boolean);
  return {
    out: resolve(out),
    legs,
    sources,
    extension,
    calibration,
    receiver,
    live,
    g7pWindows,
    g7pScenarios,
    evidenceRoot,
  };
}

async function readJsonOrUndefined<T>(path: string): Promise<T | undefined> {
  try {
    return JSON.parse(await readFile(path, "utf8")) as T;
  } catch {
    return undefined;
  }
}

/** The gate's own checker (D21: judged by its own code, never a fork). */
async function main(): Promise<void> {
  const args = parseArgs(process.argv.slice(2));
  process.env.RS_JUDGE_OUT = args.out;
  process.env.RS_JUDGE_GROUP = args.legs.join(",");
  process.env.RS_JUDGE_VIEW = args.out;
  await timeJudge(args.out, "judge", {}, () => judge(args));
}

async function checkCoreLog(
  id: string,
  path: string,
  passed: RegExp,
): Promise<Gate7Check> {
  const [log, exit] = await Promise.all([
    readFile(path, "utf8").catch(() => undefined),
    readFile(`${path}.exit`, "utf8").catch(() => undefined),
  ]);
  const summary = log?.split("\n").find((line) => passed.test(line));
  if (exit?.trim() === "0" && summary) return { id, ok: true, detail: summary };
  return {
    id,
    ok: false,
    detail: `${path}: ${log === undefined ? "log missing" : `exit ${exit?.trim() ?? "unknown"}; ${summary ?? "passing summary missing"}`}`,
  };
}

async function checkSourceRun(
  gate: string,
  source: string | undefined,
  provenance: SourceProvenance | undefined,
  recordings: { source: string; recording: string }[],
  inputsDir: string,
): Promise<Gate7Check> {
  const id = "source-run-valid";
  if (!source)
    return { id, ok: false, detail: `missing --source ${gate}=<run dir>` };
  const problems: string[] = [];
  const [result, recordedBuild] = await Promise.all([
    readJsonOrUndefined<{ gate_passed?: boolean }>(join(source, "result.json")),
    readJsonOrUndefined<SourceProvenance & { runner_exit?: number }>(
      join(source, "gate7-source.json"),
    ),
  ]);
  const runnerExit = recordedBuild?.runner_exit;
  if (result?.gate_passed === false) {
    const tier = spawnSync(
      "python3",
      [
        join(HERE, "lib/tier-verdict.py"),
        "--run",
        source,
        "--runner-rc",
        String(runnerExit ?? 1),
      ],
      { encoding: "utf8" },
    );
    const verdict =
      tier.status === 0
        ? (JSON.parse(tier.stdout) as {
            unavailable: string[];
            known_flakes: string[];
          })
        : undefined;
    if (!verdict || verdict.unavailable.length || verdict.known_flakes.length)
      problems.push(
        `source result.json gate_passed=false: ${tier.stdout?.trim() || tier.stderr?.trim() || "no tier verdict"}`,
      );
  } else if (
    result?.gate_passed !== true ||
    (runnerExit !== undefined && runnerExit !== 0)
  ) {
    problems.push(
      `source result.json gate_passed=${result?.gate_passed ?? "missing"} (runner exit ${runnerExit ?? "unknown"})`,
    );
  }
  if (!recordedBuild || !provenance)
    problems.push("missing source or current build provenance");
  else problems.push(...sourceProvenanceProblems(recordedBuild, provenance));

  const count = recordings.filter((entry) => {
    if (entry.source !== `${gate} source run`) return false;
    const path = resolve(inputsDir, entry.recording);
    const rel = relative(source, path);
    return (
      rel &&
      rel !== ".." &&
      !rel.startsWith(`..${sep}`) &&
      !isAbsolute(rel) &&
      statSync(path, { throwIfNoEntry: false })?.isFile()
    );
  }).length;
  if (count === 0)
    problems.push(
      "no recordings for this source in rs-core/source-inputs.json",
    );
  return {
    id,
    ok: problems.length === 0,
    detail: problems.length
      ? problems.join(" | ")
      : `${count} recording(s), current provenance, ${result?.gate_passed ? "passing" : "tier-excused"} source result`,
  };
}

async function judge(args: ReturnType<typeof parseArgs>): Promise<void> {
  const { out, legs, sources, receiver, live } = args;

  for (const g of legs) {
    if (!(ALL_GROUPS as readonly string[]).includes(g)) {
      throw new Error(
        `check-gate7: unknown leg group: ${g} (known: ${ALL_GROUPS.join(", ")})`,
      );
    }
    if (!LANDED_GROUPS.includes(g)) {
      throw new Error(
        `check-gate7: leg group ${g} has not landed yet (landed: ${LANDED_GROUPS.length === 0 ? "none" : LANDED_GROUPS.join(", ")}) -- see protocol/gate7-design.md "Increments"`,
      );
    }
  }

  const notRun = ALL_GROUPS.filter((g) => !legs.includes(g));
  const env = await readJsonOrUndefined<{
    env: string;
    device: string | null;
    receiver: string | null;
  }>(join(out, "run.json"));
  const device = env?.env === "device" ? env.device : null;
  const groupChecks: Record<string, Gate7Check[]> = {};
  const sourceGroups = SOURCE_GROUPS.filter((group) => legs.includes(group));
  const core = join(out, "rs-core");
  if (sourceGroups.length) {
    const inputs = await readJsonOrUndefined<{
      inputs: { source: string; recording: string }[];
    }>(join(core, "source-inputs.json"));
    const provenance = Object.keys(sources).length
      ? currentBuildProvenance(
          ROOT,
          args.extension,
          PINNED_LINUX_TEMPLATE,
          args.calibration,
        )
      : undefined;
    for (const group of sourceGroups) {
      const gate = `gate${group.slice(3)}`;
      groupChecks[group] = [
        await checkSourceRun(
          gate,
          sources[gate],
          provenance,
          inputs?.inputs ?? [],
          core,
        ),
      ];
    }
  }
  if (!live && sourceGroups.length && Object.keys(sources).length > 0) {
    groupChecks["rs-core"] = await Promise.all([
      checkCoreLog(
        "goldens-native",
        join(core, "goldens-native.log"),
        /rs-core-check goldens: all checks passed/,
      ),
      checkCoreLog(
        "goldens-wasm",
        join(core, "goldens-wasm.log"),
        /self-test-rs-core-wasm: ([1-9]\d*)\/\1 checks pass/,
      ),
      checkCoreLog(
        "rs-core-differential",
        join(core, "self-test-rs-core.log"),
        /self-test-rs-core: all checks passed/,
      ),
    ]);
    if (sources.gate1 && legs.includes("g7-1"))
      groupChecks["rs-core"].push(
        await checkCoreLog(
          "ordering-model",
          join(out, "gate1", "ordering-model.log"),
          /ordering-model: ran \d+ steps .*: 0 mismatching/,
        ),
      );
  }
  let benchTable: BenchTableRow[] = [];
  // G7d's native pacing recording and pixel checks.
  if (legs.includes("g7-dev") && !live)
    groupChecks["g7-dev"] = await runGate7DevChecks(out);
  // G7z: Q11's seven manifest checks per receiver kind (lib/gate7z-checks.ts), against the runs
  // lib/feature-evidence-7.ts quotes under `--evidence-root` (default: the main checkout's
  // artifacts/render-stream/gate7). Pure: no leg runs.
  if (legs.includes("g7-z")) {
    const { runGate7z, runGate7zSessions, defaultEvidenceRoot } = await import(
      "./lib/gate7z-checks"
    );
    const { buildManifest2, manifest7Path, serializeManifest2 } = await import(
      "./make-features"
    );
    const inp = {
      root: args.evidenceRoot ?? defaultEvidenceRoot(),
      manifestPath: manifest7Path,
      regenerate: (k: Parameters<typeof manifest7Path>[0]) =>
        serializeManifest2(buildManifest2(k)),
    };
    const z = runGate7z(inp);
    await runGate7zSessions(inp, z);
    groupChecks["g7-z"] = z;
  }
  if (legs.includes("g7-bench")) {
    const bench = await runGate7BenchChecks(out, device, env?.receiver ?? null);
    groupChecks["g7-bench"] = bench.checks;
    benchTable = bench.table;
  }
  const results: Gate7Report["results"] = [];
  if (live) {
    // G7r: one result per receiver kind that ran (run-gate7.sh --live --legs g7-r).
    if (legs.includes("g7-r")) {
      for (const kind of ["native"] as const) {
        if (receiver && receiver !== kind) continue;
        const runDir = join(out, "gate6", `rates-${kind}`);
        if (!existsSync(runDir)) {
          if (receiver === kind)
            throw new Error(`check-gate7: --live g7-r@${kind}: no ${runDir}`);
          continue;
        }
        console.log(`check-gate7: judging g7-r @${kind} (${runDir})`);
        results.push(await checkG7rKind(out, kind));
      }
      if (!results.some((r) => r.group === "g7-r"))
        throw new Error(
          "check-gate7: --live g7-r: no <out>/gate6/rates-<kind>/",
        );
    }
    // G7p: one render-stream-report/2 and one result per receiver kind that ran
    // (run-gate7.sh --live --legs g7-p).
    if (legs.includes("g7-p")) {
      for (const kind of ["native"] as const) {
        if (receiver && receiver !== kind) continue;
        const ran = args.g7pWindows.some((w) =>
          existsSync(join(out, "gate6", `matrix-${kind}-w${w}`)),
        );
        if (!ran) {
          if (receiver === kind)
            throw new Error(
              `check-gate7: --live g7-p@${kind}: no <out>/gate6/matrix-${kind}-w<N>/`,
            );
          continue;
        }
        console.log(`check-gate7: judging g7-p @${kind}`);
        results.push(
          await checkG7pKind(out, kind, {
            windows: args.g7pWindows,
            declared: args.g7pScenarios,
          }),
        );
      }
      if (!results.some((r) => r.group === "g7-p"))
        throw new Error(
          "check-gate7: --live g7-p: no <out>/gate6/matrix-<kind>-w<N>/",
        );
    }
  }
  // `gate_passed` here means "every group this run requested passed": gate 7 as a whole needs every
  // increment (D23, "Gate 7 passes when…"), which the summary (G7z) judges, not this run.
  const groupsOk = Object.values(groupChecks).every((list) =>
    list.every((c) => c.ok),
  );
  const gatePassed = groupsOk && results.every((r) => r.passed);

  const report: Gate7Report = {
    schema: "render-stream-gate7-report/1",
    generated_at: new Date().toISOString(),
    gate_passed: gatePassed,
    groups: {
      requested: legs,
      landed: [...LANDED_GROUPS],
      not_run: [...notRun],
    },
    env: env ?? null,
    group_checks: groupChecks,
    bench_table: benchTable,
    results,
  };

  await import("node:fs/promises").then(({ writeFile, mkdir }) =>
    mkdir(out, { recursive: true }).then(() =>
      writeFile(join(out, "result.json"), JSON.stringify(report, null, 2)),
    ),
  );

  console.log(`check-gate7: wrote ${join(out, "result.json")}`);
  for (const [group, list] of Object.entries(groupChecks))
    for (const c of list)
      console.log(`${c.ok ? "PASS" : "FAIL"}  ${group}  ${c.id}  ${c.detail}`);
  for (const r of results) {
    for (const c of r.checks) {
      const status = (c as { status?: string }).status;
      const evidence = (c as { evidence?: string }).evidence;
      const tag = c.passed
        ? "PASS"
        : status === "unavailable"
          ? "UNAV"
          : status === "known-flake"
            ? "FLAKE"
            : c.gating
              ? "FAIL"
              : "NOTE";
      console.log(
        `${tag}  ${r.group}  ${c.id}${evidence ? `  [${evidence}]` : ""}  ${c.detail}`,
      );
    }
    if ("phase" in r)
      for (const p of r.phase)
        console.log(
          `phase  g7-r@${r.kind}  ${p.variant} r${p.run}  published ${p.published?.toFixed(2)}/s  credit RTT mean ${p.credit_rtt_mean_frames?.toFixed(2)} frames  hold p50/p95 ${p.hold_p50_us}/${p.hold_p95_us} us  ${p.class}`,
        );
  }
  const ms = (x: number | undefined) =>
    x === undefined ? "-" : (x / 1000).toFixed(3);
  for (const row of benchTable)
    console.log(
      `bench  ${row.leg}  ${Object.entries(row.phases)
        .map(([k, v]) => `${k} ${ms(v.p50_us)}/${ms(v.p95_us)}`)
        .join("  ")}  (ms p50/p95)  ${row.verdict ?? ""}`,
    );
  const total = Object.values(groupChecks).reduce((n, l) => n + l.length, 0);
  const passed = Object.values(groupChecks).reduce(
    (n, l) => n + l.filter((c) => c.ok).length,
    0,
  );
  console.log(
    `check-gate7: ${ALL_GROUPS.length} leg groups (${LANDED_GROUPS.length} landed), ${legs.length} requested; group checks ${passed}/${total}`,
  );
  console.log(
    `check-gate7: gate_passed=${gatePassed} (the requested groups; gate 7 overall needs every increment)`,
  );

  if (!gatePassed) process.exitCode = 1;
}

main().catch((err) => {
  console.error(err);
  process.exitCode = 1;
});

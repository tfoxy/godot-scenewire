// Build and check the native receiver rate matrix and report.

import { existsSync } from "node:fs";
import { mkdir, writeFile } from "node:fs/promises";
import { join } from "node:path";

import { buildReport2 } from "../report-gate7";
import { readJson } from "./gate-minus1-checks";
import {
  dist,
  exactDist,
  finalLatestState,
  type G6cLeg,
  type G6cLegEvidence,
  gamescopeVersion,
  gitInfo,
  loadG6cLeg,
  measureLeg,
  type ProvenanceInput,
  repeatOf,
} from "./gate6c-checks";
import { G6P_SCENARIOS, type G6pScenario } from "./gate6p-checks";
import { type Gate7Check, mk } from "./gate7-adapters";
import {
  type ReceiverKind,
  type RenderStreamReport,
  type ReportDist,
  type ReportEnv,
  type ReportRepeat,
  type ReportScenario,
  validate,
} from "./render-stream-report";

export type G7pKind = "native";
export const G7P_KINDS: readonly G7pKind[] = ["native"];
export const G7P_REPEATS = 5;
export const G7P_COV_NAMED = 0.1;

export const RECEIVER_KIND: Record<G7pKind, ReceiverKind> = {
  native: "native",
};

/** The device rows a browser kind must carry or name: Q12's `pace`, `scene`, `hd`, windows 1 and 2. */
export interface G7pScenario {
  /** the report's scenario id (`-w2` suffix at credit window 2) */
  id: string;
  /** the scenario's directory name under the run (G6p's id) */
  dir_id: string;
  window: 1 | 2;
  base: G6pScenario;
}

const COMMON = [
  "scene-rate-15",
  "scene-rate-30",
  "scene-rate-60",
  "scene-rate-uncapped-host60",
  "scene-rate-60-cold",
];
/** Native scenarios at each credit window, in runner order. */
export function g7pScenarios(
  _kind: G7pKind,
  windows: readonly (1 | 2)[] = [1, 2],
): G7pScenario[] {
  const out: G7pScenario[] = [];
  for (const window of windows) {
    const ids = window === 2 ? ["scene-rate-60"] : COMMON;
    for (const dir_id of ids) {
      const g6p = G6P_SCENARIOS.find((s) => s.id === dir_id);
      if (!g6p) throw new Error(`gate7p: no G6P_SCENARIOS entry ${dir_id}`);
      out.push({
        id: window === 2 ? `${dir_id}-w2` : dir_id,
        dir_id,
        window,
        base: {
          ...g6p,
          receivers: g6p.receivers.length
            ? [{ dir: "receiver", max_fps: 60 }]
            : [],
        },
      });
    }
  }
  return out;
}

export function matrixDir(out: string, kind: G7pKind, window: 1 | 2): string {
  return join(out, "gate6", `matrix-${kind}-w${window}`, "matrix");
}

function toLeg(s: G7pScenario, label: string): G6cLeg {
  return {
    leg: label,
    kind: "rate",
    fixture: s.base.fixture,
    variant: "animate",
    target_fps: s.base.target_fps,
    host_max_fps: s.base.host_max_fps,
    receivers: s.base.receivers,
    transport: s.base.transport,
    connections: s.base.receivers.length,
    hook_log: s.base.hook_log,
    delivery: "http",
    expected_class: "success",
  };
}

// ---------------------------------------------------------------------------------------------
// Q12's stages
// ---------------------------------------------------------------------------------------------

/** A receiver's perf.json histogram in either shape: the native receiver writes log-linear
 * buckets (G6c's `dist`), GSW writes a summary with `p50` and `p95` only. A summary has no p99, so
 * the p99 of a summary-form dist is its p95, and its `source` says so; no zero is ever reported for
 * a percentile the receiver did not record. */
interface SummaryHist {
  count?: number;
  min?: number;
  max?: number;
  mean?: number;
  p50?: number;
  p95?: number;
  buckets?: [number, number][];
}

export function histDist(
  h: SummaryHist | undefined,
  unit: string,
  source: string,
  opts: { unavailable?: string; notApplicable?: string } = {},
): ReportDist {
  if (opts.unavailable || !h?.count || h.buckets || typeof h.p50 !== "number")
    return dist(h as never, unit, source, opts);
  const p95 = typeof h.p95 === "number" ? h.p95 : h.p50;
  return {
    status: "measured",
    unit,
    count: h.count,
    min: h.min ?? h.p50,
    p50: h.p50,
    p95,
    p99: p95,
    max: h.max ?? p95,
    mean: h.mean ?? h.p50,
    source: `${source} (summary p50/p95 only; p99 is reported as p95)`,
  };
}

function unavailableDist(unit: string, why: string): ReportDist {
  void why;
  return dist(undefined, unit, "", { unavailable: why });
}

/** Record native receiver hold time and the availability of report stages. */
export function addV2Stages(
  repeat: ReportRepeat,
  ev: G6cLegEvidence,
  _kind: G7pKind,
): ReportRepeat {
  const r0 = ev.receivers[0];
  const h = r0?.perf?.histograms as Record<string, never> | undefined;
  const perf = r0 ? `${r0.dir.slice(ev.dir.length + 1)}/perf.json` : "";
  const holds = (r0?.applied?.transactions ?? [])
    .filter(
      (t) =>
        typeof t.submitted_us === "number" && typeof t.received_us === "number",
    )
    .map((t) => (t.submitted_us ?? 0) - (t.received_us ?? 0));
  repeat.stages.recv_raf_interval_us = unavailableDist(
    "us",
    "native: no rAF; recv_frame_interval_us is its frame interval",
  );
  repeat.stages.recv_raf_after_submit_us = unavailableDist(
    "us",
    "native: no rAF",
  );
  repeat.stages.recv_gpu_complete_us = unavailableDist(
    "us",
    "native: no GPU completion fence measured",
  );
  repeat.stages.recv_hold_us = exactDist(
    holds,
    "us",
    r0 ? `${r0.dir.slice(ev.dir.length + 1)}/applied.json` : "",
  );
  repeat.stages.recv_preflight_us = unavailableDist(
    "us",
    "per-fetch preflight cost is read from the proxy's stats (constrained scenario), not per repeat",
  );
  // Preserve percentiles from any summary-form histogram.
  const st = repeat.stages as unknown as Record<string, ReportDist>;
  for (const [out, src] of [
    ["recv_decode_us", "decode_us"],
    ["recv_apply_us", "apply_us"],
    ["recv_fetch_us", "fetch_us"],
    ["recv_frame_interval_us", "frame_interval_us"],
  ] as const) {
    const hh = h?.[src] as SummaryHist | undefined;
    if (hh?.count && !hh.buckets && typeof hh.p50 === "number")
      st[out] = histDist(hh, "us", perf);
  }
  repeat.startup = null;
  return repeat;
}

// ---------------------------------------------------------------------------------------------
// Report set
// ---------------------------------------------------------------------------------------------

function buildMeta(
  kind: G7pKind,
  s: G7pScenario,
  scenarioDir: string,
): Omit<ReportScenario, "repeats" | "aggregate"> {
  const b = s.base;
  const hd = b.fixture === "gate6-hd";
  const logical: [number, number] = hd ? [1920, 1080] : [640, 360];
  const presentation: [number, number] =
    b.presentation === "half" ? [960, 540] : logical;
  return {
    id: s.id,
    fixture: b.fixture,
    variant: "animate",
    arm: "streaming",
    resolution: { logical, presentation },
    profile: {
      rendering_method: "gl_compatibility",
      msaa_2d: 0,
      hdr_2d: false,
      stretch: hd
        ? { mode: "canvas_items", aspect: "keep", scale_mode: "fractional" }
        : { mode: "disabled", aspect: "ignore", scale_mode: "fractional" },
      font_oversampling: presentation[0] / logical[0],
    },
    config: {
      target_fps: b.target_fps,
      host_max_fps: b.host_max_fps,
      receiver_max_fps: b.receivers[0]?.max_fps ?? 0,
      credit_stage: "submitted",
      transport: b.transport,
      cache: b.cache === "cold" ? "cold" : "warm",
      delivery: "http",
      connections: b.receivers.length,
      time: "realtime",
      receiver_kind: RECEIVER_KIND[kind],
      credit_window: s.window,
      late_poll: false,
      fetch_concurrency: 1,
    },
    warmup: { run_dir: join(scenarioDir, "warmup"), discarded: true },
  };
}

async function buildProvenance(
  out: string,
  kind: G7pKind,
  firstRun: string,
  scenarios: G7pScenario[],
): Promise<Record<string, unknown>> {
  const matrix = join(firstRun, "matrix");
  const input = await readJson<ProvenanceInput>(
    join(matrix, "provenance-input.json"),
  );
  const calibration = input?.calibration
    ? await readJson<{
        engine?: { version_string?: string };
        slots?: Record<string, number>;
        calibrator?: { version?: string };
      }>(input.calibration)
    : undefined;
  const first = scenarios[0];
  const rdir = join(matrix, first.dir_id, "1", "receiver");
  const perf = await readJson<{
    rendering_method?: string;
    adapter?: { vendor?: string; name?: string; api_version?: string };
  }>(join(rdir, "perf.json"));
  const receiver = {
    engine_sha256: input?.receiver_engine_sha256 ?? "unknown",
    editor_sha256: input?.receiver_editor_sha256 ?? "unknown",
    project_sha256: input?.receiver_project_sha256 ?? "unknown",
    rendering_method: perf?.rendering_method ?? "gl_compatibility",
    adapter: {
      vendor: perf?.adapter?.vendor ?? "",
      name: perf?.adapter?.name ?? "",
      api_version: perf?.adapter?.api_version ?? "",
    },
    kind: RECEIVER_KIND[kind],
    browser: null,
    bundle: null,
  };
  const desktop: ReportEnv = {
    kind: "desktop",
    device_id: null,
    device: null,
    panel: null,
  };
  return {
    engine: {
      version_string:
        calibration?.engine?.version_string ?? "Godot Engine v4.5.1.stable",
      sha256: input?.engine_sha256 ?? "unknown",
      template: "linux_release",
    },
    capture: {
      library_sha256: input?.library_sha256 ?? "unknown",
      calibrator_version: Number(calibration?.calibrator?.version ?? 0),
      hooks_planned: Object.keys(calibration?.slots ?? {}).length,
    },
    receiver,
    protocol: "render-stream/24",
    display: {
      compositor: "gamescope",
      version: gamescopeVersion(),
      sizes: input?.gamescope_sizes ?? [
        [640, 360],
        [1920, 1080],
        [960, 540],
      ],
    },
    timing: {
      host_clock: "steady_clock",
      receiver_clock: "Time.get_ticks_usec",
      rates_clock: "host",
      screenshots: "outside-measured-window",
      hook_log: "off",
    },
    env: desktop,
    _out: out,
  };
}

// ---------------------------------------------------------------------------------------------
// The group
// ---------------------------------------------------------------------------------------------

export interface G7pKindResult {
  group: "g7-p";
  kind: G7pKind;
  live: true;
  passed: boolean;
  run_dir: string;
  checks: Gate7Check[];
  report_path: string | null;
  scenario_summary: Record<string, string>;
}

export interface G7pOptions {
  windows?: readonly (1 | 2)[];
  /** The report ids the run declares it ran (`--g7p-scenarios`); unset: the kind's whole matrix.
   * `report-complete` judges the declared list and names the scenarios of the full matrix it leaves
   * out, so a reduced run says so in its own verdict. */
  declared?: readonly string[];
  /** G7v run directories holding g7v-summary.json (the g31's rows, and the desktop control run) */
}

const fmt = (v: number | null | undefined, d = 1): string =>
  v === null || v === undefined ? "?" : v.toFixed(d);

export function covFindings(scenarios: readonly ReportScenario[]): {
  named: string[];
  broken: string[];
} {
  const named: string[] = [];
  const broken: string[] = [];
  for (const rs of scenarios) {
    if (!rs.aggregate) {
      broken.push(`${rs.id}: no aggregate block`);
      continue;
    }
    for (const [path, entry] of Object.entries(rs.aggregate))
      if (entry.cov > G7P_COV_NAMED)
        named.push(`${rs.id} ${path}: CoV ${(entry.cov * 100).toFixed(1)}%`);
  }
  return { named, broken };
}

/** device-rows-present's problems and detail over a built report (pure; self-tested). */
export async function checkG7pKind(
  out: string,
  kind: G7pKind,
  opts: G7pOptions = {},
): Promise<G7pKindResult> {
  const windows = opts.windows ?? [1, 2];
  const scenarios = g7pScenarios(kind, windows);
  // `--g7p-scenarios` items are report ids.
  const declared = opts.declared?.flatMap((d) => {
    const m = d.match(/^(native):(.+)$/);
    return m ? (m[1] === kind ? [m[2]] : []) : [d];
  });
  const expected = declared
    ? scenarios.filter((s) => declared.includes(s.id))
    : scenarios;
  const setDir = join(out, "gate6", `g7p-${kind}`, "report-set");
  const exitProblems: string[] = [];
  const shotProblems: string[] = [];
  const summary: Record<string, string> = {};
  const missingDirs: string[] = [];
  const checks: Gate7Check[] = [];

  await mkdir(join(setDir, "scenarios"), { recursive: true });
  const present: G7pScenario[] = [];
  for (const s of scenarios) {
    const runRoot = join(out, "gate6", `matrix-${kind}-w${s.window}`);
    const sdir = join(matrixDir(out, kind, s.window), s.dir_id);
    if (!existsSync(sdir)) {
      if (!declared || declared.includes(s.id))
        missingDirs.push(`${s.id}: no ${sdir}`);
      continue;
    }
    present.push(s);
    const rs = join(setDir, "scenarios", s.id);
    await mkdir(join(rs, "warmup"), { recursive: true });
    await writeFile(
      join(rs, "warmup", "repeat.json"),
      JSON.stringify({ run_dir: join(sdir, "warmup") }),
    );
    await writeFile(
      join(rs, "meta.json"),
      JSON.stringify(buildMeta(kind, s, sdir)),
    );
    const bits: string[] = [];
    for (let i = 1; i <= G7P_REPEATS; i++) {
      const label = String(i);
      const ev = await loadG6cLeg(sdir, toLeg(s, label));
      if (!ev.present) {
        exitProblems.push(
          `${s.id}/${label}: no host steps (the repeat did not run)`,
        );
        continue;
      }
      const m = measureLeg(ev);
      const repeat = addV2Stages(repeatOf(ev, m), ev, kind);
      if (i === 1) {
        bits.push(`host_frame ${fmt(m.host_frame)}/s`);
        const p = m.conns[0]?.published;
        if (p !== undefined) bits.push(`published ${fmt(p)}/s`);
        const a = m.conns[0]?.applied;
        if (a !== undefined) bits.push(`applied ${fmt(a)}/s`);
      }
      if (ev.host_exit !== 0)
        exitProblems.push(`${s.id}/${label} host: exit ${ev.host_exit}`);
      for (const r of ev.receivers) {
        if (r.exit !== 0)
          exitProblems.push(
            `${s.id}/${label} ${r.dir.split("/").pop()}: exit ${r.exit}`,
          );
      }
      if (s.base.receivers.length > 0) {
        const f = await finalLatestState(ev);
        if (f.problems.length > 0)
          shotProblems.push(`${s.id}/${label}: ${f.problems.join("; ")}`);
      }
      await mkdir(join(rs, `repeat-${i}`), { recursive: true });
      await writeFile(
        join(rs, `repeat-${i}`, "repeat.json"),
        JSON.stringify(repeat),
      );
    }
    summary[s.id] = bits.join(", ") || "(no summary)";
    void runRoot;
  }

  checks.push(
    mk(
      "clean-exit",
      "every host and receiver process of every repeat exited 0",
      exitProblems,
      exitProblems.length === 0 ? "every process exited 0" : "",
    ),
  );
  checks.push(
    mk(
      "after-window-shots",
      "every repeat's final shot equals the reference's step 11, whole frame, budget 0",
      shotProblems,
      shotProblems.length === 0
        ? "every repeat's final shot is at or after step 11 and inside the band"
        : "",
    ),
  );

  // The report.
  let reportPath: string | null = null;
  let report: RenderStreamReport | undefined;
  const reportProblems: string[] = [];
  const firstWindow = present[0]?.window;
  if (present.length === 0 || firstWindow === undefined) {
    reportProblems.push(
      `no matrix run under ${join(out, "gate6", `matrix-${kind}-w*`)}`,
    );
  } else {
    try {
      const firstRun = join(out, "gate6", `matrix-${kind}-w${firstWindow}`);
      const prov = await buildProvenance(
        out,
        kind,
        firstRun,
        present.filter((p) => p.window === firstWindow),
      );
      delete prov._out;
      await writeFile(
        join(setDir, "run.json"),
        JSON.stringify({
          id: `g7p/${kind}/${Date.now()}`,
          started_utc: new Date().toISOString(),
          runner: "run-gate7.sh --live --legs g7-p",
          args: ["--legs", "g7-p"],
          git: gitInfo(),
        }),
      );
      await writeFile(join(setDir, "provenance.json"), JSON.stringify(prov));
      await writeFile(
        join(setDir, "device-rows.json"),
        JSON.stringify({ rows: [], omitted: [], startup: [] }),
      );
      report = await buildReport2(setDir, { repeats: 5 });
      reportProblems.push(...validate(report, { repeats: 5 }));
      reportPath = join(out, `render-stream-report-${kind}.json`);
      await writeFile(reportPath, `${JSON.stringify(report, null, 2)}\n`);
    } catch (error) {
      reportProblems.push(`build failed: ${String(error)}`);
    }
  }
  checks.push(
    mk(
      "report-valid",
      "the kind's render-stream-report/2 validates (schema plus internal consistency)",
      reportProblems,
      report
        ? `${report.scenarios.length} scenarios, 5 repeats each, ${report.device_rows?.length ?? 0} device rows, valid`
        : "",
    ),
  );
  const have = new Set(report?.scenarios.map((s) => s.id) ?? []);
  const missing = expected.filter((s) => !have.has(s.id)).map((s) => s.id);
  const notDeclared = scenarios
    .filter((s) => !expected.includes(s))
    .map((s) => s.id);
  checks.push(
    mk(
      "report-complete",
      "every scenario of Q12's matrix for this receiver is present with five repeats and a discarded warmup",
      [
        ...missingDirs,
        ...(report ? [] : ["report build failed, see report-valid"]),
        ...(missing.length ? [`missing: ${missing.join(", ")}`] : []),
      ],
      declared
        ? `${expected.length - missing.length}/${expected.length} declared scenarios present (a reduced matrix: ${scenarios.length - expected.length} of the full ${scenarios.length} not declared: ${notDeclared.join(", ") || "none"}); ${[...have].filter((id) => !expected.some((e) => e.id === id)).length} further scenario(s) present and reported`
        : `${have.size}/${scenarios.length} scenarios present`,
    ),
  );
  const cov = report
    ? covFindings(report.scenarios)
    : { named: [], broken: ["report build failed, see report-valid"] };
  checks.push(
    mk(
      "repeat-stability",
      "every scenario's per-metric CoV across its 5 repeats is recorded; any above 10 % is named here, never silently averaged",
      cov.broken,
      cov.named.length > 0
        ? `${cov.named.length} metric(s) above 10 % CoV: ${cov.named.slice(0, 25).join("; ")}${cov.named.length > 25 ? "; ..." : ""}`
        : "every metric's CoV is <= 10 % on every scenario",
    ),
  );
  return {
    group: "g7-p",
    kind,
    live: true,
    passed: checks.every((c) => c.passed || !c.gating),
    run_dir: out,
    checks,
    report_path: reportPath,
    scenario_summary: summary,
  };
}

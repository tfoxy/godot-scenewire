#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Gate 8 checker CLI. Evaluates the checks of the groups that ran against the evidence
// run-gate8.sh wrote to --out, writes <out>/result.json (render-stream-gate8-report/1), prints
// one line per check and leg, and exits non-zero unless gate_passed.
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/check-gate8.ts --out <evidence dir>
//
// The checks live in lib/gate8-*-checks.ts (G8t: lib/gate8-tex-checks.ts, G8a:
// lib/gate8-adopt-checks.ts, G8h: lib/gate8-size-checks.ts, G8f: lib/gate8-float-checks.ts, G8m:
// lib/gate8-mat-checks.ts, G8kp: lib/gate8-delivery-checks.ts, G8kc: lib/gate8-cache-checks.ts, P3-CT:
// lib/gate8-ct-checks.ts, CG1: lib/gate8-cg-checks.ts, W11b: lib/gate8-w11-checks.ts, PM1: lib/gate8-mm-checks.ts, PM5: lib/gate8-pt-checks.ts, G8g: lib/gate8-live-checks.ts, the
// live group g8l, g8hint: lib/gate8-hint-checks.ts, g8vp: lib/gate8-vp-checks.ts), which scripts/test/self-test-gate8*.ts drive against fabricated evidence.

// GRT4b: node:crypto behind the decoders' hash seam (lib/node-hash.ts), before anything decodes.
import "./lib/node-hash";
import { existsSync } from "node:fs";
import { readdir, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import {
  check,
  type G8aExpected,
  readJson,
  runG8a,
} from "./lib/gate8-adopt-checks";
import { type G8kuExpected, runG8ku } from "./lib/gate8-basis-checks";
import { runG8kc } from "./lib/gate8-cache-checks";
import {
  canvasGroupClientCheck,
  type G8cgExpected,
  runG8cg,
} from "./lib/gate8-cg-checks";
import {
  checkClientLifecycles,
  checkClientSoak,
} from "./lib/gate8-client-lifecycle-checks";
import { type G8cExpected, runG8c } from "./lib/gate8-ct-checks";
import { type G8ctlExpected, runG8ctl } from "./lib/gate8-ct-late-checks";
import { type G8ctspExpected, runG8ctsp } from "./lib/gate8-ct-spine-checks";
import { runG8kp } from "./lib/gate8-delivery-checks";
import {
  type FloatExpected,
  floatTextureClientCheck,
  runG8f,
} from "./lib/gate8-float-checks";
import { type G8hintExpected, runG8hint } from "./lib/gate8-hint-checks";
import { runG8htr } from "./lib/gate8-htr-checks";
import { runG8id } from "./lib/gate8-id-checks";
import { runG8id2 } from "./lib/gate8-id2-checks";
import { runG8id14 } from "./lib/gate8-id14-checks";
import { runG8l } from "./lib/gate8-live-checks";
import { type G8mExpected, runG8m } from "./lib/gate8-mat-checks";
import { type G8mmExpected, runG8mm } from "./lib/gate8-mm-checks";
import { mmClientChecks } from "./lib/gate8-mm-client-checks";
import { type G8ptExpected, runG8pt } from "./lib/gate8-pt-checks";
import { runG8re } from "./lib/gate8-rearm-checks";
import { runG8rec1 } from "./lib/gate8-rec1-checks";
import { type G8resExpected, runG8res } from "./lib/gate8-res-checks";
import { runScaleMirrorChecks } from "./lib/gate8-scale-checks";
import { type G8hExpected, runG8h } from "./lib/gate8-size-checks";
import { runG8sw } from "./lib/gate8-swap-checks";
import { runG8tag } from "./lib/gate8-tag-checks";
import { runG8tag2 } from "./lib/gate8-tag2-checks";
import { runG8tdr } from "./lib/gate8-tdr-checks";
import { type G8tExpected, runG8t } from "./lib/gate8-tex-checks";
import { runG8vl, type VlExpected } from "./lib/gate8-vl-checks";
import { runG8vp, type VpExpected } from "./lib/gate8-vp-checks";
import { runG8w11 } from "./lib/gate8-w11-checks";
import { runG8w11cResync } from "./lib/gate8-w11-native-checks";
import { fileEquiv } from "./lib/gate8-w13-checks";
import { runG8pt13Native } from "./lib/gate8-w13-native-checks";
import {
  isDeferredLeg,
  judgeResolveQueueOnly,
  RESOLVE_QUEUE_GROUPS,
} from "./lib/registry-checks";

const SCRIPT_DIR = dirname(fileURLToPath(import.meta.url));
const EXPERIMENT_DIR = resolve(SCRIPT_DIR, "..");
const KNOWN_GROUPS = [
  "g8t",
  "g8a",
  "g8h",
  "g8f",
  "g8m",
  "g8kp",
  "g8ku",
  "g8kc",
  "g8l",
  "g8c",
  "g8ctl",
  "g8ctsp",
  "g8cg",
  "g8w11",
  "g8w11c",
  "g8mm",
  "g8pt",
  "g8res",
  "g8tag",
  "g8id14",
  "g8tag2",
  "g8id",
  "g8id2",
  "g8rec1",
  "g8htr",
  "g8tdr",
  "g8sw",
  "g8re",
  "g8hint",
  "g8vp",
  "g8vl",
  "g8lc",
  "g8soak",
];

function parseArgs(argv: string[]): { out: string } {
  let out: string | undefined;
  for (let i = 0; i < argv.length; i++) {
    if (argv[i] === "--out") {
      out = argv[i + 1];
      i++;
    }
  }
  if (!out) throw new Error("check-gate8: --out <evidence dir> is required");
  return { out: resolve(out) };
}

interface Gate8Check {
  id: string;
  passed: boolean;
  status: string;
  criterion: string;
  detail?: string;
  gating?: boolean;
}

export interface Gate8Report {
  schema: string;
  groups: { run: string[]; not_run: string[] };
  gate_passed: boolean;
  checks: Gate8Check[];
  [group: string]: unknown;
}

/** Builds the gate 8 report for every group that ran in the evidence directory. */
export async function buildGate8Report(out: string): Promise<Gate8Report> {
  const legsJson = JSON.parse(
    await readFile(join(out, "legs.json"), "utf8"),
  ) as {
    groups_run: string[];
  };
  const run = legsJson.groups_run.filter((g) => KNOWN_GROUPS.includes(g));
  const report: Record<string, unknown> = {
    schema: "render-stream-gate8-report/1",
    groups: { run, not_run: KNOWN_GROUPS.filter((g) => !run.includes(g)) },
  };
  const checks: Gate8Check[] = [];
  if (run.includes("g8t")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-tex", "expected.json"),
        "utf8",
      ),
    ) as G8tExpected;
    const g8t = await runG8t(out, expected);
    checks.push(...g8t.checks);
    report.g8t = {
      legs: g8t.legs,
      decode_cost: g8t.decode_cost,
      hitch: g8t.hitch,
      hardware_band: g8t.hardware_band,
      workers: g8t.workers,
    };
  }
  if (run.includes("g8a")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-adopt", "expected.json"),
        "utf8",
      ),
    ) as G8aExpected;
    const g8a = await runG8a(out, expected);
    checks.push(...g8a.checks);
    report.g8a = g8a.report;
  }
  if (run.includes("g8h")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-size", "expected.json"),
        "utf8",
      ),
    ) as G8hExpected;
    const g8h = await runG8h(out, expected);
    checks.push(...g8h.checks);
    report.g8h = g8h.report;
  }
  if (run.includes("g8c")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-ct", "expected.json"),
        "utf8",
      ),
    ) as G8cExpected;
    const g8c = await runG8c(out, expected);
    checks.push(...g8c.checks);
    report.g8c = g8c.report;
  }
  if (run.includes("g8ctl")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-ct-late", "expected.json"),
        "utf8",
      ),
    ) as G8ctlExpected;
    const g8ctl = await runG8ctl(out, expected);
    checks.push(...g8ctl.checks);
    report.g8ctl = g8ctl.report;
  }
  if (run.includes("g8ctsp")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-ct-spine", "expected.json"),
        "utf8",
      ),
    ) as G8ctspExpected;
    const g8ctsp = await runG8ctsp(out, expected);
    checks.push(...g8ctsp.checks);
    report.g8ctsp = g8ctsp.report;
  }
  if (run.includes("g8res")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-res", "expected.json"),
        "utf8",
      ),
    ) as G8resExpected;
    const g8res = await runG8res(out, expected);
    checks.push(...g8res.checks);
    report.g8res = g8res.report;
  }
  if (run.includes("g8cg")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-cg", "expected.json"),
        "utf8",
      ),
    ) as G8cgExpected;
    const g8cg = await runG8cg(out, expected);
    checks.push(...g8cg.checks, await canvasGroupClientCheck(out, expected));
    report.g8cg = g8cg.report;
  }
  if (run.includes("g8w11")) {
    const g8w11 = await runG8w11(out);
    checks.push(...g8w11.checks);
    report.g8w11 = g8w11.report;
  }
  if (run.includes("g8w11c")) {
    checks.push(...(await runG8w11cResync(out)));
  }
  if (run.includes("g8mm")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-mm", "expected.json"),
        "utf8",
      ),
    ) as G8mmExpected;
    const g8mm = await runG8mm(out, expected);
    checks.push(...g8mm.checks, ...(await mmClientChecks(join(out, "g8mm"))));
    report.g8mm = g8mm.report;
  }
  if (run.includes("g8tag")) {
    // TAG1: item identity at /13 (lib/gate8-tag-checks.ts).
    checks.push(...(await runG8tag(join(out, "g8tag"))));
  }
  if (run.includes("g8id14")) {
    // ID3: item_meta v2 at /14 (lib/gate8-id14-checks.ts).
    checks.push(...(await runG8id14(join(out, "g8id14"))));
  }
  if (run.includes("g8tag2")) {
    // TAG2: the GSW client's extension API and override table (lib/gate8-tag2-checks.ts).
    checks.push(...(await runG8tag2(join(out, "g8tag2"))));
  }
  if (run.includes("g8id")) {
    // ID2: the GSW client's Godot tree-order pick (lib/gate8-id-checks.ts).
    checks.push(...(await runG8id(join(out, "g8id"))));
  }
  if (run.includes("g8id2")) {
    checks.push(...(await runG8id2(join(out, "g8id2"))));
  }
  if (run.includes("g8rec1")) {
    // REC1: the client recorder (lib/gate8-rec1-checks.ts).
    checks.push(...(await runG8rec1(join(out, "g8rec1"))));
  }
  if (run.includes("g8htr")) {
    // HTR: the opt-in headless texture release (lib/gate8-htr-checks.ts), judged with gate8-adopt's
    // expected.json for its adoption equivalence.
    const adoptExpected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-adopt", "expected.json"),
        "utf8",
      ),
    ) as G8aExpected;
    const g8htr = await runG8htr(out, adoptExpected);
    checks.push(...g8htr.checks);
    report.g8htr = g8htr.report;
  }
  if (run.includes("g8sw")) {
    // LS3: swap cycles, the capture's accounting, threads, sockets, RSS (lib/gate8-swap-checks.ts).
    const g8sw = await runG8sw(out);
    checks.push(...g8sw.checks);
    report.g8sw = g8sw.report;
  }
  if (run.includes("g8re")) {
    // LS3: rearm-equivalence and ID3's re-arm round (lib/gate8-rearm-checks.ts).
    const g8re = await runG8re(out);
    checks.push(...g8re.checks);
    report.g8re = g8re.report;
  }
  if (run.includes("g8tdr")) {
    // TDR: GRT1 bodies zstd-coded at rest (lib/gate8-tdr-checks.ts).
    const g8tdr = await runG8tdr(out);
    checks.push(...g8tdr.checks);
    report.g8tdr = g8tdr.report;
  }
  if (run.includes("g8hint")) {
    // render-stream-15.md: resource hints and the size override (lib/gate8-hint-checks.ts).
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "hint-scene", "expected.json"),
        "utf8",
      ),
    ) as G8hintExpected;
    const g8hint = await runG8hint(out, expected);
    checks.push(...g8hint.checks);
    report.g8hint = g8hint.report;
  }
  if (run.includes("g8vp")) {
    // render-stream-16.md: non-root viewport surfaces (lib/gate8-vp-checks.ts).
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "viewport-scene", "expected.json"),
        "utf8",
      ),
    ) as VpExpected;
    const g8vp = await runG8vp(out, expected);
    checks.push(...g8vp.checks);
    report.g8vp = g8vp.report;
  }
  if (run.includes("g8vl") && existsSync(join(out, "g8vl", "reference"))) {
    // VS4: the viewport scene served live at /16 to a browser receiver (lib/gate8-vl-checks.ts).
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "viewport-scene", "expected.json"),
        "utf8",
      ),
    ) as VlExpected;
    const g8vl = await runG8vl(out, expected);
    checks.push(...g8vl.checks);
    report.g8vl = g8vl.report;
  }
  if (run.includes("g8lc")) checks.push(...(await checkClientLifecycles(out)));
  if (run.includes("g8soak")) checks.push(...(await checkClientSoak(out)));
  if (run.includes("g8pt")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-pt", "expected.json"),
        "utf8",
      ),
    ) as G8ptExpected;
    // pt-pump judges fixtures/gate8-mm's headless legs against g8mm's own predictions.
    const mmExpected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-mm", "expected.json"),
        "utf8",
      ),
    ) as G8mmExpected;
    const g8pt = await runG8pt(out, expected, mmExpected);
    checks.push(...g8pt.checks);
    // W13b: g8pt's /13 headless twins (lib/gate8-w13-checks.ts fileEquiv).
    const w13 = await fileEquiv(
      join(out, "g8pt"),
      [
        ["headless-shim13/capture", "headless-shim/capture"],
        ["headless-pump13/capture", "headless-pump/capture"],
      ],
      "-g8pt",
      "gate8-pt headless-shim (particles) and gate8-mm headless-pump (multimesh)",
    );
    checks.push(...w13.checks);
    const mmPixels =
      (mmExpected as { pixels?: Parameters<typeof runG8pt13Native>[1] })
        .pixels ?? null;
    // W13d: the native receiver at /13 on them (lib/gate8-w13-native-checks.ts).
    checks.push(...(await runG8pt13Native(out, mmPixels)));
    report.g8pt = g8pt.report;
  }
  if (run.includes("g8f")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-tex", "expected-float.json"),
        "utf8",
      ),
    ) as FloatExpected;
    const g8f = await runG8f(out, expected);
    checks.push(
      ...g8f.checks,
      await floatTextureClientCheck(out, g8f.carried_formats),
    );
    report.g8f = {
      legs: g8f.legs,
      carried_formats: g8f.carried_formats,
      shot_diffs: g8f.shot_diffs,
      workers: g8f.workers,
    };
  }
  if (run.includes("g8m")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-mat", "expected.json"),
        "utf8",
      ),
    ) as G8mExpected;
    const g8m = await runG8m(out, expected);
    checks.push(...g8m.checks);
    report.g8m = g8m.report;
  }
  if (run.includes("g8kp")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-tex", "expected.json"),
        "utf8",
      ),
    ) as G8tExpected;
    const g8kp = await runG8kp(out, expected);
    checks.push(...g8kp.checks);
    report.g8kp = { legs: g8kp.legs, select: g8kp.select, pixels: g8kp.pixels };
  }
  if (run.includes("g8kc")) {
    const g8kc = await runG8kc(out);
    checks.push(...g8kc.checks);
    report.g8kc = { legs: g8kc.legs, stats: g8kc.stats };
  }
  if (run.includes("g8l")) {
    const g8l = await runG8l(out);
    checks.push(...g8l.checks);
    report.g8l = g8l.report;
  }
  if (run.includes("g8ku")) {
    const expected = JSON.parse(
      await readFile(
        join(EXPERIMENT_DIR, "fixtures", "gate8-basis", "expected.json"),
        "utf8",
      ),
    ) as G8kuExpected;
    const g8ku = await runG8ku(out, expected);
    checks.push(...g8ku.checks);
    report.g8ku = {
      legs: g8ku.legs,
      quality: g8ku.quality,
      transcodes: g8ku.transcodes,
      pixels: g8ku.pixels,
    };
  }
  // LAR6 resolve-queue-only: across the late groups
  // that ran, every deferred capture's frame drains made no mirror scan.
  const lateRan = RESOLVE_QUEUE_GROUPS.filter((g) => run.includes(g));
  if (lateRan.length > 0) {
    const legs: { leg: string; resolve_scans: number | undefined }[] = [];
    for (const g of lateRan) {
      let names: string[] = [];
      try {
        names = await readdir(join(out, g));
      } catch {
        continue;
      }
      for (const name of names.filter(isDeferredLeg).sort()) {
        const r = await readJson<{
          stream?: { gate8?: { adopt_stats?: { resolve_scans?: number } } };
        }>(join(out, g, name, "capture", "evidence", "result.json"));
        if (r === undefined) continue;
        legs.push({
          leg: `${g}/${name}`,
          resolve_scans: r.stream?.gate8?.adopt_stats?.resolve_scans,
        });
      }
    }
    const j = judgeResolveQueueOnly(legs);
    checks.push(
      check(
        "resolve-queue-only",
        "LAR6: on every late group's deferred captures (extension loaded at birth, arm deferred) the frame drains made no mirror scan: stream.gate8.adopt_stats.resolve_scans (Mirror::material_refs_scans + ppm_scans) is 0, so a frame with an empty queue scans nothing",
        j.problems,
        j.detail,
      ),
    );
  }
  checks.push(...runScaleMirrorChecks(out));
  const gating = checks.filter((c) => c.gating !== false);
  report.gate_passed = gating.length > 0 && gating.every((c) => c.passed);
  report.checks = checks;
  return report as Gate8Report;
}

async function main(): Promise<void> {
  const { out } = parseArgs(process.argv.slice(2));
  const report = await buildGate8Report(out);
  const checks = report.checks;
  const gating = checks.filter((c) => c.gating !== false);
  await writeFile(
    join(out, "result.json"),
    `${JSON.stringify(report, null, 2)}\n`,
  );
  for (const c of checks) {
    const tag = c.status === "not-run" ? "NOT-RUN" : c.passed ? "PASS" : "FAIL";
    console.log(`[${tag}] ${c.id}: ${c.criterion}`);
    if (c.detail) console.log(`       ${c.detail}`);
  }
  const passed = gating.filter((c) => c.passed).length;
  console.log(
    `\ngate 8 (groups ${report.groups.run.join(",") || "none"}): ${report.gate_passed ? "PASS" : "FAIL"} ${passed}/${gating.length} (${join(out, "result.json")})`,
  );
  if (!report.gate_passed) process.exitCode = 1;
}

if (
  process.argv[1] &&
  resolve(process.argv[1]) === fileURLToPath(import.meta.url)
) {
  main().catch((error: unknown) => {
    console.error(error);
    process.exitCode = 1;
  });
}

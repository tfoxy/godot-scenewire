#!/usr/bin/env -S pnpm exec tsx --conditions=development
// The checker of `run-gate4.sh --record-only`: the main captures' recordings, judged by the same
// functions the gate 4 checker uses, plus rs-core-check. Writes <out>/recordings-result.json
// (render-stream-gate4-recordings/1). It is not a gate verdict and never writes result.json.
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/check-gate4-recordings.ts --out <evidence dir> [--rs-core-check <bin>]

// GRT4b: node:crypto behind the decoders' hash seam (lib/node-hash.ts), before anything decodes.
import "./lib/node-hash";
import { spawnSync } from "node:child_process";
import { readFile, writeFile } from "node:fs/promises";
import { join, resolve } from "node:path";

import { loadRecording, readExitCode } from "./lib/gate0-checks";
import {
  checkRecordingsDecode as checkBothDecode,
  checkStoreComplete,
  loadCapture,
} from "./lib/gate2b-checks";
import {
  checkRecordingsDecode as checkBothDecodeAt400,
  checkPatchResolvesToFull,
} from "./lib/gate3-checks";
import { readGroups } from "./lib/gate4-checks";
import { RS_CORE_CHECK } from "./lib/rs-core-tool";

/** The main captures of each leg group. `full` ones run 400 frames; the rest quit at the
 * fixture's own default, so their transaction count is not fixed. */
const CAPTURES = [
  { group: "g4a", dir: "capture", full: true },
  { group: "g4c", dir: "layout/capture", full: true },
  { group: "g4c", dir: "layout/lcd/capture", full: false },
  { group: "g4d", dir: "rich-capture", full: true },
  { group: "g4d", dir: "rich-underline/capture", full: false },
  { group: "g4f", dir: "i18n/capture", full: true },
  { group: "g4e", dir: "msdf/capture", full: true },
];

interface Verdict {
  id: string;
  passed: boolean;
  detail: string;
}

function argument(name: string): string | undefined {
  const i = process.argv.indexOf(name);
  return i >= 0 ? process.argv[i + 1] : undefined;
}

async function json<T>(path: string): Promise<T | undefined> {
  try {
    return JSON.parse(await readFile(path, "utf8")) as T;
  } catch {
    return undefined;
  }
}

async function checkRecordings(
  out: string,
  spec: (typeof CAPTURES)[number],
  rsCore: string,
) {
  const dir = join(out, spec.dir);
  const evidence = await loadCapture(out, spec.dir, spec.dir, 0);
  const full = await loadRecording(evidence.full.path);
  const patch = await loadRecording(evidence.patch.path);
  const exit = await readExitCode(dir);
  const result = evidence.result;
  const counters = await json<{
    hooks_planned?: string[];
    hooks_omitted?: string[];
  }>(join(dir, "evidence", "counters.json"));

  const off: string[] = [];
  const skipped = await readFile(join(dir, "skipped.txt"), "utf8").catch(
    () => "",
  );
  if (skipped) off.push(skipped.trim());
  if (exit !== 0) off.push(`exit ${exit ?? "<none>"}`);
  if (result?.status !== "armed")
    off.push(`result.json status=${JSON.stringify(result?.status)}`);
  if (result?.stream?.status !== "closed")
    off.push(`stream.status=${JSON.stringify(result?.stream?.status)}`);

  const rejected: string[] = [];
  for (const path of [evidence.full.path, evidence.patch.path]) {
    const run = spawnSync(rsCore, ["validate", path], { encoding: "utf8" });
    if (run.status !== 0 || (run.stdout ?? "").trim().split("\t")[1] !== "ok")
      rejected.push(
        `${path}: ${(run.error?.message ?? `${run.stdout}${run.stderr}`).trim().slice(0, 300)}`,
      );
  }

  const verdict = (id: string, problems: string[], ok: string): Verdict => ({
    id: `${spec.dir}:${id}`,
    passed: problems.length === 0,
    detail: problems.length === 0 ? ok : problems.slice(0, 4).join("; "),
  });
  // checkStoreComplete passes an empty store when there is no recording to name a payload.
  const absent = [evidence.full, evidence.patch]
    .filter((r) => !r.present)
    .map((r) => `${r.path} missing`);
  const store = (await checkStoreComplete([evidence])).check;
  const shared = [
    spec.full ? checkBothDecodeAt400(full, patch) : checkBothDecode([evidence]),
    checkPatchResolvesToFull(full, patch),
    absent.length > 0
      ? { ...store, passed: false, detail: absent.join("; ") }
      : store,
  ];
  return {
    summary: {
      group: spec.group,
      exit_code: exit,
      status: result?.status ?? null,
      stream_status: result?.stream?.status ?? null,
      hooks_planned: counters?.hooks_planned ?? null,
      hooks_omitted: counters?.hooks_omitted ?? null,
      transactions: full.transactions.length,
    },
    checks: [
      verdict("capture-switched-on", off, "armed, stream closed, exit 0"),
      ...shared.map((c) => ({
        id: `${spec.dir}:${c.id}`,
        passed: c.passed,
        detail: c.detail ?? "",
      })),
      verdict("rs-core-check", rejected, "both sinks accepted"),
    ],
  };
}

async function main(): Promise<void> {
  const outArg = argument("--out");
  if (!outArg) throw new Error("check-gate4-recordings: --out is required");
  const out = resolve(outArg);
  const rsCore = argument("--rs-core-check") ?? RS_CORE_CHECK;
  const groups = (await readGroups(out)).run;
  const selected = CAPTURES.filter((c) => groups.includes(c.group));

  const captures: Record<string, unknown> = {};
  const checks: Verdict[] = [];
  for (const spec of selected) {
    const r = await checkRecordings(out, spec, rsCore);
    captures[spec.dir] = r.summary;
    checks.push(...r.checks);
  }
  const passed = checks.filter((c) => c.passed).length;
  const ok = selected.length > 0 && passed === checks.length;
  const path = join(out, "recordings-result.json");
  await writeFile(
    path,
    `${JSON.stringify(
      {
        schema: "render-stream-gate4-recordings/1",
        note: "recordings only, NOT a gate 4 result",
        generated_at: new Date().toISOString(),
        groups_run: groups,
        recordings_ok: ok,
        captures,
        checks,
      },
      null,
      2,
    )}\n`,
  );
  for (const c of checks)
    console.log(`[${c.passed ? "PASS" : "FAIL"}] ${c.id}: ${c.detail}`);
  console.log(
    `gate 4 recordings (groups ${groups.join(",")}): ${ok ? "OK" : "FAILED"} ${passed}/${checks.length} (${path})`,
  );
  if (!ok) process.exitCode = 1;
}

main().catch((error: unknown) => {
  console.error(error);
  process.exitCode = 1;
});

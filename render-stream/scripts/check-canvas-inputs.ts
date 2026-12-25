#!/usr/bin/env -S pnpm exec tsx --conditions=development
// The checker of `run-canvas-inputs.sh`: the capture of fixtures/canvas-inputs, judged by the
// shared recording checks, rs-core-check and the fixture's own cases. Writes <out>/result.json
// (render-stream-canvas-inputs/1).
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/check-canvas-inputs.ts --out <evidence dir> [--rs-core-check <bin>]

// node:crypto behind the decoders' hash seam (lib/node-hash.ts), before anything decodes.
import "./lib/node-hash";
import { spawnSync } from "node:child_process";
import { createHash } from "node:crypto";
import { readdir, readFile, writeFile } from "node:fs/promises";
import { join, resolve } from "node:path";

import { loadRecording, readExitCode } from "./lib/gate0-checks";
import {
  type CaptureEvidence,
  checkRecordingsDecode,
  checkTextureVersionsCurrent,
  loadCapture,
} from "./lib/gate2b-checks";
import { checkPatchResolvesToFull } from "./lib/gate3-checks";
import { RS_CORE_CHECK } from "./lib/rs-core-tool";

interface Verdict {
  id: string;
  passed: boolean;
  detail: string;
}

function argument(name: string): string | undefined {
  const i = process.argv.indexOf(name);
  return i >= 0 ? process.argv[i + 1] : undefined;
}

function verdict(id: string, problems: string[], ok: string): Verdict {
  return {
    id,
    passed: problems.length === 0,
    detail: problems.length === 0 ? ok : problems.slice(0, 4).join("; "),
  };
}

/** What the fixture logged: its RIDs, and the engine's format of its 3D surface. */
type Step = Record<
  | "mesh_flat"
  | "mesh_deep"
  | "mesh_deep_format"
  | "placeholder_named"
  | "placeholder_replaced"
  | "material_named"
  | "material_replaced"
  | "later",
  string
>;

async function step(dir: string): Promise<Step | undefined> {
  try {
    return JSON.parse(await readFile(join(dir, "steps.jsonl"), "utf8")) as Step;
  } catch {
    return undefined;
  }
}

/** The last state with everything the fixture draws. It frees its items one frame before its quit
 * frame and what they name at it; the hook log has a line only for the latter. */
function drawnState(capture: CaptureEvidence) {
  const freed = capture.hook.lines.find((l) => l.op === "free")?.frame;
  return capture.full.recording?.transactions
    .filter((t) => freed === undefined || t.frame < freed - 1)
    .pop()?.state;
}

/** The store holds each payload the recording names, once, under its own SHA-256. The shared
 * gate 2 check counts textures only, and this fixture also stores shader code. */
async function checkStore(capture: CaptureEvidence): Promise<Verdict> {
  const problems: string[] = [];
  const store = join(capture.dir, "store");
  const files = await readdir(join(store, "sha256")).catch(() => []);
  const held = new Set(files.map((f) => f.split(".")[0] ?? f));
  for (const file of files) {
    const bytes = await readFile(join(store, "sha256", file));
    if (!file.startsWith(createHash("sha256").update(bytes).digest("hex")))
      problems.push(`${file} does not hash to its name`);
  }
  const index = await readFile(join(store, "index.jsonl"), "utf8").catch(
    () => "",
  );
  const indexed = index
    .split("\n")
    .filter((l) => l.trim() !== "")
    .map((l) => (JSON.parse(l) as { hash: string }).hash);
  if (indexed.length !== files.length || indexed.some((h) => !held.has(h)))
    problems.push(
      `index.jsonl names ${indexed.length} payloads, the store holds ${files.length}`,
    );
  let named = 0;
  for (const run of [capture.full, capture.patch]) {
    for (const t of run.recording?.transactions ?? []) {
      const surfaces = (t.state.meshes ?? []).flatMap((m) =>
        m.surfaces.map((s) => ({ status: m.status, hash: s.hash })),
      );
      for (const entry of [
        ...t.state.textures,
        ...(t.state.shaders ?? []),
        ...surfaces,
      ]) {
        if (entry.status !== "ok" || entry.hash === null) continue;
        ++named;
        if (!held.has(entry.hash))
          problems.push(`ok hash ${entry.hash} is not in the store`);
      }
    }
  }
  if (named === 0) problems.push("the recording names no payload");
  return verdict("store-complete", problems, `${files.length} payloads`);
}

/** A texture first seen through texture_replace (README.md). */
function checkReplacedTextures(
  capture: CaptureEvidence,
  rids: Step | undefined,
): Verdict {
  const id = "replaced-textures";
  const state = drawnState(capture);
  if (!rids || !state)
    return verdict(id, ["no step log or no resolved recording"], "");
  const problems: string[] = [];
  const ids = new Set<number>();
  for (const [placeholder, material, width] of [
    ["placeholder_named", "material_named", 4],
    ["placeholder_replaced", "material_replaced", 8],
  ] as const) {
    const lines = capture.hook.lines.filter((l) => l.rid === rids[placeholder]);
    if (lines.some((l) => l.op === "texture_2d_placeholder_create"))
      problems.push(`${placeholder} was created after the capture loaded`);
    const replaced = lines.find((l) => l.op === "texture_replace");
    if (replaced?.id === null || replaced?.id === undefined) {
      problems.push(`${placeholder}: the hook log registers no texture`);
      continue;
    }
    ids.add(replaced.id);
    const texture = state.textures.find((t) => t.id === replaced.id);
    if (
      texture?.kind !== "image" ||
      texture.status !== "ok" ||
      texture.origin !== "adopted" ||
      texture.width !== width
    )
      problems.push(
        `${placeholder}: texture ${replaced.id} is ${JSON.stringify(texture)}`,
      );
    const materialId = capture.hook.lines.find(
      (l) => l.op === "material_create" && l.rid === rids[material],
    )?.id;
    const entry = state.materials?.find((m) => m.id === materialId);
    const value = entry?.params.find((p) => p.name === "picture")?.value;
    if (
      entry?.status !== "ok" ||
      JSON.stringify(value) !== JSON.stringify({ tex: replaced.id })
    )
      problems.push(`${material}: ${JSON.stringify(entry)}`);
  }
  if (ids.size !== 2) problems.push(`${ids.size} replaced texture ids, not 2`);
  if (!capture.hook.lines.some((l) => l.rid === rids.later))
    problems.push("the hook log has no line for the later texture");
  if (state.unsupported.length > 0)
    problems.push(`unsupported: ${JSON.stringify(state.unsupported)}`);
  return verdict(
    id,
    problems,
    "both placeholders are adopted image textures and both materials are ok",
  );
}

// servers/rendering_server.h, ArrayFormat and ArrayFlags.
const NORMAL_TANGENT_UV2 = (1n << 1n) | (1n << 2n) | (1n << 5n);
const USE_2D_VERTICES = 1n << 25n;

/** A 3D-format mesh and the same mesh built in 2D (README.md). */
function checkConvertedMesh(
  capture: CaptureEvidence,
  rids: Step | undefined,
): Verdict {
  const id = "converted-mesh";
  const state = drawnState(capture);
  if (!rids || !state)
    return verdict(id, ["no step log or no resolved recording"], "");
  const problems: string[] = [];
  const source = BigInt(rids.mesh_deep_format);
  if ((source & (NORMAL_TANGENT_UV2 | USE_2D_VERTICES)) !== NORMAL_TANGENT_UV2)
    problems.push(`the 3D surface's engine format is ${source}`);
  const hashes = (["mesh_flat", "mesh_deep"] as const).map((name) => {
    const meshId = capture.hook.lines.find(
      (l) => l.op === "mesh_create" && l.rid === rids[name],
    )?.id;
    const mesh = state.meshes?.find((m) => m.id === meshId);
    if (mesh?.status !== "ok" || mesh.surfaces.length !== 1)
      problems.push(`${name}: ${JSON.stringify(mesh)}`);
    if (
      !state.items.some((item) =>
        item.commands.some((c) => c.op === "add_mesh" && c.mesh === meshId),
      )
    )
      problems.push(`${name}: no item draws it`);
    return mesh?.surfaces[0]?.hash;
  });
  if (hashes[0] !== hashes[1])
    problems.push(`2D payload ${hashes[0]}, 3D payload ${hashes[1]}`);
  return verdict(id, problems, `both meshes are payload ${hashes[0]}`);
}

async function main(): Promise<void> {
  const outArg = argument("--out");
  if (!outArg) throw new Error("check-canvas-inputs: --out is required");
  const out = resolve(outArg);
  const rsCore = argument("--rs-core-check") ?? RS_CORE_CHECK;
  const dir = join(out, "capture");
  const capture = await loadCapture(out, "capture", "capture", 0);

  const exit = await readExitCode(dir);
  const off: string[] = [];
  if (exit !== 0) off.push(`exit ${exit ?? "<none>"}`);
  if (capture.result?.status !== "armed")
    off.push(`result.json status=${JSON.stringify(capture.result?.status)}`);
  if (capture.result?.stream?.status !== "closed")
    off.push(`stream.status=${JSON.stringify(capture.result?.stream?.status)}`);

  const rejected: string[] = [];
  for (const path of [capture.full.path, capture.patch.path]) {
    const run = spawnSync(rsCore, ["validate", path], { encoding: "utf8" });
    if (run.status !== 0 || (run.stdout ?? "").trim().split("\t")[1] !== "ok")
      rejected.push(
        `${path}: ${(run.error?.message ?? `${run.stdout}${run.stderr}`).trim().slice(0, 300)}`,
      );
  }

  const shared = [
    checkRecordingsDecode([capture]),
    checkPatchResolvesToFull(
      await loadRecording(capture.full.path),
      await loadRecording(capture.patch.path),
    ),
    checkTextureVersionsCurrent([capture]),
  ];
  const checks: Verdict[] = [
    verdict("capture-switched-on", off, "armed, stream closed, exit 0"),
    ...shared.map((c) => ({
      id: c.id,
      passed: c.passed,
      detail: c.detail ?? "",
    })),
    verdict("rs-core-check", rejected, "both sinks accepted"),
    await checkStore(capture),
    checkReplacedTextures(capture, await step(dir)),
    checkConvertedMesh(capture, await step(dir)),
  ];
  const passed = checks.filter((c) => c.passed).length;
  const ok = passed === checks.length;
  const path = join(out, "result.json");
  await writeFile(
    path,
    `${JSON.stringify(
      {
        schema: "render-stream-canvas-inputs/1",
        generated_at: new Date().toISOString(),
        passed: ok,
        checks,
      },
      null,
      2,
    )}\n`,
  );
  for (const c of checks)
    console.log(`[${c.passed ? "PASS" : "FAIL"}] ${c.id}: ${c.detail}`);
  console.log(
    `canvas inputs: ${ok ? "OK" : "FAILED"} ${passed}/${checks.length} (${path})`,
  );
  if (!ok) process.exitCode = 1;
}

main().catch((error: unknown) => {
  console.error(error);
  process.exitCode = 1;
});

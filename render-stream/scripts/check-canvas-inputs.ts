#!/usr/bin/env -S pnpm exec tsx --conditions=development
// The checker of `run-canvas-inputs.sh`: the captures of fixtures/canvas-inputs, judged by the
// shared recording checks, rs-core-check and the fixture's own cases (README.md there). Writes
// <out>/result.json (render-stream-canvas-inputs/1).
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

/** Armed, stream closed, exit 0. */
async function checkSwitchedOn(
  id: string,
  capture: CaptureEvidence,
): Promise<Verdict> {
  const exit = await readExitCode(capture.dir);
  const off: string[] = [];
  if (exit !== 0) off.push(`exit ${exit ?? "<none>"}`);
  if (capture.result?.status !== "armed")
    off.push(`result.json status=${JSON.stringify(capture.result?.status)}`);
  if (capture.result?.stream?.status !== "closed")
    off.push(`stream.status=${JSON.stringify(capture.result?.stream?.status)}`);
  return verdict(id, off, "armed, stream closed, exit 0");
}

/** The shared recording checks, rs-core-check on both sinks and the store. `versions` is false
 * for an adopted canvas texture without canvas2d: the hook log counts the calls that replay it,
 * the mirror publishes it at version 1. */
async function checkRecordings(
  capture: CaptureEvidence,
  rsCore: string,
  versions = true,
): Promise<Verdict[]> {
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
    ...(versions ? [checkTextureVersionsCurrent([capture])] : []),
  ];
  return [
    ...shared.map((c) => ({
      id: c.id,
      passed: c.passed,
      detail: c.detail ?? "",
    })),
    verdict("rs-core-check", rejected, "both sinks accepted"),
    await checkStore(capture),
  ];
}

// --- canvas2d.tscn (README.md, "Canvas 2D") ----------------------------------------------------

/** canvas2d.gd's image sizes, which name its textures in a recording. */
const SIZE = {
  diffuse: 4,
  normal: 2,
  specular: 16,
  newNormal: 8,
  standbyDiffuse: 32,
  standbySpecular: 64,
} as const;

/** A canvas texture as the fixture names it: its maps by image size, then the shading. */
interface Shaded {
  normal: number | null;
  specular: number | null;
  shading: number[];
}

/** What canvas2d.gd changes, as one transaction states it. */
interface Canvas2dValues {
  mask: number;
  snap: boolean[];
  clear: number[];
  adopted: Shaded;
  standby: Shaded;
  /** the session-level unsupported entries, as `op:reason`, sorted */
  session: string[];
}

const SNAP = "viewport_set_snap_2d_transforms_to_pixel:snap-2d";
const MISSING = "canvas_texture_set_channel:canvas-texture-channel";

/** The values the first transaction holds, then the values after each change of canvas2d.gd. */
function canvas2dSteps(): Array<[string, Canvas2dValues]> {
  let values: Canvas2dValues = {
    // 0x0f before the load, 0x1f from the standby call the root Viewport never saw
    mask: 0x1f,
    snap: [true, false],
    clear: [0.2, 0.2, 0.4, 1].map(Math.fround),
    adopted: {
      normal: SIZE.normal,
      specular: SIZE.specular,
      shading: [0.5, 0.25, 0.75, 0.25],
    },
    standby: {
      normal: SIZE.normal,
      specular: SIZE.standbySpecular,
      shading: [0.25, 0.75, 0.125, 0.5],
    },
    session: [SNAP],
  };
  const steps: Array<[string, Canvas2dValues]> = [["start", values]];
  const then = (name: string, change: Partial<Canvas2dValues>) => {
    values = { ...values, ...change };
    steps.push([name, values]);
  };
  const shade = (change: Partial<Shaded>) => ({
    adopted: { ...values.adopted, ...change },
  });
  then("cull mask", { mask: 0x03 });
  then("snap flag", { snap: [true, true] });
  then("clear colour", { clear: [0.5, 0.25, 0.125, 1] });
  then("normal map", shade({ normal: SIZE.newNormal }));
  then("specular colour", shade({ shading: [0.125, 0.5, 0.25, 0.25] }));
  then("shininess", shade({ shading: [0.125, 0.5, 0.25, 0.75] }));
  then("undeliverable map", {
    ...shade({ specular: null }),
    session: [MISSING, SNAP].sort(),
  });
  then("map again", {
    ...shade({ specular: SIZE.specular }),
    session: [SNAP],
  });
  return steps;
}

type ResolvedState = NonNullable<
  CaptureEvidence["full"]["recording"]
>["transactions"][number]["state"];

function canvas2dValues(state: ResolvedState): Canvas2dValues | string {
  const view = state.root_view;
  if (!view) return "a transaction has no root_view";
  const width = (id: number | null | undefined) =>
    id === null || id === undefined
      ? null
      : (state.textures.find((t) => t.id === id)?.width ?? -id);
  const shaded = (diffuse: number): Shaded | string => {
    const entry = state.textures.find(
      (t) => t.kind === "canvas" && width(t.canvas?.diffuse) === diffuse,
    );
    if (entry?.status !== "ok" || !entry.canvas)
      return `canvas texture with diffuse ${diffuse}: ${JSON.stringify(entry)}`;
    return {
      normal: width(entry.canvas.normal),
      specular: width(entry.canvas.specular),
      shading: entry.canvas.specular_shininess ?? [],
    };
  };
  const adopted = shaded(SIZE.diffuse);
  const standby = shaded(SIZE.standbyDiffuse);
  if (typeof adopted === "string") return adopted;
  if (typeof standby === "string") return standby;
  const items = state.unsupported.filter((u) => u.item !== null);
  if (items.length > 0) return `unsupported: ${JSON.stringify(items)}`;
  return {
    mask: view.canvas_cull_mask,
    snap: view.snap_2d,
    clear: view.clear_color,
    adopted,
    standby,
    session: state.unsupported.map((u) => `${u.op}:${u.reason}`).sort(),
  };
}

/** Every value of canvas2d.gd, in the patch recording: the start, then one change at a time, each
 * in a patch. The full recording resolves to the same states (patch-resolves-to-full). */
function checkCanvas2dChanges(capture: CaptureEvidence): Verdict {
  const id = "canvas2d-changes";
  const transactions = capture.patch.recording?.transactions ?? [];
  const steps = canvas2dSteps();
  const problems: string[] = [];
  let reached = 0;
  let last = "";
  // The fixture frees nothing before it quits, so every transaction shows the whole scene.
  for (const t of transactions) {
    const values = canvas2dValues(t.state);
    if (typeof values === "string") {
      problems.push(`seq ${t.seq}: ${values}`);
      break;
    }
    const text = JSON.stringify(values);
    if (text === last) continue;
    last = text;
    const [name, expected] = steps[reached] ?? ["no further change", undefined];
    if (text !== JSON.stringify(expected)) {
      problems.push(
        `seq ${t.seq}, ${name}: ${text}, expected ${JSON.stringify(expected)}`,
      );
      break;
    }
    if (reached > 0 && t.encoding !== "patch")
      problems.push(`seq ${t.seq}, ${name}: in a ${t.encoding} transaction`);
    ++reached;
  }
  if (problems.length === 0 && reached !== steps.length)
    problems.push(`${reached - 1} of ${steps.length - 1} changes seen`);
  return verdict(
    id,
    problems,
    `${steps.length - 1} changes, one at a time, each in a patch`,
  );
}

/** The session states the grant, the host's mipmap sampling and the values at the start. */
function checkCanvas2dSession(capture: CaptureEvidence): Verdict {
  const session = capture.patch.metas[0] as
    | {
        canvas2d?: unknown;
        viewport?: {
          canvas_cull_mask?: number;
          snap_2d?: { transforms?: boolean; vertices?: boolean };
        };
      }
    | undefined;
  const problems: string[] = [];
  // GL Compatibility with the project's default anisotropic filtering level, 2
  const grant = JSON.stringify({
    version: 1,
    mipmap_blend: "linear",
    anisotropy: 4,
    mipmap_bias: 0,
  });
  if (JSON.stringify(session?.canvas2d) !== grant)
    problems.push(`canvas2d is ${JSON.stringify(session?.canvas2d)}`);
  const viewport = session?.viewport;
  const view = [
    viewport?.canvas_cull_mask,
    viewport?.snap_2d?.transforms,
    viewport?.snap_2d?.vertices,
  ];
  if (JSON.stringify(view) !== JSON.stringify([0x1f, true, false]))
    problems.push(`the session's root view is ${JSON.stringify(view)}`);
  return verdict("canvas2d-session", problems, `canvas2d ${grant}`);
}

/** Without the switch the stream holds nothing of canvas2d. */
function checkNoCanvas2d(capture: CaptureEvidence): Verdict {
  const problems: string[] = [];
  let transactions = 0;
  let canvases = 0;
  for (const meta of capture.full.metas) {
    for (const key of ["canvas2d", "globals", "root_view"])
      if (key in meta) problems.push(`a ${meta.type} record has "${key}"`);
    if (meta.type !== "transaction") continue;
    ++transactions;
    for (const t of (meta.textures ?? []) as Array<{
      canvas?: Record<string, unknown>;
    }>) {
      if (!t.canvas) continue;
      ++canvases;
      if ("normal" in t.canvas || "specular" in t.canvas)
        problems.push(`canvas ${JSON.stringify(t.canvas)}`);
    }
  }
  if (transactions === 0 || canvases === 0)
    problems.push(`${transactions} transactions, ${canvases} canvas entries`);
  return verdict(
    "no-canvas2d",
    problems,
    `no canvas2d key in ${transactions} transactions`,
  );
}

/** The renderer of a rendered leg, so that it is known the GPU drew nothing. */
async function checkSoftwareRendered(dir: string): Promise<Verdict> {
  const log = await readFile(join(dir, "stdout.log"), "utf8").catch(() => "");
  const line = log.split("\n").find((l) => l.startsWith("OpenGL API"));
  return verdict(
    "software-rendered",
    line?.includes("llvmpipe") ? [] : [`renderer: ${line ?? "<none>"}`],
    "llvmpipe",
  );
}

/** A switch value or combination the capture refuses at start: no stream, the engine runs on. */
async function checkRefused(
  out: string,
  leg: string,
  reason: string,
): Promise<Verdict> {
  const capture = await loadCapture(out, leg, leg, 0);
  const exit = await readExitCode(capture.dir);
  const result = capture.result as
    | { status?: string; reason?: string }
    | undefined;
  const problems: string[] = [];
  if (exit !== 0) problems.push(`exit ${exit ?? "<none>"}`);
  if (result?.status !== "refused" || result.reason !== reason)
    problems.push(`result.json ${JSON.stringify(result)?.slice(0, 200)}`);
  if (capture.full.present || capture.patch.present)
    problems.push("a recording was written");
  return verdict(leg, problems, `refused: ${reason}`);
}

async function main(): Promise<void> {
  const outArg = argument("--out");
  if (!outArg) throw new Error("check-canvas-inputs: --out is required");
  const out = resolve(outArg);
  const rsCore = argument("--rs-core-check") ?? RS_CORE_CHECK;
  const dir = join(out, "capture");
  const capture = await loadCapture(out, "capture", "capture", 0);
  const checks: Verdict[] = [
    await checkSwitchedOn("capture-switched-on", capture),
    ...(await checkRecordings(capture, rsCore)),
    checkReplacedTextures(capture, await step(dir)),
    checkConvertedMesh(capture, await step(dir)),
    await checkRefused(
      out,
      "refuse-value",
      "invalid GRC_CANVAS2D (expected 1)",
    ),
    await checkRefused(
      out,
      "refuse-rigid3d",
      "GRC_CANVAS2D cannot be combined with GRC_RIGID3D",
    ),
  ];
  for (const leg of ["c2d", "c2d-noviewports", "c2d-off"]) {
    const run = await loadCapture(out, leg, leg, 0);
    const own = [
      await checkSwitchedOn("switched-on", run),
      await checkSoftwareRendered(run.dir),
      ...(await checkRecordings(run, rsCore, leg !== "c2d-off")),
      ...(leg === "c2d-off"
        ? [checkNoCanvas2d(run)]
        : [checkCanvas2dSession(run), checkCanvas2dChanges(run)]),
    ];
    checks.push(...own.map((c) => ({ ...c, id: `${leg}/${c.id}` })));
  }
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

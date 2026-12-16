// Gate 8 g8a checks: the arm-time
// adoption of canvases, layers and items, judged on fixtures/gate8-adopt. The pure helpers
// (canonicalState, compareStates, ...) are exported so scripts/test/self-test-gate8-adopt.ts can
// drive them on synthetic resolved states.
//
// Born-armed equivalence (D15.1) compares the late capture's resolved state with the born
// capture's at every frame from the arm on, through an id bijection built per container in draw
// order (children sorted by draw_index, then list position), never through the ids themselves.
// Q2's exception list, and only it, is applied:
//   - ids, versions and content_version (the bijection; never compared);
//   - origin;
//   - draw-index values (the order per container is compared instead);
//   - items not visible in tree in either capture: their draw-derived state (commands, a
//     Control's custom rect and clip) is not compared, and the RS visibility flag of every item
//     is compared as effective visibility (an item hidden at arm carries no commands until shown);
//   - the residue: born-only trailing items with no commands and no children (the fixture's one
//     RS-only item, at draw index 1000 under the root canvas), counted.
// A command naming a texture is compared through the texture's payload hash (texture ids differ:
// the born capture also saw the engine's frame-1 default-theme texture), one naming a mesh through
// its surfaces' hashes.
//
// G8r adds lazily adopted textures and meshes, and two exceptions, each
// counted per resource and judged against expected.json `exceptions`:
//   - creation: a command whose late texture is adopted with adopted_content "creation" may name
//     other content than born's (the dummy's creation copy of a texture updated in place before
//     arm: the declared limit of D6);
//   - refused: a command the late capture types `unsupported` / `unknown-texture` where born names
//     a texture (a pre-arm texture nothing can read back, e.g. a PlaceholderTexture2D), and the
//     derived item-level unknown-texture entry that goes with it.

import { existsSync } from "node:fs";
import { readFile } from "node:fs/promises";
import { join } from "node:path";

import { decodePngRgba } from "./gate-minus1-checks";
import { compareWorkerRecordings } from "./gate8-tex-checks";
import {
  COST_CALLS_PER_TRIPLE,
  type CostSample,
  type IdleParitySample,
  type IdleSample,
  idleParity,
  parseRegistryChurn,
  REGISTRY_CALL_BUDGET_NS,
  type RegistryEvidence,
  registryCost,
  registryLiveBound,
  STANDBY_HOOKS,
  standbyHotZero,
  VALIDATION_LOG_COST_BOUND_US,
  VALIDATION_LOG_SABOTAGE_MIN_US,
  validationLogCost,
} from "./registry-checks";
import {
  decodeRecording,
  type ResolvedItem,
  type ResolvedRecording,
  type ResolvedTransaction,
  resolveRecording,
  validateRecording,
  wireVersionOf,
} from "./render-stream-2";

export interface G8aCheck {
  id: string;
  criterion: string;
  passed: boolean;
  status: "pass" | "fail" | "not-run";
  detail?: string;
  gating?: boolean;
}

export interface G8aCensus {
  items: number;
  layers: number;
  canvases: number;
  hidden: number;
  top_level: number;
  redraws: number;
  canvas_modulates: number;
  lights: number;
  materials: number;
  non_root_viewports: number;
}

/** G8r: lazy resource adoption's account (stream.gate8.adopt_stats.resources). */
export interface G8rResources {
  textures: number;
  textures_current: number;
  textures_creation: number;
  atlas_pages: number;
  compressed: number;
  from_update: number;
  decoded: number;
  textures_refused: number;
  meshes: number;
  mesh_surfaces: number;
  meshes_refused: number;
  cached_compressed: number;
  /** the host-decoded adopted texture's source format. */
  source_format: string;
}

/** G8r: the equivalence exceptions the fixture's resources allow (counted per draw path). */
export interface EquivalenceAllow {
  creation?: { paths: number; until_frame: number };
  refused?: { paths: number };
}

export interface G8aExpected {
  schema: "render-stream-gate8-adopt-expected/1";
  doc: string;
  arm_frame: number;
  /** [applied, settle] offsets from the arm frame, per checkpoint (adopt.gd). */
  checkpoints: { step: number; applied: number; settle: number }[];
  census: G8aCensus;
  /** draw signals the arm-time redraws emit (the items visible in tree at arm). */
  visible_at_arm: number;
  /** nodes adopt.gd's probe hashes (the Adopt subtree). */
  probe_nodes: number;
  residue: number;
  strict: { reason: string; op: string; frame_offset: number };
  resources: G8rResources;
  exceptions: {
    creation: { paths: number; until_offset: number };
    refused: { paths: number };
  };
  /** screen rects [x0, y0, x1, y1] inclusive and the checkpoints at which each may differ. */
  regions: Record<
    "creation" | "refused",
    { rect: [number, number, number, number]; steps: number[] }
  >;
}

export interface G8aReport {
  legs: Record<string, { exit_code: string | null; skipped: string | null }>;
  cost: Record<string, unknown> | null;
  equivalence: {
    frames_compared: number;
    residue: number;
    first_problems: string[];
  } | null;
  pixels: Record<
    string,
    { step: number; differing: number; max_delta: number; outside?: number }[]
  >;
  sabotages: Record<
    string,
    { equivalence_problems: number; differing_px: number }
  >;
  /** LS1: idle-parity's paired deltas (standby against no capture). */
  idle_parity?: Omit<ReturnType<typeof idleParity>, "problems">;
  /** LAR0: the late-arm registry (registry-live-bound, registry-cost). */
  registry?: {
    live: Record<string, unknown>;
    cost: Record<string, unknown> | null;
  };
  /** G8r: lazy resource adoption. */
  resources: {
    late: Record<string, unknown> | null;
    exceptions: {
      creation: string[];
      refused: string[];
      creation_frames: number[];
    } | null;
    workers: {
      sync_transactions: number;
      async_transactions: number;
      held_frames: number;
    } | null;
  };
}

// --------------------------------------------------------------------------- canonical states

type State = ResolvedTransaction["state"];

export interface CanonItem {
  path: string;
  effective: boolean;
  fields: Record<string, unknown>;
  draw: Record<string, unknown>;
  children: CanonItem[];
}

export interface CanonCanvas {
  key: string;
  fields: Record<string, unknown>;
  items: CanonItem[];
}

/** Children in draw order: draw_index ascending, ties in list order (the server's stable view). */
export function drawOrder(
  ids: number[],
  items: Map<number, ResolvedItem>,
): ResolvedItem[] {
  return ids
    .map((id, pos) => ({ item: items.get(id), pos }))
    .filter(
      (x): x is { item: ResolvedItem; pos: number } => x.item !== undefined,
    )
    .sort((a, b) => a.item.draw_index - b.item.draw_index || a.pos - b.pos)
    .map((x) => x.item);
}

/** A texture reference's canonical key: its payload hash (else kind:status); an adopted texture
 * declared "creation" is marked `creation:<hash>` so compareStates can apply G8r's exception. */
const CREATION = "creation:";

export function canonicalState(state: State): CanonCanvas[] {
  const items = new Map<number, ResolvedItem>();
  for (const it of state.items) items.set(it.id, it);
  const texHash = new Map<number, string>();
  for (const t of state.textures) {
    const key = t.hash ?? `${t.kind}:${t.status}`;
    texHash.set(
      t.id,
      t.origin === "adopted" && t.adopted_content === "creation"
        ? CREATION + key
        : key,
    );
  }
  const meshKey = new Map<number, string>();
  for (const m of state.meshes ?? [])
    meshKey.set(
      m.id,
      `mesh:${m.status}:${m.surfaces.map((x) => x.hash).join(",")}`,
    );
  // G8m: a material compares by content (ids, versions and origin are Q2's exceptions): its status,
  // its shader's status, reason, hash, builtin and default textures, and its parameters, every
  // texture named through its payload hash (an adopted creation copy by its hash too: no resource
  // exception applies to a material, so a creation copy that differs is a difference).
  const plainTex = (id: number) => {
    const key = texHash.get(id);
    return key === undefined
      ? `missing:${id}`
      : key.startsWith(CREATION)
        ? key.slice(CREATION.length)
        : key;
  };
  const texOf = (v: unknown) =>
    v !== null &&
    typeof v === "object" &&
    typeof (v as { tex?: unknown }).tex === "number"
      ? { tex: plainTex((v as { tex: number }).tex) }
      : v;
  const canonParams = (
    ps: { name: string; type: string; value: unknown }[] | undefined,
  ) =>
    (ps ?? []).map((p) => ({
      name: p.name,
      type: p.type,
      value: texOf(p.value),
    }));
  const shaderKey = new Map<number, unknown>();
  for (const sh of state.shaders ?? [])
    shaderKey.set(sh.id, {
      status: sh.status,
      reason: sh.reason,
      hash: sh.hash,
      builtin: sh.builtin,
      defaults: sh.default_textures.map((d) => ({
        name: d.name,
        index: d.index,
        tex: plainTex(d.tex),
      })),
    });
  const materialKey = new Map<number, unknown>();
  for (const m of state.materials ?? [])
    materialKey.set(m.id, {
      status: m.status,
      reason: m.reason,
      shader:
        m.shader === null
          ? null
          : (shaderKey.get(m.shader) ?? `missing-shader:${m.shader}`),
      params: canonParams(m.params),
    });
  const canonCommands = (it: ResolvedItem) =>
    it.commands.map((c) => {
      const out: Record<string, unknown> = { ...c };
      if (typeof c.tex === "number")
        out.tex = texHash.get(c.tex) ?? `missing:${c.tex}`;
      const mesh = (c as { mesh?: unknown }).mesh;
      if (typeof mesh === "number")
        out.mesh = meshKey.get(mesh) ?? `missing-mesh:${mesh}`;
      return out;
    });
  const visit = (
    it: ResolvedItem,
    path: string,
    parentEffective: boolean,
  ): CanonItem => {
    const effective = parentEffective && it.visible;
    return {
      path,
      effective,
      fields: {
        xform: it.xform,
        modulate: it.modulate,
        self_modulate: it.self_modulate,
        z_index: it.z_index,
        z_relative: it.z_relative,
        behind: it.behind,
        visibility_layer: it.visibility_layer,
        texture_filter: it.texture_filter,
        texture_repeat: it.texture_repeat,
        material:
          it.material === null || it.material === undefined
            ? null
            : (materialKey.get(it.material) ??
              `missing-material:${it.material}`),
        use_parent_material: it.use_parent_material ?? false,
        instance_params: canonParams(it.instance_params),
      },
      draw: {
        commands: canonCommands(it),
        clip: it.clip,
        custom_rect: it.custom_rect,
        custom_rect_rect: it.custom_rect ? it.custom_rect_rect : null,
      },
      children: drawOrder(it.children, items).map((c, i) =>
        visit(c, `${path}/${i}`, effective),
      ),
    };
  };
  const canvases = [...state.canvases].sort((a, b) => {
    const rank = (c: typeof a) => (c.role === "root" ? 0 : c.attached ? 1 : 2);
    return (
      rank(a) - rank(b) ||
      (a.layer ?? 0) - (b.layer ?? 0) ||
      (a.sublayer ?? 0) - (b.sublayer ?? 0) ||
      a.id - b.id
    );
  });
  return canvases.map((c, ci) => {
    const key =
      c.role === "root"
        ? "root"
        : `${c.attached ? "attached" : "detached"}#${ci}`;
    return {
      key,
      fields: {
        role: c.role,
        attached: c.attached,
        layer: c.layer ?? 0,
        sublayer: c.sublayer ?? 0,
        xform: c.xform,
        modulate: c.modulate ?? [1, 1, 1, 1],
      },
      items: drawOrder(c.items, items).map((it, i) =>
        visit(it, `${key}/${i}`, c.attached),
      ),
    };
  });
}

const eq = (a: unknown, b: unknown) => JSON.stringify(a) === JSON.stringify(b);

function residueLike(it: CanonItem): boolean {
  return (
    (it.draw.commands as unknown[]).length === 0 && it.children.length === 0
  );
}

/** G8r: whether two differing command lists differ only by the resource exceptions. Returns the
 * exception kind ("creation" before "refused" when both occur), "none" when only the creation
 * marks of exact creation copies differ, or null for a real difference. */
export function resourceException(
  born: Record<string, unknown>[],
  late: Record<string, unknown>[],
  keys?: { creation: Set<string>; refused: Set<string> },
): "none" | "creation" | "refused" | null {
  if (born.length !== late.length) return null;
  let kind: "none" | "creation" | "refused" = "none";
  const creation: string[] = [];
  const refused: string[] = [];
  for (let i = 0; i < born.length; i++) {
    const b = born[i];
    const l = late[i];
    if (eq(b, l)) continue;
    const lt = l.tex;
    if (
      typeof lt === "string" &&
      lt.startsWith(CREATION) &&
      typeof b.tex === "string"
    ) {
      if (!eq({ ...b, tex: null }, { ...l, tex: null })) return null;
      if (lt.slice(CREATION.length) === b.tex) continue; // a creation copy that is exact
      kind = "creation";
      creation.push(lt);
      continue;
    }
    if (
      l.op === "unsupported" &&
      l.reason === "unknown-texture" &&
      typeof b.tex === "string"
    ) {
      if (kind === "none") kind = "refused";
      refused.push(b.tex);
      continue;
    }
    return null;
  }
  // The exception's identity is the resource (the late creation copy's hash, the born texture's
  // key), not the draw path, which moves when a sibling leaves.
  for (const k of creation) keys?.creation.add(k);
  for (const k of refused) keys?.refused.add(k);
  return kind;
}

/** Compares a late capture's canonical state with the born one's under Q2's exceptions. Returns
 * the problems and the residue count (born-only trailing items with no commands or children).
 * `exceptions` (G8r) collects the resources excused by resourceException (creation-copy hashes,
 * refused born texture keys); without it a resource difference is a problem. */
export function compareStates(
  born: CanonCanvas[],
  late: CanonCanvas[],
  exceptions?: { creation: Set<string>; refused: Set<string> },
): { problems: string[]; residue: number } {
  const problems: string[] = [];
  let residue = 0;
  const items = (b: CanonItem[], l: CanonItem[], where: string) => {
    for (let i = 0; i < Math.max(b.length, l.length); i++) {
      const x = b[i];
      const y = l[i];
      if (x && !y) {
        if (residueLike(x)) residue++;
        else problems.push(`${x.path}: only in born`);
        continue;
      }
      if (!x && y) {
        problems.push(`${y.path}: only in late (${where})`);
        continue;
      }
      if (!x || !y) continue;
      if (x.effective !== y.effective)
        problems.push(
          `${x.path}: effective visibility ${x.effective} vs ${y.effective}`,
        );
      for (const k of Object.keys(x.fields))
        if (!eq(x.fields[k], y.fields[k]))
          problems.push(
            `${x.path}: ${k} ${JSON.stringify(x.fields[k])} vs ${JSON.stringify(y.fields[k])}`,
          );
      if (x.effective && y.effective)
        for (const k of Object.keys(x.draw)) {
          if (eq(x.draw[k], y.draw[k])) continue;
          if (k === "commands") {
            const kind = resourceException(
              x.draw[k] as Record<string, unknown>[],
              y.draw[k] as Record<string, unknown>[],
              exceptions,
            );
            if (kind === "none") continue; // exact creation copies: not a difference
            if (kind !== null && exceptions) continue;
          }
          problems.push(
            `${x.path}: ${k} ${JSON.stringify(x.draw[k]).slice(0, 120)} vs ${JSON.stringify(y.draw[k]).slice(0, 120)}`,
          );
        }
      items(x.children, y.children, x.path);
    }
  };
  for (let i = 0; i < Math.max(born.length, late.length); i++) {
    const b = born[i];
    const l = late[i];
    if (b && !l) {
      if (b.items.every(residueLike) && b.key !== "root")
        residue += b.items.length;
      else problems.push(`canvas ${b.key}: only in born`);
      continue;
    }
    if (!b && l) {
      problems.push(`canvas ${l.key}: only in late`);
      continue;
    }
    if (!b || !l) continue;
    for (const k of Object.keys(b.fields))
      if (!eq(b.fields[k], l.fields[k]))
        problems.push(
          `canvas ${b.key}: ${k} ${JSON.stringify(b.fields[k])} vs ${JSON.stringify(l.fields[k])}`,
        );
    items(b.items, l.items, `canvas ${b.key}`);
  }
  return { problems, residue };
}

/** The resolved state in force at `frame`: the last transaction published at or before it. */
export function stateAt(
  rec: ResolvedRecording,
  frame: number,
): ResolvedTransaction | undefined {
  let best: ResolvedTransaction | undefined;
  for (const t of rec.transactions) if (t.frame <= frame) best = t;
  return best;
}

const unsupportedKeys = (s: State) =>
  s.unsupported.map((u) => `${u.op}|${u.reason}`).sort();
const failureKeys = (s: State) => s.failures.map((f) => f.reason).sort();

/** Equivalence over every frame from `fromFrame` to the last frame both recordings cover. `allow`
 * (G8r): the resource exceptions the fixture declares; each is counted per draw path over the
 * whole run and must match exactly (a creation exception only before `until_frame`), and every
 * frame's late unknown-texture entries must be exactly its refused paths. */
export function equivalence(
  born: ResolvedRecording,
  late: ResolvedRecording,
  fromFrame: number,
  expectedResidue: number,
  allow: EquivalenceAllow = {},
): {
  problems: string[];
  frames: number;
  residue: number;
  exceptions: {
    creation: string[];
    refused: string[];
    creation_frames: number[];
  };
} {
  const problems: string[] = [];
  const creationAll = new Set<string>();
  const refusedAll = new Set<string>();
  const creationFrames: number[] = [];
  const last = Math.min(
    born.transactions.at(-1)?.frame ?? 0,
    late.transactions.at(-1)?.frame ?? 0,
  );
  let frames = 0;
  let residueMax = 0;
  for (let f = fromFrame; f <= last; f++) {
    const b = stateAt(born, f);
    const l = stateAt(late, f);
    if (!b || !l) {
      problems.push(
        `frame ${f}: ${!b ? "born" : "late"} has no transaction yet`,
      );
      continue;
    }
    frames++;
    const ex = { creation: new Set<string>(), refused: new Set<string>() };
    const r = compareStates(
      canonicalState(b.state),
      canonicalState(l.state),
      ex,
    );
    residueMax = Math.max(residueMax, r.residue);
    if (r.residue !== expectedResidue)
      problems.push(
        `frame ${f}: residue ${r.residue}, expected ${expectedResidue}`,
      );
    for (const p of r.problems) problems.push(`frame ${f}: ${p}`);
    for (const p of ex.creation) creationAll.add(p);
    for (const p of ex.refused) refusedAll.add(p);
    if (ex.creation.size > 0) {
      creationFrames.push(f);
      if (!allow.creation || f >= allow.creation.until_frame)
        problems.push(
          `frame ${f}: creation-content difference at ${[...ex.creation].join(",")}`,
        );
    }
    if (ex.refused.size > 0 && !allow.refused)
      problems.push(
        `frame ${f}: refused texture at ${[...ex.refused].join(",")}`,
      );
    // The refused draws' derived item-level unknown-texture entries are the exception's own.
    const lateUnknown = l.state.unsupported.filter(
      (u) => u.reason === "unknown-texture",
    ).length;
    const lateKeys = unsupportedKeys(l.state).filter(
      (k) => !k.endsWith("|unknown-texture"),
    );
    const bornKeys = unsupportedKeys(b.state);
    if (lateUnknown !== ex.refused.size)
      problems.push(
        `frame ${f}: ${lateUnknown} unknown-texture entries, ${ex.refused.size} refused draws`,
      );
    if (!eq(bornKeys, lateKeys))
      problems.push(
        `frame ${f}: unsupported ${bornKeys.join(",")} vs ${lateKeys.join(",")}`,
      );
    if (!eq(failureKeys(b.state), failureKeys(l.state)))
      problems.push(
        `frame ${f}: failures ${failureKeys(b.state)} vs ${failureKeys(l.state)}`,
      );
  }
  if (frames === 0) problems.push("no frame compared");
  const wantCreation = allow.creation?.paths ?? 0;
  const wantRefused = allow.refused?.paths ?? 0;
  if (creationAll.size !== wantCreation)
    problems.push(
      `${creationAll.size} creation-content resource(s) (${[...creationAll].join(",")}), expected ${wantCreation}`,
    );
  if (refusedAll.size !== wantRefused)
    problems.push(
      `${refusedAll.size} refused-texture resource(s) (${[...refusedAll].join(",")}), expected ${wantRefused}`,
    );
  return {
    problems,
    frames,
    residue: residueMax,
    exceptions: {
      creation: [...creationAll],
      refused: [...refusedAll],
      creation_frames: creationFrames,
    },
  };
}

// ------------------------------------------------------------------------------- evidence

export async function readText(path: string): Promise<string | undefined> {
  try {
    return await readFile(path, "utf8");
  } catch {
    return undefined;
  }
}

export async function readJson<T>(path: string): Promise<T | undefined> {
  const t = await readText(path);
  if (t === undefined) return undefined;
  try {
    return JSON.parse(t) as T;
  } catch {
    return undefined;
  }
}

export function jsonl<T>(text: string | undefined): T[] {
  if (!text) return [];
  return text
    .split("\n")
    .filter((l) => l.trim() !== "")
    .map((l) => JSON.parse(l) as T);
}

export async function exitCode(dir: string): Promise<string | null> {
  const t = await readText(join(dir, "exit-code.txt"));
  return t === undefined ? null : t.trim();
}

export function skipped(dir: string): string | null {
  if (existsSync(join(dir, "skipped-by-tier.txt"))) return "skipped-by-tier";
  if (existsSync(join(dir, "skipped-remote.txt"))) return "skipped-remote";
  return null;
}

export async function loadRecording(
  dir: string,
  version: 24 = 24,
): Promise<{ bytes?: Uint8Array; rec?: ResolvedRecording; error?: string }> {
  const path = join(dir, `recording.rs${version}`);
  if (!existsSync(path)) return { error: `${path} missing` };
  const bytes = new Uint8Array(await readFile(path));
  if (wireVersionOf(bytes) !== version)
    return { bytes, error: `${path} does not use render-stream/${version}` };
  try {
    return { bytes, rec: resolveRecording(bytes, version) };
  } catch (e) {
    return { bytes, error: `${path}: ${(e as Error).message}` };
  }
}

interface CaptureResult {
  stream?: {
    status?: string;
    reason?: string | null;
    unknown_items?: {
      unknown_rids_named: number;
      withheld_items: number;
    } | null;
    gate8?: {
      adopt?: string;
      adopt_stats?: Record<string, number | string | boolean | null>;
    };
  };
}

interface ProbeLine {
  frame: number;
  nodes: number;
  hash: string;
  draws: number;
}

export async function shotPath(dir: string, step: number): Promise<string> {
  const seqs = await readText(join(dir, "shot-seqs.txt"));
  if (seqs === undefined) return join(dir, "shots", `step-${step}.png`);
  return join(dir, "shots", `seq-${seqs.trim().split(",")[step]}.png`);
}

export type Rect = [number, number, number, number];

/** Differing pixels of two shots; with `regions` (G8r's declared rects) also split by region:
 * `inside[i]` counts the pixels in regions[i], `outside` the rest. */
export async function shotDiff(
  a: string,
  b: string,
  step: number,
  regions: Rect[] = [],
): Promise<{
  step: number;
  present: boolean;
  differing: number;
  max_delta: number;
  inside: number[];
  outside: number;
}> {
  const ia = existsSync(await shotPath(a, step))
    ? await decodePngRgba(await shotPath(a, step))
    : undefined;
  const ib = existsSync(await shotPath(b, step))
    ? await decodePngRgba(await shotPath(b, step))
    : undefined;
  const out = {
    step,
    present: false,
    differing: 0,
    max_delta: 0,
    inside: regions.map(() => 0),
    outside: 0,
  };
  if (!ia || !ib || ia.width !== ib.width || ia.height !== ib.height)
    return out;
  out.present = true;
  for (let i = 0; i < ia.data.length; i += 4) {
    let d = 0;
    for (let c = 0; c < 4; c++)
      d = Math.max(d, Math.abs(ia.data[i + c] - ib.data[i + c]));
    if (d > 0) {
      out.differing++;
      out.max_delta = Math.max(out.max_delta, d);
      const p = i / 4;
      const x = p % ia.width;
      const y = Math.floor(p / ia.width);
      const r = regions.findIndex(
        (q) => x >= q[0] && x <= q[2] && y >= q[1] && y <= q[3],
      );
      if (r >= 0) out.inside[r]++;
      else out.outside++;
    }
  }
  return out;
}

export function check(
  id: string,
  criterion: string,
  problems: string[] | null,
  detailOk?: string,
): G8aCheck {
  if (problems === null)
    // A failure, not "not-run": lib/tier-verdict.py excuses exactly the checks whose id or
    // detail names a leg skipped by tier or on a remote runner.
    return {
      id,
      criterion,
      passed: false,
      status: "fail",
      detail: "evidence missing (a leg did not run)",
    };
  const passed = problems.length === 0;
  return {
    id,
    criterion,
    passed,
    status: passed ? "pass" : "fail",
    detail: passed
      ? detailOk
      : `${problems.length} problem(s): ${problems.slice(0, 12).join("; ")}`,
  };
}

/** adopt-account's census problems for one capture's result.json. */
export function censusProblems(
  stats: Record<string, number | string | boolean | null> | undefined,
  census: G8aCensus,
  sabotage: "none" | "adopt-skip-layers" | "adopt-no-redraw" = "none",
): string[] {
  if (!stats) return ["no stream.gate8.adopt_stats"];
  const problems: string[] = [];
  const want: Record<string, number> = { ...census };
  if (sabotage === "adopt-skip-layers") {
    want.layers = 0;
    want.canvases = 0;
  }
  if (sabotage === "adopt-no-redraw") want.redraws = 0;
  if (stats.ran !== true) problems.push("adoption did not run");
  if (stats.error !== null && stats.error !== undefined)
    problems.push(`error ${stats.error}`);
  for (const [k, v] of Object.entries(want))
    if (stats[k] !== v) problems.push(`${k} ${stats[k]}, expected ${v}`);
  if (typeof stats.total_ns !== "number" || stats.total_ns <= 0)
    problems.push("no adoption time");
  return problems;
}

// ------------------------------------------------------------------------------- the group

const SABOTAGES = [
  "adopt-skip-state",
  "adopt-no-redraw",
  "adopt-skip-layers",
] as const;
// G8r: the GRC_ADOPT_FAULT captures (run-gate8.sh G8R_FAULTS); the first two also rendered.
const FAULTS = ["no-resources", "atlas-from-dummy", "claim-current"] as const;
const FAULTS_RENDERED = ["no-resources", "atlas-from-dummy"] as const;
// LAR0: the registry-cost timing group (run-gate8.sh G8A_COST_CONFIGS x G8A_COST_ROUNDS).
const REGISTRY_COST_CONFIGS = ["off", "on", "regoff"] as const;
const REGISTRY_COST_ROUNDS = 5;
const REGISTRY_COST_DIRS = Array.from(
  { length: REGISTRY_COST_ROUNDS },
  (_, r) => REGISTRY_COST_CONFIGS.map((c) => `registry-cost/${c}-${r + 1}`),
).flat();
// LS0: the validation-log-cost timing group (run-gate8.sh G8A_VLC_CONFIGS x G8A_VLC_ROUNDS). The
// sabotage leg is named sabotage-* so a run that skips sabotages skips it (legs_sabotage_skipped).
// LS1: `n` (no extension loaded) and `s` (GRC_MODE=standby) for idle-parity; b, c and the sabotage
// keep LS0's shape (the full table published and never armed) through GRC_STANDBY_FAULT=full-table.
const VLC_CONFIGS = [
  "a0",
  "b",
  "c",
  "sabotage-validation-log-ignored",
  "n",
  "s",
] as const;
const VLC_ROUNDS = 5;
const vlcDir = (c: string, r: number) => `validation-log-cost/${c}-${r + 1}`;
const VLC_DIRS = Array.from({ length: VLC_ROUNDS }, (_, r) =>
  VLC_CONFIGS.map((c) => vlcDir(c, r)),
).flat();
// Timings and listing diagnostics (differ run to run), left out of a deferred = late
// comparison. The identity readiness pair is wall time and frame count from load to decision.
const isTiming = (k: string) =>
  k.endsWith("_ns") ||
  k === "census_listing_mode" ||
  k === "census_imported_hits" ||
  k === "census_unit_max_kind" ||
  k === "census_unit_max_path" ||
  k === "census_unit_max_entries" ||
  k === "identity_ready_ms" ||
  k === "identity_wait_frames";
// LAR6: the texture-content split a deferred capture changes on purpose (a registered texture whose
// `updated` bit is clear is `current` from the registry, with no census and no TextServer read),
// left out of the deferred = late comparison and judged by tex-current-unupdated instead; the
// `textures` total stays compared. resolve_scans is resolve-queue-only's.
const LAR6_CONTENT = new Set([
  "textures_current",
  "textures_creation",
  "textures_registry",
  "atlas_pages",
  "compressed",
  "fonts",
  "cached_compressed",
  "cache_paths",
  "resolve_scans",
]);
// Warm/deferred and late captures read back different subsets. Scheduling work and duration
// therefore differ; the budget, drained pending count and adopted resource totals still match.
const STAGED_WORK = new Set([
  "queue_at_arm",
  "queued",
  "frames_to_drain",
  "max_frame_us",
  "max_texture_us",
  "readback_bytes",
  "arm_to_first_publish_us",
]);
export function comparableAdoptStats(
  v: unknown,
  lar6 = false,
  staged = false,
): unknown {
  if (v === null || typeof v !== "object" || Array.isArray(v)) return v;
  return Object.fromEntries(
    Object.entries(v as Record<string, unknown>)
      .filter(
        ([k]) =>
          !isTiming(k) &&
          !(lar6 && (LAR6_CONTENT.has(k) || (staged && STAGED_WORK.has(k)))),
      )
      .map(([k, x]) => [k, comparableAdoptStats(x, lar6, k === "staged")]),
  );
}

/** Active holds supply Stale's pre-arm update and, when it fits, Grown's glyph atlas.
 * Match the fixture's image facts as well as the count; equivalence then compares their content
 * with born without a creation exception. */
export function deferredHeldTextureProblems(
  hold: {
    state?: string;
    caps?: { texture_max_bytes?: number };
    taken?: { update?: number };
  } | null,
  adoptLines: readonly Record<string, unknown>[],
): string[] {
  if (hold?.state !== "active") return ["no active hold evidence"];
  const problems: string[] = [];
  const cap = hold.caps?.texture_max_bytes;
  if (typeof cap !== "number" || !Number.isFinite(cap) || cap < 64)
    problems.push(
      "holds active but per-texture cap missing or below Stale's 64 B",
    );
  // Stale is the fixture's 4x4 RGBA8 checker; Grown uses a 256x256 LA8 glyph page.
  const expected = [
    { name: "Stale", width: 4, height: 4, format: "RGBA8", bytes: 64 },
    {
      name: "Grown atlas",
      width: 256,
      height: 256,
      format: "LA8",
      bytes: 131072,
    },
  ].filter((texture) => texture.bytes <= (cap ?? 0));
  if ((hold.taken?.update ?? 0) < expected.length)
    problems.push(
      `holds active but fewer than ${expected.length} updates held`,
    );
  const held = adoptLines.filter(
    (line) =>
      line.op === "adopt" &&
      line.kind === "image" &&
      line.adopt_source === "hold",
  );
  if (held.length !== expected.length)
    problems.push(
      `${held.length} textures adopted from hold, expected ${expected.length} (${expected.map((t) => t.name).join(", ")})`,
    );
  for (const texture of expected) {
    const matches = held.filter(
      (line) =>
        line.width === texture.width &&
        line.height === texture.height &&
        line.format === texture.format &&
        line.data_bytes === texture.bytes &&
        line.mipmaps === false,
    );
    if (matches.length !== 1)
      problems.push(
        `${texture.name}: ${matches.length} hold adoptions, expected 1`,
      );
    for (const line of matches) {
      if (line.status !== "ok" || line.adopted_content !== "current")
        problems.push(`${texture.name}: hold adoption is not ok and current`);
    }
  }
  if (
    held.some((line) => !line.rid) ||
    new Set(held.map((line) => String(line.rid))).size !== held.length
  )
    problems.push("hold adoptions must name distinct texture RIDs");
  return problems;
}

/** Pure verdict from the deferred capture's hook log and adopt_stats.resources. Registry-sourced
 * textures must be current and never updated; the images updated before the arm must be current
 * from their held references, since the headless server's creation images are stale. */
export function judgeTexCurrentUnupdated(
  lines: readonly Record<string, unknown>[],
  res: Record<string, unknown> | undefined,
  hold: Parameters<typeof deferredHeldTextureProblems>[0],
): { problems: string[]; detail: string } {
  const problems: string[] = [];
  const updated = new Set(
    lines.filter((l) => l.op === "texture_2d_update").map((l) => String(l.rid)),
  );
  const adopt = lines.filter((l) => l.op === "adopt" && l.kind === "image");
  const registry = adopt.filter((l) => l.adopt_source === "registry");
  const creation = adopt.filter((l) => l.adopted_content === "creation");
  const held = adopt.filter((l) => l.adopt_source === "hold");
  const pristine = registry.filter((l) => !updated.has(String(l.rid)));
  if (pristine.length === 0)
    problems.push(
      "no adopted texture declared current from the registry's `updated` bit",
    );
  for (const l of registry) {
    if (l.adopted_content !== "current")
      problems.push(
        `registry-sourced texture ${l.rid} declared ${l.adopted_content}`,
      );
    if (updated.has(String(l.rid)))
      problems.push(`registry-sourced texture ${l.rid} was updated in place`);
  }
  if (creation.length !== 0)
    problems.push(`${creation.length} textures declared creation, expected 0`);
  problems.push(...deferredHeldTextureProblems(hold, lines));
  for (const l of held) {
    if (l.adopted_content !== "current")
      problems.push(`held texture ${l.rid} declared ${l.adopted_content}`);
    if (!updated.has(String(l.rid)))
      problems.push(`held texture ${l.rid} is never updated in place`);
  }
  if (!res) problems.push("no stream.gate8.adopt_stats.resources");
  else if (res.textures_registry !== registry.length)
    problems.push(
      `textures_registry ${res.textures_registry}, ${registry.length} registry adopt lines`,
    );
  return {
    problems,
    detail: `${registry.length} current from the registry (${pristine.length} never updated), ${held.length} current from hold, ${creation.length} creation`,
  };
}

export async function runG8a(
  out: string,
  expected: G8aExpected,
): Promise<{ checks: G8aCheck[]; report: G8aReport }> {
  const root = join(out, "g8a");
  const checks: G8aCheck[] = [];
  const legDirs = [
    "import/fixture",
    "import/receiver",
    "born/capture",
    "born-adopt/capture",
    "late/capture",
    "late-strict/capture",
    "late-thread/capture",
    "late-workers/capture",
    "deferred/capture",
    "sabotage-registry-keep-freed/capture",
    // LS1: GRC_MODE=standby, never armed, and its two sabotages.
    "standby/capture",
    "sabotage-standby-full-table/capture",
    "sabotage-standby-drop-tracked/capture",
    ...REGISTRY_COST_DIRS,
    ...VLC_DIRS,
    ...SABOTAGES.map((s) => `sabotage-${s}/capture`),
    ...FAULTS.map((s) => `fault-${s}/capture`),
    "reference",
    "born/receiver",
    "late/receiver",
    "late/receiver-patch",
    ...SABOTAGES.map((s) => `sabotage-${s}/receiver`),
    ...FAULTS_RENDERED.map((s) => `fault-${s}/receiver`),
  ];
  const legs: G8aReport["legs"] = {};
  for (const l of legDirs)
    legs[l] = {
      exit_code: await exitCode(join(root, l)),
      skipped: skipped(join(root, l)),
    };
  const ran = (l: string) =>
    legs[l].exit_code !== null && legs[l].skipped === null;
  const K = expected.arm_frame;
  const report: G8aReport = {
    legs,
    cost: null,
    equivalence: null,
    pixels: {},
    sabotages: {},
    resources: { late: null, exceptions: null, workers: null },
  };
  // G8r's declared exceptions (expected.json), shared by every comparison with born.
  const allow: EquivalenceAllow = {
    creation: {
      paths: expected.exceptions.creation.paths,
      until_frame: K + expected.exceptions.creation.until_offset,
    },
    refused: { paths: expected.exceptions.refused.paths },
  };

  {
    const problems: string[] = [];
    for (const l of legDirs) {
      if (legs[l].skipped !== null) continue;
      if (legs[l].exit_code !== "0")
        problems.push(`${l} exit ${legs[l].exit_code}`);
    }
    checks.push(
      check(
        "g8a-legs",
        "every g8a leg that ran (import, the born/born-adopt/late/late-strict/sabotage captures, the rendered reference and every receiver) exits 0",
        problems,
        `${legDirs.filter(ran).length} legs`,
      ),
    );
  }

  const born = await loadRecording(join(root, "born/capture"), 24);
  const late = await loadRecording(join(root, "late/capture"), 24);
  const bornResult = await readJson<CaptureResult>(
    join(root, "born/capture/evidence/result.json"),
  );
  const lateResult = await readJson<CaptureResult>(
    join(root, "late/capture/evidence/result.json"),
  );

  // --- adopt-wire -------------------------------------------------------------------------
  {
    const problems: string[] = [];
    for (const [name, r] of [
      ["born", born],
      ["late", late],
    ] as const) {
      if (r.error || !r.bytes) {
        problems.push(r.error ?? `${name}: no recording`);
        continue;
      }
      const errors = validateRecording(r.bytes, 24);
      if (errors.length > 0)
        problems.push(`${name}: invalid /24 recording: ${errors[0]}`);
      const decoded = decodeRecording(r.bytes, 24) as unknown as {
        records: { meta: Record<string, unknown> }[];
      };
      const adoption = decoded.records[0]?.meta.adoption as
        | { mode: string; frame: number }
        | null
        | undefined;
      if (name === "born" && adoption !== null)
        problems.push(`born: session adoption ${JSON.stringify(adoption)}`);
      if (name === "late" && (adoption?.mode !== "arm" || adoption.frame !== K))
        problems.push(
          `late: session adoption ${JSON.stringify(adoption)}, expected {"mode":"arm","frame":${K}}`,
        );
    }
    if (late.rec) {
      const first = late.rec.transactions[0];
      if (!first || first.frame !== K)
        problems.push(
          `late: first transaction at frame ${first?.frame}, expected ${K}`,
        );
      const adoptedFirst = new Set(
        first?.state.items
          .filter((i) => i.origin === "adopted")
          .map((i) => i.id),
      );
      if (adoptedFirst.size !== expected.census.items)
        problems.push(
          `late: ${adoptedFirst.size} adopted items in the first transaction, expected ${expected.census.items}`,
        );
      for (const t of late.rec.transactions.slice(1))
        for (const i of t.state.items)
          if (i.origin === "adopted" && !adoptedFirst.has(i.id))
            problems.push(
              `late: item ${i.id} adopted after the first transaction (frame ${t.frame})`,
            );
      const layers =
        first?.state.canvases.filter((c) => c.origin === "adopted").length ?? 0;
      if (layers !== expected.census.canvases)
        problems.push(`late: ${layers} adopted canvases`);
    }
    if (born.rec)
      for (const t of born.rec.transactions)
        if (
          t.state.items.some((i) => i.origin === "adopted") ||
          t.state.canvases.some((c) => c.origin === "adopted")
        )
          problems.push(`born: adopted origin at frame ${t.frame}`);
    checks.push(
      check(
        "adopt-wire",
        `the born and late /24 recordings validate; born declares adoption null and carries no adopted origin; late declares {"mode":"arm","frame":${K}}, its first transaction is at frame ${K} and holds every adopted item and canvas, and nothing is adopted later`,
        born.bytes || late.bytes ? problems : null,
      ),
    );
  }

  // --- adopt-equivalence ------------------------------------------------------------------
  {
    let problems: string[] | null = null;
    if (born.rec && late.rec) {
      const e = equivalence(born.rec, late.rec, K, expected.residue, allow);
      problems = e.problems;
      report.equivalence = {
        frames_compared: e.frames,
        residue: e.residue,
        first_problems: e.problems.slice(0, 20),
      };
      report.resources.exceptions = e.exceptions;
      // The creation exception is exactly the declared window: from the arm until the update.
      const cf = e.exceptions.creation_frames;
      if (
        cf.length > 0 &&
        (cf[0] !== K || cf.at(-1) !== allow.creation!.until_frame - 1)
      )
        problems.push(
          `creation-content frames ${cf[0]}..${cf.at(-1)}, expected ${K}..${allow.creation!.until_frame - 1}`,
        );
    }
    checks.push(
      check(
        "adopt-equivalence",
        `at every frame from the arm (${K}) on, the late capture's resolved state equals the born capture's under an id bijection, with Q2's exceptions only (ids, versions, content_version, origin, draw-index values, draw-derived state of items not visible in tree, the ${expected.residue} residue item) and G8r's declared resource exceptions (${expected.exceptions.creation.paths} creation-copy texture from the arm until K+${expected.exceptions.creation.until_offset}, ${expected.exceptions.refused.paths} refused texture); textures compare by payload hash, meshes by surface hashes`,
        problems,
        `${report.equivalence?.frames_compared} frames equal, residue ${report.equivalence?.residue}, creation ${report.resources.exceptions?.creation.join(",")} (frames ${report.resources.exceptions?.creation_frames[0]}..${report.resources.exceptions?.creation_frames.at(-1)}), refused ${report.resources.exceptions?.refused.join(",")}`,
      ),
    );
  }

  // --- LAR0: adopt-equivalence on the deferred leg ------------------------------------------
  // Loaded at birth (the hooks see every create, the registry records them), armed at K by
  // GRC_ARM_DEFER_FRAMES: from K on it must equal born with only refused textures excepted.
  // Its adoption account matches late's apart from timings and texture-content sources.
  const deferred = await loadRecording(join(root, "deferred/capture"), 24);
  const deferredResult = await readJson<CaptureResult>(
    join(root, "deferred/capture/evidence/result.json"),
  );
  {
    let problems: string[] | null = null;
    if (born.rec && deferred.rec && deferred.bytes) {
      problems = [];
      const errors = validateRecording(deferred.bytes, 24);
      if (errors.length > 0)
        problems.push(`invalid /24 recording: ${errors[0]}`);
      const decoded = decodeRecording(deferred.bytes, 24) as unknown as {
        records: { meta: Record<string, unknown> }[];
      };
      const adoption = decoded.records[0]?.meta.adoption as
        | { mode: string; frame: number }
        | null
        | undefined;
      if (adoption?.mode !== "arm" || adoption.frame !== K)
        problems.push(
          `session adoption ${JSON.stringify(adoption)}, expected {"mode":"arm","frame":${K}}`,
        );
      const first = deferred.rec.transactions[0];
      if (!first || first.frame !== K)
        problems.push(
          `first transaction at frame ${first?.frame}, expected ${K}`,
        );
      const e = equivalence(born.rec, deferred.rec, K, expected.residue, {
        refused: allow.refused,
      });
      problems.push(...e.problems.slice(0, 20));
      if (e.problems.length > 20)
        problems.push(`... ${e.problems.length - 20} more`);
      const a = comparableAdoptStats(
        deferredResult?.stream?.gate8?.adopt_stats,
        true,
      );
      const b = comparableAdoptStats(
        lateResult?.stream?.gate8?.adopt_stats,
        true,
      );
      if (a === undefined || JSON.stringify(a) !== JSON.stringify(b))
        problems.push(
          `adopt_stats differ from late's (timings, staged work and LAR6's content split aside): deferred ${JSON.stringify(a)} late ${JSON.stringify(b)}`,
        );
    }
    checks.push(
      check(
        "adopt-equivalence-deferred",
        `the deferred capture (loaded at birth, armed at K=${K} by GRC_ARM_DEFER_FRAMES) validates, declares {"mode":"arm","frame":${K}} with its first transaction at K, equals born from K on under adopt-equivalence's rule and its refused exception (the deferred capture holds Stale's and Grown atlas's pre-arm updates, so no creation exception), and its adopt_stats equal late's but for timings, staged scheduling work (warm hits bypass readback) and LAR6's texture-content split (judged by tex-current-unupdated); staged budget and final pending count still match`,
        problems,
      ),
    );
  }
  // --- LAR6: tex-current-unupdated (the deferred capture's `updated` bit) --------------------
  {
    let problems: string[] | null = null;
    let detail: string | undefined;
    if (ran("deferred/capture")) {
      const lines = jsonl<Record<string, unknown>>(
        await readText(join(root, "deferred/capture/evidence/resources.jsonl")),
      );
      const st = deferredResult?.stream?.gate8?.adopt_stats as
        | Record<string, unknown>
        | undefined;
      const j = judgeTexCurrentUnupdated(
        lines,
        st?.resources as Record<string, unknown> | undefined,
        (await readJson<Parameters<typeof deferredHeldTextureProblems>[0]>(
          join(root, "deferred/capture/evidence/hold.json"),
        )) ?? null,
      );
      problems = j.problems;
      detail = j.detail;
    }
    checks.push(
      check(
        "tex-current-unupdated",
        "LAR6: on the deferred capture a registered texture never updated since its create (the registry's `updated` bit clear: Plain; the chips predate the load and stay G8r's census path) is adopted `current` from the registry with no census, and the textures updated in place before the arm (Stale and Grown atlas, when within the hold cap) are adopted `current` from their held images, with the named set matched against hold.json and distinct RIDs",
        problems,
        detail,
      ),
    );
  }

  // --- LAR0: registry-live-bound -------------------------------------------------------------
  const registryOf = async (leg: string) => ({
    reg: await readJson<RegistryEvidence>(
      join(root, leg, "capture/evidence/registry.json"),
    ),
    counts:
      (
        await readJson<{ counts: Record<string, number | null> }>(
          join(root, leg, "capture/evidence/counters.json"),
        )
      )?.counts ?? null,
  });
  // LS1: the loader's own tracked creates (its `[fixture] registry-churn` line), for the legs that
  // run its churn (deferred, standby): a create slot missing from the standby table neither counts
  // nor records, so only the fixture's own count shows it.
  const ownCreatesOf = async (leg: string) =>
    parseRegistryChurn(await readText(join(root, leg, "capture/stdout.log")))
      ?.own_creates ?? {
      missing_registry_churn_line: Number.POSITIVE_INFINITY,
    };
  const liveSummary: Record<string, unknown> = {};
  {
    let problems: string[] | null = null;
    if (
      ran("deferred/capture") &&
      ran("born-adopt/capture") &&
      ran("late/capture") &&
      ran("standby/capture")
    ) {
      problems = [];
      for (const [leg, opts] of [
        [
          "deferred",
          { preArmFreesBefore: K, ownCreates: await ownCreatesOf("deferred") },
        ],
        ["standby", { ownCreates: await ownCreatesOf("standby") }],
        ["born-adopt", {}],
        ["late", {}],
      ] as const) {
        const { reg, counts } = await registryOf(leg);
        const r = registryLiveBound(leg, reg, counts, opts);
        problems.push(...r.problems);
        liveSummary[leg] = r.summary;
        if (
          "ownCreates" in opts &&
          "missing_registry_churn_line" in opts.ownCreates
        )
          problems.push(
            `${leg}: no [fixture] registry-churn line in capture/stdout.log`,
          );
      }
      // The pure path (GRC_ADOPT unset) records nothing and writes no registry evidence.
      if (existsSync(join(root, "born/capture/evidence/registry.json")))
        problems.push("born (GRC_ADOPT=off) wrote evidence/registry.json");
    }
    const d = liveSummary.deferred as
      | {
          rows: number;
          creates: number;
          frees: number;
          peak: number;
          bytes_estimate: number;
          pre_arm_frees: number;
        }
      | undefined;
    checks.push(
      check(
        "registry-live-bound",
        "on the deferred, standby (LS1: GRC_MODE=standby, GRC_ADOPT implied), born-adopt and late captures (GRC_ADOPT=arm), evidence/registry.json holds entries == carried + creates - frees - replaced - recreated per family on every timeline row and at the end (a free always erases: the registry is bounded by live engine resources), records every tracked create (creates + overflow + null_creates == the family's create-hook calls in counters.json), never overflows or drops a row; the deferred and standby legs record at least the loader's own creates per family; the deferred leg records a tracked free before its arm; born (GRC_ADOPT=off) writes no registry evidence",
        problems,
        d
          ? `deferred: ${d.rows} rows, ${d.creates} creates, ${d.frees} frees (${d.pre_arm_frees} before the arm), peak ${d.peak}, ~${d.bytes_estimate} B`
          : undefined,
      ),
    );
  }

  // --- LAR0: registry-cost (timing group, local) ---------------------------------------------
  let costReport: Record<string, unknown> | null = null;
  {
    let problems: string[] | null = null;
    if (REGISTRY_COST_DIRS.every((l) => ran(l))) {
      const samples: Record<string, CostSample[]> = {};
      const missing: string[] = [];
      const churns = new Set<number>();
      const paramUpdates = new Set<number>();
      for (const l of REGISTRY_COST_DIRS) {
        const config = l.split("/")[1].replace(/-\d+$/, "");
        const scale = await readJson<{
          frame_us_p50: number;
          churn_us_mean: number;
          churn?: number;
          param_updates?: number;
          section_us?: { params?: number };
        }>(join(root, l, "scale-report.json"));
        if (typeof scale?.churn === "number") churns.add(scale.churn);
        if (typeof scale?.param_updates === "number")
          paramUpdates.add(scale.param_updates);
        const perf = await readJson<{
          histograms: { frame_callback_us: { mean: number } };
        }>(join(root, l, "evidence/perf.json"));
        if (!scale || scale.churn_us_mean === undefined || !perf) {
          missing.push(l);
          continue;
        }
        samples[config] ??= [];
        samples[config].push({
          frame_us_p50: scale.frame_us_p50,
          churn_us_mean: scale.churn_us_mean,
          callback_us_mean: perf.histograms.frame_callback_us.mean,
          params_us: scale.section_us?.params,
        });
      }
      // The tracked calls a churned frame makes: every leg churns the same triples (run-gate8.sh
      // RS_SCALE_RESOURCE_CHURN), each created and freed once a frame.
      const churn = churns.size === 1 ? [...churns][0] : Number.NaN;
      const callsPerFrame = churn * COST_CALLS_PER_TRIPLE;
      const paramCalls =
        paramUpdates.size === 1 ? [...paramUpdates][0] : Number.NaN;
      const r = registryCost(samples, callsPerFrame, paramCalls);
      problems = [
        ...missing.map((l) => `${l}: no scale report or perf.json`),
        ...(churns.size === 1
          ? []
          : [
              `scale reports name churn ${JSON.stringify([...churns])}, want one value`,
            ]),
        ...(paramUpdates.size === 1
          ? []
          : [
              `scale reports name param_updates ${JSON.stringify([...paramUpdates])}, want one value`,
            ]),
        ...r.problems,
      ];
      costReport = {
        samples,
        calls_per_frame: callsPerFrame,
        budget_ns_per_call: REGISTRY_CALL_BUDGET_NS,
        comparisons: r.comparisons,
      };
    }
    const cmp = (costReport?.comparisons ?? []) as {
      metric: string;
      against: string;
      on: number;
      ref: number;
      delta: number;
      judged: boolean;
    }[];
    checks.push(
      check(
        "registry-cost",
        "the registry-cost timing group (capture-scale born at a tenth of its scale plus 16 mesh/shader/material triples created and freed a frame and 8 material_set_param calls a frame, headless, 5 interleaved rounds): the registry's own cost, GRC_ADOPT=arm against GRC_ADOPT_FAULT=registry-off paired by round, stays within REGISTRY_CALL_BUDGET_NS (1 µs) per tracked call (96 a churned frame) on the churned create/free block's churn_us_mean (the hook path) and on perf.json's frame_callback_us mean, and material_set_param judged alone (LS0) at the same budget on the scale report's params block; against GRC_ADOPT=off is reported, not judged (it folds in G8r adoption's lookups); frame_us_p50 is reported, not judged (sleep-paced)",
        problems,
        cmp
          .map(
            (c) =>
              `${c.metric} on-${c.against}${c.judged ? "" : " (reported)"} ${c.delta >= 0 ? "+" : ""}${c.delta.toFixed(1)}µs (${c.on.toFixed(1)}/${c.ref.toFixed(1)})`,
          )
          .join("; ") || undefined,
      ),
    );
  }
  report.registry = { live: liveSummary, cost: costReport };

  // --- LS0: validation-log-cost (timing group, local) -----------------------------------------
  // The capture loaded and unarmed (hooks patched, GRC_ARM_DEFER_FRAMES never reached) costs the
  // main thread about what a loaded-but-unpatched capture does once the validation logs default off
  // and the registry stores in place; the sabotage (knob read, logs still run) must put K2 back.
  {
    const collect = async (configs: readonly string[]) => {
      const samples: Record<string, IdleSample[]> = {};
      const problems: string[] = [];
      for (const c of configs) {
        for (let r = 0; r < VLC_ROUNDS; r++) {
          const dir = vlcDir(c, r);
          const scale = await readJson<{
            cpu_us_mean?: number;
            rss_kb?: number;
          }>(join(root, dir, "scale-report.json"));
          if (typeof scale?.cpu_us_mean !== "number") {
            problems.push(
              `${dir}: no scale report cpu_us_mean (RS_SCALE_CPU_REPORT=1)`,
            );
            continue;
          }
          samples[c] ??= [];
          samples[c].push({
            cpu_us_mean: scale.cpu_us_mean,
            rss_kb: scale.rss_kb,
          });
          if (c === "n") {
            // LS1: no capture at all; the extension wrote nothing.
            if (existsSync(join(root, dir, "evidence/result.json")))
              problems.push(
                `${dir}: the no-capture leg wrote evidence/result.json`,
              );
            continue;
          }
          const counters = await readJson<{ validation_log?: string }>(
            join(root, dir, "evidence/counters.json"),
          );
          const result = await readJson<{ unarmed_restore?: string | null }>(
            join(root, dir, "evidence/result.json"),
          );
          const wantLog = c.startsWith("sabotage-") ? "on" : "off";
          if (counters?.validation_log !== wantLog)
            problems.push(
              `${dir}: counters.json validation_log ${JSON.stringify(counters?.validation_log ?? null)}, want "${wantLog}"`,
            );
          // a0 patches nothing (validate mode); b and c patch the vtable and never arm, so the
          // shutdown restores it (the SIGSEGV after TERM, K3)
          const wantRestore = c === "a0" ? null : "shutdown";
          if ((result?.unarmed_restore ?? null) !== wantRestore)
            problems.push(
              `${dir}: result.json unarmed_restore ${JSON.stringify(result?.unarmed_restore ?? null)}, want ${JSON.stringify(wantRestore)}`,
            );
          // LS1: b, c and the sabotage publish the full table (LS0's shape), s the standby table.
          const vt = (
            result as { vtable?: { standby_fault?: string } } | undefined
          )?.vtable;
          const wantFault =
            c === "a0" ? undefined : c === "s" ? "none" : "full-table";
          if (vt?.standby_fault !== wantFault)
            problems.push(
              `${dir}: result.json vtable.standby_fault ${JSON.stringify(vt?.standby_fault ?? null)}, want ${JSON.stringify(wantFault ?? null)}`,
            );
        }
      }
      return { samples, problems };
    };
    const honestDirs = Array.from({ length: VLC_ROUNDS }, (_, r) =>
      ["a0", "b", "c"].map((c) => vlcDir(c, r)),
    ).flat();
    let costProblems: string[] | null = null;
    let costDetail: string | undefined;
    let samples: Record<string, IdleSample[]> = {};
    if (honestDirs.every((l) => ran(l))) {
      const got = await collect(["a0", "b", "c"]);
      samples = got.samples;
      const judged = validationLogCost(got.samples, ["b", "c"]);
      costProblems = [...got.problems, ...judged.problems];
      costDetail = judged.comparisons
        .map(
          (c) =>
            `${c.config}-a0 ${c.median >= 0 ? "+" : ""}${c.median.toFixed(1)}µs (bound ${c.bound})`,
        )
        .join("; ");
    }
    checks.push(
      check(
        "validation-log-cost",
        `the validation-log-cost timing group (capture-scale at STS2's redraw rate, ~1,530 hooked calls a frame, headless, 2,400 frames, 5 interleaved rounds): a capture loaded with its hooks patched and never armed (b), and the same with the registry recording (c), cost the main thread within ${VALIDATION_LOG_COST_BOUND_US.b} µs a frame of a loaded-but-unpatched capture (a0), paired by round (idle-capture-cost.md measured +72 and +110 µs with the logs on); every b/c leg ran with the validation logs off (counters.json validation_log) and restored the vtable at shutdown (result.json unarmed_restore)`,
        costProblems,
        costDetail,
      ),
    );
    const sabDirs = Array.from({ length: VLC_ROUNDS }, (_, r) =>
      vlcDir("sabotage-validation-log-ignored", r),
    );
    let sabProblems: string[] | null = null;
    let sabDetail: string | undefined;
    if (sabDirs.every((l) => ran(l)) && honestDirs.every((l) => ran(l))) {
      const got = await collect(["sabotage-validation-log-ignored"]);
      const sab = got.samples["sabotage-validation-log-ignored"] ?? [];
      const judged = validationLogCost({ a0: samples.a0 ?? [], cs: sab }, [
        "cs",
      ]);
      const k2 =
        sab.length === (samples.c ?? []).length
          ? sab
              .map((s, i) => s.cpu_us_mean - samples.c[i].cpu_us_mean)
              .sort((a, b) => a - b)
          : [];
      const k2Median =
        k2.length > 0 ? k2[Math.floor(k2.length / 2)] : Number.NaN;
      sabProblems = [...got.problems];
      if (judged.problems.length === 0)
        sabProblems.push(
          "the sabotaged legs passed validation-log-cost: the check cannot see K2",
        );
      if (!(k2Median >= VALIDATION_LOG_SABOTAGE_MIN_US))
        sabProblems.push(
          `sabotage - c +${k2Median.toFixed?.(1)} µs, K2 (80 µs in idle-capture-cost.md) should return at least ${VALIDATION_LOG_SABOTAGE_MIN_US}`,
        );
      sabDetail = `sabotage-a0 ${judged.comparisons.map((c) => c.median.toFixed(1)).join(",")}µs, sabotage-c ${k2Median.toFixed(1)}µs`;
    }
    checks.push(
      check(
        "validation-log-ignored-caught",
        "sabotage validation-log-ignored (GRC_VALIDATION_LOG_SABOTAGE=ignored: the knob is read, reported on, and the logs still run) fails validation-log-cost's judgement on the same fixture and puts at least 30 µs a frame of K2 back (K2 reads 44-73 µs a frame through the runner against 80 µs in prompt 1) over the honest (c)",
        sabProblems,
        sabDetail,
      ),
    );
  }

  // --- LS1: idle-parity (timing group, local) --------------------------------------------------
  // GRC_MODE=standby against no capture at all, on the same legs' fixture and rounds (fork F1).
  {
    const dirs = Array.from({ length: VLC_ROUNDS }, (_, r) =>
      ["n", "s"].map((c) => vlcDir(c, r)),
    ).flat();
    let problems: string[] | null = null;
    let detail: string | undefined;
    if (dirs.every((l) => ran(l))) {
      problems = [];
      const samples: Record<string, IdleParitySample[]> = {};
      for (const c of ["n", "s"]) {
        for (let r = 0; r < VLC_ROUNDS; r++) {
          const dir = vlcDir(c, r);
          const scale = await readJson<{
            cpu_us_mean?: number;
            rss_kb?: number;
            section_us?: IdleParitySample["section_us"];
          }>(join(root, dir, "scale-report.json"));
          if (typeof scale?.cpu_us_mean !== "number") {
            problems.push(`${dir}: no scale report cpu_us_mean`);
            continue;
          }
          samples[c] ??= [];
          samples[c].push({
            cpu_us_mean: scale.cpu_us_mean,
            rss_kb: scale.rss_kb,
            section_us: scale.section_us,
          });
        }
        if (c === "s") {
          for (let r = 0; r < VLC_ROUNDS; r++) {
            const result = await readJson<{ status?: string }>(
              join(root, vlcDir(c, r), "evidence/result.json"),
            );
            if (result?.status !== "standby")
              problems.push(
                `${vlcDir(c, r)}: status ${result?.status}, want standby`,
              );
          }
        }
      }
      const j = idleParity(samples);
      problems.push(...j.problems);
      detail =
        (j.tracked
          ? `s-n tracked +${j.tracked.us.toFixed(1)}µs a frame (bound ${j.tracked.bound.toFixed(1)} = 1% of n's ${j.tracked.base.toFixed(1)})`
          : "no tracked cost") +
        `; blocks ${j.blocks.map((b) => `${b.block} ${b.median.toFixed(1)}µs`).join(", ")}` +
        `; controls ${j.controls.map((b) => `${b.block} ${b.median.toFixed(1)}µs [${b.min.toFixed(1)}..${b.max.toFixed(1)}]`).join(", ")}` +
        (j.whole_frame
          ? `; whole frame ${j.whole_frame.median.toFixed(1)}µs (paired ${j.whole_frame.paired.map((d) => d.toFixed(1)).join(", ")})`
          : "; no whole frame") +
        (j.residual
          ? `; residual ${j.residual.us.toFixed(1)}µs (bound ${j.residual.bound})`
          : "; no residual") +
        (j.rss
          ? `; RSS ${(j.rss.median / 1024).toFixed(1)} MB (paired ${j.rss.paired.map((d) => (d / 1024).toFixed(1)).join(", ")}; bound 10 MB)`
          : "; no rss");
      report.idle_parity = {
        tracked: j.tracked,
        blocks: j.blocks,
        controls: j.controls,
        whole_frame: j.whole_frame,
        residual: j.residual,
        rss: j.rss,
      };
    }
    checks.push(
      check(
        "idle-parity",
        "LS1 (live-swap-design.md D4, fork F1): on the validation-log-cost fixture and rounds, GRC_MODE=standby (`s`: the standby table and the registry, nothing exempted) against no capture at all (`n`: the extension not loaded), paired by round: sum of hooked blocks' paired median wall-time deltas within 1% of n's median CPU a frame; unhooked blocks report control noise; whole-frame median minus tracked cost at most 50 µs; RSS (VmRSS at quit) within 10 MB",
        problems,
        detail,
      ),
    );
  }

  // --- adopt-noop-at-birth: GRC_ADOPT=arm on the born layout adopts nothing ------------------
  {
    const ba = await loadRecording(join(root, "born-adopt/capture"), 24);
    const baResult = await readJson<CaptureResult>(
      join(root, "born-adopt/capture/evidence/result.json"),
    );
    let problems: string[] | null = null;
    if (ba.rec && born.rec) {
      problems = [];
      const st = baResult?.stream?.gate8?.adopt_stats;
      if (st?.items !== 0 || st.layers !== 0 || st.ran !== true)
        problems.push(`adopt_stats ${JSON.stringify(st)}`);
      const e = equivalence(born.rec, ba.rec, 1, 0);
      problems.push(...e.problems);
    }
    checks.push(
      check(
        "adopt-noop-at-birth",
        "GRC_ADOPT=arm on a capture armed at birth (the born layout) adopts nothing and publishes exactly the born capture's states from frame 1 on",
        problems,
      ),
    );
  }

  // --- adopt-account ----------------------------------------------------------------------
  {
    const problems: string[] = [];
    const st = lateResult?.stream?.gate8?.adopt_stats;
    problems.push(
      ...censusProblems(st, expected.census).map((p) => `late: ${p}`),
    );
    if (st && st.residue !== expected.residue)
      problems.push(
        `late: residue ${st.residue}, expected ${expected.residue}`,
      );
    const ui = lateResult?.stream?.unknown_items;
    if (
      !ui ||
      ui.unknown_rids_named !== expected.residue ||
      ui.withheld_items !== 0
    )
      problems.push(`late: unknown_items ${JSON.stringify(ui)}`);
    if (bornResult?.stream?.gate8?.adopt !== "off")
      problems.push(`born: adopt ${bornResult?.stream?.gate8?.adopt}`);
    // strict: the residue's first post-arm call is the sticky pre-existing-object failure
    const strict = await loadRecording(join(root, "late-strict/capture"), 24);
    const strictResult = await readJson<CaptureResult>(
      join(root, "late-strict/capture/evidence/result.json"),
    );
    problems.push(
      ...censusProblems(
        strictResult?.stream?.gate8?.adopt_stats,
        expected.census,
      ).map((p) => `late-strict: ${p}`),
    );
    if (!strict.rec) problems.push(`late-strict: ${strict.error}`);
    else {
      const failAt = K + expected.strict.frame_offset;
      for (const t of strict.rec.transactions) {
        const reasons = t.state.failures.map((f) => f.reason);
        if (t.frame < failAt && reasons.length > 0)
          problems.push(`late-strict: failure ${reasons} at frame ${t.frame}`);
        if (t.frame >= failAt) {
          const f = t.state.failures.find(
            (x) => x.reason === expected.strict.reason,
          );
          if (
            !f?.detail.includes(`op=${expected.strict.op}`) ||
            !f.detail.includes(`frame=${failAt}`)
          ) {
            problems.push(
              `late-strict: frame ${t.frame}: failures ${JSON.stringify(t.state.failures)}`,
            );
            break;
          }
        }
      }
    }
    checks.push(
      check(
        "adopt-account",
        `the late capture's adoption counts equal expected.json's census (${expected.census.items} items, ${expected.census.layers} layer, ${expected.census.hidden} hidden, ${expected.census.top_level} canvas-group members re-raised), under skip the residue is exactly ${expected.residue} unknown RID and nothing is withheld; under strict the residue's first post-arm call (frame K+${expected.strict.frame_offset}) is the sticky ${expected.strict.reason} and nothing fails before it`,
        lateResult || strictResult ? problems : null,
      ),
    );
    report.cost = st
      ? Object.fromEntries(
          [
            "items",
            "layers",
            "walk_ns",
            "apply_ns",
            "engine_ns",
            "total_ns",
            "redraws",
            "top_level",
          ].map((k) => [k, st[k]]),
        )
      : null;
  }

  // --- adopt-thread-refused: D4 ---------------------------------------------------------------
  {
    const r = await readJson<CaptureResult>(
      join(root, "late-thread/capture/evidence/result.json"),
    );
    let problems: string[] | null = null;
    if (r) {
      problems = [];
      if (
        r.stream?.status !== "refused" ||
        !(r.stream.reason ?? "").startsWith("adopt-thread:")
      )
        problems.push(`stream ${r.stream?.status} (${r.stream?.reason})`);
      const rec = await loadRecording(join(root, "late-thread/capture"), 24);
      if (rec.rec && rec.rec.transactions.length > 0)
        problems.push(`${rec.rec.transactions.length} transactions published`);
    }
    checks.push(
      check(
        "adopt-thread-refused",
        "a capture loaded from a worker thread with GRC_ADOPT=arm refuses its stream with adopt-thread (D4) and publishes no transaction",
        problems,
        r?.stream?.reason ?? undefined,
      ),
    );
  }

  // --- adopt-no-scene-mutation --------------------------------------------------------------
  {
    let problems: string[] | null = null;
    const lp = jsonl<ProbeLine>(
      await readText(join(root, "late/capture/probe.jsonl")),
    );
    const bp = jsonl<ProbeLine>(
      await readText(join(root, "born/capture/probe.jsonl")),
    );
    if (lp.length > 0 || bp.length > 0) {
      problems = [];
      const pair = (p: ProbeLine[], name: string) => {
        const a = p.find((x) => x.frame === K - 1);
        const b = p.find((x) => x.frame === K + 1);
        if (!a || !b) {
          problems?.push(
            `${name}: probe lines at ${K - 1} and ${K + 1} missing`,
          );
          return undefined;
        }
        if (a.nodes !== expected.probe_nodes)
          problems?.push(
            `${name}: ${a.nodes} nodes probed, expected ${expected.probe_nodes}`,
          );
        if (a.hash !== b.hash)
          problems?.push(`${name}: stored properties changed across the arm`);
        return { a, b };
      };
      const l = pair(lp, "late");
      const b = pair(bp, "born");
      if (l && l.b.draws - l.a.draws !== expected.visible_at_arm)
        problems.push(
          `late: ${l.b.draws - l.a.draws} draw signals across the arm, expected ${expected.visible_at_arm}`,
        );
      if (b && b.b.draws !== b.a.draws)
        problems.push(`born: ${b.b.draws - b.a.draws} draw signals across K`);
      if (l && b && l.a.hash !== b.a.hash)
        problems.push("born and late probe different scenes");
    }
    checks.push(
      check(
        "adopt-no-scene-mutation",
        `a fixture probe hashes every node's stored properties at K-1 and K+1: equal across the late arm (and equal to born's); only draw signals move (${expected.visible_at_arm}: one per item visible in tree at arm)`,
        problems,
      ),
    );
  }

  // --- adopt-reference: pixels --------------------------------------------------------------
  // G8r: the late capture may differ from the reference (and from born) only inside the declared
  // regions -- the creation copy's at its steps (where it must differ: the declaration is honest)
  // and the refused texture's -- and nowhere else; born equals the reference exactly.
  const regionRects: Rect[] = [
    expected.regions.creation.rect,
    expected.regions.refused.rect,
  ];
  {
    let problems: string[] | null = [];
    const pairs: [string, string, boolean][] = [
      ["late/receiver", "reference", true],
      ["late/receiver-patch", "reference", true],
      ["born/receiver", "reference", false],
      ["late/receiver", "born/receiver", true],
    ];
    let any = false;
    for (const [a, b, lateSide] of pairs) {
      if (!ran(a) || !ran(b)) {
        problems?.push(`${a} vs ${b}: a leg did not run`);
        continue;
      }
      any = true;
      const rows = [];
      for (const c of expected.checkpoints) {
        const d = await shotDiff(
          join(root, a),
          join(root, b),
          c.step,
          lateSide ? regionRects : [],
        );
        rows.push({
          step: c.step,
          differing: d.differing,
          max_delta: d.max_delta,
          outside: d.outside,
        });
        if (!d.present) {
          problems?.push(`${a} vs ${b} step ${c.step}: shot missing`);
          continue;
        }
        if (!lateSide) {
          if (d.differing > 0)
            problems?.push(
              `${a} vs ${b} step ${c.step}: ${d.differing} px differ (max ${d.max_delta})`,
            );
          continue;
        }
        if (d.outside > 0)
          problems?.push(
            `${a} vs ${b} step ${c.step}: ${d.outside} px differ outside the declared regions (max ${d.max_delta})`,
          );
        const creationStep = expected.regions.creation.steps.includes(c.step);
        if (!creationStep && d.inside[0] > 0)
          problems?.push(
            `${a} vs ${b} step ${c.step}: ${d.inside[0]} px differ in the creation region after its update`,
          );
        if (creationStep && d.inside[0] === 0)
          problems?.push(
            `${a} vs ${b} step ${c.step}: the creation region does not differ (the stale copy is not shown)`,
          );
        if (!expected.regions.refused.steps.includes(c.step) && d.inside[1] > 0)
          problems?.push(
            `${a} vs ${b} step ${c.step}: ${d.inside[1]} px differ in the refused region`,
          );
      }
      report.pixels[`${a} vs ${b}`] = rows;
    }
    if (!any) problems = null;
    checks.push(
      check(
        "adopt-reference",
        "the native receiver's shots of the born capture equal the rendered reference exactly at every checkpoint; those of the late capture (full and patch sinks) equal the reference, and born's, everywhere but G8r's declared regions: the creation copy's rect at steps 0 and 1 (where it must differ) and the refused placeholder's rect",
        problems,
      ),
    );
  }

  // --- G8r: lazy resource adoption -------------------------------------------------------------
  const R = expected.resources;
  const resourceProblems = (
    stats: Record<string, unknown> | undefined,
    want: Partial<Record<keyof G8rResources, number>>,
  ): string[] => {
    const res = stats?.resources as Record<string, unknown> | undefined;
    if (!res) return ["no stream.gate8.adopt_stats.resources"];
    const out: string[] = [];
    for (const [k, v] of Object.entries(want))
      if (res[k] !== v) out.push(`${k} ${res[k]}, expected ${v}`);
    return out;
  };
  const wantResources: Partial<Record<keyof G8rResources, number>> = {
    textures: R.textures,
    textures_current: R.textures_current,
    textures_creation: R.textures_creation,
    atlas_pages: R.atlas_pages,
    compressed: R.compressed,
    from_update: R.from_update,
    decoded: R.decoded,
    textures_refused: R.textures_refused,
    meshes: R.meshes,
    mesh_surfaces: R.mesh_surfaces,
    meshes_refused: R.meshes_refused,
    cached_compressed: R.cached_compressed,
  };
  // --- adopt-resources-account: result.json, the hook log and the wire agree with the census ---
  {
    let problems: string[] | null = null;
    const st = lateResult?.stream?.gate8?.adopt_stats as
      | Record<string, unknown>
      | undefined;
    report.resources.late =
      (st?.resources as Record<string, unknown> | undefined) ?? null;
    if (lateResult && late.rec) {
      problems = resourceProblems(st, wantResources).map((p) => `late: ${p}`);
      const res = st?.resources as Record<string, number> | undefined;
      if (res && !(res.fonts >= 1))
        problems.push(`late: ${res.fonts} fonts in the census`);
      if (st?.fault !== "none") problems.push(`late: fault ${st?.fault}`);
      // The hook log: one adopt line per adopted texture and mesh, by declared content.
      const lines = jsonl<Record<string, unknown>>(
        await readText(join(root, "late/capture/evidence/resources.jsonl")),
      );
      const adopt = lines.filter((l) => l.op === "adopt");
      const tex = adopt.filter((l) => l.kind === "image");
      const count = (f: (l: Record<string, unknown>) => boolean) =>
        tex.filter(f).length;
      const want: [string, number, number][] = [
        ["adopt lines (textures)", tex.length, R.textures],
        [
          "current",
          count((l) => l.adopted_content === "current"),
          R.textures_current,
        ],
        [
          "creation",
          count((l) => l.adopted_content === "creation"),
          R.textures_creation,
        ],
        [
          "textserver",
          count((l) => l.adopt_source === "textserver"),
          R.atlas_pages,
        ],
        ["cache", count((l) => l.adopt_source === "cache"), R.compressed],
        ["update", count((l) => l.adopt_source === "update"), R.from_update],
        [
          "decoded",
          count((l) => l.source_format === R.source_format),
          R.decoded,
        ],
        [
          "adopt lines (meshes)",
          adopt.filter((l) => l.kind === "mesh").length,
          R.meshes,
        ],
      ];
      for (const [what, got, exp] of want)
        if (got !== exp)
          problems.push(`hook log: ${what} ${got}, expected ${exp}`);
      // The wire: every adopted entry, at its first appearance.
      const firstTex = new Map<
        number,
        { adopted_content: unknown; source_format: unknown }
      >();
      const firstMesh = new Map<number, unknown>();
      for (const t of late.rec.transactions) {
        for (const e of t.state.textures)
          if (e.origin === "adopted" && !firstTex.has(e.id))
            firstTex.set(e.id, {
              adopted_content: e.adopted_content,
              source_format: e.source_format ?? null,
            });
        for (const m of t.state.meshes ?? [])
          if (m.origin === "adopted" && !firstMesh.has(m.id))
            firstMesh.set(m.id, m.adopted_content);
      }
      const wire = [...firstTex.values()];
      if (wire.length !== R.textures)
        problems.push(
          `wire: ${wire.length} adopted textures, expected ${R.textures}`,
        );
      const cur = wire.filter((w) => w.adopted_content === "current").length;
      if (cur !== R.textures_current)
        problems.push(
          `wire: ${cur} adopted current, expected ${R.textures_current}`,
        );
      const dec = wire.filter(
        (w) => w.source_format === R.source_format,
      ).length;
      if (dec !== R.decoded)
        problems.push(
          `wire: ${dec} adopted with source_format ${R.source_format}, expected ${R.decoded}`,
        );
      if (
        firstMesh.size !== R.meshes ||
        [...firstMesh.values()].some((c) => c !== "creation")
      )
        problems.push(
          `wire: adopted meshes ${JSON.stringify([...firstMesh.values()])}, expected ${R.meshes} creation`,
        );
      if (born.rec)
        for (const t of born.rec.transactions)
          if (
            t.state.textures.some((e) => e.origin === "adopted") ||
            (t.state.meshes ?? []).some((m) => m.origin === "adopted")
          )
            problems.push(`born: an adopted resource at frame ${t.frame}`);
      // After the post-arm update the stale texture's entry is current (version raised).
      const lastT = late.rec.transactions.at(-1);
      const creationLeft =
        lastT?.state.textures.filter((e) => e.adopted_content === "creation")
          .length ?? -1;
      if (creationLeft !== R.textures_creation - 1)
        problems.push(
          `wire: ${creationLeft} creation entries at the end, expected ${R.textures_creation - 1} (the updated one is current)`,
        );
    }
    checks.push(
      check(
        "adopt-resources-account",
        `G8r (D6, D7): the late capture adopts exactly expected.json's resources -- ${R.textures} textures (${R.textures_current} current: ${R.atlas_pages} atlas page read back from the TextServer, ${R.compressed} CompressedTexture2Ds from the resource cache, ${R.from_update} first met as an update; ${R.textures_creation} creation), ${R.decoded} host-decoded from ${R.source_format}, ${R.textures_refused} refused, ${R.meshes} mesh (creation) -- in result.json, in the hook log's adopt lines and on the wire; born adopts nothing; the stale texture is current after its post-arm update`,
        problems,
        report.resources.late
          ? JSON.stringify(report.resources.late)
          : undefined,
      ),
    );
  }

  // --- adopt-resources-workers: G8kw's path ----------------------------------------------------
  {
    let problems: string[] | null = null;
    const w = await loadRecording(join(root, "late-workers/capture"), 24);
    const wr = await readJson<
      CaptureResult & { stream?: { texture_workers?: Record<string, number> } }
    >(join(root, "late-workers/capture/evidence/result.json"));
    if (w.rec && late.rec) {
      const cmp = compareWorkerRecordings(late.rec, w.rec);
      problems = [...cmp.problems];
      report.resources.workers = {
        sync_transactions: cmp.sync_transactions,
        async_transactions: cmp.async_transactions,
        held_frames: cmp.held_frames.length,
      };
      if (cmp.held_frames.length === 0)
        problems.push(
          "no frame was held back: the adopted copies never waited on a worker",
        );
      problems.push(
        ...resourceProblems(wr?.stream?.gate8?.adopt_stats, wantResources).map(
          (p) => `late-workers: ${p}`,
        ),
      );
      const lines = jsonl<Record<string, unknown>>(
        await readText(
          join(root, "late-workers/capture/evidence/resources.jsonl"),
        ),
      );
      const workerAdopts = lines.filter(
        (l) => l.op === "adopt" && l.kind === "image" && l.worker === true,
      ).length;
      if (workerAdopts === 0) problems.push("no adopt line was a worker copy");
    } else if (w.error) problems = [w.error];
    checks.push(
      check(
        "adopt-resources-workers",
        "G8r through G8kw: the late capture at GRC_TEXTURE_WORKERS=2 (every copy on a delayed worker) adopts the same resources, its adopted copies are worker copies, publication is held back, and every transaction equals the synchronous late capture's at the same frame",
        problems,
        report.resources.workers
          ? JSON.stringify(report.resources.workers)
          : undefined,
      ),
    );
  }

  // --- G8r faults (GRC_ADOPT_FAULT) -----------------------------------------------------------
  for (const f of FAULTS) {
    const dir = join(root, `fault-${f}`);
    let problems: string[] | null = null;
    const cap = await loadRecording(join(dir, "capture"), 24);
    const rendered = (FAULTS_RENDERED as readonly string[]).includes(f);
    if (
      cap.rec &&
      born.rec &&
      (!rendered || (ran(`fault-${f}/receiver`) && ran("reference")))
    ) {
      problems = [];
      const e = equivalence(born.rec, cap.rec, K, expected.residue, allow);
      let outside = 0;
      if (rendered)
        for (const c of expected.checkpoints)
          outside += (
            await shotDiff(
              join(dir, "receiver"),
              join(root, "reference"),
              c.step,
              regionRects,
            )
          ).outside;
      report.sabotages[`fault-${f}`] = {
        equivalence_problems: e.problems.length,
        differing_px: outside,
      };
      if (e.problems.length === 0)
        problems.push("adopt-equivalence did not fail");
      if (rendered && outside === 0)
        problems.push(
          "adopt-reference did not fail (no pixel outside the declared regions)",
        );
      const r = await readJson<CaptureResult>(
        join(dir, "capture/evidence/result.json"),
      );
      const st = r?.stream?.gate8?.adopt_stats as
        | Record<string, unknown>
        | undefined;
      if (st?.fault !== f)
        problems.push(`its result.json names fault ${st?.fault}`);
      if (resourceProblems(st, wantResources).length === 0) {
        if (f !== "atlas-from-dummy")
          problems.push("adopt-resources-account would not fail");
      }
      if (f === "atlas-from-dummy") {
        // The same account (the page is found), but its bytes are the dummy's stale copy.
        const lines = jsonl<Record<string, unknown>>(
          await readText(join(dir, "capture/evidence/resources.jsonl")),
        );
        if (
          lines.some((l) => l.op === "adopt" && l.adopt_source === "textserver")
        )
          problems.push("an atlas page was still read from the TextServer");
      }
    }
    checks.push(
      check(
        `fault-${f}`,
        `G8r's GRC_ADOPT_FAULT=${f} (${f === "no-resources" ? "no lazy adoption: G8a's unknown-texture/unknown-mesh come back" : f === "atlas-from-dummy" ? "atlas pages read from the dummy's stale copy, still declared current" : "every adopted texture declared current"}) fails adopt-equivalence against born${rendered ? " and its receiver fails adopt-reference outside the declared regions" : ""}${f !== "atlas-from-dummy" ? "; its account fails adopt-resources-account" : ""}`,
        problems,
        report.sabotages[`fault-${f}`]
          ? `${report.sabotages[`fault-${f}`].equivalence_problems} state problems${rendered ? `, ${report.sabotages[`fault-${f}`].differing_px} px outside the declared regions` : " (not rendered: its pixels are late's)"}`
          : undefined,
      ),
    );
  }

  // --- sabotages ------------------------------------------------------------------------------
  for (const s of SABOTAGES) {
    const dir = join(root, `sabotage-${s}`);
    let problems: string[] | null = null;
    const cap = await loadRecording(join(dir, "capture"), 24);
    if (
      cap.rec &&
      born.rec &&
      ran(`sabotage-${s}/receiver`) &&
      ran("reference")
    ) {
      problems = [];
      const e = equivalence(born.rec, cap.rec, K, expected.residue, allow);
      let differing = 0;
      for (const c of expected.checkpoints)
        differing += (
          await shotDiff(
            join(dir, "receiver"),
            join(root, "reference"),
            c.step,
            regionRects,
          )
        ).outside;
      report.sabotages[s] = {
        equivalence_problems: e.problems.length,
        differing_px: differing,
      };
      if (e.problems.length === 0)
        problems.push("adopt-equivalence did not fail");
      if (differing === 0) problems.push("adopt-reference did not fail");
      if (s === "adopt-skip-layers") {
        const r = await readJson<CaptureResult>(
          join(dir, "capture/evidence/result.json"),
        );
        const st = r?.stream?.gate8?.adopt_stats;
        const cp = censusProblems(st, expected.census, s);
        if (cp.length > 0)
          problems.push(
            `its account is not the skip-layers one: ${cp.join(", ")}`,
          );
        if (censusProblems(st, expected.census).length === 0)
          problems.push("the account did not change");
        const ui = r?.stream?.unknown_items;
        if (!ui || ui.unknown_rids_named <= expected.residue)
          problems.push(`unknown_items ${JSON.stringify(ui)}`);
      }
    }
    checks.push(
      check(
        `sabotage-${s}`,
        `the ${s} capture fails adopt-equivalence against born and its receiver fails adopt-reference${s === "adopt-skip-layers" ? "; its account changes (no layer adopted, the layer canvas an extra unknown RID)" : ""}`,
        problems,
        report.sabotages[s]
          ? `${report.sabotages[s].equivalence_problems} state problems, ${report.sabotages[s].differing_px} px`
          : undefined,
      ),
    );
  }

  // --- LS1: standby-hot-zero and its two sabotages ---------------------------------------------
  const standbyOf = async (leg: string) => ({
    result: await readJson<{
      status?: string;
      vtable?: { published?: string; standby_hooks?: string[] };
    }>(join(root, leg, "capture/evidence/result.json")),
    counters: await readJson<{
      hooks_planned?: string[];
      counts?: Record<string, number | null>;
    }>(join(root, leg, "capture/evidence/counters.json")),
  });
  {
    let problems: string[] | null = null;
    let detail: string | undefined;
    if (ran("standby/capture") && ran("deferred/capture")) {
      const s = await standbyOf("standby");
      const r = standbyHotZero("standby", s.result, s.counters, STANDBY_HOOKS);
      problems = [...r.problems];
      // The same fixture armed (deferred) makes hot calls, so zero in standby means something.
      const d = await standbyOf("deferred");
      const armedHot = (d.counters?.hooks_planned ?? [])
        .filter((h) => !STANDBY_HOOKS.includes(h))
        .reduce((sum, h) => sum + (d.counters?.counts?.[h] ?? 0), 0);
      if (!(armedHot > 0))
        problems.push(
          `deferred: ${armedHot} hot calls armed (the fixture must make some)`,
        );
      detail = `standby: ${r.hot_planned} hot hooks planned, ${r.hot_calls} hot calls, ${r.standby_calls} standby-slot calls; deferred (armed at ${K}): ${armedHot} hot calls`;
    }
    checks.push(
      check(
        "standby-hot-zero",
        "LS1 (live-swap-design.md D4): the GRC_MODE=standby capture (loaded at birth, never armed) installs exactly the standby set's planned slots (result.json vtable.standby_hooks against rs_standby.cpp's list) and every other planned hook ran 0 times (counters.json counts), while the same fixture armed (deferred) makes hot calls",
        problems,
        detail,
      ),
    );
  }
  {
    let problems: string[] | null = null;
    let detail: string | undefined;
    if (ran("sabotage-standby-full-table/capture")) {
      const s = await standbyOf("sabotage-standby-full-table");
      const r = standbyHotZero(
        "sabotage-standby-full-table",
        s.result,
        s.counters,
        STANDBY_HOOKS,
      );
      problems = r.problems.length > 0 ? [] : ["standby-hot-zero did not fail"];
      detail = `${r.problems.length} standby-hot-zero problems (${r.hot_calls} hot calls); first: ${r.problems[0] ?? "none"}`;
    }
    checks.push(
      check(
        "sabotage-standby-full-table",
        "the standby capture under GRC_STANDBY_FAULT=full-table (the standby table is the armed table) fails standby-hot-zero",
        problems,
        detail,
      ),
    );
  }
  {
    let problems: string[] | null = null;
    let detail: string | undefined;
    if (ran("sabotage-standby-drop-tracked/capture")) {
      const leg = "sabotage-standby-drop-tracked";
      const { reg, counts } = await registryOf(leg);
      const own = await ownCreatesOf(leg);
      const withOwn = registryLiveBound(leg, reg, counts, { ownCreates: own });
      const countersOnly = registryLiveBound(leg, reg, counts);
      problems =
        withOwn.problems.length > 0 ? [] : ["registry-live-bound did not fail"];
      detail = `${withOwn.problems.length} registry-live-bound problems against the fixture's own count (${countersOnly.problems.length} against the hook counters alone); first: ${withOwn.problems[0] ?? "none"}`;
    }
    checks.push(
      check(
        "sabotage-standby-drop-tracked",
        "the standby capture under GRC_STANDBY_FAULT=drop-tracked (canvas_texture_create left out of the standby table) fails registry-live-bound against the loader's own create count",
        problems,
        detail,
      ),
    );
  }

  // --- LAR0: sabotage-registry-keep-freed -----------------------------------------------------
  {
    let problems: string[] | null = null;
    if (ran("sabotage-registry-keep-freed/capture")) {
      problems = [];
      const { reg, counts } = await registryOf("sabotage-registry-keep-freed");
      if (reg?.fault !== "registry-keep-freed")
        problems.push(`its registry.json names fault ${reg?.fault}`);
      const r = registryLiveBound("sabotage-registry-keep-freed", reg, counts, {
        preArmFreesBefore: K,
      });
      report.sabotages["registry-keep-freed"] = {
        equivalence_problems: r.problems.length,
        differing_px: 0,
      };
      if (r.problems.length === 0)
        problems.push("registry-live-bound did not fail");
    }
    checks.push(
      check(
        "sabotage-registry-keep-freed",
        "the deferred capture under GRC_ADOPT_FAULT=registry-keep-freed (the free hook keeps registry entries) fails registry-live-bound",
        problems,
        report.sabotages["registry-keep-freed"]
          ? `${report.sabotages["registry-keep-freed"].equivalence_problems} registry-live-bound problems`
          : undefined,
      ),
    );
  }

  return { checks, report };
}

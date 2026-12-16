// Compare the production client's multimesh replays with the unarmed Godot reference.

import { existsSync } from "node:fs";
import { readFile } from "node:fs/promises";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

import { decodePngRgba } from "./gate-minus1-checks";
import { check, type G8aCheck } from "./gate8-adopt-checks";

type Rgba = { data: Uint8Array; width: number; height: number };
type Region = [number, number, number, number];

interface Ctx {
  fixture: string;
}

const MM_HONEST = ["client", "client-patch"] as const;
const MM_PERTURB = "sabotage-perturb-instance";
const MM_UNDRAWN = "sabotage-undrawn-multimesh";
const MM_NO_FLIPBOOK = "sabotage-no-flipbook";
const MM_IGNORE_IDENTITY = "sabotage-ignore-identity-transform";
/** PM1's capture sabotage frame (run-gate8.sh G8MM_SABOTAGE_FRAME). */
const SABOTAGE_FRAME = 30;

const HERE = dirname(fileURLToPath(import.meta.url));
const FIXTURE_EXPECTED = join(
  HERE,
  "..",
  "..",
  "fixtures",
  "gate8-mm",
  "expected.json",
);

async function readJson<T>(path: string): Promise<T | undefined> {
  try {
    return JSON.parse(await readFile(path, "utf8")) as T;
  } catch {
    return undefined;
  }
}

interface Pixels {
  regions: Record<string, Region>;
  known_gaps?: Record<string, { cells: string[] }>;
  identity_transform?: { cells: string[]; spill: string[] };
}

/** One client shot against its reference shot. */
interface MmPair {
  shot: string;
  frame: number;
  reference: string;
  /** Pixels beyond channel 1 outside the known-gap cells, per cell ("outside" for none). */
  other: Record<string, number>;
  max_other: number;
  delta1: number;
}

/** Inclusive-region lookup: the cell holding (x, y), or "outside". */
function cellOf(regions: Record<string, Region>, x: number, y: number): string {
  for (const [name, [x0, y0, x1, y1]] of Object.entries(regions))
    if (x >= x0 && x <= x1 && y >= y0 && y <= y1) return name;
  return "outside";
}

function mmPairDiff(
  a: Rgba,
  b: Rgba,
  regions: Record<string, Region>,
  skip: Set<string>,
): Omit<MmPair, "shot" | "frame" | "reference"> | null {
  if (a.width !== b.width || a.height !== b.height) return null;
  const other: Record<string, number> = {};
  let maxOther = 0;
  let delta1 = 0;
  for (let p = 0; p < a.width * a.height; p++) {
    const i = p * 4;
    let d = 0;
    for (let c = 0; c < 4; c++)
      d = Math.max(d, Math.abs(a.data[i + c] - b.data[i + c]));
    if (d === 0) continue;
    const cell = cellOf(regions, p % a.width, Math.floor(p / a.width));
    if (skip.has(cell)) continue;
    if (d === 1) {
      delta1++;
      continue;
    }
    other[cell] = (other[cell] ?? 0) + 1;
    maxOther = Math.max(maxOther, d);
  }
  return { other, max_other: maxOther, delta1 };
}

async function legPairs(
  ctx: Ctx,
  leg: string,
  px: Pixels,
  skip: Set<string>,
  problems: string[],
): Promise<MmPair[]> {
  const dir = join(ctx.fixture, "client-run", leg);
  const exit = (
    await readFile(join(dir, "exit-code.txt"), "utf8").catch(() => "")
  ).trim();
  if (exit !== "0") {
    problems.push(`${leg}: browser exit ${exit || "missing"}`);
    return [];
  }
  const capture =
    leg === MM_PERTURB
      ? join(ctx.fixture, MM_PERTURB, "capture")
      : join(ctx.fixture, "capture");
  const log = await readFile(join(capture, "steps.jsonl"), "utf8").catch(
    () => "",
  );
  const steps = log
    .split("\n")
    .filter((l) => l.trim())
    .map((l) => JSON.parse(l) as { step: number; settle_frame: number });
  const pairs: MmPair[] = [];
  for (const { step, settle_frame } of steps) {
    for (const prev of [false, true]) {
      const shot = `step-${step}${prev ? "-prev" : ""}.png`;
      const a = await decodePngRgba(join(dir, "shots", shot));
      const b = await decodePngRgba(
        join(ctx.fixture, "reference", "shots", shot),
      );
      if (!a || !b) {
        problems.push(
          `${leg}/${shot}: ${a ? "" : "client shot "}${b ? "" : "reference shot "}missing`,
        );
        continue;
      }
      const d = mmPairDiff(a, b, px.regions, skip);
      if (!d) {
        problems.push(
          `${leg}/${shot}: ${a.width}x${a.height} against the reference's ${b.width}x${b.height}`,
        );
        continue;
      }
      pairs.push({
        shot,
        frame: settle_frame - Number(prev),
        reference: shot,
        ...d,
      });
    }
  }
  if (pairs.length === 0) problems.push(`${leg}: no reference pairs`);
  return pairs;
}

const total = (o: Record<string, number>) =>
  Object.values(o).reduce((a, b) => a + b, 0);
const cells = (o: Record<string, number>) =>
  Object.entries(o)
    .map(([c, n]) => `${c} ${n}`)
    .join(", ");

/** The PM3 checks (header). Not emitted when the source ran no g8mm reference. */
export async function mmClientChecks(fixture: string): Promise<G8aCheck[]> {
  if (!existsSync(join(fixture, "receiver"))) return [];
  const ctx = { fixture };
  const skips = (leg: string) =>
    existsSync(join(fixture, "client-run", leg, "skipped-by-tier.txt"));
  const expected = await readJson<{ pixels?: Pixels }>(FIXTURE_EXPECTED);
  const px = expected?.pixels;
  if (!px)
    return [
      check(
        "mm-client-band",
        "PM3",
        ["fixtures/gate8-mm/expected.json has no pixels"],
        "",
      ),
    ];
  const skip = new Set(
    Object.values(px.known_gaps ?? {}).flatMap((g) => g.cells),
  );
  const gaps = [...skip].join(", ") || "none";
  const out: G8aCheck[] = [];

  const honest: Record<string, MmPair[]> = {};
  {
    const problems: string[] = [];
    let n = 0;
    for (const leg of MM_HONEST) {
      honest[leg] = await legPairs(ctx, leg, px, skip, problems);
      for (const p of honest[leg]) {
        n++;
        if (total(p.other) > 0)
          problems.push(
            `${leg}/${p.shot} (frame ${p.frame}, ${p.reference}): beyond channel 1 in ${cells(p.other)} (max ${p.max_other})`,
          );
      }
    }
    out.push(
      check(
        "mm-client-band",
        "PM3: the client draws /11 multimesh instanced (2D transforms, GLES3's half-float colours and custom data, INSTANCE_CUSTOM, visible_instances, the custom AABB): every shot of the honest legs is the unarmed reference within channel 1, outside the known-gap cells",
        problems,
        `${n} shots within channel 1 of the reference; known-gap cells skipped: ${gaps}`,
      ),
    );
  }

  {
    const problems: string[] = [];
    for (const leg of MM_HONEST)
      for (const p of honest[leg] ?? [])
        if ((p.other.C_FLIP ?? 0) > 0)
          problems.push(
            `${leg}/${p.shot}: C_FLIP ${p.other.C_FLIP} px beyond channel 1`,
          );
    const sab = skips(MM_NO_FLIPBOOK)
      ? []
      : await legPairs(ctx, MM_NO_FLIPBOOK, px, skip, problems);
    const caught = sab.filter((p) => (p.other.C_FLIP ?? 0) > 0);
    if (sab.length > 0 && caught.length === 0)
      problems.push(
        `${MM_NO_FLIPBOOK}: C_FLIP within the band at every shot (the check has no teeth)`,
      );
    // Unflipped quads are h_frames x v_frames larger, so they spill over C_FLIP's row (into
    // B_CUSTOM's cell); every cell below that row must equal the honest client leg's exactly.
    const lower = Object.entries(px.regions).filter(
      ([, r]) => r[1] > (px.regions.C_FLIP?.[3] ?? 0),
    );
    for (const p of sab) {
      const a = await decodePngRgba(
        join(fixture, "client-run", MM_NO_FLIPBOOK, "shots", p.shot),
      );
      const b = await decodePngRgba(
        join(fixture, "client-run", MM_HONEST[0], "shots", p.shot),
      );
      if (!a || !b) {
        problems.push(
          `${MM_NO_FLIPBOOK}/${p.shot}: no honest ${MM_HONEST[0]} shot to compare`,
        );
        continue;
      }
      for (const [name, [x0, y0, x1, y1]] of lower) {
        let moved = 0;
        for (let y = y0; y <= y1; y++)
          for (let x = x0; x <= x1; x++) {
            const i = (y * a.width + x) * 4;
            for (let c = 0; c < 4; c++)
              if (a.data[i + c] !== b.data[i + c]) {
                moved++;
                break;
              }
          }
        if (moved > 0)
          problems.push(
            `${MM_NO_FLIPBOOK}/${p.shot}: ${name} ${moved} px differ from the honest leg`,
          );
      }
    }
    out.push(
      check(
        "mm-client-flipbook",
        "PM3: a particles_animation CanvasItemMaterial draws through its template's vertex() over INSTANCE_CUSTOM.z (the flipbook): C_FLIP is the reference within channel 1 on the honest legs, and the no-flipbook sabotage (the builtin, as before PM3) moves C_FLIP beyond it and leaves every cell below C_FLIP's row as the honest leg draws it",
        problems,
        `C_FLIP within channel 1 on ${MM_HONEST.length} legs; no-flipbook beyond it at ${caught.length} of ${sab.length} shots`,
      ),
    );
  }

  if (!skips(MM_PERTURB)) {
    const problems: string[] = [];
    const pairs = await legPairs(ctx, MM_PERTURB, px, skip, problems);
    const after = pairs.filter((p) => p.frame >= SABOTAGE_FRAME);
    const before = pairs.filter((p) => p.frame < SABOTAGE_FRAME);
    if (after.length === 0)
      problems.push(
        `${MM_PERTURB}: no shot at or after frame ${SABOTAGE_FRAME}`,
      );
    else if (!after.some((p) => total(p.other) > 0))
      problems.push(
        `${MM_PERTURB}: within the band after frame ${SABOTAGE_FRAME} (not caught)`,
      );
    for (const p of before)
      if (total(p.other) > 0)
        problems.push(
          `${MM_PERTURB}/${p.shot}: beyond the band before the sabotage (${cells(p.other)})`,
        );
    const caught = after.filter((p) => total(p.other) > 0);
    out.push(
      check(
        "mm-client-catches-perturb-instance",
        "PM3: the capture sabotage perturb-instance (one buffer float + 1.0 from frame 30, on the patch sink) replayed by the client fails mm-client-band after frame 30 and holds it before",
        problems,
        `caught at ${caught.length} of ${after.length} shots after frame ${SABOTAGE_FRAME} (${caught.map((p) => cells(p.other)).join("; ")}); ${before.length} shots before it within the band`,
      ),
    );
  }

  if (!skips(MM_UNDRAWN)) {
    const problems: string[] = [];
    const pairs = await legPairs(ctx, MM_UNDRAWN, px, skip, problems);
    const caught = pairs.filter((p) => total(p.other) > 0);
    if (pairs.length > 0 && caught.length === 0)
      problems.push(`${MM_UNDRAWN}: within the band (not caught)`);
    out.push(
      check(
        "mm-client-catches-undrawn-multimesh",
        "PM3: the receiver sabotage undrawn-multimesh (every add_multimesh skipped, as the client drew before PM3) fails mm-client-band",
        problems,
        `caught at ${caught.length} of ${pairs.length} shots`,
      ),
    );
  }

  if (!skips(MM_IGNORE_IDENTITY)) {
    const problems: string[] = [];
    const it = px.identity_transform;
    const pairs = await legPairs(ctx, MM_IGNORE_IDENTITY, px, skip, problems);
    const allowed = new Set([...(it?.cells ?? []), ...(it?.spill ?? [])]);
    let caught = 0;
    if (!it)
      problems.push(
        "fixtures/gate8-mm/expected.json has no pixels.identity_transform",
      );
    for (const p of pairs) {
      const missed = (it?.cells ?? []).filter((c) => (p.other[c] ?? 0) === 0);
      if (missed.length > 0)
        problems.push(
          `${MM_IGNORE_IDENTITY}/${p.shot}: ${missed.join(", ")} within the band (not caught)`,
        );
      else caught++;
      const stray = Object.entries(p.other).filter(
        ([c, n]) => n > 0 && !allowed.has(c),
      );
      if (stray.length > 0)
        problems.push(
          `${MM_IGNORE_IDENTITY}/${p.shot}: beyond the band outside the identity cells (${cells(Object.fromEntries(stray))})`,
        );
    }
    out.push(
      check(
        "mm-client-catches-ignore-identity-transform",
        "UIT: the receiver sabotage ignore-identity-transform (every /11 use_identity_transform ignored, as every receiver drew before UIT) fails mm-client-band in the identity cells at every shot, and nowhere but those and their spill cells",
        problems,
        `caught at ${caught} of ${pairs.length} shots (${pairs.map((p) => cells(p.other)).join("; ")})`,
      ),
    );
  }
  return out;
}

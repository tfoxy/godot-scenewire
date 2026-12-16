import { createHash } from "node:crypto";
import { decodePngRgba } from "./gate-minus1-checks";
import { type ResolvedRecording, surfaceIsDynamic } from "./render-stream-2";

/** store-bounded's slack beyond |names| + |C|: the display's lag (credit window 2's states). */
export const STORE_SLACK = 2;

interface AppliedTx {
  seq: number;
  frame: number;
  dynamic_sha256?: string;
}

/** The digest receivers write as `dynamic_sha256`, from a resolved transaction: SHA-256 over every
 * `ok` dynamic mesh ascending by id, each surface's (id u32 LE, surface u32 LE, body_sha256). */
export function resolvedDynamicDigest(
  meshes: readonly {
    id: number;
    status: string;
    surfaces: readonly { hash: string | null; body_sha256?: string | null }[];
  }[],
): string {
  const parts: Buffer[] = [];
  const dyn = meshes
    .filter(
      (m) =>
        m.status === "ok" &&
        m.surfaces.length > 0 &&
        surfaceIsDynamic(m.surfaces[0]),
    )
    .sort((a, b) => a.id - b.id);
  for (const m of dyn)
    m.surfaces.forEach((s, k) => {
      const head = Buffer.alloc(8);
      head.writeUInt32LE(m.id, 0);
      head.writeUInt32LE(k, 4);
      parts.push(head);
      parts.push(
        s.body_sha256 ? Buffer.from(s.body_sha256, "hex") : Buffer.alloc(32),
      );
    });
  return createHash("sha256").update(Buffer.concat(parts)).digest("hex");
}

/** Report sequences whose applied dynamic mesh digest differs from the resolved digest. */
export function dynamicAppliedProblems(
  rec: Pick<ResolvedRecording, "transactions">,
  applied: readonly AppliedTx[],
): { problems: string[]; compared: number; dynamicTxs: number } {
  const want = new Map<number, string>();
  const empty = resolvedDynamicDigest([]);
  let dynamicTxs = 0;
  for (const t of rec.transactions) {
    const d = resolvedDynamicDigest(t.state.meshes ?? []);
    if (d !== empty) dynamicTxs++;
    want.set(t.seq, d);
  }
  const problems: string[] = [];
  let compared = 0;
  for (const t of applied) {
    const w = want.get(t.seq);
    if (w === undefined) continue;
    if (t.dynamic_sha256 === undefined) {
      problems.push(`seq ${t.seq}: no dynamic_sha256`);
      continue;
    }
    compared++;
    if (t.dynamic_sha256 !== w)
      problems.push(`seq ${t.seq}: applied bodies differ`);
  }
  return { problems, compared, dynamicTxs };
}

/** Differing pixels between two shots (any RGBA channel), or null when one is missing. */
export async function shotDiff(a: string, b: string): Promise<number | null> {
  const x = await decodePngRgba(a);
  const y = await decodePngRgba(b);
  if (!x || !y) return null;
  if (x.width !== y.width || x.height !== y.height) return x.width * x.height;
  let n = 0;
  for (let i = 0; i < x.data.length; i += 4)
    if (
      x.data[i] !== y.data[i] ||
      x.data[i + 1] !== y.data[i + 1] ||
      x.data[i + 2] !== y.data[i + 2] ||
      x.data[i + 3] !== y.data[i + 3]
    )
      n++;
  return n;
}

export interface Rgba {
  data: Uint8Array;
  width: number;
  height: number;
}

/** Differing pixels per cell (inclusive regions) and outside every cell. */
export function mmCellDiff(
  a: Rgba,
  b: Rgba,
  regions: Readonly<Record<string, readonly [number, number, number, number]>>,
): { cells: Record<string, number>; outside: number } | null {
  if (a.width !== b.width || a.height !== b.height) return null;
  const cells: Record<string, number> = Object.fromEntries(
    Object.keys(regions).map((c) => [c, 0]),
  );
  const entries = Object.entries(regions);
  let outside = 0;
  for (let y = 0; y < a.height; y++)
    for (let x = 0; x < a.width; x++) {
      const i = (y * a.width + x) * 4;
      if (
        a.data[i] === b.data[i] &&
        a.data[i + 1] === b.data[i + 1] &&
        a.data[i + 2] === b.data[i + 2] &&
        a.data[i + 3] === b.data[i + 3]
      )
        continue;
      const hit = entries.find(
        ([, r]) => x >= r[0] && x <= r[2] && y >= r[1] && y <= r[3],
      );
      if (hit) cells[hit[0]]++;
      else outside++;
    }
  return { cells, outside };
}

/** The exact verdict: every differing pixel, by cell (cells in `ignore` not counted). */
export function mmExactProblems(
  d: { cells: Record<string, number>; outside: number },
  ignore: readonly string[] = [],
): string[] {
  const cells = Object.fromEntries(
    Object.entries(d.cells).filter(([c]) => !ignore.includes(c)),
  );
  d = { cells, outside: d.outside };
  const n = Object.values(d.cells).reduce((s, v) => s + v, 0) + d.outside;
  if (n === 0) return [];
  const where = Object.entries(d.cells)
    .filter(([, v]) => v > 0)
    .map(([c, v]) => `${c} ${v}`);
  if (d.outside > 0) where.push(`outside ${d.outside}`);
  return [`${n} px differ (${where.join(", ")})`];
}

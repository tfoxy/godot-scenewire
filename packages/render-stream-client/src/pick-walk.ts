import type { GamePoint } from "./client";
import type { PickSnapshot } from "./core";

// The buffer layout and arithmetic mirror rs-core's PickSnapshot.
const HEADER_WORDS = 5;
const CLIP = 0;
const IGNORE = 2;
const AFFINE = 1;
const SINGULAR = 2;
const { fround } = Math;

/** Item ids that the walk can return, including input ancestors used as proxies. */
export function pickCandidates({ order, u32 }: PickSnapshot): number[] {
  const ids = new Set<number>();
  if (order === "tree") {
    for (let i = HEADER_WORDS; i < u32.length; i += 3) {
      if (u32[i] !== CLIP) ids.add(u32[i + 1]);
    }
  } else {
    for (let i = HEADER_WORDS; i < u32.length; ) {
      const count = u32[i + 4];
      const ignore = u32[i + 1] === IGNORE;
      const hasProxy = ignore && count !== 0;
      if (hasProxy) ids.add(u32[i + 5]);
      else if (!ignore) ids.add(u32[i]);
      i += 5 + count + (hasProxy ? 1 : 0);
    }
  }
  return [...ids];
}

function transformAxis(
  f: Float32Array,
  i: number,
  x: number,
  y: number,
): number {
  return fround(fround(fround(f[i] * x) + fround(f[i + 2] * y)) + f[i + 4]);
}

function contains(f: Float32Array, i: number, x: number, y: number): boolean {
  const rx = f[i],
    ry = f[i + 1];
  return (
    x >= rx && y >= ry && x < fround(rx + f[i + 2]) && y < fround(ry + f[i + 3])
  );
}

function transformedContains(
  f: Float32Array,
  i: number,
  x: number,
  y: number,
): boolean {
  return contains(
    f,
    i + 6,
    transformAxis(f, i, x, y),
    transformAxis(f, i + 1, x, y),
  );
}

interface Hit {
  id: number;
  mapping: number;
  at: number;
}

function treeHit(
  u: Uint32Array,
  f: Float32Array,
  x: number,
  y: number,
): Hit | null {
  let i = HEADER_WORDS;
  let j = 0;
  while (i < u.length) {
    const op = u[i++],
      idOrSkip = u[i++],
      mappingOrSkip = u[i++];
    const inside = transformedContains(f, j, x, y);
    j += 10;
    if (op === CLIP) {
      if (!inside) {
        i += idOrSkip;
        j += mappingOrSkip;
      }
    } else {
      if (inside) return { id: idOrSkip, mapping: mappingOrSkip, at: j };
      if (mappingOrSkip === AFFINE) j += 6;
    }
  }
  return null;
}

function drawnHit(
  u: Uint32Array,
  f: Float32Array,
  x: number,
  y: number,
): Hit | null {
  let i = HEADER_WORDS;
  let j = 0;
  let proxy: Hit | null = null;
  while (i < u.length) {
    const id = u[i++];
    const ignore = u[i++] === IGNORE;
    let outside = false;
    if (u[i++] !== 0) {
      outside =
        x < f[j] ||
        y < f[j + 1] ||
        x >= fround(f[j] + f[j + 2]) ||
        y >= fround(f[j + 1] + f[j + 3]);
      j += 4;
    }
    const mapping = u[i++];
    const count = u[i++];
    const ancestors = i;
    i += count;
    const hasNearest = ignore && count !== 0;
    const inside = !outside && transformedContains(f, j, x, y);
    const at = j + 10;
    j = at + (mapping === AFFINE ? 6 : 0);
    const nearestAt = j;
    const nearestMapping = hasNearest ? u[i++] : 0;
    if (nearestMapping === AFFINE) j += 6;
    if (!inside) continue;
    if (proxy) {
      let ancestor = ancestors;
      while (ancestor < ancestors + count && u[ancestor] !== proxy.id)
        ancestor++;
      if (id !== proxy.id && ancestor === ancestors + count) return proxy;
      if (
        hasNearest &&
        (ancestor === ancestors || ancestor === ancestors + count)
      )
        continue;
    }
    if (!ignore) return { id, mapping, at };
    if (hasNearest)
      proxy = { id: u[ancestors], mapping: nearestMapping, at: nearestAt };
  }
  return proxy;
}

function hitAtBacking({ order, u32, f32 }: PickSnapshot, x: number, y: number) {
  return order === "tree" ? treeHit(u32, f32, x, y) : drawnHit(u32, f32, x, y);
}

/** The picked item, even when its override cannot map the point to game space. */
export function pickItemAt(
  snapshot: PickSnapshot,
  x: number,
  y: number,
): number | null {
  const [rx, ry] = snapshot.ratio;
  return hitAtBacking(snapshot, fround(x * rx), fround(y * ry))?.id ?? null;
}

/** Pick in presentation pixels, mapping through the last drawn override. */
export function pickAt(
  snapshot: PickSnapshot,
  x: number,
  y: number,
): GamePoint | null {
  const {
    ratio: [rx, ry],
    f32,
  } = snapshot;
  const bx = fround(x * rx),
    by = fround(y * ry);
  const hit = hitAtBacking(snapshot, bx, by);
  if (hit?.mapping === SINGULAR) return null;
  const gx = hit?.mapping === AFFINE ? transformAxis(f32, hit.at, bx, by) : bx;
  const gy =
    hit?.mapping === AFFINE ? transformAxis(f32, hit.at + 1, bx, by) : by;
  return {
    item: hit?.id ?? null,
    point: { x: gx / rx, y: gy / ry },
    drawn: { x, y },
  };
}

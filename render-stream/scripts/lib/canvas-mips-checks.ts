// The checks of the canvas inputs runner's mip level legs (fixtures/canvas-inputs/mips.tscn): what a
// recording must hold so that a replay's colours say which level was sampled. Every function takes
// parsed data, so test/canvas-mips-checks.test.ts can alter one value of a real run and see it fail.
//
// The colours a body must hold are mips.json's, which the scene built its textures from. Nothing
// here decodes a whole texture: every level is one plain colour, which each format stores in a
// block form that states it (BC1 equal endpoints, an ASTC void-extent block, UASTC's solid mode).
import { readdir, readFile } from "node:fs/promises";
import { join } from "node:path";
import { zstdDecompressSync } from "node:zlib";

import type { CaptureEvidence } from "./gate2b-checks";

export type Delivery = "passthrough" | "astc" | "basis-uastc";
export type Rgb = [number, number, number];

export interface MipDraw {
  name: string;
  texture: string;
  via: "sprite" | "surface" | "sampler";
  filter: string;
  /** x, y, side, side on screen */
  rect: [number, number, number, number];
  /** the level the engine samples there */
  level: number;
  /** drawn with a plain filter first, and with `filter` from a later frame on */
  late?: true;
}

export interface MipLayout {
  tolerance: number;
  levels: Rgb[];
  textures: Array<{
    name: string;
    size: number;
    format: "rgba8" | "dxt1";
    /** level n holds the colour n + shift of `levels`, wrapping */
    shift: number;
  }>;
  draws: MipDraw[];
}

/** The colour of level `level` of the texture `name`. */
export function levelColour(
  layout: MipLayout,
  name: string,
  level: number,
): Rgb {
  const shift = layout.textures.find((t) => t.name === name)?.shift ?? 0;
  return layout.levels[(level + shift) % layout.levels.length] as Rgb;
}

export interface MipVariant {
  encoding: string;
  format: string | null;
  hash: string;
  payload_bytes: number;
}

export interface MipTexture {
  kind: string;
  status: string;
  format: string | null;
  source_format?: string | null;
  width: number;
  height: number;
  mipmaps: boolean;
  hash: string | null;
  payload_bytes: number;
  variants: MipVariant[];
}

export interface MipItem {
  xform: number[];
  texture_filter: string;
  material?: number | null;
  commands: Array<{
    op: string;
    tex?: number | null;
    rect?: number[];
  }>;
}

export interface MipMaterial {
  id: number;
  status: string;
  params: Array<{ name: string; value: unknown }>;
}

export interface MipSession {
  canvas2d?: {
    version: number;
    mipmap_blend: string;
    anisotropy: number;
    mipmap_bias: number;
  };
  resources?: { texture_delivery?: { mode?: string } };
}

const near = (a: ArrayLike<number>, b: Rgb, tolerance: number) =>
  b.every((v, i) => Math.abs(v - (a[i] ?? -256)) <= tolerance);

// --- payload bodies ---------------------------------------------------------------------------

/** A level's distinct colours, and why it cannot be read. */
interface Level {
  width: number;
  height: number;
  colours: Rgb[];
  problem?: string;
}

const expand5 = (v: number) => (v << 3) | (v >> 2);
const expand6 = (v: number) => (v << 2) | (v >> 4);

/** One block's colour, or why the block is not a plain one. */
const BLOCKS: Record<
  string,
  { bytes: number; colour: (b: Uint8Array) => Rgb | string }
> = {
  DXT1: {
    bytes: 8,
    colour: (b) => {
      const c0 = (b[0] as number) | ((b[1] as number) << 8);
      const c1 = (b[2] as number) | ((b[3] as number) << 8);
      if (c0 !== c1 || b[4] || b[5] || b[6] || b[7])
        return "a BC1 block of more than one colour";
      return [expand5(c0 >> 11), expand6((c0 >> 5) & 63), expand5(c0 & 31)];
    },
  },
  ASTC_4x4: {
    bytes: 16,
    colour: (b) => {
      // Void-extent, LDR: block mode 0x1FC, then R, G, B, A as UNORM16 in the last eight bytes.
      if (b[0] !== 0xfc || ((b[1] as number) & 3) !== 1)
        return "an ASTC block that is not a constant colour";
      return [b[9] as number, b[11] as number, b[13] as number];
    },
  },
  UASTC: {
    bytes: 16,
    colour: (b) => {
      // Mode 8, the solid colour mode: a 5-bit mode code, then R, G, B, A in 8 bits each.
      if (((b[0] as number) & 31) !== 0x17)
        return "a UASTC block that is not a solid colour";
      const byte = (i: number) =>
        (((b[i] as number) >> 5) | ((b[i + 1] as number) << 3)) & 255;
      return [byte(0), byte(1), byte(2)];
    },
  },
};

const TEXEL_BYTES: Record<string, number> = { RGB8: 3, RGBA8: 4 };

function levelBytes(format: string, width: number, height: number) {
  const block = BLOCKS[format];
  if (block) return Math.ceil(width / 4) * Math.ceil(height / 4) * block.bytes;
  const texel = TEXEL_BYTES[format];
  return texel === undefined ? undefined : width * height * texel;
}

function readLevel(
  format: string,
  width: number,
  height: number,
  data: Uint8Array,
): Level {
  const block = BLOCKS[format];
  const step = block ? block.bytes : (TEXEL_BYTES[format] as number);
  const seen = new Map<string, Rgb>();
  for (let at = 0; at < data.length; at += step) {
    const piece = data.subarray(at, at + step);
    const colour = block
      ? block.colour(piece)
      : ([piece[0], piece[1], piece[2]] as Rgb);
    if (typeof colour === "string")
      return { width, height, colours: [], problem: colour };
    seen.set(colour.join(), colour);
  }
  return { width, height, colours: [...seen.values()] };
}

const GRT1 = [0x47, 0x52, 0x54, 0x31, 0x0d, 0x0a, 0x1a, 0x0a];
const KTX2 = [
  0xab, 0x4b, 0x54, 0x58, 0x20, 0x32, 0x30, 0xbb, 0x0d, 0x0a, 0x1a, 0x0a,
];

/** The levels of a texture payload, as many as its bytes hold. */
export function payloadLevels(bytes: Uint8Array): {
  format: string;
  levels: Level[];
  problem?: string;
} {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  if (KTX2.every((v, i) => bytes[i] === v)) {
    let width = view.getUint32(20, true);
    let height = view.getUint32(24, true);
    const count = view.getUint32(40, true);
    const zstd = view.getUint32(44, true) === 2;
    const levels: Level[] = [];
    for (let i = 0; i < count; i++) {
      const entry = 80 + 24 * i;
      const offset = Number(view.getBigUint64(entry, true));
      const length = Number(view.getBigUint64(entry + 8, true));
      let data = bytes.subarray(offset, offset + length);
      if (zstd) data = new Uint8Array(zstdDecompressSync(data));
      if (data.length !== levelBytes("UASTC", width, height))
        return { format: "UASTC", levels, problem: `level ${i} length` };
      levels.push(readLevel("UASTC", width, height, data));
      width = Math.max(1, width >> 1);
      height = Math.max(1, height >> 1);
    }
    return { format: "UASTC", levels };
  }
  if (!GRT1.every((v, i) => bytes[i] === v))
    return { format: "?", levels: [], problem: "neither GRT1 nor KTX2" };
  const metaLength = view.getUint32(8, true);
  const meta = JSON.parse(
    new TextDecoder().decode(bytes.subarray(12, 12 + metaLength)),
  ) as { format: string; width: number; height: number; mipmaps: boolean };
  const data = bytes.subarray(16 + metaLength);
  const levels: Level[] = [];
  let { width, height } = meta;
  let at = 0;
  while (at < data.length) {
    const length = levelBytes(meta.format, width, height);
    if (length === undefined || at + length > data.length)
      return { format: meta.format, levels, problem: "level length" };
    levels.push(
      readLevel(meta.format, width, height, data.subarray(at, at + length)),
    );
    at += length;
    if (width === 1 && height === 1) break;
    width = Math.max(1, width >> 1);
    height = Math.max(1, height >> 1);
  }
  return at === data.length
    ? { format: meta.format, levels }
    : { format: meta.format, levels, problem: "bytes after the last level" };
}

/** A body holds the whole chain of `size`, each level the plain colour the scene made. */
function bodyProblems(
  layout: MipLayout,
  bytes: Uint8Array | undefined,
  format: string,
  name: string,
  size: number,
): string[] {
  if (!bytes) return ["is not in the store"];
  const body = payloadLevels(bytes);
  const problems = body.problem ? [body.problem] : [];
  if (body.format !== format) problems.push(`holds ${body.format}`);
  const chain = Math.log2(size) + 1;
  if (body.levels.length !== chain)
    problems.push(`${body.levels.length} levels of ${chain}`);
  body.levels.forEach((level, i) => {
    const want = levelColour(layout, name, i);
    if (level.width !== size >> i || level.height !== size >> i)
      problems.push(`level ${i} is ${level.width}x${level.height}`);
    if (level.problem) problems.push(`level ${i}: ${level.problem}`);
    else if (
      level.colours.length === 0 ||
      !level.colours.every((c) => near(c, want, layout.tolerance))
    )
      problems.push(
        `level ${i} holds ${JSON.stringify(level.colours.slice(0, 3))}, not ${JSON.stringify(want)}`,
      );
  });
  return problems;
}

// --- the recording ----------------------------------------------------------------------------

/** What each texture of mips.json is delivered as: the chosen body kind, so that a decoded body
 * cannot stand in for the block, ASTC or Basis one. */
const KINDS: Record<
  string,
  (delivery: Delivery) => Array<[encoding: string, format: string | null]>
> = {
  decoded: () => [],
  block: () => [["block", "DXT1"]],
  encoded: (delivery) =>
    delivery === "astc"
      ? [["astc", "ASTC_4x4"]]
      : delivery === "basis-uastc"
        ? [["uastc", null]]
        : [],
};

export function bodyKindProblems(
  layout: MipLayout,
  delivery: Delivery,
  textures: Record<string, MipTexture | undefined>,
  bodies: ReadonlyMap<string, Uint8Array>,
): string[] {
  const problems: string[] = [];
  for (const { name, size, format } of layout.textures) {
    const entry = textures[name];
    if (!entry) {
      problems.push(`${name}: not in the recording`);
      continue;
    }
    if (
      entry.kind !== "image" ||
      entry.status !== "ok" ||
      !entry.mipmaps ||
      entry.width !== size ||
      entry.height !== size ||
      (entry.source_format ?? null) !== (format === "dxt1" ? "DXT1" : null) ||
      !(entry.format !== null && entry.format in TEXEL_BYTES)
    ) {
      problems.push(`${name}: ${JSON.stringify({ ...entry, variants: [] })}`);
      continue;
    }
    const want = KINDS[name]?.(delivery) ?? [];
    const got = entry.variants.map((v) => [v.encoding, v.format]);
    if (JSON.stringify(got) !== JSON.stringify(want))
      problems.push(
        `${name}: variants ${JSON.stringify(got)}, expected ${JSON.stringify(want)}`,
      );
    const listed: Array<[label: string, hash: string, format: string]> = [
      ["decoded", entry.hash ?? "", entry.format],
      ...entry.variants.map((v): [string, string, string] => [
        v.encoding,
        v.hash,
        v.format ?? "UASTC",
      ]),
    ];
    for (const [label, hash, stored] of listed)
      problems.push(
        ...bodyProblems(layout, bodies.get(hash), stored, name, size).map(
          (p) => `${name} ${label} body ${p}`,
        ),
      );
  }
  return problems;
}

/** The session states the grant, the level blending the fixture's project has (Godot's default,
 * linear) and the delivery the leg asked for. */
export function sessionProblems(
  session: MipSession | undefined,
  delivery: Delivery,
  granted: boolean,
): string[] {
  const problems: string[] = [];
  const mode = session?.resources?.texture_delivery?.mode;
  if (mode !== delivery) problems.push(`delivery mode ${mode}`);
  const grant = session?.canvas2d;
  if (!granted) {
    if (grant !== undefined) problems.push("a canvas2d grant");
  } else if (
    grant?.version !== 1 ||
    grant.mipmap_blend !== "linear" ||
    !(grant.anisotropy > 1) ||
    grant.mipmap_bias !== 0
  )
    problems.push(`canvas2d ${JSON.stringify(grant)}`);
  return problems;
}

/** A session without the grant has no `canvas2d` key in any record. */
export function offProblems(
  metas: ReadonlyArray<Record<string, unknown>>,
): string[] {
  const problems = metas
    .filter((m) => "canvas2d" in m)
    .map((m) => `a ${m.type} record has "canvas2d"`);
  if (metas.length === 0) problems.push("no record");
  return problems;
}

/** Every draw of mips.json is an item of the recorded state at its rectangle, with its filter,
 * its reduced size and its texture. `first` holds the filter of the item at `x,y` in the first
 * transaction that has it: a `late` draw starts without mipmaps. */
export function drawProblems(
  layout: MipLayout,
  ids: Record<string, number | undefined>,
  items: readonly MipItem[],
  materials: readonly MipMaterial[],
  first: ReadonlyMap<string, string>,
): string[] {
  const problems: string[] = [];
  for (const draw of layout.draws) {
    const [x, y, side] = draw.rect;
    const found = items.filter(
      (i) => i.xform[4] === x && i.xform[5] === y && i.commands.length > 0,
    );
    const item = found[0];
    if (found.length !== 1 || !item) {
      problems.push(`${draw.name}: ${found.length} items at ${x},${y}`);
      continue;
    }
    const id = ids[draw.texture];
    // The sampler draw's own filter has no mipmaps: only its uniform's hint selects a level.
    const filter = draw.via === "sampler" ? "nearest" : draw.filter;
    if (item.texture_filter !== filter)
      problems.push(`${draw.name}: filter ${item.texture_filter}`);
    const started = first.get(`${x},${y}`);
    if (draw.late && started !== "nearest")
      problems.push(`${draw.name}: first drawn with ${started}`);
    const command = item.commands[0];
    if (draw.via === "surface") {
      if (command?.op !== "add_mesh" || command.tex !== id)
        problems.push(`${draw.name}: ${JSON.stringify(command)}`);
      continue;
    }
    const drawn = (command?.rect?.[2] ?? 0) * (item.xform[0] ?? 0);
    if (drawn !== side) problems.push(`${draw.name}: ${drawn} px wide`);
    if (draw.via === "sprite") {
      if (command?.tex !== id)
        problems.push(`${draw.name}: texture ${command?.tex}, not ${id}`);
      continue;
    }
    const material = materials.find((m) => m.id === item.material);
    const value = material?.params.find((p) => p.name === "chain")?.value;
    if (
      material?.status !== "ok" ||
      (value as { tex?: number } | undefined)?.tex !== id
    )
      problems.push(`${draw.name}: material ${JSON.stringify(material)}`);
  }
  if (layout.draws.length === 0) problems.push("no draw");
  return problems;
}

/** The rendered leg's colours are the named levels', so a replay can be held to mips.json. */
export function pixelProblems(
  layout: MipLayout,
  lines: ReadonlyArray<{ pixel?: string; rgb?: number[] }>,
): string[] {
  const problems: string[] = [];
  for (const draw of layout.draws) {
    const drawn = lines.find((l) => l.pixel === draw.name)?.rgb;
    const want = levelColour(layout, draw.texture, draw.level);
    if (!drawn || !near(drawn, want, layout.tolerance))
      problems.push(
        `${draw.name}: the engine drew ${JSON.stringify(drawn)}, level ${draw.level} is ${JSON.stringify(want)}`,
      );
  }
  if (layout.draws.length === 0) problems.push("no draw");
  return problems;
}

/** The headless engine records the bodies the rendered one does. A hash covers a body's bytes and
 * with them its levels. */
export function sameBodyProblems(
  headless: Record<string, MipTexture | undefined>,
  rendered: Record<string, MipTexture | undefined>,
): string[] {
  const describe = (t: MipTexture | undefined) =>
    JSON.stringify(
      t && [
        t.format,
        t.source_format ?? null,
        t.width,
        t.height,
        t.mipmaps,
        t.hash,
        t.payload_bytes,
        t.variants.map((v) => [v.encoding, v.format, v.hash, v.payload_bytes]),
      ],
    );
  const names = Object.keys({ ...headless, ...rendered }).sort();
  if (names.length === 0) return ["no texture"];
  return names
    .filter((n) => describe(headless[n]) !== describe(rendered[n]))
    .map(
      (n) =>
        `${n}: headless ${describe(headless[n])}, rendered ${describe(rendered[n])}`,
    );
}

// --- a leg's evidence --------------------------------------------------------------------------

export interface MipEvidence {
  session: MipSession | undefined;
  /** the fixture's textures by their mips.json name, as the last transaction holds them */
  textures: Record<string, MipTexture | undefined>;
  ids: Record<string, number | undefined>;
  items: MipItem[];
  materials: MipMaterial[];
  /** the filter of the item at `x,y` in the first transaction that draws there */
  first: Map<string, string>;
  /** payload bytes by hash: every body a fixture texture names, from the leg's store */
  bodies: Map<string, Uint8Array>;
  lines: Array<{ name?: string; rid?: string; pixel?: string; rgb?: number[] }>;
}

export async function mipEvidence(
  capture: CaptureEvidence,
  layout: MipLayout,
): Promise<MipEvidence> {
  const text = await readFile(join(capture.dir, "steps.jsonl"), "utf8").catch(
    () => "",
  );
  const lines = text
    .split("\n")
    .filter((l) => l !== "")
    .map((l) => JSON.parse(l) as MipEvidence["lines"][number]);
  const state = capture.full.recording?.transactions.at(-1)?.state;
  const ids: MipEvidence["ids"] = {};
  const textures: MipEvidence["textures"] = {};
  for (const { name } of layout.textures) {
    const rid = lines.find((l) => l.name === name)?.rid;
    ids[name] =
      capture.hook.lines.find((l) => l.rid === rid && l.id !== null)?.id ??
      undefined;
    textures[name] = state?.textures.find((t) => t.id === ids[name]) as
      | MipTexture
      | undefined;
  }
  const store = join(capture.dir, "store", "sha256");
  const files = await readdir(store).catch(() => []);
  const bodies = new Map<string, Uint8Array>();
  for (const entry of Object.values(textures)) {
    for (const hash of [
      entry?.hash,
      ...(entry?.variants ?? []).map((v) => v.hash),
    ]) {
      const file = files.find((f) => hash && f.split(".")[0] === hash);
      if (hash && file)
        bodies.set(hash, new Uint8Array(await readFile(join(store, file))));
    }
  }
  const first: MipEvidence["first"] = new Map();
  for (const t of capture.full.recording?.transactions ?? []) {
    for (const item of t.state.items as unknown as MipItem[]) {
      const at = `${item.xform[4]},${item.xform[5]}`;
      if (item.commands.length > 0 && !first.has(at))
        first.set(at, item.texture_filter);
    }
  }
  return {
    first,
    session: capture.full.metas[0] as MipSession | undefined,
    textures,
    ids,
    items: (state?.items ?? []) as unknown as MipItem[],
    materials: (state?.materials ?? []) as unknown as MipMaterial[],
    bodies,
    lines,
  };
}

/** What each fixture texture must be uploaded as, under the formats the context offers. */
export function expectedUploads(
  layout: MipLayout,
  delivery: Delivery,
  gpuFormats: string,
): { uploads: Record<string, string>; notCovered: string[] } {
  const families = gpuFormats.split(",");
  const uploads: Record<string, string> = {};
  const notCovered: string[] = [];
  const want = (name: string, encoding: string, offered: boolean) => {
    uploads[name] = offered ? encoding : "decoded";
    if (!offered)
      notCovered.push(`${name}: no ${encoding} in "${gpuFormats}", decoded`);
  };
  for (const { name } of layout.textures) uploads[name] = "decoded";
  want("block", "block", families.includes("s3tc"));
  if (delivery === "astc") want("encoded", "astc", families.includes("astc"));
  else if (delivery === "basis-uastc")
    want(
      "encoded",
      "uastc",
      families.includes("astc") || families.includes("bptc"),
    );
  return { uploads, notCovered };
}

/** Whether a replay succeeds, and the last line it prints when a wanted format is missing. A
 * format that was not covered fails the replay on either renderer, since the decoded fallback was
 * checked in its place; the line says so, so that the failure is not read as a wrong picture.
 * `passed` is false when a check failed or a leg did not run. */
export function replayVerdict(
  legs: Array<{ not_covered: string[] }>,
  passed: boolean,
): { success: boolean; line: string | null } {
  if (!legs.some((leg) => leg.not_covered.length > 0))
    return { success: passed, line: null };
  const rest = passed ? "every check that ran passed" : "checks failed too";
  return {
    success: false,
    line: `canvas-mips-replay: FAIL: missing format (see NOT COVERED above); ${rest}`,
  };
}

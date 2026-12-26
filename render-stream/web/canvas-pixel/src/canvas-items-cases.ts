// Copied from packages/test-harness/src/canvas-pixel/canvas-items-cases.ts at 735ee1d98.
/**
 * The fixed lists of `test/canvasItemsRustPixel.test.ts`: each case is ONE spec drawn twice, once
 * as a packed `PDL1` list through the Rust `canvas-items` executor and once
 * as the equivalent `@godot-scene-web/canvas` `DrawList` (DRAW_TEXTURED_MESH with vertex colours,
 * a tint, straight-alpha bindings and sampling options) through the TypeScript executor, which
 * is the spec of record. The two shots must be byte-identical.
 *
 * WHERE THE TWO PATHS COMPUTE DIFFERENTLY, THE INPUTS ARE CHOSEN SO BOTH ARE EXACT:
 * - TypeScript transforms every vertex on the CPU in f64 and stores f32; Rust transforms on the
 *   GPU in f32 (possibly fused). Every transform entry here is 0, ±0.5, ±1, ±1.5 or ±2 and every
 *   origin and local position an integer or half-integer, so each product and sum is exact in
 *   both and the design positions are bit-equal.
 * - TypeScript premultiplies the modulate in JS and uploads the tint as f32; Rust multiplies the
 *   f32 modulate in the vertex shader. The page computes the tint as `fround(fround(c) ·
 *   fround(a))`, the correctly rounded f32 product, which is what an IEEE f32 multiply gives.
 * - The projection is `[2/w, -2/h, -1, 1]` in both, the f64 quotient rounded to f32.
 * Everything else (the interpolation, the sampler, the fragment arithmetic, the blend, the
 * RGB10_A2 conversion, the rounding blit) runs on the same GPU with the same shader expressions.
 *
 * Pure data: no DOM, imported by the page and by the test.
 */

export type Rgba = readonly [number, number, number, number];
export type Blend = "mix" | "add" | "sub" | "mul" | "premul_alpha" | "disabled";
export type Wrap = "clamp" | "repeat" | "mirror";
export type Filter = "nearest" | "linear";
export type TargetFormat = "rgb10a2" | "rgba8";

export interface ItemSpec {
  /** Godot `Transform2D` columns `x.x, x.y, y.x, y.y, origin.x, origin.y`. */
  xform: readonly [number, number, number, number, number, number];
  /** STRAIGHT modulate. */
  modulate: Rgba;
}

export interface VertexSpec {
  pos: readonly [number, number];
  uv: readonly [number, number];
  /** STRAIGHT colour. */
  color: Rgba;
}

/** One draw: a mesh of one item with its state. */
export interface MeshSpec {
  item: number;
  /** 0 is the white texel. */
  texture: number;
  filter: Filter;
  wrap: Wrap;
  blend: Blend;
  /** Top-left `[x, y, w, h]` in target pixels. */
  scissor?: readonly [number, number, number, number];
  /** `Draw::program`: 0 (absent) the builtin, else a binding slot + 1 (item-space programs). */
  program?: number;
  /** `DRAW_MSDF` with `Draw::msdf` `[px_range, outline]`; absent for a plain draw. */
  msdf?: readonly [number, number];
  /** `DRAW_UNTEXTURED` (texture 0, the builtin program, no MSDF); its item's row carries
   *  `ITEM_UNTEXTURED` when every mesh of the item is untextured. The TypeScript spec draws it as
   *  any white mesh. */
  untextured?: boolean;
  /** A mipmap filter (`Sampler::MIPMAP` and `DRAW_LOWER_LEVELS`, what the draw list carries for a
   *  `canvas2d` session). */
  levels?: MipmapSpec;
  vertices: readonly VertexSpec[];
  /** Triangle list into `vertices`. */
  indices: readonly number[];
}

/** How a mipmap filter reads the levels below level 0. */
export interface MipmapSpec {
  /** Blend the two nearest levels (else take the nearest one). */
  blend?: boolean;
  /** A power of two; 1 or absent for an isotropic filter. */
  anisotropy?: number;
}

export interface TextureSpec {
  id: number;
  width: number;
  height: number;
  /** Straight RGBA8. */
  rgba: Uint8Array;
  /** The levels below level 0, straight RGBA8, level 1 first and packed. */
  lower?: Uint8Array;
}

export interface ItemsCase {
  name: string;
  width: number;
  height: number;
  format: TargetFormat;
  /** STRAIGHT clear colour. */
  clear: Rgba;
  /** `Target::opaque`: Godot's non-transparent render target's blend arithmetic. */
  opaque?: boolean;
  textures: readonly TextureSpec[];
  meshes: readonly MeshSpec[];
  /** One entry per frame: the items of that frame. Frames after the first change ONLY items. */
  frames: readonly (readonly ItemSpec[])[];
}

const f32 = Math.fround;
const IDENTITY: ItemSpec["xform"] = [1, 0, 0, 1, 0, 0];
const WHITE: Rgba = [1, 1, 1, 1];

/** The tint the TypeScript executor takes: the f32 product a GPU multiply gives, or the modulate as given
 *  for premul_alpha. */
export function tintOf(modulate: Rgba, blend: Blend): Rgba {
  if (blend === "premul_alpha") return modulate.map(f32) as unknown as Rgba;
  const a = f32(modulate[3]);
  return [
    f32(f32(modulate[0]) * a),
    f32(f32(modulate[1]) * a),
    f32(f32(modulate[2]) * a),
    a,
  ];
}

const BLEND_CODES: Record<Blend, number> = {
  mix: 0,
  add: 1,
  sub: 2,
  mul: 3,
  premul_alpha: 4,
  disabled: 5,
};
const WRAP_CODES: Record<Wrap, number> = { clamp: 0, repeat: 1, mirror: 2 };

export function samplerBits(mesh: MeshSpec): number {
  const bits =
    (mesh.filter === "linear" ? 1 : 0) | (WRAP_CODES[mesh.wrap] << 1);
  if (!mesh.levels) return bits;
  // Sampler::MIPMAP 8, MIPMAP_LINEAR 16, log2 of the anisotropy from bit 5.
  return (
    bits |
    8 |
    (mesh.levels.blend ? 16 : 0) |
    (Math.log2(mesh.levels.anisotropy ?? 1) << 5)
  );
}

/** The state `gsw_canvas_draw_list::mergeable` compares, as a key (texture and sampler apart). */
function stateKey(mesh: MeshSpec): string {
  return [
    BLEND_CODES[mesh.blend],
    mesh.program ?? 0,
    mesh.scissor ? mesh.scissor.join(",") : "-",
    mesh.msdf ? mesh.msdf.join(",") : "-",
  ].join("|");
}

/** Draw calls the Rust executor must issue: runs of adjacent meshes with equal state (their index
 *  ranges always touch, since meshes are packed in order). (`gsw_canvas_draw_list::merged`):
 *  an untextured mesh matches any texture and sampler, and a run that was untextured so far takes
 *  the first textured mesh's. */
export function expectedDrawCalls(spec: ItemsCase): number {
  let calls = 0;
  let run: { key: string; tex: string | null } | null = null;
  for (const mesh of spec.meshes) {
    if (mesh.indices.length === 0) continue;
    const key = stateKey(mesh);
    const tex = mesh.untextured ? null : `${mesh.texture}|${samplerBits(mesh)}`;
    if (
      run !== null &&
      run.key === key &&
      (run.tex === null || tex === null || run.tex === tex)
    ) {
      run.tex = run.tex ?? tex;
      continue;
    }
    calls += 1;
    run = { key, tex };
  }
  return calls;
}

/** `ITEM_UNTEXTURED` (bit 30) for an item whose every mesh is untextured. */
function itemFlags(spec: ItemsCase, item: number): number {
  const own = spec.meshes.filter((m) => m.item === item);
  return own.length > 0 && own.every((m) => m.untextured) ? 0x40000000 : 0;
}

/** `PDL1` (see `gsw_canvas_draw_list::pdl1`) of `spec` with frame `frame`'s items: version 1
 * (44-byte draws) unless a mesh is an MSDF draw, then version 2 (52-byte draws). */
export function encodePdl1(spec: ItemsCase, frame: number): Uint8Array {
  const items = spec.frames[frame];
  const vertexCount = spec.meshes.reduce((n, m) => n + m.vertices.length, 0);
  const indexCount = spec.meshes.reduce((n, m) => n + m.indices.length, 0);
  const version = spec.meshes.some((m) => m.msdf) ? 2 : 1;
  const bytes = new ArrayBuffer(
    52 +
      items.length * 48 +
      vertexCount * 36 +
      indexCount * 4 +
      spec.meshes.length * (version === 2 ? 52 : 44),
  );
  const view = new DataView(bytes);
  let o = 0;
  const u32 = (v: number): void => {
    view.setUint32(o, v, true);
    o += 4;
  };
  const i32 = (v: number): void => {
    view.setInt32(o, v, true);
    o += 4;
  };
  const fl = (v: number): void => {
    view.setFloat32(o, v, true);
    o += 4;
  };
  for (const c of "PDL1") {
    view.setUint8(o, c.charCodeAt(0));
    o += 1;
  }
  u32(version);
  u32(spec.width);
  u32(spec.height);
  // The format word's bit 8 is `Target::opaque`.
  u32((spec.format === "rgb10a2" ? 0 : 1) | (spec.opaque ? 0x100 : 0));
  for (const c of spec.clear) fl(c);
  u32(items.length);
  u32(vertexCount);
  u32(indexCount);
  u32(spec.meshes.length);
  items.forEach((item, i) => {
    for (const v of item.xform) fl(v);
    for (const v of item.modulate) fl(v);
    u32(itemFlags(spec, i));
    u32(0);
  });
  for (const mesh of spec.meshes) {
    for (const vertex of mesh.vertices) {
      fl(vertex.pos[0]);
      fl(vertex.pos[1]);
      fl(vertex.uv[0]);
      fl(vertex.uv[1]);
      for (const v of vertex.color) fl(v);
      u32(mesh.item);
    }
  }
  let base = 0;
  for (const mesh of spec.meshes) {
    for (const index of mesh.indices) u32(base + index);
    base += mesh.vertices.length;
  }
  let first = 0;
  for (const mesh of spec.meshes) {
    u32(first);
    u32(mesh.indices.length);
    u32(mesh.texture);
    u32(samplerBits(mesh));
    u32(BLEND_CODES[mesh.blend]);
    u32(mesh.program ?? 0);
    const scissor = mesh.scissor ?? [0, 0, 0, 0];
    for (const v of scissor) i32(v);
    // Draw::flags: DRAW_SCISSOR 1, DRAW_MSDF 2, DRAW_UNTEXTURED 4, DRAW_LOWER_LEVELS 512.
    u32(
      (mesh.scissor ? 1 : 0) |
        (mesh.msdf ? 2 : 0) |
        (mesh.untextured ? 4 : 0) |
        (mesh.levels ? 512 : 0),
    );
    if (version === 2) {
      fl(mesh.msdf?.[0] ?? 0);
      fl(mesh.msdf?.[1] ?? 0);
    }
    first += mesh.indices.length;
  }
  if (o !== bytes.byteLength) throw new Error("PDL1 size mismatch");
  return new Uint8Array(bytes);
}

// ---- builders -------------------------------------------------------------

export interface QuadOptions {
  item?: number;
  texture?: number;
  filter?: Filter;
  wrap?: Wrap;
  blend?: Blend;
  scissor?: readonly [number, number, number, number];
  levels?: MipmapSpec;
  /** Corner colours top-left, top-right, bottom-right, bottom-left (STRAIGHT). */
  colors?: readonly [Rgba, Rgba, Rgba, Rgba];
  /** `[u0, v0, u1, v1]`. */
  uv?: readonly [number, number, number, number];
  program?: number;
  /** An MSDF draw's `[px_range, outline]`. */
  msdf?: readonly [number, number];
  /** `DRAW_UNTEXTURED` (white texel, builtin program). */
  untextured?: boolean;
}

/** An axis-aligned quad in item-local space, two triangles. */
export function quad(
  x: number,
  y: number,
  w: number,
  h: number,
  options: QuadOptions = {},
): MeshSpec {
  const c = options.colors ?? [WHITE, WHITE, WHITE, WHITE];
  const [u0, v0, u1, v1] = options.uv ?? [0, 0, 1, 1];
  return {
    item: options.item ?? 0,
    texture: options.texture ?? 0,
    filter: options.filter ?? "nearest",
    wrap: options.wrap ?? "clamp",
    blend: options.blend ?? "mix",
    scissor: options.scissor,
    ...(options.program ? { program: options.program } : {}),
    ...(options.msdf ? { msdf: options.msdf } : {}),
    ...(options.untextured ? { untextured: true } : {}),
    ...(options.levels ? { levels: options.levels } : {}),
    vertices: [
      { pos: [x, y], uv: [u0, v0], color: c[0] },
      { pos: [x + w, y], uv: [u1, v0], color: c[1] },
      { pos: [x + w, y + h], uv: [u1, v1], color: c[2] },
      { pos: [x, y + h], uv: [u0, v1], color: c[3] },
    ],
    indices: [0, 1, 2, 0, 2, 3],
  };
}

const solid = (color: Rgba): QuadOptions["colors"] => [
  color,
  color,
  color,
  color,
];

export function texture(
  id: number,
  width: number,
  height: number,
  texels: readonly Rgba[],
): TextureSpec {
  const rgba = new Uint8Array(width * height * 4);
  texels.forEach((t, i) => {
    rgba.set(t, i * 4);
  });
  return { id, width, height, rgba };
}

/** A deterministic f32-friendly value in [0, 1]. */
function unitValue(seed: number): number {
  return f32((((seed * 2654435761) >>> 0) % 1000) / 999);
}

const items1 = (item: ItemSpec): readonly (readonly ItemSpec[])[] => [[item]];

// ---- textures --------------------------------------------------------------

/** 4x4: an opaque 2x2 centre inside a ring whose alpha and colour differ sharply (straight). */
const EDGE_TEXELS: Rgba[] = (() => {
  const out: Rgba[] = [];
  for (let y = 0; y < 4; y += 1) {
    for (let x = 0; x < 4; x += 1) {
      const centre = x > 0 && x < 3 && y > 0 && y < 3;
      out.push(
        centre
          ? [230 - 40 * x, 30 + 60 * y, 90, 255]
          : [20, 200, 240, (x + y) % 2 === 0 ? 0 : 96],
      );
    }
  }
  return out;
})();

/** A 4x1 page with one translucent texel (straight). */
const WRAP_PAGE: Rgba[] = [
  [40, 0, 0, 255],
  [0, 180, 0, 160],
  [0, 0, 220, 255],
  [200, 160, 0, 64],
];

/** 2x2 premultiplied CONTENT (rgb <= a), for premul_alpha. */
const PREMUL_CONTENT: Rgba[] = [
  [100, 50, 0, 128],
  [20, 60, 90, 96],
  [200, 200, 200, 255],
  [0, 0, 0, 0],
];

/** 2x2 straight texels for the many-items case. */
const CHECKER: Rgba[] = [
  [255, 255, 255, 255],
  [255, 128, 0, 200],
  [0, 128, 255, 120],
  [40, 40, 40, 255],
];

// ---- the cases ---------------------------------------------------------------

const S = 64;

function solidQuads(): ItemsCase {
  return {
    name: "solidQuads",
    width: S,
    height: S,
    format: "rgb10a2",
    clear: [0.1, 0.2, 0.3, 1],
    textures: [],
    meshes: [
      quad(4, 4, 32, 24, { colors: solid([1, 0, 0, 1]) }),
      quad(20, 12, 36, 30, { colors: solid([0, 1, 0, 0.5]) }),
      quad(8, 30, 50, 28, { colors: solid([0.9, 0.3, 0.6, 0.35]) }),
      quad(0, 50, 64, 14, { colors: solid([0.05, 0.05, 0.05, 0.8]) }),
    ],
    frames: items1({ xform: IDENTITY, modulate: WHITE }),
  };
}

/** Colour AND alpha vary across the quad (as the canvas modes suite's vertexGradient), plus a vertical one. */
function gradient(format: TargetFormat): ItemsCase {
  const left: Rgba = [1, 0.5, 0, 1];
  const right: Rgba = [0, 0.5, 1, 0];
  return {
    name: format === "rgb10a2" ? "gradientRgb10a2" : "gradientRgba8",
    width: S,
    height: S,
    format,
    clear: [0.25, 0.25, 0.25, 1],
    textures: [],
    meshes: [
      quad(0, 0, S, 40, { colors: [left, right, right, left] }),
      quad(8, 24, 48, 40, {
        colors: [
          [0.2, 0.9, 0.4, 0.9],
          [0.2, 0.9, 0.4, 0.9],
          [0.8, 0.1, 0.7, 0.1],
          [0.8, 0.1, 0.7, 0.1],
        ],
      }),
    ],
    frames: items1({ xform: IDENTITY, modulate: WHITE }),
  };
}

/** A textured triangle fan (not a quad) with per-vertex colours and a translucent modulate,
 *  scaled 2x and translated by the item. */
function texturedMesh(): ItemsCase {
  const ring: [number, number][] = [
    [8, 0],
    [14, 4],
    [16, 10],
    [12, 16],
    [4, 16],
    [0, 10],
    [2, 4],
  ];
  const colors: Rgba[] = [
    [1, 1, 1, 1],
    [1, 0.5, 0.25, 1],
    [0.5, 1, 0.5, 0.75],
    [0.25, 0.5, 1, 0.5],
    [1, 1, 0, 1],
    [0, 1, 1, 0.25],
    [1, 0, 1, 1],
  ];
  const centre: VertexSpec = {
    pos: [8, 8],
    uv: [0.5, 0.5],
    color: [1, 1, 1, 1],
  };
  const vertices: VertexSpec[] = [
    centre,
    ...ring.map(
      ([x, y], i): VertexSpec => ({
        pos: [x, y],
        uv: [x / 16, y / 16],
        color: colors[i],
      }),
    ),
  ];
  const indices: number[] = [];
  for (let i = 0; i < ring.length; i += 1)
    indices.push(0, 1 + i, 1 + ((i + 1) % ring.length));
  return {
    name: "texturedMesh",
    width: S,
    height: S,
    format: "rgb10a2",
    clear: [0.15, 0.1, 0.05, 1],
    textures: [texture(1, 4, 4, EDGE_TEXELS)],
    meshes: [
      {
        item: 0,
        texture: 1,
        filter: "linear",
        wrap: "clamp",
        blend: "mix",
        vertices,
        indices,
      },
    ],
    frames: items1({
      xform: [2, 0, 0, 2, 16, 12],
      modulate: [1, 0.5, 1, 0.8],
    }),
  };
}

/** A 4x4 straight page with a translucent edge, magnified 12x. */
function filter(mode: Filter): ItemsCase {
  return {
    name: mode === "nearest" ? "filterNearest" : "filterLinear",
    width: S,
    height: S,
    format: "rgb10a2",
    clear: [0.5, 0.5, 0.5, 1],
    textures: [texture(1, 4, 4, EDGE_TEXELS)],
    meshes: [quad(8, 8, 48, 48, { texture: 1, filter: mode })],
    frames: items1({ xform: IDENTITY, modulate: WHITE }),
  };
}

/** Six bands: clamp / repeat / mirror x linear / nearest, uv -1 .. 2 across 48 px. */
function wrapModes(): ItemsCase {
  const meshes: MeshSpec[] = [];
  const bands: [Wrap, Filter][] = [
    ["clamp", "linear"],
    ["repeat", "linear"],
    ["mirror", "linear"],
    ["clamp", "nearest"],
    ["repeat", "nearest"],
    ["mirror", "nearest"],
  ];
  bands.forEach(([wrap, mode], i) => {
    meshes.push(
      quad(8, 2 + i * 10, 48, 8, {
        texture: 1,
        wrap,
        filter: mode,
        uv: [-1, -0.5, 2, 1.5],
      }),
    );
  });
  return {
    name: "wrapModes",
    width: S,
    height: S,
    format: "rgb10a2",
    clear: [0.2, 0.2, 0.2, 1],
    textures: [texture(1, 4, 1, WRAP_PAGE)],
    meshes,
    frames: items1({ xform: IDENTITY, modulate: WHITE }),
  };
}

/** One blend over a background with an opaque and a translucent half (and a transparent strip at
 *  the bottom), drawn with a texture, a vertex gradient and a translucent modulate. */
function blendCase(
  blend: Blend,
  format: TargetFormat = "rgb10a2",
  opaque = false,
): ItemsCase {
  const premul = blend === "premul_alpha";
  const top: Rgba = premul ? [0.5, 0.25, 0.1, 0.5] : [1, 0.6, 0.2, 0.9];
  const bottom: Rgba = premul ? [0.1, 0.3, 0.6, 0.75] : [0.2, 0.7, 1, 0.4];
  const name = `blend${blend === "premul_alpha" ? "PremulAlpha" : blend[0].toUpperCase() + blend.slice(1)}${format === "rgba8" ? "Rgba8" : ""}${opaque ? "Opaque" : ""}`;
  return {
    name,
    width: S,
    height: S,
    format,
    ...(opaque ? { opaque } : {}),
    clear: [0, 0, 0, opaque ? 1 : 0],
    textures: [texture(1, 2, 2, premul ? PREMUL_CONTENT : CHECKER)],
    meshes: [
      quad(0, 0, 32, 56, { item: 0, colors: solid([0.6, 0.4, 0.2, 1]) }),
      quad(32, 0, 32, 56, { item: 0, colors: solid([0.2, 0.5, 0.8, 0.5]) }),
      quad(6, 6, 52, 54, {
        item: 1,
        texture: 1,
        filter: "linear",
        blend,
        colors: [top, top, bottom, bottom],
      }),
    ],
    frames: [
      [
        { xform: IDENTITY, modulate: WHITE },
        {
          xform: IDENTITY,
          modulate: premul ? [0.8, 0.9, 1, 0.75] : [0.9, 1, 0.8, 0.75],
        },
      ],
      // A steady frame: the foreground item moves by a pixel and fades a little.
      [
        { xform: IDENTITY, modulate: WHITE },
        {
          xform: [1, 0, 0, 1, 1, -1],
          modulate: premul ? [0.8, 0.9, 1, 0.5] : [0.9, 1, 0.8, 0.5],
        },
      ],
    ],
  };
}

/** `disabled` writes the source as is; with an opaque source that equals MIX, which is all the
 *  TypeScript executor can express (it has no disabled blend). */
function blendDisabledOpaque(): ItemsCase {
  return {
    name: "blendDisabledOpaque",
    width: S,
    height: S,
    format: "rgb10a2",
    clear: [0.3, 0.3, 0.3, 1],
    textures: [
      texture(
        1,
        2,
        2,
        CHECKER.map((t) => [t[0], t[1], t[2], 255]),
      ),
    ],
    meshes: [
      quad(0, 0, 40, 40, { colors: solid([0.9, 0.1, 0.1, 0.5]) }),
      quad(16, 16, 40, 40, { texture: 1, blend: "disabled" }),
    ],
    frames: items1({ xform: IDENTITY, modulate: WHITE }),
  };
}

function scissor(): ItemsCase {
  const full = (
    color: Rgba,
    box?: readonly [number, number, number, number],
  ): MeshSpec => quad(0, 0, S, S, { colors: solid(color), scissor: box });
  return {
    name: "scissor",
    width: S,
    height: S,
    format: "rgb10a2",
    clear: [0.05, 0.05, 0.1, 1],
    textures: [],
    meshes: [
      full([1, 0, 0, 0.7], [8, 8, 20, 20]),
      full([0, 1, 0, 0.6], [30, 4, 30, 10]),
      // Same scissor twice in a row: one call.
      full([0, 0, 1, 0.5], [30, 4, 30, 10]),
      full([1, 1, 0, 0.6], [-5, 40, 20, 30]),
      full([0, 1, 1, 0.8], [60, 60, 10, 10]),
      full([1, 0, 1, 1], [10, 10, 0, 5]),
      // Unscissored, drawn after the scissored ones.
      quad(24, 24, 16, 16, { colors: solid([1, 1, 1, 0.5]) }),
    ],
    frames: [
      [{ xform: IDENTITY, modulate: WHITE }],
      // Every draw is item 0: one row moves everything (the scissors stay in target pixels).
      [{ xform: [1, 0, 0, 1, 3, 2], modulate: [1, 0.5, 0.75, 0.8] }],
    ],
  };
}

/** Exact transforms for item `i` of a grid cell at `(cx, cy)`, `cell` px. */
function gridItem(i: number, cx: number, cy: number, cell: number): ItemSpec {
  const kind = i % 4;
  const xform: ItemSpec["xform"] =
    kind === 0
      ? [1, 0, 0, 1, cx, cy]
      : kind === 1
        ? [0, 1, -1, 0, cx + cell, cy] // 90 degrees
        : kind === 2
          ? [0.5, 0, 0, 0.5, cx + cell / 4, cy + cell / 4]
          : [-1, 0, 0, 1, cx + cell, cy]; // mirrored
  const alpha = [1, 0.75, 0.5, 0.9][(i >> 2) % 4];
  return {
    xform,
    modulate: [
      unitValue(i * 3 + 1),
      unitValue(i * 3 + 2),
      unitValue(i * 3 + 3),
      alpha,
    ],
  };
}

const GRID_COLS = 32;
const GRID_ROWS = 20;
const CELL = 4;

/** 640 items (two item-texture rows), one 4x4 quad each, textures alternating in runs so some
 *  adjacent draws merge and others do not. */
function manyItemsSpec(name: string): ItemsCase {
  const meshes: MeshSpec[] = [];
  const items: ItemSpec[] = [];
  for (let i = 0; i < GRID_COLS * GRID_ROWS; i += 1) {
    const cx = (i % GRID_COLS) * CELL;
    const cy = Math.floor(i / GRID_COLS) * CELL;
    items.push(gridItem(i, cx, cy, CELL));
    const run = Math.floor(i / 5) % 3;
    meshes.push(
      quad(0, 0, CELL, CELL, {
        item: i,
        texture: run === 2 ? 0 : run + 1,
        filter: run === 1 ? "linear" : "nearest",
        wrap: "repeat",
        uv: [0, 0, 1.5, 1],
        colors: [
          [1, 1, 1, 1],
          [1, 0.8, 0.6, 1],
          [0.6, 0.8, 1, 0.7],
          [1, 1, 1, 0.9],
        ],
      }),
    );
  }
  return {
    name,
    width: GRID_COLS * CELL,
    height: GRID_ROWS * CELL,
    format: "rgb10a2",
    clear: [0.1, 0.1, 0.1, 1],
    textures: [texture(1, 2, 2, CHECKER), texture(2, 4, 4, EDGE_TEXELS)],
    meshes,
    frames: [items],
  };
}

/** Frames 2 and 3 move and recolour a few items only, across the 512-item row boundary. */
function itemsOnlyUpdate(): ItemsCase {
  const base = manyItemsSpec("itemsOnlyUpdate");
  const first = base.frames[0];
  const frame2 = first.slice();
  for (const i of [3, 4, 5, 300, 510, 511, 512, 513, 639]) {
    const old = first[i];
    frame2[i] = {
      xform: [
        old.xform[0],
        old.xform[1],
        old.xform[2],
        old.xform[3],
        old.xform[4] + 1,
        old.xform[5] - 2,
      ],
      modulate: [old.modulate[2], old.modulate[0], old.modulate[1], 1],
    };
  }
  const frame3 = frame2.slice();
  for (const i of [0, 100, 101, 600]) {
    const old = frame2[i];
    frame3[i] = {
      xform: [2, 0, 0, 2, old.xform[4] - 2, old.xform[5] - 2],
      modulate: [1, 0.25, 0.25, 0.5],
    };
  }
  return { ...base, frames: [first, frame2, frame3] };
}

/** `manyItems` with every white quad untextured, so the white runs join the textured runs
 *  around them (fewer calls, the textured draw's texture bound); frame 2 moves a few items. The
 *  shots must equal the TypeScript spec's, which draws the white quads with the white texel. */
function untexturedRuns(): ItemsCase {
  const base = itemsOnlyUpdate();
  const meshes = base.meshes.map((m) =>
    m.texture === 0 ? { ...m, untextured: true } : m,
  );
  return {
    ...base,
    name: "untexturedRuns",
    meshes,
    frames: base.frames.slice(0, 2),
  };
}

/** The canvas modes suite's rgb10a2Stack: an opaque base under five MIX layers of alpha 0.2 (left), one
 *  translucent quad over the transparent clear (right). */
function stack(format: TargetFormat): ItemsCase {
  const half = S / 2;
  const meshes: MeshSpec[] = [
    quad(0, 0, half, S, { colors: solid([98 / 255, 98 / 255, 98 / 255, 1]) }),
  ];
  for (let i = 0; i < 5; i += 1)
    meshes.push(quad(0, 0, half, S, { colors: solid([0.4, 0.4, 0.4, 0.2]) }));
  meshes.push(quad(half, 0, half, S, { colors: solid([0.3, 0.3, 0.3, 0.6]) }));
  return {
    name: format === "rgb10a2" ? "stackRgb10a2" : "stackRgba8",
    width: S,
    height: S,
    format,
    clear: [0, 0, 0, 0],
    textures: [],
    meshes,
    frames: items1({ xform: IDENTITY, modulate: WHITE }),
  };
}

/** 8x8 straight: a transparent 1-texel frame around an opaque core with a few colours. */
const FRAMED: Rgba[] = (() => {
  const out: Rgba[] = [];
  for (let y = 0; y < 8; y += 1) {
    for (let x = 0; x < 8; x += 1) {
      const frame = x === 0 || x === 7 || y === 0 || y === 7;
      out.push(
        frame ? [250, 40, 40, 0] : [30 + 25 * x, 200 - 20 * y, 120, 255],
      );
    }
  }
  return out;
})();

/** A translucent textured backdrop over the whole target, then a sprite that is opaque but for its
 *  frame over part of it (cells [32, 96) x [32, 64) lie inside its core, [28, 100) x [12, 84)), then
 *  a translucent quad over both: the depth-tile case (`DEPTH_TILES` in the test). */
function depthTiles(): ItemsCase {
  return {
    name: "depthTiles",
    width: 128,
    height: 96,
    format: "rgb10a2",
    clear: [0.2, 0.1, 0.3, 1],
    textures: [texture(1, 4, 4, EDGE_TEXELS), texture(2, 8, 8, FRAMED)],
    meshes: [
      quad(0, 0, 128, 96, {
        texture: 1,
        filter: "linear",
        colors: solid([1, 1, 1, 0.75]),
      }),
      quad(16, 0, 96, 96, { texture: 2 }),
      quad(40, 20, 40, 60, { colors: solid([0.1, 0.9, 0.3, 0.5]) }),
    ],
    frames: items1({ xform: IDENTITY, modulate: WHITE }),
  };
}

export function buildCases(): ItemsCase[] {
  return [
    solidQuads(),
    gradient("rgb10a2"),
    gradient("rgba8"),
    texturedMesh(),
    filter("nearest"),
    filter("linear"),
    wrapModes(),
    blendCase("mix"),
    // add and sub run alpha on a TRANSPARENT target through Godot's render-target factors in the
    // Rust executor, but as page coverage (FUNC_ADD, ONE/ONE) in the TypeScript one, on purpose:
    // those two are judged against native Godot by gate 8 g8cg (g7-8 @gsw), not against each
    // other. On an opaque target both keep the destination alpha, so they must still agree.
    blendCase("add", "rgb10a2", true),
    blendCase("sub", "rgb10a2", true),
    blendCase("mul"),
    blendCase("premul_alpha"),
    blendCase("mix", "rgba8"),
    blendCase("premul_alpha", "rgba8"),
    blendDisabledOpaque(),
    scissor(),
    manyItemsSpec("manyItems"),
    stack("rgb10a2"),
    stack("rgba8"),
    itemsOnlyUpdate(),
    untexturedRuns(),
    depthTiles(),
  ];
}

export function caseByName(name: string): ItemsCase {
  const found = buildCases().find((c) => c.name === name);
  if (!found) throw new Error(`unknown canvas-items case "${name}"`);
  return found;
}

/** Items whose row differs between two frames (what a transform-only frame must upload). */
export function changedItems(spec: ItemsCase, frame: number): number {
  if (frame === 0) return spec.frames[0].length;
  const before = spec.frames[frame - 1];
  const after = spec.frames[frame];
  let changed = 0;
  for (let i = 0; i < after.length; i += 1) {
    const a = before[i];
    const b = after[i];
    const same =
      a.xform.every((v, k) => f32(v) === f32(b.xform[k])) &&
      a.modulate.every((v, k) => f32(v) === f32(b.modulate[k]));
    if (!same) changed += 1;
  }
  return changed;
}

/** Geometry plus tables used only by the Rust full/partial replay oracle. */
export interface DamageCase extends ItemsCase {
  flags: number[];
  ops: number[][];
  instanceDraw?: number;
  depth?: { tiles: number[]; draws: number[] };
}

export function buildDamageCases(): DamageCase[] {
  const SCREEN_OPS = 8,
    TO_BACK = 16,
    GROUP_CLIP = 32,
    GROUP_COMPOSITE = 64,
    INSTANCED = 128;
  const make = (name: string): DamageCase => {
    const meshes = [
      quad(0, 0, 512, 256, { item: 0, colors: solid([0.2, 0.4, 0.7, 0.4]) }),
      quad(40, 40, 16, 16, { item: 1, colors: solid([1, 0.2, 0.1, 0.6]) }),
      quad(20, 20, 108, 70, { item: 2, colors: solid([0.2, 1, 0.3, 0.3]) }),
    ];
    // Enough disjoint admitted draws that the planner's replay budget permits partial frames.
    for (let i = 0; i < 24; i++)
      meshes.push(
        quad(200 + (i % 8) * 16, 110 + Math.floor(i / 8) * 16, 12, 12, {
          item: i + 3,
          colors: solid([0.3, 0.4, 0.8, 0.5]),
        }),
      );
    const items = Array.from({ length: meshes.length }, () => ({
      xform: IDENTITY,
      modulate: WHITE,
    }));
    return {
      name,
      width: 512,
      height: 256,
      format: "rgba8",
      clear: [0.2, 0.1, 0.3, 0.25],
      textures: [],
      meshes,
      flags: meshes.map(() => 0),
      ops: [],
      frames: [
        items,
        items.map((v, i) =>
          i === 1 ? { ...v, xform: [1, 0, 0, 1, 16, 0] } : v,
        ),
        items.map((v, i) =>
          i === 1 ? { ...v, xform: [1, 0, 0, 1, 0, 16] } : v,
        ),
      ],
    };
  };
  const blend = make("damage-blend");
  const distant = make("damage-distant");
  distant.meshes = distant.meshes.map((m, i) =>
    i === 2
      ? quad(400, 180, 16, 16, { item: 2, colors: solid([0, 1, 1, 0.5]) })
      : m,
  );
  distant.frames = distant.frames.map((items, f) =>
    items.map((v, i) =>
      i === 2 ? { ...v, xform: [1, 0, 0, 1, f * 8, 0] } : v,
    ),
  );
  const scissor = make("damage-scissor");
  scissor.meshes = scissor.meshes.map((m, i) =>
    i === 2 ? { ...m, scissor: [48, 24, 65, 64] } : m,
  );
  const msdf = make("damage-msdf");
  msdf.textures = [texture(1, 4, 4, EDGE_TEXELS)];
  msdf.meshes = msdf.meshes.map((m, i) =>
    i === 2 ? { ...m, texture: 1, msdf: [4, 0], filter: "linear" } : m,
  );
  const instanced = make("damage-instanced");
  instanced.flags[1] = INSTANCED;
  instanced.instanceDraw = 1;
  const depth = make("damage-depth");
  // A later opaque cover makes the earlier backdrop's tested tile safe on every frame.
  depth.meshes = depth.meshes.map((m, i) =>
    i === 3 ? quad(200, 110, 32, 32, { item: 3 }) : m,
  );
  depth.depth = { tiles: [208, 112, 16, 16, 0], draws: [0, 0] };
  const group = (name: string, clip: boolean, two: boolean): DamageCase => {
    const c = make(name);
    const meshes = [...c.meshes];
    meshes[2] = quad(32, 32, 64, 64, {
      item: 2,
      colors: solid([1, 1, 1, 0.7]),
    });
    c.meshes = meshes;
    c.flags[1] = SCREEN_OPS | (clip ? 0 : TO_BACK);
    c.flags[2] = clip ? GROUP_CLIP : GROUP_COMPOSITE;
    c.ops = [[1, clip ? 0 : 1, 28, 28, 72, 72, 0, 0]];
    if (two) {
      meshes.push(
        quad(368, 176, 16, 16, {
          item: meshes.length,
          colors: solid([0.1, 0.8, 1, 0.6]),
        }),
      );
      meshes.push(
        quad(352, 160, 64, 64, {
          item: meshes.length,
          colors: solid([1, 1, 1, 0.7]),
        }),
      );
      c.flags.push(SCREEN_OPS | TO_BACK, GROUP_COMPOSITE);
      c.ops.push([meshes.length - 2, 1, 348, 156, 72, 72, 0, 0]);
      c.frames = c.frames.map((items, f) => [
        ...items,
        { xform: [1, 0, 0, 1, f === 2 ? 8 : 0, 0], modulate: WHITE },
        { xform: IDENTITY, modulate: WHITE },
      ]);
      // Only the first group changes in f1; only the second changes in f2.
      c.frames = c.frames.map((items, f) =>
        f === 2 ? items.map((v, i) => (i === 1 ? c.frames[1][1] : v)) : items,
      );
    }
    return c;
  };
  return [
    blend,
    distant,
    scissor,
    msdf,
    group("damage-clip", true, false),
    group("damage-transparent", false, false),
    depth,
    instanced,
    group("damage-two-groups", false, true),
  ];
}

/** Alternating pages and all six samplers, plus item programs and a transparent group. */
export function interleavedTextures(format: TargetFormat): DamageCase {
  const meshes: MeshSpec[] = [];
  for (let i = 0; i < 18; i++) {
    meshes.push(
      quad((i % 9) * 12, Math.floor(i / 9) * 20, 18, 24, {
        item: 0,
        texture: (i % 5) + 1,
        filter: i % 2 === 0 ? "nearest" : "linear",
        wrap: (["clamp", "repeat", "mirror"] as const)[Math.floor(i / 2) % 3],
        ...(i === 7 ? { scissor: [24, 0, 50, 38] as const } : {}),
      }),
    );
    if (i % 4 === 0)
      meshes.push(quad(i * 5, 3, 8, 30, { item: 1, untextured: true }));
    if (i === 4 || i === 12)
      meshes.push(quad(30 + i * 2, 6, 20, 22, { program: 1 }));
  }
  for (const outline of [0, 1]) {
    for (const texture of [4, 5, 4, 5]) {
      meshes.push(
        quad(4 + (meshes.length % 8) * 13, 40 + outline * 18, 24, 25, {
          texture,
          msdf: [4, outline],
          filter: "linear",
        }),
      );
    }
  }
  const first = meshes.length;
  meshes.push(quad(24, 20, 70, 50, { texture: 2 }));
  meshes.push(quad(30, 20, 70, 50, { texture: 3 }));
  meshes.push(quad(20, 16, 88, 60, { colors: solid([1, 1, 1, 0.6]) }));
  meshes.push(quad(8, 64, 90, 25, { texture: 1 }));
  meshes.push(quad(22, 64, 90, 25, { texture: 4 }));
  const flags = meshes.map(() => 0);
  flags[first] = 8 | 16;
  flags[first + 1] = 16;
  flags[first + 2] = 64;
  return {
    name: "interleaved textures",
    width: 128,
    height: 96,
    format,
    clear: [0.15, 0.2, 0.3, 0.25],
    textures: Array.from({ length: 5 }, (_, i) =>
      texture(i + 1, 2, 2, [
        [25 + i * 35, 210 - i * 25, 80 + i * 25, 180],
        [210 - i * 25, 40 + i * 30, 200, 255],
        [80, 100 + i * 25, 40 + i * 35, 80],
        [180, 30 + i * 30, 160 - i * 20, 220],
      ]),
    ),
    meshes,
    flags,
    ops: [[first, 1, 16, 12, 96, 68, 0, 0]],
    frames: [
      [
        { xform: IDENTITY, modulate: WHITE },
        { xform: IDENTITY, modulate: WHITE },
      ],
      [
        { xform: [1, 0, 0, 1, 1, 0], modulate: WHITE },
        { xform: IDENTITY, modulate: WHITE },
      ],
    ],
  };
}

/** A texture revision must upload to unit zero even when a slot call cached that texture. */
export function slotTextureUpdates(format: TargetFormat): ItemsCase {
  const items = [{ xform: IDENTITY, modulate: WHITE }];
  return {
    name: "slot texture updates",
    width: 48,
    height: 32,
    format,
    clear: [0, 0, 0, 0],
    textures: [
      texture(1, 1, 1, [[255, 0, 0, 255]]),
      texture(2, 1, 1, [[0, 255, 0, 255]]),
    ],
    meshes: [
      quad(0, 0, 24, 32, { texture: 1 }),
      quad(24, 0, 24, 32, { texture: 2 }),
    ],
    frames: [items, items],
  };
}

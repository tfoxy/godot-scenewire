/**
 * The cases of `test/canvasItemsProgramPixel.test.ts`. Each draws Godot `canvas_item` shader
 * code through the whole item-space path on the real GPU: the client's Godot shader helper's
 * `transpileGodotItemShader` (in the page), the Rust `canvas-items` executor's program compile and
 * binding, and a `PDL1` list into Godot's non-transparent RGB10_A2 target (`Target::opaque`). The
 * TypeScript executor has no item-space programs, so the reference is a hand model: every
 * expected pixel below is the shader's arithmetic done by hand (in f32 where it matters) and
 * converted the way the target and its readback convert (`round(v·1023)` to 10 bits, then
 * `round(q·255/1023)`; alpha's 2 bits `round(a·3)`, read `round(q·255/3)`).
 *
 * The shader text is the code a Godot RenderingServer receives (whitespace runs collapsed,
 * includes expanded between `@@>`/`@@<` markers), including the shaders the
 * render-stream fixtures use (`tint`, `phase`, `types`, `pal`, `inst`, `phase_tint`, `burn`),
 * written out here so the package needs nothing outside it.
 *
 * Pure data: no DOM, imported by the page and by the test.
 */

import {
  type ItemsCase,
  type QuadOptions,
  quad,
  type Rgba,
  type TextureSpec,
  texture,
} from "./canvas-items-cases";

export interface ProgramSpec {
  id: number;
  /** Godot shader code; `null`: a module that is not GLSL (the compile-failure case). */
  code: string | null;
  /** Transpile as the `canvas2d` grant does: SPECULAR_SHININESS reads the canvas texture's map. */
  canvasMaps?: boolean;
}

export interface BindingSpec {
  slot: number;
  program: number;
  post_modulate?: Rgba;
  uniforms?: { name: string; float?: number[]; int?: number[] }[];
  samplers?: { name: string; texture: number; sampler: number }[];
}

export interface Expectation {
  /** `[x, y, w, h]`, target pixels. */
  rect: readonly [number, number, number, number];
  /** The 8-bit readback the hand model predicts. */
  rgba: Rgba;
  /** Allowed per-channel difference (0 everywhere but a blend-unit product, see `opaqueBlends`). */
  maxDelta: number;
  why: string;
}

export interface ProgramCase {
  name: string;
  items: ItemsCase;
  programs: ProgramSpec[];
  bindings: BindingSpec[];
  expect: Expectation[];
  /** Programs whose definition must fail. */
  failing?: number[];
  /** Draws the executor must skip. */
  skipped?: number;
  /** An executor sabotage (`Sabotage::parse`) the case runs under; its expectations are the
   * sabotaged arithmetic, so the honest cases' values cannot pass it. */
  sabotage?: string;
  /** Draw calls the four-slot program must take (`ExecStats::slot_calls`), once it is linked. */
  slotCalls?: number;
}

const server = (text: string): string => text.replace(/[ \t]+/g, " ");

const TINT = server(`shader_type canvas_item;

@@>res://inc/common.gdshaderinc
vec4 grid(vec4 c) {
	return vec4(c.rgb, 1.0);
}

@@<res://inc/common.gdshaderinc

uniform vec4 tint = vec4(1.0);
uniform float gain = 1.0;

void fragment() {
	COLOR = grid(tint * gain);
}
`);
const PHASE = server(`shader_type canvas_item;

uniform int phase;

void fragment() {
	int p = phase % 6;
	COLOR = vec4(float(p) * 0.2, float(5 - p) * 0.2, 0.4, 1.0);
}
`);
const TYPES = server(`shader_type canvas_item;

uniform bool on;
uniform int k;
uniform float f;
uniform vec2 v2;
uniform vec3 v3;
uniform ivec2 iv;
uniform float lv[4];

void fragment() {
	COLOR = on ? vec4(v2.x, v3.y, lv[k], 1.0) : vec4(f, float(iv.y) * 0.2, 0.0, 1.0);
}
`);
const PAL = server(`shader_type canvas_item;

uniform sampler2D pal : filter_nearest;
uniform vec4 mul = vec4(1.0);

void fragment() {
	COLOR = texture(pal, UV) * mul;
}
`);
const INST = server(`shader_type canvas_item;

instance uniform vec4 inst_color = vec4(1.0);

void fragment() {
	COLOR = vec4(inst_color.rgb, 1.0);
}
`);
const PHASE_TINT = server(`shader_type canvas_item;

uniform int phase;
uniform vec4 tint;

void fragment() {
	COLOR = vec4(tint.rgb * (float(phase % 6) * 0.2), 1.0);
}
`);
const BURN = server(`shader_type canvas_item;

uniform int iterations;

void fragment() {
	float acc = 0.0;
	vec2 p = UV;
	for (int i = 0; i < iterations; i++) {
		acc += fract(sin(dot(p, vec2(12.9898, 78.233)) + float(i)) * 43758.5453);
		p += vec2(0.001 * acc, 0.0);
	}
	COLOR = vec4(0.0, 0.0, 0.0, step(1e9, acc));
}
`);
/** Reads the incoming COLOR (vertex colour × item modulate × texel). Every expected value below
 * keeps clear of a 10-bit rounding tie (0.5·1023 = 511.5 is one). */
const QUARTER = server(`shader_type canvas_item;

void fragment() {
	COLOR = vec4(COLOR.rgb * 0.25, 1.0);
}
`);
/** Halves the incoming colour and keeps its alpha (the MSDF coverage enters as COLOR.a). */
const HALF_KEEP_ALPHA = server(`shader_type canvas_item;

void fragment() {
	COLOR = vec4(COLOR.rgb * 0.5, COLOR.a);
}
`);
/** Samples the item's own texture. */
const OWN_TEXTURE = server(`shader_type canvas_item;

void fragment() {
	COLOR = texture(TEXTURE, UV);
}
`);

// Global shader parameters (`canvas2d`): the applier puts the table's value in the binding, so the
// executor sees ordinary uniforms of the declared types, unsigned, boolean-vector and matrix
// ones included.
const GLOBAL_UINT = server(`shader_type canvas_item;

global uniform uint g_count;

void fragment() {
	COLOR = vec4(float(g_count) / 4000000000.0, 0.2, 0.4, 1.0);
}
`);
const GLOBAL_BVEC = server(`shader_type canvas_item;

global uniform bvec3 g_bits;

void fragment() {
	COLOR = vec4(g_bits.x ? 0.8 : 0.0, g_bits.y ? 0.6 : 0.2, g_bits.z ? 0.4 : 0.0, 1.0);
}
`);
const GLOBAL_MAT3 = server(`shader_type canvas_item;

global uniform mat3 g_basis;

void fragment() {
	COLOR = vec4(g_basis * vec3(0.0, 1.0, 0.0), 1.0);
}
`);
const GLOBAL_SAMPLER = server(`shader_type canvas_item;

global uniform sampler2D g_map : filter_nearest;

void fragment() {
	COLOR = texture(g_map, UV);
}
`);
// Globals named like the renderer's own uniforms are declared under other names, which the
// executor must set: left alone, the float stays 0 and the sampler reads the draw's texture.
const GLOBAL_PREFIXED = server(`shader_type canvas_item;

global uniform float u_gain;
global uniform sampler2D gsw_image : filter_nearest;

void fragment() {
	COLOR = vec4(texture(gsw_image, UV).rgb * u_gain, 1.0);
}
`);
// A material's own uniforms with the renderer's prefixes, a vec4, an array and a sampler.
const MATERIAL_PREFIXED = server(`shader_type canvas_item;

uniform vec4 u_tint : source_color = vec4(1.0);
uniform float gsw_steps[2];
uniform sampler2D u_image : filter_nearest;

void fragment() {
	COLOR = vec4(texture(u_image, UV).rgb * u_tint.rgb * gsw_steps[1], 1.0);
}
`);
// A canvas texture's map and shading (`canvas2d`): the applier binds the map (white without one)
// and the specular colour and shininess Godot packed, so the executor sees one more sampler and
// uniform. Godot's fragment() reads `texture(specular, UV) * unpackUnorm4x8(packed)`.
const SPECULAR_RGB = server(`shader_type canvas_item;

void fragment() {
	COLOR = vec4(SPECULAR_SHININESS.rgb, 1.0);
}
`);
const SHININESS = server(`shader_type canvas_item;

void fragment() {
	COLOR = vec4(vec3(SPECULAR_SHININESS.a), 1.0);
}
`);
const f32 = Math.fround;
/** The RGB10_A2 target's value of `v` as its 8-bit readback. */
export const level = (v: number): number =>
  Math.round((Math.round(Math.min(1, Math.max(0, v)) * 1023) * 255) / 1023);
/** Alpha's 2 bits as read back. */
export const alphaLevel = (a: number): number =>
  Math.round((Math.round(Math.min(1, Math.max(0, a)) * 3) * 255) / 3);
const px = (r: number, g: number, b: number, a = 1): Rgba => [
  level(r),
  level(g),
  level(b),
  alphaLevel(a),
];

const S = 64;
const CLEAR: Rgba = [0.2, 0.2, 0.4, 1];
const IDENTITY = [1, 0, 0, 1, 0, 0] as const;
const WHITE: Rgba = [1, 1, 1, 1];
const NEAREST_CLAMP = 0;

function scene(
  name: string,
  meshes: ItemsCase["meshes"],
  textures: ItemsCase["textures"] = [],
  modulates: Rgba[] = [WHITE],
): ItemsCase {
  return {
    name,
    width: S,
    height: S,
    format: "rgb10a2",
    opaque: true,
    clear: CLEAR,
    textures,
    meshes,
    frames: [modulates.map((modulate) => ({ xform: IDENTITY, modulate }))],
  };
}

const at = (x: number, y: number, w: number, h: number, options: QuadOptions) =>
  quad(x, y, w, h, options);

/** 2x2 straight, opaque: red, green / blue, white. */
const QUADRANTS = texture(2, 2, 2, [
  [255, 0, 0, 255],
  [0, 255, 0, 255],
  [0, 0, 255, 255],
  [255, 255, 255, 255],
]);

function quadrants(
  x: number,
  y: number,
  scale: Rgba,
  why: string,
): Expectation[] {
  const c = (r: number, g: number, b: number): Rgba =>
    px(r * scale[0], g * scale[1], b * scale[2]);
  return [
    { rect: [x, y, 8, 8], rgba: c(1, 0, 0), maxDelta: 0, why: `${why} TL` },
    { rect: [x + 8, y, 8, 8], rgba: c(0, 1, 0), maxDelta: 0, why: `${why} TR` },
    { rect: [x, y + 8, 8, 8], rgba: c(0, 0, 1), maxDelta: 0, why: `${why} BL` },
    {
      rect: [x + 8, y + 8, 8, 8],
      rgba: c(1, 1, 1),
      maxDelta: 0,
      why: `${why} BR`,
    },
  ];
}

// ---- SPECULAR_SHININESS from a canvas texture (`canvas2d`) ------------------------------

/** `_prepare_canvas_texture` keeps each component as `CLAMP(v * 255.0, 0, 255)` cut to an
 * integer (rasterizer_canvas_gles3.cpp:2394-2397): 0.5 is 127 and 0.999 is 254. */
const packed = (v: number): number => f32(Math.trunc(f32(v) * 255) / 255);

const MAP_TEXELS: readonly Rgba[] = [
  [255, 255, 255, 255],
  [200, 100, 50, 128],
  [10, 20, 30, 255],
  [0, 255, 0, 64],
];

function specularMapCase(): ProgramCase {
  const shading = [0.5, 0.2, 1, 0.999].map(packed);
  const other = [1, 0.75, 0.25, 1].map(packed);
  const flat: Rgba = [64, 128, 192, 255];
  const bind = (
    slot: number,
    program: number,
    map: number,
    value: number[],
  ): BindingSpec => ({
    slot,
    program,
    uniforms: [{ name: "GSW_SPECULAR_SHININESS", float: value }],
    samplers: [
      { name: "GSW_SPECULAR_MAP", texture: map, sampler: NEAREST_CLAMP },
    ],
  });
  const channel = (t: number, k: number): number =>
    f32(f32(MAP_TEXELS[t][k] / 255) * shading[k]);
  const rgb = (t: number): Rgba =>
    px(channel(t, 0), channel(t, 1), channel(t, 2));
  const shininess = (t: number): Rgba =>
    px(channel(t, 3), channel(t, 3), channel(t, 3));
  const block = (
    x: number,
    y: number,
    rgba: Rgba,
    why: string,
    side = 8,
  ): Expectation => ({ rect: [x, y, side, side], rgba, maxDelta: 0, why });
  const corners = (
    x: number,
    y: number,
    colour: (t: number) => Rgba,
    why: string,
  ): Expectation[] =>
    [0, 1, 2, 3].map((t) =>
      block(x + 8 * (t % 2), y + 8 * (t >> 1), colour(t), `${why}, texel ${t}`),
    );
  return {
    name: "programSpecularMap",
    items: scene(
      "programSpecularMap",
      [
        at(4, 4, 16, 16, { program: 1, texture: 2 }),
        at(24, 4, 16, 16, { program: 2, texture: 2 }),
        // The same material with another canvas texture: its own map and shading.
        at(44, 4, 16, 16, { program: 3, texture: 2 }),
        // No map: the shading alone.
        at(4, 24, 16, 16, { program: 4, texture: 2 }),
        // No canvas texture: Godot's white map and white, 1.
        at(24, 24, 16, 16, { program: 5 }),
        // A region of the texture: the map is read at the draw's UVs.
        at(44, 24, 16, 16, {
          program: 1,
          texture: 2,
          uv: [0.5, 0, 1, 0.5],
        }),
      ],
      [
        QUADRANTS,
        texture(3, 2, 2, MAP_TEXELS),
        texture(4, 2, 2, [flat, flat, flat, flat]),
      ],
    ),
    programs: [
      { id: 1, code: SPECULAR_RGB, canvasMaps: true },
      { id: 2, code: SHININESS, canvasMaps: true },
    ],
    bindings: [
      bind(0, 1, 3, shading),
      bind(1, 2, 3, shading),
      bind(2, 1, 4, other),
      bind(3, 1, 0, shading),
      bind(4, 1, 0, [1, 1, 1, 1]),
    ],
    expect: [
      ...corners(4, 4, rgb, "map x specular colour"),
      ...corners(24, 4, shininess, "map alpha x shininess 254/255"),
      block(
        44,
        4,
        px(
          f32(f32(flat[0] / 255) * other[0]),
          f32(f32(flat[1] / 255) * other[1]),
          f32(f32(flat[2] / 255) * other[2]),
        ),
        "the second map of the material",
        16,
      ),
      block(
        4,
        24,
        px(shading[0], shading[1], shading[2]),
        "no map: 127/255, 51/255, 1",
        16,
      ),
      block(24, 24, px(1, 1, 1), "no canvas texture: white, 1", 16),
      block(44, 24, rgb(1), "region UVs: the map's top right texel", 16),
    ],
  };
}

// ---- the MSDF program (canvas.glsl:562-618) ------------------------------------------

/** A uniform MSDF texel: every sample of it is exact under either filter, so the hand model is
 * the shader's arithmetic on one texel. Distances r 0.6, g 0.45, b ~0.549 (median b, max r) and
 * a ~0.502 (the true distance an outline uses). */
const MSDF_TEXEL: Rgba = [153, 115, 140, 128];
const msdfTexture = (id: number, side: number) =>
  texture(
    id,
    side,
    side,
    Array.from({ length: side * side }, () => MSDF_TEXEL),
  );
const unit = (v: number) => f32(v / 255);
/** canvas.glsl's coverage for an axis-aligned `quad`-px quad over a whole `side`-texel texture:
 * `fwidth(uv) = (1/quad, 1/quad)` exactly, so `px_size = max(0.5·(pr/side·quad + pr/side·quad), 1)`. */
function msdfCoverage(
  pr: number,
  outline: number,
  side: number,
  quadPx: number,
  median = true,
): number {
  const [r, g, b, a] = MSDF_TEXEL.map(unit);
  const dest = f32(1 / f32(1 / quadPx));
  const per = f32(f32(pr) / side);
  const pxSize = Math.max(f32(0.5 * f32(f32(per * dest) + f32(per * dest))), 1);
  let d = median
    ? Math.max(Math.min(r, g), Math.min(Math.max(r, g), b))
    : Math.min(r, g, b);
  if (outline > 0) {
    const cr = f32(Math.min(Math.max(outline, 0), f32(pr / 2) - 1) / f32(pr));
    d = Math.min(d, a);
    return Math.min(Math.max(f32(f32(f32(d - 0.5) + cr) * pxSize), 0), 1);
  }
  return Math.min(Math.max(f32(f32(f32(d - 0.5) * pxSize) + 0.5), 0), 1);
}
/** A straight colour `c` at coverage-scaled alpha `a`, MIX-blended (premultiplied in the shader,
 * `ONE, ONE_MINUS_SRC_ALPHA`) over the clear on the opaque target. */
const over = (c: readonly number[], a: number): Rgba =>
  px(
    c[0] * a + CLEAR[0] * (1 - a),
    c[1] * a + CLEAR[1] * (1 - a),
    c[2] * a + CLEAR[2] * (1 - a),
    1,
  );

function msdfCases(): ProgramCase[] {
  const violet: Rgba = [0.4, 0.2, 0.6, 1];
  const items = (name: string) =>
    scene(
      name,
      [
        // Vertex colour × modulate, the texel's colour NOT multiplied in.
        at(4, 4, 16, 16, {
          texture: 1,
          filter: "linear",
          colors: [violet, violet, violet, violet],
          msdf: [1, 0],
        }),
        // An outline pass: min(median, a) with cr = clamp(1.5, 0, 8/2 - 1) / 8.
        at(28, 4, 16, 16, { texture: 2, filter: "linear", msdf: [8, 1.5] }),
        // px_size below 1 is held at 1.
        at(4, 28, 16, 16, { texture: 1, filter: "linear", msdf: [0.0625, 0] }),
        // Through an item-space program: canvas.glsl's MSDF branch runs before the fragment code.
        at(28, 28, 16, 16, {
          texture: 1,
          filter: "linear",
          msdf: [1, 0],
          program: 1,
          item: 1,
        }),
        // Twice the screen size: px_size follows 1 / fwidth(uv).
        at(0, 48, 32, 16, {
          texture: 1,
          filter: "linear",
          msdf: [1, 0],
          uv: [0, 0, 1, 0.5],
        }),
      ],
      [msdfTexture(1, 4), msdfTexture(2, 32)],
      [WHITE, [1, 0.5, 1, 1]],
    );
  const expect = (no: boolean): Expectation[] => {
    const cov = (pr: number, o: number, side: number, q: number) =>
      msdfCoverage(pr, o, side, q, !no);
    return [
      {
        rect: [4, 4, 16, 16],
        rgba: over(violet, cov(1, 0, 4, 16)),
        maxDelta: 1,
        why: `plain: coverage ${cov(1, 0, 4, 16)} into alpha, vertex colour only`,
      },
      {
        rect: [28, 4, 16, 16],
        rgba: over([1, 1, 1], cov(8, 1.5, 32, 16)),
        maxDelta: 1,
        why: `outline: min(median, a), cr = 0.1875, coverage ${cov(8, 1.5, 32, 16)}`,
      },
      {
        rect: [4, 28, 16, 16],
        rgba: over([1, 1, 1], cov(0.0625, 0, 4, 16)),
        maxDelta: 1,
        why: `px_size held at 1: coverage ${cov(0.0625, 0, 4, 16)}`,
      },
      {
        rect: [28, 28, 16, 16],
        // Modulate (1, 0.5, 1), then the program halves the colour and keeps alpha.
        rgba: over([0.5, 0.25, 0.5], cov(1, 0, 4, 16)),
        maxDelta: 1,
        why: `through a program: COLOR.a enters as coverage ${cov(1, 0, 4, 16)}`,
      },
      {
        // The quad spans 32 px for 4 texels across and 16 px for 2 down: fwidth (1/32, 1/32).
        rect: [0, 48, 32, 16],
        rgba: over([1, 1, 1], cov(1, 0, 4, 32)),
        maxDelta: 1,
        why: `twice the screen size: coverage ${cov(1, 0, 4, 32)}`,
      },
    ];
  };
  const programs = [{ id: 1, code: HALF_KEEP_ALPHA }];
  const bindings: BindingSpec[] = [
    { slot: 0, program: 1, post_modulate: [1, 1, 1, 1] },
  ];
  return [
    {
      name: "msdfCoverage",
      items: items("msdfCoverage"),
      programs,
      bindings,
      expect: expect(false),
    },
    {
      // The sabotage's own arithmetic (min of three): the honest median's values fail it.
      name: "msdfNoMedianSabotage",
      items: items("msdfNoMedianSabotage"),
      programs,
      bindings,
      expect: expect(true),
      sabotage: "msdf-no-median",
    },
  ];
}

// ---- programs with their own vertex stage (canvas.glsl:179-280) ----------------------

const VERTEX_SHIFT = server(`shader_type canvas_item;
varying vec4 c;
void vertex() {
	VERTEX.x += 16.0;
	c = COLOR;
}
void fragment() {
	COLOR = vec4(c.rgb * 0.6, 1.0);
}
`);
const SKIP_PLAIN = server(`shader_type canvas_item;
render_mode skip_vertex_transform;
void fragment() {
	COLOR = vec4(0.8, 0.1, 0.1, 1.0);
}
`);
const SKIP_MODEL = server(`shader_type canvas_item;
render_mode skip_vertex_transform;
void vertex() {
	VERTEX = (MODEL_MATRIX * vec4(VERTEX, 0.0, 1.0)).xy + vec2(8.0, 0.0);
}
void fragment() {
	COLOR = vec4(0.1, 0.8, 0.1, 1.0);
}
`);
const FLAT = server(`shader_type canvas_item;
varying flat vec4 f;
void vertex() {
	f = COLOR;
}
void fragment() {
	COLOR = f;
}
`);
const UV_FLIP = server(`shader_type canvas_item;
void vertex() {
	UV = vec2(1.0) - UV;
}
`);
const WORLD = server(`shader_type canvas_item;
render_mode world_vertex_coords;
void vertex() {
	VERTEX.x += 8.0;
}
void fragment() {
	COLOR = vec4(0.1, 0.45, 0.8, 1.0);
}
`);
const PIXEL_SIZE = server(`shader_type canvas_item;
void vertex() {
	VERTEX.x += 4.0 / TEXTURE_PIXEL_SIZE.x;
}
void fragment() {
	COLOR = vec4(TEXTURE_PIXEL_SIZE.y * 1.2, 0.25, 0.1, 1.0);
}
`);

/** Column-major `mat4` of a 2D translation. */
const translation = (x: number, y: number): number[] => [
  1,
  0,
  0,
  0,
  0,
  1,
  0,
  0,
  0,
  0,
  1,
  0,
  x,
  y,
  0,
  1,
];

function vertexCase(): ProgramCase {
  const V = 96;
  const red: Rgba = [0.8, 0.1, 0.1, 1];
  const green: Rgba = [0.1, 0.8, 0.1, 1];
  const blue: Rgba = [0.1, 0.1, 0.8, 1];
  const grey: Rgba = [0.7, 0.7, 0.7, 1];
  const clear = px(CLEAR[0], CLEAR[1], CLEAR[2]);
  const meshes = [
    at(4, 4, 8, 8, { item: 0, program: 1 }),
    at(36, 4, 8, 8, { item: 1, program: 2 }),
    at(4, 4, 8, 8, { item: 2, program: 3 }),
    at(36, 36, 16, 16, {
      item: 3,
      program: 4,
      colors: [red, green, blue, grey],
    }),
    at(4, 48, 16, 16, { item: 4, program: 5, texture: 2 }),
    at(4, 4, 8, 8, { item: 5, program: 6 }),
    at(4, 80, 8, 8, { item: 6, program: 7, texture: 2 }),
  ];
  const item = (
    xform: readonly [number, number, number, number, number, number],
    modulate: Rgba = WHITE,
  ) => ({ xform, modulate });
  const items: ItemsCase = {
    name: "programVertex",
    width: V,
    height: V,
    format: "rgb10a2",
    opaque: true,
    clear: CLEAR,
    textures: [QUADRANTS],
    meshes,
    frames: [
      [
        item(IDENTITY, [1, 0.5, 1, 1]),
        item([1, 0, 0, 1, 0, 16]),
        item([1, 0, 0, 1, 0, 32]),
        item(IDENTITY),
        item(IDENTITY),
        // final = canvas (translate 48, 0) · model (scale 2, translate 0, 64).
        item([2, 0, 0, 2, 48, 64]),
        item(IDENTITY),
      ],
    ],
  };
  const programs = [
    VERTEX_SHIFT,
    SKIP_PLAIN,
    SKIP_MODEL,
    FLAT,
    UV_FLIP,
    WORLD,
    PIXEL_SIZE,
  ].map((code, k) => ({ id: k + 1, code }));
  const bindings: BindingSpec[] = programs.map((p, k) => ({
    slot: k,
    program: p.id,
    ...(p.code === WORLD
      ? {
          uniforms: [
            { name: "gsw_canvas_matrix", float: translation(48, 0) },
            { name: "gsw_canvas_inverse", float: translation(-48, 0) },
          ],
        }
      : {}),
  }));
  return {
    name: "programVertex",
    items,
    programs,
    bindings,
    expect: [
      {
        rect: [20, 4, 8, 8],
        rgba: px(0.6, f32(0.5 * f32(0.6)), 0.6),
        maxDelta: 0,
        why: "VERTEX displaced before the model transform; COLOR is the vertex colour × the modulate (1, .5, 1) before vertex(), through a smooth varying",
      },
      {
        rect: [4, 4, 8, 8],
        rgba: clear,
        maxDelta: 0,
        why: "A's own place stays clear",
      },
      {
        rect: [36, 4, 8, 8],
        rgba: px(0.8, 0.1, 0.1),
        maxDelta: 0,
        why: "skip_vertex_transform with no vertex(): the item's translation (0, 16) is never applied",
      },
      {
        rect: [36, 20, 8, 8],
        rgba: clear,
        maxDelta: 0,
        why: "B's transformed place stays clear",
      },
      {
        rect: [12, 36, 8, 8],
        rgba: px(0.1, 0.8, 0.1),
        maxDelta: 0,
        why: "skip_vertex_transform: the code applies MODEL_MATRIX itself, then shifts 8",
      },
      {
        rect: [46, 37, 5, 3],
        rgba: px(0.1, 0.1, 0.8),
        maxDelta: 0,
        why: "flat varying: triangle (TL, TR, BR) takes its provoking (last) vertex, BR",
      },
      {
        rect: [37, 46, 3, 5],
        rgba: px(0.7, 0.7, 0.7),
        maxDelta: 0,
        why: "flat varying: triangle (TL, BR, BL) takes BL",
      },
      {
        rect: [4, 48, 8, 8],
        rgba: px(1, 1, 1),
        maxDelta: 0,
        why: "UV flipped in vertex(): TL shows texel (1,1)",
      },
      {
        rect: [12, 48, 8, 8],
        rgba: px(0, 0, 1),
        maxDelta: 0,
        why: "UV flipped: TR shows texel (0,1)",
      },
      {
        rect: [4, 56, 8, 8],
        rgba: px(0, 1, 0),
        maxDelta: 0,
        why: "UV flipped: BL shows texel (1,0)",
      },
      {
        rect: [12, 56, 8, 8],
        rgba: px(1, 0, 0),
        maxDelta: 0,
        why: "UV flipped: BR shows texel (0,0)",
      },
      {
        rect: [64, 72, 16, 16],
        rgba: px(0.1, 0.45, 0.8),
        maxDelta: 0,
        why: "world_vertex_coords: model (scale 2) applied before the code's +8, then the binding's canvas matrix (translate 48)",
      },
      {
        rect: [80, 72, 8, 16],
        rgba: clear,
        maxDelta: 0,
        why: "where +8 before the model would land",
      },
      {
        rect: [12, 80, 8, 8],
        rgba: px(f32(0.5 * f32(1.2)), 0.25, 0.1),
        maxDelta: 0,
        why: "TEXTURE_PIXEL_SIZE is 1 / the 2x2 texture's size in both stages",
      },
    ],
  };
}

// ---- mat2 varyings --------------------------------------------------------------------

// The matrix swaps the two channels: without it the draw would be (0.8, 0.2, 0.4).
const MAT2_SWAP = server(`shader_type canvas_item;
varying mat2 basis;
void vertex() {
	basis = mat2(vec2(0.0, 1.0), vec2(1.0, 0.0));
}
void fragment() {
	COLOR = vec4(basis * vec2(0.8, 0.2), 0.4, 1.0);
}
`);
// Column-major across both stages: m[0] is (COLOR.r, COLOR.g), m[1] is (COLOR.b, 0.8).
const MAT2_COLUMNS = server(`shader_type canvas_item;
varying mat2 basis;
void vertex() {
	basis = mat2(COLOR.rg, vec2(COLOR.b, 0.8));
}
void fragment() {
	COLOR = vec4(basis[0].y, basis[1].x, basis[1].y, 1.0);
}
`);

function mat2VaryingCase(): ProgramCase {
  const c: Rgba = [0.2, 0.4, 0.6, 1];
  return {
    name: "programMat2Varying",
    items: scene("programMat2Varying", [
      at(4, 4, 16, 16, { program: 1 }),
      at(28, 4, 16, 16, { program: 2, colors: [c, c, c, c] }),
    ]),
    programs: [
      { id: 1, code: MAT2_SWAP },
      { id: 2, code: MAT2_COLUMNS },
    ],
    bindings: [
      { slot: 0, program: 1 },
      { slot: 1, program: 2 },
    ],
    expect: [
      {
        rect: [4, 4, 16, 16],
        rgba: px(0.2, 0.8, 0.4),
        maxDelta: 0,
        why: "the mat2 from vertex() swaps (0.8, 0.2) in fragment()",
      },
      {
        rect: [28, 4, 16, 16],
        rgba: px(0.4, 0.6, 0.8),
        maxDelta: 0,
        why: "a mat2 built from the vertex colour keeps its columns across the stages",
      },
    ],
  };
}

// ---- integers and array initialisers ------------------------------------------------------

// GLSL ES has no implicit conversions and no brace lists: a literal turned float, or a list left
// as Godot writes it, in either stage and the program does not compile.
const INTEGERS = server(`shader_type canvas_item;
const vec2 SHADES[2] = {
	vec2(0.2, 0.8), vec2(0.4, 0.6)
};
void vertex() {
	int[2] shifts = {8, 24};
	VERTEX.x += float(shifts[3 % 2]);
}
void fragment() {
	ivec2 size = textureSize(TEXTURE, 0);
	vec4 green = texelFetch(TEXTURE, size - 1 - ivec2(0, 1), 0);
	COLOR = vec4(SHADES[7 % size.x].x, green.g * 0.6 + green.r, SHADES[0].y, 1.0);
}
`);

function integersCase(): ProgramCase {
  return {
    name: "programIntegers",
    items: scene(
      "programIntegers",
      [at(4, 4, 16, 16, { texture: 2, program: 1 })],
      [QUADRANTS],
    ),
    programs: [{ id: 1, code: INTEGERS }],
    bindings: [{ slot: 0, program: 1 }],
    expect: [
      {
        rect: [28, 4, 16, 16],
        rgba: px(0.4, 0.6, 0.8),
        maxDelta: 0,
        why: "7 % 2 picks the second shade, the fetched texel is the green one",
      },
      {
        rect: [4, 4, 16, 16],
        rgba: px(...CLEAR),
        maxDelta: 0,
        why: "vertex() moved the quad by the second shift",
      },
    ],
  };
}

// ---- lighting outputs without lights -----------------------------------------------------

// Every lighting output is written; without a light pass none of them reaches the colour.
const LIGHTING_OUTPUTS = server(`shader_type canvas_item;
varying mat2 NORMAL_MATRIX;
void vertex() {
	NORMAL_MATRIX = mat2(vec2(0.0, 1.0), vec2(-1.0, 0.0));
}
void fragment() {
	NORMAL_MAP = texture(TEXTURE, UV).rgb;
	NORMAL_MAP_DEPTH = 0.5;
	NORMAL.xy = NORMAL_MATRIX * NORMAL.xy;
	LIGHT_VERTEX.z = 4.0;
	SHADOW_VERTEX += vec2(8.0);
	COLOR = vec4(0.2, 0.6, 0.8, 1.0);
}
`);

function lightingOutputsCase(): ProgramCase {
  return {
    name: "programLightingOutputs",
    items: scene("programLightingOutputs", [at(4, 4, 16, 16, { program: 1 })]),
    programs: [{ id: 1, code: LIGHTING_OUTPUTS }],
    bindings: [{ slot: 0, program: 1 }],
    expect: [
      {
        rect: [4, 4, 16, 16],
        rgba: px(0.2, 0.6, 0.8),
        maxDelta: 0,
        why: "the program compiles with its lighting locals and draws its own colour",
      },
    ],
  };
}

// ---- canvas2d mipmap filters: every level has a colour of its own ---------------------

/** Red, green, blue, yellow, magenta: level 0 and the four below it of a 16² texture. */
const LEVEL_COLOURS: readonly Rgba[] = [
  [255, 0, 0, 255],
  [0, 255, 0, 255],
  [0, 0, 255, 255],
  [255, 255, 0, 255],
  [255, 0, 255, 255],
];

/** A 16x16 texture with `levels` levels below level 0 (0: level 0 alone), its texel at `x` of the
 *  `side`-texel level `level` from `colour`. */
function levelled(
  id: number,
  levels = 4,
  colour = (level: number, _x: number, _side: number) => LEVEL_COLOURS[level],
): TextureSpec {
  const image = (level: number): TextureSpec => {
    const side = 16 >> level;
    return texture(
      id,
      side,
      side,
      Array.from({ length: side * side }, (_, i) =>
        colour(level, i % side, side),
      ),
    );
  };
  const lower = Array.from({ length: levels }, (_, l) => [
    ...image(l + 1).rgba,
  ]).flat();
  return {
    ...image(0),
    ...(levels > 0 ? { lower: Uint8Array.from(lower) } : {}),
  };
}

/** [`levelled`], but level 1 is green on its left half and blue on its right: its wrap shows. */
const halved = (id: number): TextureSpec =>
  levelled(id, 4, (level, x, side) =>
    level === 1 ? LEVEL_COLOURS[x < side / 2 ? 1 : 2] : LEVEL_COLOURS[level],
  );

const RED = px(1, 0, 0);
const GREEN = px(0, 1, 0);
const BLUE = px(0, 0, 1);

const exact = (
  rect: Expectation["rect"],
  rgba: Rgba,
  why: string,
): Expectation => ({ rect, rgba, maxDelta: 0, why });

/** The builtin draw over a 16² texture: `w` pixels across it is level `log2(16 / w)`. */
function mipmapLevelsCase(): ProgramCase {
  const sampled = (
    x: number,
    y: number,
    side: number,
    options: QuadOptions = {},
  ) => at(x, y, side, side, { texture: 1, levels: {}, ...options });
  const blend = { levels: { blend: true } };
  // 16 texels over 6 pixels: level 1.415, so 0.415 of level 2 over level 1.
  const between = px(0, 1 - 0.415, 0.415);
  const tolerant = (rect: Expectation["rect"], why: string): Expectation => ({
    rect,
    rgba: between,
    maxDelta: 16,
    why,
  });
  return {
    name: "mipmapLevels",
    items: scene(
      "mipmapLevels",
      [
        sampled(0, 0, 8),
        sampled(10, 0, 4),
        sampled(16, 0, 8, blend),
        sampled(26, 0, 4, blend),
        sampled(32, 0, 6),
        sampled(40, 0, 6, blend),
        sampled(48, 0, 6, { ...blend, filter: "linear" }),
        // No mipmap filter: the one draw here that the four-slot program may take.
        at(0, 12, 8, 8, { texture: 1 }),
        // The levels of texture 2 are not there: level 0, never an incomplete texture's black.
        sampled(10, 12, 8, { texture: 2 }),
        sampled(20, 12, 4, { texture: 2, filter: "linear", ...blend }),
        // Twice across level 1 of the halved texture, 16x8 pixels.
        at(0, 24, 16, 8, {
          texture: 3,
          levels: {},
          wrap: "repeat",
          uv: [0, 0, 2, 1],
        }),
        at(20, 24, 16, 8, { texture: 3, levels: {}, uv: [0, 0, 2, 1] }),
      ],
      [levelled(1), levelled(2, 0), halved(3)],
    ),
    programs: [],
    bindings: [],
    slotCalls: 1,
    expect: [
      exact([0, 0, 8, 8], GREEN, "nearest between levels, 1/2: level 1"),
      exact([10, 0, 4, 4], BLUE, "nearest between levels, 1/4: level 2"),
      exact([16, 0, 8, 8], GREEN, "blended, 1/2: level 1"),
      exact([26, 0, 4, 4], BLUE, "blended, 1/4: level 2"),
      exact([32, 0, 6, 6], GREEN, "nearest between levels, 3/8: level 1"),
      tolerant([40, 0, 6, 6], "blended, 3/8: between levels 1 and 2"),
      tolerant([48, 0, 6, 6], "linear and blended, 3/8"),
      exact([0, 12, 8, 8], RED, "no mipmap filter: level 0"),
      exact([10, 12, 8, 8], RED, "levels not there yet: level 0"),
      exact([20, 12, 4, 4], RED, "levels not there yet, linear: level 0"),
      exact([0, 24, 4, 8], GREEN, "repeat, first half"),
      exact([4, 24, 4, 8], BLUE, "repeat, second half"),
      exact([8, 24, 4, 8], GREEN, "repeat, first half again"),
      exact([12, 24, 4, 8], BLUE, "repeat, second half again"),
      exact([20, 24, 4, 8], GREEN, "clamp, first half"),
      exact([24, 24, 4, 8], BLUE, "clamp, second half"),
      exact([28, 24, 8, 8], BLUE, "clamp: the edge's colour beyond it"),
    ],
  };
}

const LEVEL_MAP = server(`shader_type canvas_item;

uniform sampler2D level_map : filter_nearest_mipmap;

void fragment() {
	COLOR = texture(level_map, UV);
}
`);
/** `Sampler::MIPMAP` with nearest filtering and clamp. */
const NEAREST_MIPMAP = 8;

const levelMap = (slot: number, map: number): BindingSpec => ({
  slot,
  program: 1,
  samplers: [{ name: "level_map", texture: map, sampler: NEAREST_MIPMAP }],
});

/** A shader's own sampler with a mipmap hint, and a canvas texture's specular map. */
function programMipmapSamplersCase(): ProgramCase {
  const mapped = (x: number, side: number, program: number) =>
    at(x, 0, side, side, { program, levels: {} });
  return {
    name: "programMipmapSamplers",
    items: scene(
      "programMipmapSamplers",
      [mapped(0, 8, 1), mapped(10, 4, 1), mapped(16, 4, 2), mapped(24, 8, 3)],
      [levelled(1), levelled(2, 0)],
    ),
    programs: [
      // The transpile a `canvas2d` session takes: it accepts the mipmap hint.
      { id: 1, code: LEVEL_MAP, canvasMaps: true },
      { id: 2, code: SPECULAR_RGB, canvasMaps: true },
    ],
    bindings: [
      levelMap(0, 1),
      {
        slot: 1,
        program: 2,
        uniforms: [{ name: "GSW_SPECULAR_SHININESS", float: [1, 1, 1, 1] }],
        samplers: [
          { name: "GSW_SPECULAR_MAP", texture: 1, sampler: NEAREST_MIPMAP },
        ],
      },
      levelMap(2, 2),
    ],
    expect: [
      exact([0, 0, 8, 8], GREEN, "hinted sampler, 1/2: level 1"),
      exact([10, 0, 4, 4], BLUE, "hinted sampler, 1/4: level 2"),
      exact([16, 0, 4, 4], BLUE, "specular map, 1/4: level 2"),
      exact([24, 0, 8, 8], RED, "hinted sampler, no levels yet: level 0"),
    ],
  };
}

/** Three filters whose sampler objects the page reads back: anisotropy 4, 16 and none. Not in
 *  [`buildProgramCases`]: its expectation is the samplers', not the pixels'. */
export function anisotropyCase(): ProgramCase {
  const sampled = (x: number, anisotropy: number) =>
    at(x, 0, 4, 16, { texture: 1, levels: { blend: true, anisotropy } });
  return {
    name: "mipmapAnisotropy",
    items: scene(
      "mipmapAnisotropy",
      [sampled(0, 4), sampled(8, 16), sampled(16, 1)],
      [levelled(1)],
    ),
    programs: [],
    bindings: [],
    expect: [],
  };
}

/** A surface that samples a root texture whose levels arrive after its first frame: the surface
 *  quad is half the texture's size, the root draws the surface 1:1. */
export function surfaceLevelsCase(): {
  root: ItemsCase;
  surface: ItemsCase;
  /** The texture id the root samples the surface by. */
  alias: number;
} {
  const target = (name: string, meshes: ItemsCase["meshes"]): ItemsCase => ({
    ...scene(name, meshes, [levelled(1)]),
    width: 8,
    height: 8,
    format: "rgba8",
  });
  return {
    root: target("surfaceLevelsRoot", [at(0, 0, 8, 8, { texture: 7 })]),
    surface: target("surfaceLevels", [
      at(0, 0, 8, 8, { texture: 1, levels: {} }),
    ]),
    alias: 7,
  };
}

export function buildProgramCases(): ProgramCase[] {
  return [
    ...msdfCases(),
    vertexCase(),
    mat2VaryingCase(),
    integersCase(),
    lightingOutputsCase(),
    {
      name: "programTint",
      items: scene("programTint", [
        at(4, 4, 16, 16, { program: 1 }),
        at(28, 4, 16, 16, { program: 2 }),
      ]),
      programs: [{ id: 1, code: TINT }],
      bindings: [
        {
          slot: 0,
          program: 1,
          uniforms: [
            { name: "tint", float: [0.2, 0.4, 0.2, 1] },
            { name: "gain", float: [2] },
          ],
        },
        {
          // The declared defaults: tint vec4(1.0), gain 1.0.
          slot: 1,
          program: 1,
          uniforms: [
            { name: "tint", float: [1, 1, 1, 1] },
            { name: "gain", float: [1] },
          ],
        },
      ],
      expect: [
        {
          rect: [4, 4, 16, 16],
          rgba: px(f32(f32(0.2) * 2), f32(f32(0.4) * 2), f32(f32(0.2) * 2)),
          maxDelta: 0,
          why: "grid(tint * gain) through an @@-include helper",
        },
        {
          rect: [28, 4, 16, 16],
          rgba: px(1, 1, 1),
          maxDelta: 0,
          why: "the declared defaults",
        },
        {
          rect: [48, 48, 8, 8],
          rgba: px(0.2, 0.2, 0.4),
          maxDelta: 0,
          why: "clear",
        },
      ],
    },
    {
      name: "programIntTypes",
      items: scene("programIntTypes", [
        at(4, 4, 12, 12, { program: 1 }),
        at(20, 4, 12, 12, { program: 2 }),
        at(36, 4, 12, 12, { program: 3 }),
      ]),
      programs: [
        { id: 1, code: PHASE },
        { id: 2, code: TYPES },
      ],
      bindings: [
        { slot: 0, program: 1, uniforms: [{ name: "phase", int: [8] }] },
        {
          slot: 1,
          program: 2,
          uniforms: [
            { name: "on", int: [1] },
            { name: "k", int: [2] },
            { name: "f", float: [0] },
            { name: "v2", float: [0.4, 0] },
            { name: "v3", float: [0, 0.8, 0] },
            { name: "iv", int: [0, 0] },
            { name: "lv", float: [0.1, 0.2, 0.75, 0.4] },
          ],
        },
        {
          slot: 2,
          program: 2,
          uniforms: [
            { name: "on", int: [0] },
            { name: "k", int: [0] },
            { name: "f", float: [0.6] },
            { name: "v2", float: [0, 0] },
            { name: "v3", float: [0, 0, 0] },
            { name: "iv", int: [0, 3] },
            { name: "lv", float: [0, 0, 0, 0] },
          ],
        },
      ],
      expect: [
        {
          rect: [4, 4, 12, 12],
          // p = 8 % 6 = 2: (2·0.2, (5-2)·0.2, 0.4), integer % and int arithmetic.
          rgba: px(f32(2 * f32(0.2)), f32(3 * f32(0.2)), 0.4),
          maxDelta: 0,
          why: "phase: int modulo and int subtraction",
        },
        {
          rect: [20, 4, 12, 12],
          rgba: px(0.4, 0.8, 0.75),
          maxDelta: 0,
          why: "types on: lv[k] dynamic index into a uniform float array",
        },
        {
          rect: [36, 4, 12, 12],
          rgba: px(0.6, f32(3 * f32(0.2)), 0),
          maxDelta: 0,
          why: "types off: float(iv.y) from an ivec2",
        },
      ],
    },
    {
      name: "programSampler",
      items: scene(
        "programSampler",
        [at(4, 4, 16, 16, { program: 1 }), at(28, 4, 16, 16, { program: 2 })],
        [QUADRANTS],
      ),
      programs: [{ id: 1, code: PAL }],
      bindings: [
        {
          slot: 0,
          program: 1,
          uniforms: [{ name: "mul", float: [1, 1, 1, 1] }],
          samplers: [{ name: "pal", texture: 2, sampler: NEAREST_CLAMP }],
        },
        {
          slot: 1,
          program: 1,
          uniforms: [{ name: "mul", float: [0.75, 0.25, 0.375, 1] }],
          samplers: [{ name: "pal", texture: 2, sampler: NEAREST_CLAMP }],
        },
      ],
      expect: [
        ...quadrants(4, 4, [1, 1, 1, 1], "pal × (1,1,1,1)"),
        ...quadrants(
          28,
          4,
          [0.75, 0.25, 0.375, 1],
          "pal × (0.75,0.25,0.375,1)",
        ),
      ],
    },
    specularMapCase(),
    {
      name: "programGlobals",
      items: scene(
        "programGlobals",
        [
          at(4, 4, 12, 12, { program: 1 }),
          at(20, 4, 12, 12, { program: 2 }),
          at(36, 4, 12, 12, { program: 3 }),
          at(4, 24, 16, 16, { program: 4 }),
          // The draw's own texture differs from the global's image.
          at(24, 24, 16, 16, { program: 5, texture: 3 }),
        ],
        [QUADRANTS, texture(3, 1, 1, [[255, 0, 255, 255]])],
      ),
      programs: [
        { id: 1, code: GLOBAL_UINT },
        { id: 2, code: GLOBAL_BVEC },
        { id: 3, code: GLOBAL_MAT3 },
        { id: 4, code: GLOBAL_SAMPLER },
        { id: 5, code: GLOBAL_PREFIXED },
      ],
      bindings: [
        // 3000000000 as the same 32 bits in a signed int, as the applier sends a `uint`.
        {
          slot: 0,
          program: 1,
          uniforms: [{ name: "g_count", int: [-1294967296] }],
        },
        {
          slot: 1,
          program: 2,
          uniforms: [{ name: "g_bits", int: [1, 0, 1] }],
        },
        // Column-major, every component different: a transposed upload reads another column.
        {
          slot: 2,
          program: 3,
          uniforms: [
            {
              name: "g_basis",
              float: [0.2, 0.4, 0.6, 0.1, 0.3, 0.55, 0.7, 0.9, 1],
            },
          ],
        },
        {
          slot: 3,
          program: 4,
          samplers: [{ name: "g_map", texture: 2, sampler: NEAREST_CLAMP }],
        },
        // The names the translator declares them by.
        {
          slot: 4,
          program: 5,
          uniforms: [{ name: "GSW_GLOBAL_u_gain", float: [0.6] }],
          samplers: [
            {
              name: "GSW_GLOBAL_gsw_image",
              texture: 2,
              sampler: NEAREST_CLAMP,
            },
          ],
        },
      ],
      expect: [
        {
          rect: [4, 4, 12, 12],
          rgba: px(0.75, 0.2, 0.4),
          maxDelta: 0,
          why: "global uint above 2^31: 3000000000 / 4000000000",
        },
        {
          rect: [20, 4, 12, 12],
          rgba: px(0.8, 0.2, 0.4),
          maxDelta: 0,
          why: "global bvec3 (true, false, true)",
        },
        {
          rect: [36, 4, 12, 12],
          rgba: px(f32(0.1), f32(0.3), f32(0.55)),
          maxDelta: 0,
          why: "global mat3: its second column",
        },
        ...quadrants(4, 24, [1, 1, 1, 1], "global sampler"),
        ...quadrants(24, 24, [0.6, 0.6, 0.6, 1], "globals with renderer names"),
      ],
    },
    {
      name: "programRendererNames",
      items: scene(
        "programRendererNames",
        // The draw's own texture differs from the material's image.
        [at(4, 4, 16, 16, { program: 1, texture: 3 })],
        [QUADRANTS, texture(3, 1, 1, [[255, 0, 255, 255]])],
      ),
      programs: [{ id: 1, code: MATERIAL_PREFIXED }],
      bindings: [
        // The names the translator declares them by.
        {
          slot: 0,
          program: 1,
          uniforms: [
            { name: "GSW_UNIFORM_u_tint", float: [1, 0.8, 0.6, 1] },
            { name: "GSW_UNIFORM_gsw_steps", float: [0, 0.6] },
          ],
          samplers: [
            {
              name: "GSW_UNIFORM_u_image",
              texture: 2,
              sampler: NEAREST_CLAMP,
            },
          ],
        },
      ],
      expect: quadrants(
        4,
        4,
        [0.6, 0.48, 0.36, 1],
        "material uniforms with renderer names",
      ),
    },
    {
      name: "programInstance",
      items: scene(
        "programInstance",
        [
          at(4, 4, 16, 16, { program: 1 }),
          at(28, 4, 16, 16, { program: 2, item: 1 }),
        ],
        [],
        [WHITE, WHITE],
      ),
      programs: [{ id: 1, code: INST }],
      bindings: [
        {
          slot: 0,
          program: 1,
          uniforms: [{ name: "inst_color", float: [0.2, 0.8, 0.4, 1] }],
        },
        {
          slot: 1,
          program: 1,
          uniforms: [{ name: "inst_color", float: [0.8, 0.2, 0.6, 1] }],
        },
      ],
      expect: [
        {
          rect: [4, 4, 16, 16],
          rgba: px(0.2, 0.8, 0.4),
          maxDelta: 0,
          why: "item 0's value",
        },
        {
          rect: [28, 4, 16, 16],
          rgba: px(0.8, 0.2, 0.6),
          maxDelta: 0,
          why: "item 1's value",
        },
      ],
    },
    {
      name: "programColorInput",
      items: scene(
        "programColorInput",
        [
          at(4, 4, 16, 16, {
            program: 1,
            colors: [
              [0.8, 0.4, 0.2, 1],
              [0.8, 0.4, 0.2, 1],
              [0.8, 0.4, 0.2, 1],
              [0.8, 0.4, 0.2, 1],
            ],
          }),
          at(28, 4, 16, 16, { program: 2, texture: 2, item: 1 }),
        ],
        [QUADRANTS],
        [
          [1, 0.5, 1, 1],
          [1, 1, 1, 1],
        ],
      ),
      programs: [
        { id: 1, code: QUARTER },
        { id: 2, code: OWN_TEXTURE },
      ],
      bindings: [
        // post_modulate: a canvas modulate applied after the code (Godot's canvas_modulation).
        { slot: 0, program: 1, post_modulate: [0.5, 1, 1, 1] },
        { slot: 1, program: 2 },
      ],
      expect: [
        {
          rect: [4, 4, 16, 16],
          // COLOR = vertex (0.8,0.4,0.2) × modulate (1,0.5,1) = (0.8,0.2,0.2); × 0.25; × post
          // (0.5,1,1).
          rgba: px(
            f32(f32(f32(0.8) * 0.25) * 0.5),
            f32(f32(f32(0.4) * 0.5) * 0.25),
            f32(f32(0.2) * 0.25),
          ),
          maxDelta: 0,
          why: "COLOR in is vertex colour × modulate; the canvas modulate comes after",
        },
        ...quadrants(28, 4, [1, 1, 1, 1], "TEXTURE is the item's own texture"),
      ],
    },
    {
      name: "programGate6",
      items: scene("programGate6", [
        at(4, 4, 16, 16, { program: 1 }),
        at(28, 4, 16, 16, { program: 2 }),
      ]),
      programs: [
        { id: 1, code: PHASE_TINT },
        { id: 2, code: BURN },
      ],
      bindings: [
        {
          slot: 0,
          program: 1,
          uniforms: [
            { name: "phase", int: [9] },
            { name: "tint", float: [1, 0.5, 0.25, 1] },
          ],
        },
        { slot: 1, program: 2, uniforms: [{ name: "iterations", int: [3] }] },
      ],
      expect: [
        {
          rect: [4, 4, 16, 16],
          // phase 9 % 6 = 3: tint.rgb × 0.6.
          rgba: px(
            f32(1 * f32(3 * f32(0.2))),
            f32(0.5 * f32(3 * f32(0.2))),
            f32(0.25 * f32(3 * f32(0.2))),
          ),
          maxDelta: 0,
          why: "phase_tint",
        },
        {
          rect: [28, 4, 16, 16],
          rgba: px(0.2, 0.2, 0.4),
          maxDelta: 0,
          why: "burn: alpha step(1e9, acc) = 0, the target unchanged",
        },
      ],
    },
    {
      name: "programCompileFailure",
      items: scene("programCompileFailure", [
        at(4, 4, 16, 16, { program: 1 }),
        at(28, 4, 16, 16, { program: 2 }),
      ]),
      programs: [
        { id: 1, code: QUARTER },
        { id: 9, code: null },
      ],
      bindings: [
        { slot: 0, program: 1 },
        { slot: 1, program: 9 },
      ],
      failing: [9],
      skipped: 1,
      expect: [
        {
          rect: [4, 4, 16, 16],
          rgba: px(0.25, 0.25, 0.25),
          maxDelta: 0,
          why: "the program that compiled",
        },
        {
          rect: [28, 4, 16, 16],
          rgba: px(0.2, 0.2, 0.4),
          maxDelta: 0,
          why: "a binding of a program that failed to compile is not drawn",
        },
      ],
    },
    {
      name: "opaqueBlends",
      items: scene("opaqueBlends", [
        at(0, 0, 64, 32, {
          colors: [
            [0.4, 0.6, 0.2, 1],
            [0.4, 0.6, 0.2, 1],
            [0.4, 0.6, 0.2, 1],
            [0.4, 0.6, 0.2, 1],
          ],
        }),
        at(4, 4, 16, 16, {
          blend: "mul",
          colors: [
            [0.4, 0.2, 0.6, 0.6],
            [0.4, 0.2, 0.6, 0.6],
            [0.4, 0.2, 0.6, 0.6],
            [0.4, 0.2, 0.6, 0.6],
          ],
        }),
        at(28, 4, 16, 16, {
          blend: "disabled",
          colors: [
            [0.4, 0.2, 0.6, 0.6],
            [0.4, 0.2, 0.6, 0.6],
            [0.4, 0.2, 0.6, 0.6],
            [0.4, 0.2, 0.6, 0.6],
          ],
        }),
        at(4, 40, 16, 16, {
          blend: "mul",
          colors: [
            [0.5, 0.25, 0.75, 0.6],
            [0.5, 0.25, 0.75, 0.6],
            [0.5, 0.25, 0.75, 0.6],
            [0.5, 0.25, 0.75, 0.6],
          ],
        }),
      ]),
      programs: [],
      bindings: [],
      expect: [
        {
          rect: [4, 4, 16, 16],
          // GL_DST_COLOR × the STRAIGHT source, alpha kept (GL_ZERO, GL_ONE).
          rgba: px(0.4 * 0.4, 0.6 * 0.2, 0.2 * 0.6, 1),
          maxDelta: 1,
          why: "mul on Godot's non-transparent target: dst × straight src, dst alpha kept (a product in the blend unit: within 1)",
        },
        {
          rect: [28, 4, 16, 16],
          rgba: px(0.4, 0.2, 0.6, 0.6),
          maxDelta: 0,
          why: "disabled: the straight source, its own alpha (2 bits)",
        },
        {
          rect: [4, 40, 16, 16],
          // Over the clear (0.2, 0.2, 0.4): exact binary fractions, so no rounding ambiguity.
          rgba: px(0.2 * 0.5, 0.2 * 0.25, 0.4 * 0.75, 1),
          maxDelta: 1,
          why: "mul over the clear colour, dst alpha kept",
        },
      ],
    },
    mipmapLevelsCase(),
    programMipmapSamplersCase(),
  ];
}

export function programCaseByName(name: string): ProgramCase {
  const c = [...buildProgramCases(), anisotropyCase()].find(
    (x) => x.name === name,
  );
  if (!c) throw new Error(`no program case ${name}`);
  return c;
}

// ---- damage: a program whose vertex stage keeps positions, moving between frames ----------

/** A multi-frame case for the damage pass: the same list drawn with partial redraws on and off
 *  must give byte-identical targets on every frame. No hand model: the full redraw is the
 *  reference. */
export interface ProgramDamageCase {
  name: string;
  /** Frames after the first change only items. */
  items: ItemsCase;
  programs: ProgramSpec[];
  bindings: BindingSpec[];
  /** Programs whose code keeps positions (a receiver proves it from the code,
   *  `ProgramInfo::vertex_moves`; the test executor is told). */
  keeps: number[];
  /** Textures whose levels below level 0 arrive before the second frame. */
  lateLevels?: number[];
  /** Pixels of the damage-on target: one colour per frame. */
  probes?: { x: number; y: number; rgba: Rgba[] }[];
  /** A bound on every moved frame's redrawn area (500 without it). */
  maxPermille?: number;
}

/** Levels arrive and nothing else changes: the draws that sample the texture, a builtin one and
 *  one through a program sampler, are redrawn and show level 1; the large draw of another texture
 *  is not. */
function levelsArriveDamageCase(): ProgramDamageCase {
  const still = () =>
    Array.from({ length: 4 }, () => ({ xform: IDENTITY, modulate: WHITE }));
  const items: ItemsCase = {
    name: "mipmapLevelsArrive",
    width: 160,
    height: 128,
    format: "rgba8",
    opaque: true,
    clear: CLEAR,
    textures: [levelled(1), QUADRANTS],
    meshes: [
      at(8, 8, 8, 8, { item: 0, texture: 1, levels: {} }),
      at(24, 8, 8, 8, { item: 1, program: 1, levels: {} }),
      // Larger than the bound: a redraw of it would show in the area.
      at(40, 40, 112, 80, { item: 2, texture: 2 }),
      at(8, 24, 8, 8, { item: 3, texture: 1 }),
    ],
    frames: [still(), still()],
  };
  return {
    name: "mipmapLevelsArrive",
    items,
    programs: [{ id: 1, code: LEVEL_MAP, canvasMaps: true }],
    bindings: [levelMap(0, 1)],
    keeps: [],
    lateLevels: [1],
    probes: [
      { x: 12, y: 12, rgba: [RED, GREEN] },
      { x: 28, y: 12, rgba: [RED, GREEN] },
      { x: 12, y: 28, rgba: [RED, RED] },
    ],
    maxPermille: 100,
  };
}

/** A tint shader whose `vertex()` only hands the vertex colour on through a varying. */
const KEEP_TINT = server(`shader_type canvas_item;
uniform vec4 tint = vec4(1.0);
varying vec4 modulate_color;
void vertex() {
	modulate_color = COLOR;
}
void fragment() {
	COLOR = texture(TEXTURE, UV) * modulate_color * tint;
}
`);

type Affine = readonly [number, number, number, number, number, number];

/** `a · b` for 2x3 affines (Godot columns), each product and sum rounded to f32 as an applier's
 *  float32 `Transform2D` composes them. */
const compose = (a: Affine, b: Affine): Affine => [
  f32(f32(a[0] * b[0]) + f32(a[2] * b[1])),
  f32(f32(a[1] * b[0]) + f32(a[3] * b[1])),
  f32(f32(a[0] * b[2]) + f32(a[2] * b[3])),
  f32(f32(a[1] * b[2]) + f32(a[3] * b[3])),
  f32(f32(f32(a[0] * b[4]) + f32(a[2] * b[5])) + a[4]),
  f32(f32(f32(a[1] * b[4]) + f32(a[3] * b[5])) + a[5]),
];

/** Godot's float32 `affine_inverse`. */
const inverseOf = (m: Affine): Affine => {
  const det = f32(f32(m[0] * m[3]) - f32(m[1] * m[2]));
  const idet = f32(1 / det);
  const a = f32(m[3] * idet);
  const b = f32(-m[1] * idet);
  const c = f32(-m[2] * idet);
  const d = f32(m[0] * idet);
  return [
    a,
    b,
    c,
    d,
    f32(-f32(f32(a * m[4]) + f32(c * m[5]))),
    f32(-f32(f32(b * m[4]) + f32(d * m[5]))),
  ];
};

/** Column-major `mat4` of a 2x3 affine. */
const mat4Of = (m: Affine): number[] => [
  m[0],
  m[1],
  0,
  0,
  m[2],
  m[3],
  0,
  0,
  0,
  0,
  1,
  0,
  m[4],
  m[5],
  0,
  1,
];

/** A card-like quad drawn with KEEP_TINT under a scaled canvas moves (sub-pixel steps, then a
 *  rotation) over builtin draws, with a translucent builtin quad over its path and a second,
 *  stationary KEEP_TINT draw: every partial frame must equal the full redraw. */
function vertexKeepsDamageCase(): ProgramDamageCase {
  const W = 160;
  const H = 128;
  const canvas: Affine = [0.75, 0, 0, 0.75, 3.5, 1.25];
  const model = (x: number, y: number, turn = 0): Affine => {
    const c = Math.cos(turn) * 1.25;
    const s = Math.sin(turn) * 1.25;
    return [f32(c), f32(s), f32(-s), f32(c), f32(x), f32(y)];
  };
  const meshes = [
    at(0, 0, 40, 40, {
      item: 0,
      colors: [
        [0.9, 0.3, 0.2, 1],
        [0.2, 0.8, 0.3, 1],
        [0.1, 0.3, 0.9, 1],
        [0.8, 0.8, 0.2, 1],
      ],
    }),
    at(0, 0, 16, 24, {
      item: 1,
      program: 1,
      texture: 2,
      colors: [
        [1, 0.5, 0.5, 1],
        [0.5, 1, 0.5, 1],
        [0.5, 0.5, 1, 1],
        [1, 1, 1, 1],
      ],
    }),
    at(0, 0, 16, 16, { item: 2, program: 2, texture: 2 }),
    at(40, 20, 48, 24, {
      item: 3,
      colors: [
        [1, 1, 1, 0.5],
        [1, 1, 1, 0.5],
        [1, 1, 1, 0.5],
        [1, 1, 1, 0.5],
      ],
    }),
    // Static draws away from the path, so a partial frame replays few of the list's draws.
    ...Array.from({ length: 8 }, (_, k) =>
      at(4 + k * 19, 104, 14, 14, {
        item: 4 + k,
        colors: [
          [0.1 * k, 0.4, 0.6, 1],
          [0.1 * k, 0.4, 0.6, 1],
          [0.7, 0.2, 0.1 * k, 1],
          [0.7, 0.2, 0.1 * k, 1],
        ],
      }),
    ),
  ];
  const frame = (card: Affine) => [
    { xform: [1, 0, 0, 1, 112, 60] as const, modulate: WHITE },
    { xform: compose(canvas, card), modulate: [1, 0.9, 0.8, 1] as Rgba },
    {
      xform: compose(canvas, model(140, 24)),
      modulate: WHITE,
    },
    { xform: IDENTITY, modulate: WHITE },
    ...Array.from({ length: 8 }, () => ({ xform: IDENTITY, modulate: WHITE })),
  ];
  const items: ItemsCase = {
    name: "programVertexKeepsDamage",
    width: W,
    height: H,
    // RGBA8 so the 8-bit readback is the target itself (a 10-bit target would be rounded).
    format: "rgba8",
    opaque: true,
    clear: CLEAR,
    textures: [QUADRANTS],
    meshes,
    frames: [
      frame(model(20, 20)),
      frame(model(23.3, 21.7)),
      frame(model(27.6, 22.25)),
      frame(model(33.1, 30.5, 0.3)),
      frame(model(52.9, 31.4, 0.35)),
    ],
  };
  const pair = [
    { name: "gsw_canvas_matrix", float: mat4Of(canvas) },
    { name: "gsw_canvas_inverse", float: mat4Of(inverseOf(canvas)) },
  ];
  return {
    name: "programVertexKeepsDamage",
    items,
    programs: [
      { id: 1, code: KEEP_TINT },
      { id: 2, code: KEEP_TINT },
    ],
    bindings: [
      {
        slot: 0,
        program: 1,
        uniforms: [{ name: "tint", float: [1, 0.85, 0.7, 1] }, ...pair],
      },
      {
        slot: 1,
        program: 2,
        uniforms: [{ name: "tint", float: [0.6, 0.7, 1, 1] }, ...pair],
      },
    ],
    keeps: [1, 2],
  };
}

export function buildProgramDamageCases(): ProgramDamageCase[] {
  return [vertexKeepsDamageCase(), levelsArriveDamageCase()];
}

export function programDamageCaseByName(name: string): ProgramDamageCase {
  const c = buildProgramDamageCases().find((x) => x.name === name);
  if (!c) throw new Error(`no program damage case ${name}`);
  return c;
}

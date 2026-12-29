import type { Rgba } from "../src/canvas-items-cases";

export type Vec2 = readonly [number, number];
export type Matrix = readonly [number, number, number, number, number, number];
export interface Light {
  texture: number;
  position: Vec2;
  height: number;
  scale: number;
  rotation: number;
  offset: Vec2;
  color: Rgba;
  energy: number;
  blend: number;
}
export interface Item {
  rect: readonly [number, number, number, number];
  transform: Matrix;
  modulate: Rgba;
  filter: "nearest" | "linear";
  normal: boolean;
  specular: boolean;
  shininess: number;
  mirror: boolean;
  transpose: boolean;
  shader: string;
  lights: readonly number[];
  region?: readonly [number, number, number, number];
}
export interface LightCase {
  name: string;
  tint: Rgba;
  items: readonly Item[];
  lights: readonly Light[];
  replacement?: boolean;
  step?: boolean;
  maps?: "pattern" | "translucent";
  canvas?: Matrix;
  clear?: Rgba;
  whiteTextures?: boolean;
}
export const SIZE = 128;
export const WHITE: Rgba = [1, 1, 1, 1];
export const DIFFUSE: Rgba = [92, 105, 128, 255];
export const NORMAL: Rgba = [164, 101, 255, 255];
export const SPECULAR: Rgba = [65, 145, 190, 255];
export const SPECULAR_COLOR: Rgba = [0.8, 0.7, 0.6, 1];
export const LIGHT_SIZE = 8;
export function lightPixels(replacement = false, white = false): number[] {
  return Array.from({ length: LIGHT_SIZE * LIGHT_SIZE }, (_, i) => {
    if (white) return [255, 255, 255, 255];
    const x = i % LIGHT_SIZE;
    const y = Math.floor(i / LIGHT_SIZE);
    return replacement
      ? [50 + x * 20, 165 - y * 15, 110, 120 + x * 10]
      : [110 + x * 15, 108 + y * 12, 174 - x * 9, 116 + y * 12];
  }).flat();
}
export const MAP_SIZE = 4;
export function mapPixels(translucent = false) {
  const texels = (fn: (x: number, y: number) => Rgba) =>
    Array.from({ length: MAP_SIZE ** 2 }, (_, i) =>
      fn(i % MAP_SIZE, Math.floor(i / MAP_SIZE)),
    ).flat();
  return {
    diffuse: texels((x, y) => [
      45 + 32 * x + 9 * y,
      57 + 19 * x + 25 * y,
      100 + 8 * x + 21 * y,
      translucent ? 115 + 17 * x + 9 * y : 255,
    ]),
    normal: texels((x, y) => [
      98 + 17 * x + 7 * y,
      90 + 7 * x + 19 * y,
      255,
      255,
    ]),
    specular: texels((x, y) => [
      15 + 65 * x + 15 * y,
      240 - 55 * x - 20 * y,
      15 + 15 * x + 65 * y,
      160 + 12 * x + 18 * y,
    ]),
  };
}
export const IDENTITY: Matrix = [1, 0, 0, 1, 0, 0];
export function multiply(a: Matrix, b: Matrix): Matrix {
  return [
    a[0] * b[0] + a[2] * b[1],
    a[1] * b[0] + a[3] * b[1],
    a[0] * b[2] + a[2] * b[3],
    a[1] * b[2] + a[3] * b[3],
    a[0] * b[4] + a[2] * b[5] + a[4],
    a[1] * b[4] + a[3] * b[5] + a[5],
  ];
}
export function inverse(m: Matrix): Matrix {
  const det = m[0] * m[3] - m[1] * m[2];
  return [
    m[3] / det,
    -m[1] / det,
    -m[2] / det,
    m[0] / det,
    (m[2] * m[5] - m[3] * m[4]) / det,
    (m[1] * m[4] - m[0] * m[5]) / det,
  ];
}
function transformed(
  angle: number,
  sx: number,
  sy: number,
  x: number,
  y: number,
): Matrix {
  const c = Math.cos(angle),
    s = Math.sin(angle);
  return [c * sx, s * sx, -s * sy, c * sy, x, y];
}
function light(p: Partial<Light> = {}): Light {
  return {
    texture: 10,
    position: [64, 64],
    height: 34,
    scale: 10,
    rotation: 0,
    offset: [0, 0],
    color: [0.6, 0.8, 0.4, 0.85],
    energy: 0.75,
    blend: 0,
    ...p,
  };
}
function item(p: Partial<Item> = {}): Item {
  return {
    rect: [-28, -20, 56, 40],
    transform: [1, 0, 0, 1, 64, 64],
    modulate: [0.9, 0.8, 0.9, 1],
    filter: "nearest",
    normal: false,
    specular: false,
    shininess: 1,
    mirror: false,
    transpose: false,
    shader: "",
    lights: [0],
    ...p,
  };
}
function scene(
  name: string,
  items: readonly Item[] = [item()],
  lights: readonly Light[] = [light()],
  p: Partial<LightCase> = {},
): LightCase {
  return { name, items, lights, tint: [0.55, 0.6, 0.65, 1], ...p };
}
const mix = [
  light({ blend: 2, color: [0.95, 0.15, 0.2, 1], energy: 1.1 }),
  light({ texture: 11, blend: 2, color: [0.1, 0.85, 0.95, 1], energy: 0.9 }),
];
const many = Array.from({ length: 15 }, (_, i) =>
  light({
    blend: 2,
    color: [
      (i % 3) * 0.35 + 0.15,
      ((i + 1) % 3) * 0.35 + 0.15,
      ((i + 2) % 3) * 0.35 + 0.15,
      1,
    ],
    energy: 0.8 + i * 0.04,
  }),
);
const normal = { normal: true };
const specular = { normal: true, specular: true, shininess: 0.3 };
const lightStep = `shader_type canvas_item;
void light() {
  float angle = dot(NORMAL, LIGHT_DIRECTION);
  float band = floor(angle * 4.0) / 4.0;
  LIGHT = vec4(COLOR.rgb * LIGHT_COLOR.rgb * LIGHT_ENERGY * band, LIGHT_COLOR.a);
}`;
const lightSpec = `shader_type canvas_item;
void light() {
  LIGHT = vec4(SPECULAR_SHININESS.rgb * LIGHT_COLOR.rgb * SPECULAR_SHININESS.a, LIGHT_COLOR.a);
}`;
const normalMap = `shader_type canvas_item;
void fragment() {
  NORMAL_MAP = vec3(0.7, 0.3, 0.88);
  NORMAL_MAP_DEPTH = 0.65;
}`;
const lightVertex = `shader_type canvas_item;
void fragment() { LIGHT_VERTEX += vec3(12.0, -7.0, 9.0); }
void light() { LIGHT = vec4(COLOR.rgb * LIGHT_COLOR.rgb * max(0.0, LIGHT_DIRECTION.z), LIGHT_COLOR.a); }`;
const canvasTransform = multiply(
  transformed(-Math.PI / 12, 1.15, 1.25, 64, 64),
  [1, 0, 0, 1, -64, -64],
);
const patterned = item({
  ...specular,
  shininess: 0.15,
  rect: [-23, -25, 46, 50],
  transform: transformed(Math.PI / 6, 1.6, 0.7, 64, 64),
  filter: "linear",
  region: [1, 0, 2, 3],
});
const translucent = item({ ...patterned, modulate: [0.9, 0.8, 0.9, 0.5] });
export const LIGHT_CASES: readonly LightCase[] = [
  scene("add"),
  scene("sub", [item()], [light({ blend: 1 })]),
  scene("mix", [item()], [mix[0]]),
  scene(
    "color-energy-height-scale-offset-rotation",
    [item(normal)],
    [
      light({
        color: [0.3, 0.95, 0.55, 0.65],
        energy: 1.2,
        height: 19,
        scale: 7,
        offset: [8, -4],
        rotation: Math.PI / 2,
      }),
    ],
  ),
  scene("mix-two", [item({ lights: [0, 1] })], mix),
  scene("mix-two-reversed", [item({ lights: [0, 1] })], [...mix].reverse()),
  scene("mix-fifteen", [item({ lights: many.map((_, i) => i) })], many),
  scene(
    "mix-fifteen-reversed",
    [item({ lights: many.map((_, i) => i) })],
    [...many].reverse(),
  ),
  scene("canvas-tint", [item()], [light()], { tint: [0.15, 0.5, 0.85, 1] }),
  scene("normal-turned", [
    item({ ...normal, transform: [0, 1, -1, 0, 64, 64] }),
  ]),
  scene("normal-mirrored", [item({ ...normal, mirror: true })]),
  scene("normal-transposed", [item({ ...normal, transpose: true })]),
  scene("specular-map", [item(specular)]),
  scene("specular-map-shininess-one", [item({ ...specular, shininess: 1 })]),
  scene("specular-without-map", [item({ ...specular, specular: false })]),
  scene(
    "light-angle-steps",
    [item({ ...normal, shader: lightStep })],
    [light()],
    { step: true },
  ),
  scene("light-specular-shininess", [item({ ...specular, shader: lightSpec })]),
  scene("normal-map-depth", [item({ shader: normalMap })]),
  scene("light-vertex", [item({ shader: lightVertex })]),
  scene("light-only", [
    item({ shader: "shader_type canvas_item; render_mode light_only;" }),
  ]),
  scene("unshaded", [
    item({
      rect: [-26, -16, 26, 32],
      shader: "shader_type canvas_item; render_mode unshaded;",
    }),
    item({ rect: [0, -16, 26, 32] }),
  ]),
  scene("nearest", [item({ rect: [-45, -34, 90, 68] })]),
  scene("linear", [item({ rect: [-45, -34, 90, 68], filter: "linear" })]),
  scene("partly-outside", [item()], [light({ scale: 5, position: [47, 54] })]),
  scene(
    "two-item-lists",
    [
      item({ rect: [-28, -16, 28, 32], lights: [0] }),
      item({ rect: [0, -16, 28, 32], lights: [1] }),
    ],
    mix,
  ),
  scene("texture-replaced", [item()], [light()], { replacement: true }),
  scene(
    "fragcoord-depth",
    [
      item({
        shader:
          "shader_type canvas_item; void light() { LIGHT = vec4(FRAGCOORD.z, 0.2, 0.0, 1.0); }",
      }),
    ],
    [light()],
    { tint: [0, 0, 0, 1] },
  ),
  scene(
    "transformed-region-maps",
    [patterned],
    [light({ scale: 13, height: 80, energy: 1.1 })],
    {
      maps: "pattern",
      canvas: canvasTransform,
    },
  ),
  scene(
    "translucent-region-add",
    [translucent],
    [light({ scale: 13, height: 80, energy: 1.1 })],
    {
      maps: "translucent",
      canvas: canvasTransform,
      clear: [0.22, 0.38, 0.15, 1],
    },
  ),
  scene(
    "translucent-region-mix",
    [translucent],
    [light({ blend: 2, scale: 13, height: 80, energy: 1.1 })],
    {
      maps: "translucent",
      canvas: canvasTransform,
      clear: [0.22, 0.38, 0.15, 1],
    },
  ),
  scene(
    "translucent-lit-saturation",
    [item({ modulate: [0.75, 0.75, 0.75, 0.5] })],
    [light({ color: WHITE, energy: 1 })],
    { tint: WHITE, whiteTextures: true },
  ),
  scene(
    "light-only-alpha-saturation",
    [
      item({
        modulate: [0.125, 0.125, 0.125, 1],
        lights: [0, 1],
        shader: "shader_type canvas_item; render_mode light_only;",
      }),
    ],
    [
      light({ color: WHITE, energy: 0.5 }),
      light({ color: WHITE, energy: 0.5 }),
    ],
    { tint: WHITE, whiteTextures: true },
  ),
];

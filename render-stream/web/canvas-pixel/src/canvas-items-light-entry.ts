import { transpileGodotItemShader } from "../../../../packages/render-stream-client/src/godot/shaders/index";
import {
  DIFFUSE,
  IDENTITY,
  type Item,
  inverse,
  LIGHT_CASES,
  LIGHT_SIZE,
  type Light,
  lightPixels,
  MAP_SIZE,
  type Matrix,
  mapPixels,
  multiply,
  NORMAL,
  SIZE,
  SPECULAR,
  SPECULAR_COLOR,
  WHITE,
} from "../light/cases";
import {
  encodePdl1,
  type ItemsCase,
  quad,
  type Rgba,
} from "./canvas-items-cases";

interface Harness {
  load(pdl: Uint8Array): void;
  mark_all(): void;
  set_draw_batching(mask: number): void;
  alias_surface(texture: number, surface: number): void;
  execute_surface(surface: number, pdl: Uint8Array, lighting?: string): string;
  set_lighting(data: string): void;
  set_binding(slot: number, json: string): void;
  begin_builtin_lit_program(id: number): void;
  begin_program(id: number, module: string, vertex: string): void;
  define_program(id: number, module: string): void;
  program_pending(id: number): boolean;
  has_program(id: number): boolean;
  poll_programs(): string;
  upload_texture(id: number, w: number, h: number, rgba: Uint8Array): void;
  execute(): string;
  read_target(): Uint8Array;
  omitted_lights(surface?: number): string;
  omit_light_layout_location(id: number): void;
  gl_error(): number;
  free(): void;
}
interface Module {
  default(options: { module_or_path: string }): Promise<unknown>;
  CanvasItemsTestHarness: {
    with_options(
      canvas: HTMLCanvasElement,
      sabotage: string,
      godot: boolean,
    ): Harness;
  };
}
let rust: Module | undefined;
async function module(): Promise<Module> {
  if (!rust) {
    const url = "/rust/canvas_items.js";
    rust = (await import(/* @vite-ignore */ url)) as Module;
    await rust.default({ module_or_path: "/rust/canvas_items_bg.wasm" });
  }
  return rust;
}

function textureMatrix(light: Light): Matrix {
  // Inverse of the light's node transform composed with its local texture rectangle.
  const side = LIGHT_SIZE * light.scale;
  const c = Math.cos(light.rotation) / side;
  const s = Math.sin(light.rotation) / side;
  const [x, y] = light.position;
  return [
    c,
    -s,
    s,
    c,
    0.5 - c * x - s * y - light.offset[0] / side,
    0.5 + s * x - c * y - light.offset[1] / side,
  ];
}
function modulate(item: Item, tint: Rgba): Rgba {
  if (item.shader) return item.modulate;
  return item.modulate.map((v, i) => v * tint[i]) as unknown as Rgba;
}
function mesh(item: Item, index: number) {
  const [x, y, w, h] = item.rect;
  const draw = quad(x, y, item.transpose ? h : w, item.transpose ? w : h, {
    item: index,
    texture: 1,
    filter: item.filter,
    uv: item.region
      ? [
          item.region[0] / MAP_SIZE,
          item.region[1] / MAP_SIZE,
          (item.region[0] + item.region[2]) / MAP_SIZE,
          (item.region[1] + item.region[3]) / MAP_SIZE,
        ]
      : item.mirror
        ? [1, 0, 0, 1]
        : [0, 0, 1, 1],
    program: item.shader ? index + 1 : undefined,
  });
  return item.transpose
    ? {
        ...draw,
        vertices: draw.vertices.map((v) => ({
          ...v,
          uv: [v.uv[1], v.uv[0]] as const,
        })),
      }
    : draw;
}
function nextFrame(): Promise<void> {
  return new Promise((resolve) => requestAnimationFrame(() => resolve()));
}
function event(canvas: HTMLCanvasElement, name: string): Promise<void> {
  return new Promise((resolve) =>
    canvas.addEventListener(name, () => resolve(), { once: true }),
  );
}
export interface LightResult {
  target: number[];
  unlit: number[];
  stats: Record<string, number>;
  steady: Record<string, number>;
  replaced?: number[];
  replacementStats?: Record<string, number>;
  changedLight?: Record<string, number>;
  changedList?: Record<string, number>;
  restored?: number[];
  restoreErrors: Record<number, string>;
  errors: Record<number, string>;
  omitted: unknown[];
  merged: number;
  glError: number;
}
async function settle(
  harness: Harness,
  ids: number[],
): Promise<Record<number, string>> {
  const errors: Record<number, string> = {};
  for (
    let i = 0;
    i === 0 || ids.some((id) => harness.program_pending(id));
    i++
  ) {
    if (i >= 600) throw new Error("light program link did not settle");
    await nextFrame();
    for (const [id, error] of JSON.parse(harness.poll_programs()) as [
      number,
      string | null,
    ][]) {
      if (error !== null) errors[id] = error;
    }
  }
  return errors;
}
async function run(
  name: string,
  godot: boolean,
  loss = false,
): Promise<LightResult> {
  const scene = LIGHT_CASES.find((c) => c.name === name);
  if (!scene) throw new Error(name);
  const canvas = document.createElement("canvas");
  canvas.width = canvas.height = SIZE;
  document.body.append(canvas);
  const harness = (await module()).CanvasItemsTestHarness.with_options(
    canvas,
    "",
    godot,
  );
  try {
    const canvasTransform = scene.canvas ?? IDENTITY;
    const items: ItemsCase = {
      name,
      width: SIZE,
      height: SIZE,
      clear: scene.clear ?? [0, 0, 0, 1],
      format: "rgba8",
      opaque: true,
      textures: [],
      meshes: scene.items.map(mesh),
      frames: [
        scene.items.map((i) => ({
          xform: multiply(canvasTransform, i.transform),
          modulate: modulate(i, scene.tint),
        })),
      ],
    };
    const upload = (replacement = false) => {
      const maps = scene.maps
        ? mapPixels(scene.maps === "translucent")
        : {
            diffuse: scene.whiteTextures ? [255, 255, 255, 255] : DIFFUSE,
            normal: NORMAL,
            specular: SPECULAR,
          };
      const side = scene.maps ? MAP_SIZE : 1;
      harness.upload_texture(1, side, side, Uint8Array.from(maps.diffuse));
      harness.upload_texture(2, side, side, Uint8Array.from(maps.normal));
      harness.upload_texture(3, side, side, Uint8Array.from(maps.specular));
      harness.upload_texture(
        10,
        LIGHT_SIZE,
        LIGHT_SIZE,
        Uint8Array.from(lightPixels(replacement, scene.whiteTextures)),
      );
      harness.upload_texture(
        11,
        LIGHT_SIZE,
        LIGHT_SIZE,
        Uint8Array.from(lightPixels(true)),
      );
    };
    upload();
    harness.load(encodePdl1(items, 0));
    const lighting = {
      builtin: 100,
      lights: scene.lights.map((l) => ({
        texture: l.texture,
        texture_matrix: multiply(textureMatrix(l), inverse(canvasTransform)),
        position: [
          canvasTransform[0] * l.position[0] +
            canvasTransform[2] * l.position[1] +
            canvasTransform[4],
          canvasTransform[1] * l.position[0] +
            canvasTransform[3] * l.position[1] +
            canvasTransform[5],
          (l.height *
            (Math.hypot(canvasTransform[0], canvasTransform[1]) +
              Math.hypot(canvasTransform[2], canvasTransform[3]))) /
            2,
        ],
        color: l.color,
        energy: l.energy,
        blend: l.blend,
      })),
      items: scene.items.map((i) => ({
        lights: i.lights,
        modulate: i.modulate,
        canvas_tint: scene.tint,
        item_transform: i.transform.slice(0, 4),
        canvas_transform: canvasTransform.slice(0, 4),
      })),
      draws: scene.items.map((i) => ({
        normal_map: i.normal ? 2 : 0,
        specular_map: i.specular ? 3 : 0,
        specular_shininess: [...SPECULAR_COLOR.slice(0, 3), i.shininess],
        normal_sign: [i.mirror ? -1 : 1, 1],
        transpose: i.transpose,
      })),
    };
    harness.set_lighting(JSON.stringify(lighting));
    harness.begin_builtin_lit_program(100);
    const ids = [100];
    for (const [i, item] of scene.items.entries()) {
      if (!item.shader) continue;
      let fallback: string;
      try {
        fallback = transpileGodotItemShader(item.shader).glsl;
      } catch {
        // The existing fallback for a shader that has lighting-only fragment inputs is plain.
        fallback = transpileGodotItemShader("shader_type canvas_item;").glsl;
      }
      harness.define_program(i + 1, fallback);
      const lit = transpileGodotItemShader(item.shader, { lit: true });
      const id = 101 + i;
      harness.begin_program(id, lit.glsl, lit.vertexGlsl ?? "");
      ids.push(id);
      harness.set_binding(
        i,
        JSON.stringify({
          program: i + 1,
          lit_program: id,
          post_modulate: item.shader.includes("unshaded") ? WHITE : scene.tint,
        }),
      );
    }
    harness.execute();
    const unlit = Array.from(harness.read_target());
    const errors = await settle(harness, ids);
    const stats = JSON.parse(harness.execute()) as Record<string, number>;
    const target = Array.from(harness.read_target());
    const steady = JSON.parse(harness.execute()) as Record<string, number>;
    let changedLight: Record<string, number> | undefined;
    let changedList: Record<string, number> | undefined;
    if (name === "two-item-lists") {
      lighting.lights[0].energy *= 0.75;
      harness.set_lighting(JSON.stringify(lighting));
      changedLight = JSON.parse(harness.execute());
      lighting.items[0].lights = [0, 1];
      harness.set_lighting(JSON.stringify(lighting));
      changedList = JSON.parse(harness.execute());
    }
    let replaced: number[] | undefined;
    let replacementStats: Record<string, number> | undefined;
    if (scene.replacement) {
      harness.upload_texture(
        10,
        LIGHT_SIZE,
        LIGHT_SIZE,
        Uint8Array.from(lightPixels(true)),
      );
      replacementStats = JSON.parse(harness.execute());
      replaced = Array.from(harness.read_target());
    }
    let restored: number[] | undefined;
    let restoreErrors: Record<number, string> = {};
    if (loss) {
      const ext = canvas
        .getContext("webgl2")
        ?.getExtension("WEBGL_lose_context");
      if (!ext) throw new Error("WEBGL_lose_context unavailable");
      const lost = event(canvas, "webglcontextlost");
      ext.loseContext();
      await lost;
      await new Promise((resolve) => setTimeout(resolve, 0));
      harness.poll_programs();
      const ready = event(canvas, "webglcontextrestored");
      ext.restoreContext();
      await ready;
      restoreErrors = await settle(harness, ids);
      upload(scene.replacement);
      harness.mark_all();
      harness.execute();
      restored = Array.from(harness.read_target());
    }
    return {
      target,
      unlit,
      stats,
      steady,
      replaced,
      replacementStats,
      changedLight,
      changedList,
      restored,
      restoreErrors,
      errors,
      omitted: JSON.parse(harness.omitted_lights()),
      merged: stats.drawsMerged,
      glError: harness.gl_error(),
    };
  } finally {
    harness.free();
    canvas.remove();
  }
}

async function unitLimit() {
  const canvas = document.createElement("canvas");
  canvas.width = canvas.height = 32;
  document.body.append(canvas);
  const harness = (await module()).CanvasItemsTestHarness.with_options(
    canvas,
    "",
    true,
  );
  try {
    for (const count of [10, 11]) {
      const names = Array.from({ length: count }, (_, i) => `own_${i}`);
      const shader = `shader_type canvas_item; ${names.map((n) => `uniform sampler2D ${n};`).join("\n")} void fragment() { COLOR *= (${names.map((n) => `texture(${n}, UV)`).join(" + ")}) / ${count}.0; }`;
      const unlit = transpileGodotItemShader(shader);
      harness.define_program(count, unlit.glsl);
      const lit = transpileGodotItemShader(shader, { lit: true });
      harness.begin_program(count + 100, lit.glsl, lit.vertexGlsl ?? "");
    }
    const list: ItemsCase = {
      name: "unit-limit-fallback",
      width: 32,
      height: 32,
      format: "rgba8",
      clear: [0, 0, 0, 1],
      opaque: true,
      textures: [],
      meshes: [quad(0, 0, 32, 32, { program: 1 })],
      frames: [[{ xform: [1, 0, 0, 1, 0, 0], modulate: [0.5, 0.25, 0.75, 1] }]],
    };
    harness.load(encodePdl1(list, 0));
    const bind = (count: number) =>
      harness.set_binding(
        0,
        JSON.stringify({
          program: count,
          lit_program: count + 100,
          post_modulate: WHITE,
          samplers: Array.from({ length: count }, (_, i) => ({
            name: `own_${i}`,
            texture: 20,
          })),
        }),
      );
    harness.upload_texture(2, 1, 1, Uint8Array.of(128, 128, 255, 255));
    harness.upload_texture(3, 1, 1, Uint8Array.of(170, 100, 60, 255));
    harness.upload_texture(10, 1, 1, Uint8Array.of(255, 255, 255, 255));
    harness.upload_texture(20, 1, 1, Uint8Array.of(255, 255, 255, 255));
    harness.set_lighting(
      JSON.stringify({
        builtin: 0,
        lights: [
          {
            texture: 10,
            texture_matrix: [1 / 32, 0, 0, 1 / 32, 0, 0],
            position: [16, 16, 20],
            color: WHITE,
            energy: 0.5,
            blend: 0,
          },
        ],
        items: [
          {
            lights: [0],
            modulate: [0.5, 0.25, 0.75, 1],
            canvas_tint: WHITE,
            item_transform: [1, 0, 0, 1],
            canvas_transform: [1, 0, 0, 1],
          },
        ],
        draws: [
          {
            normal_map: 2,
            specular_map: 3,
            specular_shininess: [0.8, 0.7, 0.6, 0.3],
            normal_sign: [1, 1],
            transpose: false,
          },
        ],
      }),
    );
    bind(10);
    harness.execute();
    const pending10 = harness.read_target();
    bind(11);
    harness.execute();
    const pending11 = harness.read_target();
    const errors = await settle(harness, [110, 111]);
    bind(10);
    const litStats = JSON.parse(harness.execute());
    const lit10Picture = harness.read_target();
    bind(11);
    const fallbackStats = JSON.parse(harness.execute());
    const fallback = harness.read_target();
    return {
      errors,
      fallbackMatches:
        pending11.every((v, i) => v === fallback[i]) &&
        fallback.some((v, i) => i % 4 !== 3 && v !== 0),
      lit10Draws:
        litStats.drawCalls === 1 &&
        litStats.drawsSkipped === 0 &&
        lit10Picture.some((v, i) => i % 4 !== 3 && v > pending10[i]),
      fallbackDraws:
        fallbackStats.drawCalls === 1 && fallbackStats.drawsSkipped === 0,
      unlit10: harness.has_program(10),
      unlit11: harness.has_program(11),
      lit10: harness.has_program(110),
      lit11: harness.has_program(111),
      glError: harness.gl_error(),
    };
  } finally {
    harness.free();
    canvas.remove();
  }
}

/** Small deterministic executor sequences that exercise readiness and texture state. */
async function reviewCase(name: string, batching: number) {
  const canvas = document.createElement("canvas");
  canvas.width = canvas.height = 32;
  document.body.append(canvas);
  const harness = (await module()).CanvasItemsTestHarness.with_options(
    canvas,
    "",
    true,
  );
  const identity = [1, 0, 0, 1, 0, 0] as const;
  const item = { xform: identity, modulate: WHITE };
  const facts = {
    normal_map: 0,
    specular_map: 0,
    specular_shininess: WHITE,
    normal_sign: [1, 1],
    transpose: false,
  };
  const lightingItem = {
    lights: [0],
    modulate: WHITE,
    canvas_tint: WHITE,
    item_transform: identity.slice(0, 4),
    canvas_transform: identity.slice(0, 4),
  };
  const lighting = {
    builtin: 100,
    lights: [
      {
        texture: 10,
        texture_matrix: [1 / 32, 0, 0, 1 / 32, 0, 0],
        position: [16, 16, 20],
        color: WHITE,
        energy: 0.4,
        blend: 0,
      },
    ],
    items: [lightingItem],
    draws: [facts] as (typeof facts | null)[],
  };
  const list: ItemsCase = {
    name,
    width: 32,
    height: 32,
    clear: [0, 0, 0, 1],
    format: "rgba8",
    opaque: true,
    textures: [],
    meshes: [quad(0, 0, 32, 32, { texture: 10 })],
    frames: [[item]],
  };
  const uploadColor = (id: number, rgba: Rgba) =>
    harness.upload_texture(id, 1, 1, Uint8Array.from(rgba));
  const pixel = (x = 16, y = 16) =>
    Array.from(
      harness.read_target().slice((y * 32 + x) * 4, (y * 32 + x) * 4 + 4),
    );
  const patch = () => harness.set_lighting(JSON.stringify(lighting));
  const shader = (source: string, lit: boolean) =>
    transpileGodotItemShader(
      `shader_type canvas_item; render_mode unshaded; void fragment() { ${source} }`,
      { lit },
    ).glsl;
  try {
    harness.set_draw_batching(batching);
    if (name === "never-lit") {
      const context = canvas.getContext("webgl2");
      if (!context) throw new Error("WebGL2 unavailable");
      const units: number[] = [];
      const active = context.activeTexture.bind(context);
      context.activeTexture = (unit) => {
        units.push(unit - context.TEXTURE0);
        active(unit);
      };
      const execute = () => {
        units.length = 0;
        const stats = JSON.parse(harness.execute());
        return { stats, units: [...units], pixel: pixel() };
      };
      uploadColor(10, [100, 80, 60, 255]);
      harness.load(encodePdl1(list, 0));
      const first = execute();
      const steady = execute();
      uploadColor(11, [40, 170, 80, 255]);
      harness.load(
        encodePdl1(
          { ...list, meshes: [quad(0, 0, 32, 32, { texture: 11 })] },
          0,
        ),
      );
      return { trace: [first, steady, execute()], glError: harness.gl_error() };
    }
    if (name === "replacement-after-light-patch") {
      uploadColor(10, [100, 80, 60, 255]);
      harness.load(encodePdl1(list, 0));
      patch();
      harness.begin_builtin_lit_program(100);
      await settle(harness, [100]);
      harness.execute();
      lighting.lights[0].energy = 0.7;
      patch();
      harness.execute();
      const before = pixel();
      uploadColor(10, [40, 170, 80, 255]);
      harness.execute();
      return { before, after: pixel(), glError: harness.gl_error() };
    }
    if (name === "viewport-light") {
      const root = {
        ...list,
        meshes: [quad(0, 0, 32, 32)],
        frames: [[{ ...item, modulate: [0, 0, 0, 1] as Rgba }]],
      };
      harness.load(encodePdl1(root, 0));
      lighting.items = [{ ...lightingItem, canvas_tint: [0, 0, 0, 1] }];
      lighting.lights[0].energy = 0.4;
      patch();
      harness.begin_builtin_lit_program(100);
      await settle(harness, [100]);
      harness.alias_surface(10, 1);
      const child = (color: Rgba, side = 4) =>
        encodePdl1(
          {
            ...list,
            width: side,
            height: side,
            meshes: [],
            frames: [[]],
            clear: color,
          },
          0,
        );
      harness.execute_surface(1, child([1, 0, 0, 1]));
      const first = pixel();
      const omitted = JSON.parse(harness.omitted_lights());
      harness.execute_surface(1, child([0, 1, 0, 1]));
      const second = pixel();
      harness.execute_surface(1, child([0, 0, 1, 1], 8));
      const resized = pixel();
      harness.alias_surface(10, 0);
      harness.execute();
      return {
        first,
        second,
        resized,
        own: pixel(),
        omitted,
        ownOmitted: JSON.parse(harness.omitted_lights()),
        glError: harness.gl_error(),
      };
    }
    if (name === "child-light-omissions" || name === "empty-light-omissions") {
      const context = canvas.getContext("webgl2");
      if (!context) throw new Error("WebGL2 unavailable");
      // A one-row texture fits the device but cannot fit the atlas's required border.
      const side = context.getParameter(context.MAX_TEXTURE_SIZE) as number;
      harness.upload_texture(10, side, 1, new Uint8Array(side * 4).fill(255));
      harness.load(encodePdl1({ ...list, meshes: [], frames: [[]] }, 0));
      if (name === "child-light-omissions") {
        const child = encodePdl1({ ...list, meshes: [quad(0, 0, 32, 32)] }, 0);
        harness.execute_surface(17, child, JSON.stringify(lighting));
        return {
          childOmitted: JSON.parse(harness.omitted_lights(17)),
          rootOmitted: JSON.parse(harness.omitted_lights(0)),
          unknownOmitted: JSON.parse(harness.omitted_lights(999)),
          glError: harness.gl_error(),
        };
      }
      lighting.items = [];
      lighting.draws = [];
      patch();
      harness.execute();
      const omittedBefore = JSON.parse(harness.omitted_lights(0));
      lighting.lights = [];
      patch();
      harness.execute();
      return {
        omittedBefore,
        omittedAfter: JSON.parse(harness.omitted_lights(0)),
        glError: harness.gl_error(),
      };
    }
    if (name === "remove-last-light") {
      uploadColor(10, [100, 80, 60, 255]);
      harness.load(encodePdl1(list, 0));
      patch();
      harness.begin_builtin_lit_program(100);
      const errors = await settle(harness, [100]);
      harness.execute();
      const lit = pixel();
      lighting.lights = [];
      lighting.items = [];
      lighting.draws = [null];
      patch();
      let removeError: string | undefined;
      try {
        harness.execute();
      } catch (error) {
        removeError = String(error);
      }
      const unlit = pixel();
      lighting.draws = [facts];
      patch();
      let invalidError: string | undefined;
      try {
        harness.execute();
      } catch (error) {
        invalidError = String(error);
      }
      return {
        lit,
        unlit,
        errors,
        removeError,
        invalidError,
        glError: harness.gl_error(),
      };
    }
    if (name === "fallback-samplers") {
      const source = `shader_type canvas_item;
        global uniform sampler2D tint;
        uniform sampler2D base_map;
        void fragment() { COLOR = texture(base_map, UV); }
        void light() { LIGHT = texture(tint, UV); }`;
      const unlit = transpileGodotItemShader(source);
      const lit = transpileGodotItemShader(source, { lit: true });
      harness.load(
        encodePdl1(
          { ...list, meshes: [quad(0, 0, 32, 32, { program: 1 })] },
          0,
        ),
      );
      lighting.lights[0].texture = 0;
      patch();
      uploadColor(30, [143, 59, 217, 255]);
      const bind = (base: number) =>
        harness.set_binding(
          0,
          JSON.stringify({
            program: 20,
            lit_program: 10,
            samplers: [
              { name: "base_map", texture: base },
              { name: "tint", texture: 31 },
            ],
          }),
        );
      bind(30);
      harness.define_program(20, unlit.glsl);
      if (batching) {
        for (let i = 0; ; i++) {
          const stats = JSON.parse(harness.execute());
          if (stats.slotFallbacks === 0) break;
          if (i >= 600) throw new Error("slot program link did not settle");
          await nextFrame();
        }
      }
      harness.begin_program(10, lit.glsl, "");
      const pending = harness.program_pending(10);
      const pendingStats = JSON.parse(harness.execute());
      const pendingFallback = pixel();
      const linkedErrors = await settle(harness, [10]);
      const readyStats = JSON.parse(harness.execute());
      const readyMissing = pixel();
      harness.begin_program(
        10,
        `${lit.glsl}\n#error intentionally refused`,
        "",
      );
      const refusedErrors = await settle(harness, [10]);
      const refusedStats = JSON.parse(harness.execute());
      const refusedFallback = pixel();
      bind(32);
      const missingStats = JSON.parse(harness.execute());
      return {
        pending,
        pendingFallback,
        readyMissing,
        refusedFallback,
        activeMissing: pixel(),
        linkedErrors,
        refusedErrors,
        pendingStats,
        readyStats,
        refusedStats,
        missingStats,
        glError: harness.gl_error(),
      };
    }
    const normal = name === "unshaded-normal";
    const meshes = [
      quad(0, 0, 16, 32, { program: 1 }),
      quad(16, 0, 16, 32, { item: 1, program: 1 }),
    ];
    harness.load(encodePdl1({ ...list, meshes, frames: [[item, item]] }, 0));
    lighting.items.push({ ...lightingItem, lights: [] });
    lighting.draws.push(null);
    if (normal) {
      uploadColor(2, [191, 64, 255, 255]);
      facts.normal_map = 2;
    }
    patch();
    harness.set_binding(0, JSON.stringify({ program: 20, lit_program: 10 }));
    harness.begin_program(
      10,
      shader(
        normal
          ? "COLOR = vec4(NORMAL, 1.0);"
          : "COLOR = vec4(1.0, 0.0, 0.0, 1.0);",
        true,
      ),
      "",
    );
    if (batching) {
      for (let i = 0; ; i++) {
        const stats = JSON.parse(harness.execute());
        if (stats.slotFallbacks === 0) break;
        if (i >= 600) throw new Error("slot program link did not settle");
        await nextFrame();
      }
    }
    const errors = await settle(harness, [10]);
    if (normal) harness.omit_light_layout_location(10);
    if (normal)
      harness.define_program(
        20,
        shader("COLOR = vec4(0.0, 0.0, 1.0, 1.0);", false),
      );
    else
      harness.begin_program(
        20,
        shader("COLOR = vec4(0.0, 0.0, 1.0, 1.0);", false),
        "",
      );
    const pending = harness.program_pending(20);
    const firstStats = JSON.parse(harness.execute());
    const first = [pixel(8), pixel(24)];
    Object.assign(errors, await settle(harness, [20]));
    const secondStats = JSON.parse(harness.execute());
    return {
      first,
      second: [pixel(8), pixel(24)],
      pending,
      errors,
      firstStats,
      secondStats,
      glError: harness.gl_error(),
    };
  } finally {
    harness.free();
    canvas.remove();
  }
}

declare global {
  interface Window {
    __gswCanvasItemsLights: {
      run: typeof run;
      unitLimit: typeof unitLimit;
      reviewCase: typeof reviewCase;
    };
  }
}
window.__gswCanvasItemsLights = { run, unitLimit, reviewCase };

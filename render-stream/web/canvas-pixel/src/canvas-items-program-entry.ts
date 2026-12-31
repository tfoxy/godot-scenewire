/**
 * The page half of `test/canvasItemsProgramPixel.test.ts`: draws one case of
 * `./canvas-items-program-cases` through the Rust `canvas-items` executor's item-space program
 * path on the real GPU. Each program's Godot code is transpiled here by the client's Godot shader helper
 * (`transpileGodotItemShader`), compiled by the executor (`define_program`), and its binding set
 * on the list (`set_binding`) before one `execute`; the target is read back.
 *
 * J1 modes: `async` begins every link (`begin_program`, no status read), executes once before any
 * poll (each program pending, its draws skipped), polls once per animation frame until every link
 * settled, and executes the list again; `async-loss` loses the context while the links are pending,
 * polls (nothing settles while lost), restores it, polls (the restore recompiled them), re-sends
 * textures and list, and executes; `async-loss-poll` polls in the task that loses the context,
 * before its event (the status reads fail on the lost context), then restores the same way. Either way the final target must meet the synchronous case's
 * expectations.
 */

import { transpileGodotItemShader } from "../../../../packages/render-stream-client/src/godot/shaders/index";
import { encodePdl1, type TextureSpec } from "./canvas-items-cases";
import {
  anisotropyCase,
  programCaseByName,
  programDamageCaseByName,
  surfaceLevelsCase,
} from "./canvas-items-program-cases";

import { type FeedbackHarness, feedback } from "./particle-feedback";

interface RustHarness extends FeedbackHarness {
  update(pdl: Uint8Array): void;
  set_damage(on: boolean): void;
  set_vertex_keeps_positions(id: number, keeps: boolean): boolean;
  upload_texture(
    id: number,
    width: number,
    height: number,
    rgba: Uint8Array,
  ): void;
  upload_texture_levels(
    id: number,
    width: number,
    height: number,
    levels: Uint8Array,
  ): void;
  alias_surface(texture: number, surface: number): void;
  execute_surface(surface: number, pdl: Uint8Array): string;
  define_program(id: number, module: string): void;
  define_program_vertex(id: number, module: string, vertex: string): void;
  begin_program(id: number, module: string, vertex: string): void;
  poll_programs(): string;
  program_pending(id: number): boolean;
  context_state(): string;
  set_binding(slot: number, json: string): void;
  execute(): string;
  read_target(): Uint8Array;
  gl_error(): number;
  free(): void;
}
interface RustModule {
  default(options: { module_or_path: string }): Promise<unknown>;
  CanvasItemsTestHarness: {
    with_options(
      canvas: HTMLCanvasElement,
      sabotage: string,
      godotOrientation: boolean,
    ): RustHarness;
  };
}

export interface ProgramCaseResult {
  width: number;
  height: number;
  target: number[];
  stats: Record<string, number>;
  /** Program id -> the definition's error (compile log), for those that failed. */
  defineErrors: Record<number, string>;
  glError: number;
  renderer: string;
  /** J1 modes: what the execute before the first poll saw, and how the links settled. */
  linking?: {
    pendingBeforePoll: number[];
    skippedBeforePoll: number;
    polls: number;
    /** `async-loss`: links settled by the poll while lost, the context state then. */
    settledWhileLost?: number;
    stateWhileLost?: string;
    /** Program id -> how many polls reported it settled. */
    reports: Record<number, number>;
  };
}

export type ProgramMode = "sync" | "async" | "async-loss" | "async-loss-poll";

/** One frame of `runDamage`: the damage-on executor's plan and how its target compares with the
 *  damage-off executor's full redraw of the same frame. */
export interface DamageFrame {
  damageMode: number;
  damageReason: number;
  damagePermille: number;
  damageRegions: number;
  /** Target bytes that differ from the full redraw's. */
  diffBytes: number;
  firstDiff: string;
  /** The damage-on target at the case's probes. */
  probes: number[][];
}

/** What the sampler objects of [`anisotropyCase`] are set to. */
export interface AnisotropyResult {
  supported: boolean;
  /** `MAX_TEXTURE_MAX_ANISOTROPY_EXT`. */
  limit: number;
  /** `TEXTURE_MAX_ANISOTROPY_EXT` of each sampler the draws bound, in draw order. */
  values: number[];
  glError: number;
}

export interface ProgramDamageResult {
  frames: DamageFrame[];
  defineErrors: Record<number, string>;
  keepsRegistered: boolean[];
  glError: number;
  renderer: string;
}

function nextFrame(): Promise<void> {
  return new Promise((resolve) => requestAnimationFrame(() => resolve()));
}

function waitFor(canvas: HTMLCanvasElement, event: string): Promise<void> {
  return new Promise((resolve) => {
    canvas.addEventListener(event, () => resolve(), { once: true });
  });
}

function uploadLevels(harness: RustHarness, t: TextureSpec): void {
  if (t.lower) harness.upload_texture_levels(t.id, t.width, t.height, t.lower);
}

function uploadTextures(
  harness: RustHarness,
  textures: readonly TextureSpec[],
): void {
  for (const t of textures) {
    harness.upload_texture(t.id, t.width, t.height, t.rgba);
    uploadLevels(harness, t);
  }
}

let rust: RustModule | null = null;

async function rustModule(): Promise<RustModule> {
  if (rust) return rust;
  const url = "/rust/canvas_items.js";
  const loaded = (await import(/* @vite-ignore */ url)) as RustModule;
  await loaded.default({ module_or_path: "/rust/canvas_items_bg.wasm" });
  rust = loaded;
  return loaded;
}

/** `godot`: draw in Godot's orientation (`ExecOptions::godot_orientation`); the target is
 * read back in design rows either way, so a case's expectations hold in both. */
async function run(
  name: string,
  godot = false,
  mode: ProgramMode = "sync",
): Promise<ProgramCaseResult> {
  const spec = programCaseByName(name);
  const module = await rustModule();
  const canvas = document.createElement("canvas");
  canvas.width = spec.items.width;
  canvas.height = spec.items.height;
  document.body.append(canvas);
  const harness = module.CanvasItemsTestHarness.with_options(
    canvas,
    spec.sabotage ?? "",
    godot,
  );
  try {
    uploadTextures(harness, spec.items.textures);
    harness.load(encodePdl1(spec.items, 0));
    const defineErrors: Record<number, string> = {};
    for (const p of spec.programs) {
      const t =
        p.code === null
          ? null
          : transpileGodotItemShader(p.code, { canvasMaps: p.canvasMaps });
      const glsl = t === null ? "this is not GLSL;" : t.glsl;
      try {
        if (mode !== "sync")
          harness.begin_program(p.id, glsl, t?.vertexGlsl ?? "");
        // a program with its own vertex stage.
        else if (t?.vertexGlsl)
          harness.define_program_vertex(p.id, glsl, t.vertexGlsl);
        else harness.define_program(p.id, glsl);
      } catch (e) {
        defineErrors[p.id] = String(e);
      }
    }
    const bind = () => {
      for (const b of spec.bindings) {
        const { slot, ...binding } = b;
        harness.set_binding(slot, JSON.stringify(binding));
      }
    };
    bind();
    let linking: ProgramCaseResult["linking"];
    if (mode !== "sync") {
      const pendingBeforePoll = spec.programs
        .map((p) => p.id)
        .filter((id) => harness.program_pending(id));
      let settledWhileLost: number | undefined;
      let stateWhileLost: string | undefined;
      let skippedBeforePoll = -1;
      if (mode === "async") {
        const before = JSON.parse(harness.execute()) as Record<string, number>;
        skippedBeforePoll = before.drawsSkipped ?? -1;
      } else {
        const ext = canvas
          .getContext("webgl2")
          ?.getExtension("WEBGL_lose_context");
        if (!ext) throw new Error("WEBGL_lose_context unavailable");
        const lost = waitFor(canvas, "webglcontextlost");
        ext.loseContext();
        if (mode === "async-loss-poll")
          // The same task: the executor has not seen the loss event yet.
          settledWhileLost = (JSON.parse(harness.poll_programs()) as unknown[])
            .length;
        await lost;
        // A later task: Chromium records the listener's preventDefault once dispatch finishes.
        await new Promise((resolve) => setTimeout(resolve, 0));
        settledWhileLost =
          (settledWhileLost ?? 0) +
          (JSON.parse(harness.poll_programs()) as unknown[]).length;
        stateWhileLost = harness.context_state();
        const restored = waitFor(canvas, "webglcontextrestored");
        ext.restoreContext();
        await restored;
      }
      let polls = 0;
      const reports: Record<number, number> = {};
      const settle = (rows: [number, string | null][]) => {
        for (const [id, log] of rows) {
          reports[id] = (reports[id] ?? 0) + 1;
          if (log !== null) defineErrors[id] = log;
        }
      };
      while (
        spec.programs.some((p) => harness.program_pending(p.id)) &&
        polls < 600
      ) {
        await nextFrame();
        settle(
          JSON.parse(harness.poll_programs()) as [number, string | null][],
        );
        polls++;
      }
      // A restored context lost every texture and needs the whole list again; the async case
      // re-sends the list too, so its second execute draws everything.
      if (mode !== "async") uploadTextures(harness, spec.items.textures);
      harness.load(encodePdl1(spec.items, 0));
      bind();
      linking = {
        pendingBeforePoll,
        skippedBeforePoll,
        polls,
        settledWhileLost,
        stateWhileLost,
        reports,
      };
    }
    let stats = JSON.parse(harness.execute()) as Record<string, number>;
    // The four-slot program links in the background: draw again until it takes its calls.
    for (let i = 0; spec.slotCalls !== undefined && i < 600; i++) {
      if (stats.slotFallbacks === 0) break;
      await nextFrame();
      harness.load(encodePdl1(spec.items, 0));
      stats = JSON.parse(harness.execute()) as Record<string, number>;
    }
    const target = Array.from(harness.read_target());
    const gl = canvas.getContext("webgl2");
    const info = gl?.getExtension("WEBGL_debug_renderer_info");
    return {
      width: spec.items.width,
      height: spec.items.height,
      target,
      stats,
      defineErrors,
      linking,
      glError: harness.gl_error(),
      renderer:
        info && gl ? String(gl.getParameter(info.UNMASKED_RENDERER_WEBGL)) : "",
    };
  } finally {
    harness.free();
    canvas.remove();
  }
}

/** Draws every frame of damage case `name` twice: with partial redraws on (frames after the first
 *  sent as `update`, so only changed items are dirty) and off (each frame loaded and drawn whole),
 *  comparing the targets byte for byte. `keeps`: tell the damage-on executor the case's
 *  keeps-positions programs (otherwise it plans them as it does any vertex stage). */
async function runDamage(
  name: string,
  godot = false,
  keeps = true,
): Promise<ProgramDamageResult> {
  const spec = programDamageCaseByName(name);
  const module = await rustModule();
  const make = (damage: boolean) => {
    const canvas = document.createElement("canvas");
    canvas.width = spec.items.width;
    canvas.height = spec.items.height;
    document.body.append(canvas);
    const harness = module.CanvasItemsTestHarness.with_options(
      canvas,
      "",
      godot,
    );
    harness.set_damage(damage);
    for (const t of spec.items.textures) {
      harness.upload_texture(t.id, t.width, t.height, t.rgba);
      if (!spec.lateLevels?.includes(t.id)) uploadLevels(harness, t);
    }
    return { canvas, harness };
  };
  const on = make(true);
  const off = make(false);
  try {
    const defineErrors: Record<number, string> = {};
    for (const p of spec.programs) {
      const t = transpileGodotItemShader(p.code ?? "", {
        canvasMaps: p.canvasMaps,
      });
      for (const h of [on.harness, off.harness]) {
        try {
          if (t.vertexGlsl) h.define_program_vertex(p.id, t.glsl, t.vertexGlsl);
          else h.define_program(p.id, t.glsl);
        } catch (e) {
          defineErrors[p.id] = String(e);
        }
      }
    }
    const keepsRegistered = keeps
      ? spec.keeps.map((id) => on.harness.set_vertex_keeps_positions(id, true))
      : [];
    const bind = (h: RustHarness) => {
      for (const b of spec.bindings) {
        const { slot, ...binding } = b;
        h.set_binding(slot, JSON.stringify(binding));
      }
    };
    const frames: DamageFrame[] = [];
    for (let f = 0; f < spec.items.frames.length; f++) {
      const pdl = encodePdl1(spec.items, f);
      if (f === 1)
        for (const t of spec.items.textures)
          if (spec.lateLevels?.includes(t.id))
            for (const h of [on.harness, off.harness]) uploadLevels(h, t);
      if (f === 0) on.harness.load(pdl);
      else on.harness.update(pdl);
      bind(on.harness);
      const stats = JSON.parse(on.harness.execute()) as Record<string, number>;
      const partial = on.harness.read_target();
      off.harness.load(pdl);
      bind(off.harness);
      off.harness.execute();
      const full = off.harness.read_target();
      let diffBytes = 0;
      let firstDiff = "";
      for (let i = 0; i < Math.max(partial.length, full.length); i++)
        if (partial[i] !== full[i]) {
          if (diffBytes === 0) {
            const p = Math.floor(i / 4);
            firstDiff = `(${p % spec.items.width},${Math.floor(p / spec.items.width)}) partial ${partial.slice(p * 4, p * 4 + 4).join(",")} full ${full.slice(p * 4, p * 4 + 4).join(",")}`;
          }
          diffBytes++;
        }
      frames.push({
        damageMode: stats.damageMode,
        damageReason: stats.damageReason,
        damagePermille: stats.damagePermille,
        damageRegions: stats.damageRegions,
        diffBytes,
        firstDiff,
        probes: (spec.probes ?? []).map(({ x, y }) => {
          const i = (y * spec.items.width + x) * 4;
          return Array.from(partial.slice(i, i + 4));
        }),
      });
    }
    const gl = on.canvas.getContext("webgl2");
    const info = gl?.getExtension("WEBGL_debug_renderer_info");
    return {
      frames,
      defineErrors,
      keepsRegistered,
      glError: on.harness.gl_error() || off.harness.gl_error(),
      renderer:
        info && gl ? String(gl.getParameter(info.UNMASKED_RENDERER_WEBGL)) : "",
    };
  } finally {
    for (const x of [on, off]) {
      x.harness.free();
      x.canvas.remove();
    }
  }
}

/** Draws [`anisotropyCase`] and reads back the anisotropy of the samplers its draws bound. */
async function anisotropy(): Promise<AnisotropyResult> {
  const spec = anisotropyCase();
  const module = await rustModule();
  const canvas = document.createElement("canvas");
  canvas.width = spec.items.width;
  canvas.height = spec.items.height;
  document.body.append(canvas);
  const harness = module.CanvasItemsTestHarness.with_options(canvas, "", true);
  try {
    // The executor's own context: a second getContext returns it.
    const gl = canvas.getContext("webgl2");
    if (!gl) throw new Error("no context");
    const ext = gl.getExtension("EXT_texture_filter_anisotropic");
    const bound: WebGLSampler[] = [];
    const bind = gl.bindSampler.bind(gl);
    gl.bindSampler = (unit, sampler) => {
      if (unit === 0 && sampler) bound.push(sampler);
      bind(unit, sampler);
    };
    uploadTextures(harness, spec.items.textures);
    harness.load(encodePdl1(spec.items, 0));
    harness.execute();
    return {
      supported: ext !== null,
      limit: ext ? gl.getParameter(ext.MAX_TEXTURE_MAX_ANISOTROPY_EXT) : 1,
      values: ext
        ? bound.map((s) =>
            gl.getSamplerParameter(s, ext.TEXTURE_MAX_ANISOTROPY_EXT),
          )
        : [],
      glError: harness.gl_error(),
    };
  } finally {
    harness.free();
    canvas.remove();
  }
}

/** Draws [`surfaceLevelsCase`] before and after the levels of its texture arrive: the pixel at
 *  the middle of the root target each time. */
async function surfaceLevels(
  godot = false,
): Promise<{ before: number[]; after: number[]; glError: number }> {
  const spec = surfaceLevelsCase();
  const module = await rustModule();
  const canvas = document.createElement("canvas");
  canvas.width = spec.root.width;
  canvas.height = spec.root.height;
  document.body.append(canvas);
  const harness = module.CanvasItemsTestHarness.with_options(canvas, "", godot);
  try {
    for (const t of spec.surface.textures)
      harness.upload_texture(t.id, t.width, t.height, t.rgba);
    harness.alias_surface(spec.alias, 1);
    harness.load(encodePdl1(spec.root, 0));
    const surface = encodePdl1(spec.surface, 0);
    const middle = (): number[] => {
      const i = (4 * spec.root.width + 4) * 4;
      return Array.from(harness.read_target().slice(i, i + 4));
    };
    harness.execute_surface(1, surface);
    const before = middle();
    for (const t of spec.surface.textures) uploadLevels(harness, t);
    harness.execute_surface(1, surface);
    return { before, after: middle(), glError: harness.gl_error() };
  } finally {
    harness.free();
    canvas.remove();
  }
}

declare global {
  interface Window {
    __gswCanvasItemsPrograms: {
      feedback(): ReturnType<typeof feedback>;
      run(
        name: string,
        godot?: boolean,
        mode?: ProgramMode,
      ): Promise<ProgramCaseResult>;
      runDamage(
        name: string,
        godot?: boolean,
        keeps?: boolean,
      ): Promise<ProgramDamageResult>;
      anisotropy(): Promise<AnisotropyResult>;
      surfaceLevels(
        godot?: boolean,
      ): Promise<{ before: number[]; after: number[]; glError: number }>;
    };
  }
}

window.__gswCanvasItemsPrograms = {
  async feedback() {
    const canvas = document.createElement("canvas");
    const h = (await rustModule()).CanvasItemsTestHarness.with_options(
      canvas,
      "",
      false,
    );
    try {
      return await feedback(h, canvas);
    } finally {
      h.free();
    }
  },
  run,
  runDamage,
  anisotropy,
  surfaceLevels,
};

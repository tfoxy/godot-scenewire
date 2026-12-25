/**
 * The page half of the `world3d` pixel cases: runs a case's operations through the Rust
 * `canvas-items` executor and returns what each frame left in the target and the canvas.
 */

import { encodePdl1 } from "./canvas-items-cases";
import { list, type WorldCase } from "./canvas-items-world-cases";

export interface Shot {
  /** RGBA, rows top-down; both are empty when no frame has made a target. */
  target: number[];
  canvas: number[];
  error?: string;
  /** The frame's `ExecStats`. */
  stats?: Record<string, number>;
}

export interface WorldResult {
  shots: Shot[];
  size: { width: number; height: number };
  glError: number;
  renderer: string;
}

/** Returns what `draw` gave between the loss and its event, or its error. */
async function loseAndRestore(
  canvas: HTMLCanvasElement,
  draw: () => string,
): Promise<string> {
  const extension = canvas
    .getContext("webgl2")
    ?.getExtension("WEBGL_lose_context");
  if (!extension) throw new Error("WEBGL_lose_context unavailable");
  const next = (event: string) =>
    new Promise((resolve) =>
      canvas.addEventListener(event, resolve, { once: true }),
    );
  const lost = next("webglcontextlost");
  extension.loseContext();
  const drawn = new Promise<string>((done) => done(draw())).catch(String);
  await lost;
  // A later task: Chromium records the listener's preventDefault once dispatch finishes.
  await new Promise((resolve) => setTimeout(resolve, 0));
  const restored = next("webglcontextrestored");
  extension.restoreContext();
  await restored;
  return drawn;
}

/** A frame's execute and read-back run in one task, so the canvas still holds its pixels. */
async function run(spec: WorldCase): Promise<WorldResult> {
  const url = "/rust/canvas_items.js";
  const rust = await import(/* @vite-ignore */ url);
  await rust.default({ module_or_path: "/rust/canvas_items_bg.wasm" });
  if (!("execute_world" in rust.CanvasItemsTestHarness.prototype))
    throw new Error("the module has no world exports");
  const canvas = document.createElement("canvas");
  const harness = rust.CanvasItemsTestHarness.with_options(
    canvas,
    "",
    spec.godot,
  );
  const handles: number[] = [];
  const shots: Shot[] = [];
  let draw = () => "";
  for (const op of spec.ops) {
    if (op === "lose") {
      const error = await loseAndRestore(canvas, draw);
      shots.push({ target: [], canvas: [], error });
    } else if ("mesh" in op) {
      handles.push(harness.create_world_mesh(...op.mesh));
    } else if ("texture" in op) {
      const [side, rgba] = op.texture;
      handles.push(harness.create_world_texture(side, side, rgba));
    } else if ("free" in op) harness.free_world(handles[op.free]);
    else if ("damage" in op) harness.set_damage(op.damage);
    else {
      const items = encodePdl1(op.list ?? list(spec.format, op.square), 0);
      const shot: Shot = { target: [], canvas: [] };
      const { world, depth } = op;
      draw = () => {
        harness.load(items);
        if (depth) harness.set_depth(depth.tiles, depth.draws);
        return world
          ? harness.execute_world(
              world.camera,
              world.objects.flatMap((o) => o.values),
              world.objects.flatMap((o) => [
                handles[o.mesh],
                o.texture === undefined ? 0 : handles[o.texture],
                Number(o.cutout),
              ]),
            )
          : harness.execute();
      };
      // The executor draws without depth tables while their program links: at most 500 tries.
      for (let tries = 0; ; tries++) {
        try {
          shot.stats = JSON.parse(draw());
        } catch (error) {
          shot.error = String(error);
        }
        if (!depth || shot.stats?.depthTiles || tries === 500) break;
        await new Promise((resolve) => setTimeout(resolve, 10));
      }
      try {
        shot.target = Array.from(harness.read_target());
        shot.canvas = Array.from(harness.read_canvas());
      } catch (error) {
        // A refused first frame after a restore leaves no target, so nothing to read.
        if (shot.error === undefined) throw error;
      }
      shots.push(shot);
    }
  }
  const gl = canvas.getContext("webgl2");
  const info = gl?.getExtension("WEBGL_debug_renderer_info");
  const result = {
    shots,
    size: { width: canvas.width, height: canvas.height },
    glError: harness.gl_error(),
    renderer: String(gl?.getParameter(info?.UNMASKED_RENDERER_WEBGL ?? 0)),
  };
  harness.free();
  return result;
}

declare global {
  interface Window {
    __gswCanvasItemsWorld: { run(spec: WorldCase): Promise<WorldResult> };
  }
}

window.__gswCanvasItemsWorld = { run };

// @vitest-environment node
//
// THE RUST `canvas-items` EXECUTOR'S ITEM-SPACE PROGRAMS, ON A REAL GPU, AGAINST A HAND MODEL.
//
// Every case of `../src/canvas-items-program-cases` is Godot `canvas_item` shader code
// transpiled by the client's Godot shader helper (`transpileGodotItemShader`), compiled by the executor
// (`define_program`) and drawn through a `PDL1` list whose draws name bindings (`set_binding`),
// into Godot's non-transparent RGB10_A2 target. The TypeScript executor has no programs, so each
// expected pixel is the shader's arithmetic by hand, converted as the target and its readback
// convert; every pixel of each expectation's rect must match within its `maxDelta` (0 but for a
// product in the blend unit), alpha included (pixelmatch cannot see a wrong alpha convention). A program
// that does not compile must be refused at definition, and its draws skipped.
//
// LAUNCH as canvasItemsRustPixel.test.ts: `--headless=new --enable-gpu --use-angle=vulkan`, DISPLAY
// and WAYLAND_DISPLAY removed, never headed, never Xvfb. Opt in with GSW_CANVAS_ITEMS_PIXEL=1; the
// wasm is the same `canvas-items-test` build.
//
// Every case runs twice, in `executor-webgl.ts`'s y-down orientation and in Godot's
// (`ExecOptions::godot_orientation`, the GSW receiver's), against the same expectations.
//
// J1: every case also links in the background (`begin_program`, settled by `poll_programs` one
// animation frame later or by KHR_parallel_shader_compile): before the first poll every program is
// pending and its draws are skipped; once settled the target meets the same expectations. A few
// cases also lose the context while their links are pending: nothing settles while lost, the
// restore recompiles them, and the re-sent frame meets the same expectations.
//
// Damage: a program whose vertex stage keeps positions moves between frames. With partial redraws
// on, every frame after the first must plan a partial redraw bounded by the draws' geometry and
// leave the target byte-identical to a full redraw of the same frame; told nothing about the
// program, the same frames plan full redraws (their vertex stage's damage is the whole target).
//
// With GSW_CANVAS_ITEMS_WORLD3D=1 the module is built with `world3d` and the world pass's cases of
// `../src/canvas-items-world-cases` run too; without it they are skipped.
//
// Artifacts (never committed): `artifacts/canvas-items-pixel/program-<case>[-godot|-async|-loss].png`
// and `world-<case>.png`.

import { execFileSync } from "node:child_process";
import { mkdir, readFile, writeFile } from "node:fs/promises";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import { type Browser, chromium, type Page } from "@playwright/test";
import * as esbuild from "esbuild";
import { afterAll, beforeAll, describe, expect, it } from "vitest";
import sharp from "../../../../packages/browser-harness/src/sharp";
import {
  materialsModel,
  materialsScene,
  scoreMaterials,
} from "../../../scripts/lib/rigid3d-materials-model";
import { LIGHT_CASES, SIZE as LIGHT_SIZE, NORMAL } from "../light/cases";
import { quad } from "../src/canvas-items-cases";
import type { LightResult } from "../src/canvas-items-light-entry";
import {
  buildProgramCases,
  buildProgramDamageCases,
} from "../src/canvas-items-program-cases";
import type {
  ProgramCaseResult,
  ProgramDamageResult,
  ProgramMode,
} from "../src/canvas-items-program-entry";
import {
  HEIGHT,
  list,
  model,
  type Op,
  WIDTH,
  CASES as WORLD_CASES,
  type WorldCase,
} from "../src/canvas-items-world-cases";
import type { Shot, WorldResult } from "../src/canvas-items-world-entry";

const here = dirname(fileURLToPath(import.meta.url));
const ROOT = join(here, "..", "..", "..", "..");
const ARTIFACTS = join(ROOT, "artifacts", "canvas-items-pixel");
const WASM = join(ARTIFACTS, "wasm");
const BUILD = join(
  ROOT,
  "packages",
  "canvas-rs",
  "rust-prototype",
  "scripts",
  "build-canvas-items-test.sh",
);
const ENABLED = process.env.GSW_CANVAS_ITEMS_PIXEL === "1";
const WORLD3D = process.env.GSW_CANVAS_ITEMS_WORLD3D === "1";
const CASES = buildProgramCases();
const DAMAGE_CASES = buildProgramDamageCases();

let browser: Browser;
let page: Page;

// The second rigid3d scene's state 2 as world operations, its HUD as a 2D quad, drawn with its
// objects in the scene's order and then in the reverse one.
function materialsCase(): WorldCase {
  const scene = materialsScene("2");
  // Each panel's corners, clockwise from its top left as seen from the front.
  const corners = scene.panels.flatMap(({ left, right, z }) => [
    [left, 1.5, z],
    [right, 1.5, z],
    [right, -1.5, z],
    [left, -1.5, z],
  ]);
  const objects = scene.objects.map((object) => ({
    values: [
      ...[1, 0, 0, 0, 1, 0, 0, 0, 1],
      ...object.position,
      ...object.color.slice(0, 3).map((v) => v / 255),
    ],
    mesh: 0,
    texture: object.textured ? 1 : undefined,
    cutout: object.textured,
  }));
  const [r, g, b, a] = scene.hud.map((v) => v / 255);
  const color = [r, g, b, a] as const;
  const colors = [color, color, color, color] as const;
  const hud = {
    ...list("rgb10a2", true),
    width: 640,
    height: 360,
    meshes: [quad(308, 148, 24, 12, { colors })],
  };
  const camera = [1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 90, 0.1, 20];
  const frame = { square: true, list: hud, materials: true };
  const ops: Op[] = [
    {
      mesh: [
        corners.flat(),
        corners.flatMap(([x, y]) => [(x + 1.5) / 3, (1.5 - y) / 3]),
        scene.panels.flatMap((_, i) =>
          [0, 1, 2, 0, 2, 3].map((k) => i * 4 + k),
        ),
      ],
    },
    { texture: [4, scene.texture.flat(2)] },
    { ...frame, world: { camera, objects } },
    { ...frame, world: { camera, objects: [...objects].reverse() }, sameAs: 0 },
  ];
  return { name: "materials", format: "rgb10a2", godot: true, ops };
}

async function bundle(entry: string): Promise<string> {
  const result = await esbuild.build({
    entryPoints: [join(here, "..", "src", entry)],
    bundle: true,
    format: "esm",
    platform: "browser",
    target: ["chrome110"],
    conditions: ["development"],
    write: false,
    absWorkingDir: join(here, ".."),
    logLevel: "silent",
  });
  const file = result.outputFiles?.[0];
  if (!file)
    throw new Error("canvas-items programs: esbuild produced no output");
  return file.text;
}

describe.skipIf(!ENABLED)(
  "canvas-items item-space programs (G7s) against a hand model",
  () => {
    beforeAll(async () => {
      execFileSync(BUILD, { stdio: "inherit" });
      const glue = await readFile(join(WASM, "canvas_items.js"));
      const wasm = await readFile(join(WASM, "canvas_items_bg.wasm"));
      await mkdir(ARTIFACTS, { recursive: true });
      const code = await bundle("canvas-items-program-entry.ts");
      const env = { ...process.env };
      delete env.DISPLAY;
      delete env.WAYLAND_DISPLAY;
      browser = await chromium.launch({
        headless: false,
        args: [
          "--headless=new",
          "--enable-gpu",
          "--use-angle=vulkan",
          "--force-device-scale-factor=1",
          "--force-color-profile=srgb",
        ],
        env,
      });
      page = await browser.newPage({ viewport: { width: 400, height: 300 } });
      page.on("pageerror", (error) =>
        console.error(`programs page error: ${error.stack ?? error.message}`),
      );
      await page.route("**/*", (route) => {
        const url = new URL(route.request().url());
        if (url.pathname === "/rust/canvas_items.js")
          return route.fulfill({
            status: 200,
            contentType: "text/javascript",
            body: glue,
          });
        if (url.pathname === "/rust/canvas_items_bg.wasm")
          return route.fulfill({
            status: 200,
            contentType: "application/wasm",
            body: wasm,
          });
        return route.fulfill({
          status: 200,
          contentType: "text/html",
          body: "<!doctype html><html><body></body></html>",
        });
      });
      await page.goto("http://localhost/gsw-canvas-items-programs");
      await page.addScriptTag({ content: code, type: "module" });
      await page.waitForFunction(
        () => "__gswCanvasItemsPrograms" in window,
        undefined,
        { timeout: 15000 },
      );
      await page.addScriptTag({
        content: await bundle("canvas-items-light-entry.ts"),
        type: "module",
      });
      await page.waitForFunction(() => "__gswCanvasItemsLights" in window);
      if (WORLD3D)
        await page.addScriptTag({
          content: await bundle("canvas-items-world-entry.ts"),
          type: "module",
        });
    }, 600000);

    afterAll(async () => {
      await browser?.close();
    });

    it("particle feedback writes the instance buffer and survives growth and restore", async () => {
      const r = await page.evaluate(() =>
        window.__gswCanvasItemsPrograms.feedback(),
      );
      expect([r.error, r.restoreError]).toEqual([0, 0]);
      expect([r.afterUpload, r.afterStep]).toEqual([
        [2.5, Math.fround(1.00001)],
        [1, Math.fround(1.00001)],
      ]);
      expect(r.index).toEqual(r.one);
      expect(r.lifetime).toEqual(r.two);
      expect(r.grown).toEqual(r.two);
      const shifted = (x: number) =>
        r.two.map((v, i) => (i % 16 === 3 ? v + x : v));
      expect(r.pair).toEqual([...shifted(4), ...shifted(12)]);
      expect(r.moved).toEqual([...shifted(4), ...shifted(20)]);
      expect(r.reset).toEqual(r.one);
      expect(r.retained).toEqual([
        { first: 2.5, last: 2.5, held: 1, released: 0, current: 0 },
        { first: 2.5, last: 2.5, held: 1, released: 0, current: 0 },
      ]);
      expect([r.removed, r.duringLoss, r.lostPins]).toEqual([0, 0, 0]);
    }, 30000);

    async function check(
      name: string,
      orientation: string,
      mode: ProgramMode,
    ): Promise<ProgramCaseResult> {
      const spec = CASES.find((c) => c.name === name);
      if (!spec) throw new Error(name);
      const godot = orientation === "godot";
      const result: ProgramCaseResult = await page.evaluate(
        ([n, g, m]) => window.__gswCanvasItemsPrograms.run(n, g, m),
        [name, godot, mode] as const,
      );
      const suffix =
        (godot ? "-godot" : "") +
        (mode === "async"
          ? "-async"
          : mode === "async-loss"
            ? "-loss"
            : mode === "async-loss-poll"
              ? "-loss-poll"
              : "");
      await sharp(Buffer.from(Uint8Array.from(result.target)), {
        raw: { width: result.width, height: result.height, channels: 4 },
      })
        .png()
        .toFile(join(ARTIFACTS, `program-${name}${suffix}.png`));
      expect(result.renderer).toMatch(/ANGLE/);
      expect(result.renderer).not.toMatch(/swiftshader|llvmpipe/i);
      expect(result.glError, `${name}: gl.getError()`).toBe(0);
      expect(Object.keys(result.defineErrors).map(Number).sort()).toEqual(
        [...(spec.failing ?? [])].sort(),
      );
      for (const id of spec.failing ?? [])
        expect(result.defineErrors[id]).toMatch(/link failed|ERROR/);
      expect(result.stats.drawsSkipped).toBe(spec.skipped ?? 0);
      if (spec.slotCalls !== undefined)
        expect(result.stats.slotCalls, `${name}: four-slot calls`).toBe(
          spec.slotCalls,
        );
      const problems: string[] = [];
      for (const e of spec.expect) {
        const [x0, y0, w, h] = e.rect;
        let worst = 0;
        let at = "";
        for (let y = y0; y < y0 + h; y++)
          for (let x = x0; x < x0 + w; x++) {
            const i = (y * result.width + x) * 4;
            for (let c = 0; c < 4; c++) {
              const d = Math.abs(result.target[i + c] - e.rgba[c]);
              if (d > worst) {
                worst = d;
                at = `(${x},${y}) got ${result.target.slice(i, i + 4).join(",")} expected ${e.rgba.join(",")}`;
              }
            }
          }
        console.log(
          `canvas-items program ${name} (${orientation}, ${mode}): ${e.why}: max delta ${worst}${at ? ` ${at}` : ""}`,
        );
        if (worst > e.maxDelta)
          problems.push(`${e.why}: max delta ${worst} > ${e.maxDelta} ${at}`);
      }
      expect(problems).toEqual([]);
      return result;
    }

    // Every case also in Godot's orientation (`ExecOptions::godot_orientation`, as the GSW
    // receiver draws): the same expectations, read back in design rows.
    const LIGHT_OUT =
      process.env.GSW_CANVAS_LIGHT_OUT ?? join(ARTIFACTS, "light");
    const REFERENCE =
      process.env.GSW_CANVAS_LIGHT_REFERENCE ?? join(here, "..", "light");
    /** The angle-step scene has one axis-aligned item and one point light. Allow a
     * discrepancy only in a pixel whose footprint intersects an angle-band boundary. */
    function angleStepEdge(x: number, y: number): boolean {
      const spec = LIGHT_CASES.find((c) => c.name === "light-angle-steps");
      if (!spec) throw new Error("missing angle-step scene");
      const item = spec.items[0];
      const light = spec.lights[0];
      const [left, top, width, height] = item.rect;
      const [, , , , tx, ty] = item.transform;
      if (
        x + 0.5 < left + tx ||
        x + 0.5 >= left + tx + width ||
        y + 0.5 < top + ty ||
        y + 0.5 >= top + ty + height
      )
        return false;
      const nx = (NORMAL[0] / 255) * 2 - 1;
      const ny = 1 - (NORMAL[1] / 255) * 2;
      const nz = Math.sqrt(1 - nx * nx - ny * ny);
      const band = (px: number, py: number) => {
        const dx = light.position[0] - px;
        const dy = light.position[1] - py;
        const dot =
          (nx * dx + ny * dy + nz * light.height) /
          Math.hypot(dx, dy, light.height);
        return Math.floor(dot * 4);
      };
      const corners = [
        band(x, y),
        band(x + 1, y),
        band(x, y + 1),
        band(x + 1, y + 1),
        band(x + 0.5, y + 0.5),
      ];
      return Math.min(...corners) !== Math.max(...corners);
    }

    function compareLightPicture(
      name: string,
      actual: number[],
      reference: Buffer,
      step: boolean,
      shot: string,
    ) {
      let max = 0;
      let outside = 0;
      let offEdge = 0;
      let first = "";
      for (let i = 0; i < actual.length; i += 4) {
        let delta = 0;
        for (let c = 0; c < 4; c++)
          delta = Math.max(delta, Math.abs(actual[i + c] - reference[i + c]));
        max = Math.max(max, delta);
        if (delta > 2) {
          outside++;
          const x = (i / 4) % LIGHT_SIZE;
          const y = Math.floor(i / 4 / LIGHT_SIZE);
          if (step && !angleStepEdge(x, y)) offEdge++;
          if (!first)
            first = `(${(i / 4) % LIGHT_SIZE},${Math.floor(i / 4 / LIGHT_SIZE)}) got ${actual.slice(i, i + 4)} expected ${[...reference.subarray(i, i + 4)]}`;
        }
      }
      console.log(
        `${name}: max channel delta ${max}/255; ${outside}/${LIGHT_SIZE ** 2} pixels >2; ${shot}`,
      );
      expect(offEdge, `${name}: errors away from angle-step edges`).toBe(0);
      expect(outside, `${name}: ${first}`).toBeLessThanOrEqual(
        step ? Math.floor(LIGHT_SIZE ** 2 * 0.005) : 0,
      );
    }

    it("rejects angle-step errors away from the step boundaries", async () => {
      const reference = await sharp(join(REFERENCE, "light-angle-steps.png"))
        .ensureAlpha()
        .raw()
        .toBuffer();
      const onEdge = Array.from({ length: LIGHT_SIZE ** 2 }, (_, i) => i).find(
        (i) => angleStepEdge(i % LIGHT_SIZE, Math.floor(i / LIGHT_SIZE)),
      );
      expect(onEdge).toBeDefined();
      const edge = [...reference];
      edge[onEdge! * 4] ^= 255;
      expect(() =>
        compareLightPicture(
          "light-angle-steps",
          edge,
          reference,
          true,
          "on-edge mutation",
        ),
      ).not.toThrow();
      const corrupted = [...reference];
      for (let i = 0; i < 81; i++) corrupted[i * 4] = 255;
      expect(() =>
        compareLightPicture(
          "light-angle-steps",
          corrupted,
          reference,
          true,
          "off-edge mutation",
        ),
      ).toThrow();
    });

    async function lightPicture(name: string, actual: number[], step = false) {
      await mkdir(LIGHT_OUT, { recursive: true });
      const shot = join(LIGHT_OUT, `${name}.png`);
      await sharp(Buffer.from(actual), {
        raw: { width: LIGHT_SIZE, height: LIGHT_SIZE, channels: 4 },
      })
        .png()
        .toFile(shot);
      const reference = await sharp(join(REFERENCE, `${name}.png`))
        .ensureAlpha()
        .raw()
        .toBuffer();
      expect(reference.length).toBe(actual.length);
      compareLightPicture(name, actual, reference, step, shot);
      const unlit = await sharp(join(REFERENCE, `${name}-unlit.png`))
        .ensureAlpha()
        .raw()
        .toBuffer();
      expect(
        Buffer.from(actual).equals(unlit),
        `${name}: matches the unlit Godot picture`,
      ).toBe(false);
    }

    it("retains the never-lit executor's draw-texture unit sequence", async () => {
      const result = await page.evaluate(() =>
        window.__gswCanvasItemsLights.reviewCase("never-lit", 0),
      );
      await mkdir(LIGHT_OUT, { recursive: true });
      await writeFile(
        join(LIGHT_OUT, "unlit-sequence.json"),
        JSON.stringify(result.trace, null, 2),
      );
      expect(result.glError).toBe(0);
      // The original never-lit path, including its redundant-call checks.
      expect(result.trace?.map(({ units }) => units)).toEqual([
        [0, 2, 1],
        [],
        [0, 1],
      ]);
      expect(
        result.trace?.map(({ stats }) => [
          stats.glCalls,
          stats.usePrograms,
          stats.textureUploads,
          stats.textureUploadBytes,
          stats.uploadCalls,
          stats.itemBytes,
          stats.vertexBytes,
          stats.indexBytes,
        ]),
      ).toEqual([
        [40, 1, 1, 4, 3, 48, 144, 24],
        [5, 0, 0, 0, 0, 0, 0, 0],
        [13, 0, 1, 4, 3, 48, 144, 24],
      ]);
      expect(result.trace?.map((frame) => frame.pixel)).toEqual([
        [100, 80, 60, 255],
        [100, 80, 60, 255],
        [40, 170, 80, 255],
      ]);
    });

    it("replaces a shared draw/light texture after a light-only upload with batching off", async () => {
      const result = await page.evaluate(() =>
        window.__gswCanvasItemsLights.reviewCase(
          "replacement-after-light-patch",
          0,
        ),
      );
      expect(result.glError).toBe(0);
      expect(result.before).toEqual([127, 98, 70, 255]);
      expect(result.after).toEqual([44, 249, 98, 255]);
    });

    it("refreshes a viewport light and treats self-feedback as transparent", async () => {
      const result = await page.evaluate(() =>
        window.__gswCanvasItemsLights.reviewCase("viewport-light", 0),
      );
      expect(result.glError).toBe(0);
      expect(result.omitted).toEqual([]);
      expect(result.first).toEqual([102, 0, 0, 255]);
      expect(result.second).toEqual([0, 102, 0, 255]);
      expect(result.resized).toEqual([0, 0, 102, 255]);
      expect(result.ownOmitted).toEqual([]);
      expect(result.own).toEqual([0, 0, 0, 255]);
    });

    it("reports a parked surface's omitted lights under its id", async () => {
      const result = await page.evaluate(() =>
        window.__gswCanvasItemsLights.reviewCase("child-light-omissions", 0),
      );
      expect(result.glError).toBe(0);
      expect(result.rootOmitted).toEqual([]);
      expect(result.unknownOmitted).toEqual([]);
      expect(result.childOmitted).toEqual([[0, 10]]);
    });

    it("clears light omissions when a list without lighting rows loses its lights", async () => {
      const result = await page.evaluate(() =>
        window.__gswCanvasItemsLights.reviewCase("empty-light-omissions", 0),
      );
      expect(result.glError).toBe(0);
      expect(result.omittedBefore).toEqual([[0, 10]]);
      expect(result.omittedAfter).toEqual([]);
    });

    it("removes the last light while retaining an unlit draw row", async () => {
      const result = await page.evaluate(() =>
        window.__gswCanvasItemsLights.reviewCase("remove-last-light", 0),
      );
      expect(result.glError).toBe(0);
      expect(result.errors).toEqual({});
      expect(result.removeError).toBeUndefined();
      expect(result.unlit).toEqual([100, 80, 60, 255]);
      expect(result.lit).not.toEqual(result.unlit);
      expect(result.invalidError).toContain(
        "draw lighting rows do not match draws or items",
      );
    });

    it.each([
      0, 1,
    ])("draws a ready lit program before its fallback (batching %i)", async (batching) => {
      const result = await page.evaluate(
        (mask) =>
          window.__gswCanvasItemsLights.reviewCase("lit-before-fallback", mask),
        batching,
      );
      expect(result.glError).toBe(0);
      expect(result.errors).toEqual({});
      expect(result.pending).toBe(true);
      expect(result.firstStats?.slotFallbacks).toBe(0);
      expect(result.secondStats?.slotFallbacks).toBe(0);
      expect(result.first).toEqual([
        [255, 0, 0, 255],
        [0, 0, 0, 255],
      ]);
      expect(result.second).toEqual([
        [255, 0, 0, 255],
        [0, 0, 255, 255],
      ]);
    });

    it.each([
      0, 1,
    ])("admits only the selected program's samplers (batching %i)", async (batching) => {
      const result = await page.evaluate(
        (mask) =>
          window.__gswCanvasItemsLights.reviewCase("fallback-samplers", mask),
        batching,
      );
      expect(result.glError).toBe(0);
      expect(result.pending).toBe(true);
      expect(result.linkedErrors).toEqual({});
      expect(result.refusedErrors?.[10]).toBeTruthy();
      expect(result.pendingStats?.slotFallbacks).toBe(0);
      expect(result.refusedStats?.slotFallbacks).toBe(0);
      expect.soft(result.pendingFallback).toEqual([143, 59, 217, 255]);
      expect.soft(result.refusedFallback).toEqual([143, 59, 217, 255]);
      expect(result.readyMissing).toEqual([0, 0, 0, 255]);
      expect(result.activeMissing).toEqual([0, 0, 0, 255]);
      expect(result.readyStats?.drawsSkipped).toBe(1);
      expect(result.missingStats?.drawsSkipped).toBe(1);
    });

    it("uses a linked unshaded variant whose fragment reads the normal", async () => {
      const result = await page.evaluate(() =>
        window.__gswCanvasItemsLights.reviewCase("unshaded-normal", 0),
      );
      expect(result.glError).toBe(0);
      expect(result.errors).toEqual({});
      expect(result.first?.[0]).toEqual([127, 127, 181, 255]);
      expect(result.first?.[1]).toEqual([0, 0, 255, 255]);
    });

    it("lit program sampler unit limit", async () => {
      const result = await page.evaluate(() =>
        window.__gswCanvasItemsLights.unitLimit(),
      );
      expect(result.glError).toBe(0);
      expect(result.unlit10).toBe(true);
      expect(result.unlit11).toBe(true);
      expect(result.lit10).toBe(true);
      expect(result.lit11).toBe(false);
      expect(result.fallbackMatches).toBe(true);
      expect(result.lit10Draws).toBe(true);
      expect(result.fallbackDraws).toBe(true);
      expect(result.errors[111]).toMatch(/sampler \w+: more than 13/);
    });

    it.each(LIGHT_CASES)("point light $name", async (spec) => {
      const result: LightResult = await page.evaluate(
        ([name, loss]) => window.__gswCanvasItemsLights.run(name, true, loss),
        [spec.name, spec.replacement === true] as const,
      );
      expect(result.errors).toEqual({});
      expect(result.restoreErrors).toEqual({});
      expect(result.glError).toBe(0);
      expect(result.omitted).toEqual([]);
      expect(result.target).not.toEqual(result.unlit);
      expect(result.steady.itemBytes).toBe(0);
      if (spec.name === "two-item-lists") {
        expect(result.stats.drawCalls).toBe(1);
        expect(result.merged).toBe(1);
        expect(result.changedLight?.itemBytes).toBe(5 * 16);
        expect(result.changedList?.itemBytes).toBe(7 * 16);
      }
      if (spec.replacement) {
        expect(result.replaced).not.toEqual(result.target);
        expect(result.replacementStats?.itemBytes).toBe(0);
        expect(result.restored).toEqual(result.replaced);
      }
      await lightPicture(
        spec.name,
        result.replaced ?? result.target,
        spec.step,
      );
    }, 60000);

    it.each(
      CASES.flatMap((c) => [
        [c.name, "y-down"],
        [c.name, "godot"],
      ]),
    )(
      "%s (%s): every expected pixel within its delta",
      async (name, orientation) => {
        await check(name, orientation, "sync");
      },
      120000,
    );

    it.each(
      CASES.map((c) => [c.name]),
    )("%s (background link): pending and skipped before the first poll, then the same pixels", async (name) => {
      const spec = CASES.find((c) => c.name === name);
      if (!spec) throw new Error(name);
      const result = await check(name, "godot", "async");
      const ids = spec.programs.map((p) => p.id).sort();
      expect(result.linking?.pendingBeforePoll.slice().sort()).toEqual(ids);
      expect(result.linking?.skippedBeforePoll).toBeGreaterThanOrEqual(
        spec.skipped ?? 0,
      );
      console.log(
        `canvas-items program ${name} (background link): ${JSON.stringify(result.linking)} skipped once settled ${result.stats.drawsSkipped}`,
      );
      if (ids.length > 0) {
        expect(result.linking?.polls).toBeGreaterThanOrEqual(1);
        // Some draw names a program: before the poll, more draws were skipped than after.
        if (spec.bindings.length > 0)
          expect(result.linking?.skippedBeforePoll).toBeGreaterThan(
            spec.skipped ?? 0,
          );
      }
    }, 120000);

    // A context lost while links are pending: the case with a failing program among them too.
    it.each(
      CASES.filter((c, i) => i < 3 || (c.failing?.length ?? 0) > 0).map((c) => [
        c.name,
      ]),
    )("%s (background link, context lost while pending): settles after the restore", async (name) => {
      const result = await check(name, "godot", "async-loss");
      expect(result.linking?.settledWhileLost).toBe(0);
      expect(result.linking?.stateWhileLost).toBe("lost");
    }, 120000);

    // A poll in the task that loses the context, before its event: the status reads fail on the
    // dead context. The links stay pending, the restore recompiles them, and each is reported
    // exactly once and drawn.
    it.each(
      CASES.filter((c) => c.programs.length > 0).map((c) => [c.name]),
    )("%s (background link, polled as the context is lost): reported once after the restore", async (name) => {
      const spec = CASES.find((c) => c.name === name);
      if (!spec) throw new Error(name);
      const result = await check(name, "godot", "async-loss-poll");
      expect(result.linking?.settledWhileLost).toBe(0);
      expect(result.linking?.stateWhileLost).toBe("lost");
      const once = Object.fromEntries(spec.programs.map((p) => [p.id, 1]));
      expect(result.linking?.reports).toEqual(once);
    }, 120000);

    async function damage(
      name: string,
      orientation: string,
      keeps: boolean,
    ): Promise<ProgramDamageResult> {
      const result: ProgramDamageResult = await page.evaluate(
        ([n, g, k]) => window.__gswCanvasItemsPrograms.runDamage(n, g, k),
        [name, orientation === "godot", keeps] as const,
      );
      expect(result.renderer).toMatch(/ANGLE/);
      expect(result.renderer).not.toMatch(/swiftshader|llvmpipe/i);
      expect(result.glError, `${name}: gl.getError()`).toBe(0);
      expect(result.defineErrors).toEqual({});
      result.frames.forEach((f, i) => {
        console.log(
          `canvas-items program damage ${name} (${orientation}, keeps ${keeps}) frame ${i}: mode ${f.damageMode} reason ${f.damageReason} permille ${f.damagePermille} regions ${f.damageRegions} diff bytes ${f.diffBytes} ${f.firstDiff}`,
        );
      });
      // Every frame, partial or full, matches the full redraw byte for byte.
      expect(result.frames.map((f) => [f.diffBytes, f.firstDiff])).toEqual(
        result.frames.map(() => [0, ""]),
      );
      // The first frame is always full (FullReason::First).
      expect(result.frames[0].damageMode).toBe(1);
      const probes = DAMAGE_CASES.find((c) => c.name === name)?.probes ?? [];
      expect(result.frames.map((f) => f.probes)).toEqual(
        result.frames.map((_, i) => probes.map((p) => [...p.rgba[i]])),
      );
      return result;
    }

    it.each(
      DAMAGE_CASES.flatMap((c) => [
        [c.name, "y-down"],
        [c.name, "godot"],
      ]),
    )(
      "%s (%s, damage on): every moved frame plans partial and equals the full redraw",
      async (name, orientation) => {
        const result = await damage(name, orientation, true);
        expect(result.keepsRegistered.every(Boolean)).toBe(true);
        const moved = result.frames.slice(1);
        expect(moved.map((f) => f.damageMode)).toEqual(moved.map(() => 2));
        const bound =
          DAMAGE_CASES.find((c) => c.name === name)?.maxPermille ?? 500;
        for (const f of moved) expect(f.damagePermille).toBeLessThan(bound);
      },
      120000,
    );

    it("an anisotropic mipmap filter: the smaller of the wanted value and the device's limit", async ({
      skip,
    }) => {
      const result = await page.evaluate(() =>
        window.__gswCanvasItemsPrograms.anisotropy(),
      );
      skip(
        !result.supported,
        "no EXT_texture_filter_anisotropic on this device",
      );
      console.log(
        `canvas-items anisotropy: limit ${result.limit}, set ${result.values.join(", ")}`,
      );
      expect(result.glError).toBe(0);
      expect(result.values).toEqual([
        Math.min(4, result.limit),
        Math.min(16, result.limit),
        1,
      ]);
    }, 120000);

    it.each([
      ["y-down"],
      ["godot"],
    ])("levels that arrive (%s) reach a surface that samples a root texture", async (orientation) => {
      const result = await page.evaluate(
        (godot) => window.__gswCanvasItemsPrograms.surfaceLevels(godot),
        orientation === "godot",
      );
      expect(result.glError).toBe(0);
      expect([result.before, result.after]).toEqual([
        [255, 0, 0, 255],
        [0, 255, 0, 255],
      ]);
    }, 120000);

    it.each(
      DAMAGE_CASES.filter((c) => c.keeps.length > 0).map((c) => [c.name]),
    )("%s (damage on, vertex stage not proved to keep positions): every moved frame plans full by area", async (name) => {
      const result = await damage(name, "godot", false);
      const moved = result.frames.slice(1);
      // Damage mode 1 (Full), reason 6 (FullReason::Area): the scissor bound is the target.
      expect(moved.map((f) => [f.damageMode, f.damageReason])).toEqual(
        moved.map(() => [1, 6]),
      );
    }, 120000);

    describe.skipIf(!WORLD3D)("world3d pass", () => {
      let ran = 0;
      afterAll(() => expect(ran, "world cases that ran").toBeGreaterThan(0));

      it.each([...WORLD_CASES, materialsCase()])("$name", async (spec) => {
        ran++;
        const result: WorldResult = await page.evaluate(
          (value) => window.__gswCanvasItemsWorld.run(value),
          spec,
        );
        expect(result.renderer).toMatch(/ANGLE/);
        expect(result.renderer).not.toMatch(/swiftshader|llvmpipe/i);
        expect(result.glError, "gl.getError()").toBe(0);
        const shots = [...result.shots];
        let last = result.shots[0];
        let drawn = last;
        for (const [step, op] of spec.ops.entries()) {
          if (op === "lose") {
            // The frame drawn between the loss and its event.
            expect(shots.shift()?.error).toContain("WebGL2 context lost");
            // A restored context has no target yet.
            last = { target: [], canvas: [] };
          }
          if (op === "lose" || !("square" in op)) continue;
          const shot = shots.shift() ?? expect.fail(`no shot, op ${step}`);
          if (op.refused !== undefined) {
            expect(String(shot.error), `op ${step}`).toContain(op.refused);
            expect(same(shot, last), `op ${step}: changed`).toBe(true);
            continue;
          }
          expect(shot.error, `op ${step}`).toBeUndefined();
          if (op.full)
            expect(shot.stats).toMatchObject({
              damageMode: 1,
              damageReason: 105,
            });
          if (op.depth)
            for (const key of ["depthTiles", "depthTested"])
              expect(shot.stats?.[key], key).toBeGreaterThan(0);
          if (op.sameAs !== undefined)
            expect(same(shot, result.shots[op.sameAs])).toBe(true);
          if (op.materials) {
            const data = Uint8Array.from(shot.canvas);
            const picture = { ...result.size, data, sha256: "" };
            const score = scoreMaterials(picture, materialsModel("2"));
            expect(score.verdict, `op ${step}: ${score.reason}`).toBe("pass");
          } else if (!op.list)
            for (const pixels of [shot.target, shot.canvas])
              compare(pixels, (x, y) => model(op, x, y), `op ${step}`);
          last = shot;
          if (op.world) drawn = shot;
        }
        await sharp(Buffer.from(drawn.canvas), {
          raw: { ...result.size, channels: 4 },
        })
          .png()
          .toFile(join(ARTIFACTS, `world-${spec.name}.png`));
      }, 120000);

      const same = (a: Shot, b: Shot) =>
        Buffer.from(a.target).equals(Buffer.from(b.target)) &&
        Buffer.from(a.canvas).equals(Buffer.from(b.canvas));

      // Every pixel whose neighbours the model colours alike, so no edge is judged.
      function compare(
        pixels: number[],
        want: (x: number, y: number) => readonly number[],
        at: string,
      ): void {
        const colors = new Map<string, number>();
        let worst = 0;
        for (let y = 0; y < HEIGHT; y++)
          for (let x = 0; x < WIDTH; x++) {
            const color = want(x + 0.5, y + 0.5);
            const edge = [-1, 0, 1].some((dy) =>
              [-1, 0, 1].some(
                (dx) => `${want(x + 0.5 + dx, y + 0.5 + dy)}` !== `${color}`,
              ),
            );
            if (edge) continue;
            colors.set(`${color}`, (colors.get(`${color}`) ?? 0) + 1);
            [...color, 255].forEach((value, c) => {
              const d = Math.abs(pixels[(y * WIDTH + x) * 4 + c] - value);
              worst = Math.max(worst, d);
            });
          }
        expect(worst, `${at}: largest channel difference`).toBeLessThanOrEqual(
          1,
        );
        // Each colour of the model has an area that was judged.
        for (const count of colors.values()) expect(count).toBeGreaterThan(50);
      }
    });
  },
);

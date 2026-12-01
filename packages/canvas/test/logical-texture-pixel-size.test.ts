// @vitest-environment node
import { readFile } from "node:fs/promises";
import { resolve } from "node:path";
import { transpileGodotItemShader } from "@godot-scene-web/effects/shaders";
import { chromium } from "@playwright/test";
import { describe, expect, it } from "vitest";
import {
  encodePdl1,
  type ItemsCase,
} from "../../test-harness/src/canvas-pixel/canvas-items-cases";

// Uses the canvas-items test wasm built by the repository's canvas pixel runner.
describe.skipIf(process.env.GSW_CANVAS_ITEMS_PIXEL !== "1")(
  "logical TEXTURE_PIXEL_SIZE on WebGL2",
  () => {
    it("tracks logical images, white and resized surface aliases in both shader stages", async () => {
      const dir = resolve("artifacts/canvas-items-pixel/wasm");
      const [glue, wasm] = await Promise.all([
        readFile(resolve(dir, "canvas_items.js")),
        readFile(resolve(dir, "canvas_items_bg.wasm")),
      ]);
      const env = { ...process.env };
      delete env.DISPLAY;
      delete env.WAYLAND_DISPLAY;
      const browser = await chromium.launch({
        headless: true,
        env,
        args: ["--headless=new", "--enable-gpu", "--use-angle=vulkan"],
      });
      try {
        const page = await browser.newPage();
        await page.route("**/*", (route) => {
          const name = new URL(route.request().url()).pathname;
          return route.fulfill(
            name.endsWith(".js")
              ? { contentType: "text/javascript", body: glue }
              : name.endsWith(".wasm")
                ? { contentType: "application/wasm", body: wasm }
                : {
                    contentType: "text/html",
                    body: "<canvas width='4' height='4'></canvas>",
                  },
          );
        });
        await page.goto("http://localhost/logical-texel-size");
        await page.addScriptTag({
          type: "module",
          content: `import init, { CanvasItemsTestHarness } from "/canvas_items.js";
await init({ module_or_path: "/canvas_items_bg.wasm" });
window.CanvasItemsTestHarness = CanvasItemsTestHarness;`,
        });
        await page.waitForFunction(() => "CanvasItemsTestHarness" in window);
        const spec = (texture: number): ItemsCase => ({
          name: "logical-texel-size",
          width: 4,
          height: 4,
          format: "rgba8",
          clear: [0, 0, 0, 0],
          textures: [],
          frames: [[{ xform: [1, 0, 0, 1, 0, 0], modulate: [1, 1, 1, 1] }]],
          meshes: [
            {
              item: 0,
              texture,
              filter: "nearest",
              wrap: "clamp",
              blend: "disabled",
              program: 1,
              vertices: [
                [0, 0],
                [4, 0],
                [4, 4],
                [0, 4],
              ].map(([x, y]) => ({
                pos: [x, y],
                uv: [0, 0],
                color: [1, 1, 1, 1],
              })),
              indices: [0, 1, 2, 0, 2, 3],
            },
          ],
        });
        const shader = transpileGodotItemShader(
          `shader_type canvas_item;
varying vec2 px;
void vertex() { px = TEXTURE_PIXEL_SIZE; }
void fragment() { COLOR = vec4(px.x, TEXTURE_PIXEL_SIZE.y, 0.0, 1.0); }`,
          { texturePixelSizeUniform: true },
        );
        const result = await page.evaluate(
          async ({ lists, shader }) => {
            // The generated wasm test API is deliberately absent from the published package types.
            const { CanvasItemsTestHarness } = window as unknown as {
              CanvasItemsTestHarness: new (
                canvas: HTMLCanvasElement | null,
                options: string,
              ) => {
                define_program_vertex(
                  id: number,
                  glsl: string,
                  vertexGlsl: string | undefined,
                ): void;
                set_binding(id: number, binding: string): void;
                load(bytes: Uint8Array): void;
                upload_texture(
                  id: number,
                  width: number,
                  height: number,
                  bytes: Uint8Array,
                ): void;
                set_texture_size(
                  id: number,
                  width: number,
                  height: number,
                ): void;
                alias_surface(texture: number, surface: number): void;
                execute_surface(surface: number, pdl: Uint8Array): string;
                execute(): string;
                read_target(): Uint8Array;
                read_surface(surface: number): Uint8Array;
                free(): void;
              };
            };
            const h = new CanvasItemsTestHarness(
              document.querySelector("canvas"),
              "",
            );
            const outputs: number[][] = [];
            const selfSampled: number[][] = [];
            try {
              h.define_program_vertex(1, shader.glsl, shader.vertexGlsl);
              const bind = () =>
                h.set_binding(
                  0,
                  JSON.stringify({
                    program: 1,
                    post_modulate: [1, 1, 1, 1],
                    uniforms: [],
                    samplers: [],
                  }),
                );
              h.load(new Uint8Array(lists[0]));
              h.upload_texture(7, 4, 2, new Uint8Array(32).fill(255));
              h.set_texture_size(7, 16, 8);
              bind();
              h.execute();
              outputs.push(Array.from(h.read_target()));
              h.set_texture_size(7, 32, 16);
              const update = JSON.parse(h.execute());
              outputs.push(Array.from(h.read_target()));
              h.load(new Uint8Array(lists[1]));
              bind();
              h.execute();
              outputs.push(Array.from(h.read_target()));
              h.load(new Uint8Array(lists[2]));
              bind();
              h.alias_surface(100, 5);
              h.execute_surface(5, new Uint8Array(lists[3]));
              selfSampled.push(Array.from(h.read_surface(5).slice(0, 4)));
              outputs.push(Array.from(h.read_target()));
              // Resize only the surface target, retaining the alias and its shader binding.
              h.execute_surface(5, new Uint8Array(lists[4]));
              selfSampled.push(Array.from(h.read_surface(5).slice(0, 4)));
              outputs.push(Array.from(h.read_target()));
              return { outputs, selfSampled, uploads: update.textureUploads };
            } finally {
              h.free();
            }
          },
          {
            lists: [
              Array.from(encodePdl1(spec(7), 0)),
              Array.from(encodePdl1(spec(0), 0)),
              Array.from(encodePdl1(spec(100), 0)),
              ...[
                [32, 16],
                [64, 32],
              ].map(([width, height]) =>
                Array.from(encodePdl1({ ...spec(100), width, height }, 0)),
              ),
            ],
            shader,
          },
        );
        for (const [i, pixel] of [
          [16, 32, 0, 255],
          [8, 16, 0, 255],
          [255, 255, 0, 255],
          [8, 16, 0, 255],
          [4, 8, 0, 255],
        ].entries()) {
          expect(result.outputs[i]).toEqual(
            Array.from({ length: 16 }, () => pixel).flat(),
          );
        }
        // Each surface draws through its own alias: texel size must resolve the active
        // target, even though sampling that target still uses the transparent fallback.
        expect(result.selfSampled).toEqual([
          [8, 16, 0, 255],
          [4, 8, 0, 255],
        ]);
        expect(result.uploads).toBe(0);
      } finally {
        await browser.close();
      }
    }, 60000);
  },
);

// The browser's pictures of one viewer's recording: the frozen emitters, the same again after a
// lost WebGL context (early), and the live restart (early). The control viewer compiles the
// early recording with one constant of floats.gdshader changed.
import assert from "node:assert/strict";
import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import type { Page } from "@playwright/test";
import { replayViewer, settled } from "../repeated-layers/browser";

export async function programViewer(
  page: Page,
  url: string,
  host: string,
  viewer: string,
  out: string,
) {
  const log = readFileSync(join(host, "stdout.log"), "utf8");
  const match = log.match(/particle-programs restart frame=(\d+)/);
  assert.ok(match, "the host did not restart");
  // The host changes nothing for 30 frames before the restart, so the boundary has slack.
  const restart = Number(match[1]) - 15;
  const control = viewer === "control";
  if (control)
    await page.addInitScript(() => {
      const state = window as Window & { __altered?: number };
      const source = WebGL2RenderingContext.prototype.shaderSource;
      WebGL2RenderingContext.prototype.shaderSource = function (shader, text) {
        if (text.includes("0.3125"))
          state.__altered = (state.__altered ?? 0) + 1;
        source.call(this, shader, text.replaceAll("0.3125", "0.4375"));
      };
    });
  const send = await replayViewer(
    page,
    url,
    join(host, control ? "early" : viewer),
  );
  return async () => {
    const shot = async (name: string) =>
      writeFileSync(join(out, `${name}.png`), await settled(page, 3));
    let restarted = false;
    await send(async (meta) => {
      if (meta.type === "transaction" && !restarted && meta.frame >= restart) {
        restarted = true;
        await shot("step-01");
        if (viewer === "early") {
          await loseContext(page);
          await shot("lost");
        }
      }
      if (meta.type === "end" && viewer === "early") await shot("step-02");
    });
    assert.ok(restarted, "no transaction at the restart");
    if (control)
      assert.ok(
        await page.evaluate(
          () => (window as Window & { __altered?: number }).__altered,
        ),
        "the control changed no shader",
      );
  };
}

async function loseContext(page: Page) {
  const restored = await page.evaluate(
    () =>
      new Promise<boolean>((resolve) => {
        const gl = document.querySelector("canvas")!.getContext("webgl2")!;
        const loss = gl.getExtension("WEBGL_lose_context")!;
        const canvas = gl.canvas as HTMLCanvasElement;
        const timer = setTimeout(() => resolve(false), 5000);
        canvas.addEventListener(
          "webglcontextlost",
          () => setTimeout(() => loss.restoreContext(), 100),
          { once: true },
        );
        canvas.addEventListener(
          "webglcontextrestored",
          () => {
            clearTimeout(timer);
            resolve(true);
          },
          { once: true },
        );
        loss.loseContext();
      }),
  );
  assert.ok(restored, "the WebGL context did not come back");
}

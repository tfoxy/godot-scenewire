import assert from "node:assert/strict";
import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { build } from "esbuild";
import { launchHarnessBrowser } from "../lib/browser-harness.ts";

const programs = await build({
  entryPoints: ["packages/render-stream-client/src/programs.ts"],
  bundle: true,
  format: "esm",
  write: false,
  conditions: ["development"],
});
const [out, renderer, wasm] = process.argv.slice(2);
const { browser } = await launchHarnessBrowser(
  renderer === "swiftshader"
    ? {
        args: [
          "--headless=new",
          "--enable-gpu",
          "--use-angle=swiftshader",
          "--enable-unsafe-swiftshader",
        ],
      }
    : {},
);
try {
  const page = await browser.newPage();
  page.on("console", (msg) => console.log(msg.text()));
  await page.route("**/*", (route) => {
    const name = new URL(route.request().url()).pathname.slice(1);
    if (!name)
      return route.fulfill({
        contentType: "text/html",
        body: "<!doctype html>",
      });
    if (name === "programs.js")
      return route.fulfill({
        body: programs.outputFiles[0].text,
        contentType: "text/javascript",
      });
    if (name === "rs_gsw_wasm.js" || name === "rs_gsw_wasm_bg.wasm") {
      return route.fulfill({
        path: join(wasm, name),
        contentType: name.endsWith(".js")
          ? "text/javascript"
          : "application/wasm",
      });
    }
    if (/^[a-z]+\.rs24$/.test(name))
      return route.fulfill({ path: join(out, name) });
    return route.abort();
  });
  await page.goto("http://localhost/");
  const cases = JSON.parse(readFileSync(join(out, "cases.json"), "utf8"));
  for (const { name } of cases) {
    const frames = await page.evaluate(async (key) => {
      const mod = await import("/rs_gsw_wasm.js");
      const { memory } = await mod.default();
      const canvas = document.createElement("canvas");
      canvas.width = canvas.height = 256;
      const g = new mod.GswRs(
        canvas,
        JSON.stringify({ digest: "inline", format: "rgba8", groupSink: true }),
      );
      const check = (code) => {
        if (code < 0) throw new Error(`${key} ${g.error()}`);
        return code;
      };
      const bytes = new Uint8Array(
        await (await fetch(`/${key}.rs24`)).arrayBuffer(),
      );
      const ptr = g.alloc_recording(bytes.length);
      new Uint8Array(memory.buffer, ptr, bytes.length).set(bytes);
      const n = check(g.load(bytes.length));
      check(g.reset());
      check(g.start());
      const shots = [];
      for (let i = 1; i < n; i++) {
        const result = check(g.accept(i));
        if (result === 3) throw new Error("missing inline payload");
        if (result !== 0) continue;
        const { resolvePrograms } = await import("/programs.js");
        const programs = await resolvePrograms(g, memory, null);
        if (programs.refused) throw new Error("shader refused");
        check(g.apply());
        check(g.draw());
        const address = g.shot();
        if (!address || g.target_width() !== 256 || g.target_height() !== 256)
          throw new Error(`invalid shot ${g.error()}`);
        const pixels = new Uint8Array(memory.buffer, address, 256 * 256 * 4);
        let str = "";
        for (let k = 0; k < pixels.length; k += 8192)
          str += String.fromCharCode(...pixels.subarray(k, k + 8192));
        shots.push(btoa(str));
      }
      g.free();
      return shots;
    }, name);
    assert.equal(frames.length, 3);
    assert(
      frames[0] === frames[1],
      `rest pose changed unskinned pixels for ${name}`,
    );
    writeFileSync(
      join(out, `${name}-rest.rgba`),
      Buffer.from(frames[0], "base64"),
    );
    writeFileSync(
      join(out, `${name}-posed.rgba`),
      Buffer.from(frames[2], "base64"),
    );
  }
} finally {
  await browser.close();
}

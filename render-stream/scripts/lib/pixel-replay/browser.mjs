import { join } from "node:path";
import { build } from "esbuild";
import { launchHarnessBrowser } from "../browser-harness.ts";

const programs = await build({
  entryPoints: ["packages/render-stream-client/src/programs.ts"],
  bundle: true,
  format: "esm",
  write: false,
  conditions: ["development"],
});
export async function withBrowser(out, renderer, wasm, run, store) {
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
      if (store && /^[0-9a-f]{64}\.grt$/.test(name))
        return route.fulfill({ path: join(store, "sha256", name) });
      if (/^[a-z0-9-]+\.rs24$/.test(name))
        return route.fulfill({ path: join(out, name) });
      return route.abort();
    });
    await page.goto("http://localhost/");
    await run((options) => page.evaluate(replay, options));
  } finally {
    await browser.close();
  }
}

async function replay({
  key,
  width = 256,
  height = 256,
  damage = false,
  frames = null,
  cache = null,
}) {
  const mod = await import("/rs_gsw_wasm.js");
  const { memory } = await mod.default();
  const canvas = document.createElement("canvas");
  canvas.width = width;
  canvas.height = height;
  const g = new mod.GswRs(
    canvas,
    JSON.stringify({
      digest: "inline",
      format: "rgba8",
      groupSink: true,
      damage_redraw: damage,
    }),
  );
  try {
    return await play();
  } finally {
    g.free();
    canvas
      .getContext("webgl2")
      ?.getExtension("WEBGL_lose_context")
      ?.loseContext();
  }

  async function play() {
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
    if (cache)
      check(
        g.set_overrides(
          new Uint32Array([cache]),
          new Float32Array([1, 0, 0, 1, 0, 0, 1, 1, 1, 1, 1, 2, 0, 0, 0, 0]),
        ),
      );
    const shots = [];
    let tx = 0;
    const { resolvePrograms } = await import("/programs.js");
    const define = async () => {
      const programs = await resolvePrograms(g, memory, null);
      if (programs.refused) throw new Error(`${key} shader refused`);
    };
    for (let i = 1; i < n; i++) {
      const result = check(g.accept(i));
      if (result === 3) {
        const hashes = new Uint8Array(
          memory.buffer,
          g.needed_ptr(),
          g.needed_count() * 32,
        ).slice();
        for (let k = 0; k < hashes.length; k += 32) {
          const hash = Array.from(hashes.subarray(k, k + 32), (b) =>
            b.toString(16).padStart(2, "0"),
          ).join("");
          const data = new Uint8Array(
            await (await fetch(`/${hash}.grt`)).arrayBuffer(),
          );
          const ptr = g.alloc_payload(data.length);
          new Uint8Array(memory.buffer, ptr, data.length).set(data);
          check(g.provide(data.length));
        }
      } else if (result !== 0) continue;
      tx++;
      await define();
      check(g.apply());
      check(g.draw());
      // A lit variant is requested by lowering. Its driver completion must
      // reach the retained picture even when no more transactions arrive.
      const deadline = performance.now() + 10000;
      for (;;) {
        if (g.pending_lighting()) await define();
        const settled = check(g.poll_programs());
        if (settled >>> 16)
          throw new Error(`${key} link failed ${g.applied_json_parts()}`);
        if (settled && check(g.revisit())) check(g.draw());
        if (!g.linking_programs() && !g.pending_lighting()) break;
        if (performance.now() > deadline)
          throw new Error(`${key} link timed out`);
        await new Promise(requestAnimationFrame);
      }
      if (frames && !frames.includes(tx)) continue;
      const address = g.shot();
      if (
        !address ||
        g.target_width() !== width ||
        g.target_height() !== height
      )
        throw new Error(`invalid shot ${g.error()}`);
      const pixels = new Uint8Array(memory.buffer, address, width * height * 4);
      let str = "";
      for (let k = 0; k < pixels.length; k += 8192)
        str += String.fromCharCode(...pixels.subarray(k, k + 8192));
      shots.push(btoa(str));
    }
    const evidence = JSON.parse(g.applied_json_parts());
    const stats = JSON.parse(g.static_cache_json());
    return { shots, unsupported: evidence.unsupported, stats };
  }
}

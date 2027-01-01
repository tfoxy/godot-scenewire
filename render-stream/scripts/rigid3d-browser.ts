#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Replays the recorded rigid3d pictures as version 3 through the browser client, without a host,
// and scores what the page shows against the picture model: every state, on the main thread and in
// the worker client, a turned camera, and a texture that is not there or comes late.
//
//   rigid3d-browser.ts CORE OUT    CORE is what build-web.sh --world3d built
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { EventEmitter, once } from "node:events";
import { mkdirSync, readFileSync } from "node:fs";
import { createServer } from "node:http";
import type { AddressInfo } from "node:net";
import { join, resolve } from "node:path";
import { build } from "esbuild";
import sharp from "../../packages/browser-harness/src/sharp";
import * as harness from "./lib/browser-harness";
import { decodePngRgba } from "./lib/gate-minus1-checks";
import * as model from "./lib/rigid3d-materials-model";

const root = resolve(import.meta.dirname, "../..");
const [core, out] = process.argv.slice(2).map((path) => resolve(path));
assert.ok(out, "usage: rigid3d-browser.ts CORE OUT");
mkdirSync(out, { recursive: true });

const html = `<!doctype html><style>body { margin: 0 } canvas { display: block;
  width: 640px; height: 360px }</style><canvas></canvas><script type="module" src="/page.js"></script>`;
const files = new Map<string, Uint8Array | string>([["/", html]]);
const built = ["build.json", "rs_gsw_wasm_client.js", "rs_gsw_wasm_bg.wasm"];
for (const name of built) files.set(`/${name}`, readFileSync(join(core, name)));
const bundle = await build({
  absWorkingDir: root,
  entryPoints: {
    page: "render-stream/web/rigid3d-check/page.ts",
    worker: "packages/render-stream-client/src/receiver-worker.ts",
  },
  bundle: true,
  format: "esm",
  conditions: ["development"],
  outdir: "/",
  write: false,
});
for (const { path, contents } of bundle.outputFiles) files.set(path, contents);
const vector = (file: string) =>
  readFileSync(join(root, "render-stream/rs-core/test/rigid3d/v2", file));
const [, texture] = ["plate.grg1", "texture.grt1"].map((file) => {
  const hash = createHash("sha256").update(vector(file)).digest("hex");
  files.set(`/resources/sha256/${hash}`, vector(file));
  return `/resources/sha256/${hash}`;
});

/** What the server does with the texture. */
let how: "ready" | "gone" | "held" = "ready";
let submitted: number[] = [];
const events = new EventEmitter();
const wait = (event: string) =>
  once(events, event, { signal: AbortSignal.timeout(15_000) });
let gone = 0;
let bodies = 0;
const server = createServer((request, response) => {
  const path = request.url?.split("?")[0] ?? "";
  const missing = path === texture && how === "gone";
  if (missing) gone++;
  if (path.startsWith("/resources/")) bodies++;
  const type = path === "/" ? "text/html" : "text/javascript";
  const answer = () =>
    response
      .writeHead(missing ? 404 : 200, { "Content-Type": type })
      .end(missing ? undefined : files.get(path));
  if (path === texture && how === "held") events.once("release", answer);
  else answer();
}).on("upgrade", (request, stream) => {
  const socket = harness.acceptWebSocket(request, stream);
  socket?.onMessage((data) => {
    const { type, stage, seq } = JSON.parse(data.toString());
    if (stage === "submitted") submitted.push(seq);
    events.emit(stage === "submitted" ? `drawn ${seq}` : type, socket);
  });
});
await once(server.listen(0, "127.0.0.1"), "listening");
const { port } = server.address() as AddressInfo;

/** The messages of a recording without its magic. */
function records(file: string): Buffer[] {
  const found: Buffer[] = [];
  for (let rest = vector(file).subarray(8); rest.length; ) {
    const end = 4 + rest.readUInt32LE();
    found.push(rest.subarray(0, end));
    rest = rest.subarray(end);
  }
  return found;
}
/** The version 3 grants that differ in the mode alone. */
const [omit, solid] = records("v3-grants.rs24");
const magic = vector("v3-grants.rs24").subarray(0, 8);

let wrong = 0;
async function score(path: string, expected: model.MaterialsModel) {
  const picture = await decodePngRgba(path);
  assert.ok(picture, path);
  return model.scoreMaterials({ ...picture, sha256: "" }, expected);
}
function report(path: string, got: model.MaterialsScore, verdict = "pass") {
  const right = got.verdict === verdict;
  if (!right) wrong++;
  console.log(right ? "ok" : "WRONG", path, got.verdict, got.reason ?? "");
}

const { browser } = await harness.launchHarnessBrowser({
  args: [...harness.SABOTAGE_SWIFTSHADER_ARGS, "--force-color-profile=srgb"],
});
try {
  for (const [file, states, mode, served, thread, yaw] of [
    ["replay", "01234", "omit", "ready", "main", 0],
    ["replay", "01234", "omit", "ready", "worker", 0],
    ["yaw", "1", "omit", "ready", "main", 10],
    ["replay", "01234", "omit", "gone", "main", 0],
    ["replay", "01234", "solid", "gone", "main", 0],
    ["late", "2", "omit", "held", "main", 0],
  ] as const) {
    how = served;
    submitted = [];
    gone = 0;
    const page = await browser.newPage({
      viewport: { width: 640, height: 360 },
    });
    page.on("pageerror", (error) => console.log(error));
    page.on("console", (m) => console.log(m.type(), m.text()));
    const hello = wait("hello");
    await page.goto(
      `http://127.0.0.1:${port}/?${thread}${how === "held" ? "&memory" : ""}`,
    );
    const [socket] = await hello;
    socket.send(Buffer.concat([magic, mode === "omit" ? omit : solid]));
    /** Scores a drawn picture. Its bodies or the compositor may come a little later. */
    const shot = async (state: model.MaterialsState, missing = false) => {
      const name = `${file}-${thread}-${mode}-${how}-${state}`;
      const path = join(out, `${name}${missing ? "-missing" : ""}.png`);
      const gap = missing ? mode : undefined;
      const view = model.materialsModel(state, [0, 0, 0, yaw, 0, 0], gap);
      const end = Date.now() + 5000;
      let got: model.MaterialsScore;
      do {
        await page.locator("canvas").screenshot({ path });
        got = await score(path, view);
        // Turned, a hole of A and an edge of B coincide, and a renderer rounds each on its own.
        const counted = !got.wrongSize && got.differing === 0;
        if (yaw && counted && !view.unknown) got.verdict = "pass";
      } while (got.verdict !== "pass" && Date.now() < end);
      report(path, got);
      return path;
    };
    const [, ...pictures] = records(`${file}.rs24`);
    for (const [i, picture] of pictures.entries()) {
      const drawn = wait(`drawn ${i + 1}`);
      socket.send(picture);
      await drawn;
      const state = states[i] as model.MaterialsState;
      const { objects } = model.materialsScene(state);
      const textured = objects.some((object) => object.textured);
      const path = await shot(state, how !== "ready" && textured);
      // Two pictures that have to fail: another state's, and an upside-down one.
      if (file === "replay" && how === "ready" && state === "1") {
        report(path, await score(path, model.materialsModel("2")), "fail");
        const flipped = join(out, `control-${thread}-upside-down.png`);
        await sharp(path).flip().toFile(flipped);
        const upright = model.materialsModel("1");
        report(flipped, await score(flipped, upright), "fail");
      }
    }
    assert.equal(await page.evaluate("thread()"), thread);
    if (how === "gone") assert.ok(gone > 0, "the texture was asked for");
    if (how === "held") {
      assert.ok(events.listenerCount("release") > 0, "the texture is held");
      how = "ready";
      events.emit("release");
      await shot("2");
      // The next client draws the same picture from the memory, and asks for no body.
      bodies = 0;
      const again = wait("hello");
      await page.evaluate("replace()");
      const [next] = await again;
      next.send(Buffer.concat([magic, omit]));
      const drawn = wait("drawn 1");
      next.send(pictures[0]);
      await drawn;
      await shot("2");
      assert.equal(bodies, 0, "a body in the memory was asked for again");
      assert.deepEqual(submitted.splice(1), [1]);
    }
    // One acknowledgement for each picture, also after a late texture.
    assert.deepEqual(
      submitted,
      Array.from(pictures, (_, i) => i + 1),
    );
    await page.close();
  }
} finally {
  await browser.close();
  server.close();
}
assert.equal(wrong, 0, "a picture is not what the model says");

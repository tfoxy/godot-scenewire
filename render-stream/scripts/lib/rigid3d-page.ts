// What a browser needs to show the rigid3d page: its HTML, its scripts and the core.
import { readFileSync } from "node:fs";
import { join, resolve } from "node:path";
import { build } from "esbuild";

export const root = resolve(import.meta.dirname, "../../..");
const html = `<!doctype html><style>body { margin: 0 } canvas { display: block;
  width: 640px; height: 360px; outline: none }</style><canvas></canvas><script type="module" src="/page.js"></script>`;

/** The page's files by path. `core` is what build-web.sh --world3d built. */
export async function pageFiles(core: string) {
  const files = new Map<string, Uint8Array | string>([["/", html]]);
  for (const name of [
    "build.json",
    "rs_gsw_wasm_client.js",
    "rs_gsw_wasm_bg.wasm",
  ])
    files.set(`/${name}`, readFileSync(join(core, name)));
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
  for (const { path, contents } of bundle.outputFiles)
    files.set(path, contents);
  return files;
}

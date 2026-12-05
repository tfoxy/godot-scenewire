import { copyFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { build } from "esbuild";

const here = dirname(fileURLToPath(import.meta.url));

export async function bundleClientPhone(outdir: string) {
  copyFileSync(join(here, "index.html"), join(outdir, "index.html"));
  return build({
    entryPoints: {
      page: join(here, "page.ts"),
      "worker-client": resolve(
        here,
        "../../../packages/render-stream-client/src/worker-client.ts",
      ),
      "receiver-worker": resolve(
        here,
        "../../../packages/render-stream-client/src/receiver-worker.ts",
      ),
      "parity-worker": join(here, "parity-worker.ts"),
    },
    bundle: true,
    platform: "browser",
    format: "esm",
    target: "es2022",
    conditions: ["development"],
    outdir,
    metafile: true,
    logLevel: "warning",
  });
}

import { existsSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { pathToFileURL } from "node:url";
import { expect, it } from "vitest";
import type { GswRsModule } from "../src/abi";
import { coreStartOptions } from "../src/hello";

const wasmDir =
  process.env.GSW_TEST_WASM_DIR ??
  join(process.cwd(), "artifacts/render-stream/rs-core/latest/gsw-rs");
const factoryPath = join(wasmDir, "rs_gsw_wasm_client.js");
const usesFactory = existsSync(factoryPath);
const gluePath = usesFactory ? factoryPath : join(wasmDir, "rs_gsw_wasm.js");
const wasmPath = join(wasmDir, "rs_gsw_wasm_bg.wasm");

// The local build is optional, so a missing or partial one (glue without its binary) skips the test.
// An explicit GSW_TEST_WASM_DIR always runs it.
const built = existsSync(gluePath) && existsSync(wasmPath);

it.skipIf(!process.env.GSW_TEST_WASM_DIR && !built)(
  "constructs a /24 core with a same-origin iframe's canvas",
  async () => {
    const glueUrl = pathToFileURL(gluePath).href;
    const loaded = await import(/* @vite-ignore */ glueUrl);
    const glue: GswRsModule = usesFactory ? loaded.default() : loaded;
    const wasm = readFileSync(wasmPath);
    await glue.default({ module_or_path: new Uint8Array(wasm) });
    const iframe = document.createElement("iframe");
    document.body.append(iframe);
    try {
      const canvas = iframe.contentDocument!.createElement("canvas");
      expect(canvas instanceof HTMLCanvasElement).toBe(false);
      const core = new glue.GswRs(canvas, coreStartOptions(24));
      try {
        const first = core.pick_snapshot!();
        expect(first[1]).toBe(5);
        expect(first[3]).toBe(0);
        expect(first[4]).toBe(0);
        expect(core.pick_snapshot!()[4]).toBe(1);
        core.live_reset(true);
        expect(core.pick_snapshot!()[4]).toBe(0);
      } finally {
        core.free();
      }
    } finally {
      iframe.remove();
    }
  },
);

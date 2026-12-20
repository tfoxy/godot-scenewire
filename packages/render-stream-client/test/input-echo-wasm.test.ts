// Input echo parity through the real browser core: the shared matcher replay
// (rs-core/tests/input_echo_replay.json), which rs-core's cargo tests and the native receiver's
// selftest also run, must give the same answers here.
import { existsSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { pathToFileURL } from "node:url";
import { expect, it } from "vitest";
import type { GswRs, GswRsModule } from "../src/abi";
import { coreStartOptions } from "../src/hello";

const root = process.cwd();
const wasmDir =
  process.env.GSW_TEST_WASM_DIR ??
  join(root, "artifacts/render-stream/rs-core/latest/gsw-rs");
const factoryPath = join(wasmDir, "rs_gsw_wasm_client.js");
const usesFactory = existsSync(factoryPath);
const gluePath = usesFactory ? factoryPath : join(wasmDir, "rs_gsw_wasm.js");
const wasmPath = join(wasmDir, "rs_gsw_wasm_bg.wasm");
// A missing local build skips; an explicit GSW_TEST_WASM_DIR always runs.
const built = existsSync(gluePath) && existsSync(wasmPath);
const run = it.skipIf(!process.env.GSW_TEST_WASM_DIR && !built);

interface Step {
  op: string;
  viewer?: string;
  [key: string]: unknown;
}

async function loadGlue(): Promise<GswRsModule> {
  const loaded = await import(/* @vite-ignore */ pathToFileURL(gluePath).href);
  const glue: GswRsModule = usesFactory ? loaded.default() : loaded;
  await glue.default({
    module_or_path: new Uint8Array(readFileSync(wasmPath)),
  });
  return glue;
}

const call = (core: GswRs, op: unknown) =>
  JSON.parse((core.input_echo as (op: string) => string)(JSON.stringify(op)));

run("replays the shared matcher vectors through the wasm core", async () => {
  const glue = await loadGlue();
  const doc = JSON.parse(
    readFileSync(
      join(root, "render-stream/rs-core/tests/input_echo_replay.json"),
      "utf8",
    ),
  ) as { cases: { name: string; steps: Step[] }[] };
  expect(doc.cases.length).toBeGreaterThanOrEqual(8);
  for (const c of doc.cases) {
    const iframe = document.createElement("iframe");
    document.body.append(iframe);
    const viewers = new Map<string, GswRs>();
    try {
      c.steps.forEach((step, i) => {
        const at = `${c.name} step ${i}`;
        const viewer = step.viewer ?? "a";
        let core = viewers.get(viewer);
        if (!core) {
          const canvas = iframe.contentDocument!.createElement("canvas");
          core = new glue.GswRs(canvas, coreStartOptions(24));
          viewers.set(viewer, core);
        }
        const got = call(core, step.op === "capacity" ? { op: "state" } : step);
        expect(got.error, at).toBeUndefined();
        switch (step.op) {
          case "session":
          case "run":
          case "take_control":
            expect(got.control, at).toEqual(step.control);
            break;
          case "ready":
            expect(got.ok, at).toBe(step.ok);
            break;
          case "mint":
            expect(got.tag?.seq ?? null, at).toBe(step.seq);
            break;
          case "present":
            expect(got.samples, at).toEqual(step.samples);
            break;
          case "capacity":
            expect(got.capacity, at).toBe(step.capacity);
            break;
          default:
            expect(got, at).toEqual({});
        }
      });
    } finally {
      for (const core of viewers.values()) core.free();
      iframe.remove();
    }
  }
});

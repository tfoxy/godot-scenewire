// Run after test-tweens.sh <out>. Uses the same test artifact in the real desktop rasterizer.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { readFileSync, writeFileSync } from "node:fs";
import { createServer } from "node:http";
import { join, resolve } from "node:path";
import {
  BACKGROUND_THROTTLING_ARGS,
  BROWSER_LAUNCH_ARGS,
  checkBrowserProvenance,
  launchHarnessBrowser,
} from "../../scripts/lib/browser-harness";
import { withQuietLock } from "../../scripts/lib/quiet-lock";

const out = resolve(process.argv[2]);
const artifact = readFileSync(join(out, "build.jsonl"), "utf8")
  .trim()
  .split("\n")
  .map((line) => JSON.parse(line))
  .find(
    (row) =>
      row.reason === "compiler-artifact" && row.executable?.endsWith(".wasm"),
  );
assert(artifact, "missing wasm test artifact");
execFileSync("wasm-bindgen", [
  "--target",
  "web",
  "--out-name",
  "static_tests",
  "--out-dir",
  out,
  artifact.executable,
]);
const gluePath = join(out, "static_tests.js");
const glue = readFileSync(gluePath, "utf8");
assert.equal(glue.split("wasm.__wbindgen_start();").length, 2);
writeFileSync(
  gluePath,
  glue.replace(
    "wasm.__wbindgen_start();",
    '__wbg_get_imports()["./static_tests_bg.js"].__wbindgen_init_externref_table();',
  ),
);

await withQuietLock(
  "shared",
  "static-copy-pixels",
  async () => {
    const server = createServer((req, res) => {
      const name = req.url?.slice(1);
      if (name !== "static_tests.js" && name !== "static_tests_bg.wasm") {
        res.setHeader("Content-Type", "text/html");
        res.end("<!doctype html><canvas id='target'></canvas>");
        return;
      }
      res.setHeader(
        "Content-Type",
        name.endsWith(".wasm") ? "application/wasm" : "application/javascript",
      );
      res.end(readFileSync(join(out, name)));
    });
    await new Promise<void>((done) => server.listen(0, "127.0.0.1", done));
    const address = server.address();
    assert(address && typeof address !== "string");
    const launched = await launchHarnessBrowser();
    try {
      const page = await launched.browser.newPage();
      page.on("console", (message) =>
        console.log(`browser: ${message.text()}`),
      );
      await page.goto(`http://127.0.0.1:${address.port}`);
      const launchEnv = { ...process.env };
      delete launchEnv.DISPLAY;
      delete launchEnv.WAYLAND_DISPLAY;
      const provenance = await checkBrowserProvenance(
        page,
        launched,
        [...BROWSER_LAUNCH_ARGS, ...BACKGROUND_THROTTLING_ARGS],
        launchEnv,
      );
      writeFileSync(
        join(out, "static-provenance.json"),
        JSON.stringify(provenance, null, 2),
      );
      assert(provenance.ok, provenance.reasons.join("; "));
      const cases = [
        ["restored_surface_cases", "regression_resync_delivers_frees", 1],
        ["cached_copy_cases", "browser_static_copy_pixels", 64],
        ["reset_copy_cases", "browser_static_reset_clears_copies", 1],
        ["loading_preview_cases", "browser_loading_preview_pixels", 12],
      ] as const;
      const report: Record<string, number> = {
        passed: 0,
        failed: 0,
        skipped: 0,
      };
      for (const [label, name, expected] of cases) {
        // A Rust panic aborts its wasm instance; reload for an independent regression result.
        await page.reload();
        try {
          const result = await page.evaluate(async (name) => {
            const moduleUrl = "/static_tests.js";
            const tests = await import(moduleUrl);
            await tests.default();
            return tests[name](
              document.getElementById("target"),
              document.createElement("canvas"),
            );
          }, name);
          assert.equal(result ?? 1, expected);
          report[label] = expected;
          report.passed += expected;
          console.log(`PASS ${name}: ${expected} cases`);
        } catch (error) {
          report.failed++;
          console.error(`FAIL ${name}: ${error}`);
        }
      }
      writeFileSync(
        join(out, "static-pixels.json"),
        JSON.stringify(report, null, 2),
      );
      console.log(JSON.stringify(report));
      process.exitCode = report.failed ? 1 : 0;
    } finally {
      await launched.browser.close();
      await new Promise<void>((done, reject) =>
        server.close((error) => (error ? reject(error) : done())),
      );
    }
  },
  { log: join(out, "static-quiet.jsonl") },
);

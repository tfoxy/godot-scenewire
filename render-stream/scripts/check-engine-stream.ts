#!/usr/bin/env -S pnpm exec tsx --conditions=development

// Decoder acceptance for the official 4.7.2 profile. The capture's rs_engine_stream_test records a
// stream made through the hooks with a viewport view count of 2, a nonzero particle residual and an
// R16 texture; the TypeScript decoder and rs-core must both take it, with the later texture and item
// arriving and with the viewport's size and the emitter's process request as the calls set them. Run
// by hand: it needs the capture build and rs-core-check (build-capture.sh,
// build-rs-core.sh).
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/check-engine-stream.ts [--producer <rs_engine_stream_test>]

import { spawnSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { resolveRecording, validateRecording } from "./lib/render-stream-2";
import { RS_CORE_CHECK } from "./lib/rs-core-tool";

let failures = 0;
function expect(ok: boolean, what: string): void {
  if (!ok) {
    failures++;
    console.error(`FAIL: ${what}`);
  }
}

function run(command: string, args: string[]): string {
  const result = spawnSync(command, args, { encoding: "utf8" });
  if (result.status !== 0)
    throw new Error(
      `${command} ${args.join(" ")}: ${result.error?.message ?? `${result.stdout}${result.stderr}`}`,
    );
  return result.stdout;
}

const flag = process.argv.indexOf("--producer");
const producer =
  flag >= 0
    ? process.argv[flag + 1]
    : fileURLToPath(
        new URL("../capture/build/rs_engine_stream_test", import.meta.url),
      );
const dir = mkdtempSync(join(tmpdir(), "check-engine-stream-"));
try {
  const path = join(dir, "engine-4.7.2.rs24");
  run(producer, [path]);
  const data = readFileSync(path);

  const errors = validateRecording(data);
  expect(
    errors.length === 0,
    `the TypeScript validator accepts: ${errors.join("; ")}`,
  );
  const { transactions } = resolveRecording(data);
  expect(transactions.length === 2, `two transactions: ${transactions.length}`);
  const [first, later] = transactions.map((t) => t.state);
  // The viewport brings a texture of its own, so these are found by format.
  const r16 = first?.textures.find((t) => t.format === "R16");
  expect(
    r16?.format === "R16" &&
      r16.status === "unsupported" &&
      r16.reason === "unsupported-format",
    `the R16 texture is refused by name: ${JSON.stringify(r16)}`,
  );
  const added = later?.textures.find(
    (t) => t.format === "RGBA8" && t.status === "ok",
  );
  expect(
    added !== undefined && !first?.textures.some((t) => t.id === added.id),
    `the later texture arrives: ${JSON.stringify(later?.textures)}`,
  );
  expect(
    first?.items.length === 1 && later?.items.length === 2,
    `the later item arrives: ${first?.items.length} then ${later?.items.length}`,
  );

  const viewport = first?.viewports?.[0];
  expect(
    first?.viewports?.length === 1 &&
      viewport?.size[0] === 640 &&
      viewport.size[1] === 480,
    `the viewport has the size the call set: ${JSON.stringify(first?.viewports)}`,
  );
  const emitter = first?.particles?.[0];
  expect(
    first?.particles?.length === 1 &&
      emitter?.mode === "2d" &&
      emitter.status === "ok" &&
      emitter.process_requests === 1 &&
      emitter.floats?.request_process_time === 1.5,
    `the emitter has the process request: ${JSON.stringify(emitter)}`,
  );

  const verdict = run(RS_CORE_CHECK, ["validate", path]).trim();
  expect(verdict.split("\t").includes("ok"), `rs-core accepts: ${verdict}`);
} finally {
  rmSync(dir, { recursive: true, force: true });
}

console.log(`check-engine-stream: ${failures === 0 ? "ok" : "failed"}`);
process.exit(failures === 0 ? 0 : 1);

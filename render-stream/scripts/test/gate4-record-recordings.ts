#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Writes the recordings self-test-gate4-record.sh's fake engine hands out into <dir>: a full and
// patch pair at the 400 frames of a main capture and at a fixture's default quit, variants with no
// end record and with a patch sink that says something else, and the store their one texture
// needs.
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/test/gate4-record-recordings.ts <dir>

import { mkdirSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import {
  encodeRs2Recording,
  HUE_STRIP_HASH,
  HUE_STRIP_PAYLOAD,
  type RecordingEncodeOptions,
  type TState,
} from "./rs2-test-encoder";

const dir = process.argv[2];
if (!dir) throw new Error("gate4-record-recordings: <dir> is required");
mkdirSync(join(dir, "store", "sha256"), { recursive: true });
writeFileSync(
  join(dir, "store", "sha256", `${HUE_STRIP_HASH}.grt`),
  HUE_STRIP_PAYLOAD,
);
writeFileSync(
  join(dir, "store", "index.jsonl"),
  `${JSON.stringify({ hash: HUE_STRIP_HASH, bytes: HUE_STRIP_PAYLOAD.length })}\n`,
);

for (const frames of [400, 102]) {
  const states: TState[] = Array.from({ length: frames }, (_, i) => ({
    frame: i + 1,
    canvases: [{ id: 1, items: [], xform: [1, 0, 0, 1, 0, 0], role: "root" }],
    items: [],
  }));
  const write = (
    name: string,
    opts: Omit<RecordingEncodeOptions, "hooksPlanned">,
  ) =>
    writeFileSync(
      join(dir, `${name}${frames}.rs24`),
      encodeRs2Recording(states, { ...opts, hooksPlanned: ["canvas_create"] }),
    );
  write("full", { encoding: "full" });
  write("patch", { encoding: "patch" });
  write("full-noend", { encoding: "full", noEnd: true });
  write("patch-noend", { encoding: "patch", noEnd: true });
  write("patch-diverged", {
    encoding: "patch",
    mutatePatch: (seq, state) =>
      seq === 2 ? { ...state, default_texture_filter: "nearest" } : state,
  });
}

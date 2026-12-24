#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Self-test for g8w11c's browser client rejection check (lib/gate8-w13-client-checks.ts) on
// synthetic reports: a rejection may arrive before the last good transaction is drawn, but never
// before it is applied, and a client that applies or draws the corrupt one still fails.
import assert from "node:assert/strict";
import { mkdirSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import { runG8w11cClient13 } from "../lib/gate8-w13-client-checks";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const CORRUPT = 96;
const LAST = 400;
const root = makeSelfTestTempDir(join(tmpdir(), "gate8-w13-client-"));

function put(path: string, value: unknown): void {
  const file = join(root, path);
  mkdirSync(dirname(file), { recursive: true });
  writeFileSync(
    file,
    typeof value === "string" ? value : JSON.stringify(value),
  );
}

const common = {
  provenance: { ok: true },
  first_frame: true,
  subprotocol: "render-stream.24",
  resyncs: [],
};
const rejection = (seq: number, reason = "zr-length") => ({
  kind: "failed",
  reason,
  detail: `transaction seq ${seq}: mesh_f32: a zero run passes the plain length`,
});

put("client13-honest/client/client-check.json", {
  ...common,
  ended: true,
  applied_seq: LAST,
  submitted_seq: LAST,
  statuses: [{ kind: "ended" }],
});
put("client13-honest/client/exit-code.txt", "0\n");
put("client13-honest/host/evidence/live-summary.json", {
  connections: [{ transactions: LAST }],
});
put(
  "client13-zr-overrun/host/tap/live-1.jsonl",
  `${JSON.stringify({ event: "sabotage", kind: "zr-overrun", seq: CORRUPT })}\n`,
);

const good = {
  ...common,
  ended: false,
  applied_seq: CORRUPT - 1,
  submitted_seq: CORRUPT - 1,
  statuses: [{ kind: "streaming", firstFrame: true }, rejection(CORRUPT)],
};
const cases: [string, Record<string, unknown>, boolean][] = [
  ["the last good transaction was drawn", good, true],
  [
    "the rejection came before the last good transaction's draw",
    { ...good, submitted_seq: CORRUPT - 2 },
    true,
  ],
  [
    "the corrupt transaction was applied",
    { ...good, applied_seq: CORRUPT },
    false,
  ],
  [
    "the corrupt transaction was drawn",
    { ...good, submitted_seq: CORRUPT },
    false,
  ],
  [
    "a good transaction was never applied",
    { ...good, applied_seq: CORRUPT - 2, submitted_seq: CORRUPT - 2 },
    false,
  ],
  ["nothing was drawn", { ...good, submitted_seq: undefined }, false],
  ["no apply was recorded", { ...good, applied_seq: undefined }, false],
  ["no failure was reported", { ...good, statuses: [] }, false],
  [
    "another transaction was rejected",
    { ...good, statuses: [rejection(CORRUPT - 1)] },
    false,
  ],
  [
    "the failure had another reason",
    { ...good, statuses: [rejection(CORRUPT, "predict-check")] },
    false,
  ],
  [
    "the client resynced instead",
    { ...good, resyncs: [{ seq: CORRUPT, reason: "coding" }] },
    false,
  ],
  ["the client ended normally", { ...good, ended: true }, false],
];

try {
  for (const [name, report, expected] of cases) {
    put("client13-zr-overrun/client/client-check.json", report);
    const row = (await runG8w11cClient13(root)).find(
      ({ id }) => id === "client13-zr-rejected",
    );
    assert.ok(row, name);
    assert.equal(row.passed, expected, `${name}: ${row.detail}`);
  }
} finally {
  removeSelfTestTempDir(root);
}
console.log(`self-test-gate8-w13-client: ${cases.length} cases passed`);

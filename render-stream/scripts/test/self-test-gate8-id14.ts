#!/usr/bin/env -S pnpm exec tsx --conditions=development

// Exercise id-shared using predictive records and independently scheduled viewers, and the
// comparison of a late viewer's first full.
import assert from "node:assert/strict";
import { mkdirSync, readFileSync, unlinkSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { sharedProblems } from "../lib/gate8-id14-checks";
import { firstFullProblems } from "../lib/gate8-late-join";
import { MAGIC_V24, splitRecords } from "../lib/render-stream-2";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const root = makeSelfTestTempDir(join(tmpdir(), "gate8-id14-"));
let passed = 0;
const golden = readFileSync(
  join(import.meta.dirname, "../../protocol/golden-24/predict.rs24"),
);
const template = Buffer.from(splitRecords(golden, 24).records[1].bytes);
const metaLength = template.readUInt32LE(4);
const meta = JSON.parse(template.toString("utf8", 8, 8 + metaLength));
assert.equal(meta.encoding, "full");
const blocks = template.subarray(8 + metaLength);

function record(seq: number, frame: number, changed: boolean): Buffer {
  const json = Buffer.from(
    JSON.stringify({
      ...meta,
      seq,
      frame,
      default_texture_filter: changed ? "linear" : meta.default_texture_filter,
    }),
  );
  const header = Buffer.alloc(8);
  header.writeUInt32LE(4 + json.length + blocks.length, 0);
  header.writeUInt32LE(json.length, 4);
  return Buffer.concat([header, json, blocks]);
}

function fixture(offsets: number[], mutation = ""): void {
  for (const [i, viewer] of ["a", "b", "c"].entries()) {
    const dir = join(root, viewer);
    mkdirSync(dir, { recursive: true });
    const records = [];
    const lines = [];
    for (let n = 0; n < 12; n++) {
      const seq = n + 1 + (offsets[i] ?? 0);
      const changed = viewer === "b" && n === 5;
      records.push(record(seq, n + 100, changed && mutation === "payload"));
      lines.push(
        {
          index: 2 * n,
          kind: "item_meta",
          form: n === 0 ? "full" : "delta",
          sha256: changed && mutation === "meta-raw" ? "bad" : `meta-${n}`,
          wire_sha256:
            changed && mutation === "meta-coded" ? "bad" : `coded-meta-${n}`,
        },
        {
          index: 2 * n + 1,
          kind: "transaction",
          frame: n + 100,
          seq,
          envelope_seq: seq,
          sha256: changed && mutation === "tx-raw" ? "bad" : `tx-${n}`,
          wire_sha256:
            changed && mutation === "tx-coded" ? "bad" : `coded-tx-${n}`,
        },
      );
    }
    writeFileSync(
      join(dir, "decoded.rs24"),
      Buffer.concat([MAGIC_V24, ...records]),
    );
    writeFileSync(
      join(dir, "messages.jsonl"),
      lines.map((line) => JSON.stringify(line)).join("\n"),
    );
  }
  mkdirSync(join(root, "host", "evidence"), { recursive: true });
  writeFileSync(
    join(root, "host", "evidence", "live-summary.json"),
    JSON.stringify({ connections: [{ item_meta: { shared: 12 } }] }),
  );
}

try {
  // Each common frame/base has the same payload, but no A or B seq agrees with C's. Ack
  // scheduling may cause this offset even when the initial hellos passed the same barrier.
  fixture([0, 1, 2]);
  assert.deepEqual(sharedProblems(root).problems, []);
  passed++;

  fixture([0, 0, 0]);
  assert.deepEqual(sharedProblems(root).problems, []);
  passed++;

  for (const [mutation, message, offsets] of [
    ["payload", "transactions differ", [0, 1, 2]],
    ["meta-raw", "item_meta records differ (raw)", [0, 1, 2]],
    ["meta-coded", "item_meta records differ (coded)", [0, 1, 2]],
    ["tx-raw", "raw bytes differ", [0, 0, 0]],
    ["tx-coded", "coded bytes differ", [0, 0, 0]],
  ] as const) {
    fixture([...offsets], mutation);
    const { problems } = sharedProblems(root);
    assert(
      problems.some((p) => p.includes(message)),
      problems.join("\n"),
    );
    passed++;
  }

  fixture([0, 1, 2]);
  const missing = join(root, "c", "decoded.rs24");
  unlinkSync(missing);
  const omitted = sharedProblems(root).problems;
  assert(omitted.includes(`${missing}: no readable transactions`));
  assert(omitted.some((problem) => problem.includes("only 0")));
  passed++;

  fixture([0, 1, 2]);
  const log = join(root, "b", "messages.jsonl");
  const lines = readFileSync(log, "utf8")
    .split("\n")
    .filter((line) => JSON.parse(line).kind !== "item_meta");
  writeFileSync(log, lines.join("\n"));
  assert(sharedProblems(root).problems.some((p) => p.includes("same range")));
  passed++;

  fixture([0, 1, 2]);
  writeFileSync(
    join(root, "host", "evidence", "live-summary.json"),
    JSON.stringify({ connections: [] }),
  );
  assert(sharedProblems(root).problems.some((p) => p.includes("memo hits 0")));
  passed++;

  // The first full of a viewer that joined at frame 406 against A's tables.
  type Rows = Record<number, string | null>;
  const table = (rows: Rows) =>
    new Map(Object.entries(rows).map(([id, row]) => [Number(id), row]));
  const old = { 1: "a", 2: null };
  const next = { 1: "b", 2: null, 3: "c" };
  for (const [full, frames, message] of [
    // A was sent the frame: only its table there counts.
    [old, { 405: next, 406: old, 407: next }, null],
    [next, { 405: next, 406: old, 407: next }, "row 1 differs"],
    [{ 1: "a" }, { 406: old }, "D's full lacks it"],
    [{ ...old, 9: null }, { 406: old }, "D's full has row 9"],
    // A was not sent the frame: its tables around it.
    [old, { 405: old, 408: next }, null],
    [next, { 405: old, 408: next }, null],
    [{ 1: "z", 2: null }, { 405: old, 408: next }, "row 1 differs"],
    [{ 1: "a" }, { 405: old, 408: next }, "holds row 2"],
    [{ ...old, 9: null }, { 405: old, 408: next }, "D's full has row 9"],
    // An older or later table does not count.
    [old, { 404: old, 405: next, 408: next }, "row 1 differs"],
    [next, { 405: old, 408: old, 409: next }, "row 1 differs"],
    [old, { 405: old }, "nor on both sides"],
    [old, { 408: old }, "nor on both sides"],
  ] as [Rows, Record<number, Rows>, string | null][]) {
    const problems = firstFullProblems(
      "D",
      406,
      table(full),
      new Map(Object.entries(frames).map(([f, t]) => [Number(f), table(t)])),
    );
    if (message === null) assert.deepEqual(problems, []);
    else
      assert(
        problems.some((p) => p.includes(message)),
        `${message}: ${problems.join("; ")}`,
      );
    passed++;
  }
  console.log(`self-test-gate8-id14: ${passed} passed, 0 failed`);
} finally {
  removeSelfTestTempDir(root);
}

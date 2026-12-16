#!/usr/bin/env -S pnpm exec tsx --conditions=development
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { cmpRecJsonOutput, compareRecordingPair } from "../lib/cmp-rec-core";
import { cmpRec } from "../lib/gate6b-wide-checks";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const root = makeSelfTestTempDir(join(tmpdir(), "cmp-rec-"));
const oldHeartbeat = process.env.RS_PHASE_LOG;
const cli = fileURLToPath(new URL("../cmp-rec.ts", import.meta.url));
let passed = 0;
// Rewrite the committed /6 fixture's JSON while retaining every binary block.
function fixture(
  name: string,
  aspect: string,
  seq = 1,
  itemKey = false,
): string {
  const source = readFileSync(
    new URL("../../protocol/golden-24/draw-full.rs24", import.meta.url),
  );
  const records = [source.subarray(0, 8)];
  for (let offset = 8; offset < source.length; ) {
    const length = source.readUInt32LE(offset) + 4;
    const jsonLength = source.readUInt32LE(offset + 4);
    const meta = JSON.parse(
      source.subarray(offset + 8, offset + 8 + jsonLength).toString(),
    );
    if (meta.type === "session") meta.viewport.stretch.aspect = aspect;
    if (meta.type === "transaction") {
      meta.seq += seq - 1;
      if (itemKey && meta.items.length) meta.items[0].draw_index += 1;
    }
    const json = Buffer.from(JSON.stringify(meta));
    const body = source.subarray(offset + 8 + jsonLength, offset + length);
    const header = Buffer.alloc(8);
    header.writeUInt32LE(4 + json.length + body.length, 0);
    header.writeUInt32LE(json.length, 4);
    records.push(Buffer.concat([header, json, body]));
    offset += length;
  }
  const path = join(root, name);
  writeFileSync(path, Buffer.concat(records));
  return path;
}
function run(args: string[]) {
  const result = spawnSync(
    process.execPath,
    ["--import", "tsx", "--conditions=development", cli, ...args],
    {
      encoding: "utf8",
      timeout: 30000,
    },
  );
  assert.equal(result.error, undefined);
  assert.equal(result.signal, null);
  assert.equal(result.stderr, "");
  return result;
}
try {
  const a = fixture("a.rs24", "ignore");
  // The portable file drivers still use this historical suffix for protocol 24.
  const b = fixture("b.rs2", "expand");
  const different = fixture("different.rs24", "expand", 2);
  const hint = fixture("hint.rs24", "ignore", 1, true);
  const allowed = ["viewport.stretch.aspect"];
  const missing = join(root, "missing.rs24");
  const corrupt = join(root, "corrupt.rs24");
  writeFileSync(corrupt, "broken");
  const heartbeat = join(root, "heartbeat.log");
  process.env.RS_PHASE_LOG = heartbeat;
  const cases: [string, string, string[], string | undefined, boolean][] = [
    ["whole-file", a, [], undefined, true],
    ["allowed-session", b, allowed, undefined, true],
    ["session-rejected", b, [], undefined, false],
    ["real-difference", different, allowed, undefined, false],
    ["allowed-item", hint, [], "draw_index", true],
    ["item-rejected", hint, [], undefined, false],
    ["missing", missing, allowed, undefined, false],
    ["corrupt", corrupt, allowed, undefined, false],
    ["allowed-again", b, allowed, undefined, true],
  ];
  for (const [name, other, allow, itemKey, identical] of cases) {
    const args = ["--json", "--allow-session", allow.join(",")];
    if (itemKey) args.push("--allow-item-key", itemKey);
    const child = run([...args, a, other]);
    const summary = `cmp-rec: ${identical ? 1 : 0}/1 identical\n`;
    assert.ok(child.stdout.endsWith(summary), child.stdout);
    const json = JSON.parse(child.stdout.slice(0, -summary.length));
    // Any write or exit in the importable path fails this self-test.
    const savedWrite = process.stdout.write;
    const savedExit = process.exit;
    process.stdout.write = () => {
      throw new Error("comparison wrote stdout");
    };
    process.exit = (() => {
      throw new Error("comparison exited");
    }) as typeof process.exit;
    try {
      const actual = compareRecordingPair(a, other, allow, itemKey);
      assert.deepEqual([actual], json);
      assert.equal(actual.identical, identical);
      assert.equal(child.stdout, `${cmpRecJsonOutput([actual])}\n`);
      assert.equal(child.status, identical ? 0 : 1);
      if (!itemKey) {
        assert.deepEqual(cmpRec(a, other, allow), {
          identical,
          // The existing CLI appends a summary, so the judge's JSON parse fell back
          // to the first 400 characters plus the separator before empty stderr.
          detail: `${child.stdout.trim().slice(0, 400)} `,
        });
      }
    } finally {
      process.stdout.write = savedWrite;
      process.exit = savedExit;
    }
    passed++;
    console.log(
      `PASS ${name}: CLI and in-process result, exit and judge detail agree`,
    );
  }
  const lines = readFileSync(heartbeat, "utf8");
  assert.equal((lines.match(/judge\/cmpRec start /g) ?? []).length, 8);
  assert.equal((lines.match(/judge\/cmpRec end /g) ?? []).length, 8);
  passed++;
  console.log("PASS judge comparison retains start/end heartbeats");
  const treeA = join(root, "tree-a");
  const treeB = join(root, "tree-b");
  mkdirSync(treeA);
  mkdirSync(treeB);
  for (const dir of [treeA, treeB])
    writeFileSync(join(dir, "recording.rs24"), readFileSync(a));
  const tree = run(["--tree", "--json", treeA, treeB]);
  assert.equal(tree.status, 0);
  assert.equal(
    tree.stdout,
    `${cmpRecJsonOutput([compareRecordingPair(join(treeA, "recording.rs24"), join(treeB, "recording.rs24"), [])])}\n`,
  );
  const text = run([a, a]);
  assert.equal(text.stdout, `IDENTICAL(file) ${a}\ncmp-rec: 1/1 identical\n`);
  const usage = spawnSync(
    process.execPath,
    ["--import", "tsx", "--conditions=development", cli],
    { encoding: "utf8", timeout: 30000 },
  );
  assert.equal(usage.status, 2);
  assert.equal(usage.stdout, "");
  assert.match(usage.stderr, /^usage: cmp-rec.ts /);
  passed++;
  console.log("PASS CLI tree, text and usage behavior preserved");
  console.log(`self-test-cmp-rec: ${passed}/${passed} cases passed`);
} finally {
  if (oldHeartbeat === undefined) delete process.env.RS_PHASE_LOG;
  else process.env.RS_PHASE_LOG = oldHeartbeat;
  removeSelfTestTempDir(root);
}

#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Self-test for g8w11's native checks (lib/gate8-w11-native-checks.ts, W11d) and
// gate8-w11-tool.ts's native leg names, on golden-24 and synthetic inputs:
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/test/self-test-gate8-w11-native.ts
//
// 1. messagesPerTransaction: golden-24's inline stream carries records before some transactions
//    (more than one message a transaction); its patch stream none (exactly one); the warm-up
//    transactions are not counted.
// 2. nativeLeg: every native leg the checks read is a leg the tool plans, and the sabotage legs sit
//    beside their capture's receiver.
//
// Exits non-zero if any assertion fails.

import { readFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

import { nativeLeg, sharedFrames, W11_LEGS } from "../gate8-w11-tool";
import {
  dynamicAppliedProblems,
  resolvedDynamicDigest,
} from "../lib/gate8-mesh-evidence";
import {
  messagesPerTransaction,
  NATIVE_HONEST,
  NATIVE_SABOTAGE_LEGS,
  NATIVE_TWINS,
} from "../lib/gate8-w11-native-checks";
import { decodeRecording, resolveRecording } from "../lib/render-stream-2";

const HERE = dirname(fileURLToPath(import.meta.url));
const GOLDEN = resolve(HERE, "..", "..", "protocol", "golden-24");

let assertions = 0;
let failures = 0;
function assert(ok: boolean, what: string): void {
  assertions++;
  if (!ok) {
    failures++;
    console.log(`FAIL ${what}`);
  }
}

const records = async (name: string) =>
  decodeRecording(new Uint8Array(await readFile(join(GOLDEN, name))), 24)
    .records;

// 1
{
  const inline = messagesPerTransaction(await records("scene-inline.rs24"), 0);
  assert(
    inline.transactions === 26,
    `scene-inline.rs24: 26 transactions (got ${inline.transactions})`,
  );
  assert(
    inline.records > 0 && inline.perTx > 1,
    `scene-inline.rs24: records counted (${inline.perTx})`,
  );
  const patch = messagesPerTransaction(await records("scene-patch.rs24"), 0);
  assert(
    patch.records === 0 && patch.perTx === 1,
    `scene-patch.rs24: one message a transaction (${patch.perTx})`,
  );
  const warm = messagesPerTransaction(await records("scene-inline.rs24"), 26);
  assert(
    warm.transactions === 0 && warm.perTx === 0,
    "every transaction warm-up: nothing counted",
  );
  const late = messagesPerTransaction(await records("scene-inline.rs24"), 10);
  assert(
    late.transactions === 16 && late.records <= inline.records,
    "warm-up transactions excluded",
  );
}

// 2
{
  const planned = new Set(W11_LEGS.map(nativeLeg));
  for (const leg of [
    ...NATIVE_HONEST,
    ...NATIVE_TWINS.flat(),
    ...Object.values(NATIVE_SABOTAGE_LEGS),
  ])
    assert(
      planned.has(leg),
      `${leg} is planned by gate8-w11-tool.ts native-plan`,
    );
  assert(
    planned.size === W11_LEGS.length,
    "one native leg per GSW leg, no two alike",
  );
  assert(
    nativeLeg({
      leg: "x",
      capture: "scene/off/capture",
      sink: "s",
      version: 11,
      frames: "scene",
      sabotage: "no-prune",
    }) === "scene/off/sabotage-no-prune/receiver",
    "a sabotage leg sits beside its capture's receiver",
  );
}

{
  const rec = resolveRecording(
    new Uint8Array(await readFile(join(GOLDEN, "scene-inline.rs24"))),
    24,
  );
  const empty = resolvedDynamicDigest([]);
  const applied = rec.transactions.map(({ seq, frame, state }) => ({
    seq,
    frame,
    dynamic_sha256: resolvedDynamicDigest(state.meshes ?? []),
  }));
  const dynamic = applied.filter((tx) => tx.dynamic_sha256 !== empty);
  assert(dynamic.length > 0, "scene-inline has dynamic meshes");
  assert(dynamic.length < applied.length, "scene-inline has static states");
  assert(
    new Set(dynamic.map((tx) => tx.dynamic_sha256)).size >= 2,
    "a changed dynamic body changes the digest",
  );
  const meshes =
    rec.transactions.find((tx) => tx.seq === dynamic[0]?.seq)?.state.meshes ??
    [];
  assert(
    resolvedDynamicDigest(meshes) ===
      resolvedDynamicDigest([...meshes].reverse()),
    "mesh order does not change the digest",
  );

  const matching = dynamicAppliedProblems(rec, applied);
  assert(
    matching.problems.length === 0 &&
      matching.compared === rec.transactions.length,
    "matching digests pass for every sequence",
  );
  const wrongSeq = dynamic[0]?.seq;
  const wrong = dynamicAppliedProblems(
    rec,
    applied.map((tx) =>
      tx.seq === wrongSeq ? { ...tx, dynamic_sha256: empty } : tx,
    ),
  );
  assert(
    wrong.problems.length === 1 &&
      wrong.problems[0].startsWith(`seq ${wrongSeq}:`),
    "a differing digest fails at its sequence",
  );
  const missing = dynamicAppliedProblems(
    rec,
    applied.map(({ seq, frame, dynamic_sha256 }, i) =>
      i === 0 ? { seq, frame } : { seq, frame, dynamic_sha256 },
    ),
  );
  assert(missing.problems.length === 1, "a missing digest fails");
}

{
  const frameMap = (frames: number[]) =>
    new Map(frames.map((frame, i) => [frame, i + 1]));
  const a = frameMap([1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);
  const b = frameMap([1, 2, 3, 5, 6, 7, 8, 9, 10, 11]);
  const frames = sharedFrames([a, b], 3);
  assert(frames.length === 3, "frame selection respects the limit");
  assert(!frames.includes(4) && !frames.includes(11), "only shared frames");
  assert(
    frames.at(-1) === 10,
    "frame selection includes the last shared frame",
  );
  assert(
    JSON.stringify(sharedFrames([frameMap([1, 2]), frameMap([2, 3])], 6)) ===
      "[2]",
    "frame selection returns every shared frame when below the limit",
  );
}

console.log(
  `\nself-test-gate8-w11-native: ${assertions - failures}/${assertions} assertions passed`,
);
process.exit(failures === 0 ? 0 : 1);

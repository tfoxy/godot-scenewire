import assert from "node:assert/strict";
import { mkdirSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import sharp from "../../../packages/browser-harness/src/sharp";
import {
  checkClientLifecycles,
  checkClientSoak,
} from "../lib/gate8-client-lifecycle-checks";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const root = makeSelfTestTempDir("gate8-client-lifecycle");
const hidden = {
  applied: [
    { connection: 1, seq: 7, at: 99 },
    { connection: 1, seq: 8, at: 2101 },
    { connection: 1, seq: 9, at: 2102 },
  ],
  connections: 1,
  start: 100,
  end: 2100,
  resumed: true,
};

function send(frame: number, seq: number, coalesced = 0) {
  return {
    frame,
    sent: { seq, encoding: seq === 1 ? "full" : "patch" },
    coalesced,
  };
}

const updates = Array.from({ length: 28 }, (_, i) => ({
  frame: i * 30,
  op: i === 0 ? "texture_2d_create" : "texture_2d_update",
  kind: "image",
  id: 2,
  version: i + 1,
  hash: (i + 1).toString(16).padStart(64, "0"),
}));
const imageFree = {
  frame: 840,
  op: "free",
  kind: "image",
  id: 2,
  version: 29,
  hash: null,
};
const shaderFree = {
  frame: 540,
  op: "free",
  kind: "shader",
  id: 2,
  version: 1,
  hash: "shader",
};
const get = (frame: number, i: number, method = "GET") => ({
  frame,
  op: "http-get",
  kind: null,
  id: null,
  version: null,
  hash: updates[i].hash,
  method,
});

type Scenario = "hidden-2s" | "hidden-30s" | "frozen-30s" | "reload";
async function judge(
  scenario: Scenario,
  resources: object[],
  picture: "match" | "different" | "missing" = "match",
  completion: "ok" | "failed" | "missing-end" | "timeout" = "ok",
) {
  const dir = join(root, "g8lc", scenario);
  const refs = join(root, "g8lc/reference/shots");
  const receiver = join(dir, "receiver");
  rmSync(dir, { recursive: true, force: true });
  for (const path of ["host/evidence", "host/tap", "receiver"])
    mkdirSync(join(dir, path), { recursive: true });
  mkdirSync(refs, { recursive: true });
  const jsonl = (file: string, rows: object[]) =>
    writeFileSync(
      join(dir, file),
      rows.map((row) => JSON.stringify(row)).join("\n"),
    );
  const frozen = scenario === "frozen-30s";
  const long = scenario.endsWith("30s");
  const reload = scenario === "reload";
  const frame = reload ? 667 : long ? 2228 : 548;
  const shot = { seq: reload ? 3 : 9, connection: 1, frame };
  const lifecycle = reload
    ? {
        before: { connections: 1, applied: [hidden.applied[0]] },
        after: {
          connections: 1,
          applied: [
            { connection: 1, seq: 1, at: 100 },
            { connection: 1, seq: 3, at: 120 },
          ],
        },
        shot,
      }
    : frozen
      ? {
          ...hidden,
          end: 30100,
          connections: 2,
          applied: [
            hidden.applied[0],
            { connection: 2, seq: 1, at: 30101 },
            { connection: 2, seq: 2, at: 30102 },
          ],
          statuses: [
            { kind: "reconnecting" },
            completion === "failed"
              ? { kind: "failed", detail: "replacement stream failed" }
              : { kind: completion === "timeout" ? "streaming" : "ended" },
          ],
          completionTimedOut: completion === "timeout",
        }
      : {
          ...hidden,
          ...(long && {
            end: 30100,
            applied: [
              hidden.applied[0],
              { ...hidden.applied[1], at: 30101 },
              { ...hidden.applied[2], at: 30102 },
            ],
          }),
          ...(long ? {} : { shot }),
        };
  writeFileSync(join(dir, "host/exit-code.txt"), "0\n");
  writeFileSync(join(receiver, "exit-code.txt"), "0\n");
  writeFileSync(
    join(receiver, "client-check.json"),
    JSON.stringify({
      provenance: { ok: true },
      page_harness_inputs: [],
      lifecycle,
    }),
  );
  jsonl(
    "host/tap/live-1.jsonl",
    reload
      ? [send(607, 7), { frame: 608, event: "close" }]
      : frozen
        ? [send(427, 7), { frame: 428, event: "close" }]
        : [
            send(427, 7),
            send(428, 8),
            send(frame, 9, 1),
            { frame: frame + 1, event: "ack", seq: 9, stage: "applied" },
          ],
  );
  if (reload)
    jsonl("host/tap/live-2.jsonl", [
      { frame: 616, event: "open" },
      send(617, 1),
      send(frame, 3),
    ]);
  if (frozen)
    jsonl("host/tap/live-2.jsonl", [
      { frame: frame - 1, event: "open" },
      send(frame, 1),
      send(frame + 1, 2),
      ...(completion === "missing-end" ? [] : [{ frame: 3180, event: "end" }]),
    ]);
  jsonl("host/evidence/resources.jsonl", resources);
  const png = (r: number, path: string) =>
    sharp({
      create: {
        width: 1,
        height: 1,
        channels: 4,
        background: { r, g: 0, b: 0, alpha: 1 },
      },
    })
      .png()
      .toFile(path);
  if (!long) {
    await png(20, join(refs, `frame-${frame}.png`));
    if (picture !== "missing")
      await png(picture === "match" ? 21 : 22, join(receiver, "lifecycle.png"));
  }
  const result = (await checkClientLifecycles(root)).find(
    (row) => row.id === `client-lifecycle-${scenario}`,
  );
  assert(result);
  return result;
}

async function judgeSoak(budget: number) {
  const dir = join(root, "g8soak", "soak-scene");
  for (const path of ["host", "receiver"]) {
    mkdirSync(join(dir, path), { recursive: true });
    writeFileSync(join(dir, path, "exit-code.txt"), "0\n");
  }
  writeFileSync(
    join(dir, "receiver/client-check.json"),
    JSON.stringify({
      provenance: { ok: true },
      page_harness_inputs: [],
      measurement: {
        timeline: [0, 60_000, 360_000].map((t_ms) => ({
          t_ms,
          stats: { applied: t_ms / 1000 + 1 },
          residency: {
            budget_bytes: budget,
            bytes: 164_177,
            gl_texture_bytes: 0,
            pinned_bytes: 0,
            evictions: t_ms / 1000,
            wasm_heap_bytes: 16 * 2 ** 20,
          },
        })),
      },
    }),
  );
  const result = (await checkClientSoak(root)).find(
    (row) => row.id === "client-soak-scene",
  );
  assert(result);
  return result;
}

let passed = 0;
let failures = 0;
async function test(
  name: string,
  expected: boolean,
  result: Awaited<ReturnType<typeof judge>>,
  detail: RegExp,
) {
  try {
    assert.equal(result.passed, expected, result.detail);
    assert.match(result.detail ?? "", detail);
    passed++;
    console.log(`PASS ${name}`);
  } catch (error) {
    failures++;
    console.error(`FAIL ${name}: ${error}`);
  }
}

try {
  const freed = [...updates, imageFree];
  await test(
    "replacement stream ends successfully",
    true,
    await judge("frozen-30s", freed),
    /connection 2 sent end at host frame 3180 and the client ended/,
  );
  await test(
    "terminal client failure after successful recovery",
    false,
    await judge("frozen-30s", freed, "match", "failed"),
    /replacement stream failed/,
  );
  await test(
    "successful client status without a connection 2 end record",
    false,
    await judge("frozen-30s", freed, "match", "missing-end"),
    /connection 2 has no end record/,
  );
  await test(
    "completion times out after successful recovery",
    false,
    await judge("frozen-30s", freed, "match", "timeout"),
    /timed out waiting for connection 2 to end/,
  );
  await test(
    "image freed, no stale GETs",
    true,
    await judge("hidden-30s", freed),
    /TEXA freed at frame 840/,
  );
  await test(
    "stale image GET after recovery",
    false,
    await judge("hidden-30s", [...freed, shaderFree, get(2229, 20)]),
    /GETs.*TEXA/,
  );
  await test(
    "shader free cannot stand in for TEXA",
    false,
    await judge("hidden-30s", [...updates, shaderFree]),
    /TEXA.*free/,
  );
  const survives = [...updates, shaderFree];
  await test(
    "latest TEXA version only",
    true,
    await judge("hidden-2s", [...survives, get(549, 18)]),
    /latest TEXA version 19/,
  );
  await test(
    "older TEXA version fetched",
    false,
    await judge("hidden-2s", [...survives, get(547, 17)]),
    /latest TEXA version 19/,
  );
  await test(
    "latest TEXA version fetched twice",
    false,
    await judge("hidden-2s", [...survives, get(548, 18), get(549, 18)]),
    /2 GETs/,
  );
  const warm = [get(607, 0), get(616, 0, "OPTIONS")];
  await test(
    "warm reload with matching pixels",
    true,
    await judge("reload", warm),
    /0 repeated GETs.*shot.*matches/,
  );
  await test(
    "warm reload with a repeated GET",
    false,
    await judge("reload", [...warm, get(616, 0)]),
    /1 repeated GETs/,
  );
  await test(
    "reload with a missing shot",
    false,
    await judge("reload", warm, "missing"),
    /missing.*shot/,
  );
  await test(
    "reload with differing pixels",
    false,
    await judge("reload", warm, "different"),
    /1 px differ/,
  );
  await test(
    "in-window recovery with differing pixels",
    false,
    await judge("hidden-2s", [...survives, get(549, 18)], "different"),
    /1 px differ/,
  );
  await test(
    "in-window recovery with a missing shot",
    false,
    await judge("hidden-2s", survives, "missing"),
    /missing.*shot/,
  );
  await test(
    "browser soak with its one MiB budget",
    true,
    await judgeSoak(1 << 20),
    /164177 B adjusted peak residency/,
  );
  await test(
    "browser soak with the native receiver's 256 KiB budget",
    false,
    await judgeSoak(1 << 18),
    /missing six-minute browser playback or memory samples/,
  );
} finally {
  removeSelfTestTempDir(root);
}
console.log(`gate8-client-lifecycle: ${passed} passed, ${failures} failed`);
process.exitCode = failures ? 1 : 0;

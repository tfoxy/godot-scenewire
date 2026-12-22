#!/usr/bin/env -S pnpm exec tsx --conditions=development

// Self-test for gate 8's g8astc checks (lib/gate8-astc-checks.ts) and its client's payload selection
// (lib/astc-live-client.ts): an honest log passes, one mutation per fault fails its own predicate, and
// an empty evidence tree fails every check without throwing.
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/test/self-test-gate8-astc.ts

import { readFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import {
  type AstcClientLog,
  type AstcRow,
  selectPayload,
} from "../lib/astc-live-client";
import {
  type G8astcExpected,
  type G8astcTexture,
  type HttpLine,
  predCold,
  predNoDecodedGet,
  predOpacity,
  predSettled,
  runG8astc,
} from "../lib/gate8-astc-checks";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

let assertions = 0;
let failures = 0;
function assert(ok: boolean, what: string): void {
  assertions++;
  if (!ok) {
    failures++;
    console.error(`FAIL ${what}`);
  }
}

const here = dirname(fileURLToPath(import.meta.url));
const ex = JSON.parse(
  readFileSync(join(here, "../../fixtures/gate8-astc/expected.json"), "utf8"),
) as G8astcExpected;

// selection
const h = (c: string) => c.repeat(64);
const bc = {
  encoding: "block" as const,
  hash: h("b"),
  payload_bytes: 1,
  format: "DXT1",
  params: null,
};
const made = {
  encoding: "astc" as const,
  hash: h("a"),
  payload_bytes: 1,
  format: "ASTC_4x4",
  params: ex.params,
};
const entry = { hash: h("d"), width: 16, height: 16, variants: [bc] };
const offer = ["block", "astc", "decoded"];
const pending = { ...entry, pending: "astc" as const };
assert(
  selectPayload(pending, offer, ["s3tc", "astc"])?.encoding === "block",
  "an uploadable block wins over a pending ASTC",
);
assert(
  selectPayload(pending, offer, ["astc"]) === null &&
    selectPayload({ ...pending, width: 15 }, offer, ["s3tc", "astc"]) === null,
  "a pending ASTC selects nothing when the block is unusable",
);
assert(
  selectPayload({ ...entry, variants: [bc, made] }, offer, ["astc"])?.hash ===
    h("a"),
  "a listed ASTC is taken",
);
assert(
  selectPayload(pending, ["block", "decoded"], ["none"])?.encoding ===
    "decoded",
  "a viewer without the offer reads the decoded body",
);

// logs
function honest(): { log: AstcClientLog; http: HttpLine[] } {
  const log: AstcClientLog = {
    encodings: "block,astc,decoded",
    gpu_formats: "astc",
    delivery: null,
    rows: [],
    hints: [],
    fetches: [],
    transactions: 3,
    end: true,
    fatal: null,
  };
  ex.textures.forEach((t, i) => {
    const row = (seq: number, over: Partial<AstcRow>): AstcRow => ({
      seq,
      frame: seq,
      id: i + 1,
      version: 1,
      status: "ok",
      kind: "image",
      width: t.width,
      height: t.height,
      hash: `decoded-${t.name}`,
      pending: false,
      variants: [],
      ...over,
    });
    log.rows.push(row(1, { pending: t.astc }));
    if (t.until_version !== undefined) {
      log.rows.push(row(2, { version: 2, hash: "decoded-2" }));
    } else if (t.astc) {
      log.rows.push(row(2, { variants: ["astc"] }));
    }
    const take = (encoding: string, hash: string) =>
      log.fetches.push({
        hash,
        encoding,
        texture: i + 1,
        version: 1,
        status: 200,
        sha_ok: true,
        coding: null,
      });
    if (!t.astc) take("decoded", `decoded-${t.name}`);
    else if (t.until_version !== undefined) take("decoded", "decoded-2");
    else take("astc", `astc-${t.name}`);
  });
  const http = log.fetches.map((f) => ({
    op: "http-get",
    hash: f.hash,
    http_status: 200,
  }));
  return { log, http };
}
{
  const { log, http } = honest();
  assert(
    predCold(ex, log).length === 0 &&
      predSettled(ex, log).length === 0 &&
      predNoDecodedGet(ex, [log], http).length === 0,
    "the honest log passes",
  );
  assert(
    predNoDecodedGet(
      ex,
      [log],
      [...http, { op: "http-get", hash: "decoded-glass", http_status: 200 }],
    ).length === 1,
    "a decoded GET of an eligible texture fails",
  );
  assert(
    predNoDecodedGet(ex, [log], http.slice(1)).length > 0,
    "a fetch missing from the host's log fails",
  );
}
const mutated = (f: (rows: AstcRow[]) => void): AstcClientLog => {
  const { log } = honest();
  f(log.rows);
  return log;
};
assert(
  predCold(
    ex,
    mutated((rows) => {
      rows[0].pending = false;
    }),
  ).length === 1,
  "a cold texture without its key fails",
);
assert(
  predCold(
    ex,
    mutated((rows) => {
      for (const r of rows) if (r.width === 64) r.pending = true;
    }),
  ).length === 1,
  "a key on an ineligible texture fails",
);
assert(
  predSettled(
    ex,
    mutated((rows) => {
      rows.splice(1, 1);
    }),
  ).length === 2,
  "a key nothing settles fails",
);

// opacity: 64x32, 4x4 cells, the first block's left half proven
const t: G8astcTexture = {
  name: "t",
  width: 128,
  height: 32,
  astc: true,
  opaque: "left-quarter",
};
const header = [0x47, 0x4f, 0x4d, 0x31, 13, 10, 26, 10];
const map = (flags: number, ...rest: number[]) =>
  Uint8Array.from([...header, 128, 0, 0, 0, 32, 0, 0, 0, 2, flags, ...rest]);
assert(predOpacity(t, map(0, 1)).length === 0, "a correct proof passes");
assert(predOpacity(t, map(1)).length === 1, "a wrong opaque proof fails");
assert(predOpacity(t, map(2)).length === 1, "a missing proof fails");
assert(
  predOpacity(t, map(0, 3, ...Array<number>(8).fill(0x0f)))[0]?.includes(
    "not proven",
  ) === true,
  "a half proven block reads its mask",
);

const root = makeSelfTestTempDir(join(tmpdir(), "self-test-gate8-astc-"));
const empty = await runG8astc(root, ex);
assert(
  empty.checks.length === 8 && empty.checks.every((c) => !c.passed),
  "an empty tree fails every check",
);
removeSelfTestTempDir(root);

if (failures > 0) {
  console.error(
    `self-test-gate8-astc: ${failures} of ${assertions} assertion(s) failed`,
  );
  process.exit(1);
}
console.log(
  `self-test-gate8-astc: ${assertions}/${assertions} assertions passed`,
);

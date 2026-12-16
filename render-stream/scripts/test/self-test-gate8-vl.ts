#!/usr/bin/env -S pnpm exec tsx --conditions=development

// Self-test for gate 8's g8vl checks (lib/gate8-vl-checks.ts, VS4: render-stream/24 live to a
// browser receiver, the client's `viewports` option) on synthetic evidence: the run, surface-counter
// and shot judgements of vp-live and vp-client-off (each passes on honest evidence and fails on every
// sabotage it names: a leg that did not run, the wrong protocol, a missing end record, a client that
// ignored the option, an on leg that skipped a surface, a final shot that differs from the reference
// in an exact region or in size, an off leg that still drew a surface or changed content no surface
// feeds), the committed expected.json's client_off block against its reference regions, and the group
// on an empty tree and on a written one (PNG shots, applied.json, exit codes), where nothing throws.
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/test/self-test-gate8-vl.ts

import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";
import "../lib/node-hash";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";
import sharp from "../../../packages/browser-harness/src/sharp";
import {
  clientOffShotProblems,
  liveSurfaceProblems,
  offSurfaceProblems,
  referenceShotProblems,
  runG8vl,
  runProblems,
  type VlExpected,
} from "../lib/gate8-vl-checks";

const SCRIPT_DIR = dirname(fileURLToPath(import.meta.url));
const EXPERIMENT_DIR = join(SCRIPT_DIR, "..", "..");

let failures = 0;
let assertions = 0;
function expect(ok: boolean, what: string): void {
  assertions++;
  if (!ok) {
    failures++;
    console.error(`FAIL: ${what}`);
  }
}
const some = (ps: string[], re: RegExp) => ps.some((p) => re.test(p));

const ex = JSON.parse(
  readFileSync(
    join(EXPERIMENT_DIR, "fixtures", "viewport-scene", "expected.json"),
    "utf8",
  ),
) as VlExpected;
const ref = ex.reference;
const off = ex.client_off;
if (!ref || !off)
  throw new Error("expected.json lacks reference or client_off");

// --- the committed client_off block ----------------------------------------------------------------
{
  const names = new Set(ref.regions.map((r) => r.name).concat("rest"));
  expect(
    [...off.differs, ...off.same].every((n) => names.has(n)),
    "client_off names only reference regions (or rest)",
  );
  expect(
    off.differs.every(
      (n) => ref.regions.find((r) => r.name === n)?.class === "exact",
    ),
    "every differs region is exact in the reference (a banded or excluded one proves nothing)",
  );
  expect(
    off.differs.every((n) => !off.same.includes(n)),
    "no region is both differs and same",
  );
}

// --- runProblems ----------------------------------------------------------------------------------
const goodApplied = {
  schema: "render-stream-client-check/1",
  subprotocol: "render-stream.24",
  ended: true,
  first_frame: true,
};
expect(
  runProblems("on", "0", "0", goodApplied).length === 0,
  "runProblems: an honest leg has no problem",
);
expect(
  some(runProblems("on", "1", "0", goodApplied), /host: exit 1/),
  "runProblems: a host that failed",
);
expect(
  some(
    runProblems("on", "0", undefined, goodApplied),
    /receiver: exit missing/,
  ),
  "runProblems: a receiver that left no exit code",
);
expect(
  some(
    runProblems("on", "0", "0", { ...goodApplied, schema: "other" }),
    /no production client report/,
  ),
  "runProblems: a native (not browser) receiver",
);
expect(
  some(
    runProblems("on", "0", "0", {
      ...goodApplied,
      subprotocol: "render-stream.invalid",
    }),
    /expected render-stream\.24/,
  ),
  "runProblems: the wrong protocol",
);
expect(
  some(
    runProblems("on", "0", "0", { ...goodApplied, ended: false }),
    /no end record/,
  ),
  "runProblems: no end record",
);
expect(
  some(runProblems("on", "0", "0", null), /no production client report/),
  "runProblems: no client-check.json",
);

// --- surface counters -----------------------------------------------------------------------------
const onS = {
  viewports: true,
  surfacesRendered: 5,
  surfacesSkipped: 0,
  surfacesUnchanged: 3,
  surfacesAllocated: 6,
  surfacePixels: 100000,
};
const offS = {
  viewports: false,
  surfacesRendered: 0,
  surfacesSkipped: 9,
  surfacesUnchanged: 0,
  surfacesAllocated: 0,
  surfacePixels: 0,
};
expect(liveSurfaceProblems(onS).length === 0, "live counters: honest on leg");
expect(
  some(liveSurfaceProblems(offS), /expected on/) &&
    some(liveSurfaceProblems(offS), /surfacesRendered 0/),
  "live counters: an off-built core on the on leg fails",
);
expect(
  some(
    liveSurfaceProblems({ ...onS, surfacesSkipped: 1 }),
    /surfacesSkipped 1/,
  ),
  "live counters: a skipped surface with viewports on",
);
expect(
  some(liveSurfaceProblems(undefined), /no surface stats/),
  "live counters: no block",
);
expect(offSurfaceProblems(offS).length === 0, "off counters: honest off leg");
expect(
  some(offSurfaceProblems(onS), /expected off/) &&
    some(offSurfaceProblems(onS), /surfacesRendered 5/),
  "off counters: a client that ignored the option fails",
);
expect(
  some(
    offSurfaceProblems({ ...offS, surfacesSkipped: 0 }),
    /did not reach the core/,
  ),
  "off counters: nothing skipped means the option never reached the core",
);
expect(
  some(
    offSurfaceProblems({ ...offS, surfacesAllocated: 2 }),
    /surfacesAllocated 2/,
  ),
  "off counters: an allocated target with viewports off",
);

// --- shots ----------------------------------------------------------------------------------------
const W = 640;
const H = 360;
function shot(paint: (x: number, y: number) => [number, number, number]) {
  const data = new Uint8Array(W * H * 4);
  for (let y = 0; y < H; y++)
    for (let x = 0; x < W; x++) {
      const [r, g, b] = paint(x, y);
      const i = (y * W + x) * 4;
      data[i] = r;
      data[i + 1] = g;
      data[i + 2] = b;
      data[i + 3] = 255;
    }
  return { data, width: W, height: H };
}
const region = (name: string) => {
  const r = ref.regions.find((q) => q.name === name);
  if (!r) throw new Error(`no region ${name}`);
  return r.rect;
};
const inside = (rect: number[], x: number, y: number) =>
  x >= rect[0] &&
  y >= rect[1] &&
  x < rect[0] + rect[2] &&
  y < rect[1] + rect[3];
const BG: [number, number, number] = [10, 20, 30];
const FILL: [number, number, number] = [200, 100, 50];
// The picture a surface-drawing client shows: every `differs` region filled; `anim` red.
const drawn = (x: number, y: number): [number, number, number] => {
  for (const n of off.differs) if (inside(region(n), x, y)) return FILL;
  if (inside(region("anim"), x, y)) return [230, 50, 50];
  return BG;
};
// The picture with viewports off: the surface regions show what is behind them.
const bare = (x: number, y: number): [number, number, number] =>
  inside(region("anim"), x, y) ? [230, 50, 50] : BG;
const onShot = shot(drawn);
const offShot = shot(bare);
{
  const r = referenceShotProblems("on", shot(drawn), shot(drawn), ref);
  expect(r.problems.length === 0, "reference: identical shots pass");
  const broken = shot((x, y) =>
    inside(region("draw"), x, y) && x < 20 ? [0, 0, 0] : drawn(x, y),
  );
  const bad = referenceShotProblems("on", broken, shot(drawn), ref);
  expect(
    some(bad.problems, /draw: \d+ px over 1/),
    "reference: an exact region off by a lot fails",
  );
  const accum = region("accum");
  const inBand = shot((x, y) =>
    inside(accum, x, y) ? [255, 255, 255] : drawn(x, y),
  );
  expect(
    referenceShotProblems("on", inBand, shot(drawn), ref).problems.length === 0,
    "reference: a banded region's difference is reported, not failed",
  );
  const small = { data: new Uint8Array(4 * 4 * 4), width: 4, height: 4 };
  expect(
    some(
      referenceShotProblems("on", small, shot(drawn), ref).problems,
      /4x4 against/,
    ),
    "reference: a shot of another size fails",
  );
}
{
  expect(
    clientOffShotProblems(offShot, onShot, ref, off).problems.length === 0,
    "client-off: surfaces gone, the rest unchanged passes",
  );
  const stillDrawn = clientOffShotProblems(onShot, onShot, ref, off);
  expect(
    some(stillDrawn.problems, /draw: only 0 px differ/),
    "client-off: a surface still drawn fails",
  );
  const disturbed = shot((x, y) =>
    inside(region("anim"), x, y) ? [0, 0, 255] : bare(x, y),
  );
  expect(
    some(
      clientOffShotProblems(disturbed, onShot, ref, off).problems,
      /anim: \d+ px differ/,
    ),
    "client-off: content no surface feeds changed fails",
  );
  const noise = shot((x, y) =>
    x === 639 && y === 359 ? [255, 255, 255] : bare(x, y),
  );
  expect(
    some(
      clientOffShotProblems(noise, onShot, ref, off).problems,
      /rest: 1 px differ/,
    ),
    "client-off: one pixel of the rest changing fails",
  );
}

// --- the group, on an empty and a written tree -----------------------------------------------------
const tmp = makeSelfTestTempDir(join(tmpdir(), "self-test-gate8-vl-"));
async function png(
  path: string,
  s: { data: Uint8Array; width: number; height: number },
) {
  mkdirSync(dirname(path), { recursive: true });
  await sharp(Buffer.from(s.data), {
    raw: { width: s.width, height: s.height, channels: 4 },
  })
    .png()
    .toFile(path);
}
async function writeLeg(
  g: string,
  name: string,
  s: { data: Uint8Array; width: number; height: number },
  surfaces: typeof onS,
  extra: { recvExit?: string; protocol?: string; account?: string } = {},
) {
  const d = join(g, name);
  mkdirSync(join(d, "host", "evidence"), { recursive: true });
  mkdirSync(join(d, "receiver"), { recursive: true });
  writeFileSync(join(d, "host", "exit-code.txt"), "0\n");
  // VS5: the host's own account, as honest as its file twin's (expected.json account)
  const want =
    ex.account[
      extra.account ??
        {
          late: "late",
          rendered: "born-rendered",
          "late-rendered": "late-rendered",
        }[name] ??
        "born"
    ];
  writeFileSync(
    join(d, "host", "evidence", "result.json"),
    JSON.stringify({
      stream: {
        gate8: {
          viewports: { ...want.viewports, ...want.min },
          adopt_stats: want.adopt_stats ?? undefined,
        },
      },
    }),
  );
  writeFileSync(
    join(d, "receiver", "exit-code.txt"),
    `${extra.recvExit ?? "0"}\n`,
  );
  writeFileSync(
    join(d, "receiver", "client-check.json"),
    JSON.stringify({
      ...goodApplied,
      subprotocol: extra.protocol ?? goodApplied.subprotocol,
      viewports: surfaces.viewports ? "on" : "off",
      stats: { ...surfaces, resources: { temporary: 0 } },
    }),
  );
  await png(join(d, "receiver", "final.png"), s);
}
function writeOriginLeg(g: string, name: string, match = true) {
  const refused = name === "origin-refused";
  const host = join(g, name, "host");
  const evidence = join(host, "evidence");
  const receiver = join(g, name, "receiver");
  const origin = "http://127.0.0.1:12345";
  mkdirSync(evidence, { recursive: true });
  mkdirSync(receiver, { recursive: true });
  const write = (dir: string, file: string, value: unknown) =>
    writeFileSync(join(dir, file), JSON.stringify(value));
  writeFileSync(join(host, "exit-code.txt"), "0\n");
  writeFileSync(join(receiver, "exit-code.txt"), refused ? "1\n" : "0\n");
  write(evidence, "live.json", {
    allowed_origins: [refused ? "http://127.0.0.1:1" : origin],
    listener_sabotage: refused ? null : "no-cors",
  });
  if (refused) {
    writeFileSync(
      join(host, "stdout.log"),
      `live: 403 origin ${origin} /render-stream\n`,
    );
    write(evidence, "live-summary.json", {
      connections: [],
      resources: { origin_rejected: 1 },
    });
  } else {
    write(evidence, "resources.jsonl", {
      op: "http-get",
      http_status: 200,
      hash: "first-texture",
    });
  }
  write(receiver, "client-check.json", {
    ...goodApplied,
    origin,
    provenance: { ok: true },
    page_harness_inputs: [],
    ...(refused
      ? {
          subprotocol: undefined,
          first_frame: false,
          ended: false,
          socket_errors: [
            match ? "Unexpected response code: 403" : "Connection refused",
          ],
          statuses: [{ kind: "failed", reason: "live-connect-failed" }],
        }
      : {
          stats: {
            resources: {
              recent: [
                {
                  hash: match ? "first-texture" : "another-texture",
                  seq: 1,
                  status: null,
                  reason: "temporary",
                  detail: "TypeError: Failed to fetch",
                },
              ],
            },
          },
        }),
  });
}
try {
  const empty = await runG8vl(tmp, ex);
  expect(
    empty.checks.map((c) => c.id).join() ===
      "vp-live,vp-live-late,vp-live-rendered,vp-live-late-rendered,vp-client-off,vp-sabotage-viewports-on,origin-refused,sabotage-no-cors" &&
      empty.checks.every((c) => !c.passed),
    "empty tree: every check fails (evidence missing), nothing throws",
  );
  const g = join(tmp, "g8vl");
  mkdirSync(join(g, "reference", "capture", "shots"), { recursive: true });
  writeFileSync(
    join(g, "reference", "capture", "steps.jsonl"),
    '{"step":0}\n{"step":1}\n{"step":2}\n{"step":3}\n',
  );
  await png(join(g, "reference", "capture", "shots", "step-3.png"), onShot);
  for (const name of ["on", "late", "rendered", "late-rendered"])
    await writeLeg(g, name, onShot, onS);
  await writeLeg(g, "client-off", offShot, offS);
  await writeLeg(g, "sabotage-viewports-on", onShot, onS);
  for (const name of ["origin-refused", "sabotage-no-cors"]) {
    writeOriginLeg(g, name, false);
    const bad = await runG8vl(tmp, ex);
    expect(
      bad.checks.find((c) => c.id === name)?.passed === false,
      `${name} requires matching host and client evidence`,
    );
    writeOriginLeg(g, name);
  }
  const ok = await runG8vl(tmp, ex);
  expect(
    ok.checks.every((c) => c.passed),
    `written tree: honest evidence passes (${ok.checks.map((c) => `${c.id}:${c.status}`).join(", ")})`,
  );
  // sabotage: the off leg is built with viewports on and draws everything
  await writeLeg(g, "client-off", onShot, onS);
  const bad = await runG8vl(tmp, ex);
  const byId = new Map(bad.checks.map((c) => [c.id, c]));
  expect(
    byId.get("vp-live")?.passed === true &&
      byId.get("vp-client-off")?.passed === false,
    "an off leg that ignored the option fails vp-client-off only",
  );
  // sabotage: the on leg spoke /13
  await writeLeg(g, "client-off", offShot, offS);
  await writeLeg(g, "on", onShot, onS, { protocol: "render-stream.invalid" });
  const wrong = await runG8vl(tmp, ex);
  expect(
    wrong.checks.find((c) => c.id === "vp-live")?.passed === false,
    "an on leg that spoke /13 fails vp-live",
  );
  await writeLeg(g, "on", onShot, onS);
  // VS5 sabotage: the late host armed at birth (its account is born's: nothing adopted)
  await writeLeg(g, "late", onShot, onS, { account: "born" });
  const born = await runG8vl(tmp, ex);
  const failed = (r: typeof born) =>
    r.checks
      .filter((c) => !c.passed)
      .map((c) => c.id)
      .join();
  expect(
    failed(born) === "vp-live-late",
    `a late host that adopted nothing fails vp-live-late only (${failed(born)})`,
  );
  await writeLeg(g, "late", onShot, onS);
  // VS5 sabotage: the rendered leg's receiver drew no surface (its shot is the off leg's)
  await writeLeg(g, "rendered", offShot, onS);
  const undrawn = await runG8vl(tmp, ex);
  expect(
    failed(undrawn) === "vp-live-rendered",
    `a rendered leg whose surfaces are missing from its shot fails vp-live-rendered only (${failed(undrawn)})`,
  );
  await writeLeg(g, "rendered", onShot, onS);
  // VS5: a late leg's shot without the popup passes (reference.late), a born leg's fails
  const noPopup = {
    data: onShot.data.slice(),
    width: onShot.width,
    height: onShot.height,
  };
  // the popup Window at the last step (moved at K+24): 120x60 at (492,282)
  for (let y = 282; y < 282 + 60; y++)
    for (let x = 492; x < 492 + 120; x++)
      noPopup.data[(y * noPopup.width + x) * 4] ^= 0x80;
  await writeLeg(g, "late", noPopup, onS);
  await writeLeg(g, "on", noPopup, onS);
  const residue = await runG8vl(tmp, ex);
  expect(
    failed(residue) === "vp-live",
    `a popup missing from the shot fails the born leg only, the late leg excuses it (${failed(residue)})`,
  );
  await writeLeg(g, "late", onShot, onS);
  await writeLeg(g, "on", onShot, onS);
  // VS5 sabotage: the late-rendered host's proxies bound by no render-target RID (headless-like)
  await writeLeg(g, "late-rendered", onShot, onS, { account: "late" });
  const norid = await runG8vl(tmp, ex);
  expect(
    failed(norid) === "vp-live-late-rendered",
    `a late-rendered host with no RID-bound proxy fails vp-live-late-rendered only (${failed(norid)})`,
  );
} finally {
  removeSelfTestTempDir(tmp);
}

if (failures > 0) {
  console.error(
    `self-test-gate8-vl: ${failures} of ${assertions} assertion(s) failed`,
  );
  process.exitCode = 1;
} else {
  console.log(`self-test-gate8-vl: ${assertions} assertions passed`);
}

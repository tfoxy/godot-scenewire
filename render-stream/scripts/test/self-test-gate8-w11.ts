#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Self-test for gate 8's g8w11 checks (lib/gate8-w11-checks.ts, W11b) on golden payloads and
// synthetic recordings, each helper with a passing and a failing case.
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/test/self-test-gate8-w11.ts
//
// 1. rebuildGrm1: every golden-24 GRM1 payload's body, rebuilt, is the payload byte for byte.
// 2. carriedEqualsNamesProblems: records equal to inline(T) \ inline(B) pass; a missing, an extra
//    and a re-ordered record each fail; an out-of-band hash is never expected.
// 3. resendOnReturn: a hash that leaves and returns, carried twice, passes; carried once (the
//    keep-carried shape) fails; a stream where nothing returns fails (it proves nothing).
// 4. dynClassifyProblems: a mesh changed at frames 10 and 12 must be first dynamic at 12 (K = 4);
//    dynamic at 11, at 13, never, or changed 5 frames apart and dynamic all fail; under `off` any
//    dynamic mesh fails; a demotion fails.
// 5. dynWireProblems: bodies equal to the hook log's hashes pass, a stale one fails.
//
// Exits non-zero if any assertion fails.

import { mkdir, readdir, readFile, rm, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

import type { ResourceLine } from "../lib/gate2-checks";
import {
  carriedEqualsNamesProblems,
  type DynamicTrace,
  dynClassifyProblems,
  dynWireProblems,
  rebuildGrm1,
  resendOnReturn,
} from "../lib/gate8-w11-checks";
import { runG8w11Coding } from "../lib/gate8-w11t-checks";
import type { ResolvedRecording } from "../lib/render-stream-2";
import { decodeMeshPayload } from "../lib/render-stream-mesh";

import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const HERE = dirname(fileURLToPath(import.meta.url));
const PROTOCOL = resolve(HERE, "..", "..", "protocol");

let assertions = 0;
let failures = 0;
function expect(ok: boolean, what: string): void {
  assertions++;
  if (!ok) {
    failures++;
    console.log(`FAIL ${what}`);
  }
}

const h = (c: string) => c.repeat(64);

// A resolved recording over `states`: each a list of [hash, payload_bytes] texture names; the
// records before each seq are `records[i]`.
function recording(
  states: [string, number][][],
  records: string[][],
): ResolvedRecording {
  return {
    schema: "render-stream-11-resolved/1",
    session_id: "s",
    stream_id: "t",
    transactions: states.map((names, i) => ({
      seq: i + 1,
      frame: i + 1,
      encoding: "patch",
      state: {
        textures: names.map(([hash, bytes], k) => ({
          id: k + 1,
          kind: "image",
          status: "ok",
          hash,
          payload_bytes: bytes,
        })),
        meshes: [],
        shaders: [],
      },
    })),
    resources: records.flatMap((list, i) =>
      list.map((hash) => ({
        hash,
        bytes: 1,
        record_index: 0,
        before_seq: i + 1,
      })),
    ),
  } as unknown as ResolvedRecording;
}

function meshLine(
  frame: number,
  op: string,
  id: number,
  hash: string | null,
  surface = 0,
): ResourceLine {
  return {
    frame,
    kind: "mesh",
    op,
    id,
    version: 1,
    status: "ok",
    hash,
    surface,
    outcome: "applied",
    omitted: false,
  } as unknown as ResourceLine;
}

function trace(
  frames: number[],
  dynamicAt: (frame: number) => boolean,
  hashOf = (_f: number) => h("a"),
): DynamicTrace {
  return {
    txs: frames.map((f) => ({
      seq: f,
      frame: f,
      full: false,
      dynamic: dynamicAt(f) ? new Map([[1, [hashOf(f)]]]) : new Map(),
    })),
    bodies_sent: 0,
    body_bytes: 0,
    items_patched: [],
  };
}

async function main(): Promise<void> {
  // 1. rebuildGrm1
  const dir = join(PROTOCOL, "golden-24", "sha256");
  let rebuilt = 0;
  for (const name of (await readdir(dir)).filter((n) => n.endsWith(".grm"))) {
    const bytes = new Uint8Array(await readFile(join(dir, name)));
    const d = decodeMeshPayload(bytes);
    const metaLen = new DataView(bytes.buffer, bytes.byteOffset).getUint32(
      8,
      true,
    );
    const body = bytes.subarray(12 + metaLen);
    const again = rebuildGrm1(
      {
        primitive: d.primitive,
        format: d.format,
        vertex_count: d.vertex_count,
        index_count: d.index_count,
      },
      body,
    );
    expect(
      again.length === bytes.length && again.every((b, i) => b === bytes[i]),
      `rebuildGrm1 ${name}`,
    );
    rebuilt++;
  }
  expect(rebuilt > 0, "golden-24 has GRM1 payloads");

  // 2. carriedEqualsNamesProblems
  const states: [string, number][][] = [
    [
      [h("a"), 10],
      [h("b"), 10],
      [h("f"), 9000],
    ],
    [
      [h("b"), 10],
      [h("c"), 10],
    ],
    [
      [h("a"), 10],
      [h("c"), 10],
    ],
  ];
  expect(
    carriedEqualsNamesProblems(
      recording(states, [[h("a"), h("b")], [h("c")], [h("a")]]),
      4096,
    ).length === 0,
    "L2 records pass",
  );
  expect(
    carriedEqualsNamesProblems(
      recording(states, [[h("a"), h("b")], [h("c")], []]),
      4096,
    ).length > 0,
    "a missing re-carry fails",
  );
  expect(
    carriedEqualsNamesProblems(
      recording(states, [[h("a"), h("b")], [h("c"), h("b")], [h("a")]]),
      4096,
    ).length > 0,
    "an extra record fails",
  );
  expect(
    carriedEqualsNamesProblems(
      recording(states, [[h("b"), h("a")], [h("c")], [h("a")]]),
      4096,
    ).length > 0,
    "table order is required",
  );

  // 3. resendOnReturn
  expect(
    resendOnReturn(
      recording(states, [[h("a"), h("b")], [h("c")], [h("a")]]),
      4096,
    ).problems.length === 0,
    "a returning hash carried again passes",
  );
  expect(
    resendOnReturn(recording(states, [[h("a"), h("b")], [h("c")], []]), 4096)
      .problems.length > 0,
    "keep-carried's single carry fails",
  );
  expect(
    resendOnReturn(
      recording([[[h("a"), 10]], [[h("a"), 10]]], [[h("a")], []]),
      4096,
    ).problems.length > 0,
    "nothing returning proves nothing",
  );

  // 4. dynClassifyProblems: mesh 1 built at 1, changed at 10 and 12
  const lines = [
    meshLine(1, "mesh_create_from_surfaces", 1, h("0")),
    meshLine(10, "mesh_surface_update_vertex_region", 1, h("1")),
    meshLine(12, "mesh_surface_update_vertex_region", 1, h("2")),
    meshLine(20, "mesh_surface_update_vertex_region", 1, h("3")),
  ];
  const frames = Array.from({ length: 20 }, (_, i) => i + 1);
  expect(
    dynClassifyProblems(
      trace(frames, (f) => f >= 12),
      lines,
      "auto",
      4,
    ).length === 0,
    "dynamic at the second change passes",
  );
  expect(
    dynClassifyProblems(
      trace(frames, (f) => f >= 11),
      lines,
      "auto",
      4,
    ).length > 0,
    "dynamic early fails",
  );
  expect(
    dynClassifyProblems(
      trace(frames, (f) => f >= 13),
      lines,
      "auto",
      4,
    ).length > 0,
    "dynamic late fails",
  );
  expect(
    dynClassifyProblems(
      trace(frames, () => false),
      lines,
      "auto",
      4,
    ).length > 0,
    "never dynamic fails",
  );
  expect(
    dynClassifyProblems(
      trace(frames, (f) => f >= 12 && f < 16),
      lines,
      "auto",
      4,
    ).length > 0,
    "a demotion fails",
  );
  expect(
    dynClassifyProblems(
      trace(frames, (f) => f >= 12),
      lines,
      "auto",
      1,
    ).length > 0,
    "two frames apart is not within K = 1",
  );
  expect(
    dynClassifyProblems(
      trace(frames, (f) => f >= 12),
      lines,
      "off",
      4,
    ).length > 0,
    "off: any dynamic mesh fails",
  );

  // 5. dynWireProblems
  const hashAt = (f: number) =>
    f >= 20 ? h("3") : f >= 12 ? h("2") : f >= 10 ? h("1") : h("0");
  expect(
    dynWireProblems(
      trace(frames, () => true, hashAt),
      lines,
    ).length === 0,
    "bodies equal to the hook log pass",
  );
  expect(
    dynWireProblems(
      trace(
        frames,
        () => true,
        (f) => (f >= 20 ? h("2") : hashAt(f)),
      ),
      lines,
    ).length > 0,
    "a stale body fails",
  );

  // Check the live reader against a recording and its matching host tap.
  const root = makeSelfTestTempDir(join(tmpdir(), "gate8-w11-coding-"));
  try {
    const live = join(root, "coding", "live");
    const leg = join(root, "coding", "host-off");
    const viewer = join(leg, "viewer-1");
    const host = join(leg, "host");
    const decoded = join(viewer, "decoded.rs24");
    for (const dir of [live, viewer, join(host, "evidence"), join(host, "tap")])
      await mkdir(dir, { recursive: true });
    await writeFile(join(live, "skipped-by-tier.txt"), "self-test");
    await writeFile(
      join(host, "evidence", "live-summary.json"),
      JSON.stringify({
        connections: [{ connection: 1, stream_id: "test", version: 24 }],
      }),
    );
    await writeFile(
      join(viewer, "coding-receiver.json"),
      JSON.stringify({
        stream_id: "test",
        version: 24,
        offer: "zstd-base,zstd",
        coding: { coded: false },
        end: true,
        fatal: null,
        errors: [],
      }),
    );
    const bytes = await readFile(join(PROTOCOL, "golden-24", "predict.rs24"));
    await writeFile(decoded, bytes);
    await writeFile(join(host, "tap", "stream-1.rs24"), bytes);
    const helloLog = join(host, "tap", "live-1.jsonl");
    await writeFile(
      helloLog,
      JSON.stringify({
        event: "hello",
        protocol: "render-stream/24",
        live_coding: "zstd-base,zstd",
        live_coding_chosen: "off",
      }),
    );
    const checks = await runG8w11Coding(root);
    expect(
      checks.find((check) => check.id === "coding-lossless")?.passed === true,
      "/24 viewer agrees with its host tap",
    );
    expect(
      checks.find((check) => check.id === "coding-negotiated")?.passed === true,
      "/24 negotiation uses the host hello log",
    );
    expect(
      checks.find((check) => check.id === "w13-predict-shared")?.status ===
        "fail",
      "prediction requires a summary even with live coding off",
    );
    await writeFile(
      join(host, "evidence", "live-summary.json"),
      JSON.stringify({
        connections: [
          {
            connection: 1,
            stream_id: "test",
            version: 24,
            transactions: 4,
            live_coding: { coding: "off", shared: 0, messages: 0 },
            predict: { formed: 4, shared: 0 },
          },
        ],
      }),
    );
    const hostOffChecks = await runG8w11Coding(root);
    for (const id of ["coding-shared", "w13-predict-shared"]) {
      const result = hostOffChecks.find((check) => check.id === id);
      expect(
        result?.status === "pass" &&
          result.detail?.includes("host-off: 0 shared") === true,
        `${id} allows zero shared on the host-off leg`,
      );
    }
    const runCheck = async (id: string) =>
      (await runG8w11Coding(root)).find((check) => check.id === id);
    await rm(helloLog);
    expect(
      (await runCheck("coding-negotiated"))?.passed === false,
      "negotiation fails without the host hello log",
    );
    await rm(decoded);
    const missing = await runCheck("coding-lossless");
    expect(
      missing?.passed === false &&
        !!missing.detail?.includes("missing decoded stream"),
      "live coding fails when an expected /24 recording is removed",
    );
    await rm(viewer, { recursive: true });
    const missingViewer = await runCheck("coding-lossless");
    expect(
      missingViewer?.passed === false &&
        !!missingViewer.detail?.includes("expected 1"),
      "live coding fails when the viewer directory is missing",
    );
    await rm(join(live, "skipped-by-tier.txt"));
    const missingLive = await runCheck("w13-equiv");
    expect(
      missingLive?.passed === false &&
        !!missingLive.detail?.includes("expected 4"),
      "live equivalence fails without its expected viewer recordings",
    );

    const evidence = join(live, "host", "evidence");
    await mkdir(evidence, { recursive: true });
    const connections = ["zstd-base", "zstd-base", "off", "zstd"].map(
      (coding, i) => ({
        connection: i + 1,
        stream_id: `test-${i + 1}`,
        transactions: 4,
        live_coding: {
          coding,
          shared: i === 0 ? 4 : 0,
          messages: coding === "off" ? 0 : 4,
        },
        predict: { shared: i === 0 ? 4 : 0, formed: i === 0 ? 0 : 4 },
      }),
    );
    for (const {
      connection,
      stream_id,
      live_coding: { coding },
    } of connections) {
      const viewerDir = join(live, `viewer-${connection}`);
      await mkdir(viewerDir);
      await writeFile(
        join(viewerDir, "coding-receiver.json"),
        JSON.stringify({ stream_id, offer: coding === "off" ? "" : coding }),
      );
    }
    await writeFile(join(leg, "skipped-by-tier.txt"), "self-test");
    const writeSummary = async (index: number, override: object = {}) => {
      await writeFile(
        join(evidence, "live-summary.json"),
        JSON.stringify({
          connections: connections.map((c, i) =>
            i === index ? { ...c, ...override } : c,
          ),
        }),
      );
    };
    await writeSummary(0);
    const sharedChecks = await runG8w11Coding(root);
    for (const id of ["coding-shared", "w13-predict-shared"]) {
      const result = sharedChecks.find((check) => check.id === id);
      expect(
        result?.status === "pass" &&
          result.gating !== false &&
          result.detail?.includes("live: 4 shared") === true,
        `${id} gates and reports the sum when one viewer accounts for all sharing`,
      );
    }
    for (const [id, index, override, message, label] of [
      [
        "coding-shared",
        0,
        { live_coding: { coding: "zstd-base", shared: 0, messages: 4 } },
        "live: total shared is zero",
        "zero live total",
      ],
      [
        "w13-predict-shared",
        0,
        { predict: { formed: 4, shared: 0 } },
        "live: total shared is zero",
        "zero live total",
      ],
      [
        "coding-shared",
        0,
        { live_coding: { coding: "zstd-base", messages: 4 } },
        "live_coding.shared",
        "missing shared counter",
      ],
      [
        "coding-shared",
        1,
        { live_coding: { coding: "zstd-base", shared: 5, messages: 4 } },
        "live_coding.shared",
        "shared exceeds messages",
      ],
      [
        "coding-shared",
        1,
        { live_coding: { coding: "zstd-base", shared: -1, messages: 4 } },
        "live_coding.shared",
        "shared is negative",
      ],
      [
        "coding-shared",
        1,
        { live_coding: { coding: "zstd-base", shared: 0.5, messages: 4 } },
        "live_coding.shared",
        "shared is fractional",
      ],
      [
        "w13-predict-shared",
        0,
        { predict: { formed: 0 } },
        "predict.shared",
        "missing shared counter",
      ],
      [
        "w13-predict-shared",
        2,
        { predict: { formed: 3, shared: 0 } },
        "transactions",
        "formed plus shared differs from transactions",
      ],
      [
        "w13-predict-shared",
        2,
        { predict: { formed: -1, shared: 5 } },
        "predict.formed",
        "formed is negative despite a matching sum",
      ],
      [
        "w13-predict-shared",
        3,
        { predict: undefined },
        "missing predict",
        "missing predict object",
      ],
    ] as const) {
      await writeSummary(index, override);
      const result = await runCheck(id);
      const rejected =
        result?.status === "fail" &&
        result.gating !== false &&
        result.detail?.includes(message) === true;
      expect(rejected, `${id} fails under sabotage (${label})`);
      if (rejected) console.log(`PASS ${id} rejected ${label}`);
    }

    const secondReport = join(live, "viewer-2", "coding-receiver.json");
    const originalReport = await readFile(secondReport);
    await writeFile(
      secondReport,
      JSON.stringify({ stream_id: "test-1", offer: "zstd-base" }),
    );
    await writeSummary(1, {
      live_coding: { coding: "zstd-base", messages: 4 },
      predict: undefined,
    });
    const duplicate = await runG8w11Coding(root);
    for (const id of ["coding-shared", "w13-predict-shared"]) {
      const result = duplicate.find((check) => check.id === id);
      expect(
        result?.status === "fail" &&
          result.detail?.includes("host connection 1 already matched by") ===
            true,
        `${id} rejects duplicate viewer matches`,
      );
      console.log(
        `${id} with duplicate viewer: ${result?.status}, ${result?.detail}`,
      );
    }
    await writeFile(secondReport, originalReport);
    await writeFile(
      join(evidence, "live-summary.json"),
      JSON.stringify({
        connections: [
          ...connections,
          {
            connection: 5,
            stream_id: "test-5",
            live_coding: { coding: "zstd-base", shared: 5, messages: 4 },
          },
        ],
      }),
    );
    const unmatched = await runCheck("coding-shared");
    expect(
      unmatched?.status === "fail" &&
        unmatched.detail?.includes(
          "host connection 5: invalid live_coding.shared=5 for messages=4",
        ) === true,
      "coding-shared rejects an invalid unmatched host connection",
    );
    console.log(
      `coding-shared with unmatched connection: ${unmatched?.status}, ${unmatched?.detail}`,
    );
  } finally {
    removeSelfTestTempDir(root);
  }

  console.log(
    `\nself-test-gate8-w11: ${assertions - failures}/${assertions} assertions passed`,
  );
  if (failures > 0) process.exitCode = 1;
}

main().catch((error: unknown) => {
  console.error(error);
  process.exitCode = 1;
});

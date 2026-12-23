#!/usr/bin/env -S pnpm exec tsx --conditions=development

// Self-test for gate 8's g8kp checks and the client's texture delivery hello keys.
//
// 1. predictD3: block only for a stated family, `decoded` last
//    whatever the list says, a non-ok entry has no choice.
// 2. deliverySelectProblems: a receiver uploading D3's choice passes; one that uploads `block`
//    while stating no family (the ignore-format-mask sabotage), one that names a masked family,
//    and one that never uploads a variant-offering texture each fail.
// 3. clientBlockAgainstHw: decided pixels only; delta 1 is counted apart from beyond.
// 4. hello.ts: gpu_formats from an extension list (order, mask, `none`) and the /24 hello's keys.
// 5. G8kwh: predictD3 under WebGL's BC alignment rule (block and uastc, GSW's aligning transcoder),
//    and the difference between native and WebGL capabilities.
//
//   mise exec -- pnpm exec tsx --conditions=development \
//     render-stream/scripts/test/self-test-gate8kp.ts
//
// Exits non-zero if any assertion fails.

import {
  clientHello,
  gpuFormatsOf,
} from "../../../packages/render-stream-client/src/hello";
import {
  clientBlockAgainstHw,
  type DeliveryEntry,
  deliverySelectProblems,
  predictD3,
  type UploadRow,
} from "../lib/gate8-delivery-checks";
import type { ResolvedRecording } from "../lib/render-stream-2";

let failures = 0;
function expect(ok: boolean, what: string): void {
  if (!ok) {
    failures++;
    console.error(`FAIL: ${what}`);
  }
}

const H = (c: string) => c.repeat(64);
const entry = (
  id: number,
  variants: DeliveryEntry["variants"],
  status = "ok",
): DeliveryEntry => ({
  id,
  kind: "image",
  status,
  hash: status === "ok" ? H(String(id)) : null,
  format: "RGBA8",
  variants,
});
const block = (format: string, c: string) => ({
  encoding: "block" as const,
  hash: H(c),
  payload_bytes: 100,
  format,
  params: null,
});

// 1. predictD3
{
  const dxt = entry(1, [block("DXT5", "a")]);
  expect(
    predictD3(dxt, ["block", "decoded"], ["s3tc"])?.encoding === "block",
    "DXT5 with s3tc picks block",
  );
  expect(
    predictD3(dxt, ["block", "decoded"], ["s3tc"])?.hash === H("a"),
    "block picks the variant's hash",
  );
  expect(
    predictD3(dxt, ["block", "decoded"], ["bptc"])?.encoding === "decoded",
    "DXT5 without s3tc is decoded",
  );
  expect(
    predictD3(dxt, ["decoded", "block"], ["s3tc"])?.encoding === "decoded",
    "decoded first wins",
  );
  expect(
    predictD3(dxt, ["block"], [])?.hash === H("1"),
    "decoded is always the fallback",
  );
  expect(
    predictD3(
      entry(2, [block("ETC2_RGBA8", "b")]),
      ["block", "decoded"],
      ["s3tc", "bptc", "rgtc"],
    )?.encoding === "decoded",
    "ETC2 needs etc2",
  );
  expect(
    predictD3(
      entry(3, [block("ASTC_4x4", "c")]),
      ["block", "decoded"],
      ["astc"],
    )?.encoding === "block",
    "ASTC with astc picks block",
  );
  expect(
    predictD3(entry(4, [], "unsupported"), ["block"], ["s3tc"]) === null,
    "a refused entry has no choice",
  );
  const order = ["block", "astc", "decoded"];
  const astc = {
    ...block("ASTC_4x4", "d"),
    encoding: "astc" as const,
    params: "astcenc-5.3.0/4x4/ldr-linear/fastest",
  };
  const generated = entry(5, [block("BPTC_RGBA", "e"), astc]);
  expect(
    predictD3(generated, order, ["bptc", "astc"])?.encoding === "block",
    "a usable block comes before generated ASTC",
  );
  expect(
    predictD3(generated, order, ["s3tc", "astc"])?.hash === H("d"),
    "generated ASTC replaces an unusable block",
  );
  expect(
    predictD3(generated, order, ["etc2"])?.encoding === "decoded",
    "generated ASTC needs astc",
  );
  const pending = { ...entry(6, []), pending: "astc" as const };
  expect(
    predictD3(pending, order, ["astc"]) === null,
    "pending ASTC chooses nothing",
  );
  expect(
    predictD3(pending, order, ["etc2"])?.encoding === "decoded",
    "a receiver without ASTC ignores pending",
  );
  const small = {
    ...astc,
    encoding: "astc4096" as const,
    hash: H("f"),
    params: `${astc.params}/max4096`,
  };
  const big = { width: 5380, height: 1320 };
  for (const [max, want] of [
    [2048, "decoded"],
    [4096, "astc4096"],
    [8192, "astc"],
  ] as const) {
    const stated = ["block", "astc", `astcmax${max}`, "decoded"];
    expect(
      predictD3(
        { ...entry(7, [block("ASTC_4x4", "e"), astc, small]), ...big },
        stated,
        ["astc"],
      )?.encoding === (max === 8192 ? "block" : want),
      `a 5380 image with its block under a ${max} limit`,
    );
    expect(
      predictD3({ ...entry(8, [astc, small]), ...big }, stated, ["astc"])
        ?.encoding === want,
      `a 5380 image under a ${max} limit`,
    );
    const waits = predictD3(
      { ...entry(9, []), ...big, pending: "astc4096" },
      stated,
      ["astc"],
    );
    expect(
      (waits === null) === (max === 4096),
      `only a 4096 limit waits for astc4096, not ${max}`,
    );
  }
}

// 2. deliverySelectProblems
{
  const e1 = entry(1, [block("DXT1", "a")]);
  const e2 = entry(2, []);
  const rec = {
    transactions: [{ seq: 1, frame: 1, state: { textures: [e1, e2] } }],
  } as unknown as ResolvedRecording;
  const stated = {
    texture_encodings: "block,decoded",
    gpu_formats: "s3tc,bptc,rgtc",
  };
  const good: UploadRow[] = [
    {
      id: 1,
      hash: H("a"),
      op: "create",
      data_bytes: 2048,
      encoding: "block",
      seq: 1,
    },
    {
      id: 2,
      hash: H("2"),
      op: "create",
      data_bytes: 4096,
      encoding: "decoded",
      seq: 1,
    },
  ];
  const ok = deliverySelectProblems("leg", stated, good, rec, []);
  expect(
    ok.problems.length === 0 && ok.block === 1 && ok.decoded === 1,
    `D3's choices pass (${ok.problems.join("; ")})`,
  );
  const maskedStated = {
    texture_encodings: "block,decoded",
    gpu_formats: "none",
  };
  const sabotage = deliverySelectProblems("leg", maskedStated, good, rec, [
    "s3tc",
    "bptc",
    "rgtc",
  ]);
  expect(
    sabotage.problems.length === 2 && sabotage.block === 1,
    "block under a stated `none` fails (ignore-format-mask)",
  );
  const masked = deliverySelectProblems(
    "leg",
    stated,
    [{ ...good[0], hash: H("1"), encoding: "decoded" }, good[1]],
    rec,
    ["s3tc"],
  );
  expect(
    masked.problems.some((p) => p.includes("with s3tc masked")),
    "stating a masked family fails",
  );
  const bcMasked = deliverySelectProblems("leg", stated, good, rec, ["s3tc"]);
  expect(
    bcMasked.problems.some((p) => p.includes("DXT1 block with s3tc masked")) &&
      bcMasked.blockFamilies.s3tc === 1,
    "a block of a masked family fails, and families are counted",
  );
  const missing = deliverySelectProblems("leg", stated, [good[1]], rec, []);
  expect(
    missing.problems.some((p) => p.includes("never uploaded")),
    "a variant-offering texture never uploaded fails",
  );
  expect(
    deliverySelectProblems("leg", undefined, good, rec, []).problems.length ===
      1,
    "no stated delivery fails",
  );
}

// 3. clientBlockAgainstHw
{
  const img = (px: number[][]) => ({
    width: px.length,
    height: 1,
    data: new Uint8Array(px.flat()),
  });
  const gd = img([
    [1, 1, 1, 255],
    [9, 9, 9, 255],
    [1, 1, 1, 255],
  ]);
  const ref = img([
    [1, 1, 1, 255],
    [2, 2, 2, 255],
    [1, 1, 1, 255],
  ]);
  const hw = img([
    [5, 5, 5, 255],
    [5, 5, 5, 255],
    [5, 5, 5, 255],
  ]);
  const gb = img([
    [5, 5, 5, 255],
    [200, 0, 0, 255],
    [6, 5, 5, 255],
  ]);
  const r = clientBlockAgainstHw(gb, gd, ref, hw);
  expect(
    r.decided === 2 && r.exact === 1 && r.delta1 === 1 && r.beyond === 0,
    `only decided pixels count (${JSON.stringify(r)})`,
  );
  const bad = clientBlockAgainstHw(
    img([
      [9, 5, 5, 255],
      [0, 0, 0, 255],
      [5, 5, 5, 255],
    ]),
    gd,
    ref,
    hw,
  );
  expect(
    bad.beyond === 1 && bad.max === 4,
    "a decided pixel off by more than 1 is beyond",
  );
}

// 4. hello.ts
{
  const all = [
    "EXT_texture_compression_rgtc",
    "WEBGL_compressed_texture_s3tc",
    "OES_x",
    "EXT_texture_compression_bptc",
  ];
  expect(
    gpuFormatsOf(all, null) === "s3tc,bptc,rgtc",
    "families in hello order",
  );
  expect(
    gpuFormatsOf(all, "s3tc,rgtc") === "bptc",
    "the mask removes families",
  );
  expect(
    gpuFormatsOf(all, "s3tc,bptc,rgtc") === "none",
    "everything masked is none",
  );
  expect(
    gpuFormatsOf(
      ["WEBGL_compressed_texture_etc", "WEBGL_compressed_texture_astc"],
      null,
    ) === "etc2,astc",
    "the g31's set",
  );
  const h = clientHello({
    protocol: 24,
    creditWindow: 2,
    token: null,
    backing: [640, 360],
    css: [640, 360],
    dprMilli: 1000,
    gpuFormats: "s3tc",
  });
  expect(
    h.protocol === "render-stream/24" &&
      JSON.stringify(h).endsWith(
        ',"texture_encodings":"block,decoded","gpu_formats":"s3tc","live_coding":"zstd-base,zstd"}',
      ),
    `the /24 hello sends the texture delivery and coding keys in order (${JSON.stringify(h)})`,
  );
}

// 5. G8kwh
{
  const uastc = {
    encoding: "uastc" as const,
    hash: H("u"),
    payload_bytes: 50,
    format: null,
    params: "p",
  };
  const npot: DeliveryEntry = {
    ...entry(7, [block("BPTC_RGBA", "b"), uastc]),
    width: 150,
    height: 110,
  };
  const aligned: DeliveryEntry = { ...npot, width: 152, height: 112 };
  const enc = ["block", "uastc", "decoded"];
  const gpu = ["s3tc", "bptc", "rgtc"];
  expect(
    predictD3(npot, enc, gpu)?.encoding === "block",
    "desktop GL: no alignment rule",
  );
  expect(
    predictD3(npot, enc, gpu, { bcAlignedOnly: true })?.encoding === "decoded",
    "WebGL: a 150x110 texture takes neither BC block nor a uastc the loader would put on BC",
  );
  expect(
    predictD3(aligned, enc, gpu, { bcAlignedOnly: true })?.encoding === "block",
    "WebGL: a 4-aligned texture keeps its BC block",
  );
  expect(
    predictD3(npot, enc, gpu, { bcAlignedOnly: true, transcoderAligns: true })
      ?.encoding === "uastc",
    "GSW: its transcoder aligns, so the uastc variant stays",
  );
  expect(
    predictD3(npot, enc, ["etc2", "astc"], { bcAlignedOnly: true })
      ?.encoding === "uastc",
    "no BC family stated: the loader cannot pick BC",
  );
}

if (failures > 0) {
  console.error(`self-test-gate8kp: ${failures} failure(s)`);
  process.exit(1);
}
console.log("self-test-gate8kp: ok");

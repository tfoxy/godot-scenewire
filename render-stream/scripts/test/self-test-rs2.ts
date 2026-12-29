#!/usr/bin/env -S pnpm exec tsx --conditions=development
// The TypeScript recording, state resolver and payload parsers share the indexed /24 vectors.
import { createHash } from "node:crypto";
import { readFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { isDeepStrictEqual } from "node:util";
import {
  createRs13Unpredictor,
  decodeKtx2Payload,
  decodeOpacityPayload,
  decodeRecord,
  decodeRecording,
  decodeTexturePayload,
  expectedDataBytes,
  type ItemMetaRequest,
  payloadSha256,
  rawRecordBlock,
  recordSha256,
  resolveRecording,
  rs13ZrDecode,
  rs13ZrEncode,
  splitRecords,
  validateRecording,
  validateTweenRecord,
  wireVersionOf,
  xxh64Hex,
} from "../lib/render-stream-2";
import { decodeMeshPayload } from "../lib/render-stream-mesh";
import { decodeShaderPayload } from "../lib/render-stream-shader";

const SCRIPT_DIR = dirname(fileURLToPath(import.meta.url));
let failures = 0;
let checks = 0;

function ok(condition: boolean, what: string): void {
  checks++;
  if (condition) {
    console.log(`[SELF-TEST OK] ${what}`);
  } else {
    failures++;
    console.error(`[SELF-TEST FAIL] ${what}`);
  }
}

interface Golden24Index {
  valid: {
    file: string;
    decoded: { file: string };
    resolved: { file: string };
    item_meta_asked?: ItemMetaRequest;
  }[];
  store: { file: string; sha256: string }[];
  dynamic: { file: string; sha256: string }[];
  records: {
    file: string;
    association: { seq: number; frame: number; t_us: number };
    decoded: { meta: unknown; blocks: unknown };
  }[];
  payload_invalid: {
    file: string;
    parser: "gom1" | "grm" | "grp" | "grt";
    error: string;
  }[];
  invalid: { file: string; error: string }[];
  contextual_invalid: {
    file: string;
    error: string;
    item_meta_asked: "none";
  }[];
}

async function runGolden24(): Promise<void> {
  const dir = resolve(SCRIPT_DIR, "../../protocol/golden-24");
  const readJson = async (file: string) =>
    JSON.parse(await readFile(join(dir, file), "utf8"));
  const index: Golden24Index = await readJson("index.json");
  for (const entry of index.valid) {
    const bytes = await readFile(join(dir, entry.file));
    ok(wireVersionOf(bytes) === 24, `${entry.file} identifies /24`);
    const errors = validateRecording(bytes, 24, {
      itemMeta: entry.item_meta_asked,
    });
    ok(
      errors.length === 0,
      `/24 ${entry.file} validates (${errors.join(", ")})`,
    );
    try {
      const decoded = decodeRecording(bytes, 24);
      const expectedDecoded = await readJson(entry.decoded.file);
      ok(
        isDeepStrictEqual(JSON.parse(JSON.stringify(decoded)), expectedDecoded),
        `/24 ${entry.file} matches its decoded companion`,
      );
      for (const { offset, byte_length, sha256 } of decoded.records) {
        const rawHash = createHash("sha256")
          .update(bytes.subarray(offset, offset + byte_length))
          .digest("hex");
        ok(
          recordSha256(bytes, offset) === sha256 && rawHash === sha256,
          `${entry.file} record offset ${offset} hashes its exact byte range`,
        );
      }
      const { schema, transactions } = resolveRecording(bytes, 24);
      const resolved = {
        schema,
        transactions: transactions.map(
          ({ encoding: _, ...transaction }) => transaction,
        ),
      };
      const expectedResolved = await readJson(entry.resolved.file);
      ok(
        isDeepStrictEqual(
          JSON.parse(JSON.stringify(resolved)),
          expectedResolved,
        ),
        `/24 ${entry.file} matches its resolved companion`,
      );
    } catch (error) {
      ok(false, `/24 ${entry.file} decodes and resolves (${String(error)})`);
    }
  }

  for (const entry of [...index.invalid, ...index.contextual_invalid]) {
    const bytes = await readFile(join(dir, entry.file));
    const options = "item_meta_asked" in entry ? { itemMeta: null } : undefined;
    const errors = validateRecording(bytes, 24, options);
    ok(
      errors.length === 1 && errors[0].split(":", 1)[0] === entry.error,
      `/24 ${entry.file} rejects with ${entry.error} (got ${errors.join(", ") || "accepted"})`,
    );
  }
  for (const entry of index.records) {
    const bytes = await readFile(join(dir, entry.file));
    const raw = { bytes, offset: 0, byte_length: bytes.length };
    const errors = validateTweenRecord(raw, 24, entry);
    const { record } = decodeRecord(raw, 24);
    ok(
      errors.length === 0 &&
        record !== undefined &&
        isDeepStrictEqual(
          { meta: record.meta, blocks: record.blocks },
          entry.decoded,
        ),
      `/24 ${entry.file} validates and matches its decoded record (${errors.join(", ")})`,
    );
  }

  // The same map and shading changes are legal once the version is raised.
  const equalVersion =
    /^canvas2d\/invalid\/(map-large-id|shading-negative-zero)-equal-version/;
  const raised = index.invalid.filter(({ file }) => equalVersion.test(file));
  ok(raised.length === 2, "both canvas2d equal-version vectors are indexed");
  for (const { file } of raised) {
    const bytes = Buffer.from(await readFile(join(dir, file)));
    // The patch is the third record, and its one texture entry is at version 1.
    const patch = splitRecords(bytes).records[2];
    const at = bytes.indexOf('"version":1', patch.offset);
    bytes.write('"version":2', at);
    const errors = validateRecording(bytes, 24);
    ok(
      at > patch.offset && errors.length === 0,
      `/24 ${file} at a raised version validates (${errors.join(", ")})`,
    );
  }

  const payloadDecoders = {
    gom1: decodeOpacityPayload,
    grm: decodeMeshPayload,
    grp: decodeShaderPayload,
    grt: (bytes: Uint8Array) => decodeTexturePayload(bytes, 24),
  };
  for (const entry of index.payload_invalid) {
    const bytes = await readFile(join(dir, entry.file));
    let error: string | undefined;
    try {
      payloadDecoders[entry.parser](bytes);
    } catch (cause) {
      error = cause instanceof Error ? cause.message : String(cause);
    }
    ok(
      error?.split(":", 1)[0] === entry.error,
      `/24 ${entry.file} rejects with ${entry.error} (got ${error ?? "accepted"})`,
    );
  }

  for (const entry of [...index.store, ...index.dynamic]) {
    const bytes = await readFile(join(dir, entry.file));
    ok(
      payloadSha256(bytes) === entry.sha256,
      `${entry.file} has its indexed payload hash`,
    );
    if (entry.file.endsWith(".grt")) {
      const { format, width, height, mipmaps, data } = decodeTexturePayload(
        bytes,
        24,
      );
      ok(
        expectedDataBytes(format, width, height, mipmaps) === data.length,
        `${entry.file} has the expected format and mip-chain byte count`,
      );
    } else if (entry.file.endsWith(".grm")) {
      decodeMeshPayload(bytes);
    } else if (entry.file.endsWith(".grp")) {
      decodeShaderPayload(bytes);
    } else if (entry.file.endsWith(".gom1")) {
      decodeOpacityPayload(bytes);
    } else if (entry.file.endsWith(".ktx2")) {
      decodeKtx2Payload(bytes);
    }
  }

  const zeroRuns = (await readJson("zero-runs.json")) as {
    valid: { plain: string; coded: string }[];
    invalid: {
      coded: string;
      length: number;
      code: string;
      description: string;
    }[];
  };
  for (const { plain, coded } of zeroRuns.valid) {
    const raw = Buffer.from(plain, "hex");
    const packed = Buffer.from(coded, "hex");
    ok(
      Buffer.from(rs13ZrEncode(raw)).equals(packed) &&
        Buffer.from(rs13ZrDecode(packed, raw.length)).equals(raw),
      `zero runs round-trip canonical vector (${raw.length} bytes)`,
    );
  }
  for (const { coded, length, code, description } of zeroRuns.invalid) {
    let error: string | undefined;
    try {
      rs13ZrDecode(Buffer.from(coded, "hex"), length);
    } catch (cause) {
      error = cause instanceof Error ? cause.message : String(cause);
    }
    ok(
      error?.split(":", 1)[0] === code,
      `zero runs reject ${description} with ${code}`,
    );
  }
  ok(
    xxh64Hex(new Uint8Array(0)) === "ef46db3751d8e999" &&
      xxh64Hex(new TextEncoder().encode("a")) === "d24ec4f1a98c6e5b",
    "xxHash64 matches the reference digests for empty input and a",
  );
}

async function statePrediction(
  name: "skeletons" | "lights",
  block: "skeleton_f32" | "light_f32",
): Promise<void> {
  const dir = resolve(SCRIPT_DIR, "../../protocol/golden-24/canvas2d");
  const { records } = splitRecords(await readFile(join(dir, `${name}.rs24`)));
  const expected = JSON.parse(
    await readFile(join(dir, `${name}.decoded.json`), "utf8"),
  );
  const predictor = createRs13Unpredictor();
  for (const [seq, raw] of records.entries()) {
    if (seq === 0 || seq === records.length - 1) continue;
    const { record, errors } = decodeRecord(raw, 24);
    if (record?.meta.type !== "transaction") throw new Error(errors.join(", "));
    const meta = record.meta;
    const last = meta.blocks.length - 1;
    if (seq === 3) {
      const damaged = { ...raw, bytes: new Uint8Array(raw.bytes) };
      const damagedBlock = rawRecordBlock(damaged, last);
      damagedBlock[2] ^= 1; // first literal, leaving the zero runs intact
      const rejected = predictor.transaction(damaged, meta);
      ok(
        "error" in rejected && rejected.error.startsWith("predict-check:"),
        `a damaged ${block} fails its prediction check`,
      );
    }
    // Retrying 3 uses both previous samples. A full clears both before the next patch.
    const result = predictor.transaction(raw, meta);
    if ("error" in result) throw new Error(result.error);
    if (meta.blocks[last].name === block) {
      const plain = decodeRecord(result.raw, 24).record;
      ok(
        isDeepStrictEqual(
          plain?.blocks[last],
          expected.records[seq].blocks[last],
        ),
        `${block} predictor reconstructs the block at seq ${seq}`,
      );
    }
  }
}

async function main(): Promise<void> {
  for (const [protocol, magic] of [
    [11, "GRSB"],
    [19, "GRSJ"],
  ] as const) {
    const bytes = Buffer.from(`${magic}\r\n\x1a\n`, "ascii");
    ok(
      wireVersionOf(bytes) === null &&
        splitRecords(bytes).errors[0]?.startsWith("bad-magic: unrecognized") ===
          true &&
        validateRecording(bytes)[0]?.startsWith("bad-magic: unrecognized") ===
          true,
      `recording magic for /${protocol} is rejected`,
    );
  }
  await runGolden24();
  await statePrediction("skeletons", "skeleton_f32");
  await statePrediction("lights", "light_f32");
  console.log(`self-test-rs2: ${checks - failures}/${checks} checks passed`);
  if (failures > 0) process.exitCode = 1;
}

main().catch((error: unknown) => {
  console.error(error);
  process.exitCode = 1;
});

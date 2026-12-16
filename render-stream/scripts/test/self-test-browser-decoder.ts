#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Check SHA-256 parity, recording parity and browser bundling for the TypeScript decoders.

import { createHash, randomBytes } from "node:crypto";
import { readFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { isDeepStrictEqual } from "node:util";
import * as esbuild from "esbuild";

import {
  decodeRecording,
  payloadSha256,
  recordSha256,
  resolveRecording,
  setHashImpl as setRs2HashImpl,
  statesEqual,
  validateRecording,
} from "../lib/render-stream-2";
import {
  meshPayloadSha256,
  setHashImpl as setMeshHashImpl,
} from "../lib/render-stream-mesh";
import {
  setHashImpl as setShaderHashImpl,
  shaderPayloadSha256,
} from "../lib/render-stream-shader";
import { brokenSha256NoLengthPadding, sha256Hex } from "../lib/sha256";

const SCRIPT_DIR = dirname(fileURLToPath(import.meta.url));
const LIB_DIR = resolve(SCRIPT_DIR, "../lib");
const EXPERIMENT_DIR = resolve(SCRIPT_DIR, "../..");

function nodeSha256(bytes: Uint8Array): string {
  return createHash("sha256").update(bytes).digest("hex");
}

function injectPure(): void {
  setRs2HashImpl(sha256Hex);
  setMeshHashImpl(sha256Hex);
  setShaderHashImpl(sha256Hex);
}

function injectNodeCrypto(): void {
  setRs2HashImpl(nodeSha256);
  setMeshHashImpl(nodeSha256);
  setShaderHashImpl(nodeSha256);
}

let failures = 0;

function ok(condition: boolean, what: string): void {
  if (condition) {
    console.log(`[SELF-TEST OK] ${what}`);
  } else {
    failures++;
    console.error(`[SELF-TEST FAIL] ${what}`);
  }
}

async function readBytes(
  dir: string,
  relativePath: string,
): Promise<Uint8Array> {
  const buf = await readFile(join(dir, relativePath));
  return new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength);
}

function randomU8(len: number): Uint8Array {
  const buf = randomBytes(len);
  return new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength);
}

const GOLDEN = resolve(EXPERIMENT_DIR, "protocol/golden-24");

interface GoldenIndex {
  store: { file: string; sha256: string }[];
}

async function sectionA(): Promise<void> {
  const boundaryLengths = [
    0, 1, 54, 55, 56, 57, 63, 64, 65, 119, 120, 121, 1000, 65536, 70000,
  ];
  for (const len of boundaryLengths) {
    const bytes = randomU8(len);
    ok(
      sha256Hex(bytes) === nodeSha256(bytes),
      `sha256Hex matches node:crypto at length ${len}`,
    );
  }

  const RANDOM_TRIALS = 10_000;
  let mismatches = 0;
  for (let i = 0; i < RANDOM_TRIALS; i++) {
    const len = Math.floor(Math.random() * 70_001);
    const bytes = randomU8(len);
    if (sha256Hex(bytes) !== nodeSha256(bytes)) mismatches++;
  }
  ok(
    mismatches === 0,
    `sha256Hex matches node:crypto on ${RANDOM_TRIALS} random lengths 0-70000 B (${mismatches} mismatches)`,
  );
}

async function sectionB(): Promise<void> {
  const index = JSON.parse(
    await readFile(join(GOLDEN, "index.json"), "utf8"),
  ) as GoldenIndex;
  for (const { file, sha256 } of index.store) {
    const bytes = await readBytes(GOLDEN, file);
    const hash = file.endsWith(".grm")
      ? meshPayloadSha256
      : file.endsWith(".grp")
        ? shaderPayloadSha256
        : payloadSha256;
    injectPure();
    const pure = hash(bytes);
    injectNodeCrypto();
    ok(
      pure === hash(bytes) && pure === sha256,
      `${file}: both hashers match the indexed SHA-256`,
    );
  }

  for (const file of ["draw-inline.rs24", "scene-inline.rs24"]) {
    const bytes = await readBytes(GOLDEN, file);
    injectPure();
    const pureDecoded = decodeRecording(bytes, 24);
    const pureErrors = validateRecording(bytes, 24);
    const pureResolved = resolveRecording(bytes, 24);
    const hashes = pureDecoded.records.map(({ offset }) =>
      recordSha256(bytes, offset),
    );

    injectNodeCrypto();
    const nodeDecoded = decodeRecording(bytes, 24);
    const nodeErrors = validateRecording(bytes, 24);
    const nodeResolved = resolveRecording(bytes, 24);
    for (const [i, record] of nodeDecoded.records.entries()) {
      ok(
        hashes[i] === recordSha256(bytes, record.offset) &&
          hashes[i] === record.sha256,
        `${file} record ${record.offset}: both hashers match the record SHA-256`,
      );
    }
    ok(
      isDeepStrictEqual(pureDecoded, nodeDecoded),
      `${file}: identical decode with both hashers`,
    );
    ok(
      pureErrors.length === 0 && nodeErrors.length === 0,
      `${file}: validates with both hashers`,
    );
    ok(
      statesEqual(pureResolved, nodeResolved),
      `${file}: identical resolved state with both hashers`,
    );
  }
  injectPure();
}

async function sectionC(): Promise<void> {
  const clean = await readBytes(GOLDEN, "draw-inline.rs24");
  const corrupt = await readBytes(GOLDEN, "invalid/resource-hash.rs24");
  ok(
    validateRecording(clean, 24).length === 0,
    "inline recording validates before hash sabotage",
  );
  ok(
    validateRecording(corrupt, 24)[0]?.startsWith("resource-hash: ") ?? false,
    "the corrupt inline payload fails its hash",
  );

  setRs2HashImpl(brokenSha256NoLengthPadding);
  const errors = validateRecording(clean, 24);
  ok(
    errors.length > 0 &&
      errors.every((error) => error.startsWith("resource-hash: ")),
    `inline recording detects missing FIPS 180-4 length padding (${errors.join(", ")})`,
  );
  injectPure();
}

async function sectionD(): Promise<void> {
  const entryPoints = [
    join(LIB_DIR, "render-stream-2.ts"),
    join(LIB_DIR, "render-stream-mesh.ts"),
    join(LIB_DIR, "render-stream-shader.ts"),
  ];
  try {
    const result = await esbuild.build({
      entryPoints,
      bundle: true,
      format: "esm",
      platform: "browser",
      conditions: ["development"],
      write: false,
      outdir: "out", // write:false means nothing actually lands here; esbuild still requires
      // an outdir to name multiple output files.
      metafile: true,
      logLevel: "silent",
    });
    const nodeImports = Object.keys(result.metafile.inputs).filter((p) =>
      p.startsWith("node:"),
    );
    ok(
      nodeImports.length === 0,
      `esbuild platform:"browser" bundle of render-stream-2/mesh/shader.ts has no node: import (found: ${JSON.stringify(nodeImports)})`,
    );
    ok(
      result.outputFiles.length === entryPoints.length,
      "esbuild produced one output file per entry point",
    );
  } catch (error) {
    ok(
      false,
      `esbuild platform:"browser" bundle of render-stream-2/mesh/shader.ts succeeds (threw: ${String(error)})`,
    );
  }
}

async function main(): Promise<void> {
  injectPure();
  await sectionA();
  await sectionB();
  await sectionC();
  await sectionD();

  console.log(
    `\nself-test-browser-decoder: ${failures === 0 ? "all checks passed" : `${failures} check(s) FAILED`}`,
  );
  if (failures > 0) {
    process.exitCode = 1;
  }
}

main();

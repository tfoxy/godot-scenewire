import { createHash } from "node:crypto";
import {
  access,
  mkdir,
  mkdtemp,
  readFile,
  rm,
  writeFile,
} from "node:fs/promises";
import { join } from "node:path";
import { gzipSync } from "node:zlib";
import { afterEach, expect, it, vi } from "vitest";
import { readTrace } from "./frame-budget";
import { verifyTraceConverter } from "./frame-budget-trace";

const dirs: string[] = [];
afterEach(async () => {
  vi.unstubAllEnvs();
  for (const dir of dirs.splice(0))
    await rm(dir, { recursive: true, force: true });
});
async function scratch() {
  await mkdir(join(process.cwd(), ".local"), { recursive: true });
  const dir = await mkdtemp(join(process.cwd(), ".local/proto-read-"));
  dirs.push(dir);
  return dir;
}

async function fakeConverter(dir: string, mode = "ok") {
  const path = join(dir, "traceconv.cjs");
  const script = `#!/usr/bin/env node
const fs = require('node:fs');
const [format, input, output] = process.argv.slice(2);
fs.writeFileSync(${JSON.stringify(join(dir, "args.json"))}, JSON.stringify({format, input, output, bytes: [...fs.readFileSync(input)]}));
if (${JSON.stringify(mode)} === 'fail') { console.error('synthetic conversion failure'); process.exit(1); }
fs.writeFileSync(output, ${JSON.stringify(mode === "invalid" ? "invalid JSON" : '{"traceEvents":[]}')});
`;
  await writeFile(path, script, { mode: 0o755 });
  return { path, sha256: createHash("sha256").update(script).digest("hex") };
}

it.each([
  "pb",
  "pb.gz",
])("converts .%s on the host and cleans temporary files", async (suffix) => {
  const dir = await scratch();
  const scratchDir = join(dir, "scratch");
  await mkdir(scratchDir);
  vi.stubEnv("RS_SCRATCH_TMPDIR", scratchDir);
  const converter = await fakeConverter(dir);
  const path = join(dir, `trace.${suffix}`);
  const proto = Buffer.from([0x0a, 0x00]);
  const bytes = suffix.endsWith("gz") ? gzipSync(proto) : proto;
  await writeFile(path, bytes);
  expect(await readTrace(path, converter)).toEqual({ traceEvents: [] });
  const args = JSON.parse(await readFile(join(dir, "args.json"), "utf8"));
  expect(args.output.startsWith(`${scratchDir}/gsw-traceconv-`)).toBe(true);
  expect(args.format).toBe("json");
  expect(args.bytes).toEqual([...proto]);
  expect(await readFile(path)).toEqual(bytes);
  await expect(access(args.output)).rejects.toThrow(/ENOENT/);
  if (suffix.endsWith("gz"))
    await expect(access(args.input)).rejects.toThrow(/ENOENT/);
});

it.each([
  "fail",
  "invalid",
])("cleans temporary output when conversion is %s", async (mode) => {
  const dir = await scratch();
  const converter = await fakeConverter(dir, mode);
  const path = join(dir, "trace.pb.gz");
  await writeFile(path, gzipSync(Buffer.from([0x0a, 0x00])));
  await expect(readTrace(path, converter)).rejects.toThrow(
    mode === "fail" ? /synthetic conversion failure/ : /JSON/,
  );
  const args = JSON.parse(await readFile(join(dir, "args.json"), "utf8"));
  await expect(access(args.input)).rejects.toThrow(/ENOENT/);
  await expect(access(args.output)).rejects.toThrow(/ENOENT/);
});

it("rejects an unpinned env converter before running it", async () => {
  const dir = await scratch();
  const converter = await fakeConverter(dir);
  vi.stubEnv("GSW_TRACECONV", converter.path);
  await expect(verifyTraceConverter()).rejects.toThrow(/sha256 mismatch/);
  await expect(access(join(dir, "args.json"))).rejects.toThrow(/ENOENT/);
});

it("names the fetcher when the env converter is missing", async () => {
  vi.stubEnv("GSW_TRACECONV", join(await scratch(), "missing"));
  await expect(verifyTraceConverter()).rejects.toThrow(/fetch-traceconv\.py/);
});

it("verifies a converter once per process", async () => {
  const dir = await scratch();
  const converter = await fakeConverter(dir);
  expect(await verifyTraceConverter(converter)).toBe(converter.path);
  await rm(converter.path);
  expect(await verifyTraceConverter(converter)).toBe(converter.path);
});

it.skipIf(!process.env.GSW_TRACECONV)(
  "converts a tiny synthetic Perfetto proto with the pinned binary",
  async () => {
    const dir = await scratch();
    const path = join(dir, "synthetic.pb.gz");
    // A Trace containing an empty TracePacket; no phone or process metadata.
    await writeFile(path, gzipSync(Buffer.from([0x0a, 0x00])));
    expect((await readTrace(path)).traceEvents).toEqual(expect.any(Array));
  },
);

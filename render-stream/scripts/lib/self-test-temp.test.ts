import { spawnSync } from "node:child_process";
import {
  existsSync,
  lstatSync,
  mkdirSync,
  mkdtempSync,
  readFileSync,
  rmSync,
  symlinkSync,
  utimesSync,
  writeFileSync,
} from "node:fs";
import { dirname, join } from "node:path";
import { afterEach, beforeEach, expect, it, vi } from "vitest";
import * as scratchDir from "./scratch-dir";
import { makeSelfTestTempDir, removeSelfTestTempDir } from "./self-test-temp";

let base: string;
const minute = 60_000;
const hour = 60 * minute;
const startTime = () => {
  const stat = readFileSync(`/proc/${process.pid}/stat`, "utf8");
  return stat.slice(stat.lastIndexOf(")") + 2).split(/\s+/)[19];
};
const liveOwner = () => ({ pid: process.pid, startTime: startTime() });
const deadOwner = () => ({
  pid: spawnSync(process.execPath, ["-e", ""]).pid,
  startTime: "0",
});

beforeEach(() => {
  mkdirSync(join(process.cwd(), ".local"), { recursive: true });
  base = mkdtempSync(join(process.cwd(), ".local/stale-root-test-"));
  vi.stubEnv("RS_SCRATCH_TMPDIR", base);
  vi.stubEnv("RS_SELF_TEST_KEEP_TMP", "");
});
afterEach(() => {
  vi.restoreAllMocks();
  vi.unstubAllEnvs();
  rmSync(base, { recursive: true, force: true });
});

function fakeRoot(
  name: string,
  age: number,
  owner?: ReturnType<typeof liveOwner>,
  parent = base,
) {
  const root = join(parent, name);
  mkdirSync(root);
  if (owner) writeFileSync(join(root, "owner.pid"), JSON.stringify(owner));
  const time = new Date(Date.now() - age);
  utimesSync(root, time, time);
  return root;
}
function sweep() {
  const root = makeSelfTestTempDir("case-");
  removeSelfTestTempDir(root);
}

it("records the current PID and process start time", () => {
  const root = makeSelfTestTempDir("case-");
  expect(JSON.parse(readFileSync(join(root, "owner.pid"), "utf8"))).toEqual(
    liveOwner(),
  );
  removeSelfTestTempDir(root);
});

it.each([
  false,
  true,
])("keeps nested roots under their registered parent (deeper: %s)", (deeper) => {
  const parent = makeSelfTestTempDir("parent-");
  const dir = deeper ? join(parent, "scenario") : parent;
  mkdirSync(dir, { recursive: true });
  const child = makeSelfTestTempDir(join(dir, "case-"));
  expect(dirname(child)).toBe(dir);
  removeSelfTestTempDir(parent);
  expect(existsSync(child)).toBe(false);
});

it("does not sweep unrelated shared siblings for a nested prefix", () => {
  const parent = makeSelfTestTempDir("parent-");
  const unrelated = fakeRoot("case-unrelated", 25 * hour);
  makeSelfTestTempDir(join(parent, "case-"));
  expect(existsSync(unrelated)).toBe(true);
  removeSelfTestTempDir(parent);
});

it("keeps a live owner even when the root is very old", () => {
  const root = fakeRoot("case-live", 48 * hour, liveOwner());
  sweep();
  expect(existsSync(root)).toBe(true);
});

it("removes an old root whose owner has exited", () => {
  const root = fakeRoot("case-dead", 11 * minute, deadOwner());
  sweep();
  expect(existsSync(root)).toBe(false);
});

it("keeps a young root whose owner has exited", () => {
  const root = fakeRoot("case-young", 9 * minute, deadOwner());
  sweep();
  expect(existsSync(root)).toBe(true);
});

it("removes an old root when a PID belongs to a different process", () => {
  const root = fakeRoot("case-reused", 11 * minute, {
    pid: process.pid,
    startTime: "0",
  });
  sweep();
  expect(existsSync(root)).toBe(false);
});

it("removes legacy roots after 24 hours while keeping younger ones", () => {
  const old = fakeRoot("case-legacy", 25 * hour);
  const young = fakeRoot("case-legacy-young", 23 * hour);
  sweep();
  expect(existsSync(old)).toBe(false);
  expect(existsSync(young)).toBe(true);
});

it("keeps roots with another prefix", () => {
  const root = fakeRoot("other-dead", 48 * hour, deadOwner());
  sweep();
  expect(existsSync(root)).toBe(true);
});

it("sweeps only once for each prefix and parent per process", () => {
  sweep();
  const root = fakeRoot("case-later", 48 * hour, deadOwner());
  sweep();
  expect(existsSync(root)).toBe(true);
  const other = fakeRoot("other-dead", 48 * hour, deadOwner());
  removeSelfTestTempDir(makeSelfTestTempDir("other-"));
  expect(existsSync(other)).toBe(false);
});

it("disables the sweep when evidence retention is requested", () => {
  vi.stubEnv("RS_SELF_TEST_KEEP_TMP", "1");
  const root = fakeRoot("case-dead", 48 * hour, deadOwner());
  const kept = makeSelfTestTempDir("case-");
  expect(existsSync(root)).toBe(true);
  expect(existsSync(kept)).toBe(true);
  vi.stubEnv("RS_SELF_TEST_KEEP_TMP", "");
  removeSelfTestTempDir(kept);
});

it("never traverses sibling symlinks or symlinks inside a removed root", () => {
  const target = fakeRoot("target", 48 * hour, deadOwner());
  writeFileSync(join(target, "evidence"), "keep");
  const link = join(base, "case-symlink");
  symlinkSync(target, link);
  const old = fakeRoot("case-dead", 48 * hour, deadOwner());
  symlinkSync(target, join(old, "nested"));
  const time = new Date(Date.now() - 48 * hour);
  utimesSync(old, time, time);
  sweep();
  expect(lstatSync(link).isSymbolicLink()).toBe(true);
  expect(existsSync(old)).toBe(false);
  expect(readFileSync(join(target, "evidence"), "utf8")).toBe("keep");
});

it("does not follow owner.pid symlinks", () => {
  const owner = join(base, "external-owner");
  writeFileSync(owner, JSON.stringify(deadOwner()));
  const root = fakeRoot("case-owner-link", 48 * hour);
  symlinkSync(owner, join(root, "owner.pid"));
  const time = new Date(Date.now() - 48 * hour);
  utimesSync(root, time, time);
  sweep();
  expect(existsSync(root)).toBe(true);
  expect(existsSync(owner)).toBe(true);
});

it("keeps roots whose owner marker cannot be interpreted safely", () => {
  const root = fakeRoot("case-invalid", 48 * hour);
  writeFileSync(join(root, "owner.pid"), "invalid");
  const time = new Date(Date.now() - 48 * hour);
  utimesSync(root, time, time);
  sweep();
  expect(existsSync(root)).toBe(true);
});

it("sweeps eligible tmpfs roots before falling back for insufficient capacity", () => {
  const tmpfs = join(base, "tmpfs");
  const fallback = join(base, "fallback");
  mkdirSync(tmpfs);
  mkdirSync(fallback);
  const dead = fakeRoot("case-dead", 11 * minute, deadOwner(), tmpfs);
  const live = fakeRoot("case-live", 48 * hour, liveOwner(), tmpfs);
  const fallbackDead = fakeRoot(
    "case-fallback-dead",
    11 * minute,
    deadOwner(),
    fallback,
  );
  vi.spyOn(scratchDir, "scratchTmpdir").mockImplementation((minFreeBytes) =>
    minFreeBytes === 0 ? tmpfs : fallback,
  );
  const root = makeSelfTestTempDir("case-");
  expect(dirname(root)).toBe(fallback);
  expect(existsSync(dead)).toBe(false);
  expect(existsSync(live)).toBe(true);
  expect(existsSync(fallbackDead)).toBe(false);
  removeSelfTestTempDir(root);
});

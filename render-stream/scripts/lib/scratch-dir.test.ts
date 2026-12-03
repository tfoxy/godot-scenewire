import * as nodeFs from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { afterEach, expect, it, vi } from "vitest";
import { scratchTmpdir } from "./scratch-dir";
import { makeSelfTestTempDir, removeSelfTestTempDir } from "./self-test-temp";

const dirs: string[] = [];
nodeFs.mkdirSync(join(process.cwd(), ".local"), { recursive: true });
afterEach(() => {
  vi.unstubAllEnvs();
  for (const dir of dirs.splice(0))
    nodeFs.rmSync(dir, { recursive: true, force: true });
});

function fakeFs() {
  vi.stubEnv("RS_SCRATCH_TMPDIR", "");
  return {
    accessSync: vi.fn(),
    chmodSync: vi.fn(),
    mkdirSync: vi.fn(),
    lstatSync: vi.fn(() => nodeFs.lstatSync(process.cwd())),
    statfsSync: vi.fn(() => ({
      ...nodeFs.statfsSync(process.cwd()),
      type: 0x01021994,
      bavail: 1024,
      bsize: 1024,
    })),
  };
}

it("honors an explicit override without probing the filesystem", () => {
  const fs = fakeFs();
  vi.stubEnv("RS_SCRATCH_TMPDIR", "/explicit/scratch");
  expect(scratchTmpdir(2 ** 40, fs)).toBe("/explicit/scratch");
  expect(fs.statfsSync).not.toHaveBeenCalled();
  expect(fs.mkdirSync).not.toHaveBeenCalled();
});

it("falls back when /dev/shm is missing", () => {
  const fs = fakeFs();
  fs.statfsSync.mockImplementation(() => {
    throw Object.assign(new Error("missing"), { code: "ENOENT" });
  });
  expect(scratchTmpdir(1, fs)).toBe(tmpdir());
});

it("falls back when tmpfs has insufficient free space", () => {
  const fs = fakeFs();
  expect(scratchTmpdir(1024 ** 2 + 1, fs)).toBe(tmpdir());
  expect(fs.mkdirSync).not.toHaveBeenCalled();
});

it("accepts exactly the requested free space", () => {
  const fs = fakeFs();
  expect(scratchTmpdir(1024 ** 2, fs)).toBe(
    `/dev/shm/gsw-${process.getuid?.()}`,
  );
});

it("falls back when /dev/shm is not tmpfs", () => {
  const fs = fakeFs();
  fs.statfsSync.mockReturnValue({ ...fs.statfsSync(), type: 0xef53 });
  expect(scratchTmpdir(1, fs)).toBe(tmpdir());
});

it("falls back when scratch is not writable", () => {
  const fs = fakeFs();
  fs.accessSync.mockImplementation(() => {
    throw Object.assign(new Error("denied"), { code: "EACCES" });
  });
  expect(scratchTmpdir(1, fs)).toBe(tmpdir());
});

it("rejects a symlink instead of changing its target's permissions", () => {
  const fs = fakeFs();
  fs.lstatSync.mockReturnValue({
    ...nodeFs.lstatSync(process.cwd()),
    isDirectory: () => true,
    isSymbolicLink: () => true,
  });
  expect(scratchTmpdir(1, fs)).toBe(tmpdir());
  expect(fs.chmodSync).not.toHaveBeenCalled();
});

it("creates a private directory and tightens an existing directory to 0700", () => {
  const fs = fakeFs();
  const base = nodeFs.mkdtempSync(join(process.cwd(), ".local/scratch-mode-"));
  dirs.push(base);
  const map = (path: nodeFs.PathLike) => String(path).replace("/dev/shm", base);
  const mappedFs: Parameters<typeof scratchTmpdir>[1] = {
    ...nodeFs,
    statfsSync: fs.statfsSync,
    mkdirSync: (path, options) => nodeFs.mkdirSync(map(path), options),
    lstatSync: (path) => nodeFs.lstatSync(map(path)),
    chmodSync: (path, mode) => nodeFs.chmodSync(map(path), mode),
    accessSync: (path, mode) => nodeFs.accessSync(map(path), mode),
  };
  const dir = map(scratchTmpdir(1, mappedFs));
  expect(nodeFs.statSync(dir).mode & 0o777).toBe(0o700);
  nodeFs.chmodSync(dir, 0o755);
  scratchTmpdir(1, mappedFs);
  expect(nodeFs.statSync(dir).mode & 0o777).toBe(0o700);
});

it("relocates self-test roots while preserving the prefix basename", () => {
  const base = nodeFs.mkdtempSync(join(process.cwd(), ".local/scratch-test-"));
  dirs.push(base);
  vi.stubEnv("RS_SCRATCH_TMPDIR", base);
  vi.stubEnv("RS_SELF_TEST_KEEP_TMP", "");
  const root = makeSelfTestTempDir("/unused/parent/example-test-");
  expect(root.startsWith(`${base}/example-test-`)).toBe(true);
  removeSelfTestTempDir(root);
  expect(nodeFs.existsSync(root)).toBe(false);
});

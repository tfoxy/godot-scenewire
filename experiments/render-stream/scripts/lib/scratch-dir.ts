import {
  accessSync,
  chmodSync,
  constants,
  lstatSync,
  mkdirSync,
  type Stats,
  type StatsFs,
  statfsSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

const scratchFs = {
  accessSync,
  chmodSync,
  lstatSync,
  mkdirSync,
  statfsSync,
};

/** Prefer private tmpfs scratch when it has room for the caller's working set. */
export function scratchTmpdir(
  minFreeBytes: number,
  fs: {
    accessSync: typeof accessSync;
    chmodSync: typeof chmodSync;
    mkdirSync: (
      path: string,
      options: { recursive: true; mode: number },
    ) => unknown;
    lstatSync: (
      path: string,
    ) => Pick<Stats, "uid" | "isDirectory" | "isSymbolicLink">;
    statfsSync: (path: string) => Pick<StatsFs, "type" | "bavail" | "bsize">;
  } = scratchFs,
): string {
  const override = process.env.RS_SCRATCH_TMPDIR;
  if (override) return override;
  const uid = process.getuid?.();
  if (uid === undefined) return tmpdir();
  try {
    const stats = fs.statfsSync("/dev/shm");
    if (
      stats.type !== 0x01021994 || // Linux TMPFS_MAGIC
      stats.bavail * stats.bsize < minFreeBytes
    )
      return tmpdir();
    fs.accessSync("/dev/shm", constants.W_OK);
    const dir = join("/dev/shm", `gsw-${uid}`);
    fs.mkdirSync(dir, { recursive: true, mode: 0o700 });
    const stat = fs.lstatSync(dir);
    if (!stat.isDirectory() || stat.isSymbolicLink() || stat.uid !== uid)
      return tmpdir();
    fs.chmodSync(dir, 0o700);
    fs.accessSync(dir, constants.W_OK);
    return dir;
  } catch {
    return tmpdir();
  }
}

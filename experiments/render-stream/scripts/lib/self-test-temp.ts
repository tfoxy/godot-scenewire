import {
  closeSync,
  constants as fsConstants,
  fstatSync,
  lstatSync,
  mkdtempSync,
  openSync,
  readdirSync,
  readFileSync,
  rmSync,
  writeFileSync,
} from "node:fs";
import { constants } from "node:os";
import { basename, dirname, join, resolve, sep } from "node:path";
import { scratchTmpdir } from "./scratch-dir";

const roots = new Set<string>();
const sweptPrefixes = new Set<string>();
let handlersInstalled = false;

function processStartTime(pid: number): string {
  const stat = readFileSync(`/proc/${pid}/stat`, "utf8");
  // comm (field 2) may itself contain spaces and closing parentheses.
  const startTime = stat.slice(stat.lastIndexOf(")") + 2).split(/\s+/)[19];
  if (!startTime || !/^\d+$/.test(startTime))
    throw new Error(`Invalid /proc/${pid}/stat start time`);
  return startTime;
}

function missing(error: unknown): boolean {
  return (error as NodeJS.ErrnoException).code === "ENOENT";
}

/** Unknown or unreadable owners are retained; only a proven dead owner is swept. */
function deadOwner(root: string): boolean | undefined {
  let fd: number;
  try {
    fd = openSync(
      join(root, "owner.pid"),
      fsConstants.O_RDONLY | fsConstants.O_NOFOLLOW | fsConstants.O_NONBLOCK,
    );
  } catch (error) {
    return missing(error) ? undefined : false;
  }
  try {
    if (!fstatSync(fd).isFile()) return false;
    const owner = JSON.parse(readFileSync(fd, "utf8"));
    if (
      !Number.isSafeInteger(owner.pid) ||
      owner.pid <= 0 ||
      typeof owner.startTime !== "string" ||
      !/^\d+$/.test(owner.startTime)
    )
      return false;
    try {
      return processStartTime(owner.pid) !== owner.startTime;
    } catch (error) {
      return missing(error);
    }
  } catch {
    return false;
  } finally {
    closeSync(fd);
  }
}

function sweepStaleRoots(parent: string, prefix: string): void {
  const key = join(parent, prefix);
  if (
    process.platform !== "linux" ||
    keepSelfTestTempDirs() ||
    sweptPrefixes.has(key)
  )
    return;
  sweptPrefixes.add(key);
  const now = Date.now();
  try {
    for (const name of readdirSync(parent)) {
      if (!name.startsWith(prefix)) continue;
      const root = join(parent, name);
      try {
        const stat = lstatSync(root);
        if (
          !stat.isDirectory() ||
          stat.isSymbolicLink() ||
          stat.uid !== process.getuid?.()
        )
          continue;
        const age = now - stat.mtimeMs;
        if (age <= 10 * 60_000) continue;
        const dead = deadOwner(root);
        if (dead === true || (dead === undefined && age > 24 * 60 * 60_000))
          rmSync(root, { recursive: true, force: true });
      } catch {
        // Another process may be creating or cleaning a sibling at the same time.
      }
    }
  } catch {
    // Sweeping is best-effort and must not prevent a self-test from starting.
  }
}

/** Retain self-test evidence when explicitly requested for debugging. */
export function keepSelfTestTempDirs(): boolean {
  return process.env.RS_SELF_TEST_KEEP_TMP === "1";
}

/** Create and register a temporary root before returning control to the event loop. */
export function makeSelfTestTempDir(prefix: string): string {
  if (!handlersInstalled) {
    handlersInstalled = true;
    for (const signal of ["SIGINT", "SIGTERM", "SIGHUP"] as const) {
      process.once(signal, () => {
        for (const root of roots) {
          try {
            removeSelfTestTempDir(root);
          } catch (error) {
            console.error(
              `Failed to remove self-test temp directory ${root}:`,
              error,
            );
          }
        }
        process.exit(128 + constants.signals[signal]);
      });
    }
  }
  const requestedParent = resolve(dirname(prefix));
  const nested = [...roots].some((root) => {
    const registered = resolve(root);
    return (
      requestedParent === registered ||
      requestedParent.startsWith(`${registered}${sep}`)
    );
  });
  const name = basename(prefix);
  let parent = requestedParent;
  if (!nested) {
    const eligible = scratchTmpdir(0);
    sweepStaleRoots(eligible, name);
    parent = scratchTmpdir(2 * 1024 ** 3);
    if (parent !== eligible) sweepStaleRoots(parent, name);
  }
  const root = mkdtempSync(join(parent, name));
  try {
    writeFileSync(
      join(root, "owner.pid"),
      JSON.stringify({
        pid: process.pid,
        startTime:
          process.platform === "linux" ? processStartTime(process.pid) : null,
      }),
      { mode: 0o600 },
    );
  } catch (error) {
    rmSync(root, { recursive: true, force: true });
    throw error;
  }
  roots.add(root);
  if (keepSelfTestTempDirs()) {
    console.error(`RS_SELF_TEST_KEEP_TMP=1: keeping ${root}`);
  }
  return root;
}

/** Remove a root (or a scenario directory), respecting the debugging override. */
export function removeSelfTestTempDir(root: string): void {
  if (!keepSelfTestTempDirs()) rmSync(root, { recursive: true, force: true });
  roots.delete(root);
}

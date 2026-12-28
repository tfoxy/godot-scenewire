// The content key of a gate 7 source run (D21 amended by GRT): a digest of every
// INPUT that shapes a native gate run's recordings, references and verdict, and nothing else. Two
// source runs with the same key are interchangeable whatever commit made them, so a source made
// by one increment (or by the native or GSW half of one validation) serves the next; any real
// input change gives another key, and source-run-valid refuses the old source.
//
// The key covers:
//   - template_sha256     the pinned Linux export template the fixtures run on;
//   - extension_sha256    the capture library the .gdextension names (the built .so's bytes);
//   - calibration_sha256  the calibration file the runners pass to every capture;
//   - receiver_template_sha256 and receiver_editor_sha256 identify the replay and import engines;
//   - receiver_core       RS_RECEIVER_CORE as the native receiver legs will see it (default rust);
//   - files_digest        every git-visible file (tracked, or untracked and not ignored: the
//                         working tree as it is, committed or not) under SOURCE_ROOTS, minus
//                         SOURCE_EXCLUDES -- by path and content.
// SOURCE_ROOTS is conservative: the native receiver and the Rust it runs (rs-core,
// rs-core-capi, rs-wt-client and the wtransport copy rs-net vendors), the capture library's
// source, every fixture, and all of scripts/ -- the runners,
// lib/legs.sh, the expected-value derivations and the gate checkers that write the source's
// result.json -- except files that only gate 7's browsers, the lock or the docs read
// (SOURCE_EXCLUDES). A new file under a root is IN the key until someone excludes it.

import { createHash } from "node:crypto";
import { existsSync, lstatSync, readFileSync, readlinkSync } from "node:fs";
import { homedir } from "node:os";
import { join } from "node:path";
import { JUDGE_CHILD_TIMEOUT_MS, judgeSpawnSync } from "./gate7-judge-child";
import { receiverIdentity } from "./receiver-engine";

export const PINNED_LINUX_TEMPLATE = join(
  homedir(),
  ".cache",
  "godot-render-stream",
  "templates",
  "4.5.1-stable",
  "linux_release.x86_64",
);

export const SOURCE_KEY_SCHEMA = "render-stream-source-key/2";

/** Repository-relative roots whose git-visible files are in the key. */
export const SOURCE_ROOTS = [
  "render-stream/receiver",
  "render-stream/capture",
  "render-stream/fixtures",
  "render-stream/rs-core",
  "render-stream/rs-core-capi",
  "render-stream/rs-wt-client",
  "render-stream/rs-net/vendor/wtransport",
  "render-stream/scripts",
];

/** Files under SOURCE_ROOTS that cannot change a native gate 0-6 run: gate 7's own runner,
 * checker, browser and device harnesses, the GSW bundle, the quiet lock (scheduling only), the
 * smoke tier, this cache, tests and docs. Anchored at render-stream/scripts/. */
export const SOURCE_EXCLUDES: RegExp[] = [
  /^render-stream\/scripts\/(README\.md|run-gate7\.sh|check-gate7\.ts|validate-increment\.sh|smoke-map\.json|source-cache\.sh)$/,
  /^render-stream\/scripts\/(gate7-|gate7x-|run-g7x-|profile-|sample-|analyze-deltas|compare-receiver-cores|replay-receiver-legs)/,
  /^render-stream\/scripts\/lib\/(gate7|browser-|device-|gsw-|quiet|source-key)/,
  /^render-stream\/scripts\/test\//,
  /\.md$/,
];

export interface SourceKeyInputs {
  schema: string;
  key: string;
  template_sha256: string | null;
  extension_sha256: string | null;
  calibration_sha256: string | null;
  receiver_template_sha256: string;
  receiver_editor_sha256: string;
  receiver_core: string;
  files_digest: string;
  files: number;
}

function sha256(buf: Buffer | string): string {
  return createHash("sha256").update(buf).digest("hex");
}

function fileSha(path: string | undefined): string | null {
  return path && existsSync(path) ? sha256(readFileSync(path)) : null;
}

/** The capture library's sha256: the `linux.x86_64` library a .gdextension names. */
export function extensionLibrarySha(extension: string): string | null {
  if (!existsSync(extension)) return null;
  const m = /^linux\.x86_64\s*=\s*"([^"]+)"/m.exec(
    readFileSync(extension, "utf8"),
  );
  return m && existsSync(m[1]) ? fileSha(m[1]) : null;
}

/** Repository-relative paths of the key's files, sorted. */
export function sourceKeyFiles(repoRoot: string): string[] {
  const r = judgeSpawnSync(
    "git",
    [
      "-C",
      repoRoot,
      "ls-files",
      "-z",
      "--cached",
      "--others",
      "--exclude-standard",
      "--",
      ...SOURCE_ROOTS,
    ],
    { encoding: "utf8", maxBuffer: 256 * 1024 * 1024 },
    { group: "provenance", view: repoRoot, checker: "git ls-files" },
    process.env.RS_JUDGE_OUT ?? repoRoot,
    JUDGE_CHILD_TIMEOUT_MS,
  );
  if (r.status !== 0) throw new Error(`git ls-files: ${r.stderr}`);
  return [...new Set(r.stdout.split("\0").filter(Boolean))]
    .filter((p) => !SOURCE_EXCLUDES.some((re) => re.test(p)))
    .filter((p) => existsSync(join(repoRoot, p)))
    .sort();
}

export function sourceKey(
  repoRoot: string,
  opts: {
    extension: string;
    template: string;
    calibration?: string;
    receiverCore?: string;
  },
): SourceKeyInputs {
  const files = sourceKeyFiles(repoRoot);
  const h = createHash("sha256");
  for (const p of files) {
    h.update(p);
    h.update("\0");
    // A tracked symlink (fixtures/track-input/addons/gsw_input points at a directory outside the
    // roots) is keyed by its target text: reading it as a file fails with EISDIR.
    const full = join(repoRoot, p);
    h.update(
      sha256(
        lstatSync(full).isSymbolicLink()
          ? `symlink:${readlinkSync(full)}`
          : readFileSync(full),
      ),
    );
    h.update("\n");
  }
  const parts = {
    ...receiverIdentity(),
    template_sha256: fileSha(opts.template),
    extension_sha256: extensionLibrarySha(opts.extension),
    calibration_sha256: fileSha(opts.calibration),
    receiver_core: opts.receiverCore ?? process.env.RS_RECEIVER_CORE ?? "rust",
    files_digest: h.digest("hex"),
  };
  const key = sha256(
    JSON.stringify({ schema: SOURCE_KEY_SCHEMA, ...parts }),
  ).slice(0, 32);
  return { schema: SOURCE_KEY_SCHEMA, key, ...parts, files: files.length };
}

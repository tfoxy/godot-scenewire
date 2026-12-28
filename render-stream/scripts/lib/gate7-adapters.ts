// Shared evidence helpers for gate 7 checks.

import { createHash } from "node:crypto";
import { existsSync, readFileSync } from "node:fs";
import { readFile } from "node:fs/promises";
import { join } from "node:path";
import { JUDGE_CHILD_TIMEOUT_MS, judgeSpawnSync } from "./gate7-judge-child";
import { type SourceKeyInputs, sourceKey } from "./source-key";

export interface Gate7Check {
  id: string;
  criterion: string;
  passed: boolean;
  /** false: reported, never part of gate_passed (Q7's "report only" rows). */
  gating: boolean;
  detail: string;
}

export function sha256File(path: string): string {
  return createHash("sha256").update(readFileSync(path)).digest("hex");
}

export async function readJson<T>(path: string): Promise<T | undefined> {
  try {
    return JSON.parse(await readFile(path, "utf8")) as T;
  } catch {
    return undefined;
  }
}

export interface SourceProvenance {
  schema?: string;
  /** GRT (schema /2): the content key over the source's inputs (lib/source-key.ts). */
  source_key?: string;
  source_inputs?: SourceKeyInputs;
  /** Where the run was made (or relocated to, by the source cache). */
  source_dir?: string;
  /** Informational since GRT: validity is the content key, not the commit. */
  git_commit?: string;
  git_dirty_digest?: string;
  extension_sha256?: string | null;
  template_sha256?: string;
  calibration_sha256?: string | null;
}

/** D21 as amended by GRT: why a source run's recorded provenance does not match the current
 * build. A schema /2 source must carry the same content key (lib/source-key.ts), naming each
 * input that differs; a schema /1 source (no key) keeps the old rule: same git commit and dirty
 * digest. Either way the capture library and template sha256 must match. Empty when valid. */
export function sourceProvenanceProblems(
  src: SourceProvenance,
  current: SourceProvenance,
): string[] {
  const problems: string[] = [];
  const keys: (keyof SourceProvenance)[] = [
    "extension_sha256",
    "template_sha256",
  ];
  for (const field of [
    "receiver_template_sha256",
    "receiver_editor_sha256",
  ] as const) {
    if (
      !src.source_inputs?.[field] ||
      src.source_inputs[field] !== current.source_inputs?.[field]
    )
      problems.push(`missing or stale ${field}`);
  }
  if (src.source_key !== undefined) {
    if (src.source_key !== current.source_key) {
      const a = src.source_inputs;
      const b = current.source_inputs;
      const parts = (
        [
          "template_sha256",
          "extension_sha256",
          "calibration_sha256",
          "receiver_template_sha256",
          "receiver_editor_sha256",
          "receiver_core",
          "files_digest",
        ] as const
      ).filter((k) => a?.[k] !== b?.[k]);
      problems.push(
        `source_key ${src.source_key} != current ${current.source_key} (differs in ${parts.join(", ") || "schema"})`,
      );
    }
  } else keys.unshift("git_commit", "git_dirty_digest");
  for (const key of keys)
    if (src[key] !== current[key])
      problems.push(`${key} ${src[key]} != current ${current[key]}`);
  return problems;
}

export function mk(
  id: string,
  criterion: string,
  problems: string[],
  ok: string,
  gating = true,
): Gate7Check {
  return {
    id,
    criterion,
    passed: problems.length === 0,
    gating,
    detail: problems.length === 0 ? ok : problems.join("; "),
  };
}

/** The current build's D21 provenance: the content key over the source's inputs (GRT,
 * lib/source-key.ts), the capture library's sha256 (the `linux.x86_64` library the .gdextension
 * names), the pinned template's and the calibration's sha256 and, informational only since GRT,
 * the git commit and a digest of the uncommitted state of the build's own paths. */
export function currentBuildProvenance(
  repoRoot: string,
  extension: string,
  template: string,
  calibration: string = join(
    repoRoot,
    "render-stream/calibration/godot-4.5.1-stable-linux-release.json",
  ),
): SourceProvenance {
  const git = (...args: string[]): string => {
    const r = judgeSpawnSync(
      "git",
      ["-C", repoRoot, ...args],
      {
        encoding: "utf8",
        maxBuffer: 256 * 1024 * 1024,
      },
      { group: "provenance", view: repoRoot, checker: "git" },
      process.env.RS_JUDGE_OUT ?? repoRoot,
      JUDGE_CHILD_TIMEOUT_MS,
    );
    if (r.status !== 0) throw new Error(`git ${args.join(" ")}: ${r.stderr}`);
    return r.stdout;
  };
  // The build under test: the receiver (native and web), the capture library's source and the
  // fixtures that make every recording. Checker and runner edits do not invalidate a source run.
  const built = [
    "render-stream/receiver",
    "render-stream/capture",
    "render-stream/fixtures",
  ];
  const dirty = createHash("sha256")
    .update(git("status", "--porcelain=v1", "-uall", "--", ...built))
    .update(git("diff", "HEAD", "--", ...built))
    .digest("hex");
  let extensionSha: string | null = null;
  if (existsSync(extension)) {
    const m = /^linux\.x86_64\s*=\s*"([^"]+)"/m.exec(
      readFileSync(extension, "utf8"),
    );
    extensionSha = m && existsSync(m[1]) ? sha256File(m[1]) : null;
  }
  const inputs = sourceKey(repoRoot, { extension, template, calibration });
  return {
    schema: "render-stream-gate7-source/2",
    source_key: inputs.key,
    source_inputs: inputs,
    git_commit: git("rev-parse", "HEAD").trim(),
    git_dirty_digest: dirty,
    extension_sha256: extensionSha,
    template_sha256: existsSync(template) ? sha256File(template) : undefined,
    calibration_sha256: inputs.calibration_sha256,
  };
}

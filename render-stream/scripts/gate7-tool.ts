#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Collect source provenance, cache keys and differential test inputs.

import { createHash } from "node:crypto";
import {
  existsSync,
  readdirSync,
  readFileSync,
  statSync,
  writeFileSync,
} from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

import { currentBuildProvenance } from "./lib/gate7-adapters";
import { PINNED_LINUX_TEMPLATE, sourceKey } from "./lib/source-key";

const SCRIPT_DIR = dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = resolve(SCRIPT_DIR, "..", "..");
function flag(argv: string[], name: string): string {
  const i = argv.indexOf(name);
  const v = i >= 0 ? argv[i + 1] : undefined;
  if (!v) throw new Error(`gate7-tool: ${name} is required`);
  return v;
}

async function main(): Promise<void> {
  const [command, ...argv] = process.argv.slice(2).filter((a) => a !== "--");
  if (command === "source-provenance") {
    const calAt = argv.indexOf("--calibration");
    const out = resolve(flag(argv, "--out"));
    const doc = {
      ...currentBuildProvenance(
        REPO_ROOT,
        resolve(flag(argv, "--extension")),
        PINNED_LINUX_TEMPLATE,
        calAt >= 0 ? resolve(argv[calAt + 1]) : undefined,
      ),
      source_dir: dirname(out),
      ...(argv.includes("--runner-exit")
        ? { runner_exit: Number(flag(argv, "--runner-exit")) }
        : {}),
    };
    writeFileSync(out, `${JSON.stringify(doc, null, 2)}\n`);
    return;
  }
  // GRT: the source content key (lib/source-key.ts), for run-gate7.sh's source cache.
  if (command === "source-key") {
    const calAt = argv.indexOf("--calibration");
    const k = sourceKey(REPO_ROOT, {
      extension: resolve(flag(argv, "--extension")),
      template: PINNED_LINUX_TEMPLATE,
      calibration:
        calAt >= 0
          ? resolve(argv[calAt + 1])
          : join(
              REPO_ROOT,
              "render-stream/calibration/godot-4.5.1-stable-linux-release.json",
            ),
    });
    if (argv.includes("--json")) console.log(JSON.stringify(k, null, 2));
    else console.log(k.key);
    return;
  }
  if (command === "source-inputs") {
    const inputs: {
      name: string;
      recording: string;
      store?: string;
      source: string;
    }[] = [];
    for (const pair of flag(argv, "--source").split(",").filter(Boolean)) {
      const eq = pair.indexOf("=");
      const gate = pair.slice(0, eq);
      const root = resolve(pair.slice(eq + 1));
      const seen = new Set<string>();
      const found: string[] = [];
      const walk = (dir: string, depth: number) => {
        if (depth > 3) return;
        for (const e of readdirSync(dir).sort()) {
          const p = join(dir, e);
          if (statSync(p).isDirectory()) walk(p, depth + 1);
          else if (
            /\/capture[^/]*\/recording[^/]*\.rs\d+$/.test(p) ||
            /\/live\/receiver\/received\.rs\d+$/.test(p)
          )
            found.push(p);
        }
      };
      if (existsSync(root)) walk(root, 0);
      for (const p of found) {
        const sha = createHash("sha256").update(readFileSync(p)).digest("hex");
        if (seen.has(sha)) continue;
        seen.add(sha);
        const store = join(p, "..", "store");
        inputs.push({
          name: `${gate}-${p
            .slice(root.length + 1)
            .replace(/\//g, "-")
            .replace(/\.rs\d+$/, "")}`,
          recording: p,
          ...(existsSync(store) ? { store } : {}),
          source: `${gate} source run`,
        });
      }
    }
    writeFileSync(
      resolve(flag(argv, "--out")),
      `${JSON.stringify({ schema: "render-stream-gate7-bench-inputs/1", inputs }, null, 2)}\n`,
    );
    console.log(`gate7-tool: ${inputs.length} source recordings`);
    return;
  }
  throw new Error(`gate7-tool: unknown command ${command ?? "<none>"}`);
}

main().catch((err: unknown) => {
  console.error(err);
  process.exitCode = 1;
});

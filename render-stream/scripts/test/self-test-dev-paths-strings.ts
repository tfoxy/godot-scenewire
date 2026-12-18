import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const checker = fileURLToPath(
  new URL("../check-dev-paths-strings.sh", import.meta.url),
);
const dir = makeSelfTestTempDir(join(tmpdir(), "dev-paths-strings-"));
let checks = 0;
try {
  for (const { kind, required, marker } of [
    {
      kind: "capture",
      required: ["GRC_EVIDENCE_DIR", "live-token", "live-track-"],
      marker: "result.json",
    },
    { kind: "net", required: ["live-cert-sha256"], marker: "wt-audio.json" },
  ]) {
    const off = join(dir, `${kind}-off.so`);
    const on = join(dir, `${kind}-on.so`);
    const incomplete = join(dir, `${kind}-incomplete.so`);
    writeFileSync(off, required.join("\0"));
    writeFileSync(on, [...required, marker].join("\0"));
    writeFileSync(incomplete, marker);

    for (const { lib, flags, diagnostic } of [
      { lib: on, flags: ["--on"] },
      {
        lib: off,
        flags: ["--on"],
        diagnostic: `missing development ${kind} marker ${marker}`,
      },
      { lib: off, flags: [] },
      {
        lib: on,
        flags: [],
        diagnostic: `found forbidden ${kind} marker ${marker}`,
      },
      {
        lib: incomplete,
        flags: ["--on"],
        diagnostic: `missing required ${kind} marker ${required[0]}`,
      },
    ]) {
      const args = [checker, "--kind", kind, lib, ...flags];
      const result = spawnSync("bash", args, { encoding: "utf8" });
      assert.equal(
        result.status,
        diagnostic ? 1 : 0,
        `${args.join(" ")}\n${result.stderr}`,
      );
      if (diagnostic)
        assert.ok(result.stderr.includes(diagnostic), result.stderr);
      checks++;
    }
  }
} finally {
  removeSelfTestTempDir(dir);
}
console.log(`PASS self-test-dev-paths-strings: ${checks} checks`);

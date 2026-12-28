// The Gate 7 judge must require a current, passing source with differential inputs.
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { currentBuildProvenance } from "../lib/gate7-adapters";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";
import { PINNED_LINUX_TEMPLATE } from "../lib/source-key";

const repo = fileURLToPath(new URL("../../../", import.meta.url));
const checker = fileURLToPath(new URL("../check-gate7.ts", import.meta.url));
const loader = import.meta.resolve("tsx");

const root = makeSelfTestTempDir("gate7-source");
try {
  const source = join(root, "gate0");
  const recording = join(source, "recording.rs2");
  const directory = join(source, "directory.rs2");
  const extension = join(root, "capture.gdextension");
  mkdirSync(source);
  mkdirSync(directory);
  writeFileSync(recording, "test recording");
  writeFileSync(extension, `linux.x86_64 = "${recording}"\n`);
  process.env.RS_RECEIVER_TEMPLATE = "/bin/true";
  process.env.RS_RECEIVER_EDITOR = "/bin/false";
  const provenance = currentBuildProvenance(
    repo,
    extension,
    PINNED_LINUX_TEMPLATE,
  );
  const json = (path: string, value: unknown) =>
    writeFileSync(path, JSON.stringify(value));
  json(join(source, "receiver-binary.json"), {
    sha256: provenance.source_inputs?.receiver_template_sha256,
  });
  json(join(source, "receiver-editor.json"), {
    sha256: provenance.source_inputs?.receiver_editor_sha256,
  });
  const cases = [
    { name: "failed-source", runnerExit: 1, detail: "gate_passed=false" },
    { name: "no-recordings", runnerExit: 0, detail: "no recordings" },
    { name: "directory-recording", runnerExit: 0, detail: "no recordings" },
    { name: "missing-source", runnerExit: 0, detail: "missing --source" },
    { name: "stale-provenance", runnerExit: 0, detail: "source_key" },
    { name: "unexplained-exit", runnerExit: 2, detail: "runner exit 2" },
    { name: "remote-skip", runnerExit: 1, detail: "tier-excused" },
  ];
  for (const { name, runnerExit, detail } of cases) {
    const out = join(root, name);
    const core = join(out, "rs-core");
    mkdirSync(core, { recursive: true });
    json(join(source, "gate7-source.json"), {
      ...provenance,
      ...(name === "stale-provenance" ? { source_key: "old" } : {}),
      runner_exit: runnerExit,
    });
    json(join(source, "result.json"), {
      gate_passed: name !== "failed-source" && name !== "remote-skip",
      checks: [
        { id: "fixture", passed: true },
        {
          id: name === "remote-skip" ? "timing-group" : "unrelated",
          passed: name !== "failed-source" && name !== "remote-skip",
        },
      ],
    });
    if (name === "remote-skip") {
      mkdirSync(join(source, "timing-group"));
      writeFileSync(
        join(source, "timing-group/skipped-remote.txt"),
        "timing group timing-group",
      );
    }
    json(join(core, "source-inputs.json"), {
      inputs:
        name === "no-recordings"
          ? []
          : [
              {
                source: "gate0 source run",
                recording:
                  name === "directory-recording" ? directory : recording,
              },
            ],
    });
    for (const [file, summary] of [
      ["goldens-native.log", "rs-core-check goldens: all checks passed"],
      ["goldens-wasm.log", "self-test-rs-core-wasm: 1/1 checks pass"],
      ["self-test-rs-core.log", "self-test-rs-core: all checks passed"],
    ]) {
      writeFileSync(join(core, file), summary);
      writeFileSync(join(core, `${file}.exit`), "0\n");
    }
    const run = spawnSync(
      process.execPath,
      [
        "--conditions=development",
        "--import",
        loader,
        checker,
        "--out",
        out,
        "--legs",
        "g7-0",
        "--receiver",
        "native",
        "--extension",
        extension,
        ...(name === "missing-source" ? [] : ["--source", `gate0=${source}`]),
      ],
      { encoding: "utf8" },
    );
    const expected = name === "remote-skip";
    assert.equal(run.status, expected ? 0 : 1, run.stderr || run.stdout);
    const report = JSON.parse(readFileSync(join(out, "result.json"), "utf8"));
    assert.equal(report.gate_passed, expected, run.stdout);
    const [row] = report.group_checks["g7-0"];
    assert.equal(row.id, "source-run-valid");
    assert.equal(row.ok, expected);
    assert.ok(row.detail.includes(detail), row.detail);
    console.log(`PASS ${name}: ${row.detail}`);
  }
} finally {
  removeSelfTestTempDir(root);
}

#!/usr/bin/env -S pnpm exec tsx --conditions=development
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import {
  copyFileSync,
  existsSync,
  mkdirSync,
  readdirSync,
  readFileSync,
  symlinkSync,
  writeFileSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { JudgeTimeout, judgeSpawnSync } from "../lib/gate7-judge-child";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const root = makeSelfTestTempDir(join(tmpdir(), "g7 judge reports-"));
const previous = { ...process.env };
const only = process.argv.find((arg) => arg.startsWith("--only="))?.slice(7);
const selected = (name: string) => !only || only === name;
const files = (dir: string): string[] =>
  existsSync(dir)
    ? readdirSync(dir, { withFileTypes: true }).flatMap((entry) =>
        entry.isDirectory()
          ? files(join(dir, entry.name))
          : [join(dir, entry.name)],
      )
    : [];
const dead = (pid: number) => {
  assert.equal(existsSync(`/proc/${pid}`), false, `PID ${pid} was not reaped`);
};
const checkTimeout = (out: string, marker: string, functionName?: string) => {
  const pid = Number(readFileSync(marker, "utf8"));
  const status = JSON.parse(
    readFileSync(join(out, "judge-timeout.json"), "utf8"),
  );
  assert.equal(status.status, "judge-timeout");
  assert.ok(status.hang_forest, "timeout must retain hang_forest");
  const forest = readFileSync(resolve(out, status.hang_forest), "utf8");
  assert.match(forest, /pid ppid state wchan elapsed_s threads cmdline/);
  assert.ok(
    forest.split("\n").some((line) => line.startsWith(`${pid} `)),
    `forest must list node PID ${pid}`,
  );
  const processBlocks = forest.trim().split(/\n(?=\d+ )/);
  for (const block of processBlocks) {
    const row = block.split("\n").find((line) => /^\d+ /.test(line));
    if (!row) continue;
    assert.match(
      block,
      /\n {2}threads:\n/,
      `PID ${row.split(" ")[0]} needs thread diagnostics`,
    );
  }
  const nodeBlock = processBlocks.find((block) => block.startsWith(`${pid} `));
  assert.ok(nodeBlock, `missing process block for PID ${pid}`);
  assert.match(
    nodeBlock,
    new RegExp(`\\n    tid=${pid} comm="[^"\\n]+" state=\\S wchan=\\S+`),
  );
  assert.ok(
    status.reports.length > 0,
    "timeout must retain diagnostic reports",
  );
  const reports = status.reports.map((path: string) =>
    JSON.parse(readFileSync(resolve(out, path), "utf8")),
  );
  for (const report of reports)
    assert.equal(
      "environmentVariables" in report,
      false,
      "reports must exclude environment variables",
    );
  if (functionName) {
    const stack = reports.find((item: { pid?: number }) => item.pid === pid);
    assert.ok(stack, `missing external stack for node PID ${pid}`);
    assert.ok(
      stack.callFrames.some(
        (frame: { functionName: string }) =>
          frame.functionName === functionName,
      ),
      `missing frame ${functionName} for node PID ${pid}`,
    );
  } else {
    const report = reports.find(
      (item: { header?: { processId: number } }) =>
        item.header?.processId === pid,
    );
    assert.ok(report, `missing report for node PID ${pid}`);
    assert.ok(report.javascriptStack, "report must contain javascriptStack");
  }
  const persisted = files(out).find((path) => path.endsWith("/status.json"));
  assert.ok(persisted, "supervisor status JSON must survive cleanup");
  const supervisor = JSON.parse(readFileSync(persisted, "utf8"));
  assert.equal(supervisor.timed_out, true);
  assert.ok(existsSync(resolve(persisted, "..", supervisor.hang_forest)));
  for (const path of supervisor.reports)
    assert.ok(existsSync(resolve(persisted, "..", path)));
  // Every process in the snapshot must be reaped, including pnpm and nested supervisors.
  for (const line of forest.trim().split("\n"))
    if (/^\d+ /.test(line)) dead(Number(line.split(" ")[0]));
  return { reports, forest };
};
try {
  delete process.env.RS_PHASE_LOG;
  delete process.env.RS_JUDGE_OUT;
  process.env.NODE_OPTIONS =
    `${process.env.NODE_OPTIONS ?? ""} --no-warnings`.trim();
  if (selected("direct")) {
    const out = join(root, "direct");
    process.env.RS_JUDGE_OUT = out;
    const marker = join(root, "direct.pid");
    assert.throws(
      () =>
        judgeSpawnSync(
          process.execPath,
          [
            "-e",
            `require('node:fs').writeFileSync(${JSON.stringify(marker)},String(process.pid));setInterval(()=>{},1000)`,
          ],
          { encoding: "utf8" },
          { group: "g7-6", view: "test-view", checker: "blocked.js" },
          out,
          2000,
        ),
      JudgeTimeout,
    );
    checkTimeout(out, marker);
    console.log(
      "PASS direct: idle report excludes environment; forest retained and subtree reaped",
    );
  }
  if (selected("nested")) {
    const out = join(root, "nested");
    process.env.RS_JUDGE_OUT = out;
    const marker = join(root, "grandchild.pid");
    const caller = join(root, "nested.mjs");
    writeFileSync(
      caller,
      `import { judgeSpawnSync } from ${JSON.stringify(new URL("../lib/gate7-judge-child.ts", import.meta.url).href)};
judgeSpawnSync(process.execPath, ["-e", ${JSON.stringify(`require('node:fs').writeFileSync(${JSON.stringify(marker)},String(process.pid));setInterval(()=>{},1000)`)}], {encoding:"utf8"}, {group:"g7-6",view:"test-view",checker:"cmp-rec.ts"}, ${JSON.stringify(out)}, 60000);`,
    );
    assert.throws(
      () =>
        judgeSpawnSync(
          process.execPath,
          ["--import", "tsx", "--conditions=development", caller],
          { encoding: "utf8" },
          { group: "g7-6", view: "test-view", checker: "check-gate6.ts" },
          out,
          2000,
        ),
      JudgeTimeout,
    );
    checkTimeout(out, marker);
    console.log(
      "PASS nested: GRANDCHILD idle report excludes environment; subtree reaped",
    );
  }
  for (const name of ["busy", "atomics", "nested-busy"]) {
    if (!selected(name)) continue;
    const out = join(root, name);
    process.env.RS_JUDGE_OUT = out;
    const marker = join(root, `${name}.pid`);
    const parentMarker = join(root, `${name}-parent.pid`);
    const functionName = name === "atomics" ? "blocked" : "stuckDecode";
    const body =
      name === "atomics"
        ? "Atomics.wait(new Int32Array(new SharedArrayBuffer(4)),0,0)"
        : "while(true){}";
    const script = `require('node:fs').writeFileSync(${JSON.stringify(marker)},String(process.pid));function ${functionName}(){${body}};function outer(){${functionName}()};outer();`;
    let args = ["-e", script];
    if (name === "busy") {
      // A real tsx child exercises the loader used by the synchronous decode/compare checkers.
      const caller = join(root, "busy.ts");
      writeFileSync(caller, script);
      args = ["--import", "tsx", "--conditions=development", caller];
    } else if (name === "nested-busy") {
      const caller = join(root, "nested-busy.mjs");
      writeFileSync(
        caller,
        `import { judgeSpawnSync } from ${JSON.stringify(new URL("../lib/gate7-judge-child.ts", import.meta.url).href)};
import { writeFileSync } from 'node:fs';
writeFileSync(${JSON.stringify(parentMarker)}, String(process.pid));
judgeSpawnSync(process.execPath, ["-e", ${JSON.stringify(script)}], {encoding:"utf8"}, {group:"g7-6",view:"blank-view",checker:"cmp-rec.ts"}, ${JSON.stringify(out)}, 60000);`,
      );
      args = ["--import", "tsx", "--conditions=development", caller];
    }
    const started = performance.now();
    assert.throws(
      () =>
        judgeSpawnSync(
          process.execPath,
          args,
          { encoding: "utf8" },
          { group: "g7-6", view: "blank-view", checker: name },
          out,
          2000,
        ),
      JudgeTimeout,
    );
    assert.ok(
      performance.now() - started < 8000,
      "deadline diagnostics must fit the 5 s grace plus cleanup",
    );
    const captured = checkTimeout(out, marker, functionName);
    if (name === "nested-busy") {
      const parentPid = Number(readFileSync(parentMarker, "utf8"));
      assert.ok(
        captured.forest
          .split("\n")
          .some((line) => line.startsWith(`${parentPid} `)),
      );
      // Native spawnSync cannot service inspector activation; its busy descendant still can.
      assert.equal(
        captured.reports.some(
          (report: { pid?: number }) => report.pid === parentPid,
        ),
        false,
      );
    }
    console.log(
      `PASS ${name}: named frame ${functionName} from ${name === "nested-busy" ? "GRANDCHILD" : "child"}; subtree reaped within deadline grace`,
    );
  }
  if (selected("save-error")) {
    delete process.env.RS_JUDGE_OUT;
    const out = join(root, "save-error");
    mkdirSync(out);
    writeFileSync(join(out, "judge-reports"), "not a directory");
    assert.throws(
      () =>
        judgeSpawnSync(
          process.execPath,
          ["-e", "setInterval(()=>{},1000)"],
          { encoding: "utf8" },
          { group: "test", view: "test-view", checker: "save-error" },
          out,
          1000,
        ),
      JudgeTimeout,
    );
    const status = JSON.parse(
      readFileSync(join(out, "judge-timeout.json"), "utf8"),
    );
    assert.equal(status.status, "judge-timeout");
    assert.match(status.diagnostics_error, /ENOTDIR/);
    assert.ok(
      existsSync(join(status.diagnostics_directory, "hang-forest.txt")),
      "only copy must survive saving failure",
    );
    assert.ok(
      files(status.diagnostics_directory).some((path) =>
        /report\..*\.json$/.test(path),
      ),
    );
    removeSelfTestTempDir(status.diagnostics_directory);
    console.log(
      "PASS save-error: ENOTDIR preserves JudgeTimeout, index and temporary diagnostics",
    );
  }
  if (selected("report-setup")) {
    const privateTmp = join(root, "report-setup-tmp");
    const out = join(root, "report-setup");
    mkdirSync(privateTmp);
    mkdirSync(out);
    writeFileSync(join(out, "judge-reports"), "not a directory");
    process.env.RS_JUDGE_OUT = out;
    const previousTmpdir = process.env.TMPDIR;
    process.env.TMPDIR = privateTmp;
    try {
      const args = [
        "-e",
        'process.stdout.write("ok");process.stderr.write("checker stderr")',
      ];
      const baseline = spawnSync(process.execPath, args, { encoding: "utf8" });
      const actual = judgeSpawnSync(
        process.execPath,
        args,
        { encoding: "utf8" },
        { group: "test", view: "test-view", checker: "report-setup-pass" },
        out,
        2000,
      );
      for (const key of ["status", "signal", "stdout", "stderr"] as const)
        assert.deepEqual(actual[key], baseline[key], key);
      assert.deepEqual(
        readdirSync(privateTmp).filter((name) =>
          name.startsWith("judge-child-"),
        ),
        [],
        "passing child must leave no private temporary directories",
      );
      console.log(
        "PASS report-setup passing: ENOTDIR preserves baseline result and leaves no private temp directories",
      );
      assert.throws(
        () =>
          judgeSpawnSync(
            process.execPath,
            ["-e", "setInterval(()=>{},1000)"],
            { encoding: "utf8" },
            { group: "test", view: "test-view", checker: "report-setup-hang" },
            out,
            1000,
          ),
        JudgeTimeout,
      );
      const status = JSON.parse(
        readFileSync(join(out, "judge-timeout.json"), "utf8"),
      );
      try {
        assert.equal(status.status, "judge-timeout");
        assert.match(status.diagnostics_error, /ENOTDIR/);
        assert.ok(
          status.diagnostics_directory.startsWith(`${privateTmp}/judge-child-`),
        );
        assert.ok(
          existsSync(join(status.diagnostics_directory, "hang-forest.txt")),
        );
        assert.ok(
          files(status.diagnostics_directory).some((path) =>
            /report\..*\.json$/.test(path),
          ),
          "fallback must retain a Node report",
        );
      } finally {
        removeSelfTestTempDir(status.diagnostics_directory);
      }
      assert.deepEqual(
        readdirSync(privateTmp).filter((name) =>
          name.startsWith("judge-child-"),
        ),
        [],
      );
      console.log(
        "PASS report-setup hanging: JudgeTimeout retains index, diagnostics_error, forest and fallback report",
      );
    } finally {
      if (previousTmpdir === undefined) delete process.env.TMPDIR;
      else process.env.TMPDIR = previousTmpdir;
    }
  }
  if (selected("passing")) {
    const out = join(root, "passing");
    process.env.RS_JUDGE_OUT = out;
    const args = [
      "-e",
      'process.stdout.write("checker output\\n");process.stderr.write("checker stderr\\n")',
    ];
    const baseline = spawnSync(process.execPath, args, { encoding: "utf8" });
    const actual = judgeSpawnSync(
      process.execPath,
      args,
      { encoding: "utf8" },
      { group: "test", view: "native-view", checker: "passing" },
      out,
      2000,
    );
    for (const key of [
      "status",
      "signal",
      "stdout",
      "stderr",
      "output",
      "error",
    ] as const)
      assert.deepEqual(actual[key], baseline[key], key);
    assert.equal(
      files(out).length,
      0,
      "passing child must produce no diagnostics",
    );
    const env = judgeSpawnSync(
      process.execPath,
      ["-p", "process.env.NODE_OPTIONS"],
      {
        encoding: "utf8",
        env: {
          ...process.env,
          NODE_OPTIONS: "--no-warnings --stack-trace-limit=17",
        },
      },
      { group: "test", view: "native-view", checker: "env" },
      out,
      2000,
    );
    assert.equal(env.status, 0, env.stderr);
    assert.match(env.stdout, /--no-warnings --stack-trace-limit=17/);
    console.log(
      "PASS passing: status/output unchanged, no reports, NODE_OPTIONS preserved",
    );
  }
  if (selected("artifact")) {
    const report = "judge-reports/g7-6-test-view-check-gate6.ts/report.1.json";
    const forest =
      "judge-reports/g7-6-test-view-check-gate6.ts/deadline/hang-forest.txt";
    for (const repeat of ["v", "v2"]) {
      const run = join(root, repeat, "g7-test", "run");
      mkdirSync(
        join(run, "judge-reports", "g7-6-test-view-check-gate6.ts", "deadline"),
        { recursive: true },
      );
      writeFileSync(join(run, "..", "rc"), "1\n");
      writeFileSync(join(run, report), "x".repeat(400000));
      writeFileSync(join(run, forest), "node forest");
      writeFileSync(
        join(run, "judge-timeout.json"),
        JSON.stringify({ hang_forest: forest, reports: [report] }),
      );
    }
    const workflow = readFileSync(
      new URL(
        "../../../.github/workflows/remote-validate.yml",
        import.meta.url,
      ),
      "utf8",
    );
    const start = workflow.indexOf(
      "          # every failing repeat's evidence",
    );
    assert.ok(start >= 0, "workflow must collect failing repeats");
    const end = workflow.indexOf("\n          true", start);
    const art = join(root, "jobs", "job-fixture");
    mkdirSync(art, { recursive: true });
    const result = spawnSync("bash", ["-c", workflow.slice(start, end)], {
      encoding: "utf8",
      env: {
        ...process.env,
        RUNNER_TEMP: root,
        ID: "g7-test",
        LABEL: "fixture",
        art,
      },
    });
    assert.equal(result.status, 0, result.stderr);
    mkdirSync(join(root, "failing"));
    const merge = workflow
      .split("\n")
      .find((line) => line.includes("for ev in jobs/*/evidence/*;"));
    assert.ok(merge, "workflow must merge failing evidence");
    const merged = spawnSync("bash", ["-c", merge], {
      cwd: root,
      encoding: "utf8",
    });
    assert.equal(merged.status, 0, merged.stderr);
    for (const label of ["fixture", "fixture-r2"]) {
      const run = join(root, "failing", label, "run");
      assert.equal(readFileSync(join(run, report), "utf8").length, 400000);
      assert.equal(readFileSync(join(run, forest), "utf8"), "node forest");
      assert.deepEqual(
        JSON.parse(readFileSync(join(run, "judge-timeout.json"), "utf8")),
        { hang_forest: forest, reports: [report] },
      );
    }
    assert.match(
      workflow,
      /name: job-\$\{\{ matrix.label \}\}\s+path: \$\{\{ runner.temp \}\}\/art/,
    );
    console.log(
      "PASS artifact: failing-evidence retains forests, untrimmed >300k reports and timeout indices for v and v2",
    );
  }
  if (selected("heartbeats")) {
    delete process.env.RS_JUDGE_OUT;
    // Run the real CLI with one-shot fixture copies so diagnostics do not depend on the
    // full HD raster matrix finishing within a process timeout on a contended machine.
    const checkout = join(root, "checker-source");
    const scripts = join(checkout, "scripts");
    mkdirSync(scripts, { recursive: true });
    const checker = join(scripts, "check-gate6.mts");
    copyFileSync(new URL("../check-gate6.ts", import.meta.url), checker);
    symlinkSync(
      fileURLToPath(new URL("../lib", import.meta.url)),
      join(scripts, "lib"),
    );
    symlinkSync(
      fileURLToPath(new URL("../make-features.ts", import.meta.url)),
      join(scripts, "make-features.ts"),
    );
    for (const fixture of ["gate6-scene", "gate6-hd"]) {
      const expected = JSON.parse(
        readFileSync(
          new URL(`../../fixtures/${fixture}/expected.json`, import.meta.url),
          "utf8",
        ),
      );
      expected.shots = expected.shots.slice(0, 1);
      const directory = join(checkout, "fixtures", fixture);
      mkdirSync(directory, { recursive: true });
      writeFileSync(join(directory, "expected.json"), JSON.stringify(expected));
    }
    const out = join(root, "checker");
    mkdirSync(out);
    writeFileSync(
      join(out, "legs.json"),
      JSON.stringify({ groups_run: ["g6a", "g6h", "g6b"] }),
    );
    const args = [
      "--import",
      "tsx",
      "--conditions=development",
      checker,
      "--out",
      out,
    ];
    const quiet = spawnSync(process.execPath, args, {
      encoding: "utf8",
      timeout: 60000,
    });
    assert.equal(quiet.status, 1, quiet.stderr);
    assert.doesNotMatch(quiet.stdout + quiet.stderr, /render-stream phase /);
    const baseline = JSON.parse(readFileSync(join(out, "result.json"), "utf8"));
    const heartbeat = join(root, "heartbeat.log");
    const enabled = spawnSync(process.execPath, args, {
      encoding: "utf8",
      timeout: 60000,
      env: { ...process.env, RS_PHASE_LOG: heartbeat },
    });
    assert.equal(enabled.status, quiet.status, enabled.stderr);
    assert.equal(enabled.stdout, quiet.stdout);
    const actual = JSON.parse(readFileSync(join(out, "result.json"), "utf8"));
    delete baseline.generated_at;
    delete actual.generated_at;
    assert.deepEqual(actual, baseline);
    const lines = readFileSync(heartbeat, "utf8");
    for (const group of ["g6a", "g6h", "g6b"])
      for (const event of ["start", "end"])
        assert.match(
          lines,
          new RegExp(`render-stream phase \\S+ judge/${group} ${event} `),
        );
    for (const phase of ["recording-decode", "wire-decode", "shot-compare"]) {
      const pending = new Map<string, number>();
      let starts = 0;
      for (const line of lines.trim().split("\n")) {
        const match = line.match(
          new RegExp(
            `^render-stream phase \\S+ judge/${phase} (start|end) (.+)$`,
          ),
        );
        if (!match) continue;
        const [, event, name] = match;
        const count = (pending.get(name!) ?? 0) + (event === "start" ? 1 : -1);
        assert.ok(count >= 0, `unmatched ${phase} end: ${name}`);
        pending.set(name!, count);
        if (event === "start") starts++;
      }
      assert.ok(starts > 0, `missing ${phase} heartbeat pairs`);
      for (const [name, count] of pending)
        assert.equal(count, 0, `unmatched ${phase} start: ${name}`);
    }
    console.log(
      "PASS heartbeats: unset check-gate6 emits none; enabled groups preserve verdict/output",
    );
  }
} finally {
  process.env = previous;
  removeSelfTestTempDir(root);
}

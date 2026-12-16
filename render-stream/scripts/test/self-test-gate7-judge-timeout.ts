#!/usr/bin/env -S pnpm exec tsx --conditions=development
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { JudgeTimeout, judgeSpawnSync } from "../lib/gate7-judge-child";
import { timeJudge } from "../lib/gate7-judge-timing";
import { phaseHeartbeat } from "../lib/phase-heartbeat";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const root = makeSelfTestTempDir(join(tmpdir(), "g7-judge-timeout-"));
const oldOut = process.env.RS_JUDGE_OUT;
const oldHeartbeat = process.env.RS_PHASE_LOG;
const markers: string[] = [];
const pidMarker = (name: string) => {
  const path = join(root, `${name}.pid`);
  markers.push(path);
  return path;
};
const state = (pid: number): string => {
  try {
    return readFileSync(`/proc/${pid}/stat`, "utf8")
      .split(") ")[1]!
      .split(" ")[0]!;
  } catch (error) {
    // ESRCH: the process exited between the open and the read.
    const code = (error as NodeJS.ErrnoException).code;
    if (code === "ENOENT" || code === "ESRCH") return "gone";
    throw error;
  }
};
const assertDead = async (path: string) => {
  const pid = Number(readFileSync(path, "utf8").trim());
  for (
    let attempt = 0;
    attempt < 100 && !["gone", "Z", "X"].includes(state(pid));
    attempt++
  )
    await delay(20);
  assert.ok(
    ["gone", "Z", "X"].includes(state(pid)),
    `${path}: PID ${pid} survived (${state(pid)})`,
  );
};
try {
  const out = join(root, "job", "g7-test", "run");
  const view = join(out, "test-view");

  process.env.RS_PHASE_LOG = join(root, "heartbeat.log");
  const grandchild = pidMarker("grandchild");
  await assert.rejects(
    timeJudge(out, "checker", { view }, async () =>
      judgeSpawnSync(
        "bash",
        ["-c", `sleep 30 & echo $! > "${grandchild}"; wait`],
        { encoding: "utf8" },
        { group: "g7-test", view, checker: "synthetic checker" },
        out,
        200,
      ),
    ),
    JudgeTimeout,
  );
  await assertDead(grandchild);
  console.log("PASS sleeping checker reports timeout and kills process group");

  delete process.env.RS_JUDGE_OUT;
  if (!process.argv.includes("--external-only")) {
    const nestedSupervisor = pidMarker("nested-supervisor");
    const nestedWorker = pidMarker("nested-worker");
    const nestedCommand = `timeout --signal=KILL 30s bash -c 'echo $$ > "${nestedWorker}"; exec sleep 30' >/dev/null 2>&1 & nested=$!; echo "$nested" > "${nestedSupervisor}"; wait`;
    assert.throws(
      () =>
        judgeSpawnSync(
          "bash",
          ["-c", nestedCommand],
          { encoding: "utf8" },
          { group: "nested", view, checker: "nested timeout" },
          join(root, "nested-out"),
          300,
        ),
      JudgeTimeout,
    );
    await assertDead(nestedSupervisor);
    await assertDead(nestedWorker);
    console.log(
      "PASS checker deadline kills nested supervisor and worker across process groups",
    );
  }

  for (const forceKill of [false, true]) {
    const outerSupervisor = pidMarker(`watchdog-${forceKill}-supervisor`);
    const externalNested = pidMarker(`watchdog-${forceKill}-nested`);
    const externalWorker = pidMarker(`watchdog-${forceKill}-worker`);
    const externalCommand = `echo "$PPID" > "${outerSupervisor}"; timeout --signal=KILL 30s bash -c 'echo $$ > "${externalWorker}"; exec sleep 30' >/dev/null 2>&1 & nested=$!; echo "$nested" > "${externalNested}"; wait`;
    const caller = join(root, `watchdog-${forceKill}-caller.mjs`);
    writeFileSync(
      caller,
      `import { judgeSpawnSync } from ${JSON.stringify(new URL("../lib/gate7-judge-child.ts", import.meta.url).href)};
${forceKill ? 'process.on("SIGTERM", () => {});' : ""}
judgeSpawnSync("bash", ["-c", ${JSON.stringify(externalCommand)}], { encoding: "utf8" }, { group: "external", view: "nested", checker: "sleep" }, ${JSON.stringify(out)}, 600000);`,
    );
    const watchdog = spawnSync(
      "timeout",
      [
        "-k",
        "1",
        "4",
        process.execPath,
        "--import",
        "tsx",
        "--conditions=development",
        caller,
      ],
      { encoding: "utf8", timeout: 10000, killSignal: "SIGKILL" },
    );
    if (forceKill)
      assert.ok(
        watchdog.status === 137 || watchdog.signal === "SIGKILL",
        watchdog.stderr,
      );
    else assert.equal(watchdog.status, 124, watchdog.stderr);
    await assertDead(outerSupervisor);
    await assertDead(externalNested);
    await assertDead(externalWorker);
    console.log(
      forceKill
        ? "PASS escalated watchdog SIGKILL leaves no checker subtree"
        : "PASS external watchdog kills caller and entire nested checker subtree",
    );
  }

  // A normal failed checker, including exit 137, must retain its original exit status.
  const failed = judgeSpawnSync(
    "bash",
    ["-c", "exit 137"],
    { encoding: "utf8" },
    { group: "test", view, checker: "failed" },
    root,
    5000,
  );
  assert.equal(failed.status, 137);
  console.log("PASS ordinary checker exit status unchanged");

  const job = join(root, "job");
  writeFileSync(
    join(job, "plan.json"),
    JSON.stringify({
      runs: [{ id: "g7-test", phase: "g7" }],
      skipped_targets: [],
      sabotage: false,
      tier: "full",
    }),
  );
  const summaryScript = new URL("../lib/validate-summary.py", import.meta.url)
    .pathname;
  const summary = spawnSync("python3", [summaryScript, job, "0", "1"], {
    encoding: "utf8",
  });
  assert.equal(summary.status, 1, summary.stderr);
  assert.match(summary.stdout, /judge-timeout/);
  const row = JSON.parse(
    readFileSync(join(job, "validate-summary.json"), "utf8"),
  ).runs[0];
  assert.equal(row.rc, "judge-timeout", "missing rc must retain timeout cause");
  assert.equal(row.judge_timeouts[0].checker, "synthetic checker");
  const fold = spawnSync(
    "python3",
    [
      "-c",
      `import importlib.util, json, sys
spec=importlib.util.spec_from_file_location('summary', sys.argv[1]); m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
r=json.load(open(sys.argv[2]))['runs'][0]
f=m.fold_shards([r], {'g7-test':2})[0]
assert f['rc']=='judge-timeout' and f['missing_shards']==1
assert f['judge_timeouts'][0]['checker']=='synthetic checker'
`,
      summaryScript,
      join(job, "validate-summary.json"),
    ],
    { encoding: "utf8" },
  );
  assert.equal(fold.status, 0, fold.stderr);
  console.log(
    "PASS summary and shard folding retain named judge-timeout and fail",
  );

  phaseHeartbeat("leg", "start", "gate6/receiver");
  phaseHeartbeat("leg", "end", "gate6/receiver exit=0");
  const heartbeats = readFileSync(join(root, "heartbeat.log"), "utf8");
  assert.match(heartbeats, /\d{4}-\d\d-\d\dT.*leg start gate6\/receiver/);
  assert.match(heartbeats, /judge\/checker start/);
  assert.match(heartbeats, /judge\/checker end/);
  console.log(
    "PASS timestamped leg and judge heartbeats bypass redirected runner output",
  );
} finally {
  // Markers are private to this test. Reap every survivor even when an assertion fails.
  for (const path of markers) {
    try {
      process.kill(Number(readFileSync(path, "utf8").trim()), "SIGKILL");
    } catch (error) {
      if (
        !["ENOENT", "ESRCH"].includes(
          (error as NodeJS.ErrnoException).code ?? "",
        )
      ) {
        console.error(error);
        process.exitCode = 1;
      }
    }
  }
  for (const [key, value] of [
    ["RS_JUDGE_OUT", oldOut],
    ["RS_PHASE_LOG", oldHeartbeat],
  ]) {
    if (value === undefined) delete process.env[key!];
    else process.env[key!] = value;
  }
  removeSelfTestTempDir(root);
}

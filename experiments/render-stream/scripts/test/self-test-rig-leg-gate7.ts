// Gate7 leg adapter contract, using a stub bench and real short-lived HTTP servers. No adb/browser.
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { existsSync, mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { join, resolve } from "node:path";
import { gunzipSync } from "node:zlib";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

// A fresh checkout (CI runners) has no .local yet.
mkdirSync(resolve(".local"), { recursive: true });
const root = makeSelfTestTempDir(resolve(".local/self-test-rig-leg-"));
const adapter = resolve("experiments/render-stream/scripts/rig-leg-gate7.sh");
let passed = 0;
const stub = join(root, "bench.cjs");
writeFileSync(
  stub,
  `#!/usr/bin/env node
const fs = require('node:fs'), path = require('node:path'), cp = require('node:child_process');
const argv = process.argv.slice(2), dir = process.env.RIG_LEG_DIR;
fs.writeFileSync(path.join(dir, 'argv.json'), JSON.stringify(argv));
const run = argv[argv.indexOf('--out') + 1];
const page = path.join(run, 'g7x-pages', 'tiny-gsw-rs-r1');
fs.mkdirSync(page, {recursive:true});
const row = {warmup:false, error:null, canvas:{width:2,height:2}, measured:{frames:11,first_seq:10,last_seq:20}, raf:{tp_ms:20},
 samples:[{kind:'transaction',seq:9,timestamp_ms:0},{kind:'transaction',seq:10,timestamp_ms:1000},{kind:'transaction',seq:20,timestamp_ms:3000}]};
if(process.env.CASE === 'fallback') for(const s of row.samples) delete s.timestamp_ms;
if(process.env.CASE === 'measured') row.measured_s = 0.125;
if(process.env.CASE === 'zero') row.measured_s = 0;
if(process.env.CASE === 'page-error') row.error = 'synthetic page failure';
let rows = [{warmup:true,measured_s:100},row];
if(['windows','query-windows','arms'].includes(process.env.CASE)) rows.push({...row,measured_s:0.75});
fs.writeFileSync(path.join(page,'result.json'), JSON.stringify({results:rows}));
if(['windows','query-windows','arms'].includes(process.env.CASE)) {
 fs.writeFileSync(path.join(page,'frame-budget.0-0.json'), JSON.stringify({marker:'first-window'}));
 fs.writeFileSync(path.join(page,'frame-budget.0-1.json'), JSON.stringify({marker:'second-window'}));
} else fs.writeFileSync(path.join(page,'frame-budget.json'), JSON.stringify({marker:'final'}));
fs.writeFileSync(path.join(page,'trace.json'), JSON.stringify({traceEvents:[]}));
if(process.env.CASE === 'rerun') {
 const second = page + '-rerun'; fs.mkdirSync(second);
 fs.copyFileSync(path.join(page,'result.json'), path.join(second,'result.json'));
 fs.copyFileSync(path.join(page,'trace.json'), path.join(second,'trace.json'));
 fs.writeFileSync(path.join(second,'frame-budget.json'), JSON.stringify({marker:'rerun'}));
}
fs.mkdirSync(path.join(run,'site'),{recursive:true});
if(!argv.includes('--trace-seconds')) {
 fs.copyFileSync(path.join(page,'result.json'),page + '.json');
 fs.rmSync(page,{recursive:true});
}
const evidence = path.join(run,'evidence','nonce'); fs.mkdirSync(evidence,{recursive:true});
fs.writeFileSync(path.join(evidence,'shot-tiny-f10.rgba'), Buffer.alloc(16,255));
const server = cp.spawn(process.execPath, ['-e',
 "const fs=require('node:fs');require('node:http').createServer((q,s)=>s.end('page')).listen(0,'127.0.0.1',function(){fs.writeFileSync(process.argv[1],String(this.address().port));})", path.join(dir,'port')], {stdio:'ignore'});
fs.writeFileSync(path.join(dir,'server.pid'),String(server.pid));
const ready = setInterval(() => {
 if(!fs.existsSync(path.join(dir,'port'))) return;
 clearInterval(ready);
 if(process.env.CASE === 'hang') { process.on('SIGTERM',()=>{}); setInterval(()=>{},1000); }
 else process.exit(process.env.CASE === 'failure' ? 7 : 0);
}, 10);
`,
  { mode: 0o755 },
);
function env(dir: string, mode: string) {
  const overrides: Record<string, object> = {
    options: {
      extra_query: "ff=1&label=a b;$literal",
      arm: "gsw-rs-inline",
      repeats: 3,
    },
    windows: {
      windows: "10-20,30-40",
      arms_json: join(root, "arms.json"),
      extra_query: "ff=1",
    },
    "query-windows": { extra_query: "windows=10-20,30-40&ff=1" },
    arms: { arms_json: join(root, "arms.json") },
    "no-trace": { trace_seconds: 0 },
    "default-trace": { trace_seconds: undefined },
  };
  return {
    ...process.env,
    GATE7_BENCH_CMD: stub,
    RIG_LEG_DIR: dir,
    RIG_LEG_ID: "test",
    RIG_LEG_ATTEMPT: "1",
    CASE: mode,
    RIG_LEG_JSON: JSON.stringify({
      id: "test",
      block: "test",
      arm: "candidate",
      args: {
        input: join(root, "inputs.json"),
        from: 10,
        to: 20,
        rs_build: join(root, "build"),
        gate7_env: "desktop",
        trace_seconds: 1,
        shot_seqs: [10, 20],
        rs_sabotage: ["drop-draws"],
        ...overrides[mode],
      },
    }),
  };
}
function read(dir: string, file: string) {
  return JSON.parse(readFileSync(join(dir, file), "utf8"));
}
async function serverStopped(dir: string) {
  const port = readFileSync(join(dir, "port"), "utf8");
  await assert.rejects(fetch(`http://127.0.0.1:${port}`), /fetch failed/);
  const pid = readFileSync(join(dir, "server.pid"), "utf8").trim();
  const stat = existsSync(`/proc/${pid}/stat`)
    ? readFileSync(`/proc/${pid}/stat`, "utf8")
    : "";
  assert(
    !stat || stat.slice(stat.lastIndexOf(")") + 2).startsWith("Z"),
    `server ${pid} still alive`,
  );
}
try {
  for (const mode of [
    "measured",
    "zero",
    "normal",
    "fallback",
    "rerun",
    "failure",
    "page-error",
    "options",
    "windows",
    "query-windows",
    "arms",
    "no-trace",
    "default-trace",
  ]) {
    const dir = join(root, mode);
    mkdirSync(dir);
    const run = spawn(adapter, [], {
      env: env(dir, mode),
      detached: true,
      timeout: 20_000,
    });
    let stderr = "";
    run.stderr?.on("data", (b) => {
      stderr += b;
    });
    const [code] = await once(run, "exit");
    assert.equal(
      code,
      mode === "failure" ? 7 : mode === "page-error" ? 1 : 0,
      stderr,
    );
    const result = read(dir, "leg-result.json");
    assert.equal(result.ok, mode !== "failure" && mode !== "page-error");
    passed++;
    assert.equal(
      result.measured_s,
      mode === "fallback"
        ? 0.22
        : mode === "measured"
          ? 0.125
          : mode === "zero"
            ? 0
            : ["windows", "query-windows", "arms"].includes(mode)
              ? 2.75
              : 2,
    );
    passed++;
    if (mode === "fallback") {
      assert.match(result.notes.join(" "), /fallback.*p50/);
      passed++;
    }
    if (!["no-trace", "default-trace"].includes(mode)) {
      if (["windows", "query-windows", "arms"].includes(mode)) {
        assert(!existsSync(join(dir, "frame-budget.json")));
        assert.equal(read(dir, "frame-budget.0-0.json").marker, "first-window");
        assert.equal(
          read(dir, "frame-budget.0-1.json").marker,
          "second-window",
        );
      } else
        assert.equal(
          read(dir, "frame-budget.json").marker,
          mode === "rerun" ? "rerun" : "final",
        );
      passed++;
      assert.deepEqual(
        JSON.parse(
          gunzipSync(readFileSync(join(dir, "trace.json.gz"))).toString(),
        ),
        { traceEvents: [] },
      );
      passed++;
    } else {
      assert(!existsSync(join(dir, "frame-budget.json")));
      assert(!existsSync(join(dir, "trace.json.gz")));
      passed++;
    }
    assert.equal(
      read(dir, "result.json").results.length,
      ["windows", "query-windows", "arms"].includes(mode) ? 3 : 2,
    );
    passed++;
    assert(existsSync(join(dir, "shots", "shot-tiny-f10.png")));
    assert(
      !existsSync(join(dir, "run", "evidence", "nonce", "shot-tiny-f10.rgba")),
    );
    assert(!existsSync(join(dir, "run", "site")));
    passed++;
    const argv = read(dir, "argv.json") as string[];
    for (const [flag, value] of [
      ["--arm", mode === "options" ? "gsw-rs-inline" : "gsw-rs"],
      ["--env", "desktop"],
      ["--warmup", "0"],
      ["--repeats", mode === "options" ? "3" : "1"],
      ["--missing", "skip"],
      ["--shot-seqs", "10,20"],
      ["--rs-sabotage", "drop-draws"],
    ])
      assert.equal(argv[argv.indexOf(flag) + 1], value);
    if (mode === "windows")
      assert(!argv.includes("--from") && !argv.includes("--to"));
    else {
      assert.equal(argv[argv.indexOf("--from") + 1], "10");
      assert.equal(argv[argv.indexOf("--to") + 1], "20");
    }
    assert(!argv.includes("--trace-from-seq"));
    if (["no-trace", "default-trace"].includes(mode))
      assert(!argv.includes("--trace-seconds"));
    else assert.equal(argv[argv.indexOf("--trace-seconds") + 1], "1");
    if (mode === "options")
      assert.equal(
        argv[argv.indexOf("--extra-query") + 1],
        "ff=1&label=a b;$literal",
      );
    if (mode === "windows") {
      assert.equal(argv[argv.indexOf("--windows") + 1], "10-20,30-40");
      assert.equal(argv[argv.indexOf("--extra-query") + 1], "ff=1");
    }
    if (mode === "windows" || mode === "arms")
      assert.equal(
        argv[argv.indexOf("--arms-json") + 1],
        join(root, "arms.json"),
      );
    if (mode === "query-windows")
      assert.equal(
        argv[argv.indexOf("--extra-query") + 1],
        "windows=10-20,30-40&ff=1",
      );
    passed++;
    if (mode === "rerun") {
      assert(existsSync(join(dir, "attempt1", "trace.json.gz")));
      passed++;
    }
    await serverStopped(dir);
    passed++;
  }
  const ungrouped = join(root, "ungrouped");
  mkdirSync(ungrouped);
  const direct = spawn(adapter, [], { env: env(ungrouped, "normal") });
  const [directCode] = await once(direct, "exit");
  assert.equal(directCode, 1);
  assert.match(
    read(ungrouped, "leg-result.json").notes.join(" "),
    /private process group/,
  );
  assert(!existsSync(join(ungrouped, "server.pid")));
  passed++;
  for (const signal of ["SIGTERM", "SIGINT", "SIGKILL"] as const) {
    const dir = join(root, signal);
    mkdirSync(dir);
    const child = spawn(adapter, [], {
      env: env(dir, "hang"),
      detached: true,
      stdio: ["ignore", "pipe", "pipe"],
    });
    let stderr = "";
    child.stderr?.on("data", (b) => {
      stderr += b;
    });
    const ended = once(child, "exit");
    const deadline = Date.now() + 10_000;
    while (!existsSync(join(dir, "port"))) {
      assert(
        Date.now() < deadline && child.exitCode === null,
        stderr || "bench startup timeout",
      );
      await new Promise((r) => setTimeout(r, 20));
    }
    assert(child.pid);
    if (signal === "SIGKILL") process.kill(-child.pid, signal);
    else child.kill(signal);
    const [code] = await ended;
    if (signal === "SIGKILL") assert.equal(code, null, stderr);
    else {
      assert.equal(code, signal === "SIGINT" ? 130 : 143, stderr);
      assert.equal(read(dir, "leg-result.json").ok, false);
    }
    passed++;
    await serverStopped(dir);
    passed++;
  }
  console.log(`self-test-rig-leg-gate7: ${passed} passed, 0 failed`);
} finally {
  removeSelfTestTempDir(root);
}

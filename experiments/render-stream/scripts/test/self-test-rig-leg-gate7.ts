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
const clock = {offset_ms:100,rtt_ms:2};
const started = Date.parse('2026-01-01T00:00:00.000Z');
const watchdog = {hiddenMs:0,hides:0,tpMs:20,longGaps:[]};
const stalled = {...row,repeat:2,window:0,arm:'candidate',measured_s:99,harness_valid:false,
 harness_reasons:['synthetic stall'],watchdog:{...watchdog,longGaps:[
 {gapMs:400,prevWorkMs:20,frame:8,seq:18,epoch_ms:started+1500+clock.offset_ms},
 {gapMs:300,prevWorkMs:280,frame:9,seq:19,epoch_ms:started+2000+clock.offset_ms},
 {gapMs:250,prevWorkMs:0,frame:10,seq:20,epoch_ms:started+2500+clock.offset_ms}]}};
let rows = [{warmup:true,measured_s:100},row];
if(process.env.CASE.startsWith('stalled') || process.env.CASE === 'legacy') {
 rows = [rows[0],{...row,repeat:1,harness_valid:true},stalled,{...row,repeat:3,harness_valid:true,measured_s:0.75}];
 if(process.env.CASE === 'legacy') {
  delete stalled.harness_valid; delete stalled.harness_reasons; delete stalled.window; delete stalled.arm;
  for(const gap of stalled.watchdog.longGaps) { delete gap.frame; delete gap.seq; delete gap.epoch_ms; }
 }
 if(process.env.CASE === 'stalled') {
  const polls = [
   {t_ms:900,end_ms:1000,payload:'do not copy'},
   {t_ms:800,end_ms:1099},
   {t_ms:1000,end_ms:1100},
   {t_ms:1200,end_ms:1300},
   {t_ms:1500,end_ms:1600},
   {t_ms:1501,end_ms:1550},
   {t_ms:1600,end_ms:1700}];
  fs.writeFileSync(path.join(run,'device-samples-test.json'),JSON.stringify({
   started_at:new Date(started).toISOString(),
   ...Object.fromEntries(['conditions','cpu_freq','meminfo','gpu_memory','foreground','page_marks'].map(k=>[k,polls]))}));
 }
}
if(process.env.CASE.startsWith('rerun')) rows = [rows[0],stalled];
if(['windows','query-windows','arms'].includes(process.env.CASE)) rows.push({...row,measured_s:0.75});
fs.writeFileSync(path.join(page,'result.json'), JSON.stringify({arm:'gsw-rs',clock,results:rows}));
if(['windows','query-windows','arms'].includes(process.env.CASE)) {
 fs.writeFileSync(path.join(page,'frame-budget.0-0.json'), JSON.stringify({marker:'first-window'}));
 fs.writeFileSync(path.join(page,'frame-budget.0-1.json'), JSON.stringify({marker:'second-window'}));
} else fs.writeFileSync(path.join(page,'frame-budget.json'), JSON.stringify({marker:'final'}));
if(process.env.CASE === 'gzip') {
 const gzip = require('node:zlib').gzipSync(JSON.stringify({traceEvents:[]}), {level:1});
 fs.writeFileSync(path.join(page,'trace.json.gz'), gzip);
 fs.writeFileSync(path.join(dir,'source-trace.gz'), gzip);
} else fs.writeFileSync(path.join(page,'trace.json'), JSON.stringify({traceEvents:[]}));
if(process.env.CASE.startsWith('rerun')) {
 const second = page + '-rerun'; fs.mkdirSync(second);
 fs.writeFileSync(path.join(second,'result.json'),JSON.stringify({arm:'gsw-rs',clock,results:[{warmup:true},row,{...stalled,repeat:3}]}));
 fs.copyFileSync(path.join(page,'trace.json'), path.join(second,'trace.json'));
 fs.writeFileSync(path.join(second,'frame-budget.json'), JSON.stringify({marker:'rerun'}));
}
fs.mkdirSync(path.join(run,'site'),{recursive:true});
if(!argv.includes('--trace-seconds')) {
 for(const stem of [page,page+'-rerun']) if(fs.existsSync(stem)) {
  fs.copyFileSync(path.join(stem,'result.json'),stem + '.json');
  fs.rmSync(stem,{recursive:true});
 }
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
      trace_compression: "none",
    },
    gzip: { trace_compression: "gzip" },
    windows: {
      windows: "10-20,30-40",
      arms_json: join(root, "arms.json"),
      extra_query: "ff=1",
    },
    "query-windows": { extra_query: "windows=10-20,30-40&ff=1" },
    arms: { arms_json: join(root, "arms.json") },
    "no-trace": { trace_seconds: 0 },
    "stalled-no-trace": { trace_seconds: 0 },
    "rerun-no-trace": { trace_seconds: 0 },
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
    "stalled",
    "measured",
    "zero",
    "normal",
    "gzip",
    "fallback",
    "rerun",
    "rerun-no-trace",
    "stalled-desktop",
    "legacy",
    "stalled-no-trace",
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
          : mode === "zero" || mode === "page-error"
            ? 0
            : ["windows", "query-windows", "arms"].includes(mode) ||
                mode.startsWith("stalled") ||
                mode === "legacy"
              ? 2.75
              : 2,
    );
    passed++;
    if (mode === "fallback") {
      assert.match(result.notes.join(" "), /fallback.*p50/);
      passed++;
    }
    if (
      ![
        "no-trace",
        "default-trace",
        "stalled-no-trace",
        "rerun-no-trace",
      ].includes(mode)
    ) {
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
      if (mode === "gzip") {
        assert.deepEqual(
          readFileSync(join(dir, "trace.json.gz")),
          readFileSync(join(dir, "source-trace.gz")),
        );
        passed++;
      }
    } else {
      assert(!existsSync(join(dir, "frame-budget.json")));
      assert(!existsSync(join(dir, "trace.json.gz")));
      passed++;
    }
    assert.equal(
      read(dir, "result.json").results.length,
      mode.startsWith("stalled") || mode === "legacy"
        ? 4
        : [
              "windows",
              "query-windows",
              "arms",
              "rerun",
              "rerun-no-trace",
            ].includes(mode)
          ? 3
          : 2,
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
    if (mode === "options" || mode === "gzip")
      assert.equal(
        argv[argv.indexOf("--trace-compression") + 1],
        mode === "gzip" ? "gzip" : "none",
      );
    else assert(!argv.includes("--trace-compression"));
    passed++;
    if (
      [
        "no-trace",
        "default-trace",
        "stalled-no-trace",
        "rerun-no-trace",
      ].includes(mode)
    )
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
    if (mode.startsWith("stalled") || mode === "legacy") {
      assert(!existsSync(join(dir, "run/g7x-pages/tiny-gsw-rs-r1-rerun")));
      assert(!existsSync(join(dir, "run/g7x-pages/tiny-gsw-rs-r1-rerun.json")));
      assert.match(
        result.notes.join(" "),
        mode === "legacy"
          ? /repeat 2.*window page.*arm gsw-rs.*1 rAF gap/
          : /repeat 2.*window 0.*arm candidate.*synthetic stall/,
      );
      const gaps = read(dir, "watchdog-gaps.json");
      assert.equal(gaps.length, 1);
      const { polls, ...gap } = gaps[0];
      assert.deepEqual(gap, {
        attempt: "final",
        repeat: 2,
        window: mode === "legacy" ? null : 0,
        arm: mode === "legacy" ? "gsw-rs" : "candidate",
        gapMs: 400,
        prevWorkMs: 20,
        frame: mode === "legacy" ? null : 8,
        seq: mode === "legacy" ? null : 18,
        epoch_ms:
          mode === "legacy" ? null : Date.parse("2026-01-01T00:00:00Z") + 1600,
        start_ms: mode === "stalled" ? 1100 : null,
        end_ms: mode === "stalled" ? 1500 : null,
      });
      if (mode === "stalled") {
        assert.equal(Object.keys(polls).length, 6);
        for (const stream of [
          "conditions",
          "cpu_freq",
          "meminfo",
          "gpu_memory",
          "foreground",
          "page_marks",
        ]) {
          const poll = (t_ms: number, end_ms: number) => ({
            stream,
            t_ms,
            end_ms,
          });
          assert.deepEqual(polls[stream], {
            overlaps: [poll(1000, 1100), poll(1200, 1300), poll(1500, 1600)],
            before: poll(800, 1099),
            after: poll(1501, 1550),
          });
        }
      } else assert.deepEqual(polls, {});
      passed += 7;
    } else if (mode.startsWith("rerun")) {
      assert(existsSync(join(dir, "attempt1", "result.json")));
      assert.equal(
        existsSync(join(dir, "attempt1", "trace.json.gz")),
        mode === "rerun",
      );
      const gaps = read(dir, "watchdog-gaps.json");
      assert.equal(gaps.length, 2);
      assert.deepEqual(
        gaps.map((g: { attempt: string; repeat: number; polls: object }) => [
          g.attempt,
          g.repeat,
          g.polls,
        ]),
        [
          ["final", 3, {}],
          ["attempt1", 2, {}],
        ],
      );
      assert.match(result.notes.join(" "), /attempt1.*repeat 2/);
      assert.match(result.notes.join(" "), /final.*repeat 3/);
      passed += 6;
    } else {
      assert.deepEqual(read(dir, "watchdog-gaps.json"), []);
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

// The native receiver over WebTransport against a real host (run-receiver-wt.sh runs it, after
// building). capture/build/rs_live_host serves a textured scene (--textures) on `ws` and `wt` to
// two headless receivers at once, each with an empty resource cache:
//   - each received file equals the hub's tap for its connection, byte for byte;
//   - the two recordings, replayed from their own caches, resolve the same state;
//   - live-carriers.json counts one resource GET per texture on each carrier, so an HTTP GET by the
//     WebTransport receiver fails;
//   - the host saw both receivers close with 1000.
// And that these fail: a wrong certificate hash, a missing one, a host killed mid-session. Then, a
// receiver quitting against a host that has stopped reading exits promptly. Last, Godot plays the
// host's audio track, over each carrier (receiver-audio.ts).
//
// Usage: receiver-wt.ts --godot PATH --editor PATH [--out DIR]
// DIR must be absent or empty; the default is artifacts/render-stream/receiver-wt/<UTC>. Nothing
// that was there before the run is removed.

import { type ChildProcess, spawn } from "node:child_process";
import {
  closeSync,
  existsSync,
  mkdirSync,
  openSync,
  readdirSync,
  readFileSync,
  writeFileSync,
} from "node:fs";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath } from "node:url";
import { parseArgs } from "node:util";
import { checkReceiver } from "../lib/receiver-engine";
import { audio } from "./receiver-audio";

const RS = resolve(dirname(fileURLToPath(import.meta.url)), "../..");
const HOST = join(RS, "capture/build/rs_live_host");
const MODULE = join(RS, "capture/build/librender_stream_net.so");
const RECEIVER = join(RS, "receiver");
const TOKEN = "5a".repeat(32);
const TEXTURES = 6;

const { values: args } = parseArgs({
  options: {
    godot: { type: "string" },
    editor: { type: "string" },
    out: { type: "string" },
  },
});
function usage(why: string): never {
  console.error(`receiver-wt: ${why}`);
  console.error("usage: receiver-wt.ts --godot PATH --editor PATH [--out DIR]");
  process.exit(2);
}

if (!args.godot) usage("--godot is required");
if (!args.editor) usage("--editor is required");
const EDITOR = args.editor;
const GODOT = args.godot;
// An empty path resolves to the working directory.
if (args.out !== undefined && args.out.trim() === "") usage("--out is empty");
const OUT = resolve(
  args.out ??
    join(
      RS,
      "../artifacts/render-stream/receiver-wt",
      new Date().toISOString().replace(/[-:.]/g, ""),
    ),
);
if (existsSync(OUT) && readdirSync(OUT).length > 0)
  usage(`${OUT} already holds files; pass a fresh --out`);
mkdirSync(OUT, { recursive: true });

let failed = 0;
function ok(cond: boolean, what: string): void {
  console.log(`${cond ? "ok  " : "FAIL"} ${what}`);
  if (!cond) failed++;
}

const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));

/** `promise`, or `null` after `ms`. */
async function within<T>(promise: Promise<T>, ms: number): Promise<T | null> {
  let timer: NodeJS.Timeout | undefined;
  const late = new Promise<null>((r) => {
    timer = setTimeout(() => r(null), ms);
  });
  try {
    return await Promise.race([promise, late]);
  } finally {
    clearTimeout(timer);
  }
}

const children = new Set<ChildProcess>();
process.on("exit", () => {
  for (const child of children) child.kill("SIGKILL");
});

interface Host {
  proc: ChildProcess;
  wsPort: number;
  wtPort: number;
  cert: string;
  exited: Promise<number | null>;
  /** Resolves once the host has printed `count` lines starting with `prefix`. */
  printed(prefix: string, count: number): Promise<void>;
  count(prefix: string): number;
}

async function startHost(dir: string): Promise<Host> {
  const proc = spawn(
    HOST,
    [
      "--carriers=ws,wt",
      `--net-module=${MODULE}`,
      `--textures=${TEXTURES}`,
      `--token=${TOKEN}`,
      `--tap-dir=${join(dir, "tap")}`,
      `--evidence-dir=${dir}`,
      `--summary=${join(dir, "live-summary.json")}`,
    ],
    { stdio: ["ignore", "pipe", openSync(join(dir, "host.stderr.log"), "w")] },
  );
  children.add(proc);
  const exited = new Promise<number | null>((r) =>
    proc.on("exit", (code) => {
      children.delete(proc);
      r(code);
    }),
  );
  const lines: string[] = [];
  const waiting = new Set<() => void>();
  createInterface({ input: proc.stdout! }).on("line", (line) => {
    lines.push(line);
    for (const check of waiting) check();
  });
  const count = (prefix: string) =>
    lines.filter((l) => l.startsWith(prefix)).length;
  const printed = (prefix: string, want: number) =>
    new Promise<void>((done) => {
      const check = () => {
        if (count(prefix) < want) return;
        waiting.delete(check);
        done();
      };
      waiting.add(check);
      check();
    });
  const value = (name: string) =>
    lines.find((l) => l.startsWith(`${name} `))?.slice(name.length + 1) ?? "";
  if ((await within(printed("RS_LIVE_HOST_CERT_SHA256", 1), 15000)) === null)
    throw new Error(`rs_live_host did not start: see ${dir}/host.stderr.log`);
  return {
    proc,
    wsPort: Number(value("RS_LIVE_HOST_PORT")),
    wtPort: Number(value("RS_LIVE_HOST_WT_PORT")),
    cert: value("RS_LIVE_HOST_CERT_SHA256"),
    exited,
    printed,
    count,
  };
}

interface Receiver {
  proc: ChildProcess;
  dir: string;
  exited: Promise<number | null>;
}

function receiver(dir: string, env: Record<string, string>): Receiver {
  mkdirSync(dir, { recursive: true });
  const inherited = Object.fromEntries(
    Object.entries(process.env).filter(([k]) => !k.startsWith("RS_RECEIVER_")),
  );
  const log = openSync(join(dir, "receiver.log"), "w");
  const argv = ["--headless"];
  checkReceiver(RECEIVER, GODOT, dir, argv);
  const proc = spawn(GODOT, argv, {
    cwd: RECEIVER,
    env: {
      ...inherited,
      RS_RECEIVER_OUT: join(dir, "applied.json"),
      RS_RECEIVER_CACHE_DIR: join(dir, "cache"),
      ...env,
    },
    stdio: ["ignore", log, log],
  });
  closeSync(log);
  children.add(proc);
  const exited = new Promise<number | null>((r) =>
    proc.on("exit", (code) => {
      children.delete(proc);
      r(code);
    }),
  );
  return { proc, dir, exited };
}

function live(dir: string, env: Record<string, string>): Receiver {
  const token = join(dirname(dir), "token");
  writeFileSync(token, `${TOKEN}\n`);
  return receiver(dir, {
    RS_RECEIVER_MODE: "live",
    RS_RECEIVER_TOKEN_FILE: token,
    ...env,
  });
}

const wsEnv = (host: Host) => ({
  RS_RECEIVER_URL: `ws://127.0.0.1:${host.wsPort}/render-stream`,
});
const wtEnv = (host: Host, cert = host.cert): Record<string, string> => ({
  RS_RECEIVER_WT_URL: `https://127.0.0.1:${host.wtPort}/render-stream`,
  ...(cert ? { RS_RECEIVER_WT_CERT_SHA256: cert } : {}),
});

interface Applied {
  status?: string;
  failure?: { reason: string; detail: string };
  transactions?: { seq: number }[];
  fetches?: { hash: string; content_encoding?: string; verified: boolean }[];
}

function applied(dir: string): Applied {
  const path = join(dir, "applied.json");
  return existsSync(path)
    ? (JSON.parse(readFileSync(path, "utf8")) as Applied)
    : {};
}

/** The hub's tap of each carrier's connection: its number and bytes. */
function taps(dir: string): Map<string, { n: number; bytes: Buffer }> {
  const out = new Map<string, { n: number; bytes: Buffer }>();
  const tap = join(dir, "tap");
  for (const file of existsSync(tap) ? readdirSync(tap) : []) {
    const match = /^live-(\d+)\.jsonl$/.exec(file);
    if (!match) continue;
    for (const line of readFileSync(join(tap, file), "utf8").split("\n")) {
      if (!line.includes('"open"')) continue;
      const { carrier } = JSON.parse(line) as { carrier?: string };
      const stream = join(tap, `stream-${match[1]}.rs24`);
      if (carrier && existsSync(stream))
        out.set(carrier, {
          n: Number(match[1]),
          bytes: readFileSync(stream),
        });
    }
  }
  return out;
}

/** The state after the recording's last transaction, replayed from that receiver's own cache. */
async function replay(dir: string): Promise<string | null> {
  const seq = applied(dir).transactions?.at(-1)?.seq;
  if (seq === undefined) return null;
  const out = join(dir, "replay");
  const run = receiver(out, {
    RS_RECEIVER_RECORDING: join(dir, "received.rs24"),
    RS_RECEIVER_CACHE_DIR: join(dir, "cache"),
    RS_RECEIVER_CACHE_MODE: "warm",
    RS_RECEIVER_STATE_SEQS: String(seq),
  });
  if ((await within(run.exited, 60000)) !== 0) return null;
  const states = join(out, "state");
  const [state] = existsSync(states) ? readdirSync(states) : [];
  return state ? readFileSync(join(states, state), "utf8") : null;
}

async function both(dir: string): Promise<void> {
  const host = await startHost(dir);
  const receivers = {
    ws: live(join(dir, "ws"), wsEnv(host)),
    wt: live(join(dir, "wt"), wtEnv(host)),
  };
  // Every texture fetched by both, then a moment to apply before the end record.
  const fetched = await within(
    host.printed("live: http GET 200", 2 * TEXTURES),
    60000,
  );
  ok(fetched !== null, "both receivers fetched every texture");
  await sleep(1000);
  host.proc.kill("SIGTERM");
  ok((await within(host.exited, 20000)) === 0, "the host exited 0");
  for (const [name, r] of Object.entries(receivers)) {
    const code = await within(r.exited, 30000);
    const report = applied(r.dir);
    ok(
      code === 0 && report.status === "ok",
      `${name} receiver: exit ${code}, ${report.status} ${report.failure?.detail ?? ""}`,
    );
  }

  const tapped = taps(dir);
  const summary = JSON.parse(
    readFileSync(join(dir, "live-summary.json"), "utf8"),
  ) as {
    connections: {
      connection: number;
      closed_by: string;
      close_code: number;
      acks: { applied: number };
    }[];
  };
  const carriers = JSON.parse(
    readFileSync(join(dir, "live-carriers.json"), "utf8"),
  ) as { carriers: { name: string; resource_gets: number }[] };
  for (const name of ["ws", "wt"] as const) {
    const tap = tapped.get(name);
    const path = join(dir, name, "received.rs24");
    const received = existsSync(path) ? readFileSync(path) : Buffer.alloc(0);
    ok(
      received.length > 0 && tap !== undefined && received.equals(tap.bytes),
      `${name} received == tap (${received.length} bytes)`,
    );
    const gets = carriers.carriers.find((c) => c.name === name)?.resource_gets;
    ok(
      gets === TEXTURES,
      `${name}: ${gets} resource GETs for ${TEXTURES} textures`,
    );
    const end = summary.connections.find((c) => c.connection === tap?.n);
    ok(
      end?.closed_by === "receiver" && end.close_code === 1000,
      `${name}: the host saw closed_by=${end?.closed_by} code=${end?.close_code}`,
    );
    ok((end?.acks.applied ?? 0) > 0, `${name}: applied and acknowledged`);
    const fetches = applied(join(dir, name)).fetches ?? [];
    ok(
      fetches.length === TEXTURES &&
        fetches.every((f) => f.verified) &&
        new Set(fetches.map((f) => f.hash)).size === TEXTURES &&
        fetches.some((f) => f.content_encoding === "zstd") &&
        fetches.some((f) => f.content_encoding === "identity"),
      `${name}: ${fetches.length} verified bodies, coded and identity`,
    );
  }

  const [ws, wt] = [
    await replay(join(dir, "ws")),
    await replay(join(dir, "wt")),
  ];
  ok(
    ws !== null && wt !== null && ws === wt,
    `both recordings resolve the same state (${ws?.length ?? 0} bytes)`,
  );
}

/** A receiver that must fail to connect; `why` is in its failure detail. */
async function refused(
  host: Host,
  dir: string,
  cert: string,
  why: RegExp,
  what: string,
): Promise<void> {
  const r = live(dir, wtEnv(host, cert));
  const code = await within(r.exited, 30000);
  const failure = applied(dir).failure;
  ok(
    code !== null &&
      code !== 0 &&
      failure?.reason === "live-connect-failed" &&
      why.test(failure.detail),
    `${what}: exit ${code}, ${failure?.reason}: ${failure?.detail}`,
  );
}

async function refusals(dir: string): Promise<void> {
  const host = await startHost(dir);
  await refused(
    host,
    join(dir, "wrong-hash"),
    "00".repeat(32),
    /close code 1006\): connect: /,
    "a wrong certificate hash fails",
  );
  await refused(
    host,
    join(dir, "no-hash"),
    "",
    /needs a certificate/,
    "a missing hash fails",
  );
  ok(host.count("live: opened") === 0, "the host admitted neither");
  host.proc.kill("SIGTERM");
  await host.exited;
}

async function killed(dir: string): Promise<void> {
  const host = await startHost(dir);
  const r = live(join(dir, "wt"), wtEnv(host));
  await within(host.printed("live: http GET 200", TEXTURES), 60000);
  await sleep(500);
  host.proc.kill("SIGKILL");
  // Nothing tells a QUIC client the host is gone: its idle timeout, 30 s, does.
  const code = await within(r.exited, 60000);
  const failure = applied(r.dir).failure;
  ok(
    code !== null && code !== 0 && failure?.reason === "live-disconnected",
    `a host killed mid-session fails: exit ${code}, ${failure?.reason}: ${failure?.detail}`,
  );
}

async function stopped(dir: string): Promise<void> {
  const host = await startHost(dir);
  const quitAfter = 3;
  const r = live(join(dir, "wt"), {
    ...wtEnv(host),
    RS_RECEIVER_QUIT_AFTER_S: String(quitAfter),
  });
  await within(host.printed("live: http GET 200", TEXTURES), 60000);
  await sleep(500);
  // Frozen: it reads nothing and acknowledges nothing, and the connection stays up.
  host.proc.kill("SIGSTOP");
  const since = Date.now();
  const code = await within(r.exited, 60000);
  const took = (Date.now() - since) / 1000;
  ok(
    code === 0 && applied(r.dir).status === "ok" && took < quitAfter + 7,
    `quitting against a host that stopped reading: exit ${code} after ${took.toFixed(1)} s (quit after ${quitAfter} s, idle timeout 30 s)`,
  );
  host.proc.kill("SIGKILL");
  await host.exited;
}

for (const [name, leg] of Object.entries({
  both,
  refusals,
  killed,
  stopped,
  audio: (dir: string) => audio(dir, EDITOR, ok),
})) {
  console.log(`receiver-wt: ${name}`);
  const dir = join(OUT, name);
  mkdirSync(dir, { recursive: true });
  try {
    await leg(dir);
  } catch (error) {
    ok(false, `${name}: ${(error as Error).message}`);
  }
}
console.log(`receiver-wt: ${failed === 0 ? "ok" : `${failed} failed`}; ${OUT}`);
process.exit(failed === 0 ? 0 : 1);

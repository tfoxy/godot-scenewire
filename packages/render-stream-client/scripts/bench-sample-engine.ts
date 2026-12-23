// Run from the repository root with tsx --conditions=development under quiet.sh exclusive,
// inside a quiet run the user approved (rig quiet --help).
// --base REF selects the comparison commit; --out FILE selects the text report.
// --pairs N permits a short correctness smoke; the measurement defaults to 100,000 pairs.
// --max-load N sets the starting load1 ceiling (default 4); both endpoint loads are reported.
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdirSync, writeFileSync } from "node:fs";
import { loadavg } from "node:os";
import { dirname, join, resolve } from "node:path";
import { setImmediate } from "node:timers/promises";
import { fileURLToPath, pathToFileURL } from "node:url";
import type { AudioContextLike } from "../src/audio/mainEngine";
import type { GodotSampleEngine } from "../src/audio/sampleEngine";
import type { openAudioTrack } from "../src/audio/session";
import type { TakeStore } from "../src/audio/takeStore";
import type { RenderStreamTransportEvents } from "../src/transport";

const root = fileURLToPath(new URL("../../../", import.meta.url));
const args = process.argv.slice(2);
function option(name: string, fallback: string): string {
  const at = args.indexOf(name);
  if (at === -1) return fallback;
  assert.ok(args[at + 1] && !args[at + 1].startsWith("--"), name);
  return args[at + 1];
}
const pairs = Number(option("--pairs", "100000"));
assert.ok(
  Number.isSafeInteger(pairs) && pairs > 0,
  "positive --pairs required",
);
const batchSize = 32;
const volumes = [1, 1, 1, 1, 1, 1, 1, 1];
const noop = () => {};

class StubNode {
  gain = { value: 1, setValueAtTime: noop };
  connect() {
    return this;
  }
  disconnect() {}
}
class StubSource extends StubNode {
  playbackRate = { setValueAtTime: noop };
  offset = { value: 0 };
  onended: (() => void) | null = null;
  start() {}
  stop() {}
}
class StubContext {
  currentTime = 0;
  sampleRate = 48000;
  destination = new StubNode();
  fetches = 0;
  decodes = 0;
  starts = 0;
  sources: StubSource[] = [];
  private bytes = Promise.resolve(new ArrayBuffer(64));
  private decoded = Promise.resolve({
    length: 480,
    numberOfChannels: 2,
    sampleRate: 48000,
    duration: 0.01,
  } as AudioBuffer);
  fetchAsset = () => {
    this.fetches++;
    return this.bytes;
  };
  decodeAudioData = () => {
    this.decodes++;
    return this.decoded;
  };
  createGain = () => new StubNode();
  createChannelSplitter = () => new StubNode();
  createChannelMerger = () => new StubNode();
  createConstantSource = () => new StubSource();
  createBufferSource = () => {
    const source = new StubSource();
    source.start = () => this.starts++;
    this.sources.push(source);
    return source;
  };
  getOutputTimestamp = () => ({ contextTime: 0, performanceTime: 0 });
  resume = async () => {};
}

async function arm(sourceRoot: string) {
  const moduleAt = (name: string) =>
    import(pathToFileURL(join(sourceRoot, "audio", `${name}.ts`)).href);
  const { GodotSampleEngine: Engine } = (await moduleAt("sampleEngine")) as {
    GodotSampleEngine: typeof GodotSampleEngine;
  };
  const { TakeStore: Store } = (await moduleAt("takeStore")) as {
    TakeStore: typeof TakeStore;
  };
  const { openAudioTrack: open } = (await moduleAt("session")) as {
    openAudioTrack: typeof openAudioTrack;
  };

  // Exercise a real audio session with a ready + empty snapshot and no sample events.
  const idle = new StubContext();
  const store = new Store();
  let events: RenderStreamTransportEvents | undefined;
  const track = open({
    url: "ws://localhost/unused",
    credential: "ab".repeat(32),
    reconnect: false,
    context: idle as unknown as AudioContextLike,
    fetchAsset: idle.fetchAsset,
    store,
    clock: {
      now: () => 0,
      random: () => 0.5,
      setTimeout: () => 0,
      clearTimeout: noop,
    },
    transport: (_endpoint, _protocol, on) => {
      events = on;
      return {
        send: noop,
        close: noop,
        fetchResource: async () => {
          throw new Error("unexpected resource fetch in idle session");
        },
      };
    },
  });
  await setImmediate();
  assert.ok(events, "session must open its stub transport");
  events.open();
  events.message(
    JSON.stringify({
      type: "track-ready",
      protocol: "render-stream-audio/1",
      source: 1,
      kind: "audio",
      format: "gsw-audio/1",
      down_format: null,
      keepalive_ms: 1000,
      max_message_bytes: 4096,
      rate: { messages_per_second: 1000, burst: 2000 },
      audio: {
        clock_us: 0,
        rate: 48000,
        lane_block_frames: 512,
        codec: "pcm16",
        godot: false,
        fmod: false,
        lanes: [],
      },
    }),
  );
  events.message(
    JSON.stringify({
      type: "audio-state",
      t: 0,
      s: 0,
      godot: null,
      fmod: null,
    }),
  );
  await setImmediate();
  assert.ok(track.ready, "empty session must accept ready");
  assert.ok(track.snapshot, "empty session must accept snapshot");
  const cache = Reflect.get(store, "sampleCache");
  const idleResult = {
    fetches: idle.fetches,
    decodes: idle.decodes,
    starts: idle.starts,
    cache_present: cache !== undefined,
    cache_map_allocated:
      cache !== undefined && Reflect.get(cache, "entries") !== undefined,
  };
  assert.equal(idleResult.fetches, 0);
  assert.equal(idleResult.decodes, 0);
  assert.equal(idleResult.starts, 0);
  assert.equal(idleResult.cache_map_allocated, false);
  track.close();
  await track.finished;

  // Unique hashes force one fetch/decode per pair in both arms. Batches bound the
  // live voice set so registration's voice scan cannot turn into a quadratic test.
  const hashes = Array.from({ length: pairs }, (_, i) =>
    i.toString(16).padStart(64, "0"),
  );
  async function measure() {
    const context = new StubContext();
    let failures = 0;
    const engine = new Engine(
      context as unknown as AudioContextLike,
      ["wav"],
      context.fetchAsset,
      () => 0,
      noop,
      () => failures++,
      undefined,
      Reflect.get(new Store(), "sampleCache"),
    );
    const at = performance.now();
    for (let begin = 0; begin < pairs; begin += batchSize) {
      const end = Math.min(pairs, begin + batchSize);
      for (let i = begin; i < end; i++) {
        engine.handle({
          type: "sample",
          id: i + 1,
          t: 0,
          s: i * 2,
          variants: [{ codec: "wav", hash: hashes[i], bytes: 64 }],
          channels: 2,
          rate: 48000,
          length_ms: 10,
          loop: { mode: "disabled", begin: 0, end: 0 },
          store: true,
        });
        engine.handle({
          type: "start",
          voice: i + 1,
          sample: i + 1,
          t: 0,
          s: i * 2 + 1,
          bus: 0,
          offset_s: 0,
          pitch: 1,
          volumes,
        });
      }
      // Drain fetch/decode promises and voice creation, including their CPU cost.
      await setImmediate();
      for (const source of context.sources) source.onended?.();
      context.sources.length = 0;
      for (let i = begin; i < end; i++) {
        // A naturally ended voice remains addressable until the host stops it.
        engine.handle({
          type: "stop",
          voice: i + 1,
          reason: "end",
          t: 0,
          s: pairs * 2 + i,
        });
        engine.handle({
          type: "sample-drop",
          id: i + 1,
          t: 0,
          s: pairs * 2 + i,
        });
      }
    }
    const nsPerPair = ((performance.now() - at) * 1e6) / pairs;
    assert.equal(failures, 0, "sample engine failures");
    assert.equal(context.fetches, pairs, "one fetch per unique hash");
    assert.equal(context.decodes, pairs, "one decode per unique hash");
    assert.equal(context.starts, pairs, "every voice must reach source.start");
    assert.equal(Reflect.get(engine, "voices").size, 0, "all voices retired");
    assert.equal(Reflect.get(engine, "samples").size, 0, "all samples dropped");
    engine.dispose();
    return {
      ns_per_pair: nsPerPair,
      fetches: context.fetches,
      decodes: context.decodes,
      starts: context.starts,
    };
  }
  await measure(); // One full discarded warmup in each fresh process.
  globalThis.gc?.();
  return { ...(await measure()), idle: idleResult };
}

if (args.includes("--source")) {
  console.log(JSON.stringify(await arm(resolve(option("--source", "")))));
} else {
  const maxLoad = Number(option("--max-load", "4"));
  assert.ok(
    Number.isFinite(maxLoad) && maxLoad >= 0,
    "nonnegative --max-load required",
  );
  const load1Start = loadavg()[0];
  assert.ok(
    load1Start <= maxLoad,
    `load average ${load1Start} exceeds ${maxLoad}; defer the timing run`,
  );
  const base = option("--base", "bbeb430e8ff74fa233e9da9eb037b5e437d6131e");
  const out = resolve(root, option("--out", ".local/h4/bench-results.txt"));
  const git = (...argv: string[]) =>
    execFileSync("git", ["-C", root, ...argv], { encoding: "utf8" }).trim();
  const baseCommit = git("rev-parse", "--verify", `${base}^{commit}`);
  const snapshot = join(root, ".local/h4", `base-${baseCommit}`);
  mkdirSync(snapshot, { recursive: true });
  // Extract committed sources into ignored scratch; never switch the working tree.
  const archive = execFileSync("git", [
    "-C",
    root,
    "archive",
    baseCommit,
    "packages/render-stream-client/src",
  ]);
  execFileSync("tar", ["-x", "-C", snapshot], { input: archive });
  const sources = {
    base: join(snapshot, "packages/render-stream-client/src"),
    head: join(root, "packages/render-stream-client/src"),
  };
  type Result = Awaited<ReturnType<typeof arm>>;
  const runs: { arm: "base" | "head"; result: Result }[] = [];
  for (let block = 0; block < 5; block++) {
    for (const name of ["base", "head", "head", "base"] as const) {
      const result: Result = JSON.parse(
        execFileSync(
          process.execPath,
          [
            ...process.execArgv,
            "--expose-gc",
            fileURLToPath(import.meta.url),
            "--source",
            sources[name],
            "--pairs",
            String(pairs),
          ],
          { encoding: "utf8", cwd: root },
        ),
      );
      runs.push({ arm: name, result });
      console.log(
        `${runs.length}/20 ${name}: ${result.ns_per_pair.toFixed(2)} ns/pair`,
      );
    }
  }
  const summary = (name: "base" | "head") => {
    const values = runs
      .filter((r) => r.arm === name)
      .map((r) => r.result.ns_per_pair)
      .sort((a, b) => a - b);
    return {
      median: (values[4] + values[5]) / 2,
      min: values[0],
      max: values[9],
      spread: values[9] - values[0],
    };
  };
  const a = summary("base"),
    b = summary("head");
  const delta = b.median - a.median;
  const spread = Math.max(a.spread, b.spread);
  const neutral = Math.abs(delta) <= spread;
  const load1End = loadavg()[0];
  const report = [
    `base=${baseCommit} head=${git("rev-parse", "HEAD")} node=${process.version}`,
    `load1_start=${load1Start.toFixed(2)} load1_end=${load1End.toFixed(2)} max_load=${maxLoad}`,
    `pairs/run=${pairs}; 10 measured runs/arm; 5 ABBA blocks; one discarded warmup/process; batch=${batchSize}; diag=off`,
    "ns/op means one sample+start pair, including promise settlement, source end, stop and sample-drop; stubs omit real network, codec and WebAudio costs.",
    ...runs.map(
      (r, i) =>
        `${i + 1} ${r.arm} ${r.result.ns_per_pair.toFixed(2)} ns/op fetch=${r.result.fetches} decode=${r.result.decodes} start=${r.result.starts} idle=${JSON.stringify(r.result.idle)}`,
    ),
    `base: median=${a.median.toFixed(2)} min=${a.min.toFixed(2)} max=${a.max.toFixed(2)} spread=${a.spread.toFixed(2)} ns/op`,
    `head: median=${b.median.toFixed(2)} min=${b.min.toFixed(2)} max=${b.max.toFixed(2)} spread=${b.spread.toFixed(2)} ns/op`,
    `delta=${delta.toFixed(2)} ns/op (${((100 * delta) / a.median).toFixed(2)}%); run spread=max(arm max-min)=${spread.toFixed(2)} ns/op; within spread=${neutral}`,
    `At x <= 0.05 registrations/s: delta*x=${(delta * 0.05).toFixed(2)} ns/s; head*x<=${(b.median * 0.05).toFixed(2)} ns/s; positive overhead bound=${(Math.max(0, delta) * 0.05).toFixed(2)} ns/s`,
    "The registration rate is the supplied workload bound, not measured by this synthetic benchmark.",
  ].join("\n");
  mkdirSync(dirname(out), { recursive: true });
  writeFileSync(out, `${report}\n`);
  console.log(report);
  if (!neutral) process.exitCode = 1;
}

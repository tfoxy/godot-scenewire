// The audio track played by Godot (receiver-wt.ts runs it), once over each carrier.
// capture/build/rs_live_host serves its synthetic audio source on `wt`, then on `ws` alone, so that
// the second run cannot use WebTransport; receiver/tests/audio_play_selftest.gd plays it through the
// adapter's classes in headless Godot, under the dummy audio driver, checks that the network thread
// is the carrier's, and records the player's bus. Here each recording is judged: the host's three
// tones, each at its frequency and level, or silence; and, from the preloaded
// receiver/tests/audio_mix_probe.c, that _mix never allocates and no audio network thread is left at
// the quit.
import { execFileSync, spawn } from "node:child_process";
import {
  existsSync,
  mkdirSync,
  openSync,
  readFileSync,
  writeFileSync,
} from "node:fs";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath } from "node:url";

const RS = resolve(dirname(fileURLToPath(import.meta.url)), "../..");
const HOST = join(RS, "capture/build/rs_live_host");
const MODULE = join(RS, "capture/build/librender_stream_net.so");
const RECEIVER = join(RS, "receiver");
const VIEW_TOKEN = "5a".repeat(32);

// The synthetic source's tones (capture/src/rs_audio_hub.cpp) and their peak, -12 dBFS.
export const TAKE_HZ = 468.75;
export const LANE_HZ = 1031.25;
export const SAMPLE_HZ = 1640;
export const PEAK = 8231 / 32768;
/** Below this peak (-60 dBFS) a tone is not there. */
const SILENT = 0.001;
/**
 * The share of a recording's windows that may be more than 1 dB off the tone. A thread that a loaded
 * machine holds up moves one lane block against the next, which takes a window or two; a track
 * placed wrongly does it over and over.
 */
const OFF_SHARE = 0.02;
/** A window more than this far below a tone is without it. */
const ABSENT_DB = -20;
/** Windows in a row without a tone that fail a recording, whatever share they are: it stopped. */
const ABSENT_RUN = 3;

/** Peak amplitude of the sine at `hz` in `length` samples from `from`, through a Hann window. */
function amplitude(
  x: Float32Array,
  from: number,
  length: number,
  hz: number,
  rate: number,
): number {
  const step = (2 * Math.PI * hz) / rate;
  let re = 0;
  let im = 0;
  let weights = 0;
  for (let i = 0; i < length; i++) {
    const w = 0.5 - 0.5 * Math.cos((2 * Math.PI * i) / length);
    re += w * x[from + i] * Math.cos(step * i);
    im += w * x[from + i] * Math.sin(step * i);
    weights += w;
  }
  return (2 * Math.hypot(re, im)) / weights;
}

/** The frequency within 3 % of `hz` where the window is loudest, and its amplitude there. */
function peakNear(
  x: Float32Array,
  from: number,
  length: number,
  hz: number,
  rate: number,
) {
  let best = { hz, level: amplitude(x, from, length, hz, rate) };
  for (let step = hz * 0.005; step > hz * 0.0002; step /= 4) {
    const centre = best.hz;
    for (let k = -6; k <= 6; k++) {
      const f = centre + k * step;
      if (Math.abs(f - hz) > hz * 0.03) continue;
      const level = amplitude(x, from, length, f, rate);
      if (level > best.level) best = { hz: f, level };
    }
  }
  return best;
}

/** The amplitude in every window of `length`, hopping half of it. */
function levels(x: Float32Array, length: number, hz: number, rate: number) {
  const out: number[] = [];
  for (let from = 0; from + length <= x.length; from += length >> 1) {
    out.push(amplitude(x, from, length, hz, rate));
  }
  return out;
}

/** The window of the loudest take tone: it lasts 1024 frames at 48 kHz, this is shorter. */
function take(x: Float32Array, rate: number) {
  const length = Math.floor((rate * 768) / 44100);
  let at = 0;
  let loudest = 0;
  for (let from = 0; from + length <= x.length; from += 32) {
    const level = amplitude(x, from, length, TAKE_HZ, rate);
    if (level > loudest) {
      loudest = level;
      at = from;
    }
  }
  return loudest < SILENT
    ? { hz: 0, level: loudest }
    : peakNear(x, at, length, TAKE_HZ, rate);
}

const db = (level: number) => 20 * Math.log10(level / PEAK);
const show = (level: number) => `${db(level).toFixed(2)} dB`;

function channels(path: string): [Float32Array, Float32Array] {
  const bytes = existsSync(path) ? readFileSync(path) : Buffer.alloc(0);
  const frames = Math.floor(bytes.length / 8);
  const left = new Float32Array(frames);
  const right = new Float32Array(frames);
  for (let i = 0; i < frames; i++) {
    left[i] = bytes.readFloatLE(i * 8);
    right[i] = bytes.readFloatLE(i * 8 + 4);
  }
  return [left, right];
}

type Ok = (cond: boolean, what: string) => void;

// 20 ms: a hole or a jump of under a millisecond between two lane blocks takes a window more than
// 1 dB off the tone.
const windowOf = (rate: number) => Math.round(rate / 50);

/** Judges a recording that is to carry the three tones. */
export function judgeAudible(
  name: string,
  left: Float32Array,
  right: Float32Array,
  rate: number,
  ok: Ok,
): void {
  ok(
    left.length >= rate * (name === "long" ? 18 : 1) &&
      left.every((v, i) => Math.abs(v - right[i]) < 1e-4),
    `${name}: ${(left.length / rate).toFixed(2)} s recorded, both channels alike`,
  );
  if (left.length < rate) return;
  for (const [tone, hz] of [
    ["lane", LANE_HZ],
    ["sample", SAMPLE_HZ],
  ] as const) {
    const found = peakNear(left, 0, Math.min(left.length, rate), hz, rate);
    const inTime = levels(left, windowOf(rate), found.hz, rate);
    let run = 0;
    let longest = 0;
    for (const level of inTime) {
      run = db(level) < ABSENT_DB ? run + 1 : 0;
      longest = Math.max(longest, run);
    }
    const sorted = [...inTime].sort((a, b) => a - b);
    const median = sorted[sorted.length >> 1];
    const off = sorted.filter((level) => Math.abs(db(level)) > 1).length;
    ok(
      Math.abs(found.hz / hz - 1) < 0.01 &&
        Math.abs(db(median)) <= 1 &&
        off <= sorted.length * OFF_SHARE &&
        longest < ABSENT_RUN,
      `${name}: ${tone} ${found.hz.toFixed(1)} Hz at ${show(median)}; ${off} of ${sorted.length} windows of 20 ms more than 1 dB off (worst ${show(sorted[0])}), at most ${longest} in a row without it`,
    );
  }
  const found = take(left, rate);
  ok(
    Math.abs(found.hz / TAKE_HZ - 1) < 0.01 && Math.abs(db(found.level)) <= 1,
    `${name}: take ${found.hz.toFixed(1)} Hz, ${show(found.level)}`,
  );
}

/** Judges a recording that is to carry none of them, on either channel. */
export function judgeSilent(
  name: string,
  left: Float32Array,
  right: Float32Array,
  rate: number,
  ok: Ok,
): void {
  const window = windowOf(rate);
  const loudest = Math.max(
    ...[left, right].flatMap((x) => [
      ...levels(x, window, LANE_HZ, rate),
      ...levels(x, window, SAMPLE_HZ, rate),
      take(x, rate).level,
    ]),
  );
  // A muted or orphaned player still mixes, so the recording shows that silence was heard.
  const heard = name === "muted" || name === "orphan" ? rate / 2 : 0;
  ok(
    left.length >= heard && loudest < SILENT,
    `${name}: no tone in ${(left.length / rate).toFixed(2)} s (loudest ${loudest.toExponential(1)})`,
  );
}

function judge(dir: string, rate: number, ok: Ok): void {
  for (const name of ["all", "long", "resumed", "reopened"]) {
    const [left, right] = channels(join(dir, `${name}.f32`));
    judgeAudible(name, left, right, rate, ok);
  }
  for (const name of ["muted", "stopped", "closed", "orphan"]) {
    const [left, right] = channels(join(dir, `${name}.f32`));
    judgeSilent(name, left, right, rate, ok);
  }
}

type Carrier = "wt" | "ws";

/** The lines of the host's that say where it serves a carrier, and what the selftest opens there. */
const SERVED: Record<
  Carrier,
  { flags: string[]; lines: RegExp; env: (v: Map<string, string>) => object }
> = {
  wt: {
    flags: ["--carriers=wt", `--net-module=${MODULE}`],
    lines: /^RS_LIVE_HOST_(WT_PORT|CERT_SHA256) (.+)$/,
    env: (values) => ({
      RS_AUDIO_URL: `https://127.0.0.1:${values.get("WT_PORT")}/render-stream?protocol=render-stream-audio.1`,
      RS_AUDIO_CERT_SHA256: values.get("CERT_SHA256")!,
    }),
  },
  ws: {
    flags: ["--carriers=ws"],
    lines: /^RS_LIVE_HOST_(PORT) (.+)$/,
    env: (values) => ({
      RS_AUDIO_URL: `ws://127.0.0.1:${values.get("PORT")}/render-stream`,
      RS_AUDIO_RESOURCE_BASE: `http://127.0.0.1:${values.get("PORT")}`,
    }),
  },
};

export async function audio(dir: string, godot: string, ok: Ok): Promise<void> {
  const probe = join(dir, "mix_probe.so");
  execFileSync("cc", [
    "-shared",
    "-fPIC",
    "-O2",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-ftls-model=initial-exec",
    "-o",
    probe,
    join(RECEIVER, "tests/audio_mix_probe.c"),
  ]);
  for (const carrier of ["wt", "ws"] as const) {
    const out = join(dir, carrier);
    mkdirSync(out);
    await play(out, carrier, probe, godot, (cond, what) =>
      ok(cond, `${carrier}: ${what}`),
    );
  }
}

async function play(
  dir: string,
  carrier: Carrier,
  probe: string,
  godot: string,
  ok: Ok,
): Promise<void> {
  const served = SERVED[carrier];
  const commands = join(dir, "commands");
  writeFileSync(commands, "");
  const host = spawn(
    HOST,
    [
      ...served.flags,
      "--audio-demo",
      `--audio-commands=${commands}`,
      `--token=${VIEW_TOKEN}`,
      `--evidence-dir=${dir}`,
      "--track-keepalive-ms=30000",
    ],
    { stdio: ["ignore", "pipe", openSync(join(dir, "host.stderr.log"), "w")] },
  );
  const exited = new Promise((r) => host.on("exit", r));
  const stop = () => host.kill("SIGKILL");
  process.on("exit", stop);
  try {
    const values = new Map<string, string>();
    await new Promise<void>((started, failed) => {
      const timer = setTimeout(
        () => failed(new Error("rs_live_host did not start")),
        15000,
      );
      createInterface({ input: host.stdout! }).on("line", (line) => {
        const match = served.lines.exec(line);
        if (match) values.set(match[1], match[2]);
        // wt is a port and a certificate, ws a port.
        if (values.size === (carrier === "wt" ? 2 : 1)) {
          clearTimeout(timer);
          started();
        }
      });
    });
    const out = join(dir, "recordings");
    mkdirSync(out);
    const logPath = join(dir, "godot.log");
    const log = openSync(logPath, "w");
    const run = spawn(
      godot,
      [
        "--headless",
        "--path",
        RECEIVER,
        "--script",
        "res://tests/audio_play_selftest.gd",
      ],
      {
        env: {
          ...process.env,
          LD_PRELOAD: probe,
          RS_AUDIO_CARRIER: carrier,
          ...served.env(values),
          RS_AUDIO_CREDENTIAL_FILE: join(dir, "live-track-audio-token"),
          RS_AUDIO_VIEW_TOKEN: VIEW_TOKEN,
          RS_AUDIO_COMMANDS: commands,
          RS_AUDIO_OUT: out,
        },
        stdio: ["ignore", log, log],
        timeout: 180000,
        killSignal: "SIGKILL",
      },
    );
    const code = await new Promise((r) =>
      run.on("exit", (status, signal) => r(status ?? signal)),
    );
    const text = readFileSync(logPath, "utf8");
    process.stdout.write(text);
    ok(code === 0, `the audio selftest exits 0: ${code}`);
    ok(
      !/leaked|still in use|^ERROR:|SCRIPT ERROR|handle_crash/m.test(text),
      "nothing is leaked or reported as an error, up to the end of the quit while playing",
    );
    const probed =
      /\[mix-probe\] hooked=(\d) mixes=(\d+) allocations=(\d+) audio_threads=(-?\d+)/.exec(
        text,
      );
    ok(
      probed?.[1] === "1" && Number(probed[2]) > 1000,
      `the probe saw the adapter's allocations over ${probed?.[2] ?? 0} mixes`,
    );
    ok(probed?.[3] === "0", `_mix allocated or freed ${probed?.[3]} times`);
    ok(probed?.[4] === "0", `audio network threads at exit: ${probed?.[4]}`);
    const meta = join(out, "meta.json");
    if (!existsSync(meta)) return ok(false, "the selftest wrote no meta.json");
    const { rate, discarded, lane } = JSON.parse(
      readFileSync(meta, "utf8"),
    ) as {
      rate: number;
      discarded: number;
      lane?: object;
    };
    console.log(`     mix rate ${rate}, lane ${JSON.stringify(lane)}`);
    ok(discarded === 0, `the capture dropped ${discarded} frames`);
    judge(out, rate, ok);
  } finally {
    host.kill("SIGTERM");
    const timer = setTimeout(stop, 10000);
    await exited;
    clearTimeout(timer);
    process.off("exit", stop);
  }
}

// The audio track played by Godot (receiver-wt.ts runs it), once over each carrier.
// capture/build/rs_live_host serves its synthetic audio source on `wt`, then on `ws` alone, so that
// the second run cannot use WebTransport; receiver/tests/audio_play_selftest.gd plays it through the
// adapter's classes in headless Godot, under the dummy audio driver, checks that the network thread
// is the carrier's, and records the player's bus. Here each recording is judged: the host's three
// tones, each at its frequency and level, or silence; and, from the preloaded
// receiver/tests/audio_mix_probe.c, that _mix never allocates and no audio network thread is left at
// the quit.
//
// A second run over each carrier plays the host's MP3 sample through a relay here that holds back
// the later part of the file: the sample is heard while its last piece has not arrived, nothing is
// asked for before the first play or by the second, and the WAV variant is not asked for.

import { execFileSync, spawn } from "node:child_process";
import { createSocket, type Socket as Datagrams } from "node:dgram";
import {
  existsSync,
  mkdirSync,
  openSync,
  readFileSync,
  writeFileSync,
} from "node:fs";
import { type AddressInfo, connect, createServer, type Socket } from "node:net";
import { dirname, join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath } from "node:url";
import { checkReceiver } from "../lib/receiver-engine";

const RS = resolve(dirname(fileURLToPath(import.meta.url)), "../..");
const HOST = join(RS, "capture/build/rs_live_host");
const MODULE = join(RS, "capture/build/librender_stream_net.so");
const RECEIVER = join(RS, "receiver");
const VIEW_TOKEN = "5a".repeat(32);

// The synthetic source's tones (capture/src/rs_audio_hub.cpp) and their peak, -12 dBFS.
export const TAKE_HZ = 468.75;
export const LANE_HZ = 1031.25;
export const SAMPLE_HZ = 1640;
/** capture/test/rs_audio_demo_mp3.h: its tone and its file's size. */
const MP3_HZ = 2250;
export const MP3_BYTES = 24000;
/** Of that file what the relay passes while it holds, about 1 s of it. */
export const MP3_PASSED = 8000;
/** The least a QUIC datagram that carries a file's bytes in full is: what the relay counts. */
const FULL_DATAGRAM = 1000;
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

/** What stands between the host and the client in the run of the MP3 sample. */
interface Relay {
  port: number;
  hold(): void;
  /** Lets what was held go, and answers how much that was: bytes, or datagrams over QUIC. */
  release(): number;
  /** Over TCP, the answers that were the MP3 file. */
  files?: () => number;
  close(): void;
}

/** The most of an answer kept to find its header's end; a longer one passes as it is. */
const HEADER_MOST = 8192;

/**
 * The WebSocket carrier's one port, socket and asset requests alike. Of an answer that is the MP3
 * file it passes the header and the first MP3_PASSED bytes, and keeps the rest until release().
 * A connection carries one answer, which is judged by its header once that is whole.
 */
export async function tcpRelay(port: number): Promise<Relay> {
  const sockets = new Set<Socket>();
  let kept: (() => void)[] = [];
  let held = 0;
  let files = 0;
  let released = false;
  const server = createServer((client) => {
    const host = connect(port, "127.0.0.1");
    // The answer as far as it has arrived, while its header is not whole.
    let header: Buffer | undefined = Buffer.alloc(0);
    // The bytes of the MP3's answer still to pass; no end for any other answer.
    let budget = Infinity;
    // Some of this connection's answer is kept, so its end waits too.
    let keeping = false;
    for (const [socket, other] of [
      [client, host],
      [host, client],
    ]) {
      sockets.add(socket);
      socket.on("error", () => other.destroy());
      socket.on("close", () => sockets.delete(socket));
    }
    client.pipe(host);
    host.on("end", () => {
      if (header?.length) client.write(header);
      if (keeping && !released) kept.push(() => client.end());
      else client.end();
    });
    host.on("data", (chunk: Buffer) => {
      let data = chunk;
      if (header) {
        data = header = Buffer.concat([header, chunk]);
        const head = data.indexOf("\r\n\r\n");
        if (head < 0 && data.length < HEADER_MOST) return;
        header = undefined;
        const length = /\r\ncontent-length: *(\d+)\r\n/i.exec(
          data.subarray(0, head + 4).toString("latin1"),
        );
        if (Number(length?.[1]) === MP3_BYTES) {
          files++;
          budget = head + 4 + MP3_PASSED;
        }
      }
      const now = released ? data.length : Math.min(budget, data.length);
      budget -= now;
      if (now > 0) client.write(data.subarray(0, now));
      if (now === data.length) return;
      const rest = data.subarray(now);
      held += rest.length;
      keeping = true;
      kept.push(() => client.write(rest));
    });
  });
  await new Promise<void>((r) => server.listen(0, "127.0.0.1", r));
  return {
    port: (server.address() as AddressInfo).port,
    hold: () => {},
    release: () => {
      released = true;
      for (const send of kept) send();
      kept = [];
      return held;
    },
    files: () => files,
    close: () => {
      server.close();
      for (const socket of sockets) socket.destroy();
    },
  };
}

/**
 * The WebTransport carrier's UDP port. From hold() it passes MP3_PASSED bytes of the host's full
 * datagrams, which with the lane stopped carry the file, and keeps every full datagram after them
 * until release(). The small ones of the control stream pass.
 */
async function udpRelay(port: number): Promise<Relay> {
  const front = createSocket("udp4");
  const backs = new Map<number, Datagrams>();
  let kept: (() => void)[] = [];
  let budget = Infinity;
  front.on("message", (data, from) => {
    let back = backs.get(from.port);
    if (!back) {
      back = createSocket("udp4");
      backs.set(from.port, back);
      back.on("message", (answer) => {
        const pass = () => front.send(answer, from.port, from.address);
        if (budget === Infinity || answer.length < FULL_DATAGRAM)
          return void pass();
        if (kept.length === 0 && answer.length <= budget) {
          budget -= answer.length;
          return void pass();
        }
        kept.push(pass);
      });
    }
    back.send(data, port, "127.0.0.1");
  });
  await new Promise<void>((r) => front.bind(0, "127.0.0.1", r));
  return {
    port: front.address().port,
    hold: () => {
      budget = MP3_PASSED;
    },
    release: () => {
      budget = Infinity;
      const held = kept.length;
      for (const send of kept) send();
      kept = [];
      return held;
    },
    close: () => {
      front.close();
      for (const back of backs.values()) back.close();
    },
  };
}

/** How many seconds of a recording carry the tone at `hz`, within 1 dB, in one stretch. */
function heard(x: Float32Array, rate: number, hz: number): number {
  const window = windowOf(rate);
  let run = 0;
  let longest = 0;
  for (const level of levels(x, window, hz, rate)) {
    run = Math.abs(db(level)) <= 1 ? run + 1 : 0;
    longest = Math.max(longest, run);
  }
  return (longest * (window >> 1)) / rate;
}

/** The recordings of the run of the MP3 sample. */
function judgeArriving(dir: string, rate: number, ok: Ok): void {
  const [held] = channels(join(dir, "held.f32"));
  const tail = held.subarray(Math.max(0, held.length - Math.round(rate * 0.4)));
  const loudest = Math.max(0, ...levels(tail, windowOf(rate), MP3_HZ, rate));
  const before = heard(held, rate, MP3_HZ);
  ok(
    held.length >= rate * 2 && before >= 0.3 && loudest < SILENT,
    `held: the MP3 sounds for ${before.toFixed(2)} s with its later part held back, then stops (last 0.4 s at ${loudest.toExponential(1)})`,
  );
  const [released] = channels(join(dir, "released.f32"));
  const after = heard(released, rate, MP3_HZ);
  ok(after >= 0.2, `released: it goes on for ${after.toFixed(2)} s`);
  const [left, right] = channels(join(dir, "again.f32"));
  const whole = heard(left, rate, MP3_HZ);
  ok(
    whole >= 2.8 &&
      whole <= 3.1 &&
      left.every((v, i) => Math.abs(v - right[i]) < 1e-4),
    `again: the whole 3 s sample sounds, both channels alike: ${whole.toFixed(2)} s`,
  );
}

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
    for (const mp3 of [false, true]) {
      const name = mp3 ? `${carrier}-mp3` : carrier;
      const out = join(dir, name);
      mkdirSync(out);
      await play(out, carrier, mp3, probe, godot, (cond, what) =>
        ok(cond, `${name}: ${what}`),
      );
    }
  }
}

async function play(
  dir: string,
  carrier: Carrier,
  mp3: boolean,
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
      ...(mp3 ? ["--audio-demo-mp3"] : []),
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
  let relay: Relay | undefined;
  // The host's lines, in order: what it was asked for and which commands it had read.
  const events: string[] = [];
  let held = 0;
  try {
    const values = new Map<string, string>();
    await new Promise<void>((started, failed) => {
      const timer = setTimeout(
        () => failed(new Error("rs_live_host did not start")),
        15000,
      );
      createInterface({ input: host.stdout! }).on("line", (line) => {
        const command = /^RS_AUDIO_COMMAND (\d+)$/.exec(line);
        if (command) {
          const word = readFileSync(commands, "utf8").split("\n")[
            Number(command[1]) - 1
          ];
          events.push(word);
          if (word === "hold") relay?.hold();
          if (word === "release") held = relay?.release() ?? 0;
        }
        if (line.startsWith("RS_AUDIO_ASSET "))
          events.push(`asked-${line.split(" ")[1]}`);
        const match = served.lines.exec(line);
        if (match) values.set(match[1], match[2]);
        // wt is a port and a certificate, ws a port.
        if (values.size === (carrier === "wt" ? 2 : 1)) {
          clearTimeout(timer);
          started();
        }
      });
    });
    if (mp3) {
      const port = carrier === "wt" ? "WT_PORT" : "PORT";
      relay = await (carrier === "wt" ? udpRelay : tcpRelay)(
        Number(values.get(port)),
      );
      values.set(port, String(relay.port));
    }
    const out = join(dir, "recordings");
    mkdirSync(out);
    const logPath = join(dir, "godot.log");
    const log = openSync(logPath, "w");
    const argv = [
      "--headless",
      "--path",
      RECEIVER,
      "--script",
      "res://tests/audio_play_selftest.gd",
    ];
    checkReceiver(RECEIVER, godot, dir, argv);
    const run = spawn(godot, argv, {
      env: {
        ...process.env,
        LD_PRELOAD: probe,
        RS_AUDIO_CARRIER: carrier,
        ...served.env(values),
        RS_AUDIO_CREDENTIAL_FILE: join(dir, "live-track-audio-token"),
        RS_AUDIO_VIEW_TOKEN: VIEW_TOKEN,
        RS_AUDIO_COMMANDS: commands,
        RS_AUDIO_OUT: out,
        RS_AUDIO_MP3: mp3 ? "1" : "",
      },
      stdio: ["ignore", log, log],
      timeout: 180000,
      killSignal: "SIGKILL",
    });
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
      probed?.[1] === "1" && Number(probed[2]) > (mp3 ? 500 : 1000),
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
    if (!mp3) return judge(out, rate, ok);
    judgeArriving(out, rate, ok);
    const first = events.indexOf("mp3");
    const second = events.indexOf("mp3", first + 1);
    const asked = events.indexOf("asked-mp3");
    ok(
      first >= 0 && second > first && asked > first,
      `nothing is asked for before the first play: ${events.join(" ")}`,
    );
    ok(
      asked < second &&
        !events.slice(second).includes("asked-mp3") &&
        !events.includes("asked-wav"),
      `the MP3 is asked for by the first play alone, and its WAV never: ${events.join(" ")}`,
    );
    ok(
      held > 0,
      `the relay held ${held} ${carrier === "wt" ? "datagrams" : "bytes"} back`,
    );
    if (relay?.files)
      ok(relay.files() === 1, `the MP3 file was sent ${relay.files()} times`);
  } finally {
    relay?.close();
    host.kill("SIGTERM");
    const timer = setTimeout(stop, 10000);
    await exited;
    clearTimeout(timer);
    process.off("exit", stop);
  }
}

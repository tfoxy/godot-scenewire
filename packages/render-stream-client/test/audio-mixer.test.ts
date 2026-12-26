// @vitest-environment node
// The shared mixer script through MixerCore. Its output is the committed reference that the Rust
// mixer (render-stream/rs-audio/tests/mixer_reference.rs) is compared with, so a change to the
// web mixer's scheduling fails here until the reference, and with it the Rust mixer, follows.

import { readFileSync, writeFileSync } from "node:fs";
import { describe, expect, it } from "vitest";
import { AudioClockEstimator } from "../src/audio/clock";
import { MixerCore } from "../src/audio/mixerCore";
import type { SinkCommand } from "../src/audio/sinkProtocol";
import { TakeStore } from "../src/audio/takeStore";
import type { AudioCue, Block, LinkLane } from "../src/audio/wire";

interface Voice {
  group: string;
  volume: number;
  pitch: number;
}
// Every step's members; each op reads its own.
interface Step {
  ms: number;
  op: string;
  key: string;
  group: string;
  volume: number;
  pitch: number;
  kind: "loop-start" | "loop-stop" | "loop-stop-all";
  cues: Voice[];
  gains: Record<string, number>;
  snapshot: boolean;
  capture_us: number;
  received_ms: number;
  c: number;
  h: number;
  output_s?: number;
  time_ms?: number;
  stream: number;
  block: number;
  frames: number;
  last?: boolean;
  silent?: boolean;
  lane: number;
  due_ms: number;
  gap?: boolean;
}
interface Script {
  rates: number[];
  duration_ms: number;
  bankset: string;
  signal: Record<string, number[] | string>;
  lanes: LinkLane[];
  expect: {
    lane_drops: number;
    lane_leads: number;
    nan_samples: number;
  };
  steps: Step[];
}

const fixture = (name: string) =>
  new URL(`fixtures/audio-mixer/${name}`, import.meta.url);
const script = JSON.parse(
  readFileSync(fixture("script.json"), "utf8"),
) as Script;
const QUANTUM = 128;
const quantumAt = (ms: number, rate: number) =>
  Math.floor((ms * rate) / (1000 * QUANTUM));

function pcm16(source: string, first: number, frames: number): Uint8Array {
  const [left, right] = script.signal[source] as number[];
  const bytes = new Uint8Array(frames * 4);
  const view = new DataView(bytes.buffer);
  for (let f = 0; f < frames; f++) {
    const n = first + f;
    view.setInt16(f * 4, 1500 + ((n * left) % 3000), true);
    view.setInt16(f * 4 + 2, -((1500 + ((n * right) % 3000)) >> 1), true);
  }
  return bytes;
}

function block(
  kind: 1 | 2,
  lane: number,
  stream: number,
  index: number,
  frames: number,
  flags: number,
  due_us: number,
  payload: Uint8Array,
): Block {
  return {
    header: {
      kind,
      flags,
      lane,
      codec: 0,
      channels: 2,
      stream,
      block: index,
      rate: 48000,
      frames,
      made_us: 0n,
      due_us: BigInt(due_us),
      sent_us: 0n,
    },
    payload,
  };
}

const cueOf = (key: string, voice: Voice): AudioCue => ({
  type: "cue",
  kind: "oneshot",
  key_id: key,
  key,
  group: voice.group,
  volume: voice.volume,
  pitch: voice.pitch,
  t: 0,
  s: 0,
});

function run(rate: number) {
  let drops = 0;
  let leads = 0;
  const core = new MixerCore(rate, (row) => {
    if (row.type === "lane-drop") drops++;
    if (row.type === "lane-lead") leads++;
  });
  const takes = new TakeStore();
  const clock = new AudioClockEstimator();
  const open = new Map<number, { key: string; received: number }>();
  let stamp = { contextTime: 0, performanceTime: 0 };
  let epoch = 0;
  let now = 0;
  const post = (command: SinkCommand) => core.handle({ epoch, command }, now);
  const play = (key: string, voice: Voice) =>
    post({
      kind: "play",
      key: `${script.bankset}/${key}`,
      cue: cueOf(key, voice),
      handledMs: 0,
    });
  const apply = (s: Step) => {
    switch (s.op) {
      case "clock-reset":
        clock.reset(s.capture_us, s.received_ms);
        break;
      case "clock-request":
        clock.request(s.c);
        break;
      case "clock-reply":
        clock.reply(s.c, s.h, s.received_ms);
        break;
      case "stamp":
        stamp = {
          contextTime: s.output_s ?? 0,
          performanceTime: s.time_ms ?? 0,
        };
        break;
      case "groups":
        post({ kind: "groups", gains: s.gains, snapshot: s.snapshot });
        break;
      case "gate":
        post({
          kind: "gate",
          cue: {
            ...cueOf(s.key, { group: s.group, volume: 1, pitch: 1 }),
            kind: s.kind,
          },
        });
        break;
      case "take-start":
        takes.begin(s.stream, s.key, s.frames, script.bankset);
        open.set(s.stream, { key: s.key, received: 0 });
        post({
          kind: "take-start",
          stream: s.stream,
          cues: s.cues.map((voice) => cueOf(s.key, voice)),
        });
        break;
      case "take-block": {
        const take = open.get(s.stream);
        if (!take) throw new Error("script: unknown stream");
        const flags = (s.block ? 0 : 1) | (s.last ? 2 : 0) | (s.silent ? 4 : 0);
        const data = block(
          1,
          0,
          s.stream,
          s.block,
          s.frames,
          flags,
          0,
          s.silent
            ? new Uint8Array()
            : pcm16(take.key, take.received, s.frames),
        );
        take.received += s.frames;
        post({ kind: "take-block", block: data, pcm: takes.append(data) });
        break;
      }
      case "take-ready": {
        const key = open.get(s.stream)?.key ?? "";
        post({ kind: "load", take: takes.finish(s.stream, key, "") });
        for (const voice of s.cues) play(key, voice);
        break;
      }
      case "take-abort":
        takes.abort(s.stream);
        post({ kind: "take-abort", stream: s.stream });
        break;
      case "cue":
        play(s.key, s);
        break;
      case "lane-block": {
        const lane = script.lanes.find((l) => l.id === s.lane);
        if (!lane) throw new Error("script: unknown lane");
        const data = block(
          2,
          s.lane,
          s.stream,
          s.block,
          512,
          s.gap ? 8 : 0,
          Math.round(1_000_000 + s.due_ms * 1000),
          pcm16(`lane${s.lane}`, s.block * 512, 512),
        );
        const due = clock.contextTime(
          Number(data.header.due_us),
          { currentTime: now, getOutputTimestamp: () => stamp },
          s.ms,
        );
        post({ kind: "lane-block", block: data, lane, due });
        break;
      }
      case "lane-stop":
        post({ kind: "lane-stop", lane: s.lane });
        break;
      case "reset":
        epoch++;
        takes.resetStreams();
        post({ kind: "reset" });
        break;
      default:
        throw new Error(`script: unknown op ${s.op}`);
    }
  };

  const quanta = quantumAt(script.duration_ms, rate);
  const out = new Float32Array(quanta * QUANTUM * 2);
  const left = new Float32Array(QUANTUM);
  const right = new Float32Array(QUANTUM);
  let next = 0;
  for (let q = 0; q < quanta; q++) {
    now = (q * QUANTUM) / rate;
    while (
      next < script.steps.length &&
      quantumAt(script.steps[next].ms, rate) <= q
    )
      apply(script.steps[next++]);
    core.render(left, right, now);
    for (let f = 0; f < QUANTUM; f++) {
      out[(q * QUANTUM + f) * 2] = left[f];
      out[(q * QUANTUM + f) * 2 + 1] = right[f];
    }
  }
  expect(next).toBe(script.steps.length);
  return { out, drops, leads };
}

describe("audio mixer reference", () => {
  it.each(script.rates)("is what MixerCore plays at %i Hz", (rate) => {
    const { out, drops, leads } = run(rate);
    expect({ drops, leads }).toEqual({
      drops: script.expect.lane_drops,
      leads: script.expect.lane_leads,
    });
    // A read outside a block's PCM shows up as NaN.
    const nans = out.reduce((n, x) => n + (Number.isNaN(x) ? 1 : 0), 0);
    expect(nans).toBe(script.expect.nan_samples);
    const peak = out.reduce((p, x) => (Math.abs(x) > p ? Math.abs(x) : p), 0);
    expect(peak).toBeLessThan(0.99);
    const file = fixture(`reference-${rate}.s16le`);
    if (process.env.UPDATE_AUDIO_MIXER_REFERENCE) {
      const bytes = new Uint8Array(out.length * 2);
      const view = new DataView(bytes.buffer);
      out.forEach((x, i) => {
        view.setInt16(i * 2, Math.round(x * 32768), true);
      });
      writeFileSync(file, bytes);
    }
    const bytes = readFileSync(file);
    expect(bytes.byteLength).toBe(out.length * 2);
    let worst = 0;
    for (let i = 0; i < out.length; i++) {
      const value = bytes.readInt16LE(i * 2);
      worst = Math.max(worst, Math.abs(out[i] - value / 32768));
    }
    // Half a PCM16 step, the reference's own rounding.
    expect(worst).toBeLessThanOrEqual(1 / 65536 + 1e-9);
  });
});

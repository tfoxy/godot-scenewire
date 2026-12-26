// @vitest-environment node
// The shared sample script through the web client's own sample engine, in headless Chromium's
// OfflineAudioContext. Its output is the committed reference that the Rust mixer
// (render-stream/rs-audio/tests/samples_reference.rs) is compared with:
//
//   pnpm exec vitest run packages/render-stream-client/test/audio-sample-reference.test.ts
//   scripts/heavy.sh a1 -- cargo test --manifest-path render-stream/rs-audio/Cargo.toml \
//     --test samples_reference -- --nocapture
//
// UPDATE_AUDIO_SAMPLE_REFERENCE=1 on the first command rewrites the WAV fixtures and the
// reference from script.json.

import { existsSync, readFileSync, writeFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { type Browser, chromium, type Page } from "@playwright/test";
import * as esbuild from "esbuild";
import { afterAll, beforeAll, describe, expect, it } from "vitest";

interface Fixture {
  rate: number;
  channels: number;
  frames: number;
  signal: "noise" | "ramp-sine" | "sine";
  seed?: number;
  hz?: number;
}
interface Step {
  ms: number;
  data?: string;
  text?: Record<string, unknown>;
}
interface Case {
  name: string;
  rate: number;
  duration_ms: number;
  hashes: Record<string, string>;
  steps: Step[];
}
interface Input {
  rate: number;
  quanta: number;
  /** Fixture name to hash, and hash to base64 WAV. */
  assets: Record<string, string>;
  steps: (Step & { quantum: number })[];
}

const directory = new URL("fixtures/audio-samples/", import.meta.url);
const script = JSON.parse(
  readFileSync(new URL("script.json", directory), "utf8"),
) as { files: Record<string, Fixture>; cases: Case[] };
const UPDATE = !!process.env.UPDATE_AUDIO_SAMPLE_REFERENCE;
const QUANTUM = 128;

/** A canonical PCM16 WAV of the fixture's signal. */
function wav(f: Fixture): Buffer {
  const data = f.frames * f.channels * 2;
  const out = Buffer.alloc(44 + data);
  out.write("RIFF", 0);
  out.writeUInt32LE(36 + data, 4);
  out.write("WAVEfmt ", 8);
  out.writeUInt32LE(16, 16);
  out.writeUInt16LE(1, 20);
  out.writeUInt16LE(f.channels, 22);
  out.writeUInt32LE(f.rate, 24);
  out.writeUInt32LE(f.rate * f.channels * 2, 28);
  out.writeUInt16LE(f.channels * 2, 32);
  out.writeUInt16LE(16, 34);
  out.write("data", 36);
  out.writeUInt32LE(data, 40);
  let state = f.seed ?? 1;
  for (let n = 0; n < f.frames; n++)
    for (let c = 0; c < f.channels; c++) {
      let value: number;
      if (f.signal === "noise") {
        state ^= state << 13;
        state ^= state >>> 17;
        state ^= state << 5;
        value = ((state >>> 0) % 9831) - 4915;
      } else {
        const phase = (2 * Math.PI * (f.hz ?? 0) * n) / f.rate + c;
        const level =
          f.signal === "sine"
            ? 0.5 * Math.sin(phase)
            : 0.12 + (0.2 * n) / f.frames + 0.06 * Math.sin(phase);
        value = Math.round(32768 * level);
      }
      out.writeInt16LE(value, 44 + (n * f.channels + c) * 2);
    }
  return out;
}

// Runs in the page, against the bundled engine.
const PAGE = `
import { GodotSampleEngine } from "../src/audio/sampleEngine";
import { decodeAudioText } from "../src/audio/wire";

window.renderCase = async (input) => {
  const context = new OfflineAudioContext(2, input.quanta * 128, input.rate);
  const decodes = [], lengths = {}, delivered = new Set(), pending = new Map();
  const errors = [];
  const decode = context.decodeAudioData.bind(context);
  context.decodeAudioData = (bytes) => {
    const size = bytes.byteLength;
    const promise = decode(bytes).then((buffer) => {
      lengths[size] = buffer.length;
      return buffer;
    });
    decodes.push(promise.catch((error) => errors.push(String(error))));
    return promise;
  };
  const bytesOf = (hash) =>
    Uint8Array.from(atob(input.assets[hash]), (c) => c.charCodeAt(0)).buffer;
  const fetchAsset = (hash) =>
    delivered.has(hash)
      ? Promise.resolve(bytesOf(hash))
      : new Promise((resolve) => {
          if (!pending.has(hash)) pending.set(hash, []);
          pending.get(hash).push(resolve);
        });
  const engine = new GodotSampleEngine(
    context, ["wav"], fetchAsset, (t) => t / 1e6, () => {},
    () => errors.push("engine failure"),
  );
  // Until every load the last message began has run to its end.
  const settle = async () => {
    let count;
    do {
      count = decodes.length;
      await Promise.all(decodes);
      await new Promise((resolve) => setTimeout(resolve, 0));
    } while (count !== decodes.length);
  };
  const apply = async (step) => {
    if (step.data) {
      delivered.add(step.data);
      for (const resolve of pending.get(step.data) ?? []) resolve(bytesOf(step.data));
      pending.delete(step.data);
    } else {
      const message = decodeAudioText(JSON.stringify(step.text));
      if (message.type === "audio-state") engine.snapshot(message);
      else engine.handle(message);
    }
    await settle();
  };
  const quanta = new Map();
  for (const step of input.steps) {
    if (!quanta.has(step.quantum)) quanta.set(step.quantum, []);
    quanta.get(step.quantum).push(step);
  }
  for (const [quantum, steps] of quanta) {
    if (quantum === 0) continue;
    // Half a frame early: suspend() rounds up to the quantum's boundary.
    context.suspend((quantum * 128 - 0.5) / input.rate).then(async () => {
      try {
        if (Math.round(context.currentTime * input.rate) !== quantum * 128)
          errors.push("suspended at the wrong frame");
        for (const step of steps) await apply(step);
      } catch (error) {
        errors.push(String(error));
      }
      context.resume();
    });
  }
  for (const step of quanta.get(0) ?? []) await apply(step);
  const buffer = await context.startRendering();
  const out = new Int16Array(buffer.length * 2);
  for (let c = 0; c < 2; c++) {
    const channel = buffer.getChannelData(c);
    for (let f = 0; f < buffer.length; f++)
      out[f * 2 + c] = Math.max(-32768, Math.min(32767, Math.round(channel[f] * 32768)));
  }
  let binary = "";
  const bytes = new Uint8Array(out.buffer);
  for (let i = 0; i < bytes.length; i += 32768)
    binary += String.fromCharCode(...bytes.subarray(i, i + 32768));
  return { pcm: btoa(binary), errors, lengths };
};
`;

// A machine without playwright's Chromium skips the render, with the reason printed; the
// committed reference still holds the Rust mixer to the last render.
async function launchOrSkip(): Promise<Browser | undefined> {
  try {
    return await chromium.launch({ headless: true });
  } catch (error) {
    const message = error instanceof Error ? error.message : String(error);
    if (!/Executable doesn't exist/i.test(message)) throw error;
    console.warn(
      `audio-sample-reference.test.ts skipped: no Chromium for playwright (${message.split("\n")[0]})`,
    );
    return undefined;
  }
}
const browser = await launchOrSkip();
let page: Page;

beforeAll(async () => {
  if (!browser) return;
  const bundle = await esbuild.build({
    stdin: {
      contents: PAGE,
      resolveDir: fileURLToPath(new URL(".", import.meta.url)),
      loader: "ts",
    },
    bundle: true,
    format: "iife",
    platform: "browser",
    conditions: ["development"],
    write: false,
  });
  page = await browser.newPage();
  await page.addScriptTag({ content: bundle.outputFiles[0]?.text ?? "" });
});
afterAll(async () => {
  await browser?.close();
});

describe("audio sample reference", () => {
  it("has the WAV fixtures the script describes", () => {
    for (const [name, fixture] of Object.entries(script.files)) {
      const file = new URL(`${name}.wav`, directory);
      if (UPDATE) writeFileSync(file, wav(fixture));
      expect(existsSync(file) && readFileSync(file).equals(wav(fixture))).toBe(
        true,
      );
    }
  });

  it.skipIf(!browser).each(script.cases)(
    "$name is what the web sample engine plays",
    async (c) => {
      const assets = Object.fromEntries(
        Object.entries(c.hashes).map(([hash, name]) => [
          hash,
          wav(script.files[name]).toString("base64"),
        ]),
      );
      const hashOf = (name: string) =>
        Object.keys(c.hashes).find((hash) => c.hashes[hash] === name);
      const input: Input = {
        rate: c.rate,
        quanta: Math.floor((c.duration_ms * c.rate) / (1000 * QUANTUM)),
        assets,
        steps: c.steps.map((s) => ({
          ...s,
          data: s.data && hashOf(s.data),
          quantum: Math.floor((s.ms * c.rate) / (1000 * QUANTUM)),
        })),
      };
      const rendered = await page.evaluate(
        (value) =>
          (
            window as unknown as {
              renderCase(input: Input): Promise<{
                pcm: string;
                errors: string[];
              }>;
            }
          ).renderCase(value),
        input,
      );
      expect(rendered.errors).toEqual([]);
      const pcm = Buffer.from(rendered.pcm, "base64");
      expect(pcm.byteLength).toBe(input.quanta * QUANTUM * 4);
      const file = new URL(`${c.name}.s16le`, directory);
      if (UPDATE) writeFileSync(file, pcm);
      const reference = readFileSync(file);
      expect(reference.byteLength).toBe(pcm.byteLength);
      let worst = 0;
      for (let at = 0; at < pcm.byteLength; at += 2)
        worst = Math.max(
          worst,
          Math.abs(pcm.readInt16LE(at) - reference.readInt16LE(at)),
        );
      // 3 PCM16 steps are under 1e-4 of full scale.
      expect(worst).toBeLessThanOrEqual(3);
    },
    30_000,
  );
});

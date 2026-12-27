// The judging of receiver-audio.ts's recordings, on synthetic ones: what it must pass and what it
// must fail. No Godot and no host.
import { strict as assert } from "node:assert";
import {
  judgeAudible,
  judgeSilent,
  LANE_HZ,
  PEAK,
  SAMPLE_HZ,
  TAKE_HZ,
} from "./receiver-audio";

const RATE = 44100;

function add(x: Float32Array, hz: number, from = 0, to = x.length): void {
  for (let i = from; i < to; i++) {
    x[i] += PEAK * Math.sin((2 * Math.PI * hz * i) / RATE);
  }
}

/** The lines a judgement failed. */
function failed(
  judge: typeof judgeAudible,
  name: string,
  left: Float32Array,
  right: Float32Array,
): string[] {
  const lines: string[] = [];
  judge(name, left, right, RATE, (cond, what) => {
    if (!cond) lines.push(what);
  });
  return lines;
}

/** 20 s with the three tones, the lane only where `lane` says, in seconds. */
function long(lane: [number, number][]): Float32Array {
  const x = new Float32Array(20 * RATE);
  for (const [from, to] of lane) add(x, LANE_HZ, from * RATE, to * RATE);
  add(x, SAMPLE_HZ);
  add(x, TAKE_HZ, RATE, RATE + 1024);
  return x;
}

const audible = (x: Float32Array) => failed(judgeAudible, "long", x, x);
/** The one failure is the lane's, over a stretch without it. */
function lostLane(lines: string[]): void {
  assert.equal(lines.length, 1, lines.join("\n"));
  assert.match(lines[0], /^long: lane .* at most \d\d in a row without it$/);
}

assert.deepEqual(audible(long([[0, 20]])), []);
// One hole of 10 ms is within the share of windows that may be off.
assert.deepEqual(
  audible(
    long([
      [0, 10],
      [10.01, 20],
    ]),
  ),
  [],
);
// 200 ms missing at the end, or at the start, is within that share too, but the tone had stopped.
lostLane(audible(long([[0, 19.8]])));
lostLane(audible(long([[0.2, 20]])));

const quiet = new Float32Array(RATE);
const loud = new Float32Array(RATE);
add(loud, LANE_HZ);
for (const name of ["muted", "stopped", "closed", "orphan"]) {
  assert.deepEqual(failed(judgeSilent, name, quiet, quiet), []);
  assert.equal(failed(judgeSilent, name, quiet, loud).length, 1, name);
  assert.equal(failed(judgeSilent, name, loud, quiet).length, 1, name);
}

console.log("self-test-receiver-audio: all pass");

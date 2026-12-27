// The judging of receiver-audio.ts's recordings, on synthetic ones: what it must pass and what it
// must fail. No Godot and no host.
import { strict as assert } from "node:assert";
import { once } from "node:events";
import { type AddressInfo, connect, createServer } from "node:net";
import { setTimeout as sleep } from "node:timers/promises";
import {
  judgeAudible,
  judgeSilent,
  LANE_HZ,
  MP3_BYTES,
  MP3_PASSED,
  PEAK,
  SAMPLE_HZ,
  TAKE_HZ,
  tcpRelay,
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

// The TCP relay knows the MP3's answer by its header, also one that arrives in two reads.
{
  const header = `HTTP/1.1 200 OK\r\ncontent-length: ${MP3_BYTES}\r\n\r\n`;
  const answer = Buffer.concat([Buffer.from(header), Buffer.alloc(MP3_BYTES)]);
  const host = createServer((socket) => {
    socket.once("data", async () => {
      // Inside the name of the length's field.
      socket.write(answer.subarray(0, 30));
      await sleep(100);
      socket.end(answer.subarray(30));
    });
  });
  await once(host.listen(0, "127.0.0.1"), "listening");
  const relay = await tcpRelay((host.address() as AddressInfo).port);
  const client = connect(relay.port, "127.0.0.1");
  let got = 0;
  client.on("data", (data) => {
    got += data.length;
  });
  const closed = once(client, "close");
  client.write("GET / HTTP/1.1\r\n\r\n");
  await sleep(500);
  assert.equal(relay.files?.(), 1);
  assert.equal(got, header.length + MP3_PASSED);
  assert.equal(relay.release(), MP3_BYTES - MP3_PASSED);
  await closed;
  assert.equal(got, answer.length);
  relay.close();
  host.close();
}

console.log("self-test-receiver-audio: all pass");

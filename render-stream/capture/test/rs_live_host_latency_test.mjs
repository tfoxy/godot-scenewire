// Run with mise exec -- node render-stream/capture/test/rs_live_host_latency_test.mjs [host]
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { mkdtemp, readdir, readFile, rm } from "node:fs/promises";
import { join, resolve } from "node:path";
import { createInterface } from "node:readline";
import { fileURLToPath } from "node:url";

const host = process.argv[2]
  ? resolve(process.argv[2])
  : fileURLToPath(new URL("../build/rs_live_host", import.meta.url));
const token = "a".repeat(64);
const subprotocol = "render-stream.24";
const transactionCount = 8;

async function withHost(directory, tracePath, check) {
  const env = Object.fromEntries(
    Object.entries(process.env).filter(([key]) => !/^(GRC|RS)_/.test(key)),
  );
  if (tracePath) env.GRC_LATENCY_TRACE = tracePath;
  const child = spawn(
    host,
    ["--port=0", "--latency-bench-frames=900", `--token=${token}`],
    {
      cwd: directory,
      env,
      stdio: ["ignore", "pipe", "inherit"],
      timeout: 20000,
      killSignal: "SIGKILL",
    },
  );
  const exited = once(child, "exit");
  const stdout = createInterface({ input: child.stdout });
  const port = new Promise((resolvePort) => {
    stdout.on("line", (line) => {
      const match = /^RS_LIVE_HOST_PORT (\d+)$/.exec(line);
      if (match) resolvePort(Number(match[1]));
    });
  });
  let result;
  try {
    result = await Promise.race([
      port.then(check),
      exited.then(([code, signal]) => {
        throw new Error(`rs_live_host exited early (${code ?? signal})`);
      }),
    ]);
  } finally {
    child.kill("SIGTERM");
    stdout.close();
    await exited;
  }
  const [code] = await exited;
  assert.equal(code, 0);
  return result;
}

async function connect(port, helloToken, onMessage, onClose) {
  const ws = new WebSocket(`ws://127.0.0.1:${port}/render-stream`, subprotocol);
  ws.binaryType = "arraybuffer";
  try {
    return await new Promise((finish, reject) => {
      function handle(callback) {
        try {
          callback();
        } catch (error) {
          reject(error);
        }
      }
      ws.addEventListener("error", (event) =>
        reject(new Error(event.message || "/24 WebSocket connection failed")),
      );
      ws.addEventListener("open", () =>
        handle(() => {
          assert.equal(ws.protocol, subprotocol);
          ws.send(
            JSON.stringify({
              type: "hello",
              protocol: "render-stream/24",
              receiver: "latency-trace-test",
              receiver_kind: "gsw-canvas",
              credit_stage: "submitted",
              credit_window: 2,
              inbound_buffer_bytes: 16777216,
              token: helloToken,
              manifest_sha256: null,
              presentation_backing_w: 640,
              presentation_backing_h: 360,
              presentation_css_w: 640,
              presentation_css_h: 360,
              dpr_milli: 1000,
              texture_encodings: "decoded",
              gpu_formats: "rgba8",
            }),
          );
        }),
      );
      ws.addEventListener("message", ({ data }) =>
        handle(() => onMessage(data, ws, finish)),
      );
      ws.addEventListener("close", ({ code, reason }) =>
        handle(() => {
          assert(onClose, `unexpected WebSocket close ${code}: ${reason}`);
          onClose(code, reason);
          finish();
        }),
      );
    });
  } finally {
    ws.close();
  }
}

function checkWrongToken(port) {
  const replies = [];
  return connect(
    port,
    "b".repeat(64),
    (data) => {
      assert.equal(typeof data, "string");
      const { type, reason } = JSON.parse(data);
      replies.push({ type, reason });
    },
    (code, reason) => {
      assert.equal(code, 1008);
      assert.equal(reason, "unauthorized");
      assert.deepEqual(replies, [{ type: "error", reason: "unauthorized" }]);
    },
  );
}

function receiveTransactions(port) {
  const transactions = [];
  let streamId;
  return connect(port, token, (data, ws, finish) => {
    assert(data instanceof ArrayBuffer, `expected binary record, got ${data}`);
    // The session starts with the stream preamble before the normal record header.
    const bytes = Buffer.from(data, streamId === undefined ? 8 : 0);
    const record = JSON.parse(
      bytes.toString("utf8", 8, 8 + bytes.readUInt32LE(4)),
    );
    if (record.type === "session") {
      assert.equal(
        Buffer.from(data).subarray(0, 8).toString("hex"),
        "4752534f0d0a1a0a",
      );
      assert.equal(record.protocol, "render-stream/24");
      streamId = record.stream.stream_id;
    }
    if (record.type !== "transaction") return;
    transactions.push({ seq: record.seq, frame: record.frame });
    if (transactions.length === transactionCount) {
      finish(transactions);
      return;
    }
    assert(streamId);
    ws.send(
      JSON.stringify({
        type: "ack",
        stream_id: streamId,
        seq: record.seq,
        stage: "submitted",
        t_us: Math.round(performance.now() * 1000),
      }),
    );
  });
}

const scratch = fileURLToPath(
  new URL("../build/latency-test-", import.meta.url),
);
const directory = await mkdtemp(scratch);
try {
  const untraced = await withHost(directory, undefined, async (port) => {
    await checkWrongToken(port);
    return receiveTransactions(port);
  });
  assert.deepEqual(await readdir(directory), []);
  console.log(
    `Gate unset: /24 upgraded without Authorization, wrong hello token closed with 1008, ${untraced.length} transactions, no trace file`,
  );

  const tracePath = join(directory, "trace.jsonl");
  const traced = await withHost(directory, tracePath, receiveTransactions);
  const trace = await readFile(tracePath, "utf8");
  const allRows = trace.trim().split("\n").map(JSON.parse);
  for (const { seq, frame } of traced) {
    const rows = allRows.filter((row) => row.seq === seq);
    assert.deepEqual(
      rows.map((row) => row.event),
      ["formed", "enqueue", "write"],
      `seq ${seq}`,
    );
    for (const row of rows) assert.equal(row.frame, frame, `seq ${seq}`);
  }
  console.log(
    `Gate set: ${traced.length} transactions joined ${traced.length * 3} formed/enqueue/write rows on seq and frame`,
  );
} finally {
  await rm(directory, { recursive: true, force: true });
}

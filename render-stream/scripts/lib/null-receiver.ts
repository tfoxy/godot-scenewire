// A protocol 24 viewer for capture and live-scale checks. It acknowledges each transaction
// on arrival and can fetch the first transaction's out-of-band resources for the HTTP check.
import { createHash } from "node:crypto";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { zstdDecompressSync } from "node:zlib";
import { clientHello } from "../../../packages/render-stream-client/src/hello";

function arg(name: string, fallback?: string): string {
  const i = process.argv.indexOf(name);
  if (i >= 0 && i + 1 < process.argv.length) return process.argv[i + 1];
  if (fallback !== undefined) return fallback;
  throw new Error(`null-receiver: ${name} is required`);
}

const url = arg("--url");
const out = arg("--out");
const token = process.argv.includes("--token-file")
  ? readFileSync(arg("--token-file"), "utf8").trim()
  : null;
const window = Number(arg("--window", "2"));
const timeoutS = Number(arg("--timeout-s", "600"));
const protocol = arg("--protocol", "24");
const offer = arg("--offer", "zstd-base,zstd");
const delayMs = Number(arg("--delay-ms", "0"));
const fetchFirst = arg("--fetch-first", "");
if (protocol !== "24" || !Number.isInteger(window) || window < 1 || window > 8)
  throw new Error(
    "null-receiver: --protocol must be 24 and --window must be in 1..8",
  );
if (fetchFirst !== "" && offer !== "")
  throw new Error(
    'null-receiver: --fetch-first requires --offer "" to inspect the first transaction',
  );
const ENVELOPE_MAGIC = 0x184d2a5b;
const ZSTD_MAGIC = 0xfd2fb528;
mkdirSync(out, { recursive: true });

// A record is u32le body length, then the body: u32le meta length and the meta JSON first.
function recordMeta(bytes: Uint8Array, at: number): Record<string, unknown> {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const metaLen = view.getUint32(at + 4, true);
  const text = new TextDecoder().decode(
    bytes.subarray(at + 8, at + 8 + metaLen),
  );
  return JSON.parse(text) as Record<string, unknown>;
}

const stats = {
  stream_id: "",
  transactions: 0,
  resource_records: 0,
  bytes: 0,
  first_ms: null as number | null,
  end: false,
  first_tx: null as null | {
    seq: number;
    frame: number;
    hashes: number;
    statuses: Record<string, number>;
    bad_sha: number;
  },
};
const inlineHashes = new Set<string>();
let fetching: Promise<void> | null = null;
const t0 = performance.now();
let finished = false;

if (delayMs > 0) await new Promise((r) => setTimeout(r, delayMs));
const ws = new WebSocket(url, [`render-stream.${protocol}`]);
ws.binaryType = "arraybuffer";
const finish = (code: number): void => {
  if (finished) return;
  finished = true;
  writeFileSync(join(out, "null-receiver.json"), `${JSON.stringify(stats)}\n`);
  try {
    ws.close(1000);
  } catch {
    // already closed
  }
  process.exit(code);
};
const timer = setTimeout(() => finish(1), timeoutS * 1000);
timer.unref();

ws.addEventListener("open", () => {
  const hello = clientHello({
    protocol: 24,
    creditWindow: window as 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8,
    token,
    backing: [1920, 1080],
    css: [1920, 1080],
    dprMilli: 1000,
    gpuFormats: "none",
    clientTweens: true,
  });
  if (offer === "") delete hello.live_coding;
  else hello.live_coding = offer;
  ws.send(JSON.stringify(hello));
});

function ack(seq: number): void {
  stats.transactions += 1;
  if (stats.first_ms === null)
    stats.first_ms = Math.round(performance.now() - t0);
  const tUs = Math.round(performance.now() * 1000);
  for (const stage of ["received", "applied", "submitted"]) {
    ws.send(
      JSON.stringify({
        type: "ack",
        stream_id: stats.stream_id,
        seq,
        stage,
        t_us: tUs,
      }),
    );
  }
}

// Every 64-hex string under a `hash` key in a transaction's meta.
function namedHashes(node: unknown, out: Set<string>): void {
  if (Array.isArray(node)) {
    for (const v of node) namedHashes(v, out);
  } else if (node !== null && typeof node === "object") {
    for (const [k, v] of Object.entries(node)) {
      if (k === "hash" && typeof v === "string" && /^[0-9a-f]{64}$/.test(v))
        out.add(v);
      else namedHashes(v, out);
    }
  }
}

async function fetchNamed(meta: Record<string, unknown>): Promise<void> {
  const named = new Set<string>();
  namedHashes(meta, named);
  const todo = [...named].filter((h) => !inlineHashes.has(h));
  const first = {
    seq: Number(meta.seq),
    frame: Number(meta.frame),
    hashes: todo.length,
    statuses: {} as Record<string, number>,
    bad_sha: 0,
  };
  stats.first_tx = first;
  for (const hash of todo) {
    try {
      const res = await fetch(`${fetchFirst}/resources/sha256/${hash}`);
      first.statuses[String(res.status)] =
        (first.statuses[String(res.status)] ?? 0) + 1;
      const body = new Uint8Array(await res.arrayBuffer());
      if (
        res.status === 200 &&
        createHash("sha256").update(body).digest("hex") !== hash
      )
        first.bad_sha += 1;
    } catch {
      first.statuses.error = (first.statuses.error ?? 0) + 1;
    }
  }
}

ws.addEventListener("message", (event: MessageEvent) => {
  if (typeof event.data === "string") {
    const message = JSON.parse(event.data) as { type?: string };
    if (message.type === "error") finish(1);
    return;
  }
  let bytes = new Uint8Array(event.data as ArrayBuffer);
  stats.bytes += bytes.byteLength;
  if (bytes.byteLength >= 24) {
    const head = new DataView(bytes.buffer, bytes.byteOffset, 24);
    const magic = head.getUint32(0, true);
    if (magic === ENVELOPE_MAGIC && stats.stream_id !== "") {
      ack(Number(head.getBigUint64(8, true)));
      return;
    }
    if (magic === ZSTD_MAGIC) bytes = new Uint8Array(zstdDecompressSync(bytes));
  }
  // The first message is the 8-byte magic and the session record.
  if (stats.stream_id === "") {
    const session = recordMeta(bytes, 8) as { stream?: { stream_id?: string } };
    stats.stream_id = session.stream?.stream_id ?? "";
    return;
  }
  const meta = recordMeta(bytes, 0);
  if (meta.type === "resource") {
    stats.resource_records += 1;
    if (typeof meta.hash === "string") inlineHashes.add(meta.hash);
  } else if (meta.type === "transaction") {
    if (fetchFirst !== "" && fetching === null) {
      // The first transaction is acked only once its payloads are fetched, as a receiver does
      // (a base the host moves past retires its payloads); with credit window 1 nothing else is
      // sent meanwhile.
      const seq = Number(meta.seq);
      fetching = fetchNamed(meta).then(() => ack(seq));
      return;
    }
    ack(Number(meta.seq));
  } else if (meta.type === "end") {
    stats.end = true;
    void (fetching ?? Promise.resolve()).then(() => finish(0));
  }
});
ws.addEventListener("close", () => {
  void (fetching ?? Promise.resolve()).then(() => finish(stats.end ? 0 : 1));
});
ws.addEventListener("error", () => finish(1));

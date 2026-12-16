// A render-stream/24 viewer that decodes live coding with the receiver's rs-core
// decoder, without rendering. It acknowledges each accepted transaction and
// requests a full transaction when coding or prediction fails. Patches arriving
// before that full transaction are dropped without changing prediction history.
//
//   tsx --conditions=development coding-receiver.ts --url ws://127.0.0.1:<port>/render-stream
//     --out <dir> [--offer zstd-base,zstd|zstd|""] [--window 1|2] [--version 24]
//     [--build <rs-core build dir>] [--timeout-s S]
//
// --item-meta adds the requested metadata to the hello. A metadata record follows
// the fate of its transaction, including when prediction fails. --connect-delay-ms
// opens a late connection. --close-after-tx closes after that many accepted
// transactions. messages.jsonl includes wire and decoded hashes for sharing checks.
//
// Writes <dir>/decoded.rs<version> (every message it decoded, in order: magic + session first, so
// an honest leg's file is a recording equal to the host's tap), <dir>/messages.jsonl (one line per
// message: index, wire and decoded bytes, kind, seq, outcome) and <dir>/coding-receiver.json
// ({stream_id, transactions, codings: LiveCoding stats, errors, resyncs, end}). Exits 0 once the
// end record arrived (1 on a close before it, a host error, a fatal coding error or the timeout).
import { createHash } from "node:crypto";
import { mkdirSync, readFileSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";
import {
  createRs13Unpredictor,
  decodeRecord,
  type TransactionMeta,
} from "./render-stream-2";

function arg(name: string, fallback?: string): string {
  const i = process.argv.indexOf(name);
  if (i >= 0 && i + 1 < process.argv.length) return process.argv[i + 1];
  if (fallback !== undefined) return fallback;
  throw new Error(`coding-receiver: ${name} is required`);
}

const here = dirname(fileURLToPath(import.meta.url));
const root = resolve(here, "..", "..", "..");
const url = arg("--url");
const out = arg("--out");
const offer = arg("--offer", "zstd-base,zstd");
const window = Number(arg("--window", "2"));
const timeoutS = Number(arg("--timeout-s", "120"));
const version = Number(arg("--version", "24"));
if (version !== 24)
  throw new Error(`coding-receiver: expected --version 24, got ${version}`);
const unpredictor = createRs13Unpredictor();
const itemMeta = arg("--item-meta", "");
const connectDelayMs = Number(arg("--connect-delay-ms", "0"));
const closeAfterTx = Number(arg("--close-after-tx", "0"));
const sha = (b: Uint8Array): string =>
  createHash("sha256").update(b).digest("hex");
const build = resolve(
  arg("--build", join(root, "artifacts", "render-stream", "rs-core", "latest")),
);
const INBOUND = 16777216;
mkdirSync(out, { recursive: true });

interface Wasm {
  initSync(opts: { module: Uint8Array }): void;
  LiveCoding: new (
    offer: string,
    maxBytes: number,
  ) => {
    decode(msg: Uint8Array): Uint8Array | undefined;
    error(): string;
    seq(): number;
    base_seq(): number;
    coded(): number;
    stats_json(): string;
  };
}
const mod = (await import(
  pathToFileURL(join(build, "gsw-rs", "rs_gsw_wasm.js")).href
)) as Wasm;
mod.initSync({
  module: readFileSync(join(build, "gsw-rs", "rs_gsw_wasm_bg.wasm")),
});
// An empty offer: no `live_coding` key, so the host keeps the connection uncoded (and the decoder
// passes every message through).
const coding = new mod.LiveCoding(offer, INBOUND);

function recordMeta(bytes: Uint8Array, at: number): Record<string, unknown> {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const metaLen = view.getUint32(at + 4, true);
  return JSON.parse(
    new TextDecoder().decode(bytes.subarray(at + 8, at + 8 + metaLen)),
  ) as Record<string, unknown>;
}

const decoded: Uint8Array[] = [];
const lines: string[] = [];
const report = {
  stream_id: "",
  offer,
  window,
  version,
  transactions: 0,
  // W13b: transactions un-predicted (/13 only), and patches dropped while awaiting the full.
  unpredicted: 0,
  dropped_awaiting_full: 0,
  resource_records: 0,
  wire_bytes: 0,
  errors: [] as { index: number; seq: number; detail: string }[],
  resyncs: [] as number[],
  full_after_resync: [] as number[],
  skipped: 0,
  end: false,
  coding: {} as Record<string, unknown>,
  fatal: null as string | null,
  // TAG1: the hello's item_meta request (null: not asked), records kept and dropped.
  item_meta: itemMeta === "" ? null : (JSON.parse(itemMeta) as unknown),
  item_meta_records: 0,
  item_meta_dropped: 0,
  closed_early: false,
};
// TAG1: the item_meta record waiting for its transaction (decoded bytes).
let heldMeta: Uint8Array | null = null;
const dropHeldMeta = (): void => {
  if (heldMeta !== null) report.item_meta_dropped += 1;
  heldMeta = null;
};
let finished = false;
let awaitingFull = false;
let index = 0;

if (connectDelayMs > 0)
  await new Promise((done) => setTimeout(done, connectDelayMs));
const ws = new WebSocket(url, [`render-stream.${version}`]);
ws.binaryType = "arraybuffer";
const finish = (code: number): void => {
  if (finished) return;
  finished = true;
  report.coding = JSON.parse(coding.stats_json()) as Record<string, unknown>;
  let n = 0;
  for (const d of decoded) n += d.byteLength;
  const all = new Uint8Array(n);
  let at = 0;
  for (const d of decoded) {
    all.set(d, at);
    at += d.byteLength;
  }
  writeFileSync(join(out, `decoded.rs${version}`), all);
  writeFileSync(
    join(out, "messages.jsonl"),
    lines.join("\n") + (lines.length ? "\n" : ""),
  );
  writeFileSync(
    join(out, "coding-receiver.json"),
    `${JSON.stringify(report, null, 1)}\n`,
  );
  try {
    ws.close(1000);
  } catch {
    // already closed
  }
  process.exit(code);
};
const timer = setTimeout(() => {
  report.fatal = "timeout";
  finish(1);
}, timeoutS * 1000);
timer.unref();

ws.addEventListener("open", () => {
  const hello: Record<string, unknown> = {
    type: "hello",
    protocol: `render-stream/${version}`,
    receiver: "coding-receiver",
    receiver_kind: "gsw-canvas",
    credit_stage: "submitted",
    credit_window: window,
    inbound_buffer_bytes: INBOUND,
    token: null,
    manifest_sha256: null,
    presentation_backing_w: 1920,
    presentation_backing_h: 1080,
    presentation_css_w: 1920,
    presentation_css_h: 1080,
    dpr_milli: 1000,
    texture_encodings: "decoded",
    gpu_formats: "none",
  };
  if (offer !== "") hello.live_coding = offer;
  if (itemMeta !== "") hello.item_meta = JSON.parse(itemMeta) as unknown;
  ws.send(JSON.stringify(hello));
});

ws.addEventListener("message", (event: MessageEvent) => {
  if (typeof event.data === "string") {
    const message = JSON.parse(event.data) as {
      type?: string;
      reason?: string;
    };
    if (message.type === "error") {
      report.fatal = `host error ${message.reason ?? "?"}`;
      finish(1);
    }
    return;
  }
  const wire = new Uint8Array(event.data as ArrayBuffer);
  report.wire_bytes += wire.byteLength;
  const i = index++;
  const bytes = coding.decode(wire);
  const line: Record<string, unknown> = {
    index: i,
    wire_bytes: wire.byteLength,
    wire_sha256: sha(wire),
    envelope_seq: coding.seq(),
    base_seq: coding.base_seq(),
  };
  if (bytes === undefined) {
    const error = coding.error();
    if (error === "") {
      // A based transaction while the resync is pending: dropped, never acked.
      report.skipped += 1;
      dropHeldMeta();
      line.outcome = "skipped";
      lines.push(JSON.stringify(line));
      return;
    }
    line.outcome = "error";
    line.error = error;
    lines.push(JSON.stringify(line));
    dropHeldMeta();
    const seq = coding.seq();
    report.errors.push({ index: i, seq, detail: error });
    if (seq === 0 || report.stream_id === "") {
      report.fatal = `coding error on a non-transaction message: ${error}`;
      finish(1);
      return;
    }
    // render-stream-11.md "As built (W11t)": `coding` resyncs.
    ws.send(
      JSON.stringify({
        type: "resync",
        stream_id: report.stream_id,
        seq,
        reason: "coding",
      }),
    );
    report.resyncs.push(seq);
    awaitingFull = true;
    return;
  }
  line.decoded_bytes = bytes.byteLength;
  line.sha256 = sha(bytes);
  if (report.stream_id === "") {
    decoded.push(bytes);
    const session = recordMeta(bytes, 8) as { stream?: { stream_id?: string } };
    report.stream_id = session.stream?.stream_id ?? "";
    line.kind = "session";
    lines.push(JSON.stringify(line));
    return;
  }
  const meta = recordMeta(bytes, 0);
  line.kind = meta.type;
  line.outcome = "decoded";
  if (meta.type === "transaction") {
    line.seq = meta.seq;
    line.frame = meta.frame;
    line.encoding = meta.encoding;
  }
  if (meta.type === "item_meta") {
    // TAG1: held until its transaction is accepted (a second one in a row replaces it: the
    // validator then reports the first as item-meta-orphan only if it was kept, so keep both).
    if (heldMeta !== null) decoded.push(heldMeta);
    heldMeta = bytes;
    report.item_meta_records += 1;
    line.form = meta.form;
    line.rows = Array.isArray(meta.items) ? meta.items.length : null;
    lines.push(JSON.stringify(line));
    return;
  }
  if (meta.type !== "transaction") {
    if (heldMeta !== null) decoded.push(heldMeta); // an orphan: the validator says so
    heldMeta = null;
  }
  if (meta.type === "transaction") {
    if (awaitingFull && meta.encoding !== "full") {
      // W13b: a patch after a predict-check resync predicts from a history this viewer never
      // accepted: dropped, never acked (its LiveCoding base chain is kept).
      report.dropped_awaiting_full += 1;
      dropHeldMeta();
      line.outcome = "dropped";
      lines.push(JSON.stringify(line));
      return;
    }
    const raw = { offset: 0, byte_length: bytes.byteLength, bytes };
    const rec = decodeRecord(raw, version, {
      recordDigest: "deferred",
    });
    const result =
      rec.errors.length > 0 || rec.record === undefined
        ? { error: rec.errors[0] ?? "no record" }
        : unpredictor.transaction(raw, rec.record.meta as TransactionMeta);
    if ("error" in result) {
      dropHeldMeta();
      line.outcome = "error";
      line.error = result.error;
      lines.push(JSON.stringify(line));
      const seq = meta.seq as number;
      report.errors.push({ index: i, seq, detail: result.error });
      // render-stream-13.md "Decoding and check order": predict-check resyncs (reason coding).
      ws.send(
        JSON.stringify({
          type: "resync",
          stream_id: report.stream_id,
          seq,
          reason: "coding",
        }),
      );
      report.resyncs.push(seq);
      awaitingFull = true;
      return;
    }
    report.unpredicted += 1;
  }
  if (meta.type === "transaction") {
    if (awaitingFull && meta.encoding !== "full") dropHeldMeta();
    if (heldMeta !== null) decoded.push(heldMeta);
    heldMeta = null;
  }
  decoded.push(bytes);
  lines.push(JSON.stringify(line));
  if (meta.type === "resource") {
    report.resource_records += 1;
  } else if (meta.type === "transaction") {
    report.transactions += 1;
    if (awaitingFull) {
      if (meta.encoding !== "full") return; // a resync-ignored patch (never reached here coded)
      awaitingFull = false;
      report.full_after_resync.push(meta.seq as number);
    }
    const tUs = Math.round(performance.now() * 1000);
    for (const stage of ["received", "applied", "submitted"])
      ws.send(
        JSON.stringify({
          type: "ack",
          stream_id: report.stream_id,
          seq: meta.seq,
          stage,
          t_us: tUs,
        }),
      );
    if (closeAfterTx > 0 && report.transactions >= closeAfterTx) {
      report.closed_early = true; // a deliberate close: exit 0 without the end record
      finish(0);
    }
  } else if (meta.type === "end") {
    report.end = true;
    finish(0);
  }
});
ws.addEventListener("close", () => {
  if (!report.end && report.fatal === null)
    report.fatal = "closed before the end record";
  finish(report.end ? 0 : 1);
});
ws.addEventListener("error", () => {
  if (report.fatal === null) report.fatal = "websocket error";
  finish(1);
});

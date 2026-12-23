// A scripted protocol 24 viewer for gate 8's g8astc legs. It offers the encodings and GPU families it is
// told to, selects one payload per texture by render-stream.md "Textures and variants", fetches
// it over HTTP and draws nothing. It writes to --out:
//   recording.rs24   every record it was sent, in order
//   client.json      the session's texture delivery, every texture entry it saw and every fetch
//   bodies/<hash>    each fetched body, identity bytes
import { createHash } from "node:crypto";
import { mkdirSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import type {
  ResourceHintMeta,
  SessionMeta,
  TransactionMeta,
  TransactionTexture,
} from "./render-stream-2";

export interface AstcFetch {
  hash: string;
  encoding: string;
  /** The entry's id, or null for a hint. */
  texture: number | null;
  version: number | null;
  status: number;
  sha_ok: boolean;
  coding: string | null;
}

export interface AstcRow {
  seq: number;
  frame: number;
  id: number;
  version: number;
  status: string;
  kind: string;
  width: number;
  height: number;
  hash: string | null;
  /** The names in the entry's `pending` key. */
  pending: string[];
  variants: string[];
}

export interface AstcClientLog {
  encodings: string;
  gpu_formats: string;
  delivery: unknown;
  rows: AstcRow[];
  hints: { hash: string; variants: string[] }[];
  fetches: AstcFetch[];
  transactions: number;
  end: boolean;
  fatal: string | null;
}

type Selectable = Pick<
  TransactionTexture,
  "hash" | "variants" | "pending" | "width" | "height"
>;

const BLOCK_FAMILY: Record<string, string> = {
  DXT1: "s3tc",
  DXT3: "s3tc",
  DXT5: "s3tc",
  RGTC_R: "rgtc",
  RGTC_RG: "rgtc",
  BPTC_RGBA: "bptc",
  ASTC_4x4: "astc",
};

/** The largest texture side an offer states (`astcmax<N>`), or Infinity. */
export function sizeLimit(encodings: string[]): number {
  const token = encodings.find((e) => /^astcmax[1-9][0-9]{0,8}$/.test(e));
  return token === undefined ? Number.POSITIVE_INFINITY : +token.slice(7);
}

/** The ASTC variant a receiver of this limit uses for a texture, or null for none. */
export function astcName(
  size: { width: number; height: number },
  limit: number,
): "astc" | "astc4096" | null {
  if (Math.max(size.width, size.height) <= limit) return "astc";
  return limit >= 4096 ? "astc4096" : null;
}

/** The payload a receiver takes, or null while its ASTC is pending. */
export function selectPayload(
  entry: Selectable,
  encodings: string[],
  gpu: string[],
): { encoding: string; hash: string; opacity?: string } | null {
  const limit = sizeLimit(encodings);
  const astc = astcName(entry, limit);
  for (const encoding of encodings) {
    if (encoding === "decoded") break;
    if (encoding === "astc" && gpu.includes("astc") && astc !== null) {
      const made = entry.variants?.find((v) => v.encoding === astc);
      if (made)
        return {
          encoding: astc,
          hash: made.hash,
          opacity: made.opacity?.hash,
        };
      if (entry.pending?.split(",").includes(astc)) return null;
    }
    const variant = entry.variants?.find((v) => v.encoding === encoding);
    if (
      encoding === "block" &&
      variant &&
      Math.max(entry.width, entry.height) <= limit
    ) {
      const family = BLOCK_FAMILY[variant.format ?? ""];
      const aligned = entry.width % 4 === 0 && entry.height % 4 === 0;
      if (gpu.includes(family) && (family === "astc" || aligned))
        return { encoding, hash: variant.hash, opacity: variant.opacity?.hash };
    }
  }
  return entry.hash === null ? null : { encoding: "decoded", hash: entry.hash };
}

function arg(name: string, fallback?: string): string {
  const i = process.argv.indexOf(name);
  if (i >= 0 && i + 1 < process.argv.length) return process.argv[i + 1];
  if (fallback !== undefined) return fallback;
  throw new Error(`astc-live-client: ${name} is required`);
}

async function main(): Promise<void> {
  const url = arg("--url");
  const http = arg("--http");
  const out = arg("--out");
  const encodings = arg("--encodings");
  const gpuFormats = arg("--gpu-formats");
  const delayMs = Number(arg("--delay-ms", "0"));
  const timeoutS = Number(arg("--timeout-s", "60"));
  mkdirSync(join(out, "bodies"), { recursive: true });

  const log: AstcClientLog = {
    encodings,
    gpu_formats: gpuFormats,
    delivery: null,
    rows: [],
    hints: [],
    fetches: [],
    transactions: 0,
    end: false,
    fatal: null,
  };
  const messages: Uint8Array[] = [];
  const have = new Set<string>();
  // The host admits a few HTTP connections in all and answers 503 past them: the bodies share these
  // lanes, and a refused one is asked for again.
  const lanes: Promise<void>[] = Array.from({ length: 3 }, () =>
    Promise.resolve(),
  );
  let queued = 0;
  let streamId = "";
  let finished = false;

  if (delayMs > 0) await new Promise((done) => setTimeout(done, delayMs));
  const ws = new WebSocket(url, ["render-stream.24"]);
  ws.binaryType = "arraybuffer";
  const finish = async (fatal: string | null): Promise<void> => {
    if (finished) return;
    finished = true;
    await Promise.all(lanes);
    log.fatal = fatal;
    writeFileSync(join(out, "recording.rs24"), Buffer.concat(messages));
    writeFileSync(
      join(out, "client.json"),
      `${JSON.stringify(log, null, 1)}\n`,
    );
    process.exit(fatal === null && log.end ? 0 : 1);
  };
  setTimeout(() => void finish("timeout"), timeoutS * 1000).unref();

  const fetchBody = async (row: AstcFetch): Promise<void> => {
    try {
      const url = `${http}/resources/sha256/${row.hash}`;
      let res = await fetch(url);
      for (let tries = 0; res.status === 503 && tries < 20; tries++) {
        await new Promise((done) => setTimeout(done, 50));
        res = await fetch(url);
      }
      const body = new Uint8Array(await res.arrayBuffer());
      row.status = res.status;
      row.coding = res.headers.get("content-encoding");
      row.sha_ok = createHash("sha256").update(body).digest("hex") === row.hash;
      writeFileSync(join(out, "bodies", row.hash), body);
    } catch {
      // The status stays 0.
    }
  };
  const take = (
    entry: Selectable,
    texture: number | null,
    version: number | null,
  ): void => {
    const pick = selectPayload(
      entry,
      encodings.split(","),
      gpuFormats.split(","),
    );
    if (pick === null) return;
    const wanted: [string, string | undefined][] = [
      [pick.encoding, pick.hash],
      [`${pick.encoding}-opacity`, pick.opacity],
    ];
    for (const [encoding, hash] of wanted) {
      if (hash === undefined || have.has(hash)) continue;
      have.add(hash);
      const row = { hash, encoding, texture, version, status: 0 };
      const fetched = { ...row, sha_ok: false, coding: null };
      log.fetches.push(fetched);
      const lane = queued++ % lanes.length;
      lanes[lane] = lanes[lane].then(() => fetchBody(fetched));
    }
  };

  ws.addEventListener("open", () => {
    ws.send(
      JSON.stringify({
        type: "hello",
        protocol: "render-stream/24",
        receiver: "astc-live-client",
        receiver_kind: "gsw-canvas",
        credit_stage: "submitted",
        credit_window: 1,
        inbound_buffer_bytes: 16777216,
        token: null,
        manifest_sha256: null,
        presentation_backing_w: 640,
        presentation_backing_h: 360,
        presentation_css_w: 640,
        presentation_css_h: 360,
        dpr_milli: 1000,
        texture_encodings: encodings,
        gpu_formats: gpuFormats,
      }),
    );
  });
  ws.addEventListener("message", (event: MessageEvent) => {
    if (typeof event.data === "string") {
      void finish(`host: ${event.data}`);
      return;
    }
    const bytes = new Uint8Array(event.data as ArrayBuffer);
    messages.push(bytes);
    const at = streamId === "" ? 8 : 0;
    const view = new DataView(bytes.buffer, bytes.byteOffset);
    const text = new TextDecoder().decode(
      bytes.subarray(at + 8, at + 8 + view.getUint32(at + 4, true)),
    );
    const meta = JSON.parse(text) as
      | SessionMeta
      | TransactionMeta
      | ResourceHintMeta
      | { type: "resource"; hash: string }
      | { type: "end" };
    if (meta.type === "session") {
      streamId = meta.stream.stream_id;
      log.delivery = meta.resources.texture_delivery;
    } else if (meta.type === "resource") {
      have.add(meta.hash);
    } else if (meta.type === "resource_hint") {
      log.hints.push({
        hash: meta.hash,
        variants: (meta.variants ?? []).map((v) => v.encoding),
      });
      take(meta, null, null);
    } else if (meta.type === "transaction") {
      log.transactions += 1;
      for (const t of meta.textures ?? []) {
        log.rows.push({
          seq: meta.seq,
          frame: meta.frame,
          id: t.id,
          version: t.version,
          status: t.status,
          kind: t.kind,
          width: t.width,
          height: t.height,
          hash: t.hash,
          pending: t.pending?.split(",") ?? [],
          variants: (t.variants ?? []).map((v) => v.encoding),
        });
        if (t.kind === "image" && t.status === "ok") take(t, t.id, t.version);
      }
      for (const stage of ["received", "applied", "submitted"])
        ws.send(
          JSON.stringify({
            type: "ack",
            stream_id: streamId,
            seq: meta.seq,
            stage,
            t_us: Math.round(performance.now() * 1000),
          }),
        );
    } else if (meta.type === "end") {
      log.end = true;
      void finish(null);
    }
  });
  ws.addEventListener("close", () => void finish(log.end ? null : "closed"));
  ws.addEventListener("error", () => void finish("socket error"));
}

if (process.argv[1]?.endsWith("astc-live-client.ts")) await main();

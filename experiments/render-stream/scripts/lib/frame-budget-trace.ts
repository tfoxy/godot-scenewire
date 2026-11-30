import { createHash } from "node:crypto";
import { constants } from "node:fs";
import { access, open, readFile } from "node:fs/promises";
import { fileURLToPath } from "node:url";

const TRACECONV_SHA256 =
  "60d8f21da530f49541ac60097a9bab216ae1f502359143909e0e58b0dfc7b602";
const TRACECONV_PATH = fileURLToPath(
  new URL("../../../../.local/tools/perfetto/v59.1/traceconv", import.meta.url),
);

/** Explicit converter injection for synthetic tests; env overrides retain the release digest. */
export interface TraceConverter {
  path: string;
  sha256: string;
}
const verifiedConverters = new Map<string, Promise<string>>();

/** Verify before collection or conversion; hash each selected converter once per process. */
export async function verifyTraceConverter(
  converter: TraceConverter = {
    path: process.env.GSW_TRACECONV ?? TRACECONV_PATH,
    sha256: TRACECONV_SHA256,
  },
): Promise<string> {
  const key = `${converter.path}\0${converter.sha256}`;
  const cached = verifiedConverters.get(key);
  if (cached) return cached;
  const check = (async () => {
    let bytes: Buffer;
    try {
      await access(converter.path, constants.X_OK);
      bytes = await readFile(converter.path);
    } catch (error) {
      throw new Error(
        `traceconv unavailable at ${converter.path}; run python3 experiments/render-stream/scripts/fetch-traceconv.py`,
        { cause: error },
      );
    }
    const observed = createHash("sha256").update(bytes).digest("hex");
    if (observed !== converter.sha256)
      throw new Error(
        `traceconv sha256 mismatch at ${converter.path}: expected ${converter.sha256}, got ${observed}`,
      );
    return converter.path;
  })();
  verifiedConverters.set(key, check);
  try {
    return await check;
  } catch (error) {
    verifiedConverters.delete(key);
    throw error;
  }
}

export const TRACE_CATEGORIES = [
  "toplevel",
  "devtools.timeline",
  "gpu",
  "viz",
  "disabled-by-default-devtools.timeline.frame",
  "blink.user_timing",
];

export interface TraceConnection {
  send(method: string, params?: Record<string, unknown>): Promise<unknown>;
  onComplete(listener: (params: { stream?: string }) => void): () => void;
  dispose(): Promise<void>;
}

export interface TraceOptions {
  compression?: "gzip" | "none";
  categories?: string[];
  format?: "json" | "proto";
}

/** Browser-target CDP only. Stream chunks go straight to disk, including base64 IO.read chunks. */
export async function startCdpTrace(
  connection: TraceConnection,
  path: string,
  {
    compression = "gzip",
    categories = TRACE_CATEGORIES,
    format = "proto",
  }: TraceOptions = {},
) {
  const tracePath =
    format === "proto"
      ? path.replace(/(?:\.(?:json|pb))?(?:\.gz)?$/, ".pb")
      : path;
  const outputPath =
    tracePath.replace(/\.gz$/, "") + (compression === "gzip" ? ".gz" : "");
  try {
    await connection.send("Tracing.start", {
      traceConfig: {
        recordMode: "recordContinuously",
        includedCategories: categories,
      },
      transferMode: "ReturnAsStream",
      streamFormat: format,
      streamCompression: compression,
    });
  } catch (error) {
    await connection.dispose();
    throw error;
  }
  let stopping:
    | Promise<{ end_ms: number; read_ms: number; bytes: number }>
    | undefined;
  const save = async () => {
    let timer: ReturnType<typeof setTimeout> | undefined;
    let off = () => {};
    let handle: string | undefined;
    let endStarted: number | undefined;
    let completeAt: number | undefined;
    let readMs = 0;
    let bytes = 0;
    try {
      const complete = new Promise<{ stream?: string }>((res, rej) => {
        off = connection.onComplete((params) => {
          completeAt = performance.now();
          res(params);
        });
        timer = setTimeout(
          () => rej(new Error("Tracing.tracingComplete timed out")),
          180_000,
        );
      });
      endStarted = performance.now();
      const [, result] = await Promise.all([
        connection.send("Tracing.end"),
        complete,
      ]);
      handle = result.stream;
      if (!handle)
        throw new Error("Tracing.tracingComplete returned no stream");
      const file = await open(outputPath, "w");
      try {
        const readStarted = performance.now();
        for (;;) {
          const chunk = (await connection.send("IO.read", {
            handle,
            size: 1 << 20,
          })) as { data: string; base64Encoded?: boolean; eof?: boolean };
          const data = chunk.base64Encoded
            ? Buffer.from(chunk.data, "base64")
            : Buffer.from(chunk.data);
          bytes += data.byteLength;
          await file.writeFile(data);
          if (chunk.eof) break;
        }
        readMs = performance.now() - readStarted;
      } finally {
        await file.close();
      }
      const metrics = {
        end_ms:
          (completeAt ?? performance.now()) - (endStarted ?? performance.now()),
        read_ms: readMs,
        bytes,
      };
      console.error(
        `frame-budget-trace: end→complete ${(metrics.end_ms / 1000).toFixed(2)} s, read ${(metrics.read_ms / 1000).toFixed(2)} s, ${(metrics.bytes / 1_000_000).toFixed(2)} MB (${compression} bytes, ${format})`,
      );
      return metrics;
    } finally {
      if (timer) clearTimeout(timer);
      off();
      if (handle) await connection.send("IO.close", { handle }).catch(() => {});
      await connection.dispose();
    }
  };
  return { path: outputPath, stop: () => (stopping ??= save()) };
}

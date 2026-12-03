import { readFileSync, statSync } from "node:fs";
import { decodeRecording } from "./render-stream-2";

type Version = 2 | 3 | 4 | 5 | 6 | 7 | 8 | 9 | 10 | 11;
type Json = null | boolean | number | string | Json[] | { [k: string]: Json };

function versionOf(path: string, data: Uint8Array): Version {
  // Magic "GRS" + one hex digit (render-stream-10.md "File layout"): byte 3. File names do not
  // say: a /6 stream is written to `.rs2` by the older runners.
  const v = Number.parseInt(String.fromCharCode(data[3] ?? 0), 16);
  if (!Number.isNaN(v) && v >= 2 && v <= 11) return v as Version;
  const ext = /\.rs(\d+)$/.exec(path);
  if (ext) return Number(ext[1]) as Version;
  throw new Error(`${path}: cannot tell the version`);
}

function diffPaths(a: Json, b: Json, path: string, out: string[]): void {
  if (JSON.stringify(a) === JSON.stringify(b)) return;
  if (
    a &&
    b &&
    typeof a === "object" &&
    typeof b === "object" &&
    !Array.isArray(a) &&
    !Array.isArray(b)
  ) {
    const keys = new Set([...Object.keys(a), ...Object.keys(b)]);
    for (const k of keys)
      diffPaths(
        (a as Record<string, Json>)[k] ?? null,
        (b as Record<string, Json>)[k] ?? null,
        path ? `${path}.${k}` : k,
        out,
      );
    if (
      JSON.stringify(Object.keys(a)) !== JSON.stringify(Object.keys(b)) &&
      out.length === 0
    )
      out.push(`${path}(key order)`);
    return;
  }
  out.push(path || "(root)");
}

export interface CmpResult {
  a: string;
  b: string;
  identical: boolean;
  whole_file_identical: boolean;
  records: [number, number];
  differing: { index: number; type: string; paths: string[] }[];
  allowed: { index: number; type: string; paths: string[] }[];
}

/** `meta` with `key` deleted from every `items[]` entry, and how many entries carried it. */
function withoutItemKey(meta: Json, key: string): [Json, number] {
  const m = meta as { items?: Record<string, Json>[] };
  if (!Array.isArray(m.items)) return [meta, 0];
  let n = 0;
  const items = m.items.map((it) => {
    if (!(key in it)) return it;
    n++;
    const { [key]: _drop, ...rest } = it;
    return rest;
  });
  return [{ ...(meta as Record<string, Json>), items } as Json, n];
}

export function cmpRecordings(
  a: string,
  b: string,
  allowSession: string[],
  allowItemKey?: string,
): CmpResult {
  const da = new Uint8Array(readFileSync(a));
  const db = new Uint8Array(readFileSync(b));
  const result: CmpResult = {
    a,
    b,
    identical: false,
    whole_file_identical: false,
    records: [0, 0],
    differing: [],
    allowed: [],
  };
  if (da.length === db.length && Buffer.from(da).equals(Buffer.from(db))) {
    result.identical = true;
    result.whole_file_identical = true;
    return result;
  }
  const ra = decodeRecording(da, versionOf(a, da)).records;
  const rb = decodeRecording(db, versionOf(b, db)).records;
  result.records = [ra.length, rb.length];
  const allowed = new Set(["session_id", "stream.stream_id", ...allowSession]);
  const n = Math.max(ra.length, rb.length);
  // UIT: the length change of the transactions tolerated by --allow-item-key.
  let itemKeyDelta = 0;
  for (let i = 0; i < n; i++) {
    const x = ra[i];
    const y = rb[i];
    if (!x || !y) {
      result.differing.push({
        index: i,
        type: "missing",
        paths: [x ? "only in a" : "only in b"],
      });
      continue;
    }
    if (x.sha256 === y.sha256) continue;
    const type = String((x.meta as { type?: string }).type ?? "?");
    if (allowItemKey && type === "transaction") {
      const [ma, na] = withoutItemKey(x.meta as unknown as Json, allowItemKey);
      const [mb, nb] = withoutItemKey(y.meta as unknown as Json, allowItemKey);
      if (
        JSON.stringify(ma) === JSON.stringify(mb) &&
        JSON.stringify(x.blocks) === JSON.stringify(y.blocks)
      ) {
        itemKeyDelta += (y.byte_length ?? 0) - (x.byte_length ?? 0);
        result.allowed.push({
          index: i,
          type,
          paths: [`items[].${allowItemKey} (a ${na}, b ${nb})`],
        });
        continue;
      }
    }
    const paths: string[] = [];
    diffPaths(x.meta as unknown as Json, y.meta as unknown as Json, "", paths);
    if (JSON.stringify(x.blocks) !== JSON.stringify(y.blocks))
      paths.push("blocks");
    // An allowed session difference changes the session record's length, and the end record's
    // `bytes_total` (which counts every byte) by exactly that much.
    const sessionDelta = (rb[0]?.byte_length ?? 0) - (ra[0]?.byte_length ?? 0);
    const endStats = (r: typeof x) =>
      (r.meta as { stats?: { bytes_total?: number } }).stats ?? {};
    const tolerated =
      (type === "session" &&
        paths.every(
          (p) =>
            allowed.has(p) || [...allowed].some((k) => p.startsWith(`${k}.`)),
        )) ||
      (type === "end" &&
        paths.every(
          (p) =>
            (p.startsWith("stats.") &&
              /sha256|digest|_ns_|_us_|_ms_/.test(p)) ||
            (p === "stats.bytes_total" &&
              (endStats(y).bytes_total ?? 0) -
                (endStats(x).bytes_total ?? 0) ===
                sessionDelta + itemKeyDelta) ||
            // UIT: a tolerated item key can grow the largest record, never shrink it.
            (p === "stats.max_record_bytes" &&
              itemKeyDelta > 0 &&
              ((endStats(y) as { max_record_bytes?: number })
                .max_record_bytes ?? 0) >=
                ((endStats(x) as { max_record_bytes?: number })
                  .max_record_bytes ?? 0)) ||
            // LS1: when the session record is the file's largest, an allowed session change moves
            // max_record_bytes by exactly the session's length change.
            (p === "stats.max_record_bytes" &&
              sessionDelta !== 0 &&
              itemKeyDelta === 0 &&
              ((endStats(y) as { max_record_bytes?: number })
                .max_record_bytes ?? 0) -
                ((endStats(x) as { max_record_bytes?: number })
                  .max_record_bytes ?? 0) ===
                sessionDelta),
        ));
    (tolerated ? result.allowed : result.differing).push({
      index: i,
      type,
      paths: paths.length ? paths : ["(bytes only)"],
    });
  }
  result.identical = result.differing.length === 0;
  return result;
}

/** Compare a pair with the same error result as the CLI, without output or process exits. */
export function compareRecordingPair(
  a: string,
  b: string,
  allowSession: string[],
  allowItemKey?: string,
): CmpResult {
  try {
    statSync(b);
    return cmpRecordings(a, b, allowSession, allowItemKey);
  } catch (e) {
    return {
      a,
      b,
      identical: false,
      whole_file_identical: false,
      records: [0, 0],
      differing: [{ index: -1, type: "error", paths: [String(e)] }],
      allowed: [],
    };
  }
}

/** Preserve the CLI's JSON array followed by its human-readable summary. */
export function cmpRecJsonOutput(results: CmpResult[]): string {
  const good = results.filter((r) => r.identical).length;
  return `${JSON.stringify(results, null, 1)}\ncmp-rec: ${good}/${results.length} identical`;
}

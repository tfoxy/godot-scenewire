// Gate 8 group g8astc: direct ASTC delivery on live-only hosts of fixtures/gate8-astc (no recording, wait
// frame or drain), viewed by scripted clients (lib/astc-live-client.ts). run-gate8.sh run_g8astc writes, under
// g8astc/:
//
//   live/host            GRC_TEXTURE_WORKERS=2 with a job delay, so decodes are still running when their
//                        textures are named; evidence/{result.json,resources.jsonl}
//   live/first           an ASTC viewer from the first transaction on
//   live/late            a second one, joining after the encodes
//   mixed/host           synchronous copies
//   mixed/astc           an ASTC viewer
//   mixed/plain          a viewer without the offer
//
// The live leg has ASTC viewers only, so its host's HTTP log is the evidence that none of them fetched
// the decoded body of an eligible texture.

import { existsSync } from "node:fs";
import { readFile } from "node:fs/promises";
import { join } from "node:path";
import type { AstcClientLog, AstcRow } from "./astc-live-client";
import { parseJsonl } from "./gate6c-checks";
import { check, readJson, readText, skipped } from "./gate8-delivery-checks";
import type { G8tCheck } from "./gate8-tex-checks";
import {
  decodeOpacityPayload,
  decodeRecording,
  decodeTexturePayload,
  validateRecording,
} from "./render-stream-2";

export interface G8astcTexture {
  name: string;
  width: number;
  height: number;
  mipmaps?: boolean;
  wave?: number;
  astc: boolean;
  block?: string;
  until_version?: number;
  opaque?: "all" | "left-quarter";
}

export interface G8astcExpected {
  encoder: string;
  params: string;
  textures: G8astcTexture[];
}

export interface HttpLine {
  op: string;
  hash: string | null;
  http_status: number | null;
}

const nameOf = (
  ex: G8astcExpected,
  row: { width: number; height: number },
): G8astcTexture | undefined =>
  ex.textures.find((t) => t.width === row.width && t.height === row.height);

/** The rows of a texture the host encodes, at the versions it does. */
export function eligibleRows(ex: G8astcExpected, rows: AstcRow[]): AstcRow[] {
  return rows.filter((row) => {
    const t = nameOf(ex, row);
    return (
      row.kind === "image" &&
      row.status === "ok" &&
      t?.astc === true &&
      row.version <= (t.until_version ?? Number.POSITIVE_INFINITY)
    );
  });
}

/** Every eligible texture is first named with a pending key. A second-wave texture, whose decode can hold
 * its transaction back for longer than the encode takes, and any texture of a `late` viewer may have its
 * variant already. */
export function predCold(
  ex: G8astcExpected,
  log: AstcClientLog,
  late = false,
): string[] {
  const out: string[] = [];
  const rows = eligibleRows(ex, log.rows);
  for (const t of ex.textures.filter((e) => e.astc)) {
    const first = rows.find((row) => nameOf(ex, row) === t);
    if (first === undefined) {
      // A late joiner meets `updated` at its second version.
      if (!(late && t.until_version !== undefined))
        out.push(`${t.name}: never named`);
    } else if (first.variants.includes("astc")) {
      if (!late && t.wave === undefined)
        out.push(`${t.name}: named with its variant, not cold`);
    } else if (!first.pending) {
      out.push(`${t.name}: first named (seq ${first.seq}) without pending`);
    }
  }
  for (const row of log.rows)
    if (row.pending && (nameOf(ex, row)?.astc !== true || row.status !== "ok"))
      out.push(`texture ${row.id}: pending at seq ${row.seq}, not eligible`);
  return out;
}

/** Every pending key is settled by the variant at its version, but for an updated texture's. */
export function predSettled(ex: G8astcExpected, log: AstcClientLog): string[] {
  const out: string[] = [];
  const last = new Map<number, AstcRow>();
  for (const row of log.rows) last.set(row.id, row);
  for (const row of last.values())
    if (row.pending) out.push(`texture ${row.id}: still pending at the end`);
  for (const row of eligibleRows(ex, log.rows).filter((r) => r.pending)) {
    const t = nameOf(ex, row);
    if (t?.until_version !== undefined) continue;
    const settled = log.rows.some(
      (r) =>
        r.id === row.id &&
        r.version === row.version &&
        r.seq > row.seq &&
        r.variants.includes("astc"),
    );
    if (!settled)
      out.push(`${t?.name}: no variant at version ${row.version} after it`);
  }
  return out;
}

/** No GET in the host's log names the decoded body of an eligible texture, and every ASTC body in it
 * was served. */
export function predNoDecodedGet(
  ex: G8astcExpected,
  logs: AstcClientLog[],
  http: HttpLine[],
): string[] {
  const out: string[] = [];
  const decoded = new Map<string, string>();
  for (const log of logs)
    for (const row of eligibleRows(ex, log.rows))
      if (row.hash !== null)
        decoded.set(row.hash, nameOf(ex, row)?.name ?? "?");
  const gets = http.filter((l) => l.op === "http-get");
  for (const get of gets) {
    const name = decoded.get(get.hash ?? "");
    if (name !== undefined) out.push(`${name}: its decoded body was fetched`);
    // 503 is the connection limit. The viewer asks again, and its own log must end in a 200.
    if (get.http_status !== 200 && get.http_status !== 503)
      out.push(`GET ${get.hash?.slice(0, 12)}: ${get.http_status}`);
  }
  // The log would also be clean if nobody had fetched anything.
  const served = new Set(gets.map((l) => l.hash));
  for (const log of logs)
    for (const f of log.fetches)
      if (!served.has(f.hash) || f.status !== 200 || !f.sha_ok)
        out.push(`${f.encoding} ${f.hash.slice(0, 12)}: not served intact`);
  for (const t of ex.textures.filter(
    (e) => e.astc && e.until_version === undefined,
  )) {
    const got = logs.some((log) =>
      log.fetches.some(
        (f) =>
          f.encoding === "astc" &&
          log.rows.some((r) => r.id === f.texture && nameOf(ex, r) === t),
      ),
    );
    if (!got) out.push(`${t.name}: no viewer fetched its ASTC body`);
  }
  return out;
}

/** Whether GOM1 proves the 4x4 cell that holds (x, y). */
export function provenAt(map: Uint8Array, x: number, y: number): boolean {
  const { width } = decodeOpacityPayload(map);
  if (map[16] !== 2) throw new Error("the host writes 4x4 cells");
  if (map[17] !== 0) return map[17] === 1;
  const columns = Math.ceil(width / 32);
  const { height } = decodeOpacityPayload(map);
  const blocks = columns * Math.ceil(height / 32);
  const cls = (i: number) => (map[18 + (i >> 2)] >> (2 * (i % 4))) & 3;
  const block = (y >> 5) * columns + (x >> 5);
  if (cls(block) !== 3) return cls(block) === 1;
  let at = 18 + Math.ceil(blocks / 4);
  for (let i = 0; i < block; i++) if (cls(i) === 3) at += 8;
  const bit = ((y & 31) >> 2) * 8 + ((x & 31) >> 2);
  return (map[at + (bit >> 3)] & (1 << (bit % 8))) !== 0;
}

/** The proof covers the opaque texels and nothing translucent. */
export function predOpacity(t: G8astcTexture, map: Uint8Array): string[] {
  const size = decodeOpacityPayload(map);
  if (size.width !== t.width || size.height !== t.height)
    return [`${t.name}: the map is ${size.width}x${size.height}`];
  const edge = t.opaque === "all" ? t.width : t.width / 4;
  let missing = 0;
  let wrong = 0;
  // Only whole cells can be proven at the texture's edge.
  for (let y = 0; y + 4 <= t.height; y += 4)
    for (let x = 0; x + 4 <= t.width; x += 4) {
      const proven = provenAt(map, x, y);
      if (proven && x + 4 > edge) wrong++;
      if (!proven && x + 4 <= edge) missing++;
    }
  const out: string[] = [];
  if (wrong) out.push(`${t.name}: ${wrong} translucent cells proven opaque`);
  if (missing) out.push(`${t.name}: ${missing} opaque cells not proven`);
  return out;
}

function predWire(
  ex: G8astcExpected,
  bytes: Uint8Array,
  log: AstcClientLog,
  granted: boolean,
): string[] {
  if (!log.end || log.fatal !== null)
    return [`the viewer ended early: ${log.fatal}`];
  const out = validateRecording(bytes, 24).slice(0, 3);
  const want = granted
    ? { mode: "astc", encoder: ex.encoder }
    : { mode: "passthrough", encoder: null };
  if (JSON.stringify(log.delivery) !== JSON.stringify(want))
    out.push(`the session declares ${JSON.stringify(log.delivery)}`);
  if (!granted && out.length === 0) {
    const metas = JSON.stringify(
      decodeRecording(bytes, 24).records.map((r) => r.meta),
    );
    if (/"astc"|ASTC_4x4|astcenc/.test(metas))
      out.push("a record names the ASTC delivery");
  }
  return out;
}

interface Viewer {
  log: AstcClientLog;
  bytes: Uint8Array;
}

export async function runG8astc(
  out: string,
  ex: G8astcExpected,
): Promise<{ checks: G8tCheck[]; report: Record<string, unknown> }> {
  const g = join(out, "g8astc");
  const viewer = async (rel: string): Promise<Viewer | null> => {
    const dir = join(g, rel);
    if (skipped(dir) !== null || !existsSync(join(dir, "client.json")))
      return null;
    const log = await readJson<AstcClientLog>(join(dir, "client.json"));
    if (log === undefined) return null;
    return { log, bytes: await readFile(join(dir, "recording.rs24")) };
  };
  const first = await viewer("live/first");
  const late = await viewer("live/late");
  const astc = await viewer("mixed/astc");
  const plain = await viewer("mixed/plain");
  const http = parseJsonl<HttpLine>(
    await readText(join(g, "live/host/evidence/resources.jsonl")),
  );
  const result = await readJson<{
    stream?: {
      status?: string;
      gate8?: { delivery_stats?: Record<string, unknown> };
    };
  }>(join(g, "live/host/evidence/result.json"));
  const stats = result?.stream?.gate8?.delivery_stats;

  const wire: string[] = [];
  for (const [name, v, granted] of [
    ["first", first, true],
    ["late", late, true],
    ["mixed astc", astc, true],
    ["mixed plain", plain, false],
  ] as const)
    if (v)
      wire.push(
        ...predWire(ex, v.bytes, v.log, granted).map((p) => `${name}: ${p}`),
      );

  const bodies: string[] = [];
  if (first) {
    const read = (hash: string) =>
      readFile(join(g, "live/first/bodies", hash)).catch(() => null);
    for (const t of ex.textures.filter(
      (e) => e.astc && e.until_version === undefined,
    )) {
      const ids = first.log.rows
        .filter((r) => nameOf(ex, r) === t)
        .map((r) => r.id);
      const of = (encoding: string) =>
        first.log.fetches.find(
          (f) => f.encoding === encoding && ids.includes(f.texture ?? -1),
        );
      const body = await read(of("astc")?.hash ?? "-");
      const map = await read(of("astc-opacity")?.hash ?? "-");
      if (body === null || map === null) {
        bodies.push(`${t.name}: no ASTC body or proof`);
        continue;
      }
      const p = decodeTexturePayload(body);
      if (
        p.format !== "ASTC_4x4" ||
        p.width !== t.width ||
        p.height !== t.height ||
        p.mipmaps !== (t.mipmaps === true)
      )
        bodies.push(`${t.name}: the body is ${p.format} ${p.width}`);
      bodies.push(...predOpacity(t, map));
    }
  }

  let mixed: string[] | null = null;
  if (astc && plain) {
    mixed = [
      ...predCold(ex, astc.log).map((p) => `astc: ${p}`),
      ...predSettled(ex, astc.log).map((p) => `astc: ${p}`),
    ];
    const decoded = new Set(
      eligibleRows(ex, astc.log.rows).map((row) => row.hash),
    );
    for (const f of astc.log.fetches)
      if (decoded.has(f.hash)) mixed.push(`astc: fetched a decoded body`);
    for (const f of plain.log.fetches)
      if (f.status !== 200 || !f.sha_ok)
        mixed.push(`plain: ${f.hash.slice(0, 12)} ${f.status}`);
    for (const t of ex.textures.filter((e) => e.astc)) {
      const encoding = t.block === undefined ? "decoded" : "block";
      if (
        !plain.log.fetches.some(
          (f) =>
            f.encoding === encoding &&
            plain.log.rows.some(
              (r) => r.id === f.texture && nameOf(ex, r) === t,
            ),
        )
      )
        mixed.push(`plain: no ${encoding} body of ${t.name}`);
    }
  }

  let counters: string[] | null = null;
  if (stats) {
    counters = [];
    const n = (key: string) => Number(stats[key] ?? Number.NaN);
    const eligible = ex.textures.filter((t) => t.astc).length;
    if (stats.codec !== "astc") counters.push(`codec ${String(stats.codec)}`);
    if (n("astc_pending_published") !== eligible)
      counters.push(`${n("astc_pending_published")} keys, not ${eligible}`);
    if (
      n("astc_pending_published") !==
      n("astc_pending_settled") + n("astc_pending_fallback")
    )
      counters.push("a published key has no outcome");
    if (!(n("astc_built") >= eligible - 1)) counters.push(`${n("astc_built")}`);
    if (!(n("encode_us_total") > 0) || !(n("queue_us_max") >= 0))
      counters.push("no encode or queue time");
    if (result?.stream?.status !== "closed")
      counters.push(`the stream is ${result?.stream?.status}`);
  }

  const checks = [
    check(
      "astc-wire",
      "every viewer's records validate as render-stream/24. A viewer offering ASTC gets a session of mode astc, and one that does not gets mode passthrough and no record naming the delivery",
      first && late && astc && plain ? wire : null,
    ),
    check(
      "astc-cold",
      "the first transaction carries each eligible texture's pending key and no variant, with its decode on a worker, a texture created later is first named with its key or its variant, and no other texture ever carries a key",
      first ? predCold(ex, first.log) : null,
    ),
    check(
      "astc-settled",
      "each pending key is followed by the variant at the same version, and none is left at the end",
      first && late
        ? [...predSettled(ex, first.log), ...predSettled(ex, late.log)]
        : null,
    ),
    check(
      "astc-late",
      "a late viewer's first transaction has each eligible texture's variant or pending key",
      late ? predCold(ex, late.log, true) : null,
    ),
    check(
      "astc-no-decoded-get",
      "the live-only host's HTTP log has no GET of an eligible texture's decoded body, and has every body its viewers read, each eligible texture's ASTC among them",
      first && late && http.length > 0
        ? predNoDecodedGet(ex, [first.log, late.log], http)
        : null,
    ),
    check(
      "astc-bodies",
      "each ASTC body is a GRT1 of the texture's shape, and its proof covers the opaque texels and no translucent one, glass over the backdrop included",
      first ? bodies : null,
    ),
    check(
      "astc-mixed",
      "beside an ASTC viewer, a viewer without the offer reads each eligible texture's decoded body, or its block",
      mixed,
    ),
    check(
      "astc-counters",
      "result.json counts one pending key per eligible texture, each with an outcome, and the encodes' queue and run time",
      counters,
    ),
  ];
  return { checks, report: { stats: stats ?? null } };
}

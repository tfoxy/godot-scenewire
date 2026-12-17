// Gate 8 g8w11's live-coding checks (W11t, protocol/render-stream-11.md "As built (W11t)"), judged
// on the g8w11 group's /24 captures and its coding/ legs (run-gate8.sh run_g8w11_coding):
//
//   coding-wire            the golden-24 draw and prediction vectors and every honest g8w11 recording, coded by
//                          the capture's encoder (rs_live_coding_tool, zstd-base and zstd), decodes
//                          in rs-core (rs-core-check live-decode) to exactly its messages
//   coding-wire-sabotages  on the scale patch recording, a dropped base and a wrong prefix are
//                          rs-core `coding` errors (not retained; checksum)
//   coding-negotiated      live: each viewer gets the coding its offer and GRC_LIVE_CODING imply
//                          (zstd-base, zstd, off; off for every viewer of the host-off leg)
//   coding-lossless        live: what each viewer decoded is byte for byte the host's tap of its
//                          connection, with the end record
//   coding-validates       live: every viewer's decoded stream passes rs-core-check at /24
//   coding-applies-as-off  live: the zstd-base viewers' resolved state at every frame they share
//                          with the uncoded viewer equals the uncoded viewer's
//   coding-smaller         live: the zstd-base viewers' wire bytes are under a third of their
//                          uncoded bytes, with based frames
//   w13-equiv              live: every coded viewer matches the uncoded viewer's un-predicted
//                          bytes at common frames and bases, and resolved state at common frames
//   coding-shared          live: reuse of zstd-base messages is counted per connection and bounded
//                          by the number of coded messages, with some reuse on coding/live
//   w13-predict-shared     live: each connection accounts for every transaction as formed or shared
//                          with some sharing on coding/live
//   coding-drop-base-caught    drop-message under zstd-base: the next transaction's base is
//                              missing, a `coding` error, the viewer resyncs (reason coding), the
//                              host logs it, a full transaction follows and decodes like the tap
//   coding-wrong-prefix-caught coding-wrong-prefix: the checksum catches it, then the same resync
//
import { createHash } from "node:crypto";
import { existsSync, mkdirSync } from "node:fs";
import { readFile } from "node:fs/promises";
import { join, resolve } from "node:path";
import { gateJudgeSpawnSync as spawnSync } from "./gate7-judge-child";
import {
  check,
  type G8aCheck,
  jsonl,
  readText,
  skipped,
} from "./gate8-adopt-checks";
import {
  MAGIC_V24,
  resolveRecording,
  rs13PlainRecords,
  splitRecords,
  wireVersionOf,
} from "./render-stream-2";
import { RS_CORE_CHECK } from "./rs-core-tool";

const EXPERIMENT = resolve(import.meta.dirname, "..", "..");
const CODING_TOOL = join(EXPERIMENT, "capture", "build", "rs_live_coding_tool");
const GOLDEN = join(EXPERIMENT, "protocol", "golden-24");
const WIRE_LEGS = [
  "scale/capture",
  "scene/capture",
  "scene/off/capture",
  "mesh/capture",
];
type CodingVersion = 24;

interface LiveDecodeSummary {
  messages: number;
  prefixed: number;
  expected: number | null;
  equal: number;
  first_mismatch: number | null;
  error: { index: number; seq: number; code: string; detail: string } | null;
  skipped: number;
}

function liveDecode(
  coded: string,
  expect: string,
  sabotage?: string,
): LiveDecodeSummary | string {
  const args = ["live-decode", coded, "--expect", expect];
  if (sabotage) args.push("--sabotage", sabotage);
  const r = spawnSync(RS_CORE_CHECK, args, { encoding: "utf8" });
  try {
    return JSON.parse((r.stdout ?? "").trim()) as LiveDecodeSummary;
  } catch {
    return `rs-core-check live-decode: ${(r.stderr ?? "").slice(0, 200)}`;
  }
}

function encode(rec: string, out: string, coding: string): string | null {
  const r = spawnSync(CODING_TOOL, ["encode", rec, out, "--coding", coding], {
    encoding: "utf8",
  });
  return r.status === 0
    ? null
    : `rs_live_coding_tool: ${(r.stderr ?? "").slice(0, 200)}`;
}

interface ViewerReport {
  stream_id: string;
  offer: string;
  window: number;
  version: number;
  transactions: number;
  wire_bytes: number;
  errors: { index: number; seq: number; detail: string }[];
  resyncs: number[];
  full_after_resync: number[];
  skipped: number;
  end: boolean;
  fatal: string | null;
  coding: { coded: boolean | null; prefixed: number };
}

interface HostConnection {
  connection: number;
  stream_id: string | null;
  version: number;
  bytes_sent: number;
  transactions: number;
  live_coding?: { coding: string; messages?: number; shared?: number };
  predict?: { formed?: number; shared?: number };
}

export interface Viewer {
  dir: string;
  version: CodingVersion;
  report: ViewerReport | null;
  decoded: Uint8Array | null;
  host: HostConnection | null;
  tap: Uint8Array | null;
  log: Record<string, unknown>[];
}

async function bytesOf(path: string): Promise<Uint8Array | null> {
  try {
    return new Uint8Array(await readFile(path));
  } catch {
    return null;
  }
}

async function viewerEvidenceOf(leg: string) {
  const host = join(leg, "host");
  const summary = await readText(join(host, "evidence", "live-summary.json"));
  if (summary === undefined) return null;
  const conns =
    (JSON.parse(summary) as { connections?: HostConnection[] }).connections ??
    [];
  const out: Viewer[] = [];
  for (let k = 1; existsSync(join(leg, `viewer-${k}`)); k++) {
    const dir = join(leg, `viewer-${k}`);
    const text = await readText(join(dir, "coding-receiver.json"));
    const report =
      text === undefined ? null : (JSON.parse(text) as ViewerReport);
    const c = report
      ? (conns.find((x) => x.stream_id === report.stream_id) ?? null)
      : null;
    const version = 24;
    out.push({
      dir,
      version,
      report,
      decoded: await bytesOf(join(dir, `decoded.rs${version}`)),
      host: c,
      tap: c
        ? await bytesOf(join(host, "tap", `stream-${c.connection}.rs24`))
        : null,
      log: c
        ? jsonl(await readText(join(host, "tap", `live-${c.connection}.jsonl`)))
        : [],
    });
  }
  return { viewers: out, connections: conns };
}

export async function viewersOf(leg: string): Promise<Viewer[] | null> {
  return (await viewerEvidenceOf(leg))?.viewers ?? null;
}

const equalBytes = (a: Uint8Array, b: Uint8Array): boolean =>
  a.length === b.length && a.every((x, i) => x === b[i]);

/** The records of a stream (magic + records) as byte strings, first the session. */
function records(data: Uint8Array, version: CodingVersion = 24): string[] {
  return splitRecords(data, version).records.map((r) =>
    Buffer.from(r.bytes).toString("latin1"),
  );
}

function rsCoreValidate(path: string, version: CodingVersion = 24): string {
  const r = spawnSync(
    RS_CORE_CHECK,
    ["validate", path, "--version", `${version}`],
    {
      encoding: "utf8",
    },
  );
  const cols = ((r.stdout ?? "").trim().split("\n").at(-1) ?? "").split("\t");
  return cols[1] === "ok"
    ? "ok"
    : `${cols[1] ?? "?"}: ${(cols[2] ?? "").slice(0, 200)}`;
}

/** Compare transaction bytes at the same frame and base, independent of each
 * connection's sequence numbers and predictive history. */
function transactionsByFrame(data: Uint8Array): Map<string, string> {
  const out = new Map<string, string>();
  const frameOfSeq = new Map<number, number>();
  const decoder = new TextDecoder();
  let resources: Uint8Array[] = [];
  for (const { bytes } of rs13PlainRecords(
    splitRecords(data, 24).records,
    24,
  )) {
    const metaLength = new DataView(
      bytes.buffer,
      bytes.byteOffset,
      bytes.byteLength,
    ).getUint32(4, true);
    const text = decoder.decode(bytes.subarray(8, 8 + metaLength));
    const meta = JSON.parse(text) as {
      type: string;
      seq: number;
      frame: number;
      base_seq: number | null;
    };
    if (meta.type === "resource") {
      resources.push(bytes);
      continue;
    }
    if (meta.type !== "transaction") continue;
    frameOfSeq.set(meta.seq, meta.frame);
    const base = meta.base_seq === null ? null : frameOfSeq.get(meta.base_seq);
    const hash = createHash("sha256");
    for (const resource of resources) hash.update(resource);
    resources = [];
    hash.update(
      text
        .replace(/"seq":\d+/, '"seq":0')
        .replace(/"base_seq":\d+/, '"base_seq":0'),
    );
    hash.update(bytes.subarray(8 + metaLength));
    out.set(`${meta.frame}:${base}`, hash.digest("hex"));
  }
  return out;
}

function statesByFrame(data: Uint8Array): Map<number, string> {
  return new Map(
    resolveRecording(data, 24).transactions.map((transaction) => [
      transaction.frame,
      JSON.stringify(transaction.state),
    ]),
  );
}

/** The expected coding of a viewer: its offer against the host's GRC_LIVE_CODING. */
function expectedCoding(offer: string, host: string): string {
  const tokens = offer.split(",");
  if (host === "zstd-base" && tokens.includes("zstd-base")) return "zstd-base";
  if (host !== "off" && tokens.includes("zstd")) return "zstd";
  return "off";
}

function isCounter(value: unknown): value is number {
  return typeof value === "number" && Number.isInteger(value) && value >= 0;
}

export async function runG8w11Coding(g: string): Promise<G8aCheck[]> {
  const checks: G8aCheck[] = [];
  const coding = join(g, "coding");
  const scratch = join(coding, "wire");
  mkdirSync(scratch, { recursive: true });

  // coding-wire
  {
    const problems: string[] = [];
    const inputs: [string, string][] = [
      "draw-full",
      "draw-patch",
      "inline",
      "predict",
    ].map((name) => [`golden-24/${name}`, join(GOLDEN, `${name}.rs24`)]);
    for (const leg of WIRE_LEGS) {
      if (skipped(join(g, leg))) continue;
      for (const sink of ["recording.rs24", "recording-patch.rs24"])
        inputs.push([`${leg}/${sink}`, join(g, leg, sink)]);
    }
    let prefixed = 0;
    let files = 0;
    for (const [name, rec] of inputs) {
      const data = await bytesOf(rec);
      if (!data) {
        problems.push(`${name}: recording missing`);
        continue;
      }
      if (wireVersionOf(data) !== 24) {
        problems.push(`${name}: expected render-stream/24 framing`);
        continue;
      }
      for (const c of ["zstd-base", "zstd"]) {
        const coded = join(scratch, `${name.replaceAll("/", "_")}.${c}.coded`);
        const e = encode(rec, coded, c);
        if (e) {
          problems.push(`${name} ${c}: ${e}`);
          continue;
        }
        const r = liveDecode(coded, rec);
        if (typeof r === "string") problems.push(`${name} ${c}: ${r}`);
        else {
          files++;
          if (c === "zstd-base") prefixed += r.prefixed;
          if (r.error || r.first_mismatch !== null || r.equal !== r.expected)
            problems.push(
              `${name} ${c}: ${r.equal}/${r.expected} equal, ${r.error ? `${r.error.code}: ${r.error.detail}` : `first mismatch ${r.first_mismatch}`}`,
            );
          if (c === "zstd" && r.prefixed !== 0)
            problems.push(`${name} zstd: ${r.prefixed} based frames`);
        }
      }
    }
    if (prefixed === 0)
      problems.push("no based frame anywhere (the check proves nothing)");
    checks.push(
      check(
        "coding-wire",
        "W11t: golden-24 draw and prediction vectors and every honest g8w11 recording, coded by the capture's encoder (zstd-base and zstd), decode in rs-core to exactly their messages",
        existsSync(CODING_TOOL) && existsSync(RS_CORE_CHECK)
          ? problems
          : ["coding tool or rs-core-check missing"],
        `${files} coded streams, ${prefixed} based frames`,
      ),
    );
  }
  // coding-wire-sabotages
  {
    const rec = join(g, "scale/capture/recording-patch.rs24");
    const coded = join(
      scratch,
      "scale_capture_recording-patch.rs24.zstd-base.coded",
    );
    const problems: string[] = [];
    let detail = "";
    if (existsSync(coded)) {
      for (const [s, want] of [
        ["drop-base", "not retained"],
        ["wrong-prefix", "checksum"],
      ] as const) {
        const r = liveDecode(coded, rec, s);
        if (typeof r === "string") problems.push(`${s}: ${r}`);
        else if (r.error?.code !== "coding" || !r.error.detail.includes(want))
          problems.push(
            `${s}: expected a coding error (${want}), got ${JSON.stringify(r.error)}`,
          );
        else
          detail += `${s}: seq ${r.error.seq} ${r.error.code}, ${r.skipped} skipped after it; `;
      }
    }
    checks.push(
      check(
        "coding-wire-sabotages",
        "W11t: a dropped base and a wrong prefix are rs-core coding errors (missing base; content checksum)",
        skipped(join(g, "scale/capture"))
          ? null
          : existsSync(coded)
            ? problems
            : ["coded scale patch recording missing"],
        detail,
      ),
    );
  }

  // the live legs
  const liveDir = join(coding, "live");
  const liveSkipped = skipped(liveDir) || skipped(join(liveDir, "host"));
  const liveEvidence = liveSkipped ? null : await viewerEvidenceOf(liveDir);
  const live = liveEvidence?.viewers ?? null;
  const hostOffEvidence = skipped(join(coding, "host-off"))
    ? null
    : await viewerEvidenceOf(join(coding, "host-off"));
  const active = (
    [
      ["live", live, "zstd-base", 4, liveEvidence?.connections ?? []],
      [
        "host-off",
        hostOffEvidence?.viewers ?? null,
        "off",
        1,
        hostOffEvidence?.connections ?? [],
      ],
    ] as const
  ).filter(
    ([leg]) =>
      !skipped(join(coding, leg)) && !skipped(join(coding, leg, "host")),
  );
  const missing = active.flatMap(([leg, viewers, , expected]) =>
    viewers?.length === expected
      ? []
      : [`${leg}: found ${viewers?.length ?? 0} viewers, expected ${expected}`],
  );
  {
    const problems = [...missing];
    for (const [, viewers, hostCoding] of active) {
      if (!viewers) continue;
      for (const v of viewers) {
        const hello = v.log.find((entry) => entry.event === "hello");
        if (!v.report || !v.host || !hello) {
          problems.push(
            `${v.dir}: missing viewer report, host connection or hello log`,
          );
          continue;
        }
        const want = expectedCoding(v.report.offer, hostCoding);
        if (
          v.host.version !== 24 ||
          hello.protocol !== "render-stream/24" ||
          hello.live_coding !== (v.report.offer || null) ||
          hello.live_coding_chosen !== want
        )
          problems.push(
            `${v.dir}: host hello for offer "${v.report.offer}" got ${hello.live_coding_chosen} at ${hello.protocol}, expected ${want} at render-stream/24`,
          );
        if ((v.report.coding.coded === true) !== (want !== "off"))
          problems.push(
            `${v.dir}: the viewer saw coded=${v.report.coding.coded}`,
          );
      }
    }
    checks.push(
      check(
        "coding-negotiated",
        "W11t: the viewer offers, the host chooses: zstd-base, zstd or off by offer and GRC_LIVE_CODING",
        problems,
      ),
    );
  }
  {
    const lossless = [...missing];
    const validates = [...missing];
    let n = 0;
    for (const [, viewers] of active) {
      for (const v of viewers ?? []) {
        if (!v.report || !v.decoded || !v.tap) {
          lossless.push(`${v.dir}: missing decoded stream or tap`);
          validates.push(`${v.dir}: missing decoded stream or tap`);
          continue;
        }
        n++;
        if (v.report.version !== 24 || wireVersionOf(v.decoded) !== 24)
          validates.push(
            `${v.dir}: expected a render-stream/24 report and stream`,
          );
        if (!v.report.end || v.report.fatal || v.report.errors.length > 0)
          lossless.push(
            `${v.dir}: end ${v.report.end}, fatal ${v.report.fatal}, ${v.report.errors.length} errors`,
          );
        if (!equalBytes(v.decoded, v.tap))
          lossless.push(
            `${v.dir}: decoded ${v.decoded.length} B differs from the tap's ${v.tap.length} B`,
          );
        const r = rsCoreValidate(
          join(v.dir, `decoded.rs${v.version}`),
          v.version,
        );
        if (r !== "ok") validates.push(`${v.dir}: ${r}`);
      }
    }
    checks.push(
      check(
        "coding-lossless",
        "W11t: every viewer decoded, byte for byte, the host's tap of its connection, end record included",
        active.length > 0 ? lossless : null,
        `${n} viewers`,
      ),
    );
    checks.push(
      check(
        "coding-validates",
        "W11t: every viewer's decoded stream passes rs-core-check at /24",
        active.length > 0 ? validates : null,
      ),
    );
  }
  {
    const problems: string[] = [];
    let detail = "";
    const off = live?.find((v) => v.report?.offer === "");
    const based =
      live?.filter((v) => v.report?.offer.includes("zstd-base")) ?? [];
    if (live && off?.decoded && based.length > 0) {
      const ref = statesByFrame(off.decoded);
      for (const v of based) {
        if (!v.decoded) {
          problems.push(`${v.dir}: no decoded stream`);
          continue;
        }
        let common = 0;
        for (const [frame, s] of statesByFrame(v.decoded)) {
          const o = ref.get(frame);
          if (o === undefined) continue;
          common++;
          if (o !== s) {
            problems.push(
              `${v.dir}: frame ${frame} resolves differently from the uncoded viewer`,
            );
            break;
          }
        }
        if (common < 20)
          problems.push(
            `${v.dir}: only ${common} frames shared with the uncoded viewer`,
          );
        detail += `${v.dir.split("/").at(-1)}: ${common} shared frames; `;
      }
    }
    checks.push(
      check(
        "coding-applies-as-off",
        "W11t: zstd-base viewers resolve the same state as the uncoded viewer at every frame both received",
        live ? problems : null,
        detail,
      ),
    );
    const smaller: string[] = [];
    const sizes: string[] = [];
    for (const v of based) {
      if (!v.report || !v.tap || !v.host || !(v.host.bytes_sent > 0)) {
        smaller.push(`${v.dir}: missing coding size evidence`);
        continue;
      }
      const wire = v.host.bytes_sent;
      const uncoded = v.tap.length - MAGIC_V24.length;
      if (v.report.coding.prefixed === 0)
        smaller.push(`${v.dir}: no based frame`);
      if (wire !== v.report.wire_bytes || wire * 3 > uncoded)
        smaller.push(
          `${v.dir}: host sent ${wire} B, viewer received ${v.report.wire_bytes} B, uncoded ${uncoded} B`,
        );
      sizes.push(`${v.dir.split("/").at(-1)}: ${uncoded} -> ${wire} B`);
    }
    checks.push(
      check(
        "coding-smaller",
        "W11t: zstd-base viewers' wire bytes are under a third of their uncoded bytes, with based frames",
        live ? smaller : null,
        sizes.join("; "),
      ),
    );
  }
  {
    const id = "w13-equiv";
    const criterion =
      "W13b: all coded viewers match the uncoded viewer's un-predicted transaction and resource bytes at common frames and bases, with sequence numbers normalized, and resolve alike at common frames";
    const problems =
      live?.length === 4
        ? []
        : [`live: found ${live?.length ?? 0} viewers, expected 4`];
    const compared: string[] = [];
    const off = live?.find((v) => v.report?.offer === "");
    if (!off?.decoded) problems.push("missing the uncoded viewer recording");
    if (off?.decoded) {
      try {
        const reference = transactionsByFrame(off.decoded);
        const referenceStates = statesByFrame(off.decoded);
        for (const viewer of live ?? []) {
          if (viewer === off) continue;
          if (!viewer.decoded) {
            problems.push(`${viewer.dir}: no decoded stream`);
            continue;
          }
          let common = 0;
          for (const [key, hash] of transactionsByFrame(viewer.decoded)) {
            const expected = reference.get(key);
            if (expected === undefined) continue;
            common++;
            if (hash !== expected) {
              problems.push(
                `${viewer.dir}: frame and base ${key} differ from the uncoded viewer`,
              );
              break;
            }
          }
          let frames = 0;
          for (const [frame, state] of statesByFrame(viewer.decoded)) {
            const expected = referenceStates.get(frame);
            if (expected === undefined) continue;
            frames++;
            if (state !== expected) {
              problems.push(
                `${viewer.dir}: frame ${frame} resolves differently from the uncoded viewer`,
              );
              break;
            }
          }
          if (common === 0 || frames < 5)
            problems.push(
              `${viewer.dir}: ${common} transactions from a common base and ${frames} frames in common with the uncoded viewer (too little overlap to judge)`,
            );
          compared.push(
            `${viewer.dir.split("/").at(-1)}: ${common} matched transactions, ${frames} frames resolved alike`,
          );
        }
      } catch (error) {
        problems.push(String(error));
      }
    }
    checks.push(
      liveSkipped
        ? {
            id,
            criterion,
            passed: true,
            status: "not-run",
            detail: "skipped-by-tier: coding/live",
            gating: false,
          }
        : check(id, criterion, problems, compared.join("; ")),
    );
  }
  {
    const codingProblems = [...missing];
    const predictProblems = [...missing];
    const codingTotals: string[] = [];
    const predictTotals: string[] = [];
    for (const [leg, viewers, hostCoding, , connections] of active) {
      const matched = new Map<number, string>();
      const expectedBased = new Set<number>();
      let predictShared = 0;
      for (const { dir, host, report } of viewers ?? []) {
        if (!host || !report) {
          const problem = `${dir}: missing host connection or viewer report`;
          codingProblems.push(problem);
          predictProblems.push(problem);
          continue;
        }
        if (expectedCoding(report.offer, hostCoding) === "zstd-base")
          expectedBased.add(host.connection);
        const previous = matched.get(host.connection);
        if (previous !== undefined) {
          const problem = `${dir}: host connection ${host.connection} already matched by ${previous}`;
          codingProblems.push(problem);
          predictProblems.push(problem);
          continue;
        }
        matched.set(host.connection, dir);
        if (!host.predict) {
          predictProblems.push(`${dir}: missing predict object`);
          continue;
        }
        const { formed, shared } = host.predict;
        if (
          !isCounter(formed) ||
          !isCounter(shared) ||
          formed + shared !== host.transactions
        )
          predictProblems.push(
            `${dir}: invalid predict.shared=${shared} and predict.formed=${formed} for transactions=${host.transactions}`,
          );
        else predictShared += shared;
      }
      const codedSharedByConnection = new Map<number, number>();
      for (const { connection, live_coding: coding } of connections) {
        if (coding?.coding !== "zstd-base" && !expectedBased.has(connection))
          continue;
        const shared = coding?.shared;
        const messages = coding?.messages;
        if (!isCounter(shared) || !isCounter(messages) || shared > messages) {
          const label =
            matched.get(connection) ?? `${leg}: host connection ${connection}`;
          codingProblems.push(
            `${label}: invalid live_coding.shared=${shared} for messages=${messages}`,
          );
        } else codedSharedByConnection.set(connection, shared);
      }
      let codedShared = 0;
      for (const shared of codedSharedByConnection.values())
        codedShared += shared;
      if (leg === "live" && codedShared === 0)
        codingProblems.push(`${leg}: total shared is zero`);
      if (leg === "live" && predictShared === 0)
        predictProblems.push(`${leg}: total shared is zero`);
      codingTotals.push(`${leg}: ${codedShared} shared`);
      predictTotals.push(`${leg}: ${predictShared} shared`);
    }
    checks.push(
      check(
        "coding-shared",
        "Each zstd-base viewer reports a non-negative integer shared count bounded by its coded messages, and coding/live shares at least one message",
        active.length > 0 ? codingProblems : null,
        codingTotals.join("; "),
      ),
      check(
        "w13-predict-shared",
        "Each live viewer reports non-negative integer formed and shared counts that sum to its transactions, and coding/live shares at least one transaction",
        active.length > 0 ? predictProblems : null,
        predictTotals.join("; "),
      ),
    );
  }
  // the sabotages, live
  for (const [id, leg, want] of [
    ["coding-drop-base-caught", "sabotage-drop-base", "not retained"],
    ["coding-wrong-prefix-caught", "sabotage-wrong-prefix", "checksum"],
  ] as const) {
    const dir = join(coding, leg);
    if (skipped(dir) || skipped(join(dir, "host"))) {
      checks.push({
        id,
        criterion: `W11t: ${leg} is a coding error and resyncs`,
        passed: true,
        status: "not-run",
        detail: `skipped-by-tier: ${leg}`,
        gating: false,
      });
      continue;
    }
    const problems: string[] = [];
    let detail = "";
    const viewers = await viewersOf(dir);
    const v = viewers?.[0];
    if (viewers?.length !== 1 || !v?.report || !v.decoded || !v.tap)
      problems.push(
        "expected one viewer with a report, decoded stream and tap",
      );
    else if (v.report.version !== 24 || wireVersionOf(v.decoded) !== 24)
      problems.push("expected a render-stream/24 report and stream");
    else {
      const e = v.report.errors[0];
      if (!e?.detail.startsWith("coding") || !e.detail.includes(want))
        problems.push(
          `expected a coding error (${want}), got ${JSON.stringify(e ?? null)}`,
        );
      else {
        detail = `seq ${e.seq}: ${e.detail.slice(0, 120)}`;
        if (v.report.resyncs[0] !== e.seq)
          problems.push(`no resync for seq ${e.seq}`);
        const logged = v.log.some(
          (l) =>
            l.event === "resync" && l.seq === e.seq && l.reason === "coding",
        );
        if (!logged)
          problems.push(
            `the host logged no resync (reason coding) for seq ${e.seq}`,
          );
        if (v.report.full_after_resync.length === 0)
          problems.push("no full transaction followed");
        if (!v.report.end)
          problems.push("the stream did not reach its end record");
        if (
          id === "coding-wrong-prefix-caught" &&
          !v.log.some(
            (line) =>
              line.event === "sabotage" &&
              line.kind === "coding-wrong-prefix" &&
              line.seq === e.seq,
          )
        )
          problems.push(
            `the host logged no wrong-prefix sabotage for seq ${e.seq}`,
          );
        // Everything the viewer decoded is the tap's, in order.
        const tap = records(v.tap, v.version);
        let at = 0;
        for (const r of records(v.decoded, v.version).slice(1)) {
          while (at < tap.length && tap[at] !== r) at++;
          if (at === tap.length) {
            problems.push(
              "a decoded message is not in the host's tap (in order)",
            );
            break;
          }
          at++;
        }
      }
    }
    checks.push(
      check(
        id,
        `W11t: ${leg.replace("sabotage-", "")} under zstd-base is a coding error (${want}); the viewer resyncs, the host logs it, and the stream continues from a full transaction`,
        problems,
        detail,
      ),
    );
  }
  return checks;
}

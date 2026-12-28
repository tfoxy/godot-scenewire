import { join } from "node:path";
import type { Applied, LifecycleShot } from "../../web/client-check/lifecycle";
import type { ClientCheckPage } from "../../web/client-check/page";
import { LIFECYCLE_CASES, type LifecycleCase } from "./client-lifecycle";
import { decodePngRgba } from "./gate-minus1-checks";
import { G6L_QUIT_FRAME } from "./gate6l-checks";
import { G6S_ONE_PAYLOAD_SLACK_BYTES } from "./gate6s-checks";
import {
  check,
  exitCode,
  jsonl,
  readJson,
  readText,
} from "./gate8-adopt-checks";

interface Probe {
  applied: Applied[];
  connections: number;
  start: number | null;
  end: number | null;
}

interface LifecycleEvidence extends Probe {
  resumed?: boolean;
  before?: Probe;
  after?: Probe;
  closed?: boolean;
  shot?: LifecycleShot;
  statuses?: ClientCheckPage["statuses"];
  completionTimedOut?: boolean;
}

interface HostEvent {
  frame: number;
  event?: string;
  seq?: number;
  stage?: string;
  coalesced?: number;
  sent?: { seq: number; encoding: string; stale_from?: number | null } | null;
}

interface ResourceEvent {
  frame: number;
  op: string;
  hash: string | null;
  kind?: string | null;
  id?: number | null;
  version?: number | null;
  method?: string;
}

interface Residency {
  budget_bytes: number;
  bytes: number;
  gl_texture_bytes: number;
  pinned_bytes: number;
  evictions: number;
  wasm_heap_bytes: number;
}

interface Sample {
  t_ms: number;
  stats: { applied: number } | null;
  residency?: Residency;
}

interface ClientReport {
  provenance?: { ok: boolean };
  page_harness_inputs?: unknown[];
  lifecycle?: LifecycleEvidence;
  measurement?: { timeline: Sample[] };
}

async function jsonLines<T>(path: string): Promise<T[]> {
  return jsonl<T>(await readText(path));
}

async function runEvidence(root: string) {
  const [host, receiver, report] = await Promise.all([
    exitCode(join(root, "host")),
    exitCode(join(root, "receiver")),
    readJson<ClientReport>(join(root, "receiver/client-check.json")),
  ]);
  return {
    report,
    ok:
      host === "0" &&
      receiver === "0" &&
      report?.provenance?.ok === true &&
      report.page_harness_inputs?.length === 0,
  };
}

// The gate6-scene fixture's TEXA is image 2. Image frees carry the id without a payload hash.
const TEXA_ID = 2;

function isGet(row: ResourceEvent) {
  return row.op === "http-get" && row.method !== "OPTIONS";
}

function checkTEXA(
  resources: ResourceEvent[],
  from: number,
  to: number,
  recoveryAppliedFrame: number,
  expectFreed: boolean,
  issues: string[],
): string {
  const versions = new Map<number, { frame: number; hash: string }>();
  let freeFrame: number | undefined;
  for (const row of resources) {
    if (row.kind !== "image" || row.id !== TEXA_ID) continue;
    if (row.op === "free" && row.frame >= from && row.frame < to)
      freeFrame = row.frame;
    if (
      (row.op === "texture_2d_create" || row.op === "texture_2d_update") &&
      row.version != null &&
      row.hash
    )
      versions.set(row.version, { frame: row.frame, hash: row.hash });
  }
  const current = [...versions.entries()]
    .filter(([, row]) => row.frame <= to)
    .sort(([a], [b]) => b - a);
  const latest = current[0];
  if (!latest) issues.push("missing TEXA version evidence");
  const landed = new Set(
    current.filter(([, row]) => row.frame >= from).map(([, row]) => row.hash),
  );
  const fetches = resources.filter(
    (row) =>
      isGet(row) &&
      row.frame >= from &&
      (expectFreed || row.frame <= recoveryAppliedFrame) &&
      row.hash !== null &&
      landed.has(row.hash),
  );
  if (expectFreed) {
    if (freeFrame === undefined)
      issues.push("TEXA has no image free during the suspension");
    if (fetches.length)
      issues.push(
        `${fetches.length} GETs for TEXA versions freed during the suspension`,
      );
    return `TEXA freed at frame ${freeFrame}; ${landed.size} in-window versions, ${fetches.length} GETs`;
  }
  if (freeFrame !== undefined)
    issues.push(`TEXA unexpectedly freed at frame ${freeFrame}`);
  const latestDetail = `latest TEXA version ${latest?.[0]} (${latest?.[1].hash.slice(0, 12)})`;
  if (
    fetches.length > 1 ||
    (fetches.length === 1 && fetches[0].hash !== latest?.[1].hash)
  )
    issues.push(
      `${fetches.length} GETs for in-window TEXA versions; expected at most one, for ${latestDetail}`,
    );
  return `${latestDetail}; ${fetches.length} GETs for in-window versions${fetches.length ? ` at frame ${fetches[0].frame}` : ""}`;
}

async function checkPicture(
  out: string,
  dir: string,
  shot: LifecycleEvidence["shot"],
  host: HostEvent,
  connection: number,
  issues: string[],
): Promise<string> {
  const at = `seq ${host.sent?.seq} at host frame ${host.frame}`;
  if (
    !shot ||
    shot.seq !== host.sent?.seq ||
    shot.connection !== connection ||
    shot.frame !== host.frame
  ) {
    issues.push(`missing frame-matched canvas shot for ${at}`);
    return "";
  }
  const [got, ref] = await Promise.all([
    decodePngRgba(join(dir, "receiver/lifecycle.png")),
    decodePngRgba(join(out, "g8lc/reference/shots", `frame-${host.frame}.png`)),
  ]);
  if (!got || !ref || got.width !== ref.width || got.height !== ref.height) {
    issues.push(
      `missing, unreadable or differently sized canvas shot or reference for ${at}`,
    );
    return "";
  }
  let different = 0;
  // Q7's pixel band allows one level in each RGB channel and requires identical alpha.
  for (let i = 0; i < got.data.length; i += 4) {
    if (
      Math.abs(got.data[i] - ref.data[i]) > 1 ||
      Math.abs(got.data[i + 1] - ref.data[i + 1]) > 1 ||
      Math.abs(got.data[i + 2] - ref.data[i + 2]) > 1 ||
      got.data[i + 3] !== ref.data[i + 3]
    )
      different++;
  }
  if (different) {
    issues.push(`${at}: ${different} px differ from the reference`);
    return "";
  }
  return `canvas shot matches the reference for ${at}`;
}

async function lifecycleCheck(out: string, scenario: LifecycleCase) {
  const dir = join(out, "g8lc", scenario);
  const [evidence, first, second, resources] = await Promise.all([
    runEvidence(dir),
    jsonLines<HostEvent>(join(dir, "host/tap/live-1.jsonl")),
    jsonLines<HostEvent>(join(dir, "host/tap/live-2.jsonl")),
    jsonLines<ResourceEvent>(join(dir, "host/evidence/resources.jsonl")),
  ]);
  const id = `client-lifecycle-${scenario}`;
  const criterion = `${scenario} exercises client suspension, reconnection or teardown against the host`;
  const probe = evidence.report?.lifecycle;
  if (!evidence.ok || !probe)
    return check(id, criterion, ["missing successful host/browser evidence"]);
  const sends = first.filter((event) => event.sent);
  const secondOpen = second.find((event) => event.event === "open");
  const firstNew = second.find((event) => event.sent);
  const closed = first.some((event) => event.event === "close");
  const fresh =
    secondOpen !== undefined &&
    firstNew !== undefined &&
    firstNew.frame >= secondOpen.frame &&
    firstNew.sent?.seq === 1 &&
    firstNew.sent.encoding === "full";
  if (scenario === "close") {
    const pass =
      probe.closed &&
      probe.before?.connections === 1 &&
      probe.before.applied.length > 0 &&
      closed &&
      !secondOpen;
    return check(
      id,
      criterion,
      pass ? [] : ["client or host did not close the only connection"],
      "page closed and host released its only connection",
    );
  }
  if (scenario === "reload") {
    const pass =
      probe.before?.connections === 1 &&
      probe.before.applied.length > 0 &&
      probe.after?.connections === 1 &&
      probe.after.applied[0]?.seq === 1 &&
      closed &&
      fresh;
    if (!pass || !secondOpen || !firstNew)
      return check(id, criterion, ["reload did not start a fresh full state"]);
    const issues: string[] = [];
    const gets = resources.filter(isGet);
    const before = new Set(
      gets.filter((row) => row.frame < secondOpen.frame).map((row) => row.hash),
    );
    const after = gets.filter((row) => row.frame >= secondOpen.frame);
    const repeated = after.filter(
      (row) => row.hash !== null && before.has(row.hash),
    );
    if (repeated.length)
      issues.push(
        `${repeated.length} repeated GETs after connection 2 opened at frame ${secondOpen.frame}`,
      );
    if (!resources.length) issues.push("missing reload resource log");
    const shot = probe.shot;
    const drawn = shot && second.find((row) => row.sent?.seq === shot.seq);
    if (
      !shot ||
      !drawn ||
      !probe.after?.applied.some((row) => row.seq === shot.seq)
    )
      return check(id, criterion, [
        ...issues,
        "missing post-reload canvas shot of an applied seq",
      ]);
    const picture = await checkPicture(out, dir, shot, drawn, 1, issues);
    return check(
      id,
      criterion,
      issues,
      `reload applied seq 1 full on a new socket; ${after.length} GETs after open, ${repeated.length} repeated GETs; ${picture}`,
    );
  }

  const { start, end, applied } = probe;
  if (start === null || end === null)
    return check(id, criterion, ["missing suspension interval"]);
  const during = applied.filter((row) => row.at >= start && row.at < end);
  const before = applied.filter((row) => row.at < start).at(-1);
  const after = applied.filter((row) => row.at >= end);
  const expectedMs = scenario.endsWith("30s") ? 30_000 : 2_000;
  if (!before || during.length || end - start < expectedMs)
    return check(id, criterion, [
      `suspended for ${end - start} ms with ${during.length} applies`,
    ]);
  const reconnected =
    probe.resumed === true &&
    probe.connections === 2 &&
    closed &&
    fresh &&
    after[0]?.seq === 1 &&
    after.every((row) => row.connection === 2);
  if (scenario === "sabotage-no-reconnect") {
    const interrupted = closed && probe.connections === 1 && !secondOpen;
    return check(
      id,
      criterion,
      interrupted && !reconnected && after.length === 0
        ? []
        : [
            "expected a closed socket and a failed fresh-session recovery check",
          ],
      "host closed connection 1; the fresh-session check rejected the missing connection 2",
    );
  }

  const issues: string[] = [];
  let completion = "";
  if (scenario === "frozen-30s") {
    const secondEnd = second.find(
      (row) =>
        row.event === "end" && row.frame >= (firstNew?.frame ?? Infinity),
    );
    const finalStatus = probe.statuses?.at(-1);
    const failed = probe.statuses?.find((status) => status.kind === "failed");
    if (!secondEnd) issues.push("connection 2 has no end record");
    if (failed) issues.push(`client failed: ${failed.detail}`);
    if (probe.completionTimedOut)
      issues.push("timed out waiting for connection 2 to end");
    else if (!failed && finalStatus?.kind !== "ended")
      issues.push(
        `client status is ${finalStatus?.kind ?? "missing"}, expected ended`,
      );
    if (secondEnd && !issues.length)
      completion = `; connection 2 sent end at host frame ${secondEnd.frame} and the client ended`;
  }
  const previous = sends.findIndex((event) => event.sent?.seq === before.seq);
  const stalled = previous < 0 ? undefined : sends[previous + 1];
  const held = scenario.startsWith("hidden-");
  const recovery = held && previous >= 0 ? sends[previous + 2] : firstNew;
  if (held) {
    const firstAfterCredit = after.find(
      (row) => row.seq > (stalled?.sent?.seq ?? Infinity),
    );
    if (
      probe.connections !== 1 ||
      !probe.resumed ||
      !stalled ||
      !recovery ||
      firstAfterCredit?.seq !== recovery.sent?.seq ||
      recovery.sent?.stale_from != null ||
      (recovery.coalesced ?? 0) <= (stalled.coalesced ?? 0)
    )
      issues.push(
        `first apply after the in-flight seq ${stalled?.sent?.seq} was ${firstAfterCredit?.seq}, expected host recovery seq ${recovery?.sent?.seq}`,
      );
  } else if (!reconnected) {
    issues.push(
      "resume did not apply only the new socket's fresh seq 1 full and successors",
    );
  }

  const from = stalled?.frame ?? sends[previous]?.frame;
  const to = recovery?.frame;
  if (from === undefined || to === undefined || !recovery)
    return check(id, criterion, [...issues, "missing TEXA suspension window"]);
  // Requests serving the recovery can be logged on a later host frame than the send.
  const recoveryAppliedFrame =
    (held ? first : second).find(
      (row) =>
        row.event === "ack" &&
        row.stage === "applied" &&
        row.seq === recovery.sent?.seq,
    )?.frame ?? to;
  const texa = checkTEXA(
    resources,
    from,
    to,
    recoveryAppliedFrame,
    scenario.endsWith("30s"),
    issues,
  );
  const picture =
    to <= G6L_QUIT_FRAME
      ? await checkPicture(out, dir, probe.shot, recovery, held ? 1 : 2, issues)
      : `frame ${to} is after the last shot window (${G6L_QUIT_FRAME}); judged by state alone`;
  return check(
    id,
    criterion,
    issues,
    `${end - start} ms suspended; recovery seq ${recovery.sent?.seq} at host frame ${to}; ${texa}; ${picture}${completion}`,
  );
}

export async function checkClientLifecycles(out: string) {
  return Promise.all(
    LIFECYCLE_CASES.map((scenario) => lifecycleCheck(out, scenario)),
  );
}

const CLIENT_SOAK_MEMORY_BUDGET_BYTES = 1 << 20;

export async function checkClientSoak(out: string) {
  const budget = CLIENT_SOAK_MEMORY_BUDGET_BYTES;
  const wasmGrowthLimit = 16 * 2 ** 20;
  return Promise.all(
    ["soak-scene", "sabotage-soak-no-evict"].map(async (leg) => {
      const { ok, report } = await runEvidence(join(out, "g8soak", leg));
      const id = `client-${leg}`;
      const criterion = `${leg}: six minutes of live texture churn with a one MiB residency budget`;
      const timeline = report?.measurement?.timeline ?? [];
      const first = timeline[0];
      const last = timeline.at(-1);
      const baseline = timeline.find((s) => s.t_ms >= 60_000)?.residency;
      const tail = last?.residency;
      if (
        !ok ||
        !baseline ||
        !tail ||
        !last ||
        last.t_ms < 360_000 ||
        (last.stats?.applied ?? 0) <= (first?.stats?.applied ?? 0) ||
        timeline.some((s) => s.residency?.budget_bytes !== budget)
      ) {
        return check(id, criterion, [
          "missing six-minute browser playback or memory samples",
        ]);
      }
      const peak = Math.max(
        ...timeline.flatMap(({ residency: r }) =>
          r
            ? [
                r.bytes +
                  r.gl_texture_bytes -
                  Math.max(0, r.pinned_bytes + r.gl_texture_bytes - budget),
              ]
            : [],
        ),
      );
      const growth = tail.wasm_heap_bytes - baseline.wasm_heap_bytes;
      const ceiling = budget + G6S_ONE_PAYLOAD_SLACK_BYTES;
      const sabotage = leg === "sabotage-soak-no-evict";
      const passed = sabotage
        ? peak > ceiling && tail.evictions === 0
        : peak <= ceiling && tail.evictions > 0 && growth <= wasmGrowthLimit;
      const detail = `${peak} B adjusted peak residency, ${tail.evictions} evictions, ${growth} B wasm growth from 60 s to ${last.t_ms} ms`;
      return check(id, criterion, passed ? [] : [detail], detail);
    }),
  );
}

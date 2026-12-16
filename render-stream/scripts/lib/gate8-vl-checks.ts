// Gate 8 g8vl checks (VS4: render-stream/24 viewport surfaces served LIVE to a production browser
// client, and its `viewports` option). run-gate8.sh --legs g8vl writes:
//
//   reference/capture   a rendered /24 file-sink capture of the born fixture: its own Godot shots
//                       (shots/step-<k>.png) and steps.jsonl, the same capture g8vp's born-rendered is
//   on/host             a headless live host at /24 (GRC_STREAM_VERSION=24, res://born.tscn)
//   on/receiver         the production client at /24 (render-stream.24 offered alone),
//                       with viewports on. Writes final.png and client-check.json.
//   client-off/{host,receiver}  the same with `viewports: false`
//   sabotage-viewports-on     the client-off control with viewports enabled
//   late/{host,receiver}  (VS5) a headless live host loaded into standby (GRC_ADOPT=arm) and armed
//                       through RenderStreamCapture.arm() at frame K: its viewports and proxies are
//                       adopted, not created
//   rendered/, late-rendered/  (VS5) the born and late hosts on the private gamescope (proxies
//                       bound by render-target RID), each with the same browser receiver
//
// Checks:
//   vp-live        the on leg's host and receiver exited 0, the receiver spoke render-stream/24 to the
//                  end record with every surface built (surfacesRendered > 0, surfacesSkipped 0),
//                  its final shot equals the rendered Godot reference's last step shot within
//                  fixtures/viewport-scene/expected.json's reference regions. The scene is static
//                  after its last step. The host's stream.gate8.viewports and adopt_stats match the
//                  file leg of the same arm and host (expected.json account: born)
//   vp-live-late, vp-live-rendered, vp-live-late-rendered  (VS5) the same for the late, rendered and
//                  late-rendered legs, each host judged against its file twin's account (late,
//                  born-rendered, late-rendered): the late hosts adopted the scene's viewports, and
//                  their shots take expected.json's reference.late classes (the popup region:
//                  subwindow residue)
//   vp-client-off  the client-off leg's receiver, built with viewports off, applied the whole stream
//                  and built no surface pass (surfacesRendered 0, surfacesAllocated 0,
//                  surfacesSkipped > 0): the final shot differs from the on leg's in the regions
//                  surfaces feed (client_off.differs) and equals it elsewhere (client_off.same)
//
// The pure helpers are exported so scripts/test/self-test-gate8-vl.ts drives them on synthetic
// evidence.

import { join } from "node:path";
import type {
  RenderStreamStats,
  RenderStreamStatus,
} from "../../../packages/render-stream-client/src/loop";

import { decodePngRgba } from "./gate-minus1-checks";
import {
  check,
  type G8aCheck,
  jsonl,
  readJson,
  readText,
} from "./gate8-adopt-checks";
import {
  accountProblems,
  referenceFor,
  regionDiff,
  type VpExpected,
  type VpReference,
  type VpResult,
} from "./gate8-vp-checks";

/** The live legs judged as vp-live is (a default client, viewports on): each leg's check id, the
 * expected.json account its host must report (the file leg of the same arm and host), and how it
 * differs from `on`. */
export const VL_LIVE_LEGS = [
  {
    leg: "on",
    id: "vp-live",
    account: "born",
    what: "a headless host armed at birth",
  },
  {
    leg: "late",
    id: "vp-live-late",
    account: "late",
    what: "a headless host in standby armed through RenderStreamCapture.arm() at frame K (GRC_ADOPT=arm: the scene's viewports and their proxies adopted)",
  },
  {
    leg: "rendered",
    id: "vp-live-rendered",
    account: "born-rendered",
    what: "a host armed at birth on the private gamescope (proxies bound by render-target RID)",
  },
  {
    leg: "late-rendered",
    id: "vp-live-late-rendered",
    account: "late-rendered",
    what: "a host in standby armed through the API at frame K on the private gamescope (adopted viewports, RID proxies)",
  },
] as const;

/** expected.json's `client_off`: the reference regions a `viewports: false` client must leave
 * empty (their pixels differ from the on leg's) and those it must not touch. */
export interface VlClientOff {
  doc: string;
  differs: string[];
  same: string[];
  /** pixels over the reference channel allowance a `differs` region needs to count as different */
  min_differing_px: number;
}

export type VlExpected = VpExpected & { client_off?: VlClientOff };

export interface VlSurfaces {
  viewports?: boolean;
  surfacesRendered?: number;
  surfacesSkipped?: number;
  surfacesUnchanged?: number;
  surfacesAllocated?: number;
  surfacePixels?: number;
}

/** Fields read from the production client's live check report. */
export interface VlClientReport {
  schema?: string;
  origin?: string;
  provenance?: { ok?: boolean };
  page_harness_inputs?: string[];
  subprotocol?: string;
  socket_errors?: string[];
  statuses?: RenderStreamStatus[];
  ended?: boolean;
  first_frame?: boolean;
  viewports?: "on" | "off";
  stats?: VlSurfaces & Pick<RenderStreamStats, "resources">;
}

const num = (v: number | undefined) => (typeof v === "number" ? v : 0);

/** The problems with a live leg's run facts: exits, the protocol spoken, the end record. */
export function runProblems(
  leg: string,
  hostExit: string | undefined,
  recvExit: string | undefined,
  client: VlClientReport | null | undefined,
): string[] {
  const problems: string[] = [];
  if (hostExit !== "0")
    problems.push(`${leg}/host: exit ${hostExit ?? "missing"}`);
  if (recvExit !== "0")
    problems.push(`${leg}/receiver: exit ${recvExit ?? "missing"}`);
  if (client?.schema !== "render-stream-client-check/1") {
    problems.push(`${leg}/receiver: no production client report`);
    return problems;
  }
  if (client.subprotocol !== "render-stream.24")
    problems.push(
      `${leg}/receiver: spoke ${client.subprotocol ?? "nothing"}, expected render-stream.24`,
    );
  if (client.first_frame !== true)
    problems.push(`${leg}/receiver: no first frame rendered`);
  if (client.ended !== true)
    problems.push(`${leg}/receiver: no end record seen`);
  return problems;
}

/** vp-live's surface-counter problems. */
export function liveSurfaceProblems(s: VlSurfaces | undefined): string[] {
  if (!s) return ["client-check.json has no surface stats"];
  const problems: string[] = [];
  if (s.viewports !== true)
    problems.push(`viewports ${s.viewports}, expected on`);
  if (num(s.surfacesRendered) === 0)
    problems.push("no surface pass was rendered (surfacesRendered 0)");
  if (num(s.surfacesSkipped) !== 0)
    problems.push(`surfacesSkipped ${s.surfacesSkipped} with viewports on`);
  if (num(s.surfacesAllocated) === 0)
    problems.push("no surface target was allocated (surfacesAllocated 0)");
  return problems;
}

/** vp-client-off's surface-counter problems. */
export function offSurfaceProblems(s: VlSurfaces | undefined): string[] {
  if (!s) return ["client-check.json has no surface stats"];
  const problems: string[] = [];
  if (s.viewports !== false)
    problems.push(`viewports ${s.viewports}, expected off`);
  if (num(s.surfacesSkipped) === 0)
    problems.push(
      "no surface was skipped (surfacesSkipped 0): the option did not reach the core",
    );
  if (num(s.surfacesRendered) !== 0)
    problems.push(`surfacesRendered ${s.surfacesRendered} with viewports off`);
  if (num(s.surfacesAllocated) !== 0)
    problems.push(
      `surfacesAllocated ${s.surfacesAllocated} with viewports off`,
    );
  return problems;
}

interface Pixels {
  data: Uint8Array;
  width: number;
  height: number;
}

/** The final shot against the reference's, per `ref` region: exact regions must hold no pixel over
 * the channel allowance. */
export function referenceShotProblems(
  leg: string,
  shot: Pixels,
  reference: Pixels,
  ref: VpReference,
): { problems: string[]; rows: ReturnType<typeof regionDiff> } {
  const problems: string[] = [];
  if (shot.width !== reference.width || shot.height !== reference.height)
    problems.push(
      `${leg}: final shot ${shot.width}x${shot.height} against the reference's ${reference.width}x${reference.height}`,
    );
  const rows = regionDiff(shot, reference, ref);
  for (const r of rows)
    if (r.class === "exact" && r.over > 0)
      problems.push(
        `${leg}: ${r.region}: ${r.over} px over ${ref.channel} (max ${r.max})`,
      );
  return { problems, rows };
}

/** The off leg's final shot against the on leg's: `differs` regions must differ (a surface that
 * was not drawn), `same` regions must not. */
export function clientOffShotProblems(
  off: Pixels,
  on: Pixels,
  ref: VpReference,
  spec: VlClientOff,
): { problems: string[]; rows: ReturnType<typeof regionDiff> } {
  const problems: string[] = [];
  if (off.width !== on.width || off.height !== on.height)
    problems.push(
      `client-off final shot ${off.width}x${off.height} against on's ${on.width}x${on.height}`,
    );
  const rows = regionDiff(off, on, ref);
  const byName = new Map(rows.map((r) => [r.region, r]));
  for (const name of [...spec.differs, ...spec.same])
    if (!byName.has(name))
      problems.push(`expected.json names no region ${name}`);
  for (const name of spec.differs) {
    const r = byName.get(name);
    if (r && r.over < spec.min_differing_px)
      problems.push(
        `${name}: only ${r.over} px differ from the on leg (at least ${spec.min_differing_px}): the surface was still drawn`,
      );
  }
  for (const name of spec.same) {
    const r = byName.get(name);
    if (r && r.over > 0)
      problems.push(
        `${name}: ${r.over} px differ from the on leg (max ${r.max}): the option changed content no surface feeds`,
      );
  }
  return { problems, rows };
}

async function leg(g: string, name: string) {
  const dir = join(g, name);
  const client = await readJson<VlClientReport>(
    join(dir, "receiver", "client-check.json"),
  );
  return {
    client,
    surfaces: client?.stats && {
      viewports: client.viewports === "on",
      surfacesRendered: client.stats.surfacesRendered,
      surfacesSkipped: client.stats.surfacesSkipped,
      surfacesUnchanged: client.stats.surfacesUnchanged,
      surfacesAllocated: client.stats.surfacesAllocated,
      surfacePixels: client.stats.surfacePixels,
    },
    hostExit: (await readText(join(dir, "host", "exit-code.txt")))?.trim(),
    recvExit: (await readText(join(dir, "receiver", "exit-code.txt")))?.trim(),
    shot: await decodePngRgba(join(dir, "receiver", "final.png")),
    hostResult: await readJson<VpResult>(
      join(dir, "host", "evidence", "result.json"),
    ),
  };
}

export async function runG8vl(
  out: string,
  ex: VlExpected,
): Promise<{ checks: G8aCheck[]; report: Record<string, unknown> }> {
  const g = join(out, "g8vl");
  const checks: G8aCheck[] = [];
  const report: Record<string, unknown> = {};
  const on = await leg(g, "on");
  const off = await leg(g, "client-off");
  const steps = jsonl<{ step: number }>(
    await readText(join(g, "reference", "capture", "steps.jsonl")),
  ).map((l) => l.step);
  const last = steps.length ? Math.max(...steps) : null;
  const ref =
    last === null
      ? undefined
      : await decodePngRgba(
          join(g, "reference", "capture", "shots", `step-${last}.png`),
        );

  // --- vp-live, and (VS5) vp-live-late, vp-live-rendered, vp-live-late-rendered ---------------
  for (const spec of VL_LIVE_LEGS) {
    const l = spec.leg === "on" ? on : await leg(g, spec.leg);
    let problems: string[] | null = null;
    let detail = "";
    if (l.client != null || l.hostExit !== undefined) {
      problems = runProblems(spec.leg, l.hostExit, l.recvExit, l.client);
      problems.push(...liveSurfaceProblems(l.surfaces));
      problems.push(
        ...accountProblems(
          l.hostResult ?? null,
          ex.account[spec.account],
          null,
          false,
        ).map((p) => `${spec.leg}/host: ${p}`),
      );
      if (!ex.reference) problems.push("expected.json has no reference block");
      else if (!l.shot) problems.push(`${spec.leg}/receiver/final.png missing`);
      else if (!ref)
        problems.push("reference/capture has no shot of its last step");
      else {
        // VS5: a late leg judges the popup region as reference.late says (subwindow residue)
        const legRef = referenceFor(spec.leg, ex.reference, last ?? 0);
        problems.push(...legRef.problems);
        const r = referenceShotProblems(spec.leg, l.shot, ref, legRef.ref);
        problems.push(...r.problems);
        report[`${spec.id.replaceAll("-", "_")}`] = r.rows;
      }
      report[spec.leg === "on" ? "on" : spec.leg] = l.surfaces ?? null;
      const vp = l.hostResult?.stream?.gate8?.viewports;
      detail = `final shot against reference step ${last}; host created ${vp?.created} adopted ${vp?.adopted} rid ${vp?.proxies_bound_rid}; surfaces ${JSON.stringify(l.surfaces ?? null)}`;
    }
    checks.push(
      check(
        spec.id,
        `a /24 host served live (GRC_STREAM_VERSION=24, render-stream.24 the only subprotocol the receiver offers) from ${spec.what} to the production browser client: the host's stream.gate8.viewports and adopt_stats match expected.json's ${spec.account} account, the receiver spoke render-stream/24 to the end record with every viewport surface built, and its final shot matches the rendered Godot host's own last-step shot in every exact reference region (within ${ex.reference?.channel ?? "?"} channel step(s))`,
        problems,
        detail,
      ),
    );
  }
  // --- vp-client-off ---------------------------------------------------------------------------
  {
    let problems: string[] | null = null;
    let detail = "";
    if (off.client != null || off.hostExit !== undefined) {
      problems = runProblems(
        "client-off",
        off.hostExit,
        off.recvExit,
        off.client,
      );
      problems.push(...offSurfaceProblems(off.surfaces));
      if (!ex.reference || !ex.client_off)
        problems.push("expected.json has no reference or client_off block");
      else if (!off.shot || !on.shot)
        problems.push("a final shot is missing (client-off or on)");
      else {
        const r = clientOffShotProblems(
          off.shot,
          on.shot,
          ex.reference,
          ex.client_off,
        );
        problems.push(...r.problems);
        report.vp_client_off = r.rows;
      }
      report.client_off = off.surfaces ?? null;
      detail = `surfaces ${JSON.stringify(off.surfaces ?? null)}`;
    }
    checks.push(
      check(
        "vp-client-off",
        "the same live stream to a receiver built with viewports off (`viewports: false`): the whole stream applies, no surface pass is built or allocated and the skipped ones are counted (surfacesSkipped), viewport textures draw transparent so the regions surfaces feed differ from the on leg's final shot, and everything else is the same",
        problems,
        detail,
      ),
    );
  }
  const sabotage = await leg(g, "sabotage-viewports-on");
  const problems = runProblems(
    "sabotage-viewports-on",
    sabotage.hostExit,
    sabotage.recvExit,
    sabotage.client,
  );
  if (
    !offSurfaceProblems(sabotage.surfaces).some((p) =>
      p.includes("no surface was skipped"),
    )
  )
    problems.push(
      "sabotage-viewports-on: the off check accepted the surface counters",
    );
  if (!sabotage.shot || !on.shot || !ex.reference || !ex.client_off) {
    problems.push("sabotage-viewports-on: missing shots or reference regions");
  } else {
    const result = clientOffShotProblems(
      sabotage.shot,
      on.shot,
      ex.reference,
      ex.client_off,
    );
    if (!result.problems.some((p) => p.includes("the surface was still drawn")))
      problems.push(
        "sabotage-viewports-on: the off check accepted the viewport pixels",
      );
    report.sabotage_viewports_on = result.rows;
  }
  checks.push(
    check(
      "vp-sabotage-viewports-on",
      "The client-off check rejects a client that renders the viewport surfaces",
      problems,
      "Surface counters and pixels both rejected by the client-off check",
    ),
  );
  for (const name of ["origin-refused", "sabotage-no-cors"]) {
    const l = await leg(g, name);
    const host = join(g, name, "host");
    const evidence = join(host, "evidence");
    const live = await readJson<{
      allowed_origins?: string[];
      listener_sabotage?: string;
    }>(join(evidence, "live.json"));
    const errors: string[] = [];
    const client = l.client;
    if (l.hostExit !== "0") errors.push(`host exit ${l.hostExit ?? "missing"}`);
    if (
      client?.schema !== "render-stream-client-check/1" ||
      client.provenance?.ok !== true ||
      client.page_harness_inputs?.length !== 0 ||
      !client.origin
    )
      errors.push("missing validated production client report");
    let detail: string;
    if (name === "origin-refused") {
      const summary = await readJson<{
        connections?: unknown[];
        resources?: { origin_rejected?: number };
      }>(join(evidence, "live-summary.json"));
      const rejections = summary?.resources?.origin_rejected ?? 0;
      const log = await readText(join(host, "stdout.log"));
      if (
        !client?.origin ||
        !live?.allowed_origins?.length ||
        live.allowed_origins.includes(client.origin) ||
        !log?.includes(`live: 403 origin ${client.origin} `) ||
        rejections < 1 ||
        summary?.connections?.length !== 0
      )
        errors.push(
          "host did not record a refused origin with zero connections",
        );
      if (
        l.recvExit !== "1" ||
        client?.subprotocol ||
        client?.first_frame !== false ||
        !client.socket_errors?.some((error) => /\b403\b/.test(error)) ||
        !client.statuses?.some(
          (s) => s.kind === "failed" && s.reason === "live-connect-failed",
        )
      )
        errors.push(
          "client did not fail its WebSocket handshake with HTTP 403",
        );
      detail = `${rejections} refused upgrade(s), ${summary?.connections?.length ?? "missing"} opened`;
    } else {
      const resources = jsonl<{
        op: string;
        method?: string;
        http_status?: number;
        hash?: string;
      }>(await readText(join(evidence, "resources.jsonl")));
      const blocked = new Set(
        client?.stats?.resources?.recent
          .filter(
            (r) =>
              r.seq === 1 &&
              r.status === null &&
              r.reason === "temporary" &&
              r.detail.includes("TypeError: Failed to fetch"),
          )
          .map((r) => r.hash),
      );
      const withheld = new Set(
        resources
          .filter(
            (r) =>
              r.op === "http-get" &&
              (r.method ?? "GET") === "GET" &&
              r.http_status === 200 &&
              r.hash &&
              blocked.has(r.hash),
          )
          .map((r) => r.hash),
      );
      if (
        !client?.origin ||
        !live?.allowed_origins?.includes(client.origin) ||
        live.listener_sabotage !== "no-cors" ||
        client.subprotocol !== "render-stream.24" ||
        on.client?.stats?.resources?.temporary !== 0 ||
        withheld.size === 0 ||
        l.recvExit !== "0" ||
        client.ended !== true
      )
        errors.push(
          "no matching resource GET served with HTTP 200 and blocked by Chromium for missing CORS headers",
        );
      detail = `${withheld.size} distinct payload(s) served with HTTP 200 and withheld by Chromium`;
    }
    checks.push(
      check(
        name,
        name === "origin-refused"
          ? "The host refuses a WebSocket upgrade from an origin outside its allowlist"
          : "The browser cannot read first-transaction resources served without CORS headers",
        errors,
        detail,
      ),
    );
  }
  return { checks, report };
}

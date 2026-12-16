// Gate 8's native receiver checks at render-stream/13 (W13d, protocol/render-stream-13.md "As built
// (W13d)"). gate8-w11-tool.ts native-plan selects the captures, sinks, sabotage and shot frames.
//
// g8w11 (<run>/g8w11/<leg>/receiver, frames in native-frames.json), on W13b's /13 captures:
//   native-w13-replays        every /13 leg and its /12 twin replays its whole recording (status ok,
//                             one applied transaction per recorded one), and no /13 leg failed
//                             predict-check (applied.json `w13.predict_failures` 0)
//   native-w13-dynamic-applied  at every applied /13 transaction the bodies the receiver draws its
//                             dynamic meshes from (applied.json `dynamic_sha256`) equal the
//                             TypeScript resolved state of the /13 recording (render-stream-2.ts
//                             un-predicts it): the ingest reads the reconstructed /12 record
//   native-w13-equals-v12     each /13 leg's shots equal its /12 twin's at the same frames, pixel for
//                             pixel: the /13 accept path draws what /12's does
//   native-w13-mesh-exact     gate5-mesh at /13 (mesh13: g5c's and g5e's meshes) equals the native
//                             /11 mesh leg (g8w11/mesh/receiver, which native-w11-equals-v10 ties to
//                             the /10 path gate 5 judges against Godot) pixel for pixel at every
//                             shared frame
//   native-w13-no-predict-reset-caught  the decoder sabotage no-predict-reset (a full un-predicted
//                             against the history) on mesh13's full sink fails predict-check
//
// g8pt (<run>/g8pt/<capture's directory>/receiver, frames in native-frames-particles.json), on W13b's
// headless captures (gate8-w11-tool.ts native-plan --set pt13):
//   native-pt-replays       pump13 (gate8-mm under the frame_pre_draw pump: multimesh buffers through
//                             mm_f32's prediction), shim13 (gate8-pt under the particles shim) and
//                             their /12 twins replay whole, no predict-check failure
//   native-pt13-equals-v12    each /13 leg's shots equal its /12 twin's at the same frames
//   pt-pump-native-reference            pump13 equals g8mm's unarmed reference exactly at each settle frame and
//                             the frame before, outside the known-gap cells (mm-reference's verdict)
//
// g8w11c (<run>/g8w11c/<leg>/coded), live, run_g8w11c_native13:
//   native13-predict-resync   under the host's predict-stale a coded receiver at /13 fails
//                             predict-check, resyncs (reason coding, a coding resync), holds the
//                             patches before the full, ends ok on the honest leg's last frame with
//                             the honest leg's drawn dynamic bodies there
//   native13-no-predict-reset-caught  the receiver sabotage no-predict-reset fails that check (the
//                             resync's full fails predict-check too, so the receiver never catches up)
//   native13-zr-resync        W13r: native13-predict-resync's check under the host's zr-overrun (a
//                             patch's first zero run one zero too long): the receiver fails zr-length
//
import { existsSync, readdirSync } from "node:fs";
import { readFile } from "node:fs/promises";
import { join } from "node:path";

import { decodePngRgba } from "./gate-minus1-checks";
import { check, type G8aCheck } from "./gate8-adopt-checks";
import { mmCellDiff, mmExactProblems } from "./gate8-mesh-evidence";
import { resolveRecording } from "./render-stream-2";

const W13_NO_RESET = "mesh/sabotage-no-predict-reset/receiver";

const PARTICLE_CAPTURE = {
  "headless-pump/receiver": "headless-pump/capture",
  "headless-shim/receiver": "headless-shim/capture",
};

interface Applied {
  status: string;
  failure: { seq: number | null; reason: string; detail: string } | null;
  transactions: { seq: number; frame: number; dynamic_sha256?: string }[];
  w13?: W13Evidence;
  live?: {
    coding?: { resyncs?: number };
    predict?: Partial<W13Evidence> & { resyncs?: number };
  };
}
/** Prediction counters reported by receiver.gd. */
interface W13Evidence {
  predict_failures: number;
  predict_dropped: number;
  no_predict_reset: number | boolean;
  history_units: number;
  predict_resyncs?: number;
}

async function readJson<T>(path: string): Promise<T | null> {
  try {
    return JSON.parse(await readFile(path, "utf8")) as T;
  } catch {
    return null;
  }
}

const notRun = (id: string, criterion: string, detail: string): G8aCheck => ({
  id,
  criterion,
  passed: true,
  status: "not-run",
  detail,
  gating: false,
});

/** Replay the complete headless recordings and check native prediction. */
async function replayParticleProblems(root: string): Promise<string[]> {
  const problems: string[] = [];
  for (const [leg, capture] of Object.entries(PARTICLE_CAPTURE)) {
    const a = await readJson<Applied>(join(root, leg, "applied.json"));
    const bytes = await readFile(join(root, capture, "recording.rs24")).catch(
      () => null,
    );
    if (!a || !bytes) {
      problems.push(`${leg}: ${a ? "no capture" : "no applied.json"}`);
      continue;
    }
    const rec = resolveRecording(bytes, 24);
    if (a.status !== "ok")
      problems.push(
        `${leg}: ${a.failure?.reason}: ${a.failure?.detail?.slice(0, 160)}`,
      );
    else if (a.transactions.length !== rec.transactions.length)
      problems.push(
        `${leg}: ${a.transactions.length} applied of ${rec.transactions.length}`,
      );
    if (!a.w13)
      problems.push(`${leg}: applied.json has no prediction evidence`);
    else if (a.w13.predict_failures > 0)
      problems.push(
        `${leg}: ${a.w13.predict_failures} predict-check failure(s)`,
      );
  }
  return problems;
}

/** A native full transaction must reset its prediction history. */
export async function runG8w13Native(g: string): Promise<G8aCheck[]> {
  const checks: G8aCheck[] = [];
  {
    const id = "native-w13-no-predict-reset-caught";
    const criterion =
      "W13d: the decoder sabotage no-predict-reset (a full un-predicted against H1 and H2) on gate5-mesh's /24 full sink fails predict-check";
    if (existsSync(join(g, W13_NO_RESET, "skipped-by-tier.txt"))) {
      checks.push(notRun(id, criterion, `skipped-by-tier: ${W13_NO_RESET}`));
    } else {
      const a = await readJson<Applied>(join(g, W13_NO_RESET, "applied.json"));
      const problems: string[] | null = a ? [] : null;
      if (a && problems) {
        if (a.status === "ok") problems.push("the sabotaged replay ended ok");
        else if (a.failure?.reason !== "predict-check")
          problems.push(
            `failed ${a.failure?.reason} (expected predict-check): ${a.failure?.detail?.slice(0, 120)}`,
          );
      }
      checks.push(
        check(
          id,
          criterion,
          problems,
          a ? `${a.failure?.reason} at seq ${a.failure?.seq}` : "",
        ),
      );
    }
  }
  return checks;
}

/** W13d: g8pt's native /13 legs (`out` is the gate 8 run). */
export async function runG8ptNative(
  out: string,
  mmPixels: {
    regions: Record<string, [number, number, number, number]>;
    known_gaps?: Record<string, { cells: string[] }>;
  } | null,
): Promise<G8aCheck[]> {
  const g = join(out, "g8pt");
  const ids = ["native-pt-replays", "pt-pump-native-reference"];
  if (
    !existsSync(join(g, "headless-pump", "capture")) &&
    !existsSync(join(g, "headless-shim", "capture"))
  )
    return ids.map((id) =>
      notRun(
        id,
        "W13d: the native receiver at render-stream/24 on g8pt's headless captures",
        "no headless capture in this run",
      ),
    );
  if (!existsSync(join(g, "native-plan-particles.tsv")))
    return ids.map((id) =>
      check(id, "W13d: the native g8pt headless legs ran", null),
    );
  const checks: G8aCheck[] = [];
  const frames =
    (await readJson<Record<string, Record<string, number>>>(
      join(g, "native-frames-particles.json"),
    )) ?? {};
  checks.push(
    check(
      ids[0],
      "The native receiver replays the complete /24 headless pump and particle shim recordings without prediction failures",
      await replayParticleProblems(g),
    ),
  );
  {
    const id = ids[1];
    const criterion =
      "The native replay of the headless pump capture matches the rendered MultiMesh reference at each settle frame and the frame before, outside the known-gap cells";
    const steps = (
      await readFile(join(out, "g8mm", "capture", "steps.jsonl"), "utf8").catch(
        () => "",
      )
    )
      .split("\n")
      .filter((l) => l.trim())
      .map((l) => JSON.parse(l) as { step: number; settle_frame: number });
    if (steps.length === 0 || !mmPixels) {
      checks.push(notRun(id, criterion, "no g8mm reference in this run"));
    } else {
      const gaps = [
        ...new Set(
          Object.values(mmPixels.known_gaps ?? {}).flatMap((x) => x.cells),
        ),
      ];
      const problems: string[] = [];
      let pairs = 0;
      const leg = "headless-pump/receiver";
      for (const [frame, seq] of Object.entries(frames[leg] ?? {})) {
        const f = Number(frame);
        const st = steps.find(
          (s) => s.settle_frame === f || s.settle_frame - 1 === f,
        );
        if (!st) continue;
        const ref =
          st.settle_frame === f
            ? `step-${st.step}.png`
            : `step-${st.step}-prev.png`;
        const a = await decodePngRgba(join(g, leg, "shots", `seq-${seq}.png`));
        const b = await decodePngRgba(
          join(out, "g8mm", "reference", "shots", ref),
        );
        if (!a || !b) {
          problems.push(
            `frame ${f}: ${a ? `reference ${ref}` : "pump shot"} missing`,
          );
          continue;
        }
        const d = mmCellDiff(a, b, mmPixels.regions);
        if (!d) {
          problems.push(
            `frame ${f}: ${a.width}x${a.height} against the reference's ${b.width}x${b.height}`,
          );
          continue;
        }
        pairs++;
        for (const p of mmExactProblems(d, gaps))
          problems.push(`frame ${f} (${ref}): ${p}`);
      }
      if (pairs === 0)
        problems.push("no pump shot pairs with a reference shot");
      checks.push(
        check(
          id,
          criterion,
          problems,
          `${pairs} pairs${gaps.length > 0 ? `, known gaps ${gaps.join(", ")} not judged` : ""}`,
        ),
      );
    }
  }
  return checks;
}

/** The receiver directory of a g8w11c leg (every directory but `host`) and the host's stale seq. */
async function liveLeg(root: string, leg: string) {
  const dir = join(root, leg);
  if (!existsSync(dir)) return null;
  const name = readdirSync(dir, { withFileTypes: true }).find(
    (e) => e.isDirectory() && e.name !== "host",
  )?.name;
  if (!name) return null;
  const tap = join(dir, "host", "tap", "live-1.jsonl");
  const log = existsSync(tap)
    ? (await readFile(tap, "utf8")).trim().split("\n").filter(Boolean)
    : [];
  const sabotage = log
    .map(
      (line) =>
        JSON.parse(line) as { event?: string; kind?: string; seq?: number },
    )
    .find(
      (event) =>
        event.event === "sabotage" &&
        (event.kind === "predict-stale" || event.kind === "zr-overrun"),
    );
  const applied = await readJson<Applied>(join(dir, name, "applied.json"));
  /** frame -> the drawn dynamic bodies' digest, for every applied transaction that has one. */
  const byFrame = new Map<number, string>();
  let staleFrame: number | null = null;
  const staleSeq = sabotage?.seq ?? null;
  for (const t of applied?.transactions ?? []) {
    if (t.dynamic_sha256 !== undefined) byFrame.set(t.frame, t.dynamic_sha256);
    if (staleSeq !== null && t.seq < staleSeq) staleFrame = t.frame;
  }
  return {
    applied,
    staleSeq,
    /** The last frame applied before the stale transaction. */
    staleFrame,
    lastFrame: applied?.transactions.at(-1)?.frame ?? null,
    byFrame,
  };
}

/** W13d: g8w11c's native13 resync legs (`root` is <run>/g8w11c). */
export async function runG8w11cNative13(root: string): Promise<G8aCheck[]> {
  const ids = [
    "native13-predict-resync",
    "native13-no-predict-reset-caught",
    "native13-zr-resync",
  ];
  if (!existsSync(join(root, "native13-honest")))
    return ids.map((id) =>
      notRun(
        id,
        "W13d: the native receiver's /13 resync legs (g8w11c)",
        "no native13 leg in this run",
      ),
    );
  const checks: G8aCheck[] = [];
  const honest = await liveLeg(root, "native13-honest");
  // W13r: the host's zr-overrun (a patch's first zero run one zero too long) is judged as
  // predict-stale is: the receiver fails zr-length and resyncs the same way.
  for (const [id, leg, what] of [
    [
      ids[0],
      "native13-predict-stale",
      "W13d: under the host's predict-stale a coded receiver at /13 fails predict-check",
    ],
    [
      ids[2],
      "native13-zr-overrun",
      "W13r: under the host's zr-overrun a coded receiver at /13 fails zr-length",
    ],
  ] as const) {
    const criterion = `${what}, requests a coding resync, holds patches before the full, finishes within two frames of the honest leg, and draws the same dynamic bodies on every shared frame after the corrupt transaction.`;
    if (!existsSync(join(root, leg))) {
      checks.push(notRun(id, criterion, `no ${leg} leg in this run`));
      continue;
    }
    const v = await liveLeg(root, leg);
    const problems: string[] | null = v && honest ? [] : null;
    let detail = "";
    if (v && honest && problems) {
      const a = v.applied;
      if (honest.applied?.status !== "ok")
        problems.push(
          `honest leg status ${honest.applied?.status}: ${honest.applied?.failure?.detail?.slice(0, 120)}`,
        );
      if ((honest.applied?.live?.predict?.resyncs ?? 0) !== 0)
        problems.push("the honest leg resynced on predict-check");
      if (a?.status !== "ok")
        problems.push(
          `status ${a?.status}: ${a?.failure?.reason} ${a?.failure?.detail?.slice(0, 120)}`,
        );
      if (v.staleSeq === null)
        problems.push("the host tap logged no corrupt patch sequence");
      const p = a?.live?.predict;
      if ((p?.resyncs ?? 0) < 1) problems.push("no predict-check resync");
      if ((a?.live?.coding?.resyncs ?? 0) < (p?.resyncs ?? 0))
        problems.push("a predict-check resync was not a coding resync");
      if (
        v.lastFrame === null ||
        honest.lastFrame === null ||
        v.lastFrame < honest.lastFrame - 2
      )
        problems.push(
          `last applied frame ${v.lastFrame}, honest ${honest.lastFrame}: the receiver did not catch up`,
        );
      let shared = 0;
      const differ: number[] = [];
      for (const [frame, digest] of v.byFrame) {
        if (v.staleFrame === null || frame <= v.staleFrame) continue;
        const h = honest.byFrame.get(frame);
        if (h === undefined) continue;
        shared++;
        if (h !== digest) differ.push(frame);
      }
      if (shared === 0)
        problems.push(
          "no frame after the stale transaction applied by both legs",
        );
      if (differ.length > 0)
        problems.push(
          `the drawn dynamic bodies differ from the honest leg's at ${differ.length} frame(s), first ${differ[0]}`,
        );
      detail = `stale seq ${v.staleSeq}, predict resyncs ${p?.resyncs}, held ${p?.predict_dropped}, last frame ${v.lastFrame} (honest ${honest.lastFrame}), ${shared} shared frames after the stale one with equal bodies ${shared - differ.length}`;
    }
    checks.push(check(id, criterion, problems, detail));
  }
  {
    const id = ids[1];
    const criterion =
      "W13d: the receiver sabotage no-predict-reset (the resync's full un-predicted against the stale history) fails native13-predict-resync: the receiver never reaches the honest leg's last state";
    const leg = "native13-sabotage-no-predict-reset";
    if (existsSync(join(root, leg, "host", "skipped-by-tier.txt"))) {
      checks.push(notRun(id, criterion, `skipped-by-tier: ${leg}`));
    } else {
      const v = await liveLeg(root, leg);
      const problems: string[] | null = v && honest ? [] : null;
      let detail = "";
      if (v && honest && problems) {
        const caughtUp =
          v.applied?.status === "ok" &&
          v.lastFrame !== null &&
          honest.lastFrame !== null &&
          v.lastFrame >= honest.lastFrame - 2;
        if (caughtUp)
          problems.push(
            "the sabotaged receiver caught up with the honest leg: the resync check would pass",
          );
        const p = v.applied?.live?.predict;
        detail = `predict failures ${p?.predict_failures}, resyncs ${p?.resyncs}, last frame ${v.lastFrame} (honest ${honest.lastFrame}), status ${v.applied?.status}`;
      }
      checks.push(check(id, criterion, problems, detail));
    }
  }
  return checks;
}

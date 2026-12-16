// Judge native receiver credit-window and late-poll runs from their saved evidence.

import { existsSync, readFileSync } from "node:fs";
import { writeFile } from "node:fs/promises";
import { basename, join } from "node:path";

import {
  connectionOf,
  connRatesOf,
  creditCapacity,
  evaluateHostUnperturbed,
  evaluatePendingBounded,
  evaluateQueueBounded,
  evaluateRateAchieved,
  finalLatestState,
  G6C_DIR,
  G6C_LEGS,
  type G6cLeg,
  type G6cLegEvidence,
  type G6cMeasure,
  legClass,
  loadG6cLeg,
  measureLeg,
  quantile,
} from "./gate6c-checks";
import { type Gate7Check, mk, readJson } from "./gate7-adapters";
export type G7rKind = "native";
export const G7R_KINDS: readonly G7rKind[] = ["native"];
export const G7R_PHASE_RUNS = 5;
/** Q9 `phase-classified`: mean credit RTT in host frames. */
export const G7R_GOOD_MAX_FRAMES = 1.1;
export const G7R_BAD_MIN_FRAMES = 1.9;
/** G7q (Q9's window-2 prediction): at credit window 2 every phase run publishes at least
 * 0.95 x 60 per second, whatever the clock phase. */
export const G7Q_WINDOW2_MIN_PUBLISHED = 0.95 * 60;
/** G7q: at credit window 2 the host keeps sending past a full window
 * (GRC_SABOTAGE=window-overrun, a listener sabotage) through G6c's constrained link; it must fail
 * exactly these, as G6c's ignore-credit sabotage does at window 1. */
export const G7Q_OVERRUN_LEG = "sabotage-constrained-window-overrun";
export const G7Q_OVERRUN_FAILS: readonly string[] = [
  "pending-bounded",
  "queue-bounded",
];

// ---------------------------------------------------------------------------------------------
// Legs (lib/gate6c-legs.sh with receiver kinds; run-gate7.sh's G7R_LEGS_<kind>)
// ---------------------------------------------------------------------------------------------

export type G7rVariant = "phase" | "late-poll";

export interface G7rLeg extends G6cLeg {
  /** phase-60 runs: which variant, and the run number */
  phase?: { variant: G7rVariant; run: number };
}

const g6c = (leg: string): G6cLeg => {
  const def = G6C_LEGS.find((d) => d.leg === leg);
  if (!def) throw new Error(`gate7r: no g6c leg ${leg}`);
  return def;
};

function phaseLeg(variant: G7rVariant, run: number): G7rLeg {
  const name =
    variant === "phase" ? `phase-60-r${run}` : `phase-60-late-poll-r${run}`;
  return {
    ...g6c("rate-60"),
    leg: name,
    phase: { variant, run },
  };
}

/** Native rate legs in the same order as the runner. */
export function g7rLegs(_kind: G7rKind, creditWindow = 1): G7rLeg[] {
  const legs: G7rLeg[] = [g6c("rate-baseline")];
  for (let run = 1; run <= G7R_PHASE_RUNS; run++)
    legs.push(phaseLeg("phase", run));
  if (creditWindow >= 2) {
    legs.push({
      ...g6c("sabotage-constrained-ignore-credit"),
      leg: G7Q_OVERRUN_LEG,
    });
  } else {
    for (let run = 1; run <= G7R_PHASE_RUNS; run++)
      legs.push(phaseLeg("late-poll", run));
  }
  return legs;
}

export type PhaseClass = "good" | "bad" | "between";

/** Q9: good at a window mean credit RTT <= 1.1 host frames, bad at >= 1.9, else between. */
export function phaseClass(meanFrames: number): PhaseClass {
  if (meanFrames <= G7R_GOOD_MAX_FRAMES) return "good";
  if (meanFrames >= G7R_BAD_MIN_FRAMES) return "bad";
  return "between";
}

export interface PhaseRow {
  kind: G7rKind;
  /** G7q: the connection's granted credit window (1, or 2 under --credit-window 2) */
  credit_window?: number;
  /** native, native-late-poll, gsw */
  variant: string;
  leg: string;
  run: number;
  published: number | null;
  host_frame: number | null;
  credit_rtt_mean_frames: number | null;
  credit_rtt_mean_us: number | null;
  credit_capacity: number | null;
  /** G6c's hold: received_us to submitted_us (GSW: from onmessage) */
  hold_p50_us: number | null;
  hold_p95_us: number | null;
  /** GSW only: applying rAF timestamp to the submitted ack */
  phase_free_hold_p50_us: number | null;
  phase_free_hold_p95_us: number | null;
  receiver_frame: number | null;
  class: PhaseClass | null;
  /** the connection's whole-run median credit RTT in host frames (live-summary.json) and the
   * class it gives: robust to a tail of fetch-holding transactions, which moves the mean */
  credit_rtt_frames_median: number | null;
  class_median: PhaseClass | null;
  rate_achieved: boolean;
}

// ---------------------------------------------------------------------------------------------
// The fetch tail (why a rate below the host's frame rate can miss its target)
// ---------------------------------------------------------------------------------------------

interface FetchTx {
  received_us?: number | null;
  submitted_us?: number | null;
  resources?: { fetched?: number } | null;
}

export interface FetchTail {
  /** each payload GET's duration in the receiver (applied.json `fetches`), p50/p95 µs */
  fetch_p50_us: number | null;
  fetch_p95_us: number | null;
  fetches: number;
  /** transactions whose hold (received to submitted) exceeded two host frames, and how many of
   * those waited for a fetch */
  long_holds: number;
  long_holds_fetching: number;
}

/** The receiver's fetch tail: a transaction that needs a payload holds its credit for the GET. */
export function fetchTail(
  applied:
    | {
        transactions?: FetchTx[] | null;
        fetches?: { start_us?: number; end_us?: number }[] | null;
      }
    | undefined,
  hostFrameUs = 16_667,
): FetchTail {
  const d = (applied?.fetches ?? [])
    .filter(
      (f) => typeof f.start_us === "number" && typeof f.end_us === "number",
    )
    .map((f) => (f.end_us ?? 0) - (f.start_us ?? 0));
  const long = (applied?.transactions ?? []).filter(
    (t) =>
      typeof t.submitted_us === "number" &&
      typeof t.received_us === "number" &&
      t.submitted_us - t.received_us > 2 * hostFrameUs,
  );
  return {
    fetch_p50_us: quantile(d, 0.5),
    fetch_p95_us: quantile(d, 0.95),
    fetches: d.length,
    long_holds: long.length,
    long_holds_fetching: long.filter((t) => (t.resources?.fetched ?? 0) > 0)
      .length,
  };
}

/** A rate leg below its host's frame rate (target period P > 1 callback) that missed G6c's bound
 * only because of the receiver's fetch tail: at least 90 % of its long holds waited for a GET and
 * the median GET took more than the period minus one callback, so a fetching transaction's credit
 * returns after the next due tick. The verdict stays FAILING (D1: the receiver did not achieve the
 * rate); this names the measured cause. */
export function fetchTailCause(
  def: G6cLeg,
  tail: FetchTail,
  hostFrame: number | null,
): string | undefined {
  const target = def.target_fps;
  if (!target || !hostFrame || target >= hostFrame) return undefined;
  const periodUs = 1e6 / target - 1e6 / hostFrame;
  if (
    tail.long_holds > 0 &&
    tail.long_holds_fetching >= 0.9 * tail.long_holds &&
    (tail.fetch_p50_us ?? 0) > periodUs
  )
    return `the receiver's fetch tail: ${tail.long_holds_fetching} of ${tail.long_holds} holds over two host frames waited for a payload GET, and a GET took ${fmt((tail.fetch_p50_us ?? 0) / 1000, 1)} ms (p50), more than the ${fmt(periodUs / 1000, 1)} ms a ${fmt(1000 / target, 1)} ms publication period leaves after its own callback, so each such transaction's credit returns after the next due tick`;
  return undefined;
}

// ---------------------------------------------------------------------------------------------
// Pixels under Q7's band
// ---------------------------------------------------------------------------------------------

/** final-latest-state for a browser receiver: its final shot against the native reference, every
 * differing pixel `readback` or `delta1` (G7b's band); the frame must be at or after step 11. */
export interface G7rKindResult {
  group: "g7-r";
  kind: G7rKind;
  live: true;
  passed: boolean;
  run_dir: string;
  checks: Gate7Check[];
  phase: PhaseRow[];
  /** per leg: G6c's rate numbers for the result doc */
  rates: Record<string, Record<string, unknown>>;
}

interface ReceiverKindJson {
  kind?: string;
  /** G7q: present (2) only on a --credit-window 2 run */
  credit_window?: number;
}

const fmt = (v: number | null | undefined, d = 2): string =>
  v === null || v === undefined || !Number.isFinite(v) ? "?" : v.toFixed(d);

function variantName(kind: G7rKind, v: G7rVariant): string {
  return v === "phase" ? kind : `${kind}-late-poll`;
}

function readText(path: string): string {
  try {
    return readFileSync(path, "utf8");
  } catch {
    return "";
  }
}

/** The measure of a leg with receiver i's hold p95 replaced by its phase-free one (GSW). */
export async function checkG7rKind(
  out: string,
  kind: G7rKind,
): Promise<G7rKindResult> {
  const runDir = join(out, "gate6", `rates-${kind}`);
  const ratesDir = join(runDir, G6C_DIR);
  const checks: Gate7Check[] = [];
  const phase: PhaseRow[] = [];
  const rates: Record<string, Record<string, unknown>> = {};
  const at = (id: string) => `${id}@${kind}`;
  const legsRun = readText(join(ratesDir, "legs-run.txt"))
    .split("\n")
    .map((s) => s.trim())
    .filter(Boolean);
  const rk = await readJson<ReceiverKindJson>(
    join(ratesDir, "receiver-kind.json"),
  );
  // G7q: a --credit-window 2 run judges the window-2 leg list.
  const defs = g7rLegs(kind, rk?.credit_window ?? 1).filter((def) => {
    if (
      (def.leg === "gpu-heavy" || def.leg === "rate-uncapped") &&
      !legsRun.includes(def.leg) &&
      readText(join(ratesDir, def.leg, "skipped-opt-in.txt")).trim() ===
        "gpu stress: opt-in"
    ) {
      checks.push({
        id: at(`gpu-stress-${def.leg}`),
        criterion: `${def.leg}: gpu stress: opt-in`,
        passed: false,
        gating: false,
        detail: "SKIPPED (gpu stress: opt-in)",
      });
      return false;
    }
    return true;
  });
  const runProblems: string[] = [];
  if (!existsSync(ratesDir)) runProblems.push(`no ${ratesDir}`);
  if (rk?.kind !== kind)
    runProblems.push(`receiver-kind.json kind ${rk?.kind}, want ${kind}`);
  for (const d of defs)
    if (!legsRun.includes(d.leg)) runProblems.push(`leg ${d.leg} not run`);
  checks.push(
    mk(
      at("g7r-run"),
      "G7r: run-gate6.sh --legs g6c ran every leg of this receiver kind (lib/gate6c-legs.sh with receiver kinds)",
      runProblems,
      `${defs.length} legs in ${runDir}`,
    ),
  );

  const evs = new Map<string, G6cLegEvidence>();
  const ms = new Map<string, G6cMeasure>();
  for (const def of defs) {
    if (!legsRun.includes(def.leg)) continue;
    const ev = await loadG6cLeg(ratesDir, def);
    evs.set(def.leg, ev);
    ms.set(def.leg, measureLeg(ev));
  }
  const base = ms.get("rate-baseline");
  const latePoll: string[] = [];

  for (const def of defs) {
    const ev = evs.get(def.leg);
    const m = ms.get(def.leg);
    if (!ev || !m) continue;
    const L = def.leg;
    const own: [string, string, string[]][] = [];
    const cls = legClass(ev);
    checks.push(
      mk(
        at(`leg-class-${L}`),
        `${L}: ${def.expected_class}`,
        cls.cls === def.expected_class
          ? []
          : [`class ${cls.cls}: ${cls.reasons.join("; ")}`],
        cls.cls,
      ),
    );
    const c0 = connRatesOf(m, 0);
    const summary0 = ev.receivers[0]
      ? connectionOf(ev.receivers[0], ev.summary)
      : undefined;
    rates[L] = {
      requested: def.target_fps,
      host_frame: m.host_frame,
      published: ev.receivers.map(
        (_, i) => connRatesOf(m, i)?.published ?? null,
      ),
      applied: ev.receivers.map((_, i) => connRatesOf(m, i)?.applied ?? null),
      submitted: ev.receivers.map(
        (_, i) => connRatesOf(m, i)?.submitted ?? null,
      ),
      receiver_frame: m.receivers.map((r) => r.receiver_frame),
      credit_rtt_mean_frames: ev.receivers.map(
        (_, i) => connRatesOf(m, i)?.credit_rtt_mean_frames ?? null,
      ),
      credit_capacity: ev.receivers.map((_, i) =>
        creditCapacity(m, connRatesOf(m, i)),
      ),
      credit_rtt_us: ev.receivers.map(
        (r) => connectionOf(r, ev.summary)?.credit_rtt_us ?? null,
      ),
      hold_p50_us: m.receivers.map((r) => r.hold_p50_us),
      hold_p95_us: m.receivers.map((r) => r.hold_p95_us),
      ticks_credit_blocked: ev.receivers.map(
        (_, i) => connRatesOf(m, i)?.ticks_credit_blocked ?? null,
      ),
      host_frame_interval_p95_us: m.frame_interval_p95_us,
      window_s: m.window?.seconds ?? null,
      presented: "unavailable",
    };
    switch (def.kind) {
      case "baseline": {
        const p: string[] = m.window
          ? []
          : [`no measured window: ${m.window_problem}`];
        if (!m.frame_interval_p95_us || !m.callback_p50_us)
          p.push("perf.json lacks frame_interval_us or frame_callback_us");
        own.push([
          "baseline-recorded",
          "rate-baseline records host frame interval and callback time (the host-unperturbed reference)",
          p,
        ]);
        break;
      }
      case "rate": {
        const target = def.target_fps ?? 0;
        const problems = evaluateRateAchieved(m, target, {
          appliedChecks: true,
        });
        const tail = fetchTail(
          ev.receivers[0]?.applied as Parameters<typeof fetchTail>[0],
        );
        rates[L].fetch_tail = tail;
        const cause =
          problems.length > 0
            ? fetchTailCause(def, tail, m.host_frame)
            : undefined;
        if (cause) problems.push(`known: ${cause}`);
        own.push([
          "rate-achieved",
          `published in [0.95 x min(${target}, credit capacity), 1.02 x ${target}]; applied within 2 % of published; submitted = applied +- 1; receiver frame rate in [57, 61] (G6c as built)`,
          problems,
        ]);
        if (def.phase) {
          const frames = c0?.credit_rtt_mean_frames ?? null;
          const median =
            (
              summary0 as
                | { credit_rtt_frames?: { median?: number } }
                | undefined
            )?.credit_rtt_frames?.median ?? null;
          const row: PhaseRow = {
            kind,
            variant: variantName(kind, def.phase.variant),
            leg: L,
            run: def.phase.run,
            published: c0?.published ?? null,
            host_frame: m.host_frame,
            credit_rtt_mean_frames: frames,
            credit_rtt_mean_us: c0?.credit_rtt_mean_us ?? null,
            credit_capacity: creditCapacity(m, c0),
            hold_p50_us: m.receivers[0]?.hold_p50_us ?? null,
            hold_p95_us: m.receivers[0]?.hold_p95_us ?? null,
            phase_free_hold_p50_us: null,
            phase_free_hold_p95_us: null,
            receiver_frame: m.receivers[0]?.receiver_frame ?? null,
            class: frames === null ? null : phaseClass(frames),
            credit_rtt_frames_median: median,
            class_median: median === null ? null : phaseClass(median),
            rate_achieved: problems.length === 0,
          };
          row.credit_window = c0?.credit_window ?? 1;
          phase.push(row);
          if ((c0?.credit_window ?? 1) >= 2)
            own.push([
              "phase-window2-rate",
              `Q9's window-2 prediction (G7q): at credit window 2 the run publishes >= ${G7Q_WINDOW2_MIN_PUBLISHED}/s whatever the clock phase`,
              row.published === null
                ? ["no published rate inside the window"]
                : row.published >= G7Q_WINDOW2_MIN_PUBLISHED
                  ? []
                  : [
                      `published ${fmt(row.published)}/s < ${G7Q_WINDOW2_MIN_PUBLISHED} (mean credit RTT ${fmt(frames)} host frames)`,
                    ],
            ]);
          own.push([
            "phase-classified",
            `Q9: published/s, the window's mean credit RTT in host frames and the receiver hold p50/p95 reported; good at <= ${G7R_GOOD_MAX_FRAMES} frames, bad at >= ${G7R_BAD_MIN_FRAMES}, between named`,
            frames === null ? ["no credit round trip inside the window"] : [],
          ]);
        }
        break;
      }
      case "sabotage":
        // G7q's window-overrun (the only sabotage-kind leg here): G6c's constrained checks.
        rates[L].proxy = ev.proxy;
        own.push([
          "pending-bounded",
          "max_pending <= 1, max_in_flight <= w (the granted credit window, 1 below /7), queued bytes <= w transactions + control frames",
          evaluatePendingBounded(summary0),
        ]);
        own.push([
          "queue-bounded",
          "host max_queued_bytes <= w x largest message + 64 KiB (w the granted credit window)",
          evaluateQueueBounded(summary0),
        ]);
        own.push([
          "host-unperturbed",
          "host frame-interval p95 within 5 % and frame rate within 2 % of rate-baseline",
          evaluateHostUnperturbed(m, base),
        ]);
        break;
      default:
        break;
    }
    if (ev.receivers.length > 0) {
      const { problems, detail } = await finalLatestState(ev);
      rates[L].final_state = detail;
      own.push([
        "final-latest-state",
        "the final shot (after step 11's freeze) equals the reference's step 11 with the host's leftovers",
        [...problems, ...(problems.length > 0 ? detail : [])],
      ]);
    }

    for (const receiver of ev.receivers) {
      const applied = await readJson<{ live?: { late_poll?: boolean } }>(
        join(receiver.dir, "applied.json"),
      );
      const wantLate = def.phase?.variant === "late-poll";
      if ((applied?.live?.late_poll === true) !== wantLate)
        latePoll.push(
          `${L}/${basename(receiver.dir)}: applied.json live.late_poll ${applied?.live?.late_poll ?? "absent"}, want ${wantLate}`,
        );
    }

    if (L === G7Q_OVERRUN_LEG) {
      const failing = own
        .filter(([, , p]) => p.length > 0)
        .map(([id]) => id)
        .sort();
      const problems: string[] = [];
      if (cls.cls !== def.expected_class)
        problems.push(`class ${cls.cls}, expected ${def.expected_class}`);
      if (
        JSON.stringify(failing) !==
        JSON.stringify([...G7Q_OVERRUN_FAILS].sort())
      )
        problems.push(
          `failing ${failing.join(", ") || "nothing"}, expected exactly ${G7Q_OVERRUN_FAILS.join(", ")}`,
        );
      if (
        (summary0 as { credit_window?: number } | undefined)?.credit_window !==
        2
      )
        problems.push(
          "the sabotage connection was not granted credit window 2",
        );
      checks.push(
        mk(
          at(`sabotage-${L}`),
          `${L}: at credit window 2 the host keeps publishing past a full window (window-overrun) through the constrained link; must fail exactly ${G7Q_OVERRUN_FAILS.join(" and ")} (class ${def.expected_class})`,
          problems,
          `${cls.cls}; ${own.map(([id, , p]) => `${id} ${p.length > 0 ? `FAIL (${p.slice(0, 2).join("; ").slice(0, 300)})` : "pass"}`).join("; ")}`,
        ),
      );
      continue;
    }
    for (const [id, criterion, problems] of own)
      checks.push(
        mk(
          at(`${id}-${L}`),
          `${L}: ${criterion}`,
          problems,
          describeLeg(id, m, rates[L]),
        ),
      );
  }

  checks.push(
    mk(
      at("late-poll-active"),
      "Q4 Late poll: every phase-60-late-poll run's receiver ran with RS_RECEIVER_LATE_POLL=1 (applied.json live.late_poll), and no other receiver did",
      latePoll,
      `${defs.filter((d) => d.phase?.variant === "late-poll").length} late-poll runs`,
    ),
  );
  // The variants' phase summary (reported; Q9's prediction is never gated).
  for (const variant of [...new Set(phase.map((r) => r.variant))]) {
    const rows = phase.filter((r) => r.variant === variant);
    const n = (c: PhaseClass) => rows.filter((r) => r.class === c).length;
    const line = `${n("good")} good, ${n("bad")} bad, ${n("between")} between of ${rows.length}: ${rows.map((r) => `r${r.run} ${fmt(r.published, 1)}/s mean ${fmt(r.credit_rtt_mean_frames)}f ${r.class} (median ${fmt(r.credit_rtt_frames_median)}f ${r.class_median})`).join(", ")}`;
    checks.push(
      mk(
        at(`phase-summary-${variant}`),
        `Q9 phase-60 ${variant}: good/bad/between over ${rows.length} runs; window 1 holds 60/60 on every phase only when all are good (reported, not gating)`,
        n("good") === rows.length ? [] : [line],
        line,
        false,
      ),
    );
  }
  await writeFile(
    join(runDir, "g7r-summary.json"),
    `${JSON.stringify({ schema: "render-stream-g7r-summary/1", kind, phase, rates }, null, 2)}\n`,
  ).catch(() => {});
  return {
    group: "g7-r",
    kind,
    live: true,
    passed: checks.every((c) => c.passed || !c.gating),
    run_dir: runDir,
    checks,
    phase,
    rates,
  };
}

function describeLeg(
  id: string,
  m: G6cMeasure,
  row: Record<string, unknown>,
): string {
  const arr = (k: string) =>
    ((row[k] as (number | null)[] | undefined) ?? [])
      .map((v) => fmt(v))
      .join("/");
  const base = `host ${fmt(m.host_frame)}/s, published ${arr("published")}/s, receiver frame ${arr("receiver_frame")}/s, credit RTT mean ${arr("credit_rtt_mean_frames")} frames, hold p50 ${arr("hold_p50_us")} us p95 ${arr("hold_p95_us")} us over ${fmt(m.window?.seconds, 1)} s`;
  if (id === "final-latest-state")
    return ((row.final_state as string[] | undefined) ?? []).join("; ");
  if (id === "host-unperturbed")
    return `frame-interval p95 ${fmt(m.frame_interval_p95_us, 0)} us, host ${fmt(m.host_frame)}/s`;
  if (id === "rate-mismatch")
    return `${base}; ${arr("ticks_credit_blocked")} credit-blocked ticks`;
  return base;
}

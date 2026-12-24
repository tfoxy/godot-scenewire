// Self-test for gate 6 group g6l (lib/gate6l-checks.ts), driven from self-test-gate6.ts's main:
// every pure evaluator with a passing and a failing case, on synthetic values and the committed
// fixtures/gate6-scene/expected.json.
//
//  1. g6lWindows, liveStepAt and regionsAtFrame: twelve settle windows and forty disjoint motion
//     windows; the step in force and its regions at a live frame (moved at step 10).
//  2. evaluateMotionMonotonic: gaps of 1 and 2 pass; a gap of 3 passes only after the stalled
//     seq, across the reconnect, or when the receiver held the earlier transaction longer than a
//     frame (fetch, shot, frame); a gap of 3 behind a fast receiver and a frame going backwards fail.
//     G7q, credit window 2: the gap is the hold of the transaction whose slot the next send took
//     (w - 1 seqs back), and the stall's gap follows the in-window send after the stalled seq.
//  3. creditToSend: sends at the first callback after the credit pass; a late send and a send
//     before the credit fail. G7q, window 2 (the hello's grant): a send needs the credit of the
//     seq two back, one send per callback; a third in flight and a late send fail.
//  4. windowsWithoutCandidate: a window whose only transaction was shot for an earlier-listed
//     window is legitimately missed; a window with an unshot transaction is not, unless (G7q) that
//     transaction was folded into a later one (`coalesced_into`) and so never drawn alone.
//  5. evaluateFetchLatestOnly, evaluateReconnectFetches, evaluateWarmFetches and staleFreshRegions.
//  6. wireSends, compareAt (HU compared since G6b) and gate 5f's connTimelinesAtCallback as g6l uses it.

import type { LiveLogLine } from "../lib/gate1-live-checks";
import type { HookLine } from "../lib/gate2b-checks";
import {
  type ConnTimeline,
  type G2cHost,
  meshTableHashes,
  okMeshHashes,
  pinsReport,
} from "../lib/gate2c-checks";
import { connTimelinesAtCallback } from "../lib/gate5f-checks";
import type { Gate6Expected } from "../lib/gate6-expected";
import type { Frame6 } from "../lib/gate6a-checks";
import {
  type AppliedTx,
  compareAt,
  creditToSend,
  evaluateFetchLatestOnly,
  evaluateMotionMonotonic,
  evaluateReconnectFetches,
  evaluateWarmFetches,
  G6L_BUSY_GAP,
  G6L_BUSY_GAPS,
  G6L_FRAME_US,
  G6L_MOTION_LABEL,
  type G6lApplied,
  g6lWindows,
  liveStepAt,
  regionsAtFrame,
  staleFreshRegions,
  windowsWithoutCandidate,
  wireSends,
} from "../lib/gate6l-checks";
import type {
  ResolvedMesh,
  ResolvedMeshSurface,
  ResolvedTransaction,
} from "../lib/render-stream-2";

export interface SelfTestHooks {
  assert: (name: string, ok: boolean, detail?: string) => void;
  passes: (name: string, problems: string[]) => void;
  fails: (name: string, problems: string[], needle?: string) => void;
}

function frame(w: number, h: number, fill: number[]): Frame6 {
  const rgba = new Uint8Array(w * h * 4);
  for (let i = 0; i < w * h; i++) rgba.set(fill, i * 4);
  return { width: w, height: h, rgba };
}

function tx(
  frames: number[],
  opts: { stream?: number; slow?: number[]; fetched?: number[] } = {},
): AppliedTx[] {
  return frames.map((f, i) => ({
    stream: opts.stream ?? 1,
    seq: i + 1,
    frame: f,
    fetched: opts.fetched?.includes(i + 1) ? 1 : 0,
    receive_to_submit_us: opts.slow?.includes(i + 1)
      ? G6L_FRAME_US + 5000
      : 6000,
  }));
}

function frameLine(f: number, sent?: number, staleFrom?: number): LiveLogLine {
  return {
    frame: f,
    t_us: f * 16667,
    state: "streaming",
    sent:
      sent === undefined
        ? null
        : {
            seq: sent,
            encoding: "patch",
            bytes: 100,
            ...(staleFrom !== undefined ? { stale_from: staleFrom } : {}),
          },
  };
}
function ack(f: number, seq: number): LiveLogLine {
  return {
    frame: f,
    t_us: f * 16667 + 1,
    event: "ack",
    seq,
    stage: "submitted",
    credited: true,
  };
}

export function selfTestG6l(e: Gate6Expected, h: SelfTestHooks): void {
  const { assert, passes, fails } = h;

  // 1. Windows and the timeline.
  {
    const w = g6lWindows();
    const settle = w.filter((x) => x.step < G6L_MOTION_LABEL);
    const motion = w.filter((x) => x.step >= G6L_MOTION_LABEL);
    assert(
      "g6l windows: 12 settle (step k from 307 + 60k), 40 motion of 10 frames in 320..1060",
      settle.length === 12 &&
        settle.every((x) => x.from === 307 + 60 * x.step) &&
        settle[11].to === 1080 &&
        motion.length === 40 &&
        motion[0].from === 320 &&
        motion[39].to <= 1060 &&
        motion.every((x) => x.to - x.from === 9),
      JSON.stringify(w.slice(0, 3)),
    );
    assert(
      "g6l motion windows are pairwise disjoint and labels unique",
      motion.every((x, i) => i === 0 || x.from > motion[i - 1].to) &&
        new Set(w.map((x) => x.step)).size === w.length,
    );
    assert(
      "liveStepAt: 359 -> 0, 360 -> 1, 899 -> 9, 900 -> 10, 1080 -> 11",
      liveStepAt(359) === 0 &&
        liveStepAt(360) === 1 &&
        liveStepAt(899) === 9 &&
        liveStepAt(900) === 10 &&
        liveStepAt(1080) === 11,
    );
    const r9 = regionsAtFrame(e, 899);
    const r10 = regionsAtFrame(e, 900);
    assert(
      "regionsAtFrame: MS moves by (8, 4) at step 10's frame 900",
      r10.MS[0] === r9.MS[0] + 8 && r10.MS[1] === r9.MS[1] + 4,
      `${JSON.stringify(r9.MS)} -> ${JSON.stringify(r10.MS)}`,
    );
  }

  // 2. motion-monotonic.
  {
    const noShots = new Set<string>();
    passes(
      "motion: gaps of 1 and 2",
      evaluateMotionMonotonic(
        tx([320, 321, 323, 324, 326]),
        noShots,
        null,
        320,
        1080,
      ).problems,
    );
    fails(
      "motion: a gap of 3 behind a receiver faster than a frame",
      evaluateMotionMonotonic(tx([320, 321, 324]), noShots, null, 320, 1080)
        .problems,
      "gap 3",
    );
    const slowShot = evaluateMotionMonotonic(
      tx([320, 321, 324], { slow: [2] }),
      new Set(["1:2"]),
      null,
      320,
      1080,
    );
    passes("motion: a gap of 3 after a slow shot", slowShot.problems);
    assert(
      "motion: the slow shot is attributed receiver-shot",
      slowShot.attributed["receiver-shot"] === 1,
    );
    const slowFetch = evaluateMotionMonotonic(
      tx([320, 321, 325], { slow: [2], fetched: [2] }),
      noShots,
      null,
      320,
      1080,
    );
    assert(
      "motion: a gap of 4 after a slow fetch is attributed receiver-fetch",
      slowFetch.problems.length === 0 &&
        slowFetch.attributed["receiver-fetch"] === 1,
    );
    const stall = evaluateMotionMonotonic(
      tx([426, 427, 550]),
      noShots,
      2,
      320,
      1080,
    );
    assert(
      "motion: the stalled seq's 123-frame gap is attributed stall",
      stall.problems.length === 0 && stall.attributed.stall === 1,
    );
    const reconnect = evaluateMotionMonotonic(
      [...tx([606, 607]), ...tx([612, 614], { stream: 2 })],
      noShots,
      null,
      320,
      1080,
    );
    assert(
      "motion: connection 1 -> 2 is attributed reconnect",
      reconnect.problems.length === 0 && reconnect.attributed.reconnect === 1,
    );
    // G7mm: holds count in frames where the receiver recorded them.
    const framed = (
      frames: number[],
      pf: Array<[number, number] | null>,
      us: number,
      stream = 1,
    ): AppliedTx[] =>
      frames.map((f, i) => ({
        stream,
        seq: i + 1,
        frame: f,
        fetched: pf[i] ? 1 : 0,
        receive_to_submit_us: us,
        received_process_frame: pf[i]?.[0] ?? 500 + i,
        submitted_process_frame: pf[i]?.[1] ?? 500 + i,
      }));
    const deferred = evaluateMotionMonotonic(
      framed([320, 321, 324], [null, [501, 502], null], 15000),
      noShots,
      null,
      320,
      1080,
    );
    assert(
      "motion: a fetch deferred one frame (15 ms hold, under 16.667) passes by frames",
      deferred.problems.length === 0 &&
        deferred.attributed["receiver-fetch"] === 1 &&
        deferred.hold_basis.frames === 1,
      JSON.stringify(deferred),
    );
    fails(
      "motion: the same 15 ms hold without frame fields still fails (microsecond fallback)",
      evaluateMotionMonotonic(
        tx([320, 321, 324]).map((t, i) => ({
          ...t,
          receive_to_submit_us: i === 1 ? 15000 : 6000,
        })),
        noShots,
        null,
        320,
        1080,
      ).problems,
      "gap 3",
    );
    fails(
      "motion: a gap of 3 behind a transaction received and submitted in one frame, fast in us, fails",
      evaluateMotionMonotonic(
        framed([320, 321, 324], [null, [501, 501], null], 6000),
        noShots,
        null,
        320,
        1080,
      ).problems,
      "0 frames",
    );
    const slowFrame = evaluateMotionMonotonic(
      framed([320, 321, 324], [null, [501, 501], null], 20800),
      noShots,
      null,
      320,
      1080,
    );
    assert(
      "motion: one frame iteration longer than a frame in us (same process frame) is still excused",
      slowFrame.problems.length === 0 &&
        slowFrame.attributed["receiver-fetch"] === 1 &&
        slowFrame.hold_basis.us === 1,
    );
    // The busy-machine allowance: a few unexplained gaps, never many and never a long one.
    const withGaps = (gaps: number[], busyGaps = G6L_BUSY_GAPS) => {
      const frames = [320];
      for (const g of gaps) frames.push((frames.at(-1) ?? 0) + g);
      return evaluateMotionMonotonic(
        framed(
          frames,
          frames.map(() => null),
          6000,
        ),
        noShots,
        null,
        320,
        1080,
        1,
        busyGaps,
      );
    };
    const steady = (n: number) => Array<number>(n).fill(1);
    const busy = withGaps([...steady(40), 3, ...steady(40), 4, 1, 3, 2, 4]);
    assert(
      "motion: a few unexplained gaps pass and are reported",
      busy.problems.length === 0 && busy.attributed.unexplained === 4,
      JSON.stringify(busy),
    );
    fails(
      "motion: a fault at eight of the fixture's steps",
      withGaps(Array.from({ length: 8 }, () => [3, ...steady(57)]).flat())
        .problems,
      "gap 3",
    );
    fails(
      "motion: a fault every hundred frames",
      withGaps(Array.from({ length: 7 }, () => [4, ...steady(96)]).flat())
        .problems,
      "gap 4",
    );
    fails(
      "motion: one long slowdown",
      withGaps([1, 6, 6, 6, 6, 1]).problems,
      "gap 6",
    );
    passes(
      "motion: one unexplained gap of the allowed length",
      withGaps([1, G6L_BUSY_GAP, 1]).problems,
    );
    fails(
      "motion: one unexplained gap more than allowed",
      withGaps([1, ...Array(G6L_BUSY_GAPS + 1).fill(3)]).problems,
      "gap 3",
    );
    fails(
      "motion: a single gap longer than a busy machine makes",
      withGaps([1, G6L_BUSY_GAP + 1, 1]).problems,
      `gap ${G6L_BUSY_GAP + 1}`,
    );
    fails(
      "motion: a 60-frame wire stall",
      withGaps([1, 60, 1]).problems,
      "gap 60",
    );
    fails(
      "motion: a fault that repeats every tenth transaction",
      withGaps(Array.from({ length: 200 }, (_, i) => (i % 10 ? 1 : 3)))
        .problems,
      "gap 3",
    );
    const callbacks = (frames: number[]): LiveLogLine[] =>
      frames.map((frame) => ({
        frame,
        t_us: frame * 16667,
        state: "streaming",
        sent: null,
      }));
    passes(
      "credit-to-send: consecutive host callbacks",
      creditToSend(callbacks([400, 401, 402])).problems,
    );
    fails(
      "credit-to-send: a host that skips a frame number",
      creditToSend(callbacks([400, 401, 403])).problems,
      "401 is followed by 403",
    );
    const twoFrame = evaluateMotionMonotonic(
      framed([320, 321, 325], [null, [501, 503], null], 40000),
      noShots,
      null,
      320,
      1080,
    );
    assert(
      "motion: a real 2-frame fetch hold is excused (receiver-fetch) by frames",
      twoFrame.problems.length === 0 &&
        twoFrame.attributed["receiver-fetch"] === 1 &&
        twoFrame.hold_basis.frames === 1,
    );
    const reconnectFramed = evaluateMotionMonotonic(
      [
        ...framed([606, 607], [null, null], 2000),
        ...framed([612, 613, 616], [null, null, null], 2000, 2),
      ],
      noShots,
      null,
      320,
      1080,
    );
    fails(
      "motion: a reconnect's second stream is judged by frames too (fast 3-gap fails)",
      reconnectFramed.problems,
      "stream 2",
    );
    assert(
      "motion: the reconnect itself is still attributed",
      reconnectFramed.attributed.reconnect === 1,
    );
    fails(
      "motion: a frame going backwards",
      evaluateMotionMonotonic(tx([320, 322, 321]), noShots, null, 320, 1080)
        .problems,
      "after frame",
    );
    // G7q, window 2: seq 3 -> 4 has a gap of 3; seq 2 (the slot seq 4 took) was the slow one.
    const w2 = evaluateMotionMonotonic(
      tx([320, 321, 322, 325], { slow: [2] }),
      new Set(["1:2"]),
      null,
      320,
      1080,
      2,
    );
    assert(
      "motion (window 2): a gap after seq 3 is attributed to seq 2's shot",
      w2.problems.length === 0 && w2.attributed["receiver-shot"] === 1,
      JSON.stringify(w2),
    );
    fails(
      "motion (window 2): the same gap with seq 3 slow and seq 2 fast",
      evaluateMotionMonotonic(
        tx([320, 321, 322, 325], { slow: [3] }),
        noShots,
        null,
        320,
        1080,
        2,
      ).problems,
      "held seq 2",
    );
    const w2stall = evaluateMotionMonotonic(
      tx([426, 427, 428, 549]),
      noShots,
      2,
      320,
      1080,
      2,
    );
    assert(
      "motion (window 2): the gap after the stalled seq's in-window send is attributed stall",
      w2stall.problems.length === 0 && w2stall.attributed.stall === 1,
      JSON.stringify(w2stall),
    );
  }

  // 3. creditToSend.
  {
    const good = [
      frameLine(41, 1),
      ack(42, 1),
      frameLine(42, 2),
      ack(43, 2),
      frameLine(43, 3),
    ];
    const r = creditToSend(good);
    passes(
      "credit-to-send: each send at the first callback after the credit",
      r.problems,
    );
    assert(
      "credit-to-send: two sends at +0",
      r.delays["0"] === 2,
      JSON.stringify(r.delays),
    );
    fails(
      "credit-to-send: a send one callback after the credit",
      creditToSend([
        frameLine(41, 1),
        ack(42, 1),
        frameLine(42),
        frameLine(43, 2),
      ]).problems,
      "callbacks after",
    );
    fails(
      "credit-to-send: a send before the credit",
      creditToSend([frameLine(41, 1), frameLine(42, 2)]).problems,
      "before seq 1 was credited",
    );
    // G7q, window 2.
    const hello2: LiveLogLine = {
      frame: 40,
      t_us: 40 * 16667,
      event: "hello",
      credit_window_granted: 2,
    };
    const w2 = creditToSend([
      hello2,
      frameLine(41, 1),
      frameLine(42, 2),
      ack(43, 1),
      frameLine(43, 3),
      ack(44, 2),
      frameLine(44, 4),
    ]);
    passes(
      "credit-to-send (window 2): seq 2 at the next callback, then each at its slot's credit",
      w2.problems,
    );
    assert(
      "credit-to-send (window 2): three sends at +0",
      w2.delays["0"] === 3,
      JSON.stringify(w2.delays),
    );
    fails(
      "credit-to-send (window 2): a third in flight",
      creditToSend([
        hello2,
        frameLine(41, 1),
        frameLine(42, 2),
        frameLine(43, 3),
      ]).problems,
      "before seq 1 was credited",
    );
    fails(
      "credit-to-send (window 2): a slot free a callback before the send",
      creditToSend([
        hello2,
        frameLine(41, 1),
        frameLine(42, 2),
        ack(43, 1),
        frameLine(43),
        frameLine(44, 3),
      ]).problems,
      "callbacks after",
    );
  }

  // 4. windowsWithoutCandidate.
  {
    const windows = [
      { step: 4, from: 547, to: 599 },
      { step: 112, from: 542, to: 551 },
      { step: 113, from: 560, to: 569 },
    ];
    const t = tx([427, 550, 562]);
    const missed = windowsWithoutCandidate(
      t,
      new Map([
        ["1:2", 4],
        ["1:3", 113],
      ]),
      windows,
    );
    assert(
      "missed windows: 112's only transaction was shot for window 4",
      JSON.stringify(missed) === "[112]",
      JSON.stringify(missed),
    );
    const notMissed = windowsWithoutCandidate(
      tx([427, 550, 551, 562]),
      new Map([
        ["1:2", 4],
        ["1:4", 113],
      ]),
      windows,
    );
    assert(
      "missed windows: an unshot transaction in 112 makes it shootable",
      JSON.stringify(notMissed) === "[]",
      JSON.stringify(notMissed),
    );
    // G7q: the recovery (frame 549) folded into the next send (550), shot for window 4: one
    // apply, so window 112 has no candidate left.
    const folded = tx([427, 549, 550, 562]).map((t) =>
      t.seq === 2 ? { ...t, coalesced_into: 3 } : t,
    );
    const foldMissed = windowsWithoutCandidate(
      folded,
      new Map([
        ["1:3", 4],
        ["1:4", 113],
      ]),
      windows,
    );
    assert(
      "missed windows (window 2): a transaction folded into the window-4 shot is no candidate",
      JSON.stringify(foldMissed) === "[112]",
      JSON.stringify(foldMissed),
    );
    const unfolded = windowsWithoutCandidate(
      tx([427, 549, 550, 562]),
      new Map([
        ["1:2", 4],
        ["1:4", 113],
      ]),
      windows,
    );
    assert(
      "missed windows: unfolded, the recovery's successor is window 112's candidate",
      JSON.stringify(unfolded) === "[]",
      JSON.stringify(unfolded),
    );
  }

  // 5. Resources and the stale region set.
  {
    const versions: [number, string][] = [
      [1, "a0"],
      [450, "a17"],
      [480, "a1"],
      [480, "a18"],
      [510, "a19"],
      [540, "a20"],
      [570, "a21"],
    ];
    const rec = { seq: 181, frame: 550 };
    passes(
      "fetch-latest-only: only the version current at the recovery frame, for the recovery seq",
      evaluateFetchLatestOnly(
        versions,
        [{ seq: 181, hash: "a20", source: "http" }],
        427,
        550,
        rec,
      ).problems,
    );
    fails(
      "fetch-latest-only: two in-stall versions fetched",
      evaluateFetchLatestOnly(
        versions,
        [
          { seq: 181, hash: "a19", source: "http" },
          { seq: 181, hash: "a20", source: "http" },
        ],
        427,
        550,
        rec,
      ).problems,
      "expected exactly one",
    );
    fails(
      "fetch-latest-only: a stale version fetched",
      evaluateFetchLatestOnly(
        versions,
        [{ seq: 181, hash: "a18", source: "http" }],
        427,
        550,
        rec,
      ).problems,
      "not the one current",
    );
    fails(
      "fetch-latest-only: no version inside the stall",
      evaluateFetchLatestOnly([[1, "a0"]], [], 427, 550, rec).problems,
      "no TEXA version",
    );

    const lastApplied: ResolvedTransaction = {
      seq: 2,
      frame: 607,
      encoding: "full",
      state: {
        status: "ok",
        failures: [],
        unsupported: [],
        default_texture_filter: "nearest",
        default_texture_repeat: "disabled",
        canvases: [],
        items: [],
        textures: [
          {
            id: 1,
            origin: "created",
            kind: "image",
            status: "ok",
            reason: null,
            version: 1,
            hash: "h1",
            format: "RGBA8",
            width: 1,
            height: 1,
            mipmaps: false,
            payload_bytes: 4,
            canvas: null,
          },
        ],
      },
    };
    const applied = (
      over: Partial<
        NonNullable<NonNullable<G6lApplied["live"]>["reconnect"]>
      > = {},
      f2: string[] = ["h9"],
      hits2 = 0,
    ): G6lApplied => ({
      fetches: [
        ...["h1", "old", "released"].map((hash) => ({
          stream: 1,
          seq: 1,
          hash,
          source: "http",
          verified: true,
        })),
        ...f2.map((h) => ({
          stream: 2,
          seq: 3,
          hash: h,
          source: "http",
          verified: true,
        })),
      ],
      transactions: [
        { stream: 1, seq: 1, frame: 606, skipped: "coalesced" },
        { stream: 1, seq: 2, frame: 607, applied_us: 1 },
        {
          stream: 2,
          seq: 1,
          frame: 612,
          applied_us: 1,
          resources: { fetched: 0, cache_hits: hits2 },
        },
      ],
      live: {
        reconnect: {
          after_seq: 2,
          after_frame: 607,
          memory: "keep",
          memory_hashes: ["h0", "h1"],
          cache_hashes: ["h1", "old"],
          ...over,
        },
      },
    });
    passes(
      "reconnect fetches: released disk history is allowed",
      evaluateReconnectFetches(applied(), lastApplied).problems,
    );
    for (const first of [
      [],
      [{ stream: 1, seq: 3, frame: 608, applied_us: 2 }],
    ]) {
      fails(
        "reconnect fetches: missing or mismatched last applied transaction",
        evaluateReconnectFetches(
          {
            ...applied(),
            transactions: [...first, ...applied().transactions!.slice(2)],
          },
          lastApplied,
        ).problems,
        "last applied transaction",
      );
    }
    for (const seq of [undefined, 3]) {
      const mixed = applied();
      mixed.fetches!.push({
        stream: 1,
        seq,
        hash: "h2",
        source: "http",
        verified: true,
      });
      fails(
        "reconnect fetches: one valid live fetch cannot hide a missing or nonexistent sequence",
        evaluateReconnectFetches(mixed, {
          ...lastApplied,
          state: {
            ...lastApplied.state,
            textures: [
              ...lastApplied.state.textures,
              { ...lastApplied.state.textures[0], id: 2, hash: "h2" },
            ],
          },
        }).problems,
        "incomplete HTTP fetch evidence",
      );
    }
    fails(
      "reconnect fetches: a live payload survives only on disk",
      evaluateReconnectFetches(applied({ memory_hashes: ["h0"] }), lastApplied)
        .problems,
      "live payload missing from RAM",
    );
    fails(
      "reconnect fetches: no state from the first connection's tap",
      evaluateReconnectFetches(applied(), undefined).problems,
      "tap state missing",
    );
    fails(
      "reconnect fetches: a nearby tap state cannot replace the close sequence",
      evaluateReconnectFetches(applied(), { ...lastApplied, seq: 3 }).problems,
      "tap state missing",
    );
    for (const snapshot of [
      { memory_hashes: undefined },
      { cache_hashes: undefined },
    ]) {
      fails(
        "reconnect fetches: a cache snapshot is missing",
        evaluateReconnectFetches(applied(snapshot), lastApplied).problems,
        "snapshot missing",
      );
    }
    fails(
      "reconnect fetches: no fetch log",
      evaluateReconnectFetches(
        { ...applied(), fetches: undefined },
        lastApplied,
      ).problems,
      "fetch evidence missing",
    );
    fails(
      "reconnect fetches: no obtained live hashes",
      evaluateReconnectFetches({ ...applied(), fetches: [] }, lastApplied)
        .problems,
      "no obtained live payloads",
    );
    fails(
      "reconnect fetches: a released payload downloaded again",
      evaluateReconnectFetches(applied({}, ["released"]), lastApplied).problems,
      "fetched on both connections",
    );
    fails(
      "reconnect fetches: a new payload downloaded twice",
      evaluateReconnectFetches(applied({}, ["h9", "h9"]), lastApplied).problems,
      "fetched twice on connection 2",
    );
    for (const held of ["h0", "old"]) {
      fails(
        `reconnect fetches: held payload ${held} fetched again`,
        evaluateReconnectFetches(applied({}, [held]), lastApplied).problems,
        "held at the reconnect",
      );
    }
    fails(
      "reconnect fetches: cache-directory hits on connection 2",
      evaluateReconnectFetches(applied({}, [], 2), lastApplied).problems,
      "expected zero hits",
    );
    fails(
      "reconnect fetches: no cache-hit counters",
      evaluateReconnectFetches(
        { ...applied(), transactions: [{ stream: 2, applied_us: 1 }] },
        lastApplied,
      ).problems,
      "cache-hit evidence missing",
    );
    fails(
      "reconnect fetches: memory dropped",
      evaluateReconnectFetches(applied({ memory: "drop" }, []), lastApplied)
        .problems,
      "expected keep",
    );

    const cold = [
      { hash: "t1", source: "http" },
      { hash: "m1", source: "http" },
    ];
    passes(
      "warm fetches: only a payload absent from the cold cache",
      evaluateWarmFetches(
        cold,
        [{ hash: "m2", source: "http", kind: "mesh" }],
        new Set(["s"]),
      ).problems,
    );
    fails(
      "warm fetches: a cached payload fetched again",
      evaluateWarmFetches(
        cold,
        [{ hash: "m1", source: "http", kind: "mesh" }],
        new Set(),
      ).problems,
      "cached it",
    );
    fails(
      "warm fetches: a static payload fetched",
      evaluateWarmFetches(
        cold,
        [{ hash: "s", source: "http", kind: "texture" }],
        new Set(["s"]),
      ).problems,
      "static payload",
    );

    const set = staleFreshRegions(e.steps, [3, 4]);
    assert(
      "stale regions: MS, SM, AN plus steps 3 and 4's fresh regions (HU is not fresh there)",
      ["MS", "SM", "AN", "TR", "RT", "CM", "Marker", "PB"].every((r) =>
        set.includes(r),
      ) &&
        !set.includes("HU") &&
        !set.includes("HB"),
      set.join(","),
    );
  }

  // 6. The wire frame, frame comparison and connection timelines.
  {
    const sends = wireSends([frameLine(549, 180), frameLine(550, 181, 428)]);
    assert(
      "wireSends: a stale-coalesce send carries its snapshot's frame",
      sends.get(180)?.stale_from === null &&
        sends.get(181)?.stale_from === 428 &&
        sends.get(181)?.frame === 550,
    );
    const w = e.viewport[0];
    const hgt = e.viewport[1];
    const a = frame(w, hgt, [10, 20, 30, 255]);
    const b = frame(w, hgt, [10, 20, 30, 255]);
    const ms = regionsAtFrame(e, 400).MS;
    const hu = regionsAtFrame(e, 400).HU;
    b.rgba.set([0, 0, 0, 255], (hu[1] * w + hu[0]) * 4);
    const dh = compareAt(e, a, b, 400);
    assert(
      "compareAt: a difference inside HU is compared (render-stream/6, G6b)",
      dh.mismatched === 1 && JSON.stringify(dh.regions) === '["HU"]',
      JSON.stringify(dh),
    );
    b.rgba.set([10, 20, 30, 255], (hu[1] * w + hu[0]) * 4);
    b.rgba.set([0, 0, 0, 255], (ms[1] * w + ms[0]) * 4);
    const d = compareAt(e, a, b, 400);
    assert(
      "compareAt: one pixel of MS differs",
      d.mismatched === 1 && JSON.stringify(d.regions) === '["MS"]',
      JSON.stringify(d),
    );
    const host = (log: LiveLogLine[]) =>
      ({
        connections: [
          { n: 1, host: { log }, tap: { recording: { transactions: [] } } },
        ],
      }) as unknown as G2cHost;
    const after = connTimelinesAtCallback(
      host([frameLine(1080, 500), { frame: 1080, t_us: 1, event: "close" }]),
    );
    const before = connTimelinesAtCallback(
      host([{ frame: 607, t_us: 1, event: "close" }, frameLine(607)]),
    );
    assert(
      "connTimelinesAtCallback: a close logged after its frame's line counts from the next frame",
      after[0].closed === 1081 && before[0].closed === 607,
      `${after[0].closed} ${before[0].closed}`,
    );
    const hello = connTimelinesAtCallback(
      host([
        { frame: 612, t_us: 1, event: "open" },
        { frame: 612, t_us: 2, event: "hello" },
        frameLine(612),
      ]),
    );
    assert(
      "connTimelines: a connection is a viewer from its hello line's frame (SWO)",
      hello[0].hello === 612 && after[0].hello === undefined,
      `${hello[0].hello}`,
    );
  }

  // 7. SWO: pins-bounded and obsolete-retired across live-reconnect's viewerless frames. HC1
  // serves nothing between connection 1's close (frame 4) and connection 2's hello (frame 7); the
  // state changes every frame (hash "s<f>"), so the served set is stale there by design. The
  // replay compares viewer frames only; a pin missed or a hash never retired across the gap fails
  // at the first viewer frame, and a pin or retire with no viewer is reported.
  {
    const tx = (frame: number, ...hashes: string[]) =>
      ({ frame, hashes }) as unknown as ResolvedTransaction;
    const hashesOf = (t: ResolvedTransaction | undefined): Set<string> =>
      new Set((t as unknown as { hashes?: string[] } | undefined)?.hashes);
    const full = [1, 2, 3, 4, 5, 6, 7, 8].map((f) => tx(f, `s${f}`));
    const line = (frame: number, op: string, hash: string): HookLine =>
      ({ frame, op, hash, payload_bytes: 10 }) as unknown as HookLine;
    // Viewer frames 1-3 (sends at 1..3) and 7-8 (sends at 7, 8): pin the new hash, retire the old.
    const honest: HookLine[] = [line(1, "pin", "s1")];
    for (const f of [2, 3, 7, 8]) {
      honest.push(line(f, "pin", `s${f}`));
      // the frame-3 base is retired at 7 (the first viewer callback after the gap)
      honest.push(line(f, "retire", `s${f === 7 ? 3 : f - 1}`));
    }
    const conns: ConnTimeline[] = [
      {
        n: 1,
        sends: [1, 2, 3].map((f) => tx(f, `s${f}`)),
        closed: 4,
        hello: 1,
      },
      {
        n: 2,
        sends: [7, 8].map((f) => tx(f, `s${f}`)),
        closed: null,
        hello: 7,
      },
    ];
    const run = (lines: HookLine[], cs = conns) =>
      pinsReport(lines, full, cs, 1000, hashesOf);
    const ok = run(honest);
    assert(
      "pinsReport: the viewerless frames of a reconnect are not compared (SWO)",
      ok.missing.length === 0 &&
        ok.late.length === 0 &&
        ok.early.length === 0 &&
        ok.unviewed.length === 0 &&
        ok.frames_compared === 5 &&
        ok.unviewed_frames === 3,
      JSON.stringify(ok),
    );
    // Before SWO (every timeline a viewer throughout): frames 4-6 fail exactly as g6l did.
    const pre = run(
      honest,
      conns.map((c) => ({ ...c, hello: undefined })),
    );
    assert(
      "pinsReport: without hello frames the gap is compared (the pre-SWO failure, frames 4-6)",
      pre.missing.some((m) => m.startsWith("frame 4:")) &&
        pre.late.length > 0 &&
        pre.unviewed_frames === 0,
      JSON.stringify(pre),
    );
    const neverRetired = run(
      honest.filter((l) => !(l.op === "retire" && l.hash === "s3")),
    );
    assert(
      "pinsReport: a base never retired across the gap is still late at the next hello (SWO)",
      neverRetired.late.some((m) => m.startsWith("frame 7:")),
      JSON.stringify(neverRetired.late),
    );
    const notPinned = run(
      honest.filter((l) => !(l.op === "pin" && l.hash === "s7")),
    );
    assert(
      "pinsReport: a state not pinned at the next hello is still missing (SWO)",
      notPinned.missing.some((m) => m.startsWith("frame 7:")),
      JSON.stringify(notPinned.missing),
    );
    const pinnedUnviewed = run(
      [...honest, line(5, "pin", "s5")].sort((a, b) => a.frame - b.frame),
    );
    assert(
      "pinsReport: a pin with no viewer is reported (SWO)",
      pinnedUnviewed.unviewed.some((m) => m.startsWith("frame 5: pin")),
      JSON.stringify(pinnedUnviewed.unviewed),
    );
  }

  // 8. A viewer can hold dynamic mesh bodies alongside static store payloads.
  {
    const staticHash = "ab".repeat(32);
    const staticSurface: ResolvedMeshSurface = {
      hash: staticHash,
      body_sha256: null,
      payload_bytes: 64,
      primitive: "triangles",
      format: 0,
      vertex_count: 3,
      index_count: 0,
    };
    const staticMesh: ResolvedMesh = {
      id: 1,
      origin: "created",
      status: "ok",
      reason: null,
      version: 1,
      custom_aabb: [0, 0, 0, 0, 0, 0],
      surfaces: [staticSurface],
    };
    const dynamicMesh: ResolvedMesh = {
      ...staticMesh,
      id: 2,
      surfaces: [
        {
          ...staticSurface,
          // The frozen decoder types hash as string, including for runtime nulls.
          hash: null as unknown as string,
          body_sha256: "cd".repeat(32),
          payload_bytes: 36,
        },
      ],
    };
    const tx = (
      frame: number,
      meshes: ResolvedMesh[],
    ): ResolvedTransaction => ({
      seq: frame,
      frame,
      encoding: "full",
      state: {
        status: "ok",
        failures: [],
        unsupported: [],
        default_texture_filter: "nearest",
        default_texture_repeat: "disabled",
        canvases: [],
        items: [],
        textures: [],
        meshes,
      },
    });
    const base = tx(1, [staticMesh, dynamicMesh]);
    const full = [base, tx(2, [])];
    const conns: ConnTimeline[] = [
      { n: 1, sends: [base], closed: null, hello: 1 },
    ];
    const pin = {
      frame: 1,
      op: "pin",
      hash: staticHash,
      payload_bytes: staticSurface.payload_bytes,
    } as HookLine;
    const retained = pinsReport([pin], full, conns, 1000, okMeshHashes);
    assert(
      "pinsReport: only the static payload counts while the viewer holds both meshes",
      retained.frames_compared === 2 &&
        retained.retained_max === 1 &&
        retained.retained_bytes_max === staticSurface.payload_bytes &&
        retained.missing.length === 0 &&
        retained.late.length === 0,
      JSON.stringify(retained),
    );
    const missing = pinsReport(
      [pin, { ...pin, frame: 2, op: "retire" }],
      full,
      conns,
      1000,
      okMeshHashes,
    );
    assert(
      "pinsReport: a missing static payload still identifies the frame and hash",
      missing.missing.length === 1 &&
        missing.missing[0] ===
          `frame 2: ${staticHash.slice(0, 12)} must be servable`,
      JSON.stringify(missing.missing),
    );
    for (const hashesOf of [okMeshHashes, meshTableHashes]) {
      const hashes = hashesOf(base);
      assert(
        `${hashesOf.name}: only the static hash counts when a dynamic body is held`,
        hashes.size === 1 && hashes.has(staticHash),
        JSON.stringify([...hashes]),
      );
    }
    // Synthetic non-ok entry with a hash isolates the selectors' status rules.
    const unsupported = tx(1, [
      { ...staticMesh, status: "unsupported", reason: "mesh-format" },
    ]);
    assert(
      "meshTableHashes includes hashes on non-ok entries and okMeshHashes excludes them",
      meshTableHashes(unsupported).has(staticHash) &&
        okMeshHashes(unsupported).size === 0,
    );
  }
}

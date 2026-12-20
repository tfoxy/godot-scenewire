// Input echo in the protocol loop (render-stream.md "Input echo"): run controls, the ready
// record, tag minting and one sample per tag at its first draw. The matcher's own rules run in
// rs-core (and through the real wasm in input-echo-wasm.test.ts); this core scripts its answers.
import { describe, expect, it } from "vitest";
import type { CoreMessage, InputEchoAnswer } from "../src/core";
import type { InputPresentedCallback } from "../src/loop";
import { ENDPOINT, FakeCore, harness, msg, session, tx } from "./fakes";

const control = (run: number, streamId = "st") =>
  `{"type":"input_echo","stream_id":"${streamId}","run":${run}}`;

/** Answers like rs-core `input_echo::call` for the operations the loop makes. */
class EchoCore extends FakeCore {
  readonly echoCalls: Record<string, unknown>[] = [];
  run = 0;
  ready = false;
  owed: string | null = null;
  private lastSeq = 0;
  private streamId = "st";
  private taps: {
    seq: number;
    tap_us: number;
    send_us: number | null;
    txn: number;
  }[] = [];

  override receive(
    data: ArrayBuffer,
    sessionSeen: boolean,
    copyDecoded = false,
  ): CoreMessage {
    const m = super.receive(data, sessionSeen, copyDecoded);
    if (m.kind === "session") {
      this.streamId = m.meta.stream?.stream_id ?? "";
      this.ready = false;
      this.taps = [];
      this.lastSeq = 0;
      this.owed = this.run > 0 ? control(this.run, this.streamId) : null;
    }
    return m;
  }

  inputEcho(op: Record<string, unknown>): InputEchoAnswer {
    this.echoCalls.push(op);
    switch (op.op) {
      case "end":
        this.ready = false;
        this.owed = null;
        this.taps = [];
        return {};
      case "run": {
        const run = op.run as number;
        if (run === this.run) return { control: null };
        this.run = run;
        this.ready = false;
        this.taps = [];
        this.lastSeq = 0;
        this.owed = null;
        return { control: control(run) };
      }
      case "take_control": {
        const owed = this.owed;
        this.owed = null;
        return { control: owed };
      }
      case "state":
        return {
          ready: this.ready,
          pending: this.taps.filter((t) => t.txn > 0).length,
        };
      case "mint": {
        if (!this.ready) return { tag: null };
        const seq = ++this.lastSeq;
        this.taps.push({
          seq,
          tap_us: op.tap_us as number,
          send_us: op.send_us as number | null,
          txn: 0,
        });
        return { tag: { stream_id: this.streamId, run: this.run, seq } };
      }
      case "present": {
        const through = op.through as number;
        const due = this.taps.filter((t) => t.txn > 0 && t.txn <= through);
        this.taps = this.taps.filter((t) => !due.includes(t));
        return {
          samples: due.map((t) => ({
            run: this.run,
            seq: t.seq,
            tap_us: t.tap_us,
            send_us: t.send_us,
            present_us: op.present_us as number,
            basis: "estimate" as const,
          })),
        };
      }
    }
    return { error: `unexpected ${String(op.op)}` };
  }

  /** The host's ready record: the core's matcher takes it, the loop sees `input_echo`. */
  readyRecord(): ArrayBuffer {
    this.ready = true;
    return msg({ kind: "input_echo" });
  }

  /** An echo record naming `ids` for transaction `txn`. */
  echoRecord(txn: number, ids: number[]): ArrayBuffer {
    for (const t of this.taps)
      if (t.txn === 0 && ids.includes(t.seq)) t.txn = txn;
    return msg({ kind: "input_echo" });
  }
}

function streaming(inputEchoRun?: number, onSample?: () => void) {
  const core = new EchoCore();
  const presented: Parameters<InputPresentedCallback>[] = [];
  const ready: [string | null, number][] = [];
  const h = harness(
    2,
    {
      applyOn: "frame",
      inputEchoRun,
      onInputPresented: (...a) => {
        presented.push(a);
        onSample?.();
      },
      onInputEchoReady: (id, run) => ready.push([id, run]),
    },
    core,
    { ...ENDPOINT, protocol: 24 },
  );
  const controls = () =>
    h.transports.flatMap((t) =>
      t.texts.filter((s) => s.startsWith('{"type":"input_echo"')),
    );
  return { ...h, core, presented, ready, controls };
}

describe("input echo in the loop", () => {
  it.each([
    true,
    false,
    undefined,
  ])("requests the grant only for an opted-in endpoint (inputEcho %s)", (inputEcho) => {
    const h = harness(2, {}, new EchoCore(), {
      ...ENDPOINT,
      protocol: 24,
      ...(inputEcho === undefined ? {} : { inputEcho }),
    });
    h.loop.connect();
    h.last().on.open();
    const hello = JSON.parse(h.last().texts[0]);
    if (inputEcho) expect(hello.input_echo).toBe(true);
    else expect(hello).not.toHaveProperty("input_echo");
  });

  it("makes no echo call and sends nothing at run 0", () => {
    const h = streaming();
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session());
    h.last().on.message(h.core.readyRecord());
    expect(h.loop.nextTapEcho(10)).toBeNull();
    h.last().on.message(h.core.echoRecord(1, [1]));
    h.last().on.message(tx(1));
    h.clock.frame();
    h.last().on.message(tx(2));
    h.clock.frame();
    expect(h.core.calls.filter((c) => c.startsWith("draw"))).toHaveLength(2);
    expect(h.core.echoCalls).toEqual([]);
    expect(h.controls()).toEqual([]);
    expect(h.presented).toEqual([]);
    h.loop.setInputEcho(0);
    expect(h.core.echoCalls).toEqual([]);
  });

  it("stops tagging through reconnect backoff and waits for the new stream", () => {
    const h = streaming(1);
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session());
    h.last().on.message(h.core.readyRecord());
    expect(h.loop.nextTapEcho()).toEqual({ stream_id: "st", run: 1, seq: 1 });
    h.last().on.message(tx(1));
    h.clock.frame();
    h.last().on.close(1006, "gone");
    h.clock.frame();
    expect(h.statuses.at(-1)).toMatchObject({ kind: "reconnecting" });
    expect(h.loop.nextTapEcho()).toBeNull();
    expect(h.ready.at(-1)).toEqual([null, 1]);
    expect(h.core.ready).toBe(false);
    h.clock.advance(1000);
    h.last().on.open();
    h.last().on.message(session(2, "http", "new"));
    expect(h.controls()).toEqual([control(1), control(1, "new")]);
    expect(h.loop.nextTapEcho()).toBeNull();
    h.last().on.message(h.core.readyRecord());
    expect(h.ready.at(-1)).toEqual(["new", 1]);
    expect(h.loop.nextTapEcho()).toEqual({ stream_id: "new", run: 1, seq: 1 });
  });

  it.each([
    0, 6,
  ])("stops a batch when its first callback switches to run %i", (run) => {
    const h = streaming(5, () => h.loop.setInputEcho(run));
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session());
    h.last().on.message(h.core.readyRecord());
    h.loop.nextTapEcho(100);
    h.loop.nextTapEcho(101);
    h.last().on.message(h.core.echoRecord(1, [1, 2]));
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(h.presented.map(([, seq]) => seq)).toEqual([1]);
  });

  it("sends a run set before the session only after it", () => {
    const h = streaming();
    h.loop.setInputEcho(3);
    h.loop.connect();
    h.last().on.open();
    expect(h.controls()).toEqual([]);
    h.last().on.message(session());
    expect(h.controls()).toEqual([control(3)]);
    // The hello went first.
    expect(JSON.parse(h.last().texts[0] as string).type).toBe("hello");
    expect(h.ready).toEqual([
      [null, 3],
      [null, 3],
    ]);
  });

  it("tags taps after the ready record and reports each at its first draw", () => {
    const h = streaming();
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session());
    h.loop.setInputEcho(1);
    expect(h.controls()).toEqual([control(1)]);
    expect(h.loop.nextTapEcho(100)).toBeNull();
    h.last().on.message(h.core.readyRecord());
    expect(h.ready).toEqual([
      [null, 1],
      ["st", 1],
    ]);
    expect(h.loop.nextTapEcho(100.5, 101)).toEqual({
      stream_id: "st",
      run: 1,
      seq: 1,
    });
    expect(h.core.echoCalls.at(-1)).toEqual({
      op: "mint",
      tap_us: 100500,
      send_us: 101000,
    });
    h.last().on.message(h.core.echoRecord(1, [1]));
    h.last().on.message(tx(1));
    h.clock.frame();
    const drawnAt = h.clock.t;
    expect(h.presented).toEqual([
      [1, 1, 100500, drawnAt * 1000, "estimate", 101000],
    ]);
    const presents = () =>
      h.core.echoCalls.filter((op) => op.op === "present").length;
    expect(presents()).toBe(1);
    // Nothing waits any more: later draws make no echo call.
    const calls = h.core.echoCalls.length;
    h.last().on.message(tx(2));
    h.clock.frame();
    expect(h.core.echoCalls.length).toBe(calls);
    // Closing sends run 0 once and stops tagging.
    h.loop.setInputEcho(0);
    h.loop.setInputEcho(0);
    expect(h.controls()).toEqual([control(1), control(0)]);
    expect(h.loop.nextTapEcho(200)).toBeNull();
    expect(h.ready.at(-1)).toEqual([null, 0]);
  });

  it("waits for the draw of the transaction that carries the tag", () => {
    const h = streaming();
    h.loop.connect();
    h.last().on.open();
    h.last().on.message(session());
    h.loop.setInputEcho(2);
    h.last().on.message(h.core.readyRecord());
    h.loop.nextTapEcho(5);
    h.loop.nextTapEcho(6);
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(h.presented).toEqual([]);
    // Folded: both tags ride on transactions applied before one draw.
    h.last().on.message(h.core.echoRecord(2, [1]));
    h.last().on.message(tx(2));
    h.last().on.message(h.core.echoRecord(3, [2]));
    h.last().on.message(tx(3));
    h.clock.frame();
    expect(h.presented.map((p) => p[1])).toEqual([1, 2]);
    expect(new Set(h.presented.map((p) => p[3])).size).toBe(1);
  });
});

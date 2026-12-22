import { expect, it } from "vitest";
import type { CoreMessage } from "../src/core";
import { ENDPOINT, FakeCore, flush, harness, session, tx } from "./fakes";

const HASH = "a".repeat(64);

/** Provides from the stage as the real core does: once per staged body, in the needed order. */
class StageCore extends FakeCore {
  private due: string[] = [];
  override receive(data: ArrayBuffer, sessionSeen: boolean): CoreMessage {
    const m = super.receive(data, sessionSeen);
    if (m.kind === "transaction") this.due = m.needed.map((n) => n.hash);
    return m;
  }
  override deferPayload(hash: string): string | null {
    this.due.shift();
    return super.deferPayload(hash);
  }
  override provideStaged(): string | null {
    super.provideStaged();
    return this.staged.delete(this.due.shift() ?? "")
      ? null
      : "resource-unverified";
  }
}

it.each([
  true,
  false,
])("keeps a staged body with its unread result (directAstc %s)", async (directAstc) => {
  const h = harness(
    2,
    { applyOn: "message", resourceHoldMs: 0, directAstc },
    new StageCore(),
    { ...ENDPOINT, resourceBase: "http://127.0.0.1:1" },
  );
  h.loop.connect();
  const t = h.last();
  t.on.open();
  t.on.message(session(2));
  h.clock.frame(); // Between frames, transactions apply as they arrive.
  // Deferred while its GET runs. Both transactions that follow the body's arrival need it, as with a
  // store over its budget, before a frame reads the GET's result.
  t.on.message(tx(1, [HASH]));
  h.clock.frame();
  t.gets[0].resolve(200);
  await flush();
  t.on.message(tx(2, [HASH]));
  t.on.message(tx(3, [HASH]));
  h.clock.frame();
  expect(h.statuses.filter((s) => s.kind === "failed")).toEqual([]);
  expect(t.gets).toHaveLength(1);
  h.loop.dispose();
});

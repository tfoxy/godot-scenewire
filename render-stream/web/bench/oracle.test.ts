import { afterEach, expect, it, vi } from "vitest";
import type { GswRsModule } from "./bench-rs";
import { runOracle } from "./oracle";

afterEach(() => vi.unstubAllGlobals());

const streamCases = [
  { missing: "skip", end: true, to: null },
  { missing: "fail", end: true, to: null },
  { missing: "skip", end: false, to: 1 },
  { missing: "skip", end: false, to: 2 },
  { missing: "skip", end: false, to: null },
];

it.each([
  ...streamCases.map((entry) => ({
    ...entry,
    policy: "quantised:20",
    damage: "stepped",
    expectedPolicy: { shader_time: { quantised: 20 }, damage: "stepped" },
  })),
  ...["stepped", "off"].map((damage) => ({
    missing: "skip",
    end: true,
    to: null,
    policy: JSON.stringify({ shader_time: { quantised: 20 }, damage }),
    damage: null,
    expectedPolicy: { shader_time: { quantised: 20 }, damage },
  })),
  {
    missing: "skip",
    end: true,
    to: null,
    policy: "quantised:20",
    damage: null,
    expectedPolicy: { shader_time: { quantised: 20 }, damage: "static" },
  },
  {
    missing: "skip",
    end: true,
    to: null,
    policy: null,
    damage: null,
    expectedPolicy: null,
  },
])("streams policy=$policy, damage=$damage, missing=$missing, end=$end, to=$to", async ({
  missing,
  end,
  to,
  policy,
  damage,
  expectedPolicy,
}) => {
  const memory = new WebAssembly.Memory({ initial: 1 });
  const policies: unknown[] = [];
  const damageRedraw: boolean[] = [];
  const deferred: string[] = [];
  let draws = 0;
  let provided = 0;
  let accepted = 0;
  let freed = false;
  let uploaded: unknown;
  const report = {
    frames: 1,
    partial: 1,
    full: 0,
    skipped: 0,
    mismatched: 0,
    first_mismatch: null,
  };
  class FakeRs {
    rx() {
      return 1024;
    }
    live_session() {
      return 0;
    }
    live_accept() {
      new Uint32Array(memory.buffer, 0, 3).set([0, 1, 1]);
      return accepted++ === 0 ? 3 : 2;
    }
    stats_ptr() {
      return 0;
    }
    enable_damage_oracle() {}
    set_draw_batching() {}
    set_damage_redraw(on: boolean) {
      damageRedraw.push(on);
    }
    set_policy(json: string) {
      policies.push(JSON.parse(json));
    }
    needed_count() {
      return 2;
    }
    needed_ptr() {
      new Uint8Array(memory.buffer, 256, 32).fill(0);
      new Uint8Array(memory.buffer, 288, 32).fill(1);
      return 256;
    }
    needed_kinds_ptr() {
      return 512;
    }
    defer_payload(hash: string) {
      deferred.push(hash);
      return 0;
    }
    alloc_payload() {
      return 2048;
    }
    provide() {
      provided++;
      return 0;
    }
    pending_shaders() {
      return 0;
    }
    damage_oracle_compare() {}
    apply() {
      return 0;
    }
    draw() {
      draws++;
      return 0;
    }
    damage_oracle_json() {
      return JSON.stringify(report);
    }
    free() {
      freed = true;
    }
  }
  const query = new URLSearchParams({
    input: "/patch.rs",
    store: "/store",
    nonce: "test",
    "apply-every": String(end ? 1 : 3),
    missing,
  });
  if (policy !== null) query.set("policy", policy);
  if (damage !== null) query.set("damage", damage);
  if (to !== null) query.set("to-seq", String(to));
  vi.stubGlobal("location", {
    origin: "http://example.test",
    search: `?${query}`,
  });
  vi.stubGlobal("window", {});
  vi.stubGlobal("document", {
    getElementById: () => ({}),
    createElement: () => ({}),
    body: { append() {} },
  });
  vi.stubGlobal("requestAnimationFrame", (callback: () => void) =>
    queueMicrotask(callback),
  );
  vi.stubGlobal("fetch", async (url: string, options?: RequestInit) => {
    if (options?.method === "PUT") {
      uploaded = JSON.parse(String(options.body));
      return new Response();
    }
    if (url === "/patch.rs") {
      // /19 magic followed by empty session, transaction, and end records. The fake
      // core consumes their bodies; records() still exercises the real framing path.
      return new Response(
        new Uint8Array([
          71,
          82,
          83,
          74,
          13,
          10,
          26,
          10,
          ...new Uint8Array(end ? 12 : 8),
        ]),
      );
    }
    if (url.includes("/sha256/"))
      return url.includes("00".repeat(32))
        ? new Response(null, { status: 404 })
        : new Response(new Uint8Array(4));
    return new Response(new Uint8Array(4));
  });
  const run = runOracle({
    default: async () => ({ memory }),
    GswRs: FakeRs,
  } as unknown as GswRsModule);
  if (missing === "fail") {
    await expect(run).rejects.toThrow(`payload ${"00".repeat(32)}: HTTP 404`);
    expect(provided).toBe(0);
    expect(uploaded).toBeUndefined();
  } else if (!end && to !== 1) {
    await expect(run).rejects.toThrow("recording-incomplete");
    expect(uploaded).toBeUndefined();
    expect(draws).toBe(0);
  } else {
    await run;
    expect(draws).toBe(1);
    expect(deferred).toEqual(["00".repeat(32)]);
    expect(provided).toBe(1);
    expect(uploaded).toEqual({ ...report, missing_skipped: ["00".repeat(32)] });
  }
  expect(policies).toEqual(expectedPolicy === null ? [] : [expectedPolicy]);
  expect(damageRedraw).toEqual(expectedPolicy === null ? [true] : []);
  expect(freed).toBe(true);
});

import { expect, it } from "vitest";
import { validateClientOptions } from "../src/client";
import type { ExtensionFrame, ExtensionSession } from "../src/extensions";
import { mergeWants } from "../src/extensions";
import { BIND_MOVEMENT, MovementReceiver } from "../src/movement";

it("keeps the pure hello unchanged and reserves one override writer", () => {
  const movement = new MovementReceiver(() => {});
  expect(mergeWants([])).toBeNull();
  expect(mergeWants([movement])).toEqual({
    fields: ["instance_id", "mouse_filter"],
    groups: [],
    meta_keys: [],
  });
  const options = {
    endpoint: {
      url: "ws://127.0.0.1:19762/stream",
      resourceBase: "",
      token: null,
      protocol: 24 as const,
    },
    core: { glueUrl: "/g.js", wasmUrl: "/g.wasm" },
    extensions: [movement],
  };
  expect(() =>
    validateClientOptions({
      ...options,
      extensions: [movement, { id: "other" }],
    }),
  ).toThrow(/one writer/);
  expect(() =>
    validateClientOptions({ ...options, clientTweens: true }),
  ).toThrow(/host poses/);
  expect(() =>
    validateClientOptions({ ...options, backingScale: 0.5 }),
  ).not.toThrow();
});

it("exposes only the applied picture and never reports redraw as a new one", () => {
  const pictures: unknown[] = [];
  const movement = new MovementReceiver((p) => pictures.push(p));
  const calls: string[] = [];
  let redraws = 0;
  let current = { frame: 7, sequence: 1 };
  movement[BIND_MOVEMENT]((json) => {
    const { op } = JSON.parse(json);
    calls.push(op);
    return JSON.stringify(op === "picture" ? current : true);
  });
  const session = {
    itemMeta: mergeWants([movement]),
    requestRedraw() {
      redraws++;
    },
  } as unknown as ExtensionSession;
  movement.onSession(session);
  expect(movement.movementPicture()).toBeNull();
  movement.beforeDraw({ seq: 1 } as ExtensionFrame);
  expect(movement.movementApply(7, [])).toBe(true);
  movement.beforeDraw({ seq: null } as ExtensionFrame);
  expect(pictures).toEqual([{ frame: 7, sequence: 1 }]);
  expect(redraws).toBe(1);
  current = { frame: 8, sequence: 2 };
  // Applied and not yet drawn: the newer picture counts, and nothing is reported yet.
  expect(movement.movementPicture()).toEqual(current);
  expect(movement.movementApply(7, [])).toBe(false);
  expect(movement.movementApply(8, [])).toBe(true);
  expect(pictures).toEqual([{ frame: 7, sequence: 1 }]);
  movement.beforeDraw({ seq: 2 } as ExtensionFrame);
  expect(movement.movementPicture()).toEqual(current);
  expect(movement.movementRoots(Array(65).fill("123"))).toEqual([]);
  expect(movement.movementPoses(Array(65).fill("123"))).toEqual([]);
  movement.movementClear();
  expect(redraws).toBe(3);
  expect(calls.filter((op) => op !== "picture")).toEqual([
    "replace",
    "replace",
    "clear",
  ]);
  movement.onResync();
  movement.onResync();
  expect(redraws).toBe(4);
  expect(movement.movementPoses(["123"])).toEqual([]);
  expect(movement.movementPicture()).toBeNull();
  expect(pictures).toEqual([{ frame: 7, sequence: 1 }, current, null]);
  movement.onSession({ ...session, itemMeta: null });
  expect(pictures.at(-1)).toBeNull();
  expect(movement.movementApply(8, [])).toBe(false);
  movement.dispose();
  expect(movement.movementPick([0, 0])).toBeNull();
});

it("reads all evidence in one request, and an oversized list costs no other", () => {
  const movement = new MovementReceiver(() => {});
  const root = { instanceId: "1", root: "5", itemGeneration: 1 };
  const nothing = {
    picture: null,
    priorPoses: [],
    nextRoots: [],
    recentRoots: [],
    recentPoses: [],
  };
  const answer = {
    ...nothing,
    picture: { frame: 7, sequence: 1 },
    recentRoots: [root],
  };
  const asked: unknown[] = [];
  let sequence = 1;
  movement[BIND_MOVEMENT]((json) => {
    const request = JSON.parse(json);
    if (request.op === "picture")
      return JSON.stringify({ frame: 7, sequence: 1 });
    asked.push(request);
    return JSON.stringify({ ...answer, picture: { frame: 7, sequence } });
  });
  movement.onSession({
    itemMeta: mergeWants([movement]),
    requestRedraw() {},
  } as unknown as ExtensionSession);
  expect(movement.movementEvidence(["1"], [], [])).toEqual(nothing);
  expect(asked).toEqual([]);
  movement.beforeDraw({ seq: 1 } as ExtensionFrame);
  for (const refused of [Array(65).fill("2"), ["2".repeat(129)]])
    expect(movement.movementEvidence(["1"], refused, ["1"])).toEqual(answer);
  const sent = { op: "evidence", prior: ["1"], next: [], recent: ["1"] };
  expect(asked).toEqual([sent, sent]);
  // An answer about an older picture than the drawn one is no evidence.
  sequence = 0;
  expect(movement.movementEvidence(["1"], [], ["1"])).toEqual(nothing);
});

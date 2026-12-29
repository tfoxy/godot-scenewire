import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { resolveRecording, validateRecording } from "../lib/render-stream-2";
import { RS_CORE_CHECK } from "../lib/rs-core-tool";

const base = [0, 2, -3, 0, 64, 32];
const shift = [1, 0, 0, 1, 4, 12];
const turn = [0, 1, -1, 0, 6, 9];
const expected = [
  [1, 1],
  [1, 1],
  [undefined, 1],
  [undefined, undefined],
  [1, 1],
  [undefined, undefined],
];
const out = process.argv[2];
assert(out);

function check(leg: string, sink: string) {
  const dir = join(out, leg);
  const headless = leg === "headless";
  const log = readFileSync(join(dir, "stdout.log"), "utf8");
  assert(log.includes(`skeleton shim=${headless}`));
  assert(log.includes(`early skeleton valid=${!headless}`));
  const path = join(dir, sink);
  execFileSync(RS_CORE_CHECK, ["validate", path, "--version", "24"], {
    stdio: "inherit",
  });
  const bytes = readFileSync(path);
  assert.deepEqual(validateRecording(bytes, 24), []);
  const steps = new Map();
  for (const { state, seq } of resolveRecording(bytes).transactions) {
    assert.equal(state.status, "ok");
    const items = state.items
      .filter((i) => i.draw_index >= 100 && i.draw_index <= 102)
      .sort((a, b) => a.draw_index - b.draw_index);
    const reports = state.unsupported.filter(
      (r) => r.op === "canvas_item_attach_skeleton",
    );
    if (!items.length) {
      assert.equal(reports.length, 0);
      assert.equal(state.skeletons?.length ?? 0, 0);
      continue;
    }
    assert.equal(items.length, 3);
    const step = items[0].z_index - 1;
    const refs = expected[step];
    assert(refs, `unexpected step ${step} at ${seq}`);
    const poses = refs.includes(1)
      ? [
          {
            id: 1,
            bones: 2,
            floats: [
              ...base,
              ...shift,
              ...(step === 0 ? [0, 0, 0, 0, 0, 0] : turn),
            ],
          },
        ]
      : [];
    assert.deepEqual(
      state.skeletons ?? [],
      poses,
      `${leg}/${sink} step ${step} seq ${seq}`,
    );
    assert.deepEqual(
      reports.map((r) => r.item),
      headless ? [] : [items[2].id],
    );
    for (const [index, item] of items.entries()) {
      assert.equal(item.draw_index, 100 + index);
      assert.equal(item.z_index, step + 1);
      assert.equal(item.skeleton, refs[index]);
      if (!refs[index]) assert(!("skeleton" in item));
      assert.deepEqual(item.xform, [2, 0, 0, 1, 40 * index, 20]);
      const draw = item.commands.find((c) => c.op === "add_mesh");
      assert(draw && draw.op === "add_mesh");
      const mesh = state.meshes?.find((m) => m.id === draw.mesh);
      assert(mesh && mesh.status === "ok");
      const format = mesh.surfaces[0].format;
      assert.equal(format & (3 << 10), 3 << 10);
      assert.equal(Boolean(format & (1 << 27)), index === 1);
    }
    steps.set(step, {
      refs: items.map((i) => i.skeleton),
      poses: state.skeletons ?? [],
    });
  }
  assert.deepEqual([...steps.keys()], [0, 1, 2, 3, 4, 5]);
  return [...steps];
}

const reference = check("headless", "full.rs24");
for (const [leg, sink] of [
  ["headless", "patch.rs24"],
  ["rendered", "full.rs24"],
  ["rendered", "patch.rs24"],
]) {
  assert.deepEqual(check(leg, sink), reference);
}
console.log("skeletons-2d passed 6 steps in each of 4 recordings");

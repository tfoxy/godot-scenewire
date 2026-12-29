import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { resolveRecording, validateRecording } from "../lib/render-stream-2";
import { RS_CORE_CHECK } from "../lib/rs-core-tool";

const out = process.argv[2];
assert(out);

// IDs follow creation; the order follows the engine's swap erase and canvas attachment walk.
const orders = [
  [1, 2, 3],
  [1, 2, 3],
  [1, 2, 3],
  [3, 2],
  [3, 2, 1],
  [3, 1],
  [3, 2, 1],
  [1, 2],
  [1, 2, 4],
  [1, 2],
  [1, 2, 6, 5],
  [1, 2, 6, 5],
  [1, 6, 5],
  [1, 6],
];
const reports = [
  ["canvas_light_attach_to_canvas", "canvas-light"],
  ["canvas_light_set_shadow_enabled", "canvas-light-shadow"],
  ["canvas_light_set_mode", "canvas-light-directional"],
  ["canvas_light_set_texture", "canvas-light-texture"],
];
function expectedLight(step: number, id: number, order: number) {
  const changed = id === 1 && step >= 2;
  const moved = id === 1 && step >= 1;
  const mix = id >= 5;
  const color = changed
    ? [0.25, 0.5, 0.75, 1]
    : id === 5
      ? [1, 0, 0, 1]
      : id === 6
        ? [0, 1, 0, 1]
        : [1, 1, 1, 1];
  return {
    id,
    canvas: id <= 3 ? 1 : id === 4 ? 2 : id === 5 ? 3 : 4,
    order,
    blend: changed ? "sub" : mix ? "mix" : "add",
    item_mask: changed ? 2 : 1,
    z: changed ? [-10, 120] : [-1024, 1024],
    layers: changed || mix ? [-2, 4] : [0, 0],
    texture: changed ? 128 : 96,
    floats: [
      ...(moved
        ? [0, 2, -3, 0, 112, 96]
        : [1, 0, -0, 1, id === 1 ? 76 : id === 2 ? 172 : 268, 96]),
      ...color,
      changed ? 2 : 1,
      changed ? 0.5 : 40,
      moved ? 1.5 : 1,
      changed ? 4 : 0,
      changed ? -8 : 0,
    ],
  };
}

function check(leg: string, sink: string) {
  const dir = join(out, leg);
  const log = readFileSync(join(dir, "stdout.log"), "utf8");
  assert(log.includes("early Light2D ready=true"));
  assert(log.includes("captured light IDs valid=true"));
  assert(!/SCRIPT ERROR/.test(log), log);
  if (leg === "rendered") {
    for (let step = 0; step < orders.length; step++) {
      const png = readFileSync(
        join(dir, "pictures", `step-${String(step).padStart(2, "0")}.png`),
      );
      assert.equal(png.readUInt32BE(16), 640);
      assert.equal(png.readUInt32BE(20), 360);
    }
  }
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
    if (!items.length) continue;
    assert.equal(items.length, 3);
    const step = items[0].z_index - 100;
    const order = orders[step];
    assert(order, `unexpected step ${step} at ${seq}`);
    const actual = (state.lights ?? [])
      .map((light) => {
        const texture = state.textures.find((t) => t.id === light.texture);
        assert(texture && texture.status === "ok");
        return { ...light, texture: texture.width };
      })
      .sort((a, b) => a.order - b.order);
    assert.deepEqual(
      actual,
      order.map((id, index) => expectedLight(step, id, index)),
      `${leg}/${sink} step ${step} seq ${seq}`,
    );
    const masks = items.map((i) => i.light_mask);
    assert.deepEqual(masks, [0, 2, 0xffffffff]);
    const command = items[2].commands.find((c) => c.op === "add_texture_rect");
    assert(command && command.op === "add_texture_rect");
    const texture = state.textures.find((t) => t.id === command.tex);
    assert(texture && texture.kind === "canvas" && texture.canvas?.normal);
    const actualReports = state.unsupported
      .filter((r) => r.reason.startsWith("canvas-light"))
      .map((r) => [r.op, r.reason])
      .sort();
    const expectedReports = reports.slice(0, step < 11 ? 1 : step - 9).sort();
    assert.deepEqual(actualReports, expectedReports, `reports at step ${step}`);
    steps.set(step, { lights: actual, masks, reports: actualReports });
  }
  assert.deepEqual(
    [...steps.keys()],
    orders.map((_, step) => step),
  );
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
console.log(`lights-2d passed ${orders.length} steps in each of 4 recordings`);

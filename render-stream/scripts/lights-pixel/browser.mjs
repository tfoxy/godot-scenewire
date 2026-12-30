import assert from "node:assert/strict";
import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { withBrowser } from "../lib/pixel-replay/browser.mjs";

const [out, renderer, wasm, recording] = process.argv.slice(2);
const { frames, controls } = JSON.parse(readFileSync(join(out, "steps.json")));
const save = (name, shot) =>
  writeFileSync(join(out, `${name}.rgba`), Buffer.from(shot, "base64"));
await withBrowser(
  out,
  renderer,
  wasm,
  async (replay) => {
    const options = { width: 640, height: 360 };
    for (const damage of [false, true]) {
      const mode = damage ? "damage" : "full";
      const { shots, unsupported } = await replay({
        ...options,
        key: "patch",
        frames,
        damage,
      });
      assert.equal(shots.length, 14);
      writeFileSync(
        join(out, `${mode}-unsupported.json`),
        JSON.stringify(unsupported, null, 2),
      );
      shots.forEach((shot, i) => {
        save(`${mode}-${i}`, shot);
      });
    }
    const selected = [...frames, ...controls].sort((a, b) => a - b);
    const { shots } = await replay({
      ...options,
      key: "controls",
      frames: selected,
    });
    assert.equal(shots.length, selected.length);
    shots.forEach((shot, i) => {
      const step = frames.indexOf(selected[i]);
      const control = controls.indexOf(selected[i]);
      save(step >= 0 ? `unlit-${step}` : `without-${12 + control}`, shot);
    });
  },
  join(recording, "store"),
);

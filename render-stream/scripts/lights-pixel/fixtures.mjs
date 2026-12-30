import assert from "node:assert/strict";
import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { withBrowser } from "../lib/pixel-replay/browser.mjs";

const [out, renderer, wasm] = process.argv.slice(2);
const cases = JSON.parse(readFileSync(join(out, "cases.json")));
await withBrowser(out, renderer, wasm, async (replay) => {
  for (const { name } of cases) {
    for (const damage of [false, true]) {
      const mode = damage ? "damage" : "full";
      const { shots, unsupported, stats } = await replay({
        key: name,
        cache: name === "cached" ? 1 : null,
        damage,
      });
      assert.deepEqual(unsupported, [], name + JSON.stringify(unsupported));
      if (name === "cached") {
        writeFileSync(join(out, `${mode}-cache.json`), JSON.stringify(stats));
        assert.equal(stats.roots[0]?.state, "baked", JSON.stringify(stats));
      }
      if (["replace", "covered", "groups"].includes(name)) {
        assert.equal(shots.length, 2);
        assert(shots[0] !== shots[1], `${name} patch had no effect`);
      }
      if (["covered", "groups"].includes(name))
        writeFileSync(
          join(out, `${mode}-${name}-first.rgba`),
          Buffer.from(shots[0], "base64"),
        );
      writeFileSync(
        join(out, `${mode}-${name}.rgba`),
        Buffer.from(shots.at(-1), "base64"),
      );
    }
    const { shots } = await replay({ key: `unlit-${name}` });
    assert.equal(shots.length, 1);
    writeFileSync(
      join(out, `unlit-${name}.rgba`),
      Buffer.from(shots[0], "base64"),
    );
    console.log(name, "replayed");
  }
});

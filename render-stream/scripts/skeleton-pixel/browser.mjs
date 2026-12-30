import assert from "node:assert/strict";
import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { withBrowser } from "../lib/pixel-replay/browser.mjs";

const [out, renderer, wasm] = process.argv.slice(2);
await withBrowser(out, renderer, wasm, async (replay) => {
  const cases = JSON.parse(readFileSync(join(out, "cases.json"), "utf8"));
  for (const { name } of cases) {
    const { shots: frames } = await replay({ key: name });
    assert.equal(frames.length, 3);
    assert(
      frames[0] === frames[1],
      `rest pose changed unskinned pixels for ${name}`,
    );
    writeFileSync(
      join(out, `${name}-rest.rgba`),
      Buffer.from(frames[0], "base64"),
    );
    writeFileSync(
      join(out, `${name}-posed.rgba`),
      Buffer.from(frames[2], "base64"),
    );
  }
});

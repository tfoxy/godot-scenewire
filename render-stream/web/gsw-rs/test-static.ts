// Run after test-tweens.sh <out>, using its initialized, callable wasm test glue.
// mise exec -- pnpm exec tsx --conditions=development <this file> <out>
import assert from "node:assert/strict";
import { createRequire } from "node:module";
import { join, resolve } from "node:path";

const out = resolve(process.argv[2]);
const path = join(out, "tween_tests.cjs");
const require = createRequire(import.meta.url);
const tests = require(path);
const names = Object.keys(tests).filter(
  (name) => name.startsWith("sc2_") && name !== "sc2_default_off_digest",
);
assert.equal(names.length, 3);
let failed = 0;
for (const name of names) {
  try {
    delete require.cache[path];
    require(path)[name]();
    console.log(`PASS ${name}`);
  } catch (error) {
    failed++;
    console.error(`FAIL ${name}: ${error}`);
  }
}
delete require.cache[path];
console.log(`default_off_digest: ${require(path).sc2_default_off_digest()}`);
console.log(
  JSON.stringify({ passed: names.length - failed, failed, skipped: 0 }),
);
process.exitCode = failed ? 1 : 0;

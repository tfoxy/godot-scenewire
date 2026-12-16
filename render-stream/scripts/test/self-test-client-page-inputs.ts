import assert from "node:assert/strict";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { build } from "esbuild";
import { unexpectedClientPageInputs } from "../lib/client-page-inputs";

const web = fileURLToPath(new URL("../../web/", import.meta.url));
const record = join(web, "client-record-check", "page.ts");
const carrier = join(web, "client-carrier-check", "page.ts");
const live = join(web, "client-check", "page.ts");
const extension = join(web, "client-ext-check", "page.ts");

async function checkPage(entryPoint: string, injectedPage?: string) {
  const { metafile } = await build({
    entryPoints: [entryPoint],
    inject: injectedPage ? [injectedPage] : undefined,
    bundle: true,
    platform: "browser",
    format: "esm",
    target: "es2022",
    conditions: ["development"],
    metafile: true,
    write: false,
  });
  const inputs = Object.keys(metafile.inputs);
  const unexpected = unexpectedClientPageInputs(inputs, dirname(entryPoint));
  try {
    if (injectedPage) {
      assert.ok(unexpected.some((input) => resolve(input) === injectedPage));
    } else {
      assert.deepEqual(unexpected, []);
    }
    console.log(
      `PASS ${entryPoint}${injectedPage ? " with cross-page sabotage" : ""} (${inputs.length} inputs, ${unexpected.length} unexpected)`,
    );
  } catch (error) {
    console.error(
      `FAIL ${entryPoint} (${inputs.length} inputs): ${unexpected.join(", ")}`,
    );
    throw error;
  }
}

async function main() {
  for (const page of [record, carrier, live, extension]) {
    await checkPage(page);
  }
  // The live check is valid for its own bundle and unrelated to the carrier page.
  await checkPage(carrier, live);
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});

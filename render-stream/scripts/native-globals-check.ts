// What run-native-globals.sh asks of a recording of the early-load globals scene.
//   seqs <recording.rs2>                     prints "<before patch>,<after patch>,<last>"
//   check <leg dir> <expected.json> <seqs>   judges the leg's shots; exit 1 on a wrong colour
import assert from "node:assert/strict";
import { readFile, writeFile } from "node:fs/promises";
import { join } from "node:path";
import sharp from "../../packages/browser-harness/src/sharp";
import {
  PATCH_FRAME,
  readEarlyGlobals,
  type Spot,
  wrongColours,
} from "./lib/early-globals";
import { decodeRecording } from "./lib/render-stream-2";

async function seqs(recording: string): Promise<string> {
  const { records } = decodeRecording(await readFile(recording), 24);
  const frames = records
    .map((r) => r.meta as { type: string; seq: number; frame: number })
    .filter((m) => m.type === "transaction");
  const seqOf = (frame: number) => {
    const found = frames.find((m) => m.frame === frame);
    assert.ok(found, `no transaction of frame ${frame}`);
    return found.seq;
  };
  const last = frames.at(-1);
  assert.ok(last, "a recording without transactions");
  return [seqOf(PATCH_FRAME - 1), seqOf(PATCH_FRAME), last.seq].join(",");
}

async function wrongShot(
  path: string,
  spots: readonly Spot[],
  tolerance: number,
): Promise<string[]> {
  const { data, info } = await sharp(path)
    .ensureAlpha()
    .raw()
    .toBuffer({ resolveWithObject: true });
  const seen = spots.map(({ x, y }) => [
    ...data.subarray((y * info.width + x) * 4, (y * info.width + x) * 4 + 3),
  ]);
  return wrongColours(spots, seen, tolerance);
}

async function check(
  leg: string,
  expected: string,
  list: string,
): Promise<boolean> {
  const { tolerance, spots, beforePatch, afterPatch } =
    await readEarlyGlobals(expected);
  const [before, after, last] = list.split(",");
  const shot = (seq: string | undefined) =>
    join(leg, "shots", `seq-${seq}.png`);
  const checks = {
    "before-patch": await wrongShot(shot(before), [beforePatch], tolerance),
    "after-patch": await wrongShot(shot(after), [afterPatch], tolerance),
    colours: await wrongShot(shot(last), spots, tolerance),
  };
  await writeFile(
    join(leg, "colours.json"),
    `${JSON.stringify(checks, null, 2)}\n`,
  );
  for (const [name, problems] of Object.entries(checks))
    console.log(
      `${name}: ${problems.length === 0 ? "ok" : problems.join("; ")}`,
    );
  return Object.values(checks).every((p) => p.length === 0);
}

const [command, ...args] = process.argv.slice(2);
if (command === "seqs" && args.length === 1) {
  console.log(await seqs(args[0] as string));
} else if (command === "check" && args.length === 3) {
  const [leg, expected, list] = args as [string, string, string];
  process.exitCode = (await check(leg, expected, list)) ? 0 : 1;
} else {
  console.error(
    "usage: native-globals-check.ts seqs <recording> | check <leg dir> <expected.json> <seqs>",
  );
  process.exitCode = 2;
}

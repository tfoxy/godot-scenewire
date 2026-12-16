import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

import { decodePngRgba } from "./gate-minus1-checks";
import { TEXT_REGIONS } from "./gate6b-wide-checks";
import type { Gate7Check } from "./gate7-adapters";
import { pm1Level, widePm1Problems } from "./wide-tolerance";

function readJson<T>(path: string): T | undefined {
  try {
    return JSON.parse(readFileSync(path, "utf8")) as T;
  } catch {
    return undefined;
  }
}

export interface WideCompositionInputs {
  /** The wide legs (default: gate 6's three). `baseWidth` is the 16:9 base's width in the wide frame. */
  legs?: {
    leg: string;
    base: string;
    size: [number, number];
    baseWidth?: number;
  }[];
  /** The expected shots (default: fixtures/gate6-hd/expected.json); each needs a seq in the source leg's applied.json. */
  shots?: { id: string; frame: number; regions: Record<string, number[]> }[];
}

export async function wideCompositionCheck(
  kind: string,
  sourceDir: string,
  legDir: (leg: string) => string,
  inputs: WideCompositionInputs = {},
): Promise<Gate7Check> {
  const problems: string[] = [];
  const parts: string[] = [];
  const legs: {
    leg: string;
    base: string;
    size: [number, number];
    baseWidth?: number;
  }[] = inputs.legs ?? [
    {
      leg: "receiver-2340x1080",
      base: "hd/receiver-native",
      size: [2340, 1080],
    },
    {
      leg: "receiver-2520x1080",
      base: "hd/receiver-native",
      size: [2520, 1080],
    },
    { leg: "receiver-1170x540", base: "hd/receiver-half", size: [1170, 540] },
  ];
  const seqOfFrame = (dir: string): Map<number, number> => {
    const a = readJson<{ transactions?: { frame?: number; seq?: number }[] }>(
      join(dir, "applied.json"),
    );
    const m = new Map<number, number>();
    for (const t of a?.transactions ?? [])
      if (typeof t.frame === "number" && typeof t.seq === "number")
        m.set(t.frame, t.seq);
    return m;
  };
  const shotsDoc = inputs.shots
    ? { shots: inputs.shots }
    : readJson<{
        shots: {
          id: string;
          frame: number;
          regions: Record<string, number[]>;
        }[];
      }>(
        join(
          dirname(fileURLToPath(import.meta.url)),
          "..",
          "..",
          "fixtures",
          "gate6-hd",
          "expected.json",
        ),
      );
  for (const l of legs) {
    const dir = legDir(`wide/${l.leg}`);
    const baseDir = legDir(l.base);
    const refDir = join(
      sourceDir,
      "wide",
      `reference-${l.size[0]}x${l.size[1]}`,
      "shots",
    );
    const baseW = l.baseWidth ?? (l.base === "hd/receiver-half" ? 960 : 1920);
    // Shots are named by seq; seqs come from the source leg's frame map.
    const seqs = seqOfFrame(join(sourceDir, "wide", l.leg));
    let left = 0;
    let right = 0;
    let text = 0;
    let band = 0;
    let n = 0;
    let compared = 0;
    for (const shot of shotsDoc?.shots ?? []) {
      const seq = seqs.get(shot.frame);
      if (seq === undefined) {
        problems.push(
          `${l.leg} ${shot.id}: no seq for frame ${shot.frame} in the source applied.json`,
        );
        continue;
      }
      const scale = l.size[1] / 1080;
      const textBoxes = Object.entries(shot.regions)
        .filter(([n]) => TEXT_REGIONS.has(n.replace(/^c\d+\./, "")))
        .map(([, b]) => b.map((v) => v * scale));
      const inText = (x: number, y: number) =>
        textBoxes.some((b) => x >= b[0] && x < b[2] && y >= b[1] && y < b[3]);
      const wide = await decodePngRgba(join(dir, "shots", `seq-${seq}.png`));
      const base = await decodePngRgba(
        join(baseDir, "shots", `seq-${seq}.png`),
      );
      const ref = await decodePngRgba(join(refDir, `${shot.id}.png`));
      if (!wide || !base || !ref) {
        problems.push(
          `${l.leg} ${shot.id}: a shot is missing (wide ${!!wide}, base ${!!base}, ref ${!!ref})`,
        );
        continue;
      }
      if (
        wide.width !== l.size[0] ||
        wide.height !== l.size[1] ||
        ref.width !== l.size[0]
      ) {
        problems.push(
          `${l.leg} ${shot.id}: ${wide.width}x${wide.height}, ref ${ref.width}x${ref.height}`,
        );
        continue;
      }
      n++;
      compared += wide.width * wide.height;
      for (let y = 0; y < wide.height; y++)
        for (let x = 0; x < wide.width; x++) {
          const i = (y * wide.width + x) * 4;
          let other: Uint8Array;
          let j: number;
          if (x < baseW) {
            other = base.data;
            j = (y * base.width + x) * 4;
          } else {
            other = ref.data;
            j = i;
          }
          let d = 0;
          for (let c = 0; c < 4; c++)
            d = Math.max(d, Math.abs(wide.data[i + c] - other[j + c]));
          if (d === 0) continue;
          // As the native wide-reference-extends-native: a wider target's raster is not
          // bit-stable (the projection divides by the target width), so the base columns may
          // differ by one level (Q7's delta1): glyph edges on NVIDIA, interpolated colours too on
          // llvmpipe. Counted, split text regions vs elsewhere.
          if (x < baseW && pm1Level(d)) {
            if (inText(x, y)) text++;
            else band++;
            continue;
          }
          if (x < baseW) left++;
          else right++;
        }
    }
    // Every expected shot compared (a partial leg fails), and the +-1 pixels bounded as a fraction.
    problems.push(
      ...widePm1Problems(l.leg, {
        shots: n,
        expectedShots: shotsDoc?.shots.length ?? 0,
        compared,
        pm1: text + band,
      }),
    );
    if (left > 0)
      problems.push(
        `${l.leg}: ${left} px of the left ${baseW} columns differ from ${l.base}`,
      );
    if (right > 0)
      problems.push(
        `${l.leg}: ${right} px of the added columns differ from the wide reference`,
      );
    parts.push(
      `${l.leg} ${n} shots (${text} px within 1 in text regions, ${band} elsewhere)`,
    );
  }
  return {
    id: `wide-composition@${kind}`,
    criterion:
      "PRES-A: each wide shot (aspect expand at 2340x1080, 2520x1080, 1170x540) equals the 16:9 shot of the same seq (hd/receiver-native, hd/receiver-half) in the base columns (within one level per channel, Q7's delta1: a wider target's raster is not bit-stable; counted) and the wide reference in the added columns, raw; with wide-reference-extends-native, the wide frame is the judged 16:9 frame plus exactly the reference's added columns",
    passed: problems.length === 0,
    gating: true,
    detail:
      problems.length === 0
        ? parts.join(", ")
        : problems.slice(0, 8).join("; "),
  };
}

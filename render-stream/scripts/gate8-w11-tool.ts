#!/usr/bin/env -S pnpm exec tsx --conditions=development
// Plan native receiver shots at frames shared by the capture recordings.
import { existsSync, readFileSync } from "node:fs";
import { writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { decodeRecording, resolveRecording } from "./lib/render-stream-2";

export interface W11NativeLeg {
  leg: string;
  capture: string;
  sink: string;
  version: 24;
  /** The leg whose transaction frames determine this leg's shots. */
  frames: string;
  sabotage?: string;
}

export const W11_LEGS: W11NativeLeg[] = [
  {
    leg: "scale",
    capture: "scale/capture",
    sink: "recording-patch.rs24",
    version: 24,
    frames: "scale",
  },
  {
    leg: "scale-off",
    capture: "scale/off/capture",
    sink: "recording-patch.rs24",
    version: 24,
    frames: "scale",
  },
  {
    leg: "scene",
    capture: "scene/capture",
    sink: "recording-patch.rs24",
    version: 24,
    frames: "scene",
  },
  {
    leg: "scene-off",
    capture: "scene/off/capture",
    sink: "recording-patch.rs24",
    version: 24,
    frames: "scene",
  },
  {
    leg: "mesh",
    capture: "mesh/capture",
    sink: "recording.rs24",
    version: 24,
    frames: "mesh",
  },
  {
    leg: "mesh-off",
    capture: "mesh/off/capture",
    sink: "recording.rs24",
    version: 24,
    frames: "mesh",
  },
  {
    // gate6-scene's MS moves visibly between poses; capture-scale's heights move by frame * 0.001,
    // under a pixel, so a stale pose there leaves the shots unchanged.
    leg: "sabotage-stale-dynamic-rx/scene",
    capture: "scene/capture",
    sink: "recording-patch.rs24",
    version: 24,
    frames: "scene",
    sabotage: "stale-dynamic-rx",
  },
  {
    leg: "sabotage-no-prune/scene-off",
    capture: "scene/off/capture",
    sink: "recording-patch.rs24",
    version: 24,
    frames: "scene",
    sabotage: "no-prune",
  },
  {
    leg: "sabotage-evict-carried/scene-off",
    capture: "scene/off/capture",
    sink: "recording-patch.rs24",
    version: 24,
    frames: "scene",
    sabotage: "evict-carried",
  },
  {
    leg: "sabotage-ignore-released/scale-off",
    capture: "scale/off/capture",
    sink: "recording-patch.rs24",
    version: 24,
    frames: "scale",
    sabotage: "ignore-released",
  },
  {
    // The mesh full sink repeatedly resets prediction history.
    leg: "sabotage-no-predict-reset/mesh",
    capture: "mesh/capture",
    sink: "recording.rs24",
    version: 24,
    frames: "mesh",
    sabotage: "no-predict-reset",
  },
];

/** The native replays of g8pt's two headless feature captures. */
const PARTICLE_LEGS: W11NativeLeg[] = [
  {
    leg: "pump",
    capture: "headless-pump/capture",
    sink: "recording.rs24",
    version: 24,
    frames: "pump",
  },
  {
    leg: "shim",
    capture: "headless-shim/capture",
    sink: "recording.rs24",
    version: 24,
    frames: "shim",
  },
];
const PARTICLE_FRAME_GROUPS = {
  pump: ["headless-pump/capture"],
  shim: ["headless-shim/capture"],
};

/** The frame groups: which captures' frames the shots must share (the /11 legs and the twin). */
/** W11d: a leg's native receiver directory under <run>/g8w11. */
export function nativeLeg(def: W11NativeLeg): string {
  const base = dirname(def.capture);
  return def.sabotage
    ? `${base}/sabotage-${def.sabotage}/receiver`
    : `${base}/receiver`;
}

const FRAME_GROUPS: Record<string, string[]> = {
  scale: ["scale/capture", "scale/off/capture"],
  scene: ["scene/capture", "scene/off/capture"],
  mesh: ["mesh/capture", "mesh/off/capture"],
  // W13c: the /13 legs, their /12 twins (and, for mesh13, the /11 mesh leg's frames).
};

function flag(argv: string[], name: string, fallback?: string): string {
  const i = argv.indexOf(name);
  if (i >= 0 && argv[i + 1]) return argv[i + 1];
  if (fallback !== undefined) return fallback;
  throw new Error(`gate8-w11-tool: ${name} is required`);
}

/** frame -> seq of every transaction of a recording, and the session's canvas size. */
function frameSeqs(
  path: string,
  version: 24,
): {
  bySeq: Map<number, number>;
  canvas: [number, number];
} {
  const data = new Uint8Array(readFileSync(path));
  const rec = resolveRecording(data, version);
  const bySeq = new Map<number, number>();
  for (const t of rec.transactions) bySeq.set(t.frame, t.seq);
  const session = decodeRecording(data, version).records[0].meta as {
    viewport?: {
      logical_size: [number, number];
      presentation_size?: [number, number];
    };
  };
  const vp = session.viewport;
  const size = vp?.presentation_size ?? vp?.logical_size ?? [640, 360];
  return { bySeq, canvas: [Math.max(1, size[0]), Math.max(1, size[1])] };
}

/** Up to `n` frames every recording of a group holds, evenly spread, the last included. */
export function sharedFrames(
  maps: readonly Map<number, number>[],
  n: number,
): number[] {
  if (maps.length === 0) return [];
  const common = [...maps[0].keys()]
    .filter((f) => maps.every((m) => m.has(f)))
    .sort((a, b) => a - b);
  if (common.length <= n) return common;
  const out = new Set<number>();
  for (let k = 1; k <= n; k++)
    out.add(common[Math.round((k * (common.length - 1)) / n)]);
  return [...out].sort((a, b) => a - b);
}

async function main(): Promise<void> {
  const argv = process.argv.slice(2);
  if (argv[0] !== "native-plan")
    throw new Error(
      "usage: gate8-w11-tool.ts native-plan --source <gate 8 run> [--set particles]",
    );
  const source = resolve(flag(argv, "--source"));
  const particles = flag(argv, "--set", "w11") === "particles";
  const g = join(source, particles ? "g8pt" : "g8w11");
  const legs = particles ? PARTICLE_LEGS : W11_LEGS;
  const { recOf, groupFrames } = shotPlan(
    g,
    legs,
    particles ? PARTICLE_FRAME_GROUPS : FRAME_GROUPS,
  );
  if (particles) {
    // pump: g8mm's settle frames (and the frame before each), the frames its reference shot.
    const steps = join(source, "g8mm", "capture", "steps.jsonl");
    if (existsSync(steps)) {
      const settle = readFileSync(steps, "utf8")
        .split("\n")
        .filter((l) => l.trim())
        .flatMap((l) => {
          const f = (JSON.parse(l) as { settle_frame: number }).settle_frame;
          return [f - 1, f];
        });
      const maps = PARTICLE_FRAME_GROUPS.pump.flatMap((c) => {
        const def = legs.find((l) => l.capture === c);
        const r = def ? recOf(def.capture, def.sink, def.version) : null;
        return r ? [r.bySeq] : [];
      });
      groupFrames.set(
        "pump",
        settle.filter((f) => maps.length > 0 && maps.every((m) => m.has(f))),
      );
    }
  }

  await nativePlan(
    g,
    legs,
    recOf,
    groupFrames,
    particles ? "native-frames-particles.json" : "native-frames.json",
  );
}

/** Shot frames per group: shared by every capture of the group that exists. */
function shotPlan(
  g: string,
  legs: readonly W11NativeLeg[] = W11_LEGS,
  groups: Record<string, string[]> = FRAME_GROUPS,
) {
  const recs = new Map<string, ReturnType<typeof frameSeqs>>();
  const recOf = (capture: string, sink: string, version: 24) => {
    const key = `${capture}/${sink}`;
    if (!recs.has(key)) {
      const path = join(g, capture, sink);
      if (!existsSync(path)) return null;
      recs.set(key, frameSeqs(path, version));
    }
    return recs.get(key) ?? null;
  };
  const groupFrames = new Map<string, number[]>();
  for (const [group, captures] of Object.entries(groups)) {
    const maps: Map<number, number>[] = [];
    for (const capture of captures) {
      const def = legs.find((l) => l.capture === capture && !l.sabotage);
      if (!def) continue;
      const r = recOf(def.capture, def.sink, def.version);
      if (r) maps.push(r.bySeq);
    }
    groupFrames.set(group, sharedFrames(maps, 6));
  }
  return { recOf, groupFrames };
}

/** W11d: native-plan (header). */
async function nativePlan(
  g: string,
  legs: readonly W11NativeLeg[],
  recOf: ReturnType<typeof shotPlan>["recOf"],
  groupFrames: Map<string, number[]>,
  framesFile: string,
): Promise<void> {
  const frames: Record<string, Record<string, number>> = {};
  const lines: string[] = [];
  for (const def of legs) {
    const r = recOf(def.capture, def.sink, def.version);
    const shot: Record<string, number> = {};
    for (const f of groupFrames.get(def.frames) ?? []) {
      const seq = r?.bySeq.get(f);
      if (seq !== undefined) shot[String(f)] = seq;
    }
    const leg = nativeLeg(def);
    frames[leg] = shot;
    lines.push(
      [
        leg,
        def.capture,
        def.sink,
        Object.values(shot).join(",") || "-",
        def.sabotage ?? "-",
        r ? `${r.canvas[0]}x${r.canvas[1]}` : "-",
      ].join("\t"),
    );
  }
  await writeFile(join(g, framesFile), `${JSON.stringify(frames, null, 1)}\n`);
  console.log(lines.join("\n"));
}

if (
  process.argv[1] &&
  resolve(process.argv[1]) === fileURLToPath(import.meta.url)
)
  main().catch((e: unknown) => {
    console.error(e instanceof Error ? (e.stack ?? e.message) : String(e));
    process.exit(1);
  });

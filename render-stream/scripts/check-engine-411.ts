import assert from "node:assert/strict";
import { readFileSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import {
  decodeRecording,
  type ResolvedCanvas,
  type ResolvedCommand,
  type ResolvedItem,
  resolveRecording,
} from "./lib/render-stream-2";

const phases = ["process", "deferred", "physics_process", "frame_pre_draw"];
const changes = 200;
type Draw = { frame: number; phase: string; writes: number; pixels: number };
type Publication = { frame: number; commands: ResolvedCommand[] };

function rectangle(commands: ResolvedCommand[]): number {
  const [cmd] = commands;
  if (commands.length !== 1 || cmd.op !== "add_rect" || !cmd.rect || !cmd.color)
    return -1;
  const [x, y, w, h] = cmd.rect;
  const [r, g, b, a] = cmd.color;
  const col = x / 16;
  const row = y / 12;
  if (
    !Number.isInteger(col) ||
    !Number.isInteger(row) ||
    col < 0 ||
    col >= 32 ||
    row < 0 ||
    w !== 16 ||
    h !== 12 ||
    r !== Math.fround((col * 8) / 255) ||
    g !== Math.fround((row * 8) / 255) ||
    b !== 1 ||
    a !== 1
  )
    return -1;
  return row * 32 + col;
}

type Placed = {
  canvases: Pick<ResolvedCanvas, "role" | "attached" | "xform" | "modulate">[];
  items: Pick<
    ResolvedItem,
    | "visible"
    | "visibility_layer"
    | "parent"
    | "xform"
    | "modulate"
    | "self_modulate"
    | "commands"
  >[];
};

// The rectangle names the counter only where nothing else moves, tints or hides it.
function commandsOf(
  { canvases, items }: Placed,
  cullMask: number,
): ResolvedCommand[] {
  assert.equal(canvases.length, 1);
  assert.equal(items.length, 1);
  const [canvas] = canvases;
  const [item] = items;
  assert.ok(canvas.role === "root" && canvas.attached && item.visible);
  assert.notEqual(item.visibility_layer & cullMask, 0);
  assert.equal(item.parent?.kind, "canvas");
  for (const { xform } of [canvas, item])
    assert.deepEqual(xform, [1, 0, 0, 1, 0, 0]);
  for (const color of [canvas.modulate, item.modulate, item.self_modulate])
    assert.deepEqual(color, [1, 1, 1, 1]);
  return item.commands;
}

function check(draws: Draw[], records: Publication[]) {
  const counts = phases.map((phase) => ({
    phase,
    written: 0,
    drawn: 0,
    published: 0,
    mismatches: 0,
  }));
  const errors: string[] = [];
  const byFrame = new Map<number, number>();
  let lastFrame = 0;
  for (const { frame, commands } of records) {
    if (!Number.isSafeInteger(frame) || frame <= lastFrame)
      errors.push(`Repeated or unordered transaction at frame ${frame}`);
    lastFrame = frame;
    const value = rectangle(commands);
    if (value < 1 || value > changes * phases.length)
      errors.push(`Invalid or mixed rectangle at frame ${frame}`);
    byFrame.set(frame, value);
  }

  lastFrame = 0;
  let previous = 0;
  let index = 0;
  for (const { frame, phase, writes, pixels } of draws) {
    if (!Number.isSafeInteger(frame) || frame <= lastFrame)
      errors.push(`Repeated or unordered draw at frame ${frame}`);
    lastFrame = frame;
    if (phase === phases[index + 1] && index + 1 < phases.length) index++;
    if (
      phase !== phases[index] ||
      !Number.isInteger(writes) ||
      writes < 0 ||
      (phase !== "physics_process" && writes > 1)
    )
      errors.push(`Invalid phase or write count at frame ${frame}`);
    const count = counts[index];
    count.written += writes;
    // Only the readback identifies this draw. Multiple physics ticks can share it.
    if (
      !Number.isInteger(pixels) ||
      pixels < 1 ||
      pixels > (index + 1) * changes ||
      (writes
        ? pixels <= previous || pixels <= index * changes
        : pixels !== previous)
    )
      errors.push(
        `${phase} frame ${frame}: ${writes} writes, pixels ${previous} -> ${pixels}`,
      );
    if (pixels !== previous) count.drawn++;
    const value = byFrame.get(frame);
    if (value !== undefined) {
      byFrame.delete(frame);
      count.published++;
      if (value !== pixels) {
        count.mismatches++;
        errors.push(
          `${phase} frame ${frame}: published ${value}, drawn ${pixels}`,
        );
      }
    } else if (pixels !== previous) {
      errors.push(`${phase} frame ${frame}: missing publication for ${pixels}`);
    }
    previous = pixels;
    if (count.written === changes && pixels !== (index + 1) * changes)
      errors.push(`${phase} did not reach its final value`);
  }
  for (const count of counts) {
    if (count.written !== changes || !count.drawn)
      errors.push(`${count.phase}: incomplete phase`);
  }
  for (const frame of byFrame.keys())
    errors.push(`No draw for transaction ${frame}`);
  return { counts, errors };
}

function selfTest() {
  function rect(value: number): ResolvedCommand {
    const x = value % 32;
    const y = value >> 5;
    return {
      op: "add_rect",
      rect: [16 * x, 12 * y, 16, 12],
      color: [Math.fround((8 * x) / 255), Math.fround((8 * y) / 255), 1, 1],
    };
  }
  const draws = Array.from({ length: phases.length * changes }, (_, i) => ({
    frame: i + 1,
    phase: phases[Math.floor(i / changes)],
    writes: 1,
    pixels: i + 1,
  }));
  const records = draws.map(({ frame, pixels }) => ({
    frame,
    commands: [rect(pixels)],
  }));
  assert.deepEqual(check(draws, records).errors, []);
  const tests: Record<string, (d: Draw[], r: Publication[]) => void> = {
    late: (_, r) => {
      r[1].commands = [rect(1)];
    },
    early: (_, r) => {
      r[1].commands = [rect(3)];
    },
    missing: (_, r) => {
      r.splice(1, 1);
    },
    mixed: (_, r) => {
      r[1].commands[0].color = rect(1).color;
    },
    stalled: (d, r) => {
      for (let i = changes; i < changes * 2; i++) {
        d[i].pixels = changes;
        r[i].commands = [rect(changes)];
      }
    },
  };
  for (const [name, corrupt] of Object.entries(tests)) {
    const d = structuredClone(draws);
    const r = structuredClone(records);
    corrupt(d, r);
    const { errors } = check(d, r);
    assert.ok(errors.length, `accepted ${name}`);
    console.log(`Rejected ${name}: ${errors[0]}`);
  }
  const white: [number, number, number, number] = [1, 1, 1, 1];
  const placed = (x: number, tint = white, layer = 1): Placed => ({
    canvases: [
      {
        role: "root",
        attached: true,
        xform: [1, 0, 0, 1, 0, 0],
        modulate: white,
      },
    ],
    items: [
      {
        visible: true,
        visibility_layer: layer,
        parent: { kind: "canvas", id: 1 },
        xform: [1, 0, 0, 1, x, 0],
        modulate: tint,
        self_modulate: white,
        commands: [rect(2)],
      },
    ],
  });
  assert.equal(rectangle(commandsOf(placed(0), 1)), 2);
  assert.throws(() => commandsOf(placed(16), 1), "accepted a moved item");
  assert.throws(
    () => commandsOf(placed(0, [1, 0, 1, 1]), 1),
    "accepted a tint",
  );
  assert.throws(() => commandsOf(placed(0, white, 0), 1), "accepted no layer");
  assert.throws(() => commandsOf(placed(0), 2), "accepted a masked layer");
  console.log("Rejected moved, tinted and hidden items");
}

function main(dir: string, expectEarly: boolean) {
  const draws = readFileSync(join(dir, "draws.jsonl"), "utf8")
    .trim()
    .split("\n")
    .map((line) => JSON.parse(line) as Draw);
  const recording = readFileSync(join(dir, "record.bin"));
  const session = decodeRecording(recording).records[0].meta;
  assert.ok(session.type === "session");
  const { transactions } = resolveRecording(recording);
  const records = transactions.map(({ frame, state }) => {
    if (state.status !== "ok" || state.unsupported.length)
      throw new Error(`Expected a supported state at frame ${frame}`);
    const { canvas_cull_mask } = state.root_view ?? session.viewport;
    return { frame, commands: commandsOf(state, canvas_cull_mask) };
  });
  const report = check(draws, records);
  writeFileSync(
    join(dir, "report.json"),
    `${JSON.stringify(report, null, 2)}\n`,
  );
  console.table(report.counts);
  if (expectEarly) {
    const preDraw = report.counts.find((c) => c.phase === "frame_pre_draw");
    // Every mismatch contributes one error. Reject unrelated failures too.
    if (preDraw?.mismatches && preDraw.mismatches === report.errors.length) {
      console.log(`Caught early publication: ${report.errors[0]}`);
      return;
    }
    console.error("Expected mismatches only in frame_pre_draw");
    process.exitCode = 1;
  }
  if (report.errors.length) {
    console.error(report.errors[0]);
    process.exitCode = 1;
  }
}

if (process.argv[2] === "--self-test") selfTest();
else main(process.argv[2], process.argv[3] === "--expect-early");

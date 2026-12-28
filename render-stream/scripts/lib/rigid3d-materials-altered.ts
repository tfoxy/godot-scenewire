// Shows that each check of the second rigid3d scene refuses a real run with one
// thing wrong in it.
//
//   pnpm exec tsx --conditions=development \
//     render-stream/scripts/lib/rigid3d-materials-altered.ts RUN_DIR... OUT
//
// It needs the folders of a real run of the material scene that passed, which
// are not in the repository: each RUN_DIR holds leg folders (the ones with a
// leg.json), and together they must hold direct, local-reference, delay,
// late-join, retire and no-send. It only reads them. OUT must be new or empty.
// First every leg is copied unaltered and judged, and must pass. Then each
// alteration is made in a copy of its own, judged by the same command as a real
// leg, and must exit non-zero with its own check saying fail for the reason the
// alteration was made for. One line is printed per copy; the exit status is 1 if
// anything is not so.
//
// An alteration keeps the other records consistent with the file it changes:
// the driver's picture hashes, and the byte offsets into a receiver's journal.
import { spawnSync } from "node:child_process";
import { existsSync } from "node:fs";
import { cp, mkdir, readdir, readFile, writeFile } from "node:fs/promises";
import { basename, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import sharp from "../../../packages/browser-harness/src/sharp";
import {
  type CheckReport,
  HEIGHT,
  hudContains,
  readPng,
  WIDTH,
} from "./rigid3d-checks";
import {
  drawMaterials,
  type MaterialsScene,
  type MaterialsState,
  materialsModel,
  materialsScene,
  scoreMaterials,
} from "./rigid3d-materials-model";

// A journal row, of which only the fields an alteration reads are named.
// biome-ignore lint/suspicious/noExplicitAny: journal rows are open records.
type Row = Record<string, any>;

interface Line {
  text: string;
  /** Its place in the file that was read; a new line has none. */
  origin?: number;
}

const readLines = async (path: string): Promise<Line[]> =>
  (await readFile(path, "utf8"))
    .split(/(?<=\n)/)
    .map((text, origin) => ({ text, origin }));
const writeLines = (path: string, lines: Line[]) =>
  writeFile(path, lines.map((l) => l.text).join(""));
const parse = (line: Line): Row => JSON.parse(line.text);
const serialized = (row: Row) => `${JSON.stringify(row)}\n`;

const renumber = (lines: Line[]) => {
  for (const [i, line] of lines.entries())
    line.text = line.text.replace(/"ordinal":\s*\d+/, `"ordinal":${i + 1}`);
};

/** Each line's end, as a byte offset. */
function ends(lines: Line[]): number[] {
  let at = 0;
  return lines.map((line) => {
    at += Buffer.byteLength(line.text);
    return at;
  });
}

/**
 * Edits a receiver's journal, keeps its ordinals contiguous, and moves every
 * recorded offset into it to the same line boundary.
 */
async function editReceiver(
  leg: string,
  edit: (lines: Line[]) => void,
): Promise<void> {
  const path = join(leg, "receiver", "observations.jsonl");
  const lines = await readLines(path);
  const before = ends(lines);
  edit(lines);
  renumber(lines);
  await writeLines(path, lines);
  const after = ends(lines);
  const moved = new Map<number, number>();
  for (const [i, line] of lines.entries())
    if (line.origin !== undefined) moved.set(line.origin, after[i]);
  // The new offset keeps before it every line that was before the old one, also
  // when the last of them has moved earlier.
  const offset = (old: number) => {
    let line = -1;
    let end = 0;
    while (line + 1 < before.length && before[line + 1] <= old)
      end = Math.max(end, moved.get(++line)!);
    return line < 0 ? old : end + (old - before[line]);
  };
  for (const name of ["driver.jsonl", "relay.jsonl"]) {
    const journal = join(leg, name);
    if (!existsSync(journal)) continue;
    const text = await readFile(journal, "utf8");
    await writeFile(
      journal,
      text.replace(
        /("journal_offset":\s*)(\d+)/g,
        (_, key, value) => `${key}${offset(Number(value))}`,
      ),
    );
  }
}

/** Replaces the line of the one row `wanted` picks. */
function change(
  lines: Line[],
  wanted: (row: Row) => boolean,
  alter: (row: Row) => void,
  what: string,
): void {
  let found = 0;
  for (const line of lines) {
    const row = parse(line);
    if (!wanted(row)) continue;
    alter(row);
    line.text = serialized(row);
    found++;
  }
  if (!found) throw new Error(`no ${what} to alter`);
}

async function editJournal(
  path: string,
  edit: (lines: Line[]) => void,
): Promise<void> {
  const lines = await readLines(path);
  edit(lines);
  await writeLines(path, lines);
}

const STATES: MaterialsState[] = ["0", "1", "2", "3", "4"];
const writePng = async (path: string, pixels: Uint8Array) =>
  writeFile(
    path,
    await sharp(Buffer.from(pixels), {
      raw: { width: WIDTH, height: HEIGHT, channels: 4 },
    })
      .png()
      .toBuffer(),
  );

async function picture(path: string) {
  const read = await readPng(path);
  if (!read) throw new Error(`cannot read ${path}`);
  return read;
}

/**
 * Repaints a receiver's pictures of `states` (the one `only` names, if given):
 * the pixels where the altered drawing differs from the true one. The driver's
 * hash of each repainted picture is replaced with the new one.
 */
async function repaint(
  leg: string,
  states: MaterialsState[],
  alter: (state: MaterialsState) => Uint8Array,
  only?: { receiver: string; seq: number },
): Promise<void> {
  const receiver = only?.receiver ?? "receiver";
  const directory = join(leg, receiver);
  const models = STATES.map((s) => [s, materialsModel(s)] as const);
  const altered = new Map<
    string,
    { pixels: Uint8Array; hashes: [string, string] }
  >();
  const hashes = new Map<number, [string, string]>();
  let count = 0;
  for (const name of await readdir(directory)) {
    const seq = Number(/^draw-\d+-(\d+)\.png$/.exec(name)?.[1]);
    if (!seq || (only && seq !== only.seq)) continue;
    const path = join(directory, name);
    const real = await picture(path);
    const state = models.find(
      ([, model]) => scoreMaterials(real, model).verdict === "pass",
    )?.[0];
    if (!state || !states.includes(state)) continue;
    // The pictures of one state are mostly the same file.
    let result = altered.get(real.sha256);
    if (!result) {
      const truth = drawMaterials(materialsScene(state)).pixels;
      const wrong = alter(state);
      const pixels = Uint8Array.from(real.data);
      for (let i = 0; i < pixels.length; i += 4)
        if ([0, 1, 2, 3].some((c) => truth[i + c] !== wrong[i + c]))
          pixels.set(wrong.subarray(i, i + 4), i);
      await writePng(path, pixels);
      result = {
        pixels,
        hashes: [real.sha256, (await picture(path)).sha256],
      };
      altered.set(real.sha256, result);
    } else await writePng(path, result.pixels);
    hashes.set(seq, result.hashes);
    count++;
  }
  if (!count) throw new Error(`no picture of ${receiver} to repaint`);
  const driver = join(
    leg,
    receiver === "receiver"
      ? "driver.jsonl"
      : "receiver-2/observer-driver.jsonl",
  );
  if (!existsSync(driver)) return;
  await editJournal(driver, (lines) => {
    for (const line of lines) {
      const row = parse(line);
      const pair = hashes.get(row.ready?.seq);
      if (!pair || row.ready.run !== receiver || row.png_sha256 !== pair[0])
        continue;
      line.text = line.text.replace(pair[0], pair[1]);
    }
  });
}

const drawn = (scene: MaterialsScene) => drawMaterials(scene).pixels;

const onObjects = (
  state: MaterialsState,
  alter: (scene: MaterialsScene) => Partial<MaterialsScene>,
) => {
  const scene = materialsScene(state);
  return drawn({ ...scene, ...alter(scene) });
};

/** A's texture upside down, B's as it is. */
function flippedOnA(state: MaterialsState): Uint8Array {
  const scene = materialsScene(state);
  const only = (name: string) => scene.objects.filter((o) => o.name === name);
  const a = drawMaterials({
    ...scene,
    objects: only("A"),
    texture: [...scene.texture].reverse(),
  });
  const pixels = Uint8Array.from(drawn({ ...scene, objects: only("B") }));
  for (const [i, object] of a.drawn.entries())
    if (object === "A") pixels.set(a.pixels.subarray(i * 4, i * 4 + 4), i * 4);
  return pixels;
}

const isT = (row: Row, hash: string) => row.hash === hash;

/** T's hash: the payload the host log pins second. */
async function textureHash(leg: string): Promise<string> {
  const rows = (await readLines(join(leg, "host-resources.jsonl"))).map(parse);
  const pins = rows.filter((r) => r.op === "pin").map((r) => r.hash as string);
  if (pins.length !== 2) throw new Error(`expected pins of P and T`);
  return pins[1];
}

const hostRows = async (leg: string) =>
  (await readLines(join(leg, "host", "host.jsonl"))).map(parse);

async function requestedTwice(leg: string): Promise<void> {
  const hash = await textureHash(leg);
  await editReceiver(leg, (lines) => {
    const rows = lines.map(parse);
    const first = rows.find((r) => r.event === "fetched" && isT(r, hash));
    // The last picture that uses T.
    const at = rows
      .map(
        (r) =>
          r.event === "draw" && r.objects.some((o: Row) => o.texture === hash),
      )
      .lastIndexOf(true);
    if (!first || at < 0) throw new Error("no fetch of T or later picture");
    const later = rows[at];
    if (later.seq <= first.seq) throw new Error("no later picture uses T");
    const again: Row = { ...first };
    for (const key of Object.keys(first))
      if (key in later && key !== "event") again[key] = later[key];
    lines.splice(at, 0, { text: serialized(again) });
  });
}

/**
 * One waiting frame for T, from before the relay let T go, as the receiver
 * records one that differs: the last complete picture with `alter` applied.
 */
async function waitingFrame(
  leg: string,
  alter: (pixels: Uint8Array) => void,
): Promise<void> {
  const hash = await textureHash(leg);
  const journal = (
    await readLines(join(leg, "receiver", "observations.jsonl"))
  ).map(parse);
  const waiting = journal.find(
    (r) => r.event === "waiting" && r.hashes.includes(hash),
  );
  if (!waiting) throw new Error("no wait for T");
  const complete = journal
    .filter(
      (r) =>
        r.event === "ack_sent" &&
        r.stage === "submitted" &&
        r.ordinal < waiting.ordinal,
    )
    .at(-1);
  if (!complete) throw new Error("no complete picture before the wait");
  const directory = join(leg, "receiver");
  const name = `${waiting.generation}-${waiting.seq}.png`;
  const kept = join(directory, `waiting-complete-${name}`);
  const differs = join(directory, `waiting-differs-${name}`);
  const real = await picture(
    join(directory, `draw-${complete.generation}-${complete.seq}.png`),
  );
  await writePng(kept, real.data as Uint8Array);
  const pixels = Uint8Array.from(real.data);
  alter(pixels);
  await writePng(differs, pixels);
  const release = (await readLines(join(leg, "relay.jsonl")))
    .map(parse)
    .find((r) => r.event === "release");
  if (!release) throw new Error("the relay never let T go");
  const offsets = ends(
    await readLines(join(leg, "receiver", "observations.jsonl")),
  );
  const frames = journal.filter(
    (r, i) =>
      r.event === "waiting_frame" &&
      r.seq === waiting.seq &&
      offsets[i] <= release.journal_offset,
  );
  const frame = frames[Math.floor(frames.length / 2)];
  if (!frame) throw new Error("no waiting frame before the release");
  await editReceiver(leg, (lines) =>
    change(
      lines,
      (r) => r.ordinal === frame.ordinal,
      (r) => {
        r.same = false;
        r.png = differs;
        r.complete_png = kept;
      },
      "waiting frame",
    ),
  );
}

/** The new state's HUD over the old 3D picture. */
function newHud(pixels: Uint8Array): void {
  const next = drawn(materialsScene("1"));
  for (let y = 0; y < HEIGHT; y++)
    for (let x = 0; x < WIDTH; x++)
      if (hudContains(x + 0.5, y + 0.5)) {
        const i = (y * WIDTH + x) * 4;
        pixels.set(next.subarray(i, i + 4), i);
      }
}

/** The old HUD, with A of the new state drawn flat where T belongs. */
function flatStandIn(pixels: Uint8Array): void {
  const scene = materialsScene("1");
  const flat = drawMaterials({
    ...scene,
    objects: scene.objects.map((o) => ({ ...o, textured: false })),
  });
  for (const [i, object] of flat.drawn.entries())
    if (object === "A")
      pixels.set(flat.pixels.subarray(i * 4, i * 4 + 4), i * 4);
}

/**
 * Gives the host's retire row of T another frame and puts it before the row
 * `place` names, or at the end. `place` sees the other rows.
 */
async function moveRetire(
  leg: string,
  place: (rows: Row[]) => { frame: number; before: number },
): Promise<void> {
  const hash = await textureHash(leg);
  await editJournal(join(leg, "host-resources.jsonl"), (lines) => {
    const from = lines.findIndex((l) => {
      const row = parse(l);
      return row.op === "retire" && isT(row, hash);
    });
    if (from < 0) throw new Error("T was never retired");
    const [line] = lines.splice(from, 1);
    const { frame, before } = place(lines.map(parse));
    line.text = serialized({ ...parse(line), frame });
    lines.splice(before < 0 ? lines.length : before, 0, line);
    renumber(lines);
  });
}

/** T let go a frame early, while the last picture sent still uses it. */
async function retiredEarly(leg: string): Promise<void> {
  const hash = await textureHash(leg);
  const retire = (await readLines(join(leg, "host-resources.jsonl")))
    .map(parse)
    .find((r) => r.op === "retire" && isT(r, hash));
  if (!retire) throw new Error("T was never retired");
  const frame = retire.frame - 1;
  await moveRetire(leg, (rows) => ({
    frame,
    before: rows.findIndex((r) => r.frame > frame),
  }));
}

/** T kept until just before the runner's probe asks for it. */
async function retiredLate(leg: string): Promise<void> {
  const hash = await textureHash(leg);
  await moveRetire(leg, (rows) => {
    const before = rows.findIndex(
      (r) => r.op === "http-get" && isT(r, hash) && r.status === 404,
    );
    if (before < 0) throw new Error("no probe of T on the host log");
    return { frame: rows[before].frame, before };
  });
}

/**
 * The `applied` of the picture that waited for T, sent as the wait opens: in
 * the receiver's journal after `waiting`, at the host after `received`.
 */
async function appliedEarly(leg: string): Promise<void> {
  const hash = await textureHash(leg);
  const journal = (
    await readLines(join(leg, "receiver", "observations.jsonl"))
  ).map(parse);
  const waiting = journal.find(
    (r) => r.event === "waiting" && r.hashes.includes(hash),
  );
  if (!waiting) throw new Error("no wait for T");
  const applied = (row: Row, event: string) =>
    row.event === event && row.seq === waiting.seq && row.stage === "applied";
  const move = (
    lines: Line[],
    wanted: (row: Row) => boolean,
    after: (row: Row) => boolean,
    alter: (row: Row, previous: Row) => Row,
  ) => {
    const from = lines.findIndex((l) => wanted(parse(l)));
    if (from < 0) throw new Error("no apply of the waited picture");
    const [line] = lines.splice(from, 1);
    const to = lines.findIndex((l) => after(parse(l)));
    if (to < 0) throw new Error("no place for the early apply");
    line.text = serialized(alter(parse(line), parse(lines[to])));
    lines.splice(to + 1, 0, line);
  };
  await editReceiver(leg, (lines) =>
    move(
      lines,
      (r) => applied(r, "ack_sent"),
      (r) => r.event === "waiting" && r.seq === waiting.seq,
      (row) => ({
        ...row,
        observer_us: waiting.observer_us,
        sent_us: waiting.observer_us,
        process_frame: waiting.process_frame,
      }),
    ),
  );
  await editJournal(join(leg, "tap", "live-1.jsonl"), (lines) =>
    move(
      lines,
      (r) => applied(r, "ack"),
      (r) =>
        r.event === "ack" && r.seq === waiting.seq && r.stage === "received",
      (row, received) => ({
        ...row,
        frame: received.frame,
        t_us: received.t_us,
        receiver_t_us: waiting.observer_us,
      }),
    ),
  );
}

/** T registered on the 2D side, in a leg that never draws it. */
async function registeredOnThe2DSide(
  leg: string,
  legs: Map<string, string>,
): Promise<void> {
  const hash = await textureHash(legs.get("direct")!);
  await editJournal(join(leg, "host-resources.jsonl"), (lines) => {
    const last = parse(lines.at(-1)!);
    for (const op of ["texture_2d_create", "pin"])
      lines.push({
        text: serialized({ ...last, op, hash, status: null }),
      });
    renumber(lines);
  });
}

async function droppedAtState3(leg: string): Promise<void> {
  const hash = await textureHash(leg);
  const host = await hostRows(leg);
  const state = host.find((r) => r.event === "state" && r.scene_state === "3");
  const sample = host.find(
    (r) => r.event === "sample" && r.version === state?.version,
  );
  if (!sample) throw new Error("no captured frame in state 3");
  await moveRetire(leg, (rows) => ({
    frame: sample.frame,
    before: rows.findIndex((r) => r.frame > sample.frame),
  }));
  // State 3: B alone, textured.
  await editReceiver(leg, (lines) =>
    change(
      lines,
      (r) =>
        r.event === "live" &&
        r.objects.length === 1 &&
        r.objects[0].texture === hash,
      (r) => {
        r.live_textures = [];
        for (const object of r.live_objects) {
          object.texture = "";
          object.texture_id = null;
        }
      },
      "live row of state 3",
    ),
  );
}

async function stillServed(leg: string): Promise<void> {
  const hash = await textureHash(leg);
  await editJournal(join(leg, "host-resources.jsonl"), (lines) => {
    const at = lines.findIndex((l) => {
      const row = parse(l);
      return row.op === "retire" && isT(row, hash);
    });
    if (at < 0) throw new Error("T was never retired");
    lines.splice(at, 1);
    change(
      lines,
      (r) => r.op === "http-get" && isT(r, hash) && r.status === 404,
      (r) => {
        r.status = 200;
      },
      "404 for T",
    );
    renumber(lines);
  });
  await editJournal(join(leg, "probe.jsonl"), (lines) =>
    change(
      lines,
      (r) => isT(r, hash),
      (r) => {
        r.status = 200;
      },
      "probe of T",
    ),
  );
}

/** Both rows of the second press name A, at the block its hole is in. */
async function holeClickOnA(leg: string): Promise<void> {
  const press = (await hostRows(leg)).filter(
    (r) => r.event === "pick" && r.pressed === true,
  )[1];
  if (!press) throw new Error("no second press");
  await editJournal(join(leg, "host", "host.jsonl"), (lines) =>
    change(
      lines,
      (r) =>
        r.event === "pick" &&
        r.position[0] === press.position[0] &&
        r.physics_frame === press.physics_frame,
      (r) => {
        r.recipient = "A";
        r.column = 2;
        r.row = 1;
      },
      "pick through the hole",
    ),
  );
}

async function oneBlockInJoiner(leg: string): Promise<void> {
  const ready = (await readLines(join(leg, "receiver-2", "observations.jsonl")))
    .map(parse)
    .find((r) => r.event === "ready");
  if (!ready) throw new Error("the second receiver has no complete picture");
  await repaint(
    leg,
    ["2"],
    (state) =>
      onObjects(state, ({ texture }) => ({
        texture: texture.map((row, y) =>
          row.map((texel, x) => (x || y ? texel : [0, 0, 0, 255])),
        ),
      })),
    { receiver: "receiver-2", seq: ready.seq },
  );
}

interface Alteration {
  item: number;
  leg: string;
  name: string;
  /** One of these has to say fail, */
  own: string[];
  /** with a reason that says what was altered. */
  reason: RegExp;
  /** `legs` are the real run's, for what the altered one does not hold. */
  alter: (leg: string, legs: Map<string, string>) => Promise<void>;
}

/** A region check's words for a receiver picture that is wrong there. */
const inRegion = (region: string) =>
  new RegExp(`^receiver .*: \\d+ counted pixels differ in region ${region}$`);
const retiredAway = (state: string) =>
  new RegExp(
    `^T was retired at frame \\d+, not at frame \\d+, where the first picture of state ${state} was sent$`,
  );
const DIFFERS_IN_WAIT = /differs from the last complete picture$/;

const ALTERATIONS: Alteration[] = [
  {
    item: 1,
    leg: "direct",
    name: "T requested twice",
    own: ["resource-requests"],
    reason: /^receiver requested T 2 times$/,
    alter: requestedTwice,
  },
  {
    item: 2,
    leg: "delay",
    name: "new HUD over the old picture while waiting",
    own: ["waiting-frames"],
    reason: DIFFERS_IN_WAIT,
    alter: (leg) => waitingFrame(leg, newHud),
  },
  {
    item: 3,
    leg: "delay",
    name: "T drawn as flat color during the hold",
    own: ["waiting-frames"],
    reason: DIFFERS_IN_WAIT,
    alter: (leg) => waitingFrame(leg, flatStandIn),
  },
  {
    item: 4,
    leg: "direct",
    name: "holes filled",
    own: ["holes"],
    reason: inRegion("holes"),
    alter: (leg) =>
      repaint(leg, ["1", "2", "3"], (state) =>
        onObjects(state, ({ texture }) => ({
          texture: texture.map((row) => row.map(([r, g, b]) => [r, g, b, 255])),
        })),
      ),
  },
  {
    item: 5,
    leg: "direct",
    name: "texture upside down on A",
    own: ["object-a"],
    reason: inRegion("A"),
    alter: (leg) => repaint(leg, ["1", "2"], flippedOnA),
  },
  {
    item: 6,
    leg: "direct",
    name: "colors of A and B swapped",
    own: ["object-a", "object-b"],
    reason: inRegion("[AB]"),
    alter: (leg) =>
      repaint(leg, ["0", "1", "2"], (state) =>
        onObjects(state, ({ objects: [a, b] }) => ({
          objects: [
            { ...a, color: b.color },
            { ...b, color: a.color },
          ],
        })),
      ),
  },
  {
    item: 7,
    leg: "direct",
    name: "T dropped at state 3",
    own: ["live-resources"],
    reason: /^receiver picture \d+, state 3: live textures are not exactly T$/,
    alter: droppedAtState3,
  },
  {
    item: 8,
    leg: "direct",
    name: "T still served at state 4",
    own: ["live-resources"],
    reason: /^T is still served after state 4$/,
    alter: stillServed,
  },
  {
    item: 9,
    leg: "late-join",
    name: "one block different in the late joiner",
    own: ["late-join"],
    reason: /^\d+ counted pixels differ: /,
    alter: oneBlockInJoiner,
  },
  {
    item: 10,
    leg: "direct",
    name: "click through the hole hits A",
    own: ["hole-click"],
    reason: /hit A here and B in the local reference$/,
    alter: holeClickOnA,
  },
  // Beyond the plan's ten.
  {
    item: 11,
    leg: "delay",
    name: "T drawn as flat color in the finished state 1 picture",
    own: ["object-a"],
    reason: inRegion("A"),
    alter: (leg) =>
      repaint(leg, ["1"], (state) =>
        onObjects(state, ({ objects }) => ({
          objects: objects.map((o) => ({ ...o, textured: false })),
        })),
      ),
  },
  {
    item: 12,
    leg: "retire",
    name: "T retired before state R was sent",
    own: ["live-resources"],
    reason: retiredAway("R"),
    alter: retiredEarly,
  },
  {
    item: 13,
    leg: "direct",
    name: "T retired long after state 4 was sent",
    own: ["live-resources"],
    reason: retiredAway("4"),
    alter: retiredLate,
  },
  {
    item: 14,
    leg: "delay",
    name: "applied before T was fetched",
    own: ["resource-requests"],
    reason:
      /^receiver picture \d+ has a (waiting_frame|fetched) row outside its wait$/,
    alter: appliedEarly,
  },
  {
    item: 15,
    leg: "no-send",
    name: "T on the 2D side",
    own: ["live-resources"],
    reason: /^the 2D side names T \(texture_2d_create at frame \d+\)$/,
    alter: registeredOnThe2DSide,
  },
];

/** The legs under the given run folders, by name. */
async function findLegs(runs: string[]): Promise<Map<string, string>> {
  const legs = new Map<string, string>();
  for (const run of runs)
    for (const entry of await readdir(run, { withFileTypes: true })) {
      const path = join(run, entry.name);
      if (!entry.isDirectory() || !existsSync(join(path, "leg.json"))) continue;
      if (legs.has(entry.name)) throw new Error(`two legs ${entry.name}`);
      legs.set(entry.name, path);
    }
  return legs;
}

/** A copy of a leg without what an earlier judgement or seal left in it. */
const copyLeg = (from: string, to: string) =>
  cp(from, to, {
    recursive: true,
    filter: (source) =>
      !["check.json", "check.log", "manifest.sha256"].includes(
        basename(source),
      ),
  });

/** The judge, run as the runner runs it on a real leg. */
async function judge(leg: string, directory: string) {
  const run = spawnSync(
    process.execPath,
    [
      ...process.execArgv,
      fileURLToPath(new URL("./rigid3d-checks.ts", import.meta.url)),
      "check",
      "--scene",
      "materials",
      leg,
      directory,
    ],
    { encoding: "utf8", maxBuffer: 16 * 1024 * 1024 },
  );
  await writeFile(join(directory, "check.log"), run.stdout + run.stderr);
  const report = JSON.parse(
    await readFile(join(directory, "check.json"), "utf8"),
  ) as CheckReport;
  return {
    status: run.status,
    checks: new Map(report.checks.map((c) => [c.name, c])),
  };
}

async function main(): Promise<void> {
  const args = process.argv.slice(2).map((path) => resolve(path));
  const out = args.pop();
  if (!out || !args.length) {
    console.error("usage: rigid3d-materials-altered.ts RUN_DIR... OUT");
    process.exitCode = 2;
    return;
  }
  await mkdir(out, { recursive: true });
  if ((await readdir(out)).length) throw new Error(`${out} is not empty`);
  const legs = await findLegs(args);
  for (const { leg } of [...ALTERATIONS, { leg: "local-reference" }])
    if (!legs.has(leg)) throw new Error(`no leg ${leg} in the run folders`);

  let wrong = 0;
  const plain = join(out, "unaltered");
  for (const [leg, path] of legs) await copyLeg(path, join(plain, leg));
  const unaltered = new Map<string, Awaited<ReturnType<typeof judge>>>();
  for (const leg of legs.keys()) {
    const result = await judge(leg, join(plain, leg));
    unaltered.set(leg, result);
    const bad = [...result.checks.values()].filter((c) => c.verdict !== "pass");
    if (result.status !== 0 || bad.length) wrong++;
    console.log(
      `${result.status === 0 && !bad.length ? "ok" : "NOT OK"} unaltered ${leg}: exit ${result.status}, ${result.checks.size} checks${bad.map((c) => `, ${c.name} ${c.verdict}: ${c.reason}`).join("")}`,
    );
  }

  for (const { item, leg, name, own, reason, alter } of ALTERATIONS) {
    const root = join(out, `item-${item}`);
    await copyLeg(legs.get(leg)!, join(root, leg));
    // Leg direct is compared with this one.
    if (leg === "direct")
      await copyLeg(
        legs.get("local-reference")!,
        join(root, "local-reference"),
      );
    await alter(join(root, leg), legs);
    const result = await judge(leg, join(root, leg));
    const caught = own.flatMap((check) => {
      const found = result.checks.get(check);
      return found?.verdict === "fail" && reason.test(found.reason)
        ? [found]
        : [];
    });
    const ok = result.status !== 0 && caught.length > 0;
    if (!ok) wrong++;
    const before = unaltered.get(leg)!.checks;
    const changed = [...new Set([...before.keys(), ...result.checks.keys()])]
      .filter((check) => !caught.some((c) => c.name === check))
      .flatMap((check) => {
        const verdict = result.checks.get(check)?.verdict;
        return verdict === before.get(check)?.verdict
          ? []
          : [`${check} ${verdict ?? "not run"}`];
      });
    const line = caught.length
      ? caught.map((c) => `${c.name} fail: ${c.reason}`).join(" | ")
      : `${own.join(" or ")} did not fail for ${reason}; ${[
          ...result.checks.values(),
        ]
          .filter((c) => c.verdict !== "pass")
          .map((c) => `${c.name} ${c.verdict}: ${c.reason}`)
          .join(" | ")}`;
    console.log(
      `${ok ? "ok" : "NOT OK"} item ${item} (${leg}, ${name}): exit ${result.status}; ${line}; also changed: ${changed.join(", ") || "none"}`,
    );
  }
  process.exitCode = wrong ? 1 : 0;
}

await main();

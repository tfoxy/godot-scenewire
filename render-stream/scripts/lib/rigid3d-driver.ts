// Receiver-side input gate. Its only scene evidence is the receiver journal and PNGs.
import { createHash } from "node:crypto";
import {
  appendFileSync,
  closeSync,
  existsSync,
  fstatSync,
  lstatSync,
  openSync,
  readFileSync,
  readSync,
  watch,
} from "node:fs";
import { dirname, resolve } from "node:path";
import { pathToFileURL } from "node:url";
import { RawTrack, TRACK_SUBPROTOCOL } from "./raw-track-client";
import {
  currentReady,
  type DriverRecord,
  type InputKind,
  isTerminal,
  type Leg,
  type Picture,
  type PictureRef,
  type Point,
  parseJsonl,
  type ReceiverRecord,
  RIGID3D_SCENE,
  readPng,
  SCENES,
  type Scene,
} from "./rigid3d-checks";

/** A scene's click gate, under the name that keeps its answers apart. */
export type Gate = Pick<Scene, "name" | "clickPictureMatches">;

export interface Journal {
  read(): ReceiverRecord[];
  // An event counter sampled before reading, so changes during a read are not lost.
  revision(): number;
  changed(revision: number, timeoutMs: number): Promise<void>;
  resumed(): boolean;
  // The last read ended inside a line. That line can revoke the current picture.
  unfinished(): boolean;
  picture(
    row: ReceiverRecord,
    cache: Map<string, boolean>,
    step: number,
    gate?: Gate,
  ): Promise<{ hash: string; pass: boolean } | undefined>;
}
export interface InputTrack {
  send(payload: string): void;
  alive(): boolean;
  close(): void;
}
export interface DriverOptions {
  plan: "clicks" | "observe" | "no-send";
  /** The scene and the leg of it to play; without one, a rigid3d click leg. */
  played?: { scene: Scene; leg: Leg };
  firstSeq?: number;
  sabotage?: "center-stuck";
  pauseAfter?: number;
  transitionMs?: number;
  legMs?: number;
}
type DriverResult = "complete" | "stopped" | "inconclusive";

function ref(row: ReceiverRecord): PictureRef {
  if (
    !row.run ||
    row.generation === undefined ||
    !row.stream_id ||
    row.seq === undefined
  )
    throw new Error("incomplete ready identity");
  return {
    run: row.run,
    generation: row.generation,
    stream_id: row.stream_id,
    seq: row.seq,
  };
}
function identity(row: ReceiverRecord): string {
  return JSON.stringify(ref(row));
}
function offset(rows: ReceiverRecord[]): number {
  return rows.at(-1)?.end_offset ?? 0;
}
// Two scenes can answer differently about one picture.
function gateKey(gate: Gate, step: number, hash: string): string {
  return `${gate.name}:${step}:${hash}`;
}
export async function judgeGatePicture(
  picture: Picture,
  cache: Map<string, boolean>,
  step: number,
  gate: Gate = RIGID3D_SCENE,
): Promise<{ hash: string; pass: boolean }> {
  const key = gateKey(gate, step, picture.sha256);
  let pass = cache.get(key);
  if (pass === undefined) {
    pass = gate.clickPictureMatches(picture, step);
    cache.set(key, pass);
  }
  return { hash: picture.sha256, pass };
}

class Stop extends Error {
  constructor(
    readonly result: DriverResult,
    reason: string,
  ) {
    super(reason);
  }
}

/** The same gate is exercised with an injected journal and a recording track offline. */
export async function drive(
  journal: Journal,
  openTrack: (beforeHello: () => void) => Promise<InputTrack>,
  emit: (record: DriverRecord) => void,
  options: DriverOptions,
): Promise<DriverResult> {
  const legDeadline = performance.now() + (options.legMs ?? 300_000);
  const limit = options.transitionMs ?? 60_000;
  let deadline = Math.min(legDeadline, performance.now() + limit);
  let ordinal = 0;
  let count = 0;
  let seq = 0;
  const epoch = 1;
  let track: InputTrack | undefined;
  let held: ReceiverRecord | undefined;
  const used = new Set<string>();
  const considered = new Map<string, boolean>();
  const scores = new Map<string, boolean>();
  let after = 0;
  let step = 0;
  // Rigid3d's click legs share one script, so "live" stands for any of them.
  const { scene, leg } = options.played ?? {
    scene: RIGID3D_SCENE,
    leg: "live" as const,
  };
  const { points, finalStep, pressDuringWait } = scene.script(leg);
  /** Where the press during a wait aims, while it is due. */
  let waitPress: Point | undefined;
  /** The rows on which the gate of the last send decided. */
  let gateRows: ReceiverRecord[] = [];
  const note = (event: string, details: Partial<DriverRecord> = {}) =>
    emit({ event, ordinal: ++ordinal, ...details });
  const read = () => {
    const rows = journal.read();
    const fault = rows.find(isTerminal);
    if (fault) throw new Stop("stopped", fault.reason ?? fault.event);
    if (performance.now() >= deadline)
      throw new Stop("inconclusive", "transition deadline");
    return rows;
  };
  const wait = async (revision: number) => {
    const remaining = deadline - performance.now();
    if (remaining <= 0) throw new Stop("inconclusive", "transition deadline");
    await journal.changed(revision, remaining);
  };
  const resetDeadline = () => {
    deadline = Math.min(legDeadline, performance.now() + limit);
  };
  const consider = async (row: ReceiverRecord) => {
    const key = `${step}:${identity(row)}:${row.end_offset}`;
    if (considered.has(key)) return considered.get(key);
    const result = await journal.picture(row, scores, step, scene);
    note("consider", {
      ready: ref(row),
      step,
      journal_offset: row.end_offset,
      png_sha256: result?.hash,
      verdict: result ? (result.pass ? "pass" : "fail") : "unknown",
      reason: result ? undefined : "unreadable PNG",
    });
    considered.set(key, result?.pass ?? false);
    return result?.pass;
  };
  async function ready(furtherPictures = 0): Promise<ReceiverRecord> {
    let firstMatch: ReceiverRecord | undefined;
    for (;;) {
      const revision = journal.revision();
      const rows = read();
      if (waitPress) pressOnWait(rows, waitPress);
      const row = currentReady(rows);
      if (
        row &&
        !journal.unfinished() &&
        (row.seq ?? 0) >= (options.firstSeq ?? 1) &&
        (row.end_offset ?? 0) > after &&
        !used.has(identity(row)) &&
        (await consider(row))
      ) {
        firstMatch ??= row;
        const latest = currentReady(read());
        if (
          !latest ||
          identity(latest) !== identity(row) ||
          latest.end_offset !== row.end_offset
        ) {
          note("skipped", {
            ready: ref(row),
            reason: "replacement before send",
            step,
          });
          continue;
        }
        if (furtherPictures === 0) return row;
        const firstOffset = firstMatch.end_offset ?? 0;
        const later = rows.filter(
          (r) => r.event === "ready" && (r.end_offset ?? 0) > firstOffset,
        );
        if (new Set(later.map(identity)).size >= furtherPictures) return row;
      }
      await wait(revision);
    }
  }
  function send(
    kind: InputKind,
    row?: ReceiverRecord,
    position?: Point,
  ): boolean {
    const rows = read();
    gateRows = rows;
    if (!track?.alive()) throw new Stop("inconclusive", "input track closed");
    const now = currentReady(rows);
    const same = now && row && identity(now) === identity(row);
    // A release is always due; a move or a press waits for a whole journal.
    if (
      (kind === "move" || kind === "down") &&
      (!same || now.end_offset !== row.end_offset || journal.unfinished())
    )
      return false;
    if (kind === "down" && row) used.add(identity(row));
    const reason = kind === "up" && !same ? "superseded" : undefined;
    if (reason && row)
      note("superseded", {
        ready: ref(row),
        step,
        journal_offset: offset(rows),
        reason,
      });
    const record = {
      event: kind === "move" ? "mouse_motion" : "mouse_button",
      position,
      button_mask: kind === "down" ? 1 : 0,
      ...(kind === "move" ? {} : { button_index: 1, pressed: kind === "down" }),
    };
    const payload =
      kind === "hello"
        ? {
            type: kind,
            format: "gsw-input/1",
            source: "rigid3d-fixture",
            epoch,
            seq,
          }
        : kind === "bye"
          ? { type: kind, epoch, seq }
          : { type: "events", epoch, seq, events: [record] };
    track.send(JSON.stringify(payload));
    note("send", {
      kind,
      seq: seq++,
      epoch,
      position,
      step,
      ready: row && ref(row),
      run: rows.at(-1)?.run,
      journal_offset: offset(rows),
      reason,
    });
    count++;
    return true;
  }
  /**
   * Once a picture newer than the last ready one is recorded as waiting, with
   * one of its waiting frames, presses on that last one. The gate of every press
   * has to refuse it, and only that refusal is recorded: a wait that ends before
   * the press is tried leaves no row, which the judge and the runner require.
   */
  function pressOnWait(rows: ReceiverRecord[], position: Point): void {
    const last = rows.filter((r) => r.event === "ready").at(-1);
    const waits =
      last &&
      rows.some(
        (r) =>
          r.event === "waiting" &&
          (r.seq ?? 0) > (last.seq ?? 0) &&
          rows.some(
            (f) => f.event === "waiting_frame" && identity(f) === identity(r),
          ),
      );
    if (!waits) return;
    if (send("down", last, position)) {
      held = last;
      send("up", last, position);
      held = undefined;
      throw new Stop(
        "inconclusive",
        "a press went out while a newer picture waited for its resources",
      );
    }
    // A line that is still being written closes the gate by itself, so the
    // press is tried again at the next look.
    if (journal.unfinished()) return;
    waitPress = undefined;
    // A newer ready picture ended the wait before the gate was asked.
    if (currentReady(gateRows)) return;
    note("refused", {
      kind: "down",
      position,
      journal_offset: offset(gateRows),
    });
  }
  try {
    if (options.plan === "observe" || options.plan === "no-send") {
      let checked = options.plan === "observe";
      for (;;) {
        const revision = journal.revision();
        const rows = read();
        if (!checked) {
          const first = rows.find((r) => r.event === "ready");
          if (first && (await consider(first))) {
            checked = true;
            note("complete", {
              ready: ref(first),
              step,
              count,
              journal_offset: offset(rows),
            });
            deadline = legDeadline;
          }
        } else if (options.plan === "observe") {
          // The runner decides when observation is complete from the receiver journal.
          deadline = legDeadline;
        }
        // Without gestures the same signal that resumes a pause ends the observation.
        if (checked && journal.resumed()) {
          if (options.plan === "observe")
            note("complete", { step, count, journal_offset: offset(rows) });
          return "complete";
        }
        await wait(revision);
      }
    }

    await ready();
    track = await openTrack(() => {
      read();
    });
    send("hello");
    for (; step < points.length; step++) {
      const point: Point =
        options.sabotage === "center-stuck" ? [320, 180] : points[step];
      let row = await ready();
      while (!send("move", row, point)) row = await ready();
      // Re-read synchronously before the press. A revoked picture cannot license it,
      // so a press that lost its picture waits for the next correct one.
      while (!send("down", row, point)) {
        // An unfinished line may leave the picture ready, so it is not skipped yet.
        if (!journal.unfinished())
          note("skipped", {
            ready: ref(row),
            step,
            reason: "revoked before down",
          });
        row = await ready();
      }
      held = row;
      send("up", row, point);
      held = undefined;
      after = row.end_offset ?? 0;
      const clicked = step + 1;
      // A scene may go on by itself after its last click, so that click waits
      // for the step the leg ends in.
      step = clicked === points.length ? finalStep : clicked;
      resetDeadline();
      if (pressDuringWait?.afterClick === clicked)
        waitPress = pressDuringWait.position;
      // Give the host's release/physics/post-draw barrier time to close before
      // the next press or the runner's pause action. Use only delivered pictures.
      const next = await ready(10);
      waitPress = undefined;
      step = clicked;
      if (options.pauseAfter === step) {
        used.add(identity(next));
        note("paused", {
          ready: ref(next),
          step,
          journal_offset: offset(read()),
        });
        resetDeadline();
        for (;;) {
          const revision = journal.revision();
          read();
          if (journal.resumed()) break;
          await wait(revision);
        }
        const rows = read();
        after = offset(rows);
        note("resumed", { step, journal_offset: after, run: rows.at(-1)?.run });
        resetDeadline();
      }
      step--;
    }
    send("bye");
    note("complete", { count, step, journal_offset: offset(read()) });
    return "complete";
  } catch (error) {
    if (!(error instanceof Stop)) throw error;
    const rows = journal.read();
    const details = {
      reason: error.message,
      count,
      journal_offset: offset(rows),
      run: rows.at(-1)?.run,
    };
    if (held) note("unresolved", { ...details, ready: ref(held), step });
    note(error.result, details);
    return error.result;
  } finally {
    track?.close();
  }
}

export class FileJournal implements Journal {
  private version = 0;
  private wake?: () => void;
  private watchers: ReturnType<typeof watch>[];
  private file: string;
  // The complete lines parsed so far, the offset after the last of them, and
  // the file they came from.
  private rows: ReceiverRecord[] = [];
  private offset = 0;
  private origin?: string;
  private tail = false;
  constructor(
    readonly directory: string,
    readonly resumeFile?: string,
  ) {
    this.file = resolve(directory, "observations.jsonl");
    const dirs = new Set([
      directory,
      ...(resumeFile ? [dirname(resumeFile)] : []),
    ]);
    this.watchers = [...dirs].map((dir) =>
      watch(dir, () => {
        this.version++;
        this.wake?.();
      }),
    );
  }
  revision() {
    return this.version;
  }
  // The journal is long and checked for every picture, so only what follows the
  // last complete line is read and parsed again.
  read(): ReceiverRecord[] {
    let fd: number;
    try {
      fd = openSync(this.file, "r");
    } catch (error) {
      const { code } = error as NodeJS.ErrnoException;
      if (code !== "ENOENT" && code !== "ENOTDIR") throw error;
      this.forget();
      return [];
    }
    try {
      const stat = fstatSync(fd, { bigint: true });
      const origin = `${stat.dev}:${stat.ino}:${stat.birthtimeNs}`;
      const size = Number(stat.size);
      if (origin !== this.origin || size < this.offset) this.forget();
      this.origin = origin;
      const piece = Buffer.alloc(size - this.offset);
      let filled = 0;
      while (filled < piece.length) {
        const count = readSync(
          fd,
          piece,
          filled,
          piece.length - filled,
          this.offset + filled,
        );
        if (count === 0) break;
        filled += count;
      }
      const end = piece.subarray(0, filled).lastIndexOf(10) + 1;
      // A line that does not parse throws here, before anything is kept.
      const added = parseJsonl<ReceiverRecord>(piece.subarray(0, end));
      for (const row of added) {
        row.end_offset = this.offset + (row.end_offset as number);
        this.rows.push(row);
      }
      this.offset += end;
      this.tail = end < filled;
      return this.rows.slice();
    } finally {
      closeSync(fd);
    }
  }
  private forget() {
    this.rows = [];
    this.offset = 0;
    this.origin = undefined;
    this.tail = false;
  }
  unfinished() {
    return this.tail;
  }
  resumed() {
    return !!this.resumeFile && existsSync(this.resumeFile);
  }
  changed(revision: number, timeoutMs: number): Promise<void> {
    if (revision !== this.version) return Promise.resolve();
    return new Promise((resolve) => {
      const end = () => {
        clearTimeout(timer);
        this.wake = undefined;
        resolve();
      };
      const timer = setTimeout(end, timeoutMs);
      this.wake = end;
    });
  }
  async picture(
    row: ReceiverRecord,
    cache: Map<string, boolean>,
    step: number,
    gate: Gate = RIGID3D_SCENE,
  ) {
    const name = `draw-${row.generation}-${row.seq}.png`;
    const path = resolve(this.directory, name);
    if (row.png !== name && row.png !== path) return;
    const draws = this.read().filter(
      (r) =>
        r.event === "draw" &&
        r.run === row.run &&
        r.generation === row.generation &&
        r.stream_id === row.stream_id &&
        r.seq === row.seq,
    );
    if (
      draws.length !== 1 ||
      draws[0].ordinal >= row.ordinal ||
      (draws[0].end_offset ?? Infinity) >= (row.end_offset ?? -1) ||
      draws[0].png !== row.png ||
      draws[0].session_id !== row.session_id ||
      !Number.isFinite(row.frame) ||
      draws[0].frame !== row.frame
    )
      return;
    try {
      if (!lstatSync(path).isFile()) return;
      const hash = createHash("sha256")
        .update(readFileSync(path))
        .digest("hex");
      const known = cache.get(gateKey(gate, step, hash));
      if (known !== undefined) return { hash, pass: known };
      const picture = await readPng(path);
      if (picture) return judgeGatePicture(picture, cache, step, gate);
    } catch {
      /* Missing picture is never permission to send. */
    }
  }
  close() {
    for (const watcher of this.watchers) watcher.close();
  }
}

async function main() {
  const argv = process.argv.slice(2);
  function arg(name: string, fallback?: string) {
    const i = argv.indexOf(name);
    if (i !== -1 && argv[i + 1]) return argv[i + 1];
    if (fallback !== undefined) return fallback;
    throw new Error(`missing ${name}`);
  }
  const plan = arg("--plan", "clicks") as DriverOptions["plan"];
  if (!["clicks", "observe", "no-send"].includes(plan))
    throw new Error("unknown plan");
  const dir = resolve(arg("--observations"));
  const out = arg("--out");
  const resume = arg("--resume-file", "");
  const given = (name: string) => (argv.includes(name) ? arg(name) : undefined);
  const sceneName = given("--scene");
  let played: DriverOptions["played"];
  // Without either option the driver plays a rigid3d click leg.
  if (sceneName !== undefined || given("--leg") !== undefined) {
    const scene = await SCENES.get(sceneName ?? RIGID3D_SCENE.name)?.();
    if (!scene) throw new Error("unknown scene");
    const leg = arg("--leg") as Leg;
    if (!scene.legs.all.includes(leg)) throw new Error("unknown leg");
    played = { scene, leg };
  }
  const journal = new FileJournal(dir, resume || undefined);
  try {
    const result = await drive(
      journal,
      async (beforeHello) => {
        const port = Number(arg("--port"));
        const credential = readFileSync(
          arg("--credential-file"),
          "utf8",
        ).trim();
        const { status, track } = await RawTrack.open(port, TRACK_SUBPROTOCOL);
        try {
          beforeHello();
          if (!status.includes(" 101 "))
            throw new Error("track upgrade refused");
          track.send(
            JSON.stringify({
              type: "track-hello",
              protocol: "render-stream-track/1",
              kind: "input",
              formats: ["gsw-input/1"],
              down_formats: [],
              credential,
              client: "rigid3d-fixture",
              view: null,
            }),
          );
          if (!(await track.until(() => track.controls().length > 0, 10_000)))
            throw new Error("track hello refused");
          const ready = track.controls()[0];
          if (
            ready?.type !== "track-ready" ||
            typeof ready.keepalive_ms !== "number" ||
            !Number.isFinite(ready.keepalive_ms) ||
            ready.keepalive_ms <= 0
          )
            throw new Error("track hello refused");
          track.startKeepalive(
            Math.max(50, Math.floor(ready.keepalive_ms / 3)),
          );
          return {
            send: (payload) => track.send(payload),
            alive: () =>
              !track.ended && !track.closed && !track.socket.destroyed,
            close: () => {
              track.stopKeepalive();
              track.socket.end();
            },
          };
        } catch (error) {
          track.destroy();
          throw error;
        }
      },
      (row) => appendFileSync(out, `${JSON.stringify(row)}\n`),
      {
        plan,
        played,
        firstSeq: Number(arg("--first-seq", "1")),
        sabotage:
          arg("--sabotage", "") === "center-stuck" ? "center-stuck" : undefined,
        pauseAfter: Number(arg("--pause-after", "0")),
      },
    );
    process.exitCode = result === "inconclusive" ? 2 : 0;
  } finally {
    journal.close();
  }
}
if (
  process.argv[1] &&
  import.meta.url === pathToFileURL(resolve(process.argv[1])).href
) {
  main().catch((err) => {
    console.error(String(err));
    process.exitCode = 1;
  });
}

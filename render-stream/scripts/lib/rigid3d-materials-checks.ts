// The checks only the second rigid3d scene has: what each receiver asked for,
// what it showed while it waited, what both ends held in each state, the late
// join and the click through the hole.
import { readFile } from "node:fs/promises";
import { basename, dirname, join } from "node:path";
import { isDeepStrictEqual } from "node:util";
import { splitRecords } from "./render-stream-2";
import {
  checkLeg,
  finite,
  type HostRecord,
  need,
  parseJsonl,
  poseValid,
  type ReceiverRecord,
  type RecordPaths,
  type RelayRecord,
  requireFact,
  type SceneCheck,
  type SceneJudge,
} from "./rigid3d-checks";
import { type MaterialsState, materialsScene } from "./rigid3d-materials-model";
import type { MaterialsPlacement } from "./rigid3d-materials-scene";
import { type Guard, Judgment, known } from "./rigid3d-records";

/** A world block's most bytes. */
const WORLD_BLOCK_MAX = 467;

/** What the judge reads of one record's meta in a receiver's received stream. */
export interface StreamMeta {
  type?: string;
  seq?: number;
  /** The ordinary 2D texture table. */
  textures?: { hash?: string | null }[];
  blocks?: { name?: string; type?: string; count?: number }[];
}

/**
 * The metas of a received stream, or nothing when its framing is not whole or a
 * meta is no JSON object. No block is read: a u8 block's `count` in the meta is
 * its length in bytes.
 */
export function streamMetas(bytes: Uint8Array): StreamMeta[] | undefined {
  const { records, errors } = splitRecords(bytes);
  if (errors.length) return undefined;
  const metas: StreamMeta[] = [];
  for (const record of records) {
    const view = Buffer.from(
      record.bytes.buffer,
      record.bytes.byteOffset,
      record.bytes.byteLength,
    );
    const meta = view.subarray(8, 8 + view.readUInt32LE(4));
    let parsed: unknown;
    try {
      parsed = JSON.parse(meta.toString("utf8"));
    } catch {
      return undefined;
    }
    if (typeof parsed !== "object" || !parsed || Array.isArray(parsed))
      return undefined;
    metas.push(parsed as StreamMeta);
  }
  return metas;
}

/**
 * One row of the host's resource log that names a payload, reduced by the
 * runner. `status` is the HTTP status of an `http-get` row.
 */
export interface ResourceRow {
  ordinal: number;
  event: "resource";
  op: string;
  hash: string;
  frame: number;
  status: number | string | null;
}
/** One request the runner itself made to the host, apart from the receiver's. */
export interface ProbeRow {
  ordinal: number;
  event: "probe";
  hash: string;
  status: number;
}
/** The relay's rows for resource requests and holds. */
export type MaterialsRelayRecord = RelayRecord & {
  method?: string;
  hash?: string;
  status?: number;
  /** What is held: the request before the host sees it, or its answer. */
  point?: "request" | "response";
  /** The receiver journal's length and the driver's last ordinal at a release. */
  journal_offset?: number;
  driver_ordinal?: number;
  /** The host journal's last ordinal at a release. */
  host_ordinal?: number;
};
/**
 * The receiver rows of a wait, of its finished requests and of the held
 * resources. A `fetched` row names the picture that waited.
 */
export type MaterialsObservation = ReceiverRecord & {
  hashes?: string[];
  hash?: string;
  status?: number | null;
  verified?: boolean;
  same?: boolean | null;
  complete_png?: string;
  drawn_frame?: number;
  live_meshes?: string[];
  live_textures?: string[];
  live_objects?: {
    mesh?: string;
    mesh_id?: string;
    texture?: string;
    texture_id?: string | null;
    material_id?: string;
  }[];
};
export interface MaterialsRecords {
  stream?: StreamMeta[];
  stream2?: StreamMeta[];
  resources?: ResourceRow[];
  probes?: ProbeRow[];
}

export async function readMaterialsRecords({
  journals,
  receiver,
  receiver2,
}: RecordPaths): Promise<MaterialsRecords> {
  // A file next to a receiver's observations.
  const beside = async (observations: string | undefined, name: string) => {
    if (!observations) return undefined;
    try {
      return await readFile(join(dirname(observations), name));
    } catch (error) {
      if ((error as NodeJS.ErrnoException).code === "ENOENT") return undefined;
      throw error;
    }
  };
  const stream = async (observations: string | undefined) => {
    const bytes = await beside(observations, "received.rs24");
    return bytes && streamMetas(bytes);
  };
  const rows = async <T>(name: string) => {
    const path = journals.find((p) => basename(p) === name);
    return path ? parseJsonl<T>(await readFile(path)) : undefined;
  };
  return {
    stream: await stream(receiver),
    stream2: await stream(receiver2),
    resources: await rows<ResourceRow>("host-resources.jsonl"),
    probes: await rows<ProbeRow>("probe.jsonl"),
  };
}

/** The scene's own records behind the reader of its table. */
export function guardMaterialsRecords(
  records: unknown,
  guard: Guard,
): MaterialsRecords {
  const { stream, stream2, resources, probes } = records as MaterialsRecords;
  return {
    stream: stream && guard("stream", stream),
    stream2: stream2 && guard("stream", stream2),
    resources: resources && guard("resources", resources),
    probes: probes && guard("probes", probes),
  };
}

// The log's operations on the served set. Any other row that names a payload
// comes from the ordinary 2D side's table.
const SERVING = new Set(["pin", "retire", "http-get"]);
const isHash = (value: unknown): value is string =>
  typeof value === "string" && /^[0-9a-f]{64}$/.test(value);
const isString = (value: unknown): value is string => typeof value === "string";
const isObject = <T>(value: T): value is NonNullable<T> =>
  typeof value === "object" && value !== null;

/** Whether an element of a row's `objects` is whole, so that it can be judged. */
export function isPlacement(value: unknown): value is MaterialsPlacement {
  const placed = value as Partial<MaterialsPlacement> | null | undefined;
  return (
    isString(placed?.mesh) &&
    finite(placed.material) &&
    isString(placed.texture) &&
    Array.isArray(placed.color) &&
    placed.color.length === 3 &&
    placed.color.every(finite) &&
    poseValid(placed.pose)
  );
}

interface Receiver {
  label: string;
  rows: MaterialsObservation[];
  stream: StreamMeta[] | undefined;
  /** The states it has to draw. */
  states: string[];
}

function receivers(judge: SceneJudge): Receiver[] {
  const records = (judge.transcript.sceneRecords ?? {}) as MaterialsRecords;
  const result: Receiver[] = [
    {
      label: "receiver",
      rows: judge.transcript.receiver,
      stream: records.stream,
      states: judge.scene
        .script(judge.leg)
        .shows.map((s) => judge.scene.stepName(s)),
    },
  ];
  if (judge.scene.legs.secondReceiver.has(judge.leg))
    result.push({
      label: "second receiver",
      rows: judge.transcript.receiver2 ?? [],
      stream: records.stream2,
      // It joins in the state the first one ended in.
      states: [judge.scene.stepName(judge.scene.script(judge.leg).finalStep)],
    });
  return result;
}

const needsTexture = (states: readonly string[]) =>
  states.some((state) =>
    materialsScene(state as MaterialsState).objects.some((o) => o.textured),
  );

/**
 * Rules that are judged side by side. A contradiction is thrown where it is
 * found; the first open question only at `close`, so that it hides none. Each
 * rule therefore asks for its own evidence before it contradicts, and counts on
 * no earlier rule having passed.
 */
function openQuestions() {
  const open: unknown[] = [];
  return {
    ask(rule: () => void): void {
      try {
        rule();
      } catch (error) {
        if (error instanceof Judgment && error.verdict === "fail") throw error;
        open.push(error);
      }
    },
    close(): void {
      if (open.length) throw open[0];
    },
  };
}
type Questions = ReturnType<typeof openQuestions>;

/**
 * Whether no row is lost among a journal's first `length`: their ordinals run
 * from one and each names its event. What a rule misses there was never written.
 */
const unbroken = (
  rows: readonly { ordinal?: number; event?: string }[],
  length = rows.length,
): boolean =>
  rows.slice(0, length).every((row, i) => {
    const event = known(row, "event");
    return known(row, "ordinal") === i + 1 && isString(event) && event !== "";
  });

/** The mesh and texture names the stream gave: P, and T where a picture had it. */
function payloads(judge: SceneJudge): { plate: string; texture?: string } {
  const meshes = new Set<string>();
  const textures = new Set<string>();
  for (const row of judge.observations) {
    if (row.event !== "accepted" || !Array.isArray(row.objects)) continue;
    // An element that is not whole names nothing; `accepted-world` answers it.
    for (const object of row.objects.filter(isPlacement)) {
      meshes.add(object.mesh);
      if (object.material === 2) textures.add(object.texture);
    }
  }
  requireFact(meshes.size <= 1, "the stream named more than one mesh");
  requireFact(textures.size <= 1, "the stream named more than one texture");
  const [plate] = meshes;
  need(plate, "no accepted picture names the plate");
  const [texture] = textures;
  return { plate, texture };
}

/** The records of one receiver's stream, which must have every accepted picture. */
function received({ label, rows, stream }: Receiver): StreamMeta[] {
  need(stream, `missing or incomplete ${label} received stream`);
  const seqs = new Set(
    stream.filter((m) => m.type === "transaction").map((m) => known(m, "seq")),
  );
  need(seqs.size, `${label} received stream has no transaction`);
  for (const row of rows)
    if (row.event === "accepted")
      need(
        seqs.has(row.seq),
        `${label} received stream lacks picture ${row.seq}`,
      );
  return stream;
}

/** Resources came apart from the stream, and each world block is small. */
function checkStream(receiver: Receiver, open: Questions): void {
  const { label } = receiver;
  // A meta that lacks what a rule needs is left to `checkStreamWhole`.
  for (const meta of receiver.stream ?? [])
    open.ask(() => {
      requireFact(
        meta.type !== "resource",
        `${label} received a resource inside the stream`,
      );
      const blocks = meta.type === "transaction" && known(meta, "blocks");
      if (!blocks) return;
      const block = blocks.at(-1);
      if (blocks.length && !(isString(block?.name) && isString(block.type)))
        return;
      requireFact(
        block?.name === "rigid3d" && block.type === "u8",
        `${label} transaction ${meta.seq} ends without a world block`,
      );
      if (!finite(block.count)) return;
      requireFact(
        block.count <= WORLD_BLOCK_MAX,
        `${label} transaction ${meta.seq} has a world block of ${block.count} bytes, over ${WORLD_BLOCK_MAX}`,
      );
    });
  open.ask(() => void received(receiver));
}

/** Each transaction says what its world block is. */
function checkStreamWhole(receiver: Receiver): void {
  const { label } = receiver;
  for (const meta of received(receiver)) {
    if (meta.type !== "transaction") continue;
    const block = meta.blocks?.at(-1);
    need(
      isString(block?.name) && isString(block.type),
      `${label} world block without a name and type`,
    );
    // A count of bytes: anything else is no evidence that the block is small.
    need(
      finite(block.count) &&
        Number.isSafeInteger(block.count) &&
        block.count >= 0,
      `${label} world block without a length`,
    );
  }
}

/** `counts` holds exactly one request of each wanted payload and no other. */
function requestedOnce(
  counts: Map<string, number>,
  wanted: Map<string, string>,
  by: string,
): void {
  for (const [hash, count] of counts) {
    const name = wanted.get(hash);
    requireFact(
      name,
      `${by} requested ${hash.slice(0, 8)}, which no state of it needs`,
    );
    requireFact(count === 1, `${by} requested ${name} ${count} times`);
  }
  for (const [hash, name] of wanted)
    need(counts.has(hash), `no request for ${name} on ${by}'s record`);
}

const count = (hashes: readonly string[]) =>
  hashes.reduce((map, h) => map.set(h, (map.get(h) ?? 0) + 1), new Map());

const fetchedRows = (rows: readonly MaterialsObservation[]) =>
  rows.filter((r) => r.event === "fetched");

/**
 * A picture that waited is received, then waits, and is applied only after
 * everything it asked for has come.
 */
function checkWaitOrder(
  { label, rows }: Receiver,
  waiting: MaterialsObservation,
  open: Questions,
): void {
  const own = rows.filter((r) => samePicture(r, waiting));
  const stage = (name: string) =>
    own.find((r) => r.event === "ack_sent" && r.stage === name);
  const received = stage("received");
  const applied = stage("applied");
  // Each pair of rows is compared by itself: a row without its ordinal leaves
  // the other pairs to be judged.
  const inOrder = (holds: () => boolean) =>
    open.ask(() =>
      requireFact(
        holds(),
        `${label} picture ${waiting.seq} did not wait between its receipt and its apply`,
      ),
    );
  inOrder(() => !received || received.ordinal < waiting.ordinal);
  inOrder(() => !applied || applied.ordinal > waiting.ordinal);
  for (const row of own) {
    if (row.event !== "waiting_frame" && row.event !== "fetched") continue;
    const inside = (holds: () => boolean) =>
      open.ask(() =>
        requireFact(
          holds(),
          `${label} picture ${waiting.seq} has a ${row.event} row outside its wait`,
        ),
      );
    inside(() => row.ordinal > waiting.ordinal);
    inside(() => !applied || applied.ordinal > row.ordinal);
  }
  need(
    received && applied,
    `missing ${label} receipt or apply of picture ${waiting.seq}, which waited`,
  );
}

/** A picture waits only for what its own objects name. */
function checkWaitNames(
  { label, rows }: Receiver,
  waiting: MaterialsObservation,
): void {
  const objects = rows.find(
    (r) => r.event === "accepted" && samePicture(r, waiting),
  )?.objects as unknown[] | undefined;
  need(
    objects?.every(
      (o) =>
        isPlacement(o) &&
        isHash(o.mesh) &&
        (o.material !== 2 || isHash(o.texture)),
    ),
    `no whole ${label} objects of picture ${waiting.seq}, which waited`,
  );
  const named = new Set(
    (objects as MaterialsPlacement[]).flatMap((o) => [o.mesh, o.texture]),
  );
  // A damaged hash names nothing: the request rules leave it open.
  for (const hash of (waiting.hashes ?? []).filter(isHash))
    requireFact(
      named.has(hash),
      `${label} picture ${waiting.seq} waited for ${hash.slice(0, 8)}, which it does not name`,
    );
}

/**
 * A wait's `fetched` rows are written together once all its requests have
 * ended, so a stopped or failed wait may lack some. A true `verified` alone
 * does not show that the hash was compared; a drawn picture does.
 */
function checkWaits(receiver: Receiver, open: Questions): void {
  const { label, rows } = receiver;
  const fetched = fetchedRows(rows);
  for (const waiting of rows.filter((r) => r.event === "waiting")) {
    open.ask(() => checkWaitOrder(receiver, waiting, open));
    open.ask(() => checkWaitNames(receiver, waiting));
    open.ask(() => {
      need(
        waiting.hashes?.length && waiting.hashes.every(isString),
        `incomplete ${label} waiting row`,
      );
      for (const hash of waiting.hashes)
        need(
          fetched.some((r) => r.hash === hash && samePicture(r, waiting)),
          `no ${label} fetched row for ${hash.slice(0, 8)}, which picture ${waiting.seq} waited for`,
        );
    });
  }
  for (const row of fetched)
    open.ask(() =>
      need(
        rows.some(
          (r) =>
            (r.event === "draw" || r.event === "ready") && samePicture(r, row),
        ),
        `${label} picture ${row.seq} fetched a payload and was never drawn`,
      ),
    );
}

function resourceRequests(judge: SceneJudge): string {
  const { plate, texture } = payloads(judge);
  const relayed = !judge.scene.legs.unrelayed.has(judge.leg);
  const open = openQuestions();
  for (const [index, receiver] of receivers(judge).entries()) {
    const { label, rows, states } = receiver;
    checkStream(receiver, open);
    const wanted = () => {
      const payload = new Map([[plate, "P"]]);
      if (needsTexture(states)) {
        need(texture, "no accepted picture names the texture");
        payload.set(texture, "T");
      }
      return payload;
    };
    const hashes: string[] = [];
    for (const row of fetchedRows(rows))
      open.ask(() => {
        need(
          row.stream_id &&
            finite(row.seq) &&
            isHash(row.hash) &&
            row.status !== undefined &&
            row.verified !== undefined,
          `incomplete ${label} fetched row`,
        );
        requireFact(
          row.status === 200 && row.verified,
          `${label} fetch answered ${row.status}, verified ${row.verified}`,
        );
        hashes.push(row.hash);
      });
    open.ask(() => requestedOnce(count(hashes), wanted(), label));
    // Only the first receiver of a relayed leg goes through the relay.
    if (!relayed || index) continue;
    const relay = (judge.transcript.relay ?? []) as MaterialsRelayRecord[];
    const requests: string[] = [];
    const answers: string[] = [];
    for (const r of relay)
      open.ask(() => {
        if (r.event === "http-request") {
          need(r.method && isHash(r.hash), "incomplete relay request row");
          requireFact(
            r.method === "GET",
            `relayed resource ${r.method} request`,
          );
          requests.push(r.hash);
        } else if (r.event === "http-response") {
          need(
            finite(r.status) && isHash(r.hash),
            "incomplete relay answer row",
          );
          requireFact(r.status === 200, `the relay passed on a ${r.status}`);
          answers.push(r.hash);
        }
      });
    open.ask(() => requestedOnce(count(requests), wanted(), "the relay"));
    open.ask(() =>
      requestedOnce(count(answers), wanted(), "the relayed answers"),
    );
  }
  for (const receiver of receivers(judge)) {
    open.ask(() => checkStreamWhole(receiver));
    checkWaits(receiver, open);
  }
  open.close();
  return "each receiver asked for each payload it needs exactly once, none came inside the stream, and each world block is within its limit";
}

const samePicture = (a: ReceiverRecord, b: ReceiverRecord) =>
  a.stream_id === b.stream_id && a.seq === b.seq;

/** The press rule: the driver had not read an open wait when it pressed. */
function noPressWhileWaiting(judge: SceneJudge): void {
  const rows = judge.transcript.receiver;
  for (const send of judge.sends) {
    if (send.kind !== "down") continue;
    need(
      finite(send.journal_offset) && rows.every((r) => finite(r.end_offset)),
      "missing journal boundaries for a press",
    );
    const read = rows.filter((r) => r.end_offset! <= send.journal_offset!);
    const open = read.find(
      (r) =>
        r.event === "waiting" &&
        !read.some((q) => q.event === "ready" && samePicture(q, r)),
    );
    requireFact(
      !open,
      `a press was sent while picture ${open?.seq} waited for its resources`,
    );
  }
}

/**
 * A press the driver sent while, by the rows it had read, a picture waited. It
 * is proven only on a receiver record that is whole, so that a lost `ready` row
 * cannot make a wait look open.
 */
function pressWhileWaiting(judge: SceneJudge): string | undefined {
  try {
    noPressWhileWaiting(judge);
  } catch (error) {
    if (!(error instanceof Judgment) || error.verdict !== "fail") return;
    return unbroken(judge.transcript.receiver) ? error.message : undefined;
  }
}

/**
 * A frame that differed while a picture waited. A receiver writes `same` false
 * only after it compared, so the frame stands whatever else is missing.
 */
function differingWaitFrame(judge: SceneJudge): string | undefined {
  for (const { label, rows } of receivers(judge))
    for (const row of rows)
      if (row.event === "waiting_frame" && known(row, "same") === false)
        return `${label} waiting frame ${known(row, "ordinal")} of picture ${known(row, "seq")} differs from the last complete picture`;
}

/** What the records show without the driver, so that its timeout hides none. */
export const materialsStandingFault = (judge: SceneJudge): string | undefined =>
  pressWhileWaiting(judge) ?? differingWaitFrame(judge);

/** Leg delay: the relay let T go only after enough waiting was on record. */
function heldAnswer(judge: SceneJudge, open: Questions): string {
  const { texture } = payloads(judge);
  need(texture, "no accepted picture names the texture");
  const { release } = hold(judge, "response", texture);
  const rows = judge.transcript.receiver as MaterialsObservation[];
  // The relay reads the journal's length before it sends the answer it held.
  // Only a held answer has that length on record: the release of a held request
  // says how far the host had got, so this rule is not asked of it.
  const onRecord = known(release, "journal_offset");
  const early = rows.findIndex(
    (r) =>
      r.event === "fetched" &&
      known(r, "hash") === texture &&
      finite(onRecord) &&
      onRecord >= known(r, "end_offset")!,
  );
  open.ask(() => {
    if (early < 0) return;
    const reason = "T was fetched before the relay let it go";
    // A row lost before it moves its end below what the relay counted.
    need(unbroken(rows, early + 1), reason);
    requireFact(false, reason);
  });
  const waiting = rows.find(
    (r) => r.event === "waiting" && r.hashes?.includes(texture),
  );
  need(waiting, "no picture is recorded as waiting for T");
  need(
    finite(release.journal_offset) && finite(release.driver_ordinal),
    "the release row does not say what was on record",
  );
  const frames = rows.filter(
    (r) =>
      r.event === "waiting_frame" &&
      samePicture(r, waiting) &&
      r.same === true &&
      finite(r.end_offset) &&
      r.end_offset <= release.journal_offset!,
  );
  // Rows of one drawn frame are one frame of waiting.
  const drawn = frames.map((r) => known(r, "drawn_frame"));
  const distinct = new Set(drawn.filter(finite)).size;
  open.ask(() => {
    if (distinct >= 30) return;
    const reason = `only ${distinct} waiting frames were on record before the relay let T go`;
    // Too few contradicts only where no lost row or number could be one of them.
    need(
      unbroken(rows) &&
        drawn.every(finite) &&
        rows.some((r) => known(r, "end_offset")! >= release.journal_offset!),
      reason,
    );
    requireFact(false, reason);
  });
  open.ask(() =>
    need(
      judge.transcript.driver.some(
        (r) =>
          r.event === "refused" &&
          r.kind === "down" &&
          r.ordinal <= release.driver_ordinal! &&
          finite(r.journal_offset) &&
          r.journal_offset >= waiting.end_offset! &&
          r.journal_offset <= release.journal_offset!,
      ),
      "no refused press is on record from the wait before the release",
    ),
  );
  return `; ${distinct} of them and a refused press before the relay let T go`;
}

/** The relay's one hold of `hash` at `point`, with no answer before its release. */
function hold(
  judge: SceneJudge,
  point: "request" | "response",
  hash: string,
): { release: MaterialsRelayRecord } {
  const relay = (judge.transcript.relay ?? []) as MaterialsRelayRecord[];
  const holds = relay.filter((r) => r.event === "hold");
  const releases = relay.filter((r) => r.event === "release");
  need(holds.length && releases.length, "missing relay hold or release of T");
  requireFact(
    holds.length === 1 &&
      releases.length === 1 &&
      [holds[0], releases[0]].every(
        (r) => r.hash === hash && r.point === point,
      ) &&
      holds[0].ordinal < releases[0].ordinal,
    `the relay did not hold the ${point} of T once`,
  );
  const [release] = releases;
  requireFact(
    !relay.some(
      (r) =>
        r.event === "http-response" &&
        r.hash === hash &&
        r.ordinal < release.ordinal,
    ),
    "T reached the receiver before the relay let it go",
  );
  return { release };
}

function waitingFrames(judge: SceneJudge): string {
  // The fault that stands without the driver comes first, so this check names it.
  const pressed = pressWhileWaiting(judge);
  requireFact(!pressed, pressed ?? "");
  const open = openQuestions();
  let frames = 0;
  for (const { label, rows } of receivers(judge)) {
    let complete = false;
    // Whether an acknowledgement could not be read.
    let unread = false;
    for (const [at, row] of rows.entries()) {
      if (row.event === "session") complete = false;
      else if (row.event === "ack_sent") {
        const stage = known(row, "stage");
        if (stage === "submitted") complete = true;
        unread ||= stage === undefined;
        open.ask(() => need(row.stage, `incomplete ${label} acknowledgement`));
      } else if (row.event === "waiting_frame") {
        frames++;
        const [shown, missed] = [complete, unread];
        // The two pictures are saved only for a frame that differs.
        open.ask(() =>
          requireFact(
            known(row, "same") !== true ||
              !(isString(row.png) || isString(row.complete_png)),
            `${label} waiting frame ${known(row, "ordinal")} of picture ${known(row, "seq")} reads equal and was saved as differing`,
          ),
        );
        open.ask(() => {
          need(row.same !== undefined, `incomplete ${label} waiting frame`);
          if (row.same === (shown ? true : null)) return;
          // The frame differs whether or not its own numbers can be read.
          const seq = known(row, "seq");
          const frame = `${label} waiting frame ${known(row, "ordinal") ?? `at row ${at + 1}`}`;
          const reason = shown
            ? `${frame}${seq === undefined ? "" : ` of picture ${seq}`} differs from the last complete picture`
            : `${frame} compares although no picture was complete`;
          // A lost row may be the one that completed a picture: equal to it
          // contradicts only on a whole journal. A difference always does.
          if (!shown && row.same)
            need(!missed && unbroken(rows, at + 1), reason);
          requireFact(false, reason);
        });
      }
    }
    // Every request belongs to a picture whose wait was recorded.
    for (const fetched of fetchedRows(rows))
      open.ask(() =>
        need(
          rows.some(
            (r) =>
              r.event === "waiting" &&
              samePicture(r, fetched) &&
              r.hashes?.includes(fetched.hash!),
          ),
          `no ${label} waiting row for the request of picture ${fetched.seq}`,
        ),
      );
  }
  // A press in a wait was proven above where the journal is whole. Elsewhere a
  // lost `ready` row can leave a wait looking open.
  open.ask(() => {
    try {
      noPressWhileWaiting(judge);
    } catch (error) {
      if (!(error instanceof Judgment)) throw error;
      need(false, error.message);
    }
  });
  let held = "";
  if (judge.leg === "delay")
    open.ask(() => {
      held = heldAnswer(judge, open);
    });
  open.close();
  return `${frames} waiting frames held the last complete picture and no press was sent in a wait${held}`;
}

/** Receiver live rows: exactly the drawn state's resources, shared as it says. */
function liveOnReceiver(
  judge: SceneJudge,
  { label, rows }: Receiver,
  plate: string,
  texture: string | undefined,
  open: Questions,
): void {
  const live = rows.filter((r) => r.event === "live");
  need(live.length, `no ${label} live rows`);
  for (const drawn of rows.filter(
    (r) => r.event === "draw" || r.event === "ready",
  ))
    open.ask(() =>
      need(
        live.some((r) => samePicture(r, drawn) && r.ordinal < drawn.ordinal),
        `no ${label} live row for picture ${drawn.seq}`,
      ),
    );
  // Ids while in use, and which object each material belongs to.
  const held = new Map<string, string>();
  const owners = new Map<string, string>();
  const keep = (name: string, id: string | undefined) => {
    if (id === undefined) return void held.delete(name);
    requireFact(
      (held.get(name) ?? id) === id,
      `${label} built the ${name} again while it was in use`,
    );
    held.set(name, id);
  };
  const judgeRow = (row: MaterialsObservation) => {
    const { accepted, state } = judge.joined(row);
    const world = state.world as unknown as { objects: { kind: string }[] };
    const placed = accepted.objects as unknown[] | undefined;
    const { live_meshes, live_textures, live_objects } = row;
    need(
      live_meshes?.every(isString) &&
        live_textures?.every(isString) &&
        live_objects?.every(isObject) &&
        placed?.every(isPlacement),
      `incomplete ${label} live row for picture ${row.seq}`,
    );
    const cutout = world.objects.map((o) => o.kind === "cutout");
    const where = `${label} picture ${row.seq}, state ${judge.scene.stepName(state.step)}`;
    const textured = cutout.includes(true);
    if (textured) need(texture, "no accepted picture names the texture");
    requireFact(
      isDeepStrictEqual(live_meshes, [plate]),
      `${where}: live meshes are not exactly P`,
    );
    requireFact(
      isDeepStrictEqual(live_textures, textured ? [texture] : []),
      `${where}: live textures are not exactly ${textured ? "T" : "none"}`,
    );
    requireFact(
      live_objects.length === cutout.length && placed.length === cutout.length,
      `${where}: ${live_objects.length} live objects`,
    );
    for (const [i, object] of live_objects.entries()) {
      need(
        isString(object.mesh) &&
          isString(object.texture) &&
          isString(object.mesh_id) &&
          isString(object.material_id) &&
          (object.texture_id === null || isString(object.texture_id)),
        `${where}: object ${i} has no identities`,
      );
      requireFact(
        object.mesh === plate &&
          object.texture === (cutout[i] ? texture : "") &&
          (object.texture_id === "" ||
            (object.texture_id !== null) === cutout[i]),
        `${where}: object ${i} holds other resources`,
      );
    }
    // An empty id is no identity: it is left out here and asked for below.
    const meshIds = new Set(
      live_objects.map((o) => o.mesh_id).filter((id) => id !== ""),
    );
    const textureIds = new Set(
      live_objects.flatMap((o) => (o.texture_id ? [o.texture_id] : [])),
    );
    requireFact(meshIds.size <= 1, `${where}: the mesh is not shared`);
    requireFact(textureIds.size <= 1, `${where}: the texture is not shared`);
    const materialIds = live_objects
      .map((o) => o.material_id)
      .filter((id) => id !== "");
    requireFact(
      new Set(materialIds).size === materialIds.length,
      `${where}: objects share a material`,
    );
    const blankTexture = live_objects.some((o) => o.texture_id === "");
    if (meshIds.size) keep("mesh", [...meshIds][0]);
    if (textureIds.size || !blankTexture) keep("texture", [...textureIds][0]);
    for (const [i, { material_id }] of live_objects.entries()) {
      if (material_id === "") continue;
      // An object keeps its pose, so the pose names it across pictures.
      const owner = JSON.stringify(placed[i].pose);
      requireFact(
        (owners.get(material_id!) ?? owner) === owner,
        `${where}: a material of one object is on another`,
      );
      owners.set(material_id!, owner);
    }
    need(
      live_objects.every((o) => o.mesh_id !== "" && o.texture_id !== ""),
      `${where}: an empty mesh or texture id is no identity`,
    );
    need(
      live_objects.every((o) => o.material_id !== ""),
      `${where}: an empty material id is no identity`,
    );
  };
  for (const row of live) open.ask(() => judgeRow(row));
}

function resourceRows(judge: SceneJudge): ResourceRow[] {
  const { resources } = (judge.transcript.sceneRecords ??
    {}) as MaterialsRecords;
  need(resources?.length, "missing host resource rows");
  let previous = 0;
  let gap: number | undefined;
  for (const row of resources) {
    need(
      finite(row.ordinal) &&
        typeof row.op === "string" &&
        typeof row.hash === "string" &&
        finite(row.frame) &&
        row.status !== undefined,
      "incomplete host resource row",
    );
    requireFact(row.ordinal > previous, "host resource rows are out of order");
    if (row.ordinal !== previous + 1) gap ??= previous;
    previous = row.ordinal;
  }
  need(gap === undefined, `host resource ordinal gap after ${gap}`);
  return resources;
}

/**
 * The frame in which the first picture of state `step` was sent, by the tap's
 * `sent` rows of the receiver's connection. Their pictures are numbered in
 * order, so a missing row leaves a gap.
 */
function firstDelivery(judge: SceneJudge, step: number, state: string): number {
  const accepted = judge.transcript.receiver.find(
    (r) => r.event === "accepted",
  );
  need(accepted, "no accepted picture names the connection");
  let previous = 0;
  let delivered: number | undefined;
  for (const { sent } of judge.connection(accepted.stream_id).records) {
    if (!sent) continue;
    need(
      sent.seq === previous + 1,
      `missing sent row after picture ${previous}`,
    );
    previous = sent.seq;
    if (sent.dropped) continue;
    need(
      finite(sent.sample_frame) && finite(sent.delivery_frame),
      `missing send frames of picture ${sent.seq}`,
    );
    const sample = judge.host.find(
      (r) => r.event === "sample" && r.frame === sent.sample_frame,
    );
    need(sample, `missing captured frame of sent picture ${sent.seq}`);
    if (judge.state(sample.version).step !== step) continue;
    delivered = sent.delivery_frame;
    break;
  }
  need(
    delivered !== undefined,
    `missing sent row of a picture of state ${state}`,
  );
  return delivered;
}

/** Whether a captured picture of state `step` is on record as sent. */
function wasSent(judge: SceneJudge, step: number): boolean {
  const accepted = judge.transcript.receiver.find(
    (r) => r.event === "accepted",
  );
  need(accepted, "no accepted picture names the connection");
  return judge
    .connection(accepted.stream_id)
    .records.some(
      ({ sent }) =>
        sent &&
        !sent.dropped &&
        judge.host.some(
          (r) =>
            r.event === "sample" &&
            r.frame === sent.sample_frame &&
            judge.state(r.version).step === step,
        ),
    );
}

/** A captured frame, its state and its place in the host journal. */
interface CapturedState {
  frame: number;
  state: string;
  at: number;
}
const usesTexture = ({ state }: CapturedState) => needsTexture([state]);

/**
 * T is served from the first captured picture that uses it, and not before.
 * `whole` says that every earlier captured frame is on record.
 */
function firstPin(
  samples: CapturedState[],
  rows: ResourceRow[],
  texture: string | undefined,
  whole: (at: number) => boolean,
): void {
  const textured = samples.find(usesTexture);
  if (!textured) return;
  const pin = rows.find((r) => r.op === "pin" && r.hash === texture);
  // A pin that is not there is answered for each frame that lacks it.
  if (!pin || pin.frame === textured.frame) return;
  const reason = `T was first served at frame ${pin.frame}, not at frame ${textured.frame} with the first picture that uses it`;
  const at = samples.find((s) => s.frame === pin.frame);
  // A later pin is too late whatever is lost. An earlier one may belong to a
  // captured picture that used T and whose row is gone, unless its own frame
  // is on record without T or every earlier row is there.
  need(
    pin.frame > textured.frame ||
      (at && !usesTexture(at)) ||
      whole(textured.at),
    reason,
  );
  requireFact(false, reason);
}

/** From the state that no longer uses T: when it was let go, and what then. */
function retirement(
  judge: SceneJudge,
  rows: ResourceRow[],
  plate: string,
  texture: string | undefined,
  open: Questions,
): void {
  const { finalStep } = judge.scene.script(judge.leg);
  const final = judge.scene.stepName(finalStep);
  need(texture, "no accepted picture names the texture");
  const retired = rows.filter((r) => r.op === "retire" && r.hash === texture);
  const [retire] = retired;
  open.ask(() => {
    if (retire) return;
    // Until a picture of the final state is sent, T is rightly served.
    need(
      wasSent(judge, finalStep),
      `no picture of state ${final} is on record as sent`,
    );
    requireFact(false, `T is still served after state ${final}`);
  });
  open.ask(() =>
    requireFact(retired.length <= 1, "T was retired more than once"),
  );
  // It stays while the last picture sent uses it, and goes with the send of the
  // first picture that does not.
  open.ask(() => {
    const delivered = firstDelivery(judge, finalStep, final);
    requireFact(
      !retire || retire.frame === delivered,
      `T was retired at frame ${retire?.frame}, not at frame ${delivered}, where the first picture of state ${final} was sent`,
    );
  });
  open.ask(() =>
    requireFact(
      !retire ||
        !rows.some(
          (r) =>
            r.op === "pin" && r.hash === texture && r.ordinal > retire.ordinal,
        ),
      "T was served again after it was retired",
    ),
  );
  const { probes } = (judge.transcript.sceneRecords ?? {}) as MaterialsRecords;
  for (const [hash, name, status] of [
    [texture, "T", 404],
    [plate, "P", 200],
  ] as const) {
    open.ask(() => {
      const answers = probes?.filter((p) => p.hash === hash) ?? [];
      need(answers.length, `missing probe answer for ${name}`);
      for (const answer of answers)
        open.ask(() => {
          need(finite(answer.status), `probe of ${name} has no status`);
          // T is asked for only once it was let go: without that on record its
          // answer says nothing.
          requireFact(
            answer.status === status || (name === "T" && !retire),
            `probe of ${name} answered ${answer.status}, not ${status}`,
          );
        });
    });
    // The host logs the probe's request too, which places it after the retire.
    open.ask(() =>
      need(
        retire &&
          rows.some(
            (r) =>
              r.op === "http-get" &&
              r.hash === hash &&
              r.status === status &&
              r.ordinal > retire.ordinal,
          ),
        `the host log has no ${status} for ${name} after T was retired`,
      ),
    );
  }
}

/**
 * The two rules of T's retire that rest on nothing but rows that are there, for
 * a resource log that is not whole. A row that lacks a field says nothing here.
 */
function retireInPartialLog(
  judge: SceneJudge,
  texture: string | undefined,
): void {
  if (!texture) return;
  const { resources } = (judge.transcript.sceneRecords ??
    {}) as MaterialsRecords;
  const rows = (resources ?? []).filter((r) => known(r, "hash") === texture);
  const retired = rows.filter((r) => known(r, "op") === "retire");
  requireFact(retired.length <= 1, "T was retired more than once");
  const retire = retired[0] && known(retired[0], "ordinal");
  requireFact(
    retire === undefined ||
      !rows.some(
        (r) => known(r, "op") === "pin" && known(r, "ordinal")! > retire,
      ),
    "T was served again after it was retired",
  );
}

/**
 * The one probe answer that needs no row of the host's log: P stays in use, so
 * the host serves it whenever it is asked. T's answer says something only
 * beside its retire.
 */
function probeOfPlate(judge: SceneJudge, plate: string): void {
  const { probes } = (judge.transcript.sceneRecords ?? {}) as MaterialsRecords;
  for (const answer of probes ?? []) {
    if (known(answer, "hash") !== plate) continue;
    const status = known(answer, "status");
    requireFact(
      !finite(status) || status === 200,
      `probe of P answered ${status}, not 200`,
    );
  }
}

/**
 * Host rows: what was served at each captured frame, when T was first served
 * and when it was let go.
 */
function liveOnHost(
  judge: SceneJudge,
  plate: string,
  texture: string | undefined,
  open: Questions,
): void {
  const script = judge.scene.script(judge.leg);
  const final = judge.scene.stepName(script.finalStep);
  // The legs that end in a state without T are those that see it retired.
  const retires = final === "4" || final === "R";
  let rows: ResourceRow[];
  try {
    rows = resourceRows(judge);
  } catch (error) {
    if (retires && error instanceof Judgment && error.verdict === "unknown") {
      retireInPartialLog(judge, texture);
      probeOfPlate(judge, plate);
    }
    throw error;
  }
  // The runner keeps a row of the 2D side only when it names T.
  const named = rows.find((r) => !SERVING.has(r.op));
  requireFact(
    !named,
    `the 2D side names T (${named?.op} at frame ${named?.frame})`,
  );
  // Where the leg shows no textured state, nothing but P is served. A leg that
  // does, and lacks the picture that names T, leaves that open.
  if (!needsTexture(script.shows.map((s) => judge.scene.stepName(s)))) {
    const other = rows.find((r) => r.op === "pin" && r.hash !== plate);
    requireFact(
      !other,
      `${other?.hash.slice(0, 8)}, which is not P, was served at frame ${other?.frame}`,
    );
  }
  const samples: CapturedState[] = [];
  let unjudged = false;
  for (const [at, row] of judge.host.entries()) {
    if (row.event !== "sample") continue;
    const before = samples.length;
    open.ask(() => {
      need(finite(row.frame), "missing host sample frame");
      const { step } = judge.state(row.version);
      samples.push({ frame: row.frame, state: judge.scene.stepName(step), at });
    });
    unjudged ||= samples.length === before;
  }
  open.ask(() => need(samples.length, "no captured frames"));
  const served = (hash: string, name: string, frame: number) => {
    need(
      rows.some((r) => r.op === "pin" && r.hash === hash),
      `the host log never shows ${name} served`,
    );
    const last = rows
      .filter(
        (r) =>
          (r.op === "pin" || r.op === "retire") &&
          r.hash === hash &&
          r.frame <= frame,
      )
      .at(-1);
    requireFact(last?.op === "pin", `${name} is not served at frame ${frame}`);
  };
  for (const sample of samples) {
    open.ask(() => served(plate, "P", sample.frame));
    if (!usesTexture(sample)) continue;
    open.ask(() => {
      need(texture, "no accepted picture names the texture");
      served(texture, "T", sample.frame);
    });
  }
  open.ask(() =>
    firstPin(
      samples,
      rows,
      texture,
      (at) => !unjudged && unbroken(judge.host, at + 1),
    ),
  );
  if (judge.leg === "retire")
    open.ask(() => heldRequest(judge, rows, texture, open));
  if (retires) open.ask(() => retirement(judge, rows, plate, texture, open));
}

/**
 * Leg retire: the request for T reached the host only after enough frames of
 * state R were captured with state 1 unacknowledged, and it got T.
 */
function heldRequest(
  judge: SceneJudge,
  rows: ResourceRow[],
  texture: string | undefined,
  open: Questions,
): void {
  need(texture, "no accepted picture names the texture");
  open.ask(() => {
    const asked = rows.find((r) => r.op === "http-get" && r.hash === texture);
    need(asked, "the host log has no request for T");
    requireFact(
      asked.status === 200,
      `the host answered ${asked.status} to the held request for T`,
    );
  });
  const { release } = hold(judge, "request", texture);
  need(
    finite(release.host_ordinal) && finite(release.t_us),
    "the release row does not say what was on record",
  );
  open.ask(() => {
    const picture = judge.observations.find(
      (r) =>
        r.event === "accepted" &&
        judge.scene.stepName(judge.joined(r).state.step) === "1",
    );
    need(picture, "state 1 was never accepted");
    const submitted = judge
      .connection(picture.stream_id)
      .records.find(
        (r) =>
          r.event === "ack" && r.stage === "submitted" && r.seq === picture.seq,
      );
    need(submitted, "state 1 was never acknowledged");
    // The relay and the capture tap read the same clock.
    requireFact(
      submitted.t_us > release.t_us!,
      "state 1 was acknowledged before the held request went on",
    );
  });
  open.ask(() => {
    const frames = new Set(
      judge.host
        .filter(
          (r) =>
            r.event === "sample" &&
            r.ordinal <= release.host_ordinal! &&
            judge.scene.stepName(judge.state(r.version).step) === "R",
        )
        .map((r) => r.frame),
    );
    if (frames.size >= 30) return;
    const reason = `only ${frames.size} frames of state R were captured before the held request went on`;
    need(
      unbroken(judge.host) && judge.host.length >= release.host_ordinal!,
      reason,
    );
    requireFact(false, reason);
  });
}

function liveResources(judge: SceneJudge): string {
  const { plate, texture } = payloads(judge);
  const open = openQuestions();
  for (const receiver of receivers(judge)) {
    // A table of the ordinary 2D side in the stream must not name T. Where no
    // picture is textured, its HUD gives it no image to name at all.
    for (const meta of receiver.stream ?? [])
      open.ask(() =>
        requireFact(
          !known(meta, "textures")?.some((t) =>
            texture ? t?.hash === texture : isHash(t?.hash),
          ),
          `the 2D side names ${texture ? "T" : "an image"} (${receiver.label} transaction ${meta.seq})`,
        ),
      );
    open.ask(() => void received(receiver));
    open.ask(() => liveOnReceiver(judge, receiver, plate, texture, open));
  }
  open.ask(() => liveOnHost(judge, plate, texture, open));
  // A table that is not there says nothing about what it named.
  for (const receiver of receivers(judge))
    open.ask(() => {
      for (const meta of received(receiver))
        if (meta.type === "transaction")
          need(
            meta.textures?.every((t) => t?.hash === null || isString(t?.hash)),
            `${receiver.label} texture table entry without a hash`,
          );
    });
  open.close();
  return "both ends held exactly the resources of each state, shared and unchanged while in use";
}

async function lateJoin(judge: SceneJudge): Promise<string> {
  const rows = [
    judge.transcript.receiver.filter((r) => r.event === "ready").at(-1),
    judge.transcript.receiver2?.find((r) => r.event === "ready"),
  ];
  const [continuous, joined] = rows;
  need(continuous && joined, "missing a complete picture of one receiver");
  const pictures = [];
  // What a picture cannot show counts only once nothing contradicts.
  let open: string | undefined;
  for (const row of [continuous, joined]) {
    const { state } = judge.joined(row);
    const step = judge.scene.stepName(state.step);
    requireFact(step === "2", `a compared picture is of state ${step}, not 2`);
    const score = await judge.score(row.png, state);
    const fault = score.fault();
    requireFact(!fault, fault ?? "");
    open ??= score.open();
    pictures.push(await judge.picture(row.png));
  }
  const [a, b] = pictures;
  requireFact(
    a.width === b.width &&
      a.height === b.height &&
      Buffer.from(a.data).equals(b.data),
    "the late joiner's picture differs from continuous play",
  );
  need(!open, open ?? "");
  return "the late joiner's first picture equals the first receiver's last one, both state 2";
}

async function holeClick(judge: SceneJudge): Promise<string> {
  const reference = judge.transcript.sibling;
  need(reference, "missing sibling leg local-reference");
  const recipient = (presses: HostRecord[]) =>
    presses[1] && known(presses[1], "recipient");
  // `pressed` is read, not asked for: a pick row without it would move every
  // later count.
  const presses = (host: HostRecord[]) =>
    host.filter((r) => r.event === "pick" && r.pressed === true);
  const here = recipient(presses(judge.host));
  const there = recipient(presses(reference.host));
  // One wrong recipient contradicts, whether or not the other is on record.
  requireFact(
    [here, there].every((hit) => !hit || hit === "B"),
    `the click through the hole hit ${here} here and ${there} in the local reference`,
  );
  need(here && there, "the click through the hole is not recorded");
  // Agreement with a reference that does not pass shows nothing.
  const own = await checkLeg(
    "local-reference",
    reference,
    judge.pictureCache,
    judge.scene,
  );
  need(
    own.verdict === "pass",
    `local reference does not pass: ${own.checks
      .filter((c) => c.verdict !== "pass")
      .map((c) => `${c.name} ${c.verdict}: ${c.reason}`)
      .join("; ")}`,
  );
  return "the click through A's hole hit B, here and in the local reference";
}

export function materialsChecks(judge: SceneJudge): SceneCheck[] {
  const checks: SceneCheck[] = [
    ["resource-requests", () => resourceRequests(judge)],
    ["waiting-frames", () => waitingFrames(judge)],
    ["live-resources", () => liveResources(judge)],
  ];
  if (judge.leg === "late-join")
    checks.push(["late-join", () => lateJoin(judge)]);
  if (judge.leg === "direct")
    checks.push(["hole-click", () => holeClick(judge)]);
  return checks;
}

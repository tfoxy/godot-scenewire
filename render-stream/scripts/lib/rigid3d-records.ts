/**
 * What the rows of the rigid 3D journals carry, and the reader that keeps a
 * rule from using a field the row lacks. A missing field is missing evidence:
 * no rule may compare or coerce it into an answer.
 */
import type { Transcript, Verdict } from "./rigid3d-checks";

export class Judgment extends Error {
  constructor(
    readonly verdict: Verdict,
    message: string,
  ) {
    super(message);
  }
}

export type Journal = "host" | "receiver" | "driver" | "live" | "relay";
/** Records only a scene reads, from files of their own. */
export type SceneJournal = "resources" | "probes" | "stream";
type AnyJournal = Journal | SceneJournal;

const STAMP = "ordinal:n process_frame:n physics_frame:n us:n";
const BARRIER = "neutral:b flushed:b deferred:b post_draw:b ok:b";
const JOURNALED = "observer_us:n ordinal:n process_frame:n run:s";

/**
 * Per journal and event, the fields every such row carries. A field its writer
 * can leave out is not listed. The letter is the type: n a finite number, s a
 * string, b a boolean, o an object, a an array, t a number or "none". A
 * trailing ? says that null is a value.
 */
type Events = Readonly<Record<string, string>>;
export type Table = Readonly<Record<Journal, Events>> &
  Readonly<Partial<Record<SceneJournal, Events>>>;

/** `rows` behind the guarded reader, with their gaps collected. */
export type Guard = <T extends object>(journal: SceneJournal, rows: T[]) => T[];

/** A scene's `records` with every row of them behind `guard`. */
export type GuardRecords = (records: unknown, guard: Guard) => unknown;

/** Every listed field that its writer may write as null, as "journal/event field". */
export function nullableFields(table: Table): string[] {
  const listed = Object.entries(table).flatMap(([journal, events]) =>
    Object.entries(events as Events).flatMap(([event, entries]) =>
      entries
        .split(" ")
        .filter((entry) => entry.endsWith("?"))
        .map((entry) => `${journal}/${event} ${entry.split(":")[0]}`),
    ),
  );
  const unlisted = Object.entries(NULL_VALUES).flatMap(([kind, names]) =>
    names.map((name) => `${kind} ${name}`),
  );
  return [...listed, ...unlisted];
}

/** What a scene's rows say of its objects. Every scene shares the rest. */
export interface ObjectFields {
  /** Of a host state, sample or refused row: listed before and after `camera`. */
  world: readonly [string, string];
  /** Of a receiver picture row. */
  picture: string;
}

/** The table of the scene whose rows name their objects by `objects`. */
export function journalTable(objects: ObjectFields): Table {
  const [before, after] = objects.world;
  const world = `hud:a ${before} camera:a? ${after}`;
  const picture = `${JOURNALED} camera:a encoding:s frame:n generation:n ${objects.picture} record_sha256:s seq:n session_id:s stream_id:s viewport:a`;
  return {
    host: {
      start: `${STAMP} binary_version:s capture_refused:b capture_sample:b capture_selected:b options:o pose:a set_rigid3d_view:b supports_parameters_only:b`,
      armed: `${STAMP} capture_frames:b shader_mode:s`,
      state: `${STAMP} ${world} cause:s version:n`,
      sample: `${STAMP} ${world} frame:n session_id:s version:n`,
      sample_dropped: `${STAMP} frame:n session_id:s version:n`,
      selected: `${STAMP} connection:n frame:n seq:n session_id:s stream_id:s`,
      refused: `${STAMP} ${world} adapter_reason:s frame:n reason:s session_id:s`,
      png: `${STAMP} frame:n path:s version:n`,
      ingress: `${STAMP} button:n kind:s position:a pressed:b`,
      pick: `${STAMP} button:n position:a pressed:b recipient:s transition:t`,
      closed: `${STAMP} ${BARRIER} release_seen:b`,
      drained: `${STAMP} ${BARRIER}`,
      track_opened: `${STAMP} source:n`,
      track_closed: `${STAMP} source:n reason:s`,
      track_message: `${STAMP} source:n source_ordinal:n`,
      track_received: `${STAMP} bytes:n result:s source:n source_ordinal:n`,
      end: `${STAMP} reason:s`,
    },
    receiver: {
      accepted: picture,
      draw: `${picture} png:s`,
      ready: `${picture} png:s`,
      // An ACK need not repeat what the picture carries.
      ack_sent: `${JOURNALED} frame:n generation:n seq:n session_id:s stream_id:s viewport:a sent_us:n stage:s`,
      // With no current picture the row names the stream alone.
      end_read: `${JOURNALED} generation:n session_id:s? stream_id:s`,
      submit_unresolved: `${picture} socket_state:n`,
      submit_waiting: `${picture} queued_us:n buffered:n filler_frames:n filler_wire_bytes:n`,
      submit_race_poll: `${picture} buffered_after:n buffered_before:n open:b packets:n deadline_us:n entered_us:n returned_us:n`,
      invalidated: `${JOURNALED} generation:n reason:s session_id:s? stream_id:s`,
      policies: `${JOURNALED} parameters_only:b reject_resource_redirects:b replay_control:s`,
      session: `${JOURNALED} generation:n session_id:s stream_id:s`,
    },
    driver: {
      complete: "count:n journal_offset:n ordinal:n step:n",
      stopped: "count:n journal_offset:n ordinal:n reason:s run:s",
      send: "epoch:n journal_offset:n kind:s ordinal:n run:s seq:n step:n",
      consider: "journal_offset:n ordinal:n step:n verdict:s",
    },
    live: {
      hello: "frame:n t_us:n protocol:s",
      open: "frame:n t_us:n connection:n stream_id:s version:n",
      frame: "frame:n t_us:n sent:o? state:s",
      // A resync read while closing is journaled as an ack without a stage.
      ack: "frame:n t_us:n seq:n stream_id:s credited:b ignored:s?",
      resync: "frame:n t_us:n seq:n stream_id:s credited:b ignored:s? reason:s",
      close: "frame:n t_us:n closed_by:s code:n reason:s",
      error: "frame:n t_us:n detail:s reason:s",
    },
    relay: {
      frame: "ordinal:n t_us:n direction:s side:s opcode:n length:n sha256:s",
      cut: "ordinal:n t_us:n reason:s seq:n",
      "cut-armed": "ordinal:n t_us:n",
      fault: "ordinal:n t_us:n kind:s",
    },
  };
}

/** Fields outside the table where null is a value and not an absence. */
const NULL_VALUES: Record<string, readonly string[]> = {
  "receiver/invalidated": ["failed_seq"],
};

/** The field that names a row's kind: the received stream's metas have `type`. */
const kindField = (journal: AnyJournal) =>
  journal === "stream" ? "type" : "event";

/**
 * The row's kind in the table, or undefined when its event names none. The
 * capture tap writes its per-frame rows without an event, so on its journal a
 * null one is that kind too. An event is never coerced: any value may stand in
 * a damaged journal.
 */
function kindOf(journal: AnyJournal, row: object): string | undefined {
  const event = (row as Record<string, unknown>)[kindField(journal)];
  if (journal === "live" && event == null) return `${journal}/frame`;
  return typeof event === "string" && event !== ""
    ? `${journal}/${event}`
    : undefined;
}

/** The gap in the row's event itself. Only the tap's frame rows omit it. */
function eventGap(journal: AnyJournal, row: object): string | undefined {
  const name = kindField(journal);
  const event = (row as Record<string, unknown>)[name];
  if (journal === "live" && event === undefined) return undefined;
  if (typeof event === "string" && event !== "") return undefined;
  return `${event == null ? "missing" : "invalid"} ${journal} field ${name}`;
}

const TYPES: Record<string, (value: unknown) => boolean> = {
  n: Number.isFinite,
  s: (value) => typeof value === "string",
  b: (value) => typeof value === "boolean",
  o: (value) => typeof value === "object" && !Array.isArray(value),
  a: Array.isArray,
  t: (value) => value === "none" || Number.isFinite(value),
};

interface Field {
  type: (value: unknown) => boolean;
  nullable: boolean;
}

/** One table as the reader uses it, with the readers made under it. */
interface Compiled {
  fields: ReadonlyMap<string, ReadonlyMap<string, Field>>;
  /** The reader of each row already wrapped. */
  readers: WeakMap<object, object>;
}

/** Kept by table, so that no table answers for the rows of another. */
const compiled = new WeakMap<Table, Compiled>();

function compile(table: Table): Compiled {
  let found = compiled.get(table);
  if (found) return found;
  const fields = new Map(
    Object.entries(table).flatMap(([journal, events]) =>
      Object.entries(events as Events).map(([event, entries]) => [
        `${journal}/${event}`,
        new Map(
          entries.split(" ").map((entry) => {
            const [name, type] = entry.split(":");
            return [
              name,
              { type: TYPES[type[0]], nullable: type.endsWith("?") },
            ] as const;
          }),
        ),
      ]),
    ),
  );
  found = { fields, readers: new WeakMap() };
  compiled.set(table, found);
  return found;
}

function gap(value: unknown, field: Field): "missing" | "invalid" | undefined {
  if (value === undefined) return "missing";
  if (value === null) return field.nullable ? undefined : "missing";
  return field.type(value) ? undefined : "invalid";
}

/** The row, journal and table behind each reader. */
const sources = new WeakMap<
  object,
  { row: object; journal: AnyJournal; table: Compiled }
>();

function read<T extends object>(
  table: Compiled,
  journal: AnyJournal,
  row: T,
): T {
  // A reader is read again as its row, under the table of this reading.
  const raw = (sources.get(row)?.row ?? row) as T;
  const known = table.readers.get(raw);
  if (known) return known as T;
  const reader = new Proxy(raw, {
    get(target, name) {
      const values = target as Record<string | symbol, unknown>;
      const value = values[name];
      if (typeof name !== "string") return value;
      const kind = kindOf(journal, values) ?? "";
      const field = table.fields.get(kind)?.get(name);
      if (field) {
        const found = gap(value, field);
        if (found)
          throw new Judgment("unknown", `${found} ${kind} field ${name}`);
        return value;
      }
      return value === null && !NULL_VALUES[kind]?.includes(name)
        ? undefined
        : value;
    },
  });
  table.readers.set(raw, reader);
  sources.set(reader, { row: raw, journal, table });
  return reader;
}

/**
 * The field, or undefined when the row lacks it. Only for a rule that must
 * weigh other facts beside a gap; every other rule reads the field directly.
 */
export function known<T extends object, K extends keyof T>(
  row: T,
  field: K,
): T[K] | undefined {
  try {
    return row[field];
  } catch (error) {
    if (error instanceof Judgment) return undefined;
    throw error;
  }
}

/** A row read as `row` is, with some fields replaced. */
export function amended<T extends object>(row: T, changes: Partial<T>): T {
  const source = sources.get(row);
  return source
    ? read(source.table, source.journal, { ...(source.row as T), ...changes })
    : { ...row, ...changes };
}

/**
 * The transcript with every row behind the guarded reader, and each event name
 * and listed field of `table` that some row lacks. A row read twice under one
 * table stays one object. `guardRecords` does the same for the records the
 * scene read itself. The sibling leg's rows get the reader too; its gaps are
 * its own judgment's.
 */
export function guardTranscript(
  transcript: Transcript,
  table: Table,
  guardRecords?: GuardRecords,
): {
  transcript: Transcript;
  gaps: string[];
} {
  const own = compile(table);
  const gaps = new Set<string>();
  function guard<T extends object>(journal: AnyJournal, rows: T[]): T[] {
    return rows.map((row) => {
      const reader = read(own, journal, row);
      const source = sources.get(reader)?.row as Record<string, unknown>;
      const unnamed = eventGap(journal, source);
      if (unnamed) gaps.add(unnamed);
      const kind = kindOf(journal, source) ?? "";
      for (const [name, field] of own.fields.get(kind) ?? []) {
        const found = gap(source[name], field);
        if (found) gaps.add(`${found} ${kind} field ${name}`);
      }
      return reader;
    });
  }
  return {
    transcript: {
      ...transcript,
      host: guard("host", transcript.host),
      receiver: guard("receiver", transcript.receiver),
      receiver2:
        transcript.receiver2 && guard("receiver", transcript.receiver2),
      driver: guard("driver", transcript.driver),
      driver2: transcript.driver2 && guard("driver", transcript.driver2),
      live: transcript.live.map((connection) => ({
        ...connection,
        records: guard("live", connection.records),
      })),
      relay: transcript.relay && guard("relay", transcript.relay),
      ...(guardRecords && transcript.sceneRecords
        ? { sceneRecords: guardRecords(transcript.sceneRecords, guard) }
        : {}),
      ...(transcript.sibling
        ? {
            sibling: guardTranscript(transcript.sibling, table, guardRecords)
              .transcript,
          }
        : {}),
    },
    gaps: [...gaps],
  };
}

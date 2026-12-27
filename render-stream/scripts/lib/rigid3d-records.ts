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

type Journal = "host" | "receiver" | "driver" | "live" | "relay";

const STAMP = "ordinal:n process_frame:n physics_frame:n us:n";
const BARRIER = "neutral:b flushed:b deferred:b post_draw:b ok:b";
const WORLD = "hud:a rear:a rear_mesh:o camera:a? front:a? front_mesh:o?";
const JOURNALED = "observer_us:n ordinal:n process_frame:n run:s";
const PICTURE = `${JOURNALED} camera:a encoding:s frame:n generation:n meshes:a record_sha256:s seq:n session_id:s stream_id:s viewport:a`;

/**
 * Per journal and event, the fields every such row carries. A field its writer
 * can leave out is not listed. The letter is the type: n a finite number, s a
 * string, b a boolean, o an object, a an array, t a number or "none". A
 * trailing ? says that null is a value.
 */
export const TABLE: Record<Journal, Record<string, string>> = {
  host: {
    start: `${STAMP} binary_version:s capture_refused:b capture_sample:b capture_selected:b options:o pose:a set_rigid3d_view:b supports_parameters_only:b`,
    armed: `${STAMP} capture_frames:b shader_mode:s`,
    state: `${STAMP} ${WORLD} cause:s version:n`,
    sample: `${STAMP} ${WORLD} frame:n session_id:s version:n`,
    sample_dropped: `${STAMP} frame:n session_id:s version:n`,
    selected: `${STAMP} connection:n frame:n seq:n session_id:s stream_id:s`,
    refused: `${STAMP} ${WORLD} adapter_reason:s frame:n reason:s session_id:s`,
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
    accepted: PICTURE,
    draw: `${PICTURE} png:s`,
    ready: `${PICTURE} png:s`,
    // An ACK need not repeat what the picture carries.
    ack_sent: `${JOURNALED} frame:n generation:n seq:n session_id:s stream_id:s viewport:a sent_us:n stage:s`,
    // With no current picture the row names the stream alone.
    end_read: `${JOURNALED} generation:n session_id:s? stream_id:s`,
    submit_unresolved: `${PICTURE} socket_state:n`,
    submit_waiting: `${PICTURE} queued_us:n buffered:n filler_frames:n filler_wire_bytes:n`,
    submit_race_poll: `${PICTURE} buffered_after:n buffered_before:n open:b packets:n deadline_us:n entered_us:n returned_us:n`,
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

/** Fields outside the table where null is a value and not an absence. */
const NULL_VALUES: Record<string, readonly string[]> = {
  "receiver/invalidated": ["failed_seq"],
};

/**
 * The row's kind in the table, or undefined when its event names none. The
 * capture tap writes its per-frame rows without an event, so on its journal a
 * null one is that kind too. An event is never coerced: any value may stand in
 * a damaged journal.
 */
function kindOf(journal: Journal, row: object): string | undefined {
  const { event } = row as { event?: unknown };
  if (journal === "live" && event == null) return `${journal}/frame`;
  return typeof event === "string" && event !== ""
    ? `${journal}/${event}`
    : undefined;
}

/** The gap in the row's event itself. Only the tap's frame rows omit it. */
function eventGap(journal: Journal, row: object): string | undefined {
  const { event } = row as { event?: unknown };
  if (journal === "live" && event === undefined) return undefined;
  if (typeof event === "string" && event !== "") return undefined;
  return `${event == null ? "missing" : "invalid"} ${journal} field event`;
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

const FIELDS = new Map<string, ReadonlyMap<string, Field>>(
  Object.entries(TABLE).flatMap(([journal, events]) =>
    Object.entries(events).map(([event, fields]) => [
      `${journal}/${event}`,
      new Map(
        fields.split(" ").map((entry) => {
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

function gap(value: unknown, field: Field): "missing" | "invalid" | undefined {
  if (value === undefined) return "missing";
  if (value === null) return field.nullable ? undefined : "missing";
  return field.type(value) ? undefined : "invalid";
}

/** The reader of each row already wrapped, and of each reader itself. */
const readers = new WeakMap<object, object>();
/** The row and journal behind each reader. */
const sources = new WeakMap<object, { row: object; journal: Journal }>();

function read<T extends object>(journal: Journal, row: T): T {
  const known = readers.get(row);
  if (known) return known as T;
  const reader = new Proxy(row, {
    get(target, name) {
      const values = target as Record<string | symbol, unknown>;
      const value = values[name];
      if (typeof name !== "string") return value;
      const kind = kindOf(journal, values) ?? "";
      const field = FIELDS.get(kind)?.get(name);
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
  readers.set(row, reader);
  readers.set(reader, reader);
  sources.set(reader, { row, journal });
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
    ? read(source.journal, { ...(source.row as T), ...changes })
    : { ...row, ...changes };
}

/**
 * The transcript with every row behind the guarded reader, and each event name
 * and listed field that some row lacks. A row read twice stays one object.
 */
export function guardTranscript(transcript: Transcript): {
  transcript: Transcript;
  gaps: string[];
} {
  const gaps = new Set<string>();
  function guard<T extends object>(journal: Journal, rows: T[]): T[] {
    return rows.map((row) => {
      const reader = read(journal, row);
      const source = sources.get(reader)?.row as Record<string, unknown>;
      const unnamed = eventGap(journal, source);
      if (unnamed) gaps.add(unnamed);
      const kind = kindOf(journal, source) ?? "";
      for (const [name, field] of FIELDS.get(kind) ?? []) {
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
    },
    gaps: [...gaps],
  };
}

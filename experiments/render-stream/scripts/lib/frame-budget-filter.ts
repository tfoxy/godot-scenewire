#!/usr/bin/env -S pnpm exec tsx --conditions=development
import { createWriteStream } from "node:fs";
import { resolve } from "node:path";
import { Readable } from "node:stream";
import { pipeline } from "node:stream/promises";
import { fileURLToPath } from "node:url";
import { createGzip } from "node:zlib";
import {
  frameBudget,
  readTrace,
  type TraceEvent,
  windowFrameBudgets,
} from "./frame-budget";

type Trace = { traceEvents: TraceEvent[] };

function matches(category: string, pattern: string): boolean {
  const expression = pattern
    .split("*")
    .map((part) => part.replace(/[.*+?^${}()|[\]\\]/g, "\\$&"))
    .join(".*");
  return new RegExp(`^${expression}$`).test(category);
}

/** Chrome includes win over exclusions; disabled categories require an exact include. */
// Exclusions are supported offline; the bench collector takes includes only.
export function recorded(
  cat: string | undefined,
  categories: readonly string[],
): boolean {
  const includes = categories.filter((c) => !c.startsWith("-"));
  const excludes = categories
    .filter((c) => c.startsWith("-"))
    .map((c) => c.slice(1));
  return (cat ?? "")
    .split(",")
    .filter(Boolean)
    .some((category) => {
      if (category.startsWith("disabled-by-default-"))
        return includes.includes(category);
      if (includes.length)
        return includes.some((pattern) => matches(category, pattern));
      return !excludes.some((pattern) => matches(category, pattern));
    });
}

export function filterTrace<T extends Trace>(
  trace: T,
  categories: readonly string[],
): T {
  return {
    ...trace,
    traceEvents: trace.traceEvents.filter(
      (e) => e.ph === "M" || recorded(e.cat, categories),
    ),
  };
}

/** Bytes count JSON-serialized events, excluding envelope and array delimiters. */
export function categoryCensus(trace: Trace) {
  const exact = new Map<string, { events: number; bytes: number }>();
  const single = new Map<string, { events: number; bytes: number }>();
  let totalBytes = 0;
  for (const event of trace.traceEvents) {
    const bytes = Buffer.byteLength(JSON.stringify(event));
    totalBytes += bytes;
    const cat = event.cat ?? "";
    const add = (map: typeof exact, category: string) => {
      const row = map.get(category) ?? { events: 0, bytes: 0 };
      row.events++;
      row.bytes += bytes;
      map.set(category, row);
    };
    add(exact, cat);
    for (const category of new Set(cat.split(","))) add(single, category);
  }
  const rows = (map: typeof exact) =>
    [...map]
      .map(([category, row]) => ({
        category,
        ...row,
        share: totalBytes ? row.bytes / totalBytes : 0,
      }))
      .sort(
        (a, b) => b.bytes - a.bytes || a.category.localeCompare(b.category),
      );
  return { totalBytes, exact: rows(exact), single: rows(single) };
}

function firstDifference(a: unknown, b: unknown, path = "$"): string | null {
  if (JSON.stringify(a) === JSON.stringify(b)) return null;
  if (
    a !== null &&
    b !== null &&
    typeof a === "object" &&
    typeof b === "object"
  ) {
    if (Array.isArray(a) && Array.isArray(b)) {
      for (let i = 0; i < Math.max(a.length, b.length); i++) {
        const diff = firstDifference(a[i], b[i], `${path}[${i}]`);
        if (diff) return diff;
      }
    } else {
      const left = a as Record<string, unknown>;
      const right = b as Record<string, unknown>;
      for (const key of new Set([
        ...Object.keys(left),
        ...Object.keys(right),
      ])) {
        const diff = firstDifference(left[key], right[key], `${path}.${key}`);
        if (diff) return diff;
      }
    }
  }
  return path;
}

/** Select the analysis from the original marks, so losing marks cannot hide a difference. */
export function compareBudgets(
  trace: Trace,
  categories: readonly string[],
): string | null {
  const hasMarks = trace.traceEvents.some((e) =>
    /^rs-bench:w:\d+:\d+:(start|end)$/.test(e.name ?? ""),
  );
  const analyze = (input: Trace) =>
    hasMarks ? windowFrameBudgets(input) : frameBudget(input);
  const original = analyze(trace);
  let filtered: ReturnType<typeof analyze>;
  try {
    filtered = analyze(filterTrace(trace, categories));
  } catch (error) {
    return `$ (filtered analysis failed: ${error instanceof Error ? error.message : String(error)})`;
  }
  return firstDifference(original, filtered);
}

// Keep one event-sized string in the output stream rather than serializing the entire trace.
async function* serializeTrace(trace: Trace) {
  yield "{";
  let first = true;
  for (const [key, value] of Object.entries(trace)) {
    if (!first) yield ",";
    first = false;
    yield `${JSON.stringify(key)}:`;
    if (key === "traceEvents") {
      yield "[";
      for (let i = 0; i < trace.traceEvents.length; i++)
        yield `${i ? "," : ""}${JSON.stringify(trace.traceEvents[i])}`;
      yield "]";
    } else yield JSON.stringify(value);
  }
  yield "}\n";
}

export async function traceCategoryCli(
  argv: string[],
  log = console.log,
): Promise<number> {
  const [command, input, ...rest] = argv;
  const usage =
    "usage: frame-budget-filter.ts census <trace> | filter <trace> <out> --categories a,b,c | equiv <trace> --categories a,b,c";
  if (!input || !["census", "filter", "equiv"].includes(command ?? ""))
    throw new Error(usage);
  let categories: string[] = [];
  const out = command === "filter" ? rest.shift() : undefined;
  if (command === "census") {
    if (rest.length) throw new Error(usage);
  } else {
    if (
      (command === "filter" && !out) ||
      rest.length !== 2 ||
      rest[0] !== "--categories"
    )
      throw new Error(usage);
    categories = rest[1].split(",").map((c) => c.trim());
    if (categories.some((c) => !c || c === "-"))
      throw new Error("--categories requires a non-empty comma list");
  }
  if (out && resolve(input) === resolve(out))
    throw new Error("output must differ from input");
  const trace = await readTrace(input);
  if (command === "census") {
    const census = categoryCensus(trace);
    log(
      `total: ${trace.traceEvents.length} events, ${census.totalBytes} serialized event bytes`,
    );
    for (const [title, rows] of [
      ["exact cat", census.exact],
      ["single category", census.single],
    ] as const) {
      log(`${title}\tevents\tbytes\tshare`);
      for (const row of rows)
        log(
          `${JSON.stringify(row.category)}\t${row.events}\t${row.bytes}\t${(100 * row.share).toFixed(2)}%`,
        );
    }
    return 0;
  }
  if (command === "equiv") {
    const diff = compareBudgets(trace, categories);
    log(diff ? `different at ${diff}` : "identical");
    return diff ? 1 : 0;
  }
  const source = Readable.from(serializeTrace(filterTrace(trace, categories)));
  if (out?.endsWith(".gz"))
    await pipeline(source, createGzip(), createWriteStream(out));
  else await pipeline(source, createWriteStream(out!));
  return 0;
}

if (
  process.argv[1] &&
  resolve(process.argv[1]) === fileURLToPath(import.meta.url)
) {
  traceCategoryCli(process.argv.slice(2)).then(
    (code) => {
      process.exitCode = code;
    },
    (error) => {
      console.error(error instanceof Error ? error.message : String(error));
      process.exitCode = 1;
    },
  );
}

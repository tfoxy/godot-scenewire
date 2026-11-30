import { createReadStream, createWriteStream } from "node:fs";
import {
  copyFile,
  mkdir,
  readdir,
  readFile,
  rm,
  writeFile,
} from "node:fs/promises";
import { join } from "node:path";
import { pipeline } from "node:stream/promises";
import { createGzip } from "node:zlib";
import sharp from "../../../../packages/test-harness/node_modules/sharp/lib/index.js";

import { type WatchdogSample, watchdogVerdict } from "./browser-harness";

type Row = {
  repeat?: number;
  window?: number;
  arm?: string;
  harness_valid?: boolean;
  harness_reasons?: string[];
  watchdog?: WatchdogSample;
  warmup?: boolean;
  error?: string | null;
  measured_s?: number;
  canvas?: { width: number; height: number };
  measured?: { frames?: number; first_seq?: number; last_seq?: number };
  raf?: { tp_ms?: number };
  samples?: { seq?: number; kind?: string; timestamp_ms?: number }[];
};
export interface LegResult {
  ok: boolean;
  measured_s?: number;
  notes?: string[];
}
async function entries(dir: string) {
  return readdir(dir, { withFileTypes: true }).catch(() => []);
}
async function lift(source: string, target: string) {
  await mkdir(target, { recursive: true });
  const budgets = (await entries(source))
    .filter(
      (entry) => entry.isFile() && /^frame-budget\..+\.json$/.test(entry.name),
    )
    .map((entry) => entry.name);
  for (const name of ["result.json", "frame-budget.json", ...budgets]) {
    await copyFile(join(source, name), join(target, name)).catch(
      (error: NodeJS.ErrnoException) => {
        if (error.code !== "ENOENT") throw error;
      },
    );
  }
  for (const name of ["trace.json", "trace.pb"]) {
    const compressed = join(target, `${name}.gz`);
    try {
      await copyFile(join(source, `${name}.gz`), compressed);
      continue;
    } catch (error) {
      if ((error as NodeJS.ErrnoException).code !== "ENOENT") throw error;
    }
    const trace = join(source, name);
    try {
      await pipeline(
        createReadStream(trace),
        createGzip(),
        createWriteStream(compressed),
      );
      await rm(trace);
    } catch (error) {
      if ((error as NodeJS.ErrnoException).code !== "ENOENT") throw error;
      await rm(compressed, { force: true });
    }
  }
}

function measuredSeconds(row: Row, notes: string[]): number | undefined {
  if (
    row.measured_s !== undefined &&
    Number.isFinite(row.measured_s) &&
    row.measured_s >= 0
  )
    return row.measured_s;
  const samples = (row.samples ?? []).filter(
    (s) =>
      s.kind === "transaction" &&
      (row.measured?.first_seq == null ||
        (s.seq != null && s.seq >= row.measured.first_seq)) &&
      (row.measured?.last_seq == null ||
        (s.seq != null && s.seq <= row.measured.last_seq)),
  );
  const firstMs = samples[0]?.timestamp_ms;
  const lastMs = samples.at(-1)?.timestamp_ms;
  if (
    firstMs !== undefined &&
    lastMs !== undefined &&
    Number.isFinite(firstMs) &&
    Number.isFinite(lastMs) &&
    lastMs >= firstMs
  ) {
    return (lastMs - firstMs) / 1000;
  } else {
    const frames = row.measured?.frames ?? samples.length;
    const interval = row.raf?.tp_ms;
    if (
      frames > 0 &&
      interval !== undefined &&
      Number.isFinite(interval) &&
      interval > 0
    ) {
      notes.push(
        "measured_s fallback: measured frames × rAF interval p50; result has no measured frame timestamps.",
      );
      return (frames * interval) / 1000;
    } else
      notes.push(
        "measured_s unavailable: result lacks frame timestamps and frames/interval p50.",
      );
  }
}

type PageResult = {
  arm?: string;
  clock?: { offset_ms: number; rtt_ms: number };
  results: Row[];
};
const STREAMS = [
  "conditions",
  "cpu_freq",
  "meminfo",
  "gpu_memory",
  "foreground",
  "page_marks",
] as const;
type Poll = { t_ms: number; end_ms?: number };
type DeviceSamples = { started_at: string } & Partial<
  Record<(typeof STREAMS)[number], Poll[]>
>;

function rowVerdict(row: Row) {
  // Older copied pages have no harness annotation; use the same watchdog/error rule.
  const verdict = row.watchdog
    ? watchdogVerdict(row.watchdog)
    : { valid: true, reasons: [] };
  return {
    valid: row.harness_valid ?? (verdict.valid && !row.error),
    reasons: row.harness_reasons ?? [
      ...verdict.reasons,
      ...(row.error ? [row.error] : []),
    ],
  };
}

/** Gap start_ms/end_ms use the sampler clock; null means the clock evidence is unavailable. */
function gapEntries(
  page: PageResult,
  attempt: string,
  samples?: DeviceSamples,
) {
  return page.results
    .filter((row) => !row.warmup)
    .flatMap((row) => {
      const watchdog = row.watchdog;
      if (!watchdog) return [];
      return watchdog.longGaps
        .filter(
          (gap) =>
            watchdogVerdict({
              ...watchdog,
              longGaps: [gap],
            }).uncausedGapsMs.length > 0,
        )
        .map((gap) => {
          // epoch_ms is the current rAF callback: the gap ends there, one interval after its start.
          const end =
            samples && page.clock && gap.epoch_ms !== undefined
              ? gap.epoch_ms -
                page.clock.offset_ms -
                Date.parse(samples.started_at)
              : NaN;
          const end_ms = Number.isFinite(end) ? end : null;
          const start_ms = end_ms === null ? null : end_ms - gap.gapMs;
          const polls = Object.fromEntries(
            start_ms === null || end_ms === null
              ? []
              : STREAMS.map((stream) => {
                  // Old sampler JSON has only t_ms; retain it as a point sample.
                  const records = (samples?.[stream] ?? []).map((p) => ({
                    stream,
                    t_ms: p.t_ms,
                    end_ms: p.end_ms ?? p.t_ms,
                  }));
                  return [
                    stream,
                    {
                      overlaps: records.filter(
                        (p) => p.t_ms <= end_ms && p.end_ms >= start_ms,
                      ),
                      before:
                        records
                          .filter((p) => p.end_ms < start_ms)
                          .sort((a, b) => b.end_ms - a.end_ms)[0] ?? null,
                      after:
                        records
                          .filter((p) => p.t_ms > end_ms)
                          .sort((a, b) => a.t_ms - b.t_ms)[0] ?? null,
                    },
                  ];
                }),
          );
          return {
            attempt,
            repeat: row.repeat ?? null,
            window: row.window ?? null,
            arm: row.arm ?? page.arm ?? null,
            gapMs: gap.gapMs,
            prevWorkMs: gap.prevWorkMs,
            frame: gap.frame ?? null,
            seq: gap.seq ?? null,
            epoch_ms: gap.epoch_ms ?? null,
            start_ms,
            end_ms,
            polls,
          };
        });
    });
}

/** Lift the final page attempt and retain the first attempt when a page needs a retry. */
export async function postGate7Leg(
  dir: string,
  benchOk: boolean,
): Promise<LegResult> {
  const run = join(dir, "run");
  const pages = join(run, "g7x-pages");
  const names = (await entries(pages)).map((e) => e.name).sort();
  const stem = (suffix: string) =>
    names
      .find((n) => n.endsWith(suffix) || n.endsWith(`${suffix}.json`))
      ?.replace(/\.json$/, "");
  const rerun = stem("-r1-rerun");
  const first = stem("-r1");
  const final = rerun ?? first;
  const notes: string[] = [];
  const liftPage = async (name: string, target: string) => {
    if (names.includes(name)) await lift(join(pages, name), target);
    else {
      await mkdir(target, { recursive: true });
      await copyFile(join(pages, `${name}.json`), join(target, "result.json"));
    }
  };
  if (rerun && first) {
    await liftPage(first, join(dir, "attempt1"));
    notes.push("Used page rerun; first attempt retained in attempt1.");
  }
  if (final) await liftPage(final, dir);
  const result = JSON.parse(
    await readFile(join(dir, "result.json"), "utf8"),
  ) as PageResult;
  const attempts = [{ attempt: "final", page: result }];
  if (rerun && first)
    attempts.push({
      attempt: "attempt1",
      page: JSON.parse(
        await readFile(join(dir, "attempt1", "result.json"), "utf8"),
      ) as PageResult,
    });
  const samplerFile = (await entries(run)).find(
    (e) => e.isFile() && /^device-samples-.+\.json$/.test(e.name),
  );
  const samples = samplerFile
    ? (JSON.parse(
        await readFile(join(run, samplerFile.name), "utf8"),
      ) as DeviceSamples)
    : undefined;
  await writeFile(
    join(dir, "watchdog-gaps.json"),
    `${JSON.stringify(
      attempts.flatMap(({ page, attempt }) =>
        gapEntries(page, attempt, samples),
      ),
      null,
      2,
    )}\n`,
  );
  for (const { page, attempt } of attempts) {
    for (const row of page.results.filter(
      (r) => !r.warmup && !rowVerdict(r).valid,
    )) {
      notes.push(
        `Dropped ${attempt} repeat ${row.repeat ?? "unknown"}, window ${row.window ?? "page"}, arm ${row.arm ?? page.arm ?? "page"}: ${rowVerdict(row).reasons.join("; ")}`,
      );
    }
  }
  const rows = result.results.filter((r) => !r.warmup);
  if (!rows.length) throw new Error("Expected at least one measured row");
  // Multiple windows/arms share one page; only valid final-attempt rows contribute measured time.
  const durations = rows
    .filter((row) => rowVerdict(row).valid)
    .map((row) => measuredSeconds(row, notes));
  const measured_s = durations.every((s) => s !== undefined)
    ? durations.reduce((sum, s) => sum + s, 0)
    : undefined;
  for (const row of rows) if (row.error) notes.push(`Page error: ${row.error}`);
  const row = rows[0];
  for (const nonce of await entries(join(run, "evidence"))) {
    if (!nonce.isDirectory()) continue;
    const evidence = join(run, "evidence", nonce.name);
    for (const shot of await entries(evidence)) {
      if (!shot.name.startsWith("shot-") || !shot.name.endsWith(".rgba"))
        continue;
      const path = join(evidence, shot.name);
      const data = await readFile(path);
      let width = row.canvas?.width ?? 0;
      let height = row.canvas?.height ?? 0;
      if (data.length !== width * height * 4) {
        const pixels = data.length / 4;
        height = Math.round(Math.sqrt((pixels * 9) / 16));
        width = pixels / height;
      }
      if (
        !(
          width > 0 &&
          height > 0 &&
          Number.isInteger(width) &&
          data.length === width * height * 4
        )
      ) {
        notes.push(`Kept ${shot.name}: cannot determine RGBA dimensions.`);
        continue;
      }
      await mkdir(join(dir, "shots"), { recursive: true });
      await sharp(data, { raw: { width, height, channels: 4 } })
        .png()
        .toFile(join(dir, "shots", shot.name.replace(/\.rgba$/, ".png")));
      await rm(path);
    }
  }
  await rm(join(run, "site"), { recursive: true, force: true });
  return {
    ok: benchOk && rows.every((r) => !r.error),
    ...(measured_s === undefined ? {} : { measured_s }),
    ...(notes.length ? { notes } : {}),
  };
}

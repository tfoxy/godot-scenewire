import { createReadStream, createWriteStream } from "node:fs";
import { copyFile, mkdir, readdir, readFile, rm } from "node:fs/promises";
import { join } from "node:path";
import { pipeline } from "node:stream/promises";
import { createGzip } from "node:zlib";
import sharp from "../../../../packages/test-harness/node_modules/sharp/lib/index.js";

type Row = {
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
  const trace = join(source, "trace.json");
  try {
    await pipeline(
      createReadStream(trace),
      createGzip(),
      createWriteStream(join(target, "trace.json.gz")),
    );
    await rm(trace);
  } catch (error) {
    if ((error as NodeJS.ErrnoException).code !== "ENOENT") throw error;
    await rm(join(target, "trace.json.gz"), { force: true });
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

/** Lift the final page attempt, retaining a watchdog's first attempt separately. */
export async function postGate7Leg(
  dir: string,
  benchOk: boolean,
): Promise<LegResult> {
  const run = join(dir, "run");
  const pages = join(run, "g7x-pages");
  const names = (await entries(pages)).map((e) => e.name).sort();
  const rerun = names.find((n) => n.endsWith("-r1-rerun"));
  const first = names.find((n) => n.endsWith("-r1"));
  const final = rerun ?? first;
  const notes: string[] = [];
  if (rerun && first) {
    await lift(join(pages, first), join(dir, "attempt1"));
    notes.push("Used watchdog rerun; first attempt retained in attempt1.");
  }
  if (final) await lift(join(pages, final), dir);
  else {
    const raw =
      names.find((n) => n.endsWith("-r1-rerun.json")) ??
      names.find((n) => n.endsWith("-r1.json"));
    if (raw) await copyFile(join(pages, raw), join(dir, "result.json"));
  }
  const result = JSON.parse(
    await readFile(join(dir, "result.json"), "utf8"),
  ) as { results: Row[] };
  const rows = result.results.filter((r) => !r.warmup);
  if (!rows.length) throw new Error("Expected at least one measured row");
  // Multiple windows/arms share one page; count only their measured durations.
  const durations = rows.map((row) => measuredSeconds(row, notes));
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

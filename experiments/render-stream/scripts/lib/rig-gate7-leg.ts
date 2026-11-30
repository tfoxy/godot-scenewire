import { type ChildProcess, spawn } from "node:child_process";
import { mkdir, readdir, readFile, writeFile } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { type LegResult, postGate7Leg } from "./gate7-leg-post";

const scripts = resolve(dirname(fileURLToPath(import.meta.url)), "..");
const root = resolve(scripts, "../../..");
export interface LegArgs {
  input: string;
  from: number;
  to: number;
  rs_build: string;
  arm?: string;
  shot_seqs?: number[] | string;
  extra_query?: string;
  windows?: string;
  arms_json?: string;
  rs_sabotage?: string[] | string;
  trace_seconds?: number;
  trace_compression?: "gzip" | "none";
  /** Defaults to proto with host conversion; json opts into on-device JSON export. */
  trace_format?: "json" | "proto";
  /** Override the collector's included categories for this leg. */
  trace_categories?: string[] | string;
  repeats?: number;
  warm_frames?: number;
  gate7_env?: "device" | "desktop";
}
/** Opt-in only: an omitted leg argument preserves the existing bench argv. */
export function warmFramesArgv(frames: number | undefined): string[] {
  if (frames === undefined) return [];
  if (!Number.isSafeInteger(frames) || frames < 1)
    throw new Error("warm_frames must be a positive integer");
  return ["--warm-frames", String(frames)];
}
function list(value: string | (string | number)[]) {
  return Array.isArray(value) ? value.join(",") : value;
}
function exec(command: string, args: string[]): Promise<void> {
  return new Promise((ok, fail) => {
    const child = spawn(command, args, { stdio: "inherit" });
    child.on("error", fail);
    child.on("exit", (code, signal) =>
      code === 0
        ? ok()
        : fail(new Error(`${command} exited ${code ?? signal}`)),
    );
  });
}
async function processGroup(pid: number): Promise<number> {
  const stat = await readFile(`/proc/${pid}/stat`, "utf8");
  return Number(stat.slice(stat.lastIndexOf(")") + 2).split(" ")[2]);
}
async function stopGroup() {
  // Rig owns this private process group. Keep the bench inside it so even a timeout's
  // SIGKILL reaches its servers; on normal exit, stop peers without killing the adapter.
  for (const signal of ["SIGTERM", "SIGKILL"] as const) {
    await Promise.all(
      (await readdir("/proc")).map(async (entry) => {
        if (!/^\d+$/.test(entry)) return;
        const pid = Number(entry);
        if (pid === process.pid) return;
        try {
          if ((await processGroup(pid)) === process.pid)
            process.kill(pid, signal);
        } catch (error) {
          if (
            (error as NodeJS.ErrnoException).code !== "ESRCH" &&
            (error as NodeJS.ErrnoException).code !== "ENOENT"
          )
            throw error;
        }
      }),
    );
    if (signal === "SIGTERM") await new Promise((r) => setTimeout(r, 200));
  }
}
export async function runLeg(): Promise<number> {
  const dir = process.env.RIG_LEG_DIR;
  if (!dir) throw new Error("RIG_LEG_DIR is required");
  await mkdir(dir, { recursive: true });
  let child: ChildProcess | undefined;
  let cleanup: Promise<void> | undefined;
  const stopBench = () => (cleanup ??= stopGroup());
  let interrupted = 0;
  const onInt = () => {
    interrupted = 130;
    if (child) void stopBench();
  };
  const onTerm = () => {
    interrupted = 143;
    if (child) void stopBench();
  };
  process.on("SIGINT", onInt);
  process.on("SIGTERM", onTerm);
  let result: LegResult = { ok: false };
  let rc = 1;
  try {
    if ((await processGroup(process.pid)) !== process.pid)
      throw new Error("Leg adapter requires rig run's private process group");
    const leg = JSON.parse(process.env.RIG_LEG_JSON ?? "null") as {
      args: LegArgs;
    };
    const a = leg?.args;
    if (
      !a?.input ||
      !a.rs_build ||
      !Number.isInteger(a.from) ||
      !Number.isInteger(a.to) ||
      a.from < 0 ||
      a.to < a.from
    )
      throw new Error(
        "Leg args require input, rs_build and an ordered integer from/to window",
      );
    const env = a.gate7_env ?? "device";
    if (env !== "device" && env !== "desktop")
      throw new Error("gate7_env must be device or desktop");
    // Tracing starts before replay and stops when the page reports done.
    // Enable it only when the lane opts in.
    const trace = a.trace_seconds ?? 0;
    if (!Number.isFinite(trace) || trace < 0)
      throw new Error("trace_seconds must be nonnegative");
    if (
      a.trace_compression !== undefined &&
      a.trace_compression !== "gzip" &&
      a.trace_compression !== "none"
    )
      throw new Error("trace_compression must be gzip or none");
    if (
      a.trace_format !== undefined &&
      a.trace_format !== "json" &&
      a.trace_format !== "proto"
    )
      throw new Error("trace_format must be json or proto");
    if (
      a.trace_categories !== undefined &&
      list(a.trace_categories)
        .split(",")
        .some((category) => category.trim().startsWith("-"))
    )
      throw new Error(
        "trace_categories takes includes only; exclusions are offline-only",
      );
    const repeats = a.repeats ?? 1;
    if (!Number.isInteger(repeats) || repeats < 1)
      throw new Error("repeats must be a positive integer");
    const args = [
      "--arm",
      a.arm ?? "gsw-rs",
      "--env",
      env,
      "--inputs",
      a.input,
      "--out",
      join(dir, "run"),
      "--rs-build",
      a.rs_build,
      "--warmup",
      "0",
      "--repeats",
      String(repeats),
      ...warmFramesArgv(a.warm_frames),
      "--missing",
      "skip",
    ];
    // gate7-bench takes the replay span either as --from/--to or as --windows, never both.
    if (a.windows === undefined)
      args.push("--from", String(a.from), "--to", String(a.to));
    if (trace > 0) args.push("--trace-seconds", String(trace));
    if (a.trace_compression !== undefined)
      args.push("--trace-compression", a.trace_compression);
    if (a.trace_format !== undefined)
      args.push("--trace-format", a.trace_format);
    if (a.trace_categories !== undefined)
      args.push("--trace-categories", list(a.trace_categories));
    if (a.shot_seqs !== undefined) args.push("--shot-seqs", list(a.shot_seqs));
    if (a.rs_sabotage !== undefined)
      args.push("--rs-sabotage", list(a.rs_sabotage));
    if (a.extra_query !== undefined) args.push("--extra-query", a.extra_query);
    if (a.windows !== undefined) args.push("--windows", a.windows);
    if (a.arms_json !== undefined) args.push("--arms-json", a.arms_json);
    if (env === "device") {
      const serial = process.env.ANDROID_SERIAL;
      const alias = process.env.RIG_DEVICE_ALIAS;
      if (!serial || !alias || !process.env.RIG_HOLD_ID)
        throw new Error(
          "Device legs require the rig run device and hold environment",
        );
      const quiet = process.env.GSW_PHONE_QUIET || "shared";
      const resources = [`exclusive:android:${serial}`];
      if (quiet === "shared" || quiet === "exclusive")
        resources.push(`${quiet}:ext:gsw-quiet`);
      else if (quiet !== "none")
        throw new Error("GSW_PHONE_QUIET must be exclusive, shared or none");
      await exec(process.env.RIG_BIN || "rig", ["assert", ...resources]);
      const adb = process.env.RIG_ADB || "adb";
      await exec(adb, [
        "-s",
        serial,
        "shell",
        "input",
        "keyevent",
        "KEYCODE_WAKEUP",
      ]);
      await exec(adb, [
        "-s",
        serial,
        "shell",
        "am",
        "start",
        "-a",
        "android.intent.action.VIEW",
        "-d",
        "about:blank",
        "-n",
        "com.android.chrome/com.google.android.apps.chrome.Main",
      ]);
      await new Promise((r) => setTimeout(r, 4000));
      args.push("--device", alias);
    }
    if (interrupted) throw new Error("Leg interrupted before bench startup");
    const command = process.env.GATE7_BENCH_CMD || process.execPath;
    const benchArgs = process.env.GATE7_BENCH_CMD
      ? args
      : [
          "--conditions=development",
          "--import",
          "tsx",
          join(scripts, "gate7-bench.ts"),
          ...args,
        ];
    child = spawn(command, benchArgs, {
      cwd: root,
      stdio: "inherit",
    });
    rc = await new Promise<number>((ok, fail) => {
      child?.once("error", fail);
      child?.once("exit", (code) => ok(code ?? 1));
    });
    await stopBench();
    child = undefined;
    result = await postGate7Leg(dir, rc === 0 && !interrupted);
  } catch (error) {
    result = {
      ok: false,
      notes: [error instanceof Error ? error.message : String(error)],
    };
  } finally {
    if (child) await stopBench();
    if (interrupted) {
      result.ok = false;
      result.notes ??= [];
      result.notes.push(`Interrupted (${interrupted})`);
    }
    await writeFile(
      join(dir, "leg-result.json"),
      `${JSON.stringify(result, null, 2)}\n`,
    );
    process.removeListener("SIGINT", onInt);
    process.removeListener("SIGTERM", onTerm);
  }
  return interrupted || (result.ok ? 0 : rc || 1);
}
if (
  process.argv[1] &&
  resolve(process.argv[1]) === fileURLToPath(import.meta.url)
)
  runLeg().then(
    (code) => {
      process.exitCode = code;
    },
    (error) => {
      console.error(error);
      process.exitCode = 1;
    },
  );

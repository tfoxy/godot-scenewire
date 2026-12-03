import {
  type SpawnSyncOptionsWithStringEncoding,
  type SpawnSyncReturns,
  spawnSync,
} from "node:child_process";
import {
  copyFileSync,
  mkdirSync,
  mkdtempSync,
  readFileSync,
  rmSync,
  writeFileSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { basename, join, relative, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { getSystemErrorName } from "node:util";
import { phaseHeartbeat } from "./phase-heartbeat";

export const JUDGE_CHILD_TIMEOUT_MS = 10 * 60 * 1000;

export interface JudgeChildName {
  group: string;
  view: string;
  checker: string;
}

export class JudgeTimeout extends Error {
  readonly status = "judge-timeout";
  constructor(
    readonly child: JudgeChildName,
    readonly timeoutMs: number,
  ) {
    super(
      `judge-timeout: ${child.group}/${child.view}: ${child.checker} exceeded ${timeoutMs} ms`,
    );
    this.name = "JudgeTimeout";
  }
}

/** A subreaping supervisor kills descendants even when they change process groups. Parent-death
 * notification keeps cleanup alive after the blocked caller is killed by its outer watchdog. */
export function judgeSpawnSync(
  command: string,
  args: string[],
  options: SpawnSyncOptionsWithStringEncoding,
  child: JudgeChildName,
  out: string | undefined,
  timeoutMs: number,
) {
  let result: SpawnSyncReturns<string>;
  let timedOut = false;
  let retainTemporary = false;
  let diagnostics: {
    hang_forest?: string;
    reports?: string[];
    diagnostics_error?: string;
    diagnostics_directory?: string;
  } = {};
  const temporary = mkdtempSync(join(tmpdir(), "judge-child-"));
  try {
    const env = options.env ?? process.env;
    // Each component is a label, never a path (views may be absolute evidence directories).
    const label = [child.group, basename(child.view), child.checker]
      .map((part) => part.replace(/[^a-zA-Z0-9._-]/g, "_").slice(0, 80))
      .join("-");
    let reportDirectory = temporary;
    try {
      const preferred = resolve(
        env.RS_JUDGE_OUT ?? temporary,
        "judge-reports",
        label,
      );
      mkdirSync(preferred, { recursive: true });
      reportDirectory = preferred;
    } catch {
      // Report setup must not prevent a checker from running. The private directory
      // already exists and remains available if saving timeout evidence also fails.
    }
    const nodeOptions = [
      env.NODE_OPTIONS,
      "--report-on-signal",
      "--report-signal=SIGUSR2",
      "--report-exclude-env",
      "--inspect-port=0",
      `--report-directory=${JSON.stringify(reportDirectory)}`,
      "--report-filename=report.json",
      // Node rejects an empty CLI filename. Reset it at startup to select its automatic
      // timestamp/PID/sequence names, including in pnpm/tsx descendants sharing NODE_OPTIONS.
      `--import=data:text/javascript,${encodeURIComponent('process.report.filename = "";')}`,
    ]
      .filter(Boolean)
      .join(" ");
    const statusPath = join(temporary, "status.json");
    result = spawnSync(
      "python3",
      [
        fileURLToPath(new URL("./judge-child-supervisor.py", import.meta.url)),
        String(timeoutMs),
        statusPath,
        command,
        ...args,
      ],
      {
        ...options,
        env: { ...env, NODE_OPTIONS: nodeOptions },
        // Allow the bounded report wait, then the existing cleanup grace period.
        timeout: timeoutMs + 6000,
        // The supervisor handles TERM by SIGKILLing and reaping its entire subtree.
        killSignal: "SIGTERM",
      },
    );
    try {
      const status = JSON.parse(readFileSync(statusPath, "utf8")) as {
        timed_out: boolean;
        launch_error?: { errno: number };
        hang_forest?: string;
        reports?: string[];
      };
      timedOut = status.timed_out === true;
      if (timedOut && status.hang_forest) {
        try {
          const target = process.env.RS_JUDGE_OUT ?? out;
          const evidence = target
            ? join(resolve(target), "judge-reports", label, basename(temporary))
            : temporary;
          mkdirSync(evidence, { recursive: true });
          const forest = join(evidence, "hang-forest.txt");
          if (evidence !== temporary)
            copyFileSync(resolve(temporary, status.hang_forest), forest);
          const reports = (status.reports ?? []).map((path) => {
            const source = resolve(temporary, path);
            const destination = join(evidence, basename(source));
            if (source !== destination) copyFileSync(source, destination);
            return relative(evidence, destination);
          });
          const saved = { ...status, hang_forest: "hang-forest.txt", reports };
          writeFileSync(
            join(evidence, "status.json"),
            `${JSON.stringify(saved)}\n`,
          );
          diagnostics = {
            hang_forest: relative(target ?? temporary, forest),
            reports: reports.map((path) =>
              relative(target ?? temporary, join(evidence, path)),
            ),
          };
        } catch (error) {
          // Evidence storage can fail independently of the deadline verdict. Keep the only
          // remaining copy and name it in the index so local recovery remains possible.
          retainTemporary = true;
          diagnostics = {
            diagnostics_error: String(error),
            diagnostics_directory: temporary,
          };
          console.error(
            `judge diagnostics could not be saved: ${error}; retained ${temporary}`,
          );
        }
      }
      if (status.launch_error) {
        const { errno } = status.launch_error;
        const code = getSystemErrorName(errno);
        const error = Object.assign(new Error(`spawnSync ${command} ${code}`), {
          errno,
          code,
          syscall: `spawnSync ${command}`,
          path: command,
          spawnargs: args,
        });
        // Match Node's failed-exec result, including its absent output and original errno.
        Object.assign(result, {
          error,
          status: null,
          signal: null,
          output: null,
          pid: 0,
          stdout: undefined,
          stderr: undefined,
        });
      }
    } catch {
      // A failed supervisor must fail closed; its output is not a checker verdict.
      if (!result.error)
        throw new Error(
          `judge supervisor failed (${result.status}): ${result.stderr}`,
        );
    }
  } finally {
    if (!retainTemporary && (!timedOut || process.env.RS_JUDGE_OUT || out))
      rmSync(temporary, { recursive: true, force: true });
  }
  if (
    timedOut ||
    (result.error as NodeJS.ErrnoException | undefined)?.code === "ETIMEDOUT"
  ) {
    const error = new JudgeTimeout(child, timeoutMs);
    phaseHeartbeat("judge", "timeout", error.message);
    const target = process.env.RS_JUDGE_OUT ?? out;
    if (!target) {
      error.message +=
        "; no evidence directory: set RS_JUDGE_OUT to the run evidence directory";
      console.error(error.message);
      throw error;
    }
    try {
      mkdirSync(target, { recursive: true });
      writeFileSync(
        join(target, "judge-timeout.json"),
        `${JSON.stringify({ status: error.status, ...child, timeout_ms: timeoutMs, ...diagnostics })}\n`,
      );
    } catch (saveError) {
      console.error(`judge timeout index could not be saved: ${saveError}`);
    }
    console.error(error.message);
    throw error;
  }
  return result;
}

/** Shared signature for subprocesses inside imported checker libraries. */
export function gateJudgeSpawnSync(
  command: string,
  args: string[],
  options: SpawnSyncOptionsWithStringEncoding,
) {
  return judgeSpawnSync(
    command,
    args,
    options,
    {
      group: process.env.RS_JUDGE_GROUP ?? "gate7",
      view:
        process.env.RS_JUDGE_VIEW ?? process.env.RS_JUDGE_OUT ?? process.cwd(),
      checker: `${command} ${args.join(" ")}`,
    },
    process.env.RS_JUDGE_OUT,
    options.timeout ?? JUDGE_CHILD_TIMEOUT_MS,
  );
}

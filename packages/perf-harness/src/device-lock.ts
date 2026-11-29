import { execFile, spawnSync } from "node:child_process";
import { AdbError, type SelectDeviceOptions, selectDevice } from "./device";

export const DEFAULT_DEVICE_LOCK_TIMEOUT = "30m";

/** Select before waiting, and hold the selected phone until browser/server cleanup finishes. */
export async function selectLeasedDevice(
  options: SelectDeviceOptions & { lockTimeout?: string } = {},
) {
  const selected = await selectDevice(options);
  const rig = process.env.RIG_BIN || "rig";
  const resource = `exclusive:android:${selected.entry.serial}`;
  const nested = !!process.env.RIG_HOLD_ID;
  let hold: string | undefined;
  let granted = false;
  let released = false;
  const release = () => {
    if (released) return;
    released = true;
    process.removeListener("exit", release);
    process.removeListener("SIGINT", onInt);
    process.removeListener("SIGTERM", onTerm);
    if (!granted) return;
    // This also runs on process.exit and signals: stop Chrome before returning the phone.
    const stopped = spawnSync(
      selected.adb.bin,
      [
        "-s",
        selected.entry.serial,
        "shell",
        "am",
        "force-stop",
        "com.android.chrome",
      ],
      { timeout: 20_000, encoding: "utf8" },
    );
    if (stopped.status !== 0)
      console.error(
        `perf-harness: Chrome force-stop failed: ${stopped.stderr || stopped.error?.message}`,
      );
    if (hold) {
      const result = spawnSync(rig, ["release", "--hold", hold], {
        timeout: 20_000,
        encoding: "utf8",
      });
      if (result.status !== 0)
        console.error(
          `perf-harness: rig release failed: ${result.stderr || result.error?.message}`,
        );
    }
  };
  let interrupted = false;
  const interrupt = (signal: NodeJS.Signals, code: number) => {
    if (interrupted) return;
    interrupted = true;
    child.kill(signal);
    // Wait for rig to withdraw a queued request (or return a racing grant) before exiting.
    void done
      .finally(() => {
        release();
        process.exit(code);
      })
      .catch(() => {});
  };
  const onInt = () => interrupt("SIGINT", 130);
  const onTerm = () => interrupt("SIGTERM", 143);
  const args = nested
    ? ["assert", resource, "--pid", String(process.pid)]
    : [
        "acquire",
        resource,
        "--wait",
        "--timeout",
        options.lockTimeout ?? DEFAULT_DEVICE_LOCK_TIMEOUT,
        "--pid",
        String(process.pid),
        "--owner",
        "perf-harness",
        "--json",
      ];
  let child: ReturnType<typeof execFile>;
  const done = new Promise<void>((resolve, reject) => {
    child = execFile(
      rig,
      args,
      { encoding: "utf8" },
      (error, stdout, stderr) => {
        if (error) {
          const detail =
            (error as NodeJS.ErrnoException).code === "ENOENT"
              ? "install rig (scripts/install.sh in the rig-lease repository) or set RIG_BIN"
              : `rig device hold failed: ${stderr.trim() || error.message}`;
          reject(new AdbError(detail));
        } else {
          if (!nested)
            hold = (JSON.parse(stdout) as { hold: { id: string } }).hold.id;
          granted = true;
          resolve();
        }
      },
    );
  });
  process.once("exit", release);
  process.on("SIGINT", onInt);
  process.on("SIGTERM", onTerm);
  try {
    await done;
  } catch (error) {
    release();
    throw error;
  }
  return { ...selected, release };
}

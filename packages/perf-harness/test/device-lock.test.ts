// @vitest-environment node
import { type ChildProcess, execFileSync, spawn } from "node:child_process";
import { once } from "node:events";
import {
  existsSync,
  mkdirSync,
  mkdtempSync,
  readFileSync,
  realpathSync,
  rmSync,
  writeFileSync,
} from "node:fs";
import { join, resolve } from "node:path";
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { Adb } from "../src/device";
import { selectLeasedDevice } from "../src/device-lock";
import { ensureAtlasFixture } from "../src/fixtures/atlas";
import { dumpTraceNames, runComparison, serveScenarios } from "../src/run";

vi.mock("../src/device", async (original) => {
  const actual = await original<typeof import("../src/device")>();
  return {
    ...actual,
    selectDevice: vi.fn(async () => ({
      adb: new actual.Adb({ bin: process.env.RIG_ADB, serial: "FAKE0001" }),
      entry: {
        serial: "FAKE0001",
        model: null,
        product: null,
        state: "device",
      },
    })),
  };
});
vi.mock("../src/fixtures/atlas", async (original) => ({
  ...(await original<typeof import("../src/fixtures/atlas")>()),
  ensureAtlasFixture: vi.fn(),
}));

function rigOnPath(): string | undefined {
  for (const d of (process.env.PATH ?? "").split(":")) {
    const p = join(d || ".", "rig");
    if (existsSync(p)) return realpathSync(p);
  }
  return undefined;
}
const rig =
  process.env.GSW_TEST_RIG_BIN ?? process.env.RIG_BIN ?? rigOnPath() ?? "rig";
const hasRig = existsSync(rig);
if (!hasRig)
  process.stderr.write(
    `Skipping real-rig lease tests: ${rig} is missing; install rig (scripts/install.sh in the rig-lease repository) or set RIG_BIN\n`,
  );
let dir: string;
const children: ChildProcess[] = [];
function runRig(...args: string[]) {
  return execFileSync(rig, args, { encoding: "utf8" });
}
function status() {
  return JSON.parse(runRig("status", "--json"));
}
async function until(check: () => boolean) {
  const end = Date.now() + 5000;
  while (!check()) {
    if (Date.now() > end) throw new Error("condition timed out");
    await new Promise((r) => setTimeout(r, 20));
  }
}
function worker() {
  const code = `import { selectLeasedDevice } from ${JSON.stringify(resolve("packages/perf-harness/src/device-lock.ts"))};
    (async () => { await selectLeasedDevice(); console.log("ready"); setInterval(() => {}, 1000); })();`;
  const child = spawn(
    process.execPath,
    [
      resolve("node_modules/tsx/dist/cli.mjs"),
      "--conditions=development",
      "--eval",
      code,
    ],
    { stdio: ["ignore", "pipe", "pipe"] },
  );
  children.push(child);
  return child;
}

beforeEach(() => {
  mkdirSync(".local", { recursive: true });
  dir = mkdtempSync(resolve(".local/perf-rig-test-"));
  const config = join(dir, "config");
  const state = join(dir, "state");
  mkdirSync(config);
  mkdirSync(state, { mode: 0o700 });
  writeFileSync(
    join(config, "devices.toml"),
    '[devices.phone]\nserial = "FAKE0001"\n',
  );
  const adb = join(dir, "adb");
  writeFileSync(
    adb,
    '#!/bin/sh\necho "$*" >>"$FAKE_ADB_LOG"\nif [ "$1" = devices ]; then printf "List of devices attached\\nFAKE0001 device\\n"; fi\n',
    { mode: 0o755 },
  );
  for (const [key, value] of Object.entries({
    RIG_BIN: rig,
    RIG_CONFIG_DIR: config,
    RIG_STATE_DIR: state,
    RIG_LEDGER: join(dir, "ledger.jsonl"),
    RIG_ADB: adb,
    GSW_PERF_ADB: adb,
    FAKE_ADB_LOG: join(dir, "adb.log"),
    RIG_HOLD_ID: "",
    RIG_HOLD_PID: "",
    ANDROID_SERIAL: "FAKE0001",
  }))
    vi.stubEnv(key, value);
});
afterEach(async () => {
  for (const child of children.splice(0)) {
    if (child.exitCode === null && child.signalCode === null) {
      child.kill("SIGTERM");
      await once(child, "exit");
    }
  }
  vi.unstubAllEnvs();
  rmSync(dir, { recursive: true, force: true });
});

it("explains a missing rig instead of taking another lock", async () => {
  vi.stubEnv("RIG_BIN", join(dir, "no-rig"));
  await expect(selectLeasedDevice()).rejects.toThrow(
    "install rig (scripts/install.sh in the rig-lease repository) or set RIG_BIN",
  );
  if (hasRig) expect(status().holders).toHaveLength(0);
});

describe.skipIf(!hasRig)("perf phone rig lease", () => {
  it("holds the selected serial with the harness pid, then stops Chrome and releases", async () => {
    const selected = await selectLeasedDevice();
    try {
      expect(selected.adb).toBeInstanceOf(Adb);
      expect(status().holders).toMatchObject([
        {
          pid: process.pid,
          owner: "perf-harness",
          resources: [{ name: "android:phone", mode: "exclusive" }],
        },
      ]);
    } finally {
      selected.release();
    }
    expect(status().holders).toHaveLength(0);
    expect(readFileSync(join(dir, "adb.log"), "utf8")).toContain(
      "-s FAKE0001 shell am force-stop com.android.chrome",
    );
    selected.release();
  });
  it("asserts an inherited hold without releasing its ancestor", async () => {
    const hold = runRig(
      "acquire",
      "android:phone",
      "--pid",
      String(process.pid),
      "--owner",
      "ancestor",
    ).trim();
    vi.stubEnv("RIG_HOLD_ID", hold);
    try {
      const selected = await selectLeasedDevice();
      selected.release();
      expect(status().holders).toMatchObject([{ id: hold, owner: "ancestor" }]);
    } finally {
      runRig("release", "--hold", hold);
    }
  });
  it("rejects an inherited hold that does not cover the phone", async () => {
    const hold = runRig(
      "acquire",
      "test:other",
      "--pid",
      String(process.pid),
      "--owner",
      "ancestor",
    ).trim();
    vi.stubEnv("RIG_HOLD_ID", hold);
    try {
      await expect(selectLeasedDevice()).rejects.toThrow(
        "rig device hold failed",
      );
    } finally {
      runRig("release", "--hold", hold);
    }
  });
  it("bounds a queued wait and leaves no request or new hold on timeout", async () => {
    const owner = spawn("sleep", ["60"]);
    children.push(owner);
    const hold = runRig(
      "acquire",
      "android:phone",
      "--pid",
      String(owner.pid),
      "--owner",
      "blocker",
    ).trim();
    try {
      await expect(selectLeasedDevice({ lockTimeout: "20ms" })).rejects.toThrow(
        "rig device hold failed",
      );
      expect(status().requests).toHaveLength(0);
      expect(status().holders).toMatchObject([{ id: hold }]);
    } finally {
      runRig("release", "--hold", hold);
    }
  });
  for (const mode of ["run", "serve", "trace"] as const) {
    it(`${mode} holds before fixtures, and releases on fixture failure`, async () => {
      vi.mocked(ensureAtlasFixture).mockImplementationOnce(async () => {
        expect(status().holders).toMatchObject([{ owner: "perf-harness" }]);
        throw new Error("fixture failure");
      });
      const options = {
        scenario: "atlas-sprites",
        mechanisms: ["sprite"],
        env: { kind: "device" as const },
        outDir: join(dir, "run"),
      };
      await expect(
        mode === "run"
          ? runComparison(options)
          : mode === "serve"
            ? serveScenarios({ ...options, reverseToDevice: true })
            : dumpTraceNames(options),
      ).rejects.toThrow("fixture failure");
      expect(status().holders).toHaveLength(0);
    });
  }
  for (const signal of ["SIGINT", "SIGTERM"] as const) {
    it(`releases on ${signal} after force-stopping Chrome`, async () => {
      const child = worker();
      let output = "";
      child.stdout?.on("data", (b) => {
        output += b;
      });
      let errors = "";
      child.stderr?.on("data", (b) => {
        errors += b;
      });
      await until(() => {
        if (child.exitCode !== null) throw new Error(errors);
        return output.includes("ready");
      });
      const ended = once(child, "exit");
      child.kill(signal);
      const [code] = await ended;
      expect(code).toBe(signal === "SIGINT" ? 130 : 143);
      expect(status().holders).toHaveLength(0);
      expect(readFileSync(join(dir, "ledger.jsonl"), "utf8")).toContain(
        '"event":"release"',
      );
      expect(readFileSync(join(dir, "adb.log"), "utf8")).toContain(
        "force-stop",
      );
    });
  }
  it("releases on process.exit", async () => {
    const code = `import { selectLeasedDevice } from ${JSON.stringify(resolve("packages/perf-harness/src/device-lock.ts"))}; (async () => { await selectLeasedDevice(); process.exit(0); })();`;
    execFileSync(process.execPath, [
      resolve("node_modules/tsx/dist/cli.mjs"),
      "--conditions=development",
      "--eval",
      code,
    ]);
    expect(status().holders).toHaveLength(0);
    expect(readFileSync(join(dir, "ledger.jsonl"), "utf8")).toContain(
      '"event":"release"',
    );
  });
  it("SIGTERM while queued removes the request without touching Chrome", async () => {
    const hold = runRig(
      "acquire",
      "android:phone",
      "--pid",
      String(process.pid),
      "--owner",
      "blocker",
    ).trim();
    try {
      const child = worker();
      await until(() => status().requests.length === 1);
      const ended = once(child, "exit");
      child.kill("SIGTERM");
      await ended;
      expect(status().requests).toHaveLength(0);
      expect(status().holders).toMatchObject([{ id: hold }]);
      expect(readFileSync(join(dir, "adb.log"), "utf8")).not.toContain(
        "force-stop",
      );
    } finally {
      runRig("release", "--hold", hold);
    }
  });
});

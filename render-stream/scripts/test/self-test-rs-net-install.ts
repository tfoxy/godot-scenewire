// Exercise the real build script's installs with fake tools and event-based barriers.

import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import { createHash } from "node:crypto";
import {
  copyFileSync,
  existsSync,
  mkdirSync,
  readdirSync,
  readFileSync,
  renameSync,
  symlinkSync,
  unlinkSync,
  writeFileSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import {
  makeSelfTestTempDir,
  removeSelfTestTempDir,
} from "../lib/self-test-temp";

const scratch = makeSelfTestTempDir(join(tmpdir(), "rs-net-install-"));
const dir = join(scratch, "linked-checkout");
const windowsTests = ["wt", "rtc_abi", "rtc_abi_layout"];
const windowsTriple = "x86_64-pc-windows-gnullvm";
const devOff = ["--no-dev-paths"];
const windows = ["--target", "windows"];

function run(args: string[], extraEnv: Record<string, string> = {}) {
  return new Promise<{ code: number | null; output: string }>(
    (resolve, reject) => {
      const proc = spawn(
        "timeout",
        ["20", "bash", join(dir, "scripts/build-rs-net.sh"), ...args],
        {
          env: {
            ...process.env,
            PATH: `${join(dir, "bin")}:${process.env.PATH}`,
            RS_QUIET_BUILD_WRAPPED: "1",
            ...extraEnv,
          },
          stdio: ["ignore", "pipe", "pipe"],
        },
      );
      let output = "";
      proc.stdout.on("data", (b) => (output += b));
      proc.stderr.on("data", (b) => (output += b));
      proc.on("error", reject);
      proc.on("close", (code) => resolve({ code, output }));
    },
  );
}

async function race(
  name: string,
  phase: "copy" | "build",
  one: string[],
  two: string[],
) {
  const barrier = join(dir, name);
  mkdirSync(barrier);
  execFileSync("mkfifo", [join(barrier, "first"), join(barrier, "second")]);
  const env = { BARRIER_DIR: barrier, BARRIER_PHASE: phase };
  const results = await Promise.all([
    run(one, { ...env, BARRIER_SIDE: "first" }),
    run(two, { ...env, BARRIER_SIDE: "second" }),
  ]);
  for (const [i, result] of results.entries())
    assert.equal(result.code, 0, `${name} install ${i + 1}: ${result.output}`);
}

function installed(
  output: string,
  name: string,
  bytes: Buffer,
  devPaths: boolean,
) {
  const path = join(dir, output, name);
  assert.deepEqual(readFileSync(path), bytes, path);
  const stamp = JSON.parse(
    readFileSync(join(dir, output, "rs-net-build.json"), "utf8"),
  );
  assert.equal(stamp.library, path);
  assert.equal(
    stamp.library_sha256,
    createHash("sha256").update(bytes).digest("hex"),
  );
  assert.equal(stamp.library_bytes, bytes.length);
  assert.equal(stamp.dev_paths, devPaths);
}

try {
  mkdirSync(join(scratch, "checkout"));
  symlinkSync("checkout", dir, "dir");
  for (const sub of ["scripts/lib", "rs-net", "bin"])
    mkdirSync(join(dir, sub), { recursive: true });
  copyFileSync(
    new URL("../build-rs-net.sh", import.meta.url),
    join(dir, "scripts/build-rs-net.sh"),
  );
  const stub = (name: string, body: string, interpreter = "bash") =>
    writeFileSync(join(dir, name), `#!/usr/bin/env ${interpreter}\n${body}\n`, {
      mode: 0o755,
    });

  // One FIFO per direction. Both writers have finished their work before either
  // participant can return, and timeout also bounds a blocked FIFO open.
  stub(
    "bin/install-barrier",
    `
set -eu
if ! timeout 10 bash -eu -c '
  if [ "$BARRIER_SIDE" = first ]; then
    echo ready > "$BARRIER_DIR/first"
    read -r ready < "$BARRIER_DIR/second"
  else
    read -r ready < "$BARRIER_DIR/first"
    echo ready > "$BARRIER_DIR/second"
  fi
'; then
  echo "$BARRIER_PHASE barrier timed out for $BARRIER_SIDE" >&2
  exit 1
fi`,
  );

  stub(
    "bin/cargo",
    String.raw`
import json, os, subprocess, sys
from pathlib import Path

command, *args = sys.argv[1:]
if command == "--version":
    print("cargo fake")
    sys.exit()
assert args[args.index("--features") + 1] == "rtc"
crate = Path(args[args.index("--manifest-path") + 1]).parent
target = Path(args[args.index("--target-dir") + 1]) if "--target-dir" in args else crate / "target"
triple = args[args.index("--target") + 1] if "--target" in args else None
release = (target / triple if triple else target) / "release"
release.mkdir(parents=True, exist_ok=True)
dev_paths = "--no-default-features" not in args
if command == "build":
    if triple:
        mode = "ON" if dev_paths else "OFF"
        (release / "render_stream_net.dll").write_text(mode + " executable bytes\nsymbol table\n")
    elif os.environ.get("BARRIER_PHASE") != "copy":
        # Same-mode runs install the same 1 MiB payload as the previous race test.
        byte = 0xa5 if dev_paths else 0x5a
        (release / "librender_stream_net.so").write_bytes(bytes([byte]) * (1024 * 1024))
    if os.environ.get("BARRIER_PHASE") == "build":
        subprocess.run(["install-barrier"], check=True)
elif command == "test" and triple:
    for name in ${JSON.stringify(windowsTests)}:
        exe = release / (name + ".exe")
        exe.write_text("executable bytes\nsymbol table\n")
        print(json.dumps(dict(reason="compiler-artifact", profile=dict(test=True),
                              executable=str(exe), target=dict(name=name, kind=["test"]))))
`,
    "python3",
  );
  stub("bin/rustc", 'echo "rustc fake"');
  stub(
    "bin/nm",
    "printf '0 T grc_net_module_v1\\n0 T grc_net_rtc_v1\\n0 T grc_net_tls_v1\\n'",
  );
  stub(
    "bin/cp",
    `
set -eu
/bin/cp "$@"
if [[ -v BARRIER_PHASE && "$BARRIER_PHASE" = copy ]]; then install-barrier; fi`,
  );
  stub(
    "scripts/check-dev-paths-strings.sh",
    `[[ "$1" = --kind && "$2" = net && -f "$3" ]]`,
  );
  stub(
    "scripts/lib/llvm-mingw.sh",
    `
llvm_mingw_ensure() { export LLVM_MINGW_ROOT="${dir}"; }
llvm_mingw_record() { echo '{}' > "$1"; }`,
  );
  stub(
    "scripts/w-imports.py",
    `
import json, sys
from pathlib import Path
Path(sys.argv[sys.argv.index('--json') + 1]).write_text(json.dumps({'binaries': [{
    'exports': ['grc_net_module_v1', 'grc_net_rtc_v1', 'grc_net_tls_v1'],
    'imports': [], 'delay_imports': []}]}))
`,
    "python3",
  );
  stub(
    "bin/llvm-strip",
    `
[[ "$#" = 4 && "$1" = --strip-all && "$2" = -o ]] || exit 1
sed '/^symbol table$/d' "$4" > "$3"`,
  );

  const linuxOn = "capture/build";
  const linuxOff = "capture/build/no-dev-paths";
  const so = "librender_stream_net.so";
  const linuxOnBytes = Buffer.alloc(1024 * 1024, 0xa5);
  mkdirSync(join(dir, "rs-net/target/release"), { recursive: true });
  writeFileSync(join(dir, "rs-net/target/release", so), linuxOnBytes);
  await race("same-mode", "copy", [], []);
  assert.deepEqual(readFileSync(join(dir, linuxOn, so)), linuxOnBytes);
  assert.deepEqual(
    readdirSync(join(dir, linuxOn)).sort(),
    [so, "rs-net-build.json"],
    "no temporary install files remain",
  );

  await race("linux-cross-mode", "build", [], devOff);
  installed(linuxOff, so, Buffer.alloc(1024 * 1024, 0x5a), false);
  installed(linuxOn, so, linuxOnBytes, true);

  const windowsOn = "capture/build-windows";
  const windowsOff = "capture/build-windows/no-dev-paths";
  const dll = "render_stream_net.dll";
  const windowsModes = [
    [windowsOn, "ON", true],
    [windowsOff, "OFF", false],
  ] as const;
  await race("windows-cross-mode", "build", windows, [...windows, ...devOff]);
  for (const [build, mode, devPaths] of windowsModes) {
    const bytes = Buffer.from(`${mode} executable bytes\n`);
    const release = join(
      dir,
      devPaths ? "rs-net/target" : "rs-net/target/no-dev-paths",
      windowsTriple,
      "release",
    );
    installed(`${build}/rs-net`, dll, bytes, devPaths);
    const merged = join(dir, build, "w-manifest.json");
    assert.equal(
      existsSync(merged),
      false,
      "no template means no merged manifest",
    );

    const template = join(dir, build, "w-capture-manifest.json");
    writeFileSync(
      template,
      JSON.stringify({ tests: [], imports_only: [], sabotage: [] }),
    );
    const templated = [...windows, "--manifest-template", template];
    const result = await run(devPaths ? templated : [...templated, ...devOff]);
    assert.equal(result.code, 0, result.output);
    installed(`${build}/rs-net`, dll, bytes, devPaths);

    const manifest = JSON.parse(readFileSync(merged, "utf8"));
    assert.deepEqual(
      manifest.tests.map((t: { name: string }) => t.name).sort(),
      windowsTests.map((name) => `rs-net-${name}`).sort(),
    );
    assert.equal(manifest.imports_only[0].exe, `rs-net/${dll}`);
    assert.equal(
      readFileSync(join(release, dll), "utf8"),
      `${mode} executable bytes\nsymbol table\n`,
      "Cargo's original DLL is preserved",
    );
    for (const name of windowsTests) {
      const test = manifest.tests.find(
        (t: { name: string }) => t.name === `rs-net-${name}`,
      );
      assert.equal(test.exe, `rs-net/tests/${name}.exe`);
      assert.equal(
        readFileSync(join(dir, build, test.exe), "utf8"),
        "executable bytes\n",
        `${name}: installed executable has no symbol table`,
      );
      assert.equal(
        readFileSync(join(release, `${name}.exe`), "utf8"),
        "executable bytes\nsymbol table\n",
        `${name}: Cargo's original executable is preserved`,
      );
    }

    const mismatch = await run(
      devPaths ? [...templated, ...devOff] : templated,
    );
    assert.equal(mismatch.code, 2, mismatch.output);
    assert.match(
      mismatch.output,
      /--manifest-template must be in .*build-windows/,
    );
    assert.equal(
      readFileSync(merged, "utf8"),
      `${JSON.stringify(manifest, null, 2)}\n`,
    );
  }

  const relocated = "relocated-windows-build";
  renameSync(join(dir, windowsOn), join(dir, relocated));
  symlinkSync(join(dir, relocated), join(dir, windowsOn), "dir");
  for (const [build, mode, devPaths] of windowsModes) {
    const output = join(build, "rs-net");
    unlinkSync(join(dir, output, dll));
    unlinkSync(join(dir, output, "rs-net-build.json"));
    const template = join(dir, build, "w-capture-manifest.json");
    const templated = [...windows, "--manifest-template", template];
    const result = await run(devPaths ? templated : [...templated, ...devOff]);
    assert.equal(result.code, 0, result.output);
    installed(output, dll, Buffer.from(`${mode} executable bytes\n`), devPaths);

    const mismatch = await run(
      devPaths ? [...templated, ...devOff] : templated,
    );
    assert.equal(mismatch.code, 2, mismatch.output);
    assert.match(
      mismatch.output,
      /--manifest-template must be in .*build-windows/,
    );
  }

  console.log("self-test-rs-net-install: 11 scenarios passed, 0 failed");
} finally {
  removeSelfTestTempDir(scratch);
}

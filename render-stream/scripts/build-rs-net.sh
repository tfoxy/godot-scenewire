#!/usr/bin/env bash
# Build render-stream's net module: rs-net, a Rust cdylib on
# the stable toolchain (every crate from the local registry, pinned by rs-net/Cargo.lock; the
# patched wtransport is vendored in rs-net/vendor/), installed as
# capture/build/librender_stream_net.so -- beside librender_stream_capture.so, where the capture
# looks for it when GRC_LIVE_CARRIERS lists `wt` or GRC_LIVE_TLS_CERT is set (wss, CAR4; else
# GRC_LIVE_NET_MODULE). It exports grc_net_module_v1, grc_net_tls_v1 and grc_net_rtc_v1,
# nothing else. Also builds the wtransport probe client rs-net/target/release/rs-net-probe (scripts/test/self-test-wt-interop.ts)
# and, unless --no-test, runs the crate's tests (a wtransport client against an in-crate fake host).
#
# Usage: render-stream/scripts/build-rs-net.sh [--target linux|windows|macos] [--no-test] [--no-dev-paths]
# Windows cross-builds the DLL and test executables (never runs them on the Linux host), writing
# capture/build-windows/rs-net/rs-net-build.json with their paths and the DLL's exports/imports.
# --target windows --manifest-template FILE also installs the test executables and merges them
# into w-manifest.json beside the capture manifest template for the Windows bundle builder.
# --no-dev-paths uses a no-dev-paths subdirectory of both the capture build tree and rs-net/target.
# The Windows manifest template must be in the capture build directory for the selected mode.
# --target macos requires Apple clang and the SDK on a native macOS host. It combines both
# Apple targets into capture/build/macos/bundle/librender_stream_net.dylib, signs it, checks
# both slices, and records Xcode/SDK provenance and per-slice/final sha256s in rs-net-build.json.
# Honors CARGO_BUILD_JOBS. Linux writes capture/build/rs-net-build.json (toolchain, sha256, exports).
# The module can be built before capture so its ctest run also exercises the WSS cases.
set -euo pipefail

# Measurement isolation: the build holds the machine-wide quiet lock SHARED (lib/quiet.sh), so it
# pauses while a timing leg runs (and inside a runner's hold it nests as a no-op).
# Native macOS CI builds bypass this Linux/procfs lock, as build-capture.sh does.
if [ "${2:-}" != macos ] && [ -z "${RS_QUIET_BUILD_WRAPPED:-}" ]; then
	RS_QUIET_BUILD_WRAPPED=1 exec bash "$(dirname "${BASH_SOURCE[0]}")/lib/quiet.sh" shared \
		--label "$(basename "${BASH_SOURCE[0]}")" -- bash "${BASH_SOURCE[0]}" "$@"
fi

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RS="$(cd "${HERE}/.." && pwd)"
NET="${RS}/rs-net"

test=1
dev_paths=1
target=linux
manifest_template=""
if [ "${1:-}" = --target ]; then
  [ "$#" -ge 2 ] || { echo 'build-rs-net: --target requires linux, windows or macos' >&2; exit 2; }
  target="$2"
  shift 2
fi
if [ "$target" = windows ] && [ "${1:-}" = --manifest-template ]; then
  [ "$#" -ge 2 ] && [ -n "$2" ] || { echo 'build-rs-net: --manifest-template requires a file' >&2; exit 2; }
  manifest_template="$2"
  shift 2
fi
usage() {
  echo "usage: $0 [--target linux|windows|macos] [--manifest-template FILE (Windows only)] [--no-test] [--no-dev-paths]" >&2
  exit 2
}
[[ "$target" = linux || "$target" = windows || "$target" = macos ]] || usage
for arg in "$@"; do
  case "$arg" in
    --no-test) test=0 ;;
    --no-dev-paths) dev_paths=0 ;;
    *) usage ;;
  esac
done
cargo_features=(--features rtc)
mode_suffix=
dev_paths_json=true
if [ "$dev_paths" = 0 ]; then
  cargo_features+=(--no-default-features)
  mode_suffix=/no-dev-paths
  dev_paths_json=false
fi
cargo_target="$NET/target$mode_suffix"
cargo_args=(--offline --locked --release "${cargo_features[@]}" --manifest-path "$NET/Cargo.toml" --target-dir "$cargo_target")

scan_dev_paths() {
  if [ "$dev_paths" = 0 ]; then
    bash "$HERE/check-dev-paths-strings.sh" --kind net "$1"
  fi
}

if [ "$target" = macos ]; then
  if [ "$(uname -s)" != Darwin ]; then
    echo 'build-rs-net: --target macos requires a macOS host with Apple clang and the Xcode SDK; cross-building is not supported' >&2
    exit 2
  fi
  OUT="$RS/capture/build/macos$mode_suffix/bundle"
  mkdir -p "$OUT"
  sdk="$(xcrun --show-sdk-path)"
  for triple in aarch64-apple-darwin x86_64-apple-darwin; do
    minimum=10.15
    [ "$triple" != aarch64-apple-darwin ] || minimum=11.0
    SDKROOT="$sdk" MACOSX_DEPLOYMENT_TARGET="$minimum" \
      cargo build "${cargo_args[@]}" --target "$triple"
    scan_dev_paths "$cargo_target/$triple/release/librender_stream_net.dylib"
  done
  case "$(uname -m)" in
    arm64) host_triple=aarch64-apple-darwin; minimum=11.0 ;;
    x86_64) host_triple=x86_64-apple-darwin; minimum=10.15 ;;
    *) echo 'build-rs-net: unsupported macOS host architecture' >&2; exit 2 ;;
  esac
  if [ "$test" = 1 ]; then
    SDKROOT="$sdk" MACOSX_DEPLOYMENT_TARGET="$minimum" \
      cargo test "${cargo_args[@]}" --target "$host_triple"
  fi
  install_tmp="$(mktemp "$OUT/librender_stream_net.dylib.XXXXXX")"
  trap 'rm -f "${install_tmp}"' EXIT
  lipo -create "$cargo_target/aarch64-apple-darwin/release/librender_stream_net.dylib" \
    "$cargo_target/x86_64-apple-darwin/release/librender_stream_net.dylib" -output "$install_tmp"
  lipo "$install_tmp" -verify_arch arm64 x86_64
  install_name_tool -id '@rpath/librender_stream_net.dylib' "$install_tmp"
  codesign -s - --force "$install_tmp"
  python3 -I "$HERE/m-net-check.py" --json "$OUT/rs-net-check.json" "$install_tmp"
  scan_dev_paths "$install_tmp"
  mv -f "$install_tmp" "$OUT/librender_stream_net.dylib"
  # The probe runs natively on each matrix runner; only the module is distributed universally.
  cp "$cargo_target/$host_triple/release/rs-net-probe" "$OUT/rs-net-probe"
  codesign -s - --force "$OUT/rs-net-probe"
  python3 -I - "$OUT" "$cargo_target" "$host_triple" "$test" "$dev_paths_json" <<'PYMACOS'
import hashlib, json, os, subprocess, sys
from pathlib import Path
out, cargo_target = map(Path, sys.argv[1:3])
def command(*argv):
    return subprocess.check_output(argv, text=True).strip()
def artifact(path):
    return dict(path=str(path), sha256=hashlib.sha256(path.read_bytes()).hexdigest(), bytes=path.stat().st_size)
library = out / "librender_stream_net.dylib"
checks = json.loads((out / "rs-net-check.json").read_text())
checks["path"] = str(library)
checks["signature"]["path"] = str(library)
(out / "rs-net-check.json").write_text(json.dumps(checks, indent=2) + "\n")
report = dict(schema="rs-net-build/1", target="universal-apple-darwin",
    dev_paths=json.loads(sys.argv[5]),
    rustc=command("rustc", "--version"), cargo=command("cargo", "--version"),
    toolchain=dict(xcode=command("xcodebuild", "-version"), sdk=command("xcrun", "--show-sdk-version"),
                   sdk_path=command("xcrun", "--show-sdk-path"), clang=command("xcrun", "clang", "--version"),
                   runner_image=os.environ.get("ImageOS"), runner_image_version=os.environ.get("ImageVersion")),
    library=str(library), library_sha256=artifact(library)["sha256"], library_bytes=library.stat().st_size,
    slices=[dict(target=triple, deployment_target=minimum,
                 **artifact(cargo_target / triple / "release/librender_stream_net.dylib"))
            for triple, minimum in [("aarch64-apple-darwin", "11.0"), ("x86_64-apple-darwin", "10.15")]],
    checks=checks, probe=artifact(out / "rs-net-probe"),
    tests=dict(target=sys.argv[3], ran=sys.argv[4] == "1"))
(out / "rs-net-build.json").write_text(json.dumps(report, indent=2) + "\n")
print(json.dumps(report, indent=2))
PYMACOS
  exit 0
fi

if [ "$target" = windows ]; then
  build="$RS/capture/build-windows$mode_suffix"
  if [ -n "$manifest_template" ]; then
    if [[ "$manifest_template" != /* ]]; then
      manifest_template="$PWD/$manifest_template"
    fi
    template_dir="$(dirname -- "$manifest_template")"
    if ! [ "$template_dir" -ef "$build" ]; then
      echo "build-rs-net: --manifest-template must be in $build for the selected mode (got $manifest_template)" >&2
      exit 2
    fi
    build="$template_dir"
  fi
  OUT="$build/rs-net"
  . "$HERE/lib/llvm-mingw.sh"
  llvm_mingw_ensure
  mkdir -p "$OUT"
  triple=x86_64-pc-windows-gnullvm
  export CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER="$LLVM_MINGW_ROOT/bin/x86_64-w64-mingw32-clang"
  export CC_x86_64_pc_windows_gnullvm="$CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_LINKER"
  export AR_x86_64_pc_windows_gnullvm="$LLVM_MINGW_ROOT/bin/llvm-ar"
  # Keep the cross flags local to this invocation. -static also covers llvm-mingw's unwind and
  # compiler runtime; the PE import gate below proves that no runtime DLL escaped the link.
  export CARGO_TARGET_X86_64_PC_WINDOWS_GNULLVM_RUSTFLAGS='-C target-feature=+crt-static -C link-arg=-static'
  cargo build "${cargo_args[@]}" --target "$triple"
  cargo test "${cargo_args[@]}" --no-run --target "$triple" \
    --message-format=json >"$OUT/test-artifacts.jsonl"
  lib="$cargo_target/$triple/release/render_stream_net.dll"
  install_tmp="$(mktemp "$OUT/render_stream_net.dll.XXXXXX")"
  trap 'rm -f "${install_tmp}"' EXIT
  # Remove COFF symbol tables as well as debug data from the shipped copy, preserving exports.
  "$LLVM_MINGW_ROOT/bin/llvm-strip" --strip-all -o "$install_tmp" "$lib"
  python3 -I "$HERE/w-imports.py" --objdump "$LLVM_MINGW_ROOT/bin/llvm-objdump" \
    --expect-exports grc_net_module_v1,grc_net_rtc_v1,grc_net_tls_v1 --json "$OUT/w-imports.json" "$install_tmp"
  scan_dev_paths "$install_tmp"
  mv -f "$install_tmp" "$OUT/render_stream_net.dll"
  llvm_mingw_record "$OUT/toolchain.json"
  python3 -I - "$OUT" "$triple" "$(rustc --version)" "$(cargo --version)" "$manifest_template" \
    "$LLVM_MINGW_ROOT/bin/llvm-strip" "$dev_paths_json" <<'PYWINDOWS'
import hashlib, json, subprocess, sys
from pathlib import Path
out = Path(sys.argv[1])
tests = {}
for line in (out / "test-artifacts.jsonl").read_text().splitlines():
    artifact = json.loads(line)
    if (artifact.get("reason") == "compiler-artifact" and
            artifact.get("profile", {}).get("test") and artifact.get("executable")):
        tests[artifact["executable"]] = dict(name=artifact["target"]["name"],
                                            path=artifact["executable"],
                                            kind=artifact["target"]["kind"])
if not tests:
    sys.exit("build-rs-net: cargo reported no Windows test executables")
library = out / "render_stream_net.dll"
imports = json.loads((out / "w-imports.json").read_text())["binaries"][0]
report = dict(schema="rs-net-build/1", target=sys.argv[2], rustc=sys.argv[3], cargo=sys.argv[4],
              dev_paths=json.loads(sys.argv[7]),
              toolchain=json.loads((out / "toolchain.json").read_text()), library=str(library),
              library_sha256=hashlib.sha256(library.read_bytes()).hexdigest(),
              library_bytes=library.stat().st_size, exports=imports["exports"],
              imports=imports["imports"], delay_imports=imports["delay_imports"],
              tests=sorted(tests.values(), key=lambda t: t["path"]))
(out / "rs-net-build.json").write_text(json.dumps(report, indent=2) + "\n")
if sys.argv[5]:
    template = Path(sys.argv[5])
    manifest = json.loads(template.read_text())
    # These are Cargo's test harnesses, including the loopback fake-host QUIC/TLS tests.
    # They need the same empty args/env as cargo test, with no browser or capture process.
    test_dir = out / "tests"
    test_dir.mkdir(exist_ok=True)
    for test in report["tests"]:
        dest = test_dir / Path(test["path"]).name
        # --strip-debug alone leaves Rust's large COFF symbol tables in these static harnesses.
        # Strip only the installed copy; keep Cargo's original available for local diagnostics.
        subprocess.run([sys.argv[6], "--strip-all", "-o", str(dest), test["path"]], check=True)
        manifest["tests"].append(dict(name="rs-net-" + test["name"],
            exe=dest.relative_to(template.parent).as_posix(), args=[], env={}))
    manifest["imports_only"].append(dict(exe=library.relative_to(template.parent).as_posix(),
        why="Runtime-loaded net module.",
        expect_exports=["grc_net_module_v1", "grc_net_rtc_v1", "grc_net_tls_v1"]))
    (template.parent / "w-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
print(json.dumps(report, indent=2))
PYWINDOWS
  exit 0
fi

OUT="$RS/capture/build$mode_suffix"
cargo build "${cargo_args[@]}"
if [ "${test}" = 1 ]; then
  cargo test "${cargo_args[@]}"
fi

lib="$cargo_target/release/librender_stream_net.so"
# D17: the module exports only grc_net_* (rustc's cdylib version script exports the #[no_mangle]
# items alone; this keeps it that way, so it cannot collide with rs_core's Rust symbols).
exported="$(nm -D --defined-only "${lib}" | awk '{print $3}' | sort | tr '\n' ' ')"
for sym in ${exported}; do
  case "${sym}" in
    grc_net_*) ;;
    *) echo "build-rs-net: the module exports ${sym} (only grc_net_* allowed): ${exported}" >&2; exit 1 ;;
  esac
done
if [ "${exported}" != "grc_net_module_v1 grc_net_rtc_v1 grc_net_tls_v1 " ]; then
  echo "build-rs-net: unexpected export list: ${exported}" >&2
  exit 1
fi

mkdir -p "${OUT}"
install_tmp="$(mktemp "${OUT}/librender_stream_net.so.XXXXXX")"
trap 'rm -f "${install_tmp}"' EXIT
cp "${lib}" "${install_tmp}"
scan_dev_paths "$install_tmp"
mv -f "${install_tmp}" "${OUT}/librender_stream_net.so"

cat >"${OUT}/rs-net-build.json" <<JSON
{
  "schema": "rs-net-build/1",
  "dev_paths": $dev_paths_json,
  "rustc": "$(rustc --version)",
  "cargo": "$(cargo --version)",
  "library": "${OUT}/librender_stream_net.so",
  "library_sha256": "$(sha256sum "${OUT}/librender_stream_net.so" | cut -d' ' -f1)",
  "library_bytes": $(stat -c %s "${OUT}/librender_stream_net.so"),
  "exports": "${exported% }",
  "probe": "$cargo_target/release/rs-net-probe"
}
JSON
cat "${OUT}/rs-net-build.json"

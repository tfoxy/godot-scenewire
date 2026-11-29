#!/usr/bin/env bash
# Build the optional host module without an FMOD SDK or runtime.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
if [ "$#" -ne 4 ] || [ "$1" != --target ] || [ "$3" != --out ]; then
  echo 'usage: build-fmod-bundle.sh --target linux|windows|macos --out DIR' >&2
  exit 2
fi
target="$2" out="$4"
if [ "$(uname -s)" = Linux ] && [ -z "${GRC_FMOD_BUILD_WRAPPED:-}" ]; then
  GRC_FMOD_BUILD_WRAPPED=1 exec bash "$HERE/lib/quiet.sh" shared \
    --label build-fmod-bundle.sh -- bash "$0" "$@"
fi
build="$ROOT/experiments/render-stream/fmod/build-$target"
cmake_bin="${CMAKE:-cmake}"
args=(-DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=OFF)
case "$target" in
  windows)
    . "$HERE/lib/llvm-mingw.sh"
    llvm_mingw_ensure
    args+=(-DCMAKE_TOOLCHAIN_FILE="$ROOT/experiments/render-stream/capture/cmake/llvm-mingw-x86_64.cmake"
      -DGRC_LLVM_MINGW_ROOT="$LLVM_MINGW_ROOT")
    binary=grc_fmod.dll
    ;;
  macos)
    [ "$(uname -s)" = Darwin ] || { echo 'FMOD macOS build requires Apple clang and SDK' >&2; exit 2; }
    # Apple clang raises the arm64 slice to its platform floor of 11.0.
    args+=('-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64' -DCMAKE_OSX_DEPLOYMENT_TARGET=10.15)
    binary=libgrc_fmod.dylib
    ;;
  linux) binary=libgrc_fmod.so ;;
  *) echo "unsupported FMOD target: $target" >&2; exit 2 ;;
esac
"$cmake_bin" -S "$ROOT/experiments/render-stream/fmod" -B "$build" "${args[@]}"
"$cmake_bin" --build "$build" -j"${CMAKE_BUILD_PARALLEL_LEVEL:-2}"
mkdir -p "$out"
cp "$build/$binary" "$out/$binary"
case "$target" in
  windows)
    "$LLVM_MINGW_ROOT/bin/llvm-strip" --strip-debug -o "$out/$binary" "$build/$binary"
    "$LLVM_MINGW_ROOT/bin/llvm-strip" --strip-debug -o "$out/grc_fmod_smoke.exe" "$build/grc_fmod_smoke.exe"
    python3 -I "$HERE/w-imports.py" --objdump "$LLVM_MINGW_ROOT/bin/llvm-objdump" \
      --expect-exports grc_fmod_get_v1 "$out/$binary"
    python3 -I "$HERE/w-imports.py" --objdump "$LLVM_MINGW_ROOT/bin/llvm-objdump" \
      "$out/grc_fmod_smoke.exe"
    ;;
  macos)
    lipo "$out/$binary" -verify_arch arm64 x86_64
    for arch in x86_64 arm64; do
      minimum=10.15
      [ "$arch" != arm64 ] || minimum=11.0
      build_info="$(vtool -arch "$arch" -show-build "$out/$binary")"
      actual="$(awk '$1 == "minos" { print $2 }' <<< "$build_info")"
      if [ "$actual" != "$minimum" ]; then
        echo "FMOD macOS minimum mismatch: $arch expected $minimum, got '${actual:-missing}'" >&2
        exit 1
      fi
      echo "PASS FMOD macOS minimum: $arch minos $actual"
    done
    codesign -s - --force "$out/$binary"
    codesign --verify --strict "$out/$binary"
    mkdir -p "$out/bin"
    cp "$build/grc_fmod_smoke" "$out/bin/"
    lipo "$out/bin/grc_fmod_smoke" -verify_arch arm64 x86_64
    codesign -s - --force "$out/bin/grc_fmod_smoke"
    codesign --verify --strict "$out/bin/grc_fmod_smoke"
    loader="$out/bin/grc_fmod_smoke"
    ;;
  linux)
    bash "$HERE/check-fmod-licence.sh" --root "$ROOT" --lib "$out/$binary"
    loader="$build/grc_fmod_smoke"
    ;;
esac
if [ "$target" != windows ]; then
  python3 -I - "$loader" "$out/$binary" <<'PYSMOKE'
import subprocess
import sys
subprocess.run(sys.argv[1:], check=True, timeout=30)
PYSMOKE
fi

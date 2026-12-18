#!/usr/bin/env bash
# Build and stage the Windows release files from source: the capture GDExtension, the runtime net
# module and the optional FMOD host module, cross-built with the pinned llvm-mingw, plus their
# GDExtension descriptor, LICENSE, NOTICE, THIRD_PARTY_LICENSES.txt (third-party-licenses.py) and
# build-info.txt. Nothing is modified after staging: code signing operates on these exact files,
# and lib/windows-release-pack.py adds checksums and the manifest afterwards.
#
# Usage: render-stream/scripts/build-windows-release.sh [--out DIR]
# Without --out the files go to render-stream/capture/build-windows/release, which this script
# owns and replaces on every run. An explicit --out DIR must be absent or an empty directory;
# anything else is refused (exit 2) before building, so no caller's files are ever deleted.
# The capture build tree is build-capture.sh --target windows's, with the same configuration.
set -euo pipefail

usage() {
	echo 'usage: build-windows-release.sh [--out DIR]  (DIR must be absent or an empty directory)' >&2
	exit 2
}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RS="$(cd "$HERE/.." && pwd)"
ROOT="$(cd "$RS/.." && pwd)"
CAPTURE="$RS/capture"
B="$CAPTURE/build-windows"
OUT="$B/release"
OWN_OUT=1
if [ "${1:-}" = --out ]; then
	[ "$#" -eq 2 ] && [ -n "$2" ] || usage
	OUT="$2"
	OWN_OUT=0
	if [ -e "$OUT" ] || [ -L "$OUT" ]; then
		if [ ! -d "$OUT" ] || [ -L "$OUT" ] || [ -n "$(ls -A "$OUT")" ]; then
			echo "build-windows-release: --out $OUT exists and is not an empty directory; refusing" >&2
			exit 2
		fi
	fi
elif [ "$#" -ne 0 ]; then
	usage
fi

# Measurement isolation, as in build-capture.sh: hold the machine-wide quiet lock SHARED (a no-op
# inside a runner's hold and on CI, where the lock directory is private). The arguments are
# checked first, so a refusal never waits for the lock.
if [ -z "${RS_QUIET_BUILD_WRAPPED:-}" ]; then
	RS_QUIET_BUILD_WRAPPED=1 exec bash "$HERE/lib/quiet.sh" shared \
		--label "$(basename "${BASH_SOURCE[0]}")" -- bash "${BASH_SOURCE[0]}" "$@"
fi

CMAKE="${CMAKE:-/snap/bin/cmake}"
[ -x "$CMAKE" ] || CMAKE=cmake
JOBS="${CMAKE_BUILD_PARALLEL_LEVEL:-$(nproc)}"

. "$HERE/lib/llvm-mingw.sh"
llvm_mingw_ensure

"$CMAKE" -S "$CAPTURE" -B "$B" \
	-DCMAKE_TOOLCHAIN_FILE="$CAPTURE/cmake/llvm-mingw-x86_64.cmake" \
	-DGRC_LLVM_MINGW_ROOT="$LLVM_MINGW_ROOT" \
	-DCMAKE_BUILD_TYPE=RelWithDebInfo -DSCENEWIRE_DEV_PATHS=ON
"$CMAKE" --build "$B" --target render_stream_capture -j"$JOBS"
bash "$HERE/build-rs-net.sh" --target windows
fmod="$B/release-fmod"
rm -rf "$fmod"
CMAKE="$CMAKE" bash "$HERE/build-fmod-bundle.sh" --target windows --out "$fmod"

# Only the script's own default directory is replaced; an explicit --out was checked empty above.
[ "$OWN_OUT" = 0 ] || rm -rf "$OUT"
mkdir -p "$OUT"
# Debug sections only: the COFF export table and the version resource stay (w-imports and
# w-version below check the staged bytes).
"$LLVM_MINGW_ROOT/bin/llvm-strip" --strip-debug -o "$OUT/render_stream_capture.dll" "$B/bin/render_stream_capture.dll"
cp "$B/rs-net/render_stream_net.dll" "$OUT/render_stream_net.dll"
cp "$fmod/grc_fmod.dll" "$OUT/grc_fmod.dll"
# The release layout is flat: the descriptor names the DLL beside it.
sed 's#^windows.x86_64 = .*#windows.x86_64 = "render_stream_capture.dll"#' \
	"$B/render_stream_capture.gdextension" >"$OUT/render_stream_capture.gdextension"
grep -qx 'windows.x86_64 = "render_stream_capture.dll"' "$OUT/render_stream_capture.gdextension"
cp "$ROOT/LICENSE" "$ROOT/NOTICE" "$OUT/"
python3 -I "$HERE/third-party-licenses.py" --llvm-mingw-root "$LLVM_MINGW_ROOT" \
	--out "$OUT/THIRD_PARTY_LICENSES.txt"

imports=(python3 -I "$HERE/w-imports.py" --objdump "$LLVM_MINGW_ROOT/bin/llvm-objdump")
"${imports[@]}" --expect-exports grc_library_init,grc_carrier_register,grc_audio_cue_get_v1,grc_audio_link_attach_v1,grc_audio_link_in \
	"$OUT/render_stream_capture.dll"
"${imports[@]}" --expect-exports grc_net_module_v1,grc_net_rtc_v1,grc_net_tls_v1 "$OUT/render_stream_net.dll"
"${imports[@]}" --expect-exports grc_fmod_get_v1 "$OUT/grc_fmod.dll"
python3 -I "$HERE/w-version.py" --package-json "$ROOT/package.json" \
	"$OUT/render_stream_capture.dll" "$OUT/render_stream_net.dll" "$OUT/grc_fmod.dll"

llvm_mingw_record "$B/release-toolchain.json"
{
	printf 'product=Scenewire\nversion=%s\n' "$(python3 -I -c 'import json, sys; print(json.load(open(sys.argv[1]))["version"])' "$ROOT/package.json")"
	printf 'git_sha=%s\n' "$(git -C "$ROOT" rev-parse HEAD)"
	printf 'target=x86_64-pc-windows (llvm-mingw, UCRT, static runtime)\n'
	printf 'build_type=RelWithDebInfo, debug sections stripped\n'
	printf 'llvm_mingw=%s\n' "$(python3 -I -c 'import json, sys; t = json.load(open(sys.argv[1])); print(t["asset"], "sha256", t["sha256"], "|", t["clang"])' "$B/release-toolchain.json")"
	printf 'rustc=%s\ncargo=%s\n' "$(rustc --version)" "$(cargo --version)"
	printf 'cmake=%s\n' "$("$CMAKE" --version | head -1)"
	printf 'host=%s\n' "$(uname -srm)"
	printf 'runner_image=%s\nrunner_image_version=%s\n' "${ImageOS:-local}" "${ImageVersion:-local}"
} >"$OUT/build-info.txt"
cat "$OUT/build-info.txt"
echo "windows release staged: $OUT"

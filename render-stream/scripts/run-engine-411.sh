#!/usr/bin/env bash
# Compare file transactions with root viewport readbacks in one private compositor.
set -euo pipefail
usage() {
	echo "usage: $0 --engine 4.1.1|4.5.1 --out DIR [--sabotage (4.1.1 only)]" >&2
	exit 2
}

engine= out=
sabotage=()
expect=()
while (($#)); do
	case "$1" in
	--engine) engine=${2:-} ;;
	--out) out=${2:-} ;;
	--sabotage)
		sabotage=(GRC_SABOTAGE=publish-before-draw)
		expect=(--expect-early)
		shift
		continue
		;;
	*) usage ;;
	esac
	(($# >= 2)) || usage
	shift 2
done
[[ -n $out ]] || usage

cache="$HOME/.cache/godot-render-stream"
build="$PWD/render-stream/capture/build"
case "$engine" in
4.1.1)
	editor="$cache/editors/4.1.1-stable/godot"
	import=(--editor --quit)
	fps=()
	extension="$build/render_stream_capture_4_1.gdextension"
	;;
4.5.1)
	((${#sabotage[@]} == 0)) || usage
	editor=$(mise which godot)
	import=(--import)
	fps=(--max-fps 60)
	extension="$build/render_stream_capture.gdextension"
	;;
*) usage ;;
esac
binary="$cache/templates/$engine-stable/linux_release.x86_64"
calibration="$PWD/render-stream/calibration/godot-$engine-stable-linux-release.json"
for file in "$editor" "$binary" "$calibration" "$extension"; do
	[[ -f $file ]] || { echo "Missing $file" >&2; exit 1; }
done

source render-stream/scripts/lib/gamescope.sh
[[ $GS_DISPLAY_MODE == gamescope ]] || gs_die "requires private gamescope"
mkdir -p "$out"
[[ -z "$(ls -A "$out")" ]] || { echo "pass an empty --out" >&2; exit 2; }
out=$(realpath "$out")
project="$out/project"
mkdir "$project" "$out/evidence" "$out/store"
cp render-stream/fixtures/engine-411/{project.godot,main.tscn,main.gd} "$project/"
if ((${#fps[@]} == 0)); then
	sed -i '/^\[application\]$/a run/max_fps=60' "$project/project.godot"
fi

gs_strip_env_args
home_env=(XDG_CONFIG_HOME="$out/config" XDG_DATA_HOME="$out/data" XDG_CACHE_HOME="$out/cache")
env "${GS_STRIP_ARGS[@]}" "${home_env[@]}" "$editor" --headless --path "$project" \
	"${import[@]}" >"$out/import.log" 2>&1
gs_start 640 360 "$out/display"
trap 'gs_teardown "$out/display"' EXIT
env -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" "${home_env[@]}" XDG_SESSION_TYPE=x11 DISPLAY="$GS_DISPLAY" \
	"${sabotage[@]}" GRC_EXTENSION="$extension" GRC_CALIBRATION="$calibration" GRC_MODE=arm GRC_ADOPT=arm \
	GRC_STREAM_VERSION=24 GRC_ROOT_SIZE=presentation:640x360 GRC_EVIDENCE_DIR="$out/evidence" \
	GRC_STREAM_OUT="$out/record.bin" GRC_RESOURCE_STORE_DIR="$out/store" RS_DRAW_LOG="$out/draws.jsonl" \
	timeout -k 5 90 "$binary" --path "$project" --rendering-driver opengl3 --display-driver x11 \
	--audio-driver Dummy --resolution 640x360 "${fps[@]}" >"$out/host.log" 2>&1
gs_teardown "$out/display"
trap - EXIT
if grep -E 'ERROR:|SCRIPT ERROR' "$out"/{import,host}.log; then
	exit 1
fi
mise exec -- pnpm exec tsx --conditions=development render-stream/scripts/check-engine-411.ts "$out" "${expect[@]}"

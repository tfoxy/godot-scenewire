#!/usr/bin/env bash
# Compare scripted point-light states on dummy storage and Vulkan mobile/llvmpipe.
# Usage: run-lights-2d.sh --calibration FILE --binary FILE --out DIRECTORY
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(dirname "$SCRIPT_DIR")"
REPO_ROOT="$(dirname "$EXPERIMENT_DIR")"
EXTENSION="$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension"
while (($#)); do
	case "$1" in
	--binary) BINARY=$(realpath "$2") ;;
	--calibration) CALIBRATION=$(realpath "$2") ;;
	--out) OUT=$(realpath -m "$2") ;;
	*) echo "unknown flag $1" >&2; exit 2 ;;
	esac
	shift 2
done
: "${BINARY:?--binary required}" "${CALIBRATION:?--calibration required}" "${OUT:?--out required}"
[[ -f "$BINARY" && -f "$CALIBRATION" && -f "$EXTENSION" ]]
mkdir -p "$OUT"
[[ -z "$(ls -A "$OUT")" ]] || { echo "pass an empty --out" >&2; exit 2; }
LEGS_LOG=run-lights-2d
HAVE_STRACE=0
HEADLESS_TIMEOUT_S=60
RENDERED_TIMEOUT_S=90
source "$SCRIPT_DIR/lib/gamescope.sh"
source "$SCRIPT_DIR/lib/legs.sh"
source "$SCRIPT_DIR/lib/gate4-record.sh"
source "$SCRIPT_DIR/lib/scratch.sh"

project=""
cleanup() {
	if [[ -n "$project" ]]; then rm -rf "$project" || true; fi
	if [[ -n "${CURRENT_CHILD_PID:-}" ]] && kill -0 "$CURRENT_CHILD_PID" 2>/dev/null; then
		kill "$CURRENT_CHILD_PID" 2>/dev/null || true
	fi
}
trap cleanup EXIT

# A release template starts from its executable's folder even with --path.
project="$(scratch_dir "$OUT" 100)"
mkdir "$project/.godot"
printf "list=[]\n" >"$project/.godot/global_script_class_cache.cfg"
cp "$EXPERIMENT_DIR/fixtures/lights-2d/"{project.godot,lights.gd,lights.tscn} "$project/"
cp --reflink=auto "$BINARY" "$project/engine"
BINARY="$project/engine"
gs_launch_godot() {
	local display="$1" binary="$2" log_file="$4"
	shift 4
	gs_require_live
	gs_strip_env_args
	env -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" XDG_SESSION_TYPE=x11 DISPLAY="$display" \
		"${GS_GODOT_ENV[@]}" "$binary" --rendering-driver vulkan --rendering-method mobile --display-driver x11 "$@" \
		>"$log_file" 2>&1 &
	GS_LAST_GODOT_PID=$!
}
for leg in headless rendered; do
	dir="$OUT/$leg"
	mkdir -p "$dir/evidence" "$dir/pictures"
	record_home "$leg"
	# Preserve the RGBAF alpha in the reference image while testing refusal at step 13.
	LEG_ENV=("${RECORD_ENV[@]}" GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION"
		GRC_MODE=arm GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=24
		GRC_STREAM_PATCH_OUT="$dir/patch.rs24" GRC_STREAM_OUT="$dir/full.rs24"
		GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_ROOT_SIZE=enforce-min-size GRC_CANVAS2D=3
		GRC_RESOURCE_STORE_DIR="$dir/store" GRC_VALIDATION_LOG=on GRC_TEXTURE_DECODE=off
		GRC_RESOURCE_FORMATS=L8,LA8,R8,RG8,RGB8,RGBA8
		GRC_LIGHT_PICTURES="$dir/pictures")
	if [[ "$leg" == headless ]]; then
		LEG_ENV+=(GRC_PREDRAW_PUMP=1)
		run_headless "$dir" none -- "$BINARY" --headless
	else
		LEG_ENV+=(VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json)
		gs_start 640 360 "$OUT/display"
		run_rendered "$dir" "$project"
		gs_teardown "$OUT/display"
		grep -i llvmpipe "$dir/stdout.log"
	fi
	[[ $(cat "$dir/exit-code.txt") == 0 ]] || { tail -30 "$dir/stdout.log"; exit 1; }
done
legs_run_checker mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/lights-2d/check.ts" "$OUT"

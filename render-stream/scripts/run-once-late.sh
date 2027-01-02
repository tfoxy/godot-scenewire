#!/usr/bin/env bash
# One-shot viewport drawings survive the removal of their inputs, including a late hello.
# Pass --core <build-web.sh output> to reuse a browser build.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(dirname "$SCRIPT_DIR")"
REPO_ROOT="$(dirname "$EXPERIMENT_DIR")"
EXTENSION="$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension"
CHECKER="$EXPERIMENT_DIR/rs-core/target/release/rs-core-check"
CORE_ARGS=()
ONLY_HEADLESS=0
BUDGET_DROP=0
while (($#)); do
	case "$1" in
	--binary) BINARY=$(realpath "$2"); shift ;;
	--calibration) CALIBRATION=$(realpath "$2"); shift ;;
	--out) OUT=$(realpath -m "$2"); shift ;;
	--extension) EXTENSION=$(realpath "$2"); shift ;;
	--rs-core-check) CHECKER=$(realpath "$2"); shift ;;
	--core) CORE_ARGS=(--core "$(realpath "$2")"); shift ;;
	--only-headless) ONLY_HEADLESS=1 ;;
	--budget-drop) ONLY_HEADLESS=1; BUDGET_DROP=1 ;;
	*) echo "unknown flag $1" >&2; exit 2 ;;
	esac
	shift
done
: "${BINARY:?--binary required}" "${CALIBRATION:?--calibration required}" "${OUT:?--out required}"
[[ -f "$BINARY" && -f "$CALIBRATION" && -f "$EXTENSION" && -x "$CHECKER" ]]
mkdir -p "$OUT"
[[ -z "$(ls -A "$OUT")" ]] || { echo "pass an empty --out" >&2; exit 2; }
LEGS_LOG=run-once-late
HAVE_STRACE=0
HEADLESS_TIMEOUT_S=40
RENDERED_TIMEOUT_S=40
source "$SCRIPT_DIR/lib/gamescope.sh"
source "$SCRIPT_DIR/lib/legs.sh"
source "$SCRIPT_DIR/lib/gate4-record.sh"
source "$SCRIPT_DIR/lib/scratch.sh"

viewer_pid=""
project=""
cleanup() {
	if [[ -n "$project" ]]; then rm -rf "$project" || true; fi
	if [[ -n "${viewer_pid:-}" ]]; then
		kill "$viewer_pid" 2>/dev/null || true
	fi
	if [[ -n "${CURRENT_CHILD_PID:-}" ]]; then
		kill "$CURRENT_CHILD_PID" 2>/dev/null || true
	fi
	gs_teardown "$OUT/display"
}
trap cleanup EXIT

# A release template starts from its executable's folder even with --path.
project="$(scratch_dir "$OUT" 100)"
mkdir -p "$project/.godot"
printf "list=[]\n" >"$project/.godot/global_script_class_cache.cfg"
cp "$EXPERIMENT_DIR/fixtures/once-late/"{project.godot,once.gd,once.tscn} "$project/"
cp --reflink=auto "$BINARY" "$project/engine"
BINARY="$project/engine"
gs_launch_godot() {
	local display="$1" binary="$2" project_path="$3" log_file="$4"
	shift 4
	gs_require_live
	gs_strip_env_args
	env -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" XDG_SESSION_TYPE=x11 DISPLAY="$display" \
		"${GS_GODOT_ENV[@]}" "$binary" --rendering-driver vulkan --rendering-method mobile --display-driver x11 --path "$project_path" "$@" \
		>"$log_file" 2>&1 &
	GS_LAST_GODOT_PID=$!
}
legs=(headless)
if [[ "$ONLY_HEADLESS" == 0 ]]; then legs=(rendered headless headless-late-only); fi
for leg in "${legs[@]}"; do
	dir="$OUT/$leg"
	mkdir -p "$dir/evidence" "$dir/pictures"
	record_home "$leg"
	LEG_ENV=("${RECORD_ENV[@]}" GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION"
		GRC_MODE=arm GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=24
		GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_ROOT_SIZE=enforce-min-size GRC_CANVAS2D=3
		GRC_VALIDATION_LOG=on GRC_TEXTURE_DECODE=off GRC_LIVE_LISTEN=127.0.0.1:0
		GRC_LIVE_MAX_CONNECTIONS=2 GRC_LIVE_CODING=off
		GRC_ONCE_STAGE="$dir" GRC_ONCE_PICTURES="$dir/pictures")
	if [[ "$BUDGET_DROP" == 1 ]]; then
		LEG_ENV+=(GRC_ONCE_BUDGET_DROP=1 GRC_RESOURCE_BUDGET_BYTES=550)
	fi
	mode=both
	if [[ "$leg" == headless-late-only ]]; then
		mode=late-only
	else
		LEG_ENV+=(GRC_LIVE_AWAIT_HELLOS=1 GRC_LIVE_AWAIT_HELLO_MS=10000)
	fi
	if [[ "$leg" == rendered ]]; then
		gs_start 640 360 "$OUT/display"
	fi
	(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/once-late/viewers.ts" "$dir" "$mode") >"$dir/viewers.log" 2>&1 &
	viewer_pid=$!
	if [[ "$leg" == rendered ]]; then
		LEG_ENV+=(VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json)
		RENDERED_EXTRA_ARGS=(--max-fps 60)
		run_rendered "$dir" "$project"
		gs_teardown "$OUT/display"
		grep -i llvmpipe "$dir/stdout.log"
	else
		LEG_ENV+=(GRC_PREDRAW_PUMP=1)
		run_headless "$dir" none -- "$BINARY" --headless --path "$project" --max-fps 60
	fi
	[[ $(cat "$dir/exit-code.txt") == 0 ]] || { tail -30 "$dir/stdout.log"; exit 1; }
	wait "$viewer_pid" || { tail -30 "$dir/viewers.log"; exit 1; }
	viewer_pid=""
	if [[ "$leg" == rendered ]]; then
		(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
			"$SCRIPT_DIR/client-live-check.ts" --once-late "$dir" --dir "$dir/browser" \
			--port 0 --window 1 --canvas2d 3 "${CORE_ARGS[@]}") >"$dir/browser.log" 2>&1 || {
			tail -30 "$dir/browser.log"; exit 1
		}
		python3 "$SCRIPT_DIR/once-late/check.py" --browser "$dir"
	fi
	python3 "$SCRIPT_DIR/once-late/check.py" "$CHECKER" "$dir" "$BUDGET_DROP"
done

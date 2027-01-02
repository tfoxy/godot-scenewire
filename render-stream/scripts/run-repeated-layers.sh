#!/usr/bin/env bash
# A scrolling Parallax2D and a mirrored ParallaxLayer: the host's picture against the browser's,
# for an early and a late viewer, at two scroll positions.
# Pass --core <build-web.sh output> to reuse a browser build.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(dirname "$SCRIPT_DIR")"
REPO_ROOT="$(dirname "$EXPERIMENT_DIR")"
EXTENSION="$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension"
CHECKER="$EXPERIMENT_DIR/rs-core/target/release/rs-core-check"
CORE=""
while (($#)); do
	case "$1" in
	--binary) BINARY=$(realpath "$2"); shift ;;
	--calibration) CALIBRATION=$(realpath "$2"); shift ;;
	--out) OUT=$(realpath -m "$2"); shift ;;
	--extension) EXTENSION=$(realpath "$2"); shift ;;
	--rs-core-check) CHECKER=$(realpath "$2"); shift ;;
	--core) CORE=$(realpath "$2"); shift ;;
	*) echo "unknown flag $1" >&2; exit 2 ;;
	esac
	shift
done
: "${BINARY:?--binary required}" "${CALIBRATION:?--calibration required}" "${OUT:?--out required}"
[[ -f "$BINARY" && -f "$CALIBRATION" && -f "$EXTENSION" && -x "$CHECKER" ]]
mkdir -p "$OUT"
[[ -z "$(ls -A "$OUT")" ]] || { echo "pass an empty --out" >&2; exit 2; }
LEGS_LOG=run-repeated-layers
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
cp "$EXPERIMENT_DIR/fixtures/repeated-layers/"{project.godot,layers.gd,layers.tscn} "$project/"
cp --reflink=auto "$BINARY" "$project/engine"
BINARY="$project/engine"

dir="$OUT/rendered"
mkdir -p "$dir/evidence" "$dir/pictures"
record_home rendered
LEG_ENV=("${RECORD_ENV[@]}" GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION"
	GRC_MODE=arm GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=24
	GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_ROOT_SIZE=enforce-min-size GRC_CANVAS2D=3
	GRC_VALIDATION_LOG=on GRC_TEXTURE_DECODE=off GRC_LIVE_LISTEN=127.0.0.1:0
	GRC_LIVE_MAX_CONNECTIONS=2 GRC_LIVE_CODING=off
	GRC_LIVE_AWAIT_HELLOS=1 GRC_LIVE_AWAIT_HELLO_MS=10000
	GRC_REPEAT_STAGE="$dir" GRC_REPEAT_PICTURES="$dir/pictures")
gs_start 640 360 "$OUT/display"
# The early and the late viewer of run-once-late.sh: both record what the host sends them.
(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
	"$SCRIPT_DIR/once-late/viewers.ts" "$dir" both) >"$dir/viewers.log" 2>&1 &
viewer_pid=$!
RENDERED_EXTRA_ARGS=(--max-fps 60)
run_rendered "$dir" "$project"
gs_teardown "$OUT/display"
[[ $(cat "$dir/exit-code.txt") == 0 ]] || { tail -30 "$dir/stdout.log"; exit 1; }
wait "$viewer_pid" || { tail -30 "$dir/viewers.log"; exit 1; }
viewer_pid=""
for viewer in early late; do
	core="${CORE:-$dir/browser-early/core}"
	core_args=()
	if [[ -f "$core/build.json" ]]; then core_args=(--core "$core"); fi
	(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/client-live-check.ts" --repeated-layers "$dir" --viewer "$viewer" \
		--dir "$dir/browser-$viewer" --port 0 --window 1 --canvas2d 3 "${core_args[@]}") \
		>"$dir/browser-$viewer.log" 2>&1 || { tail -30 "$dir/browser-$viewer.log"; exit 1; }
done
python3 "$SCRIPT_DIR/repeated-layers/check.py" "$CHECKER" "$dir"

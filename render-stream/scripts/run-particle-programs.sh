#!/usr/bin/env bash
# Particle shaders of the game's own, frozen after their preprocess: the engine's picture against
# the browser's, for an early viewer, a late one, one after a lost WebGL context and a live restart,
# and against the native receiver's replay of the same run's recording.
# --vulkan renders the host, and the native receiver, with Vulkan Mobile instead of OpenGL.
# Build capture and rs-core-ext first.
# Pass --core <build-web.sh output> to reuse a browser build.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(dirname "$SCRIPT_DIR")"
REPO_ROOT="$(dirname "$EXPERIMENT_DIR")"
EXTENSION="$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"
CORE=""
HOST_ARGS=(--max-fps 60)
NATIVE_RENDERER=(--rendering-method gl_compatibility --rendering-driver opengl3)
while (($#)); do
	case "$1" in
	--binary) BINARY=$(realpath "$2"); shift ;;
	--calibration) CALIBRATION=$(realpath "$2"); shift ;;
	--out) OUT=$(realpath -m "$2"); shift ;;
	--extension) EXTENSION=$(realpath "$2"); shift ;;
	--core) CORE=$(realpath "$2"); shift ;;
	--vulkan)
		HOST_ARGS+=(--rendering-driver vulkan --rendering-method mobile)
		NATIVE_RENDERER=(--rendering-method mobile --rendering-driver vulkan)
		;;
	*) echo "unknown flag $1" >&2; exit 2 ;;
	esac
	shift
done
: "${BINARY:?--binary required}" "${CALIBRATION:?--calibration required}" "${OUT:?--out required}"
[[ -f "$BINARY" && -f "$CALIBRATION" && -f "$EXTENSION" ]]
[[ -f "$RECEIVER_DIR/ext/build/librs_core_ext.so" ]] ||
	{ echo "run build-rs-core-ext.sh first" >&2; exit 2; }
mkdir -p "$OUT"
[[ -z "$(ls -A "$OUT")" ]] || { echo "pass an empty --out" >&2; exit 2; }
LEGS_LOG=run-particle-programs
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
receiver_prepare "$RECEIVER_DIR" "$OUT"
receiver_import "$OUT/receiver-import.log"

# A release template starts from its executable's folder even with --path.
project="$(scratch_dir "$OUT" 100)"
mkdir -p "$project/.godot"
printf "list=[]\n" >"$project/.godot/global_script_class_cache.cfg"
cp "$EXPERIMENT_DIR/fixtures/particle-programs/"{project.godot,programs.gd,programs.tscn,*.gdshader} \
	"$project/"
cp --reflink=auto "$BINARY" "$project/engine"
BINARY="$project/engine"

dir="$OUT/rendered"
mkdir -p "$dir/evidence" "$dir/pictures"
# No canvas2d grant: the native receiver refuses one, and it replays this run's own recording.
record_home rendered
LEG_ENV=("${RECORD_ENV[@]}" GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION"
	GRC_MODE=arm GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=24
	GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_ROOT_SIZE=enforce-min-size
	GRC_VALIDATION_LOG=on GRC_TEXTURE_DECODE=off GRC_LIVE_LISTEN=127.0.0.1:0
	GRC_LIVE_MAX_CONNECTIONS=2 GRC_LIVE_CODING=off
	GRC_LIVE_AWAIT_HELLOS=1 GRC_LIVE_AWAIT_HELLO_MS=10000
	GRC_PROGRAMS_STAGE="$dir" GRC_PROGRAMS_PICTURES="$dir/pictures"
	GRC_RESOURCE_STORE_DIR="$dir/store" GRC_STREAM_OUT="$dir/host.rs24"
	GRC_STREAM_PATCH_OUT="$dir/host-patch.rs24")
unset GRC_RESOURCE_FORMATS

core="$CORE"
if [[ -z "$core" ]]; then
	core="$OUT/core"
	bash "$REPO_ROOT/packages/render-stream-client/scripts/build-web.sh" "$core" \
		>"$OUT/core.log" 2>&1 || { tail -30 "$OUT/core.log"; exit 1; }
fi

gs_start 640 360 "$OUT/display"
# The early and the late viewer of run-once-late.sh: both record what the host sends them.
(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
	"$SCRIPT_DIR/once-late/viewers.ts" "$dir" both) >"$dir/viewers.log" 2>&1 &
viewer_pid=$!
RENDERED_EXTRA_ARGS=("${HOST_ARGS[@]}")
run_rendered "$dir" "$project"
[[ $(cat "$dir/exit-code.txt") == 0 ]] || { tail -30 "$dir/stdout.log"; exit 1; }
wait "$viewer_pid" || { tail -30 "$dir/viewers.log"; exit 1; }
viewer_pid=""

browser_pids=()
viewers=(early late control)
for viewer in "${viewers[@]}"; do
	(cd "$REPO_ROOT" && exec mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/client-live-check.ts" --particle-programs "$dir" --viewer "$viewer" \
		--dir "$dir/browser-$viewer" --port 0 --window 1 --core "$core") \
		>"$dir/browser-$viewer.log" 2>&1 &
	browser_pids+=("$!")
done
# Beside the browser legs: the native receiver, shooting the two compared transactions.
native="$dir/native"
mkdir -p "$native/cache" "$native/shots"
seqs=$(python3 "$SCRIPT_DIR/particle-programs/check.py" --seqs "$dir")
LEG_ENV=(RS_RECEIVER_RECORDING="$dir/host-patch.rs24" RS_RECEIVER_STORE_DIR="$dir/store"
	RS_RECEIVER_OUT="$native/applied.json" RS_RECEIVER_CACHE_DIR="$native/cache"
	RS_RECEIVER_SHOT_SEQS="$seqs")
RENDERED_EXTRA_ARGS=("${NATIVE_RENDERER[@]}" --max-fps 60)
run_rendered "$native" "$RECEIVER_DIR"
gs_teardown "$OUT/display"
failed=0
if [[ $(cat "$native/exit-code.txt") != 0 ]] || rg -q '^(SCRIPT )?ERROR:' "$native/stdout.log"; then
	tail -30 "$native/stdout.log"
	failed=1
fi
for i in "${!viewers[@]}"; do
	wait "${browser_pids[$i]}" || { tail -30 "$dir/browser-${viewers[$i]}.log"; failed=1; }
done
((failed == 0)) || exit 1
python3 "$SCRIPT_DIR/particle-programs/check.py" "$dir"

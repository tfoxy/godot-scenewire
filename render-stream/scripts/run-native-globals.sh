#!/usr/bin/env bash
# Replay a recording of the early-load globals scene (fixtures/canvas-inputs/early-globals) through
# the native receiver on RD (mobile) and GLES3, in a private gamescope, and check the areas'
# colours: every area at the end, and the `color` area before and after the patch of frame 39.
# Build the receiver's extension and import the receiver project first. About a minute.
#
# Usage: run-native-globals.sh [--headless] [--sabotage] <recording dir> [absolute out dir]
#   <recording dir>  holds recording-patch.rs2 and its store/
#   --sabotage       changed globals keep their first value, so the leg must FAIL
#   --headless       replay only, without a display: no picture, so no colour is checked
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$HERE/../.." && pwd)"
RECEIVER_DIR="$REPO_ROOT/render-stream/receiver"
HEADLESS=0
SABOTAGE=""
while [[ "${1:-}" == --* ]]; do
	case "$1" in
	--headless) HEADLESS=1 ;;
	--sabotage) SABOTAGE=skip-global-set ;;
	*) echo "unknown option $1" >&2 && exit 2 ;;
	esac
	shift
done
if [ $# -lt 1 ] || [ $# -gt 2 ] || [[ "${2:-}" == --* ]]; then
	echo "usage: run-native-globals.sh [--headless] [--sabotage] <recording dir> [out]" >&2
	exit 2
fi
SOURCE_DIR="$(cd "$1" && pwd)"
OUT="${2:-$REPO_ROOT/.local/native-globals}"
[[ "$OUT" = /* ]] || { echo 'Out directory must be absolute' >&2; exit 2; }
RECORDING="$SOURCE_DIR/recording-patch.rs2"
STORE="$SOURCE_DIR/store"
[ -f "$RECORDING" ] && [ -d "$STORE" ] || { echo "$SOURCE_DIR has no recording-patch.rs2 and store/" >&2; exit 2; }
EXPECTED="$REPO_ROOT/render-stream/fixtures/canvas-inputs/early-globals/expected.json"
mkdir -p "$OUT"

check() {
	(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
		render-stream/scripts/native-globals-check.ts "$@")
}
SEQS="$(check seqs "$RECORDING")"

source "$HERE/lib/receiver-engine.sh"
receiver_prepare "$RECEIVER_DIR"
receiver_import
leg_env() {
	local dir="$1"
	rm -rf "$dir"
	mkdir -p "$dir/cache"
	printf '%s\n' "RS_RECEIVER_RECORDING=$RECORDING" "RS_RECEIVER_STORE_DIR=$STORE" \
		"RS_RECEIVER_OUT=$dir/applied.json" "RS_RECEIVER_CACHE_DIR=$dir/cache" \
		"RS_RECEIVER_SABOTAGE=$SABOTAGE"
}

# The replay itself: it exited 0, reported no engine error, and said it was done.
replayed() {
	local code="$1" log="$2"
	[ "$code" = 0 ] && ! rg -q '^(SCRIPT )?ERROR:' "$log" && rg -q '^\[receiver\] ok:' "$log"
}

if [ "$HEADLESS" = 1 ]; then
	dir="$OUT/headless"
	mapfile -t env_words < <(leg_env "$dir")
	code=0
	receiver_guard "$RECEIVER_DIR" "$RECEIVER_BINARY" --headless
	receiver_evidence "$dir" "$RECEIVER_BINARY" "$RECEIVER_LAUNCH_HASH"
	env -C "$RECEIVER_DIR" "${env_words[@]}" timeout 90 "$RECEIVER_BINARY" --headless >"$dir/stdout.log" 2>&1 || code=$?
	if ! replayed "$code" "$dir/stdout.log"; then
		echo "headless: FAIL (see $dir/stdout.log)"
		exit 1
	fi
	echo "headless: replayed, shots would be of seqs $SEQS; colours NOT checked"
	exit 0
fi

LEGS_LOG=native-globals
HEADLESS_TIMEOUT_S=90
RENDERED_TIMEOUT_S=90
HAVE_STRACE=0
EXTENSION=""
CALIBRATION=""
FIXTURE_DIR="$RECEIVER_DIR"
source "$HERE/lib/gamescope.sh"
source "$HERE/lib/legs.sh"
trap 'gs_teardown "$OUT/gamescope"' EXIT

gs_start 640 360 "$OUT/gamescope"
failed=0
for method in mobile gl_compatibility; do
	driver=vulkan
	[ "$method" != gl_compatibility ] || driver=opengl3
	dir="$OUT/$method"
	mapfile -t LEG_ENV < <(leg_env "$dir")
	LEG_ENV+=("RS_RECEIVER_SHOT_SEQS=$SEQS")
	RENDERED_EXTRA_ARGS=(--rendering-method "$method" --rendering-driver "$driver")
	run_rendered "$dir" "$RECEIVER_DIR"
	if ! replayed "$(cat "$dir/exit-code.txt")" "$dir/stdout.log"; then
		failed=$((failed + 1))
		echo "$method: FAIL (replay; see $dir/stdout.log)"
	elif ! check check "$dir" "$EXPECTED" "$SEQS"; then
		failed=$((failed + 1))
		echo "$method: FAIL (colours; see $dir/colours.json and $dir/shots)"
	else
		echo "$method: PASS"
	fi
done
legs_quiet_summary
exit "$failed"

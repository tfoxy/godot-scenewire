#!/usr/bin/env bash
# Canvas inputs runner: records fixtures/canvas-inputs headless and judges the recording and the
# hook log (check-canvas-inputs.ts). Nothing is rendered and no leg measures time.
#
#   bash run-canvas-inputs.sh (--calibration record.json | --abi-table table.json) \
#     [--extension FILE] [--binary linux_release.x86_64] [--editor FILE] [--out DIR]
#
# --extension defaults to the capture build's .gdextension and --binary to the pinned 4.5.1 release
# template. --out defaults to artifacts/render-stream/canvas-inputs/<binary's folder>/<UTC>/ and
# must not already hold files. The import and the capture use a private copy of the fixture under
# <out>/projects/, so runs of two engine versions can go side by side. --editor FILE imports with
# that editor binary instead of `mise exec -- godot`, for a --binary of another engine version; the
# capture then starts a copy of --binary inside the fixture copy, without --path (official 4.7.2
# release templates refuse it), and removes the copy afterwards. Exits non-zero on any miss.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/canvas-inputs"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"

# shellcheck source=lib/gamescope.sh
source "$SCRIPT_DIR/lib/gamescope.sh"

EXTENSION="$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension"
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
CALIBRATION=""
ABI_TABLE=""
EDITOR_BIN=""
OUT=""

while [ "$#" -gt 0 ]; do
	case "$1" in
	--extension) EXTENSION="${2:-}" ;;
	--calibration) CALIBRATION="${2:-}" ;;
	--abi-table) ABI_TABLE="${2:-}" ;;
	--binary) BINARY="${2:-}" ;;
	--editor) EDITOR_BIN="${2:-}" ;;
	--out) OUT="${2:-}" ;;
	*)
		echo "run-canvas-inputs: unknown argument: $1" >&2
		exit 2
		;;
	esac
	shift 2 || { echo "run-canvas-inputs: the last argument needs a value" >&2; exit 2; }
done

if { [ -z "$CALIBRATION" ] && [ -z "$ABI_TABLE" ]; } || { [ -n "$CALIBRATION" ] && [ -n "$ABI_TABLE" ]; }; then
	echo "run-canvas-inputs: pass exactly one of --calibration or --abi-table" >&2
	exit 2
fi
for required in "$EXTENSION" "${CALIBRATION:-$ABI_TABLE}" "$BINARY" ${EDITOR_BIN:+"$EDITOR_BIN"}; do
	[ -f "$required" ] || { echo "run-canvas-inputs: not found: $required" >&2; exit 1; }
done
EXTENSION="$(realpath "$EXTENSION")"
BINARY="$(realpath "$BINARY")"
[ -z "$CALIBRATION" ] || CALIBRATION="$(realpath "$CALIBRATION")"
[ -z "$ABI_TABLE" ] || ABI_TABLE="$(realpath "$ABI_TABLE")"
[ -z "$EDITOR_BIN" ] || EDITOR_BIN="$(realpath "$EDITOR_BIN")"

if [ -z "$OUT" ]; then
	# shellcheck source=lib/evidence-out.sh
	source "$SCRIPT_DIR/lib/evidence-out.sh"
	evidence_default_out run-canvas-inputs "canvas-inputs/$(basename "$(dirname "$BINARY")")" || exit 2
fi
if [ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
	echo "run-canvas-inputs: $OUT already holds files; pass a fresh --out" >&2
	exit 1
fi
mkdir -p "$OUT"
OUT="$(realpath "$OUT")"
echo "run-canvas-inputs: evidence directory: $OUT"

HAVE_STRACE=0
HEADLESS_TIMEOUT_S=60
RECORDING_NAME=recording.rs2
PATCH_RECORDING_NAME=recording-patch.rs2
CAPTURE_WITH_PATCH=1
CAPTURE_EXTRA_ARGS=()
CAPTURE_EXTRA_ENV=()
LEGS_LOG="run-canvas-inputs"
# shellcheck source=lib/legs.sh
source "$SCRIPT_DIR/lib/legs.sh"
# record_home and record_without_path, as run-gate4.sh --record-only uses them.
# shellcheck source=lib/gate4-record.sh
source "$SCRIPT_DIR/lib/gate4-record.sh"

cleanup() {
	if [ -n "${CURRENT_CHILD_PID:-}" ] && kill -0 "$CURRENT_CHILD_PID" 2>/dev/null; then
		echo "run-canvas-inputs: stopping owned process $CURRENT_CHILD_PID" >&2
		kill "$CURRENT_CHILD_PID" 2>/dev/null || true
	fi
}
trap cleanup EXIT

PROJECT="$OUT/projects/canvas-inputs"
mkdir -p "$PROJECT"
# The copy starts without what an import wrote into the checkout.
tar -C "$FIXTURE_DIR" --exclude=./.godot --exclude='*.import' --exclude='*.uid' -cf - . | tar -C "$PROJECT" -xf -

LEG_ENV=()
editor=(mise exec -- godot)
if [ -n "$EDITOR_BIN" ]; then
	editor=("$EDITOR_BIN")
	record_home import
	LEG_ENV=("${RECORD_ENV[@]}")
fi
run_headless "$OUT/import" none -- "${editor[@]}" --headless --path "$PROJECT" --import
if [ "$(cat "$OUT/import/exit-code.txt")" != "0" ]; then
	echo "run-canvas-inputs: import failed, see $OUT/import/stdout.log" >&2
	exit 1
fi

ENGINE_COPY=""
if [ -n "$EDITOR_BIN" ]; then
	ENGINE_COPY="$PROJECT/${BINARY##*/}"
	cp --reflink=auto "$BINARY" "$ENGINE_COPY"
	record_without_path
fi
record_home capture
# The fixture loads the extension itself, mid-run: the capture arms late and adopts.
CAPTURE_EXTRA_ENV=(GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_ROOT_SIZE=enforce-min-size "${RECORD_ENV[@]}")
CAPTURE_FIXTURE_DIR="$PROJECT"
run_capture "$OUT/capture" "" none
[ -z "$ENGINE_COPY" ] || rm -f "$ENGINE_COPY"

echo "run-canvas-inputs: checking the recording"
cd "$REPO_ROOT"
legs_run_checker mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/check-canvas-inputs.ts" --out "$OUT"

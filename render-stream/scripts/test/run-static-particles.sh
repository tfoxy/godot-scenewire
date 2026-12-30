#!/usr/bin/env bash
# Capture gate8-pt and test GPU particle playback on both native renderers.
# Build rs-net, capture and rs-core-ext first. Usage: run-static-particles.sh [--out DIR]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
EXPERIMENT_DIR="$REPO_ROOT/render-stream"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"
FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate8-pt"
EXTENSION="$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension"
CALIBRATION="$EXPERIMENT_DIR/calibration/godot-4.5.1-stable-linux-release.json"
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
LEGS_LOG=static-particles
HEADLESS_TIMEOUT_S=90
RENDERED_TIMEOUT_S=90
HAVE_STRACE=0
OUT="$REPO_ROOT/artifacts/render-stream/static-particles/$(date -u +%Y%m%dT%H%M%SZ)"
if [[ $# == 2 && $1 == --out ]]; then
	OUT="$(realpath -m "$2")"
elif [[ $# != 0 ]]; then
	echo "usage: $0 [--out DIR]" >&2
	exit 2
fi
for file in "$BINARY" "$EXTENSION" "$CALIBRATION" "$RECEIVER_DIR/ext/build/librs_core_ext.so"; do
	if [[ ! -f "$file" ]]; then
		echo "Missing $file. Install the host template and build rs-net, capture and rs-core-ext first." >&2
		exit 2
	fi
done
mkdir -p "$OUT"
if [[ -n "$(ls -A "$OUT")" ]]; then
	echo "Expected empty output directory: $OUT" >&2
	exit 2
fi
echo "Evidence: $OUT"
source "$SCRIPT_DIR/lib/gamescope.sh"
source "$SCRIPT_DIR/lib/legs.sh"
receiver_prepare "$RECEIVER_DIR" "$OUT"
receiver_import "$OUT/receiver-import.log"
run_headless "$OUT/fixture-import" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --import
[[ "$(<"$OUT/fixture-import/exit-code.txt")" == 0 ]]

trap 'gs_teardown "$OUT/gamescope"' EXIT
gs_start 640 360 "$OUT/gamescope"
capture="$OUT/capture"
mkdir -p "$capture/evidence" "$capture/store"
LEG_ENV=(
	RS_FIXTURE_VARIABLE_FPS=1
	GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm GRC_ADOPT=arm
	GRC_STREAM_VERSION=24 GRC_EVIDENCE_DIR="$capture/evidence" GRC_RESOURCE_STORE_DIR="$capture/store"
	GRC_STREAM_OUT="$capture/$RECORDING_NAME" GRC_STREAM_PATCH_OUT="$capture/$PATCH_RECORDING_NAME"
)
RENDERED_EXTRA_ARGS=(--max-fps 60)
run_rendered "$capture" "$FIXTURE_DIR"
if [[ "$(<"$capture/exit-code.txt")" != 0 || ! -s "$capture/$PATCH_RECORDING_NAME" ]] ||
	rg -q '^(SCRIPT )?ERROR:' "$capture/stdout.log"; then
	echo "Capture failed: $capture/stdout.log" >&2
	exit 1
fi

failed=0
for method in mobile gl_compatibility; do
	driver=vulkan
	[[ "$method" != gl_compatibility ]] || driver=opengl3
	dir="$OUT/$method"
	mkdir -p "$dir/cache" "$dir/shots"
	LEG_ENV=(
		RS_RECEIVER_RECORDING="$capture/$PATCH_RECORDING_NAME" RS_RECEIVER_STORE_DIR="$capture/store"
		RS_RECEIVER_OUT="$dir/applied.json" RS_RECEIVER_CACHE_DIR="$dir/cache"
	)
	RENDERED_EXTRA_ARGS=(--rendering-method "$method" --rendering-driver "$driver"
		--max-fps 60 --script res://tests/static_particles_selftest.gd)
	run_rendered "$dir" "$RECEIVER_DIR"
	if [[ "$(<"$dir/exit-code.txt")" != 0 ]] || rg -q '^(SCRIPT )?ERROR:' "$dir/stdout.log" ||
		! rg -Fq "[static-particles] passed $method" "$dir/stdout.log"; then
		echo "$method: FAIL (see $dir/stdout.log)" >&2
		failed=1
	else
		echo "$method: PASS"
	fi
done
legs_quiet_summary
passed=false
if [[ "$failed" == 0 ]]; then passed=true; fi
printf '{"gate":"static-particles","gate_passed":%s}\n' "$passed" >"$OUT/result.json"
exit "$failed"

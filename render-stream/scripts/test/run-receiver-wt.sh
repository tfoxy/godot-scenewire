#!/usr/bin/env bash
# The native receiver over WebTransport: the adapter's and the receiver's own self-tests, then two
# headless receivers, one over WebSocket and one over WebTransport, against capture/build/rs_live_host
# with a textured scene, and a headless Godot that plays the host's synthetic audio track, once over
# each of the two (receiver-wt.ts and receiver-audio.ts name every check). Linux only; needs cc.
#
# Usage, from the repo root:
#   render-stream/scripts/build-capture.sh
#   render-stream/scripts/build-rs-core-ext.sh
#   render-stream/scripts/test/run-receiver-wt.sh [--out DIR]
# Evidence goes to DIR, which must be absent or empty, or to a fresh
# artifacts/render-stream/receiver-wt/<UTC>. Nothing that was there before the run is removed.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RENDER_STREAM_DIR="$(cd "${HERE}/../.." && pwd)"
CAPTURE_DIR="${RENDER_STREAM_DIR}/capture"
RECEIVER_DIR="${RENDER_STREAM_DIR}/receiver"

# Measurement isolation: the quiet lock SHARED, so this pauses while a timing leg runs.
if [ -z "${RS_QUIET_BUILD_WRAPPED:-}" ]; then
	RS_QUIET_BUILD_WRAPPED=1 exec bash "${HERE}/../lib/quiet.sh" shared \
		--label "$(basename "${BASH_SOURCE[0]}")" -- bash "${BASH_SOURCE[0]}" "$@"
fi

for need in "${CAPTURE_DIR}/build/rs_live_host" "${RECEIVER_DIR}/ext/build/librs_core_ext.so"; do
	if [ ! -e "${need}" ]; then
		echo "run-receiver-wt: ${need} does not exist; run scripts/build-capture.sh and scripts/build-rs-core-ext.sh first" >&2
		exit 1
	fi
done
# The host's `wt` carrier (a no-op when fresh).
bash "${HERE}/../build-rs-net.sh" --no-test

GODOT="$(mise which godot)"
if [ ! -d "${RECEIVER_DIR}/.godot" ]; then
	echo "run-receiver-wt: importing ${RECEIVER_DIR} (first run)"
	"${GODOT}" --headless --path "${RECEIVER_DIR}" --import
fi

for selftest in wt_ext_selftest wt_transport_selftest audio_track_selftest; do
	echo "run-receiver-wt: ${selftest}.gd"
	timeout 120 "${GODOT}" --headless --path "${RECEIVER_DIR}" --script "res://tests/${selftest}.gd"
done

mise exec -- pnpm exec tsx --conditions=development "${HERE}/receiver-wt.ts" --godot "${GODOT}" "$@"

#!/usr/bin/env bash
# rs_ws interop tests: the WebSocket transport, its HTTP GET
# resource serving and its bearer-token authorization. Both the Node self-test and the two Godot self-tests drive the
# same capture/test/rs_ws_echo.cpp binary built by build-capture.sh: a plain
# instance for G1c1/G2c1, plus a second instance started here with
# --token=<fixed test value> for G2e.
#
# Usage, from the repo root:
#   render-stream/scripts/build-capture.sh
#   render-stream/scripts/test/run-rs-ws-interop.sh
#
# Equivalent to running each piece by hand:
#   mise exec -- pnpm exec tsx --conditions=development \
#     render-stream/scripts/test/self-test-rs-ws.ts
#     # (spawns and kills its own plain and auth-enabled rs_ws_echo; covers WS, HTTP GET and G2e;
#     # and its own capture/build/rs_live_host instances for G7n's /6 + /7, hello token, Origin
#     # and CORS checks and their sabotages -- test/rs-ws-g7n.ts)
#
#   render-stream/capture/build/rs_ws_echo --port=0
#   render-stream/capture/build/rs_ws_echo --port=0 --token=<value>
#     # note each printed "RS_WS_ECHO_PORT <port>" line
#   The runner imports the receiver with its pinned editor.
#   RS_WS_ECHO_PORT=<port> RS_WS_ECHO_AUTH_PORT=<auth port> RS_WS_ECHO_AUTH_TOKEN=<value> \
#     "$RECEIVER_EDITOR" --headless \
#     --path render-stream/receiver --script res://tests/ws_selftest.gd
#   RS_WS_ECHO_PORT=<port> RS_WS_ECHO_AUTH_PORT=<auth port> RS_WS_ECHO_AUTH_TOKEN=<value> \
#     "$RECEIVER_EDITOR" --headless \
#     --path render-stream/receiver --script res://tests/http_selftest.gd
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RENDER_STREAM_DIR="$(cd "${HERE}/../.." && pwd)"
CAPTURE_DIR="${RENDER_STREAM_DIR}/capture"
RECEIVER_DIR="${RENDER_STREAM_DIR}/receiver"
ECHO_BINARY="${CAPTURE_DIR}/build/rs_ws_echo"

if [ ! -x "${ECHO_BINARY}" ]; then
	echo "run-rs-ws-interop: ${ECHO_BINARY} does not exist; run scripts/build-capture.sh first" >&2
	exit 1
fi

AUTH_TOKEN="rs-ws-interop-g2e-fixed-test-token"

echo "run-rs-ws-interop: Node interop (self-test-rs-ws.ts)"
mise exec -- pnpm exec tsx --conditions=development "${HERE}/self-test-rs-ws.ts" "${ECHO_BINARY}"

source "$HERE/../lib/receiver-engine.sh"
receiver_prepare "$RECEIVER_DIR"
receiver_import

echo "run-rs-ws-interop: starting rs_ws_echo (plain and auth-enabled)"
ECHO_LOG="$(mktemp)"
AUTH_ECHO_LOG="$(mktemp)"
"${ECHO_BINARY}" --port=0 --max-clients=4 >"${ECHO_LOG}" 2>&1 &
ECHO_PID=$!
"${ECHO_BINARY}" --port=0 --max-clients=4 "--token=${AUTH_TOKEN}" >"${AUTH_ECHO_LOG}" 2>&1 &
AUTH_ECHO_PID=$!
trap 'kill "${ECHO_PID}" "${AUTH_ECHO_PID}" >/dev/null 2>&1 || true; wait "${ECHO_PID}" "${AUTH_ECHO_PID}" 2>/dev/null || true; rm -f "${ECHO_LOG}" "${AUTH_ECHO_LOG}"' EXIT

wait_for_port() {
	local log="$1" port=""
	for _ in $(seq 1 50); do
		if port="$(grep -m1 '^RS_WS_ECHO_PORT ' "${log}" 2>/dev/null | awk '{print $2}')" && [ -n "${port}" ]; then
			echo "${port}"
			return 0
		fi
		sleep 0.1
	done
	return 1
}

PORT="$(wait_for_port "${ECHO_LOG}")" || {
	echo "run-rs-ws-interop: rs_ws_echo never printed its port; see ${ECHO_LOG}" >&2
	cat "${ECHO_LOG}" >&2
	exit 1
}
echo "run-rs-ws-interop: rs_ws_echo listening on 127.0.0.1:${PORT}"
AUTH_PORT="$(wait_for_port "${AUTH_ECHO_LOG}")" || {
	echo "run-rs-ws-interop: the auth-enabled rs_ws_echo never printed its port; see ${AUTH_ECHO_LOG}" >&2
	cat "${AUTH_ECHO_LOG}" >&2
	exit 1
}
echo "run-rs-ws-interop: auth-enabled rs_ws_echo listening on 127.0.0.1:${AUTH_PORT}"

echo "run-rs-ws-interop: Godot interop (ws_selftest.gd)"
RS_WS_ECHO_PORT="${PORT}" RS_WS_ECHO_AUTH_PORT="${AUTH_PORT}" RS_WS_ECHO_AUTH_TOKEN="${AUTH_TOKEN}" \
	"$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script res://tests/ws_selftest.gd

echo "run-rs-ws-interop: Godot interop (http_selftest.gd)"
RS_WS_ECHO_PORT="${PORT}" RS_WS_ECHO_AUTH_PORT="${AUTH_PORT}" RS_WS_ECHO_AUTH_TOKEN="${AUTH_TOKEN}" \
	"$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script res://tests/http_selftest.gd

echo "run-rs-ws-interop: parallel HTTP fetcher (fetcher_parallel_selftest.gd)"
"$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script res://tests/fetcher_parallel_selftest.gd

echo "run-rs-ws-interop: all interop tests passed"

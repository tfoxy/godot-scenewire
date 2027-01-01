#!/usr/bin/env bash
# Replay the rigid 3D version 2 vectors, with payloads served over loopback HTTP, on a private
# 640x360 display, drawn by the software renderer. Leg version-3 plays them as version 3. The startup legs run headless. In the failure legs the receiver exits 3.
# The timer legs end by RS_RECEIVER_QUIT_AFTER_S, end-fetch by an end record.
# Usage: run-materials-replay.sh /absolute/<new-run> [leg ...]
# Inside the repo the run must be below artifacts/, which is ignored.
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
root="$(cd -- "$script_dir/../../../.." && pwd -P)"
out="${1:-}"
allowed_out() {
	[[ "$1" == "$root"/artifacts/* || ( "$1" == /* && "$1" != "$root" && "$1" != "$root"/* ) ]]
}
if ! allowed_out "$out" || [[ -e "$out" ]]; then
	echo "usage: $0 $root/artifacts/<new-run> [leg ...]" >&2
	exit 2
fi
shift
failures=(missing wrong-bytes wrong-length bad-index texture-size timeout disconnect second-picture)
# small-cache and one-byte-cache are the replay stream with both cache budgets below one picture.
legs=(replay retire late yaw quit-after small-cache one-byte-cache hold mixed "${failures[@]}" grant-quads-for-materials grant-materials-for-quads
	window timer-fetch-mesh timer-fetch-texture timer-fetch-never timer-draw-resume timer-draw-never timer-lost timer-lost-timeout end-fetch
	version-3 startup-value-1 startup-value-4 startup-value-empty startup-both-forms startup-wt)
subset=false
if [[ $# -gt 0 ]]; then
	subset=true
	for requested in "$@"; do
		if [[ " ${legs[*]} " != *" $requested "* ]]; then
			echo "unknown replay leg: $requested" >&2
			exit 2
		fi
	done
	legs=("$@")
fi
mkdir -p -- "$out"
out="$(realpath -- "$out")"
if ! allowed_out "$out"; then
	echo "a run inside the repo must resolve below $root/artifacts" >&2
	exit 2
fi

source "$root/render-stream/scripts/lib/gamescope.sh"
receiver_prepare "$root/render-stream/receiver"
receiver_import
source "$root/render-stream/scripts/lib/quiet.sh"
# The GPU is left alone, and the pictures are those of the hosted runs.
export LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe __GLX_VENDOR_LIBRARY_NAME=mesa
display_started=false
godot_pid=""
peer_pid=""
cleanup() {
	# The terminal or pipe that took the output may be gone: a failed write must not end cleanup.
	trap '' HUP PIPE
	if [[ -n "$peer_pid" ]]; then
		kill "$peer_pid" 2>/dev/null || true
		wait "$peer_pid" 2>/dev/null || true
	fi
	if [[ -n "$godot_pid" ]]; then
		kill "$godot_pid" 2>/dev/null || true
		wait "$godot_pid" 2>/dev/null || true
	fi
	if "$display_started"; then
		gs_teardown "$out/gamescope" || true
	fi
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

ensure_display() {
	if "$display_started"; then
		return
	fi
	display_started=true
	gs_start 640 360 "$out/gamescope"
}

# Wait for the owned process to exit without polling.
wait_receiver_exit() {
	python3 -B - "$1" <<'PYWAIT'
import os
import select
import sys

try:
    pidfd = os.pidfd_open(int(sys.argv[1]))
except ProcessLookupError:
    sys.exit(0)
with os.fdopen(pidfd, "rb") as proc:
    if not select.select([proc], [], [], 10)[0]:
        sys.exit("receiver did not exit")
PYWAIT
}

run_leg() {
	local leg="$1" dir="$out/$1" port connected receiver_status=0 peer_status=0
	local control="" option="--rigid3d=2" expected_status=0 budget=""
	case "$leg" in
		mixed) control=mixed-wait ;;
		small-cache) budget=16384 ;;
		one-byte-cache) budget=1 ;;
		grant-quads-for-materials) expected_status=3 ;;
		grant-materials-for-quads) option="--rigid3d"; expected_status=3 ;;
		timer-draw-resume) control=draw-resume ;;
		timer-draw-never) control=end-before-draw; expected_status=3 ;;
		window|timer-fetch-never|timer-lost|timer-lost-timeout|end-fetch) expected_status=3 ;;
	esac
	if [[ " ${failures[*]} " == *" $leg "* ]]; then
		expected_status=3
	fi
	ensure_display
	mkdir -- "$dir"
	# The receiver and the peer read the same bearer token; no log or report holds it.
	(umask 077 && python3 -B -c 'import secrets; print(secrets.token_hex(32))' >"$dir/token")
	quiet_acquire shared "run-materials-replay:$leg"
	coproc MATERIALS_PEER {
		exec python3 -B "$script_dir/replay-materials-peer.py" serve "$leg" "$dir" 2>"$dir/peer.log"
	}
	peer_pid="$MATERIALS_PEER_PID"
	read -r -t 10 -u "${MATERIALS_PEER[0]}" port
	GS_GODOT_ENV=(
		"XDG_CONFIG_HOME=$dir/config" "XDG_DATA_HOME=$dir/data" "XDG_CACHE_HOME=$dir/cache"
		"RS_RECEIVER_MODE=live" "RS_RECEIVER_URL=ws://127.0.0.1:$port/replay"
		"RS_RECEIVER_OUT=$dir/applied.json"
		"RS_RECEIVER_RIGID3D_OBSERVATIONS=$dir" "RS_RECEIVER_RIGID3D_REPLAY=$control"
		"RS_RECEIVER_TOKEN_FILE=$dir/token" "RS_RECEIVER_CACHE_DIR=$dir/resource-cache"
	)
	if [[ -n "$budget" ]]; then
		# The peer's CACHE_LEGS.
		GS_GODOT_ENV+=("RS_RECEIVER_MEMORY_BUDGET_BYTES=$budget" "RS_RECEIVER_CACHE_BUDGET_BYTES=$budget")
	fi
	if [[ "$leg" == timeout ]]; then
		# The peer's TIMEOUT_LEG_MS.
		GS_GODOT_ENV+=("RS_RECEIVER_FETCH_TIMEOUT_MS=1500")
	elif [[ "$leg" == timer-* ]]; then
		# The peer's TIMER_FETCH_MS: past the 3 s quit timer, before the timer's own limit.
		GS_GODOT_ENV+=("RS_RECEIVER_QUIT_AFTER_S=3" "RS_RECEIVER_FETCH_TIMEOUT_MS=8000")
	elif [[ "$leg" == hold || "$leg" == mixed || "$leg" == end-fetch || " ${failures[*]} " == *" $leg "* ]]; then
		# The peer holds a response while the receiver draws; the fetch must outlast that.
		GS_GODOT_ENV+=("RS_RECEIVER_FETCH_TIMEOUT_MS=60000")
	fi
	if [[ "$leg" == timer-lost-timeout ]]; then
		# The peer's v1.TIMER_CONNECT_TIMEOUT_US: past the quit timer.
		GS_GODOT_ENV+=("RS_RECEIVER_CONNECT_TIMEOUT=6000")
	fi
	if [[ "$leg" == timer-lost || "$leg" == timer-lost-timeout || "$leg" == end-fetch ]]; then
		# end-fetch: nothing reconnects past the end record.
		GS_GODOT_ENV+=("RS_RECEIVER_RECONNECT_ON_LOSS=1")
	fi
	local observer=() program="$RECEIVER_BINARY"
	if [[ "$leg" == quit-after ]]; then
		# A normal ending with a picture up; quit_frames.gd saves the frames around the quit request.
		GS_GODOT_ENV+=("RS_RECEIVER_QUIT_AFTER_S=3")
		program="$RECEIVER_EDITOR"
		observer=(--script res://tests/rigid3d/quit_frames.gd)
	fi
	gs_launch_godot "$GS_DISPLAY" "$program" "$RECEIVER_DIR" "$dir/godot.log" \
		--audio-driver Dummy --resolution 640x360 --max-fps 60 "${observer[@]}" -- "$option"
	godot_pid="$GS_LAST_GODOT_PID"
	read -r -t 60 -u "${MATERIALS_PEER[0]}" connected
	[[ "$connected" == connected ]]
	gs_verify_display_ownership "$GS_DISPLAY" "$GS_PID" "$GS_SID" "$godot_pid" "$dir/display-ownership.json"
	printf 'go\n' >&"${MATERIALS_PEER[1]}"

	wait "$peer_pid" || peer_status=$?
	peer_pid=""
	wait_receiver_exit "$godot_pid"
	wait "$godot_pid" || receiver_status=$?
	godot_pid=""
	quiet_release
	printf '%d\n' "$receiver_status" >"$dir/exit-code.txt"
	if [[ "$peer_status" != 0 ]]; then
		tail -20 "$dir/peer.log" >&2
		return 1
	fi
	# The history is judged whatever the exit code says: a wrong verdict shows in both.
	local check_status=0
	python3 -B "$script_dir/replay-materials-peer.py" check "$leg" "$dir" >"$dir/check.log" || check_status=$?
	paste -s -d ';' "$dir/check.log"
	if [[ "$receiver_status" != "$expected_status" ]]; then
		echo "$leg: receiver exit $receiver_status, expected $expected_status; see $dir/godot.log" >&2
		return 1
	fi
	return "$check_status"
}

# A receiver option that names no version, or a WebTransport setting with version 2, must end the
# receiver before it connects anywhere.
run_startup_leg() {
	local leg="$1" dir="$out/$1" url receiver_status=0
	local options=() listener_case=loopback-v4 wt_url="" wt_hash=""
	case "$leg" in
		startup-value-1) options=(--rigid3d=1) ;;
		startup-value-4) options=(--rigid3d=4) ;;
		startup-value-empty) options=(--rigid3d=) ;;
		startup-both-forms) options=(--rigid3d --rigid3d=2) ;;
		startup-wt) options=(--rigid3d=2) listener_case=wt ;;
	esac
	mkdir -- "$dir"
	quiet_acquire shared "run-materials-replay:$leg"
	coproc DESTINATION_PEER {
		exec python3 -B "$script_dir/replay-destination-peer.py" listen "$listener_case" "$dir" 2>"$dir/peer.log"
	}
	peer_pid="$DESTINATION_PEER_PID"
	IFS= read -r -t 10 -u "${DESTINATION_PEER[0]}" url
	if [[ "$leg" == startup-wt ]]; then
		wt_url="https://${url#ws://}" wt_hash="$(printf 'ab%.0s' {1..32})" url=""
	fi
	receiver_guard "$RECEIVER_DIR" "$RECEIVER_BINARY" --headless
	receiver_evidence "$dir" "$RECEIVER_BINARY" "$RECEIVER_LAUNCH_HASH"
	env -C "$RECEIVER_DIR" -u DISPLAY -u WAYLAND_DISPLAY \
		XDG_CONFIG_HOME="$dir/config" XDG_DATA_HOME="$dir/data" XDG_CACHE_HOME="$dir/cache" \
		RS_RECEIVER_MODE=live RS_RECEIVER_URL="$url" \
		RS_RECEIVER_WT_URL="$wt_url" RS_RECEIVER_WT_CERT_SHA256="$wt_hash" \
		RS_RECEIVER_OUT="$dir/applied.json" RS_RECEIVER_RIGID3D_OBSERVATIONS="$dir" \
		RS_RECEIVER_RIGID3D_REPLAY= RS_RECEIVER_CONNECT_TIMEOUT=5000 \
		timeout --kill-after=2s 15s "$RECEIVER_BINARY" --headless --audio-driver Dummy \
		-- "${options[@]}" >"$dir/godot.log" 2>&1 &
	godot_pid=$!
	wait "$godot_pid" || receiver_status=$?
	godot_pid=""
	printf '%d\n' "$receiver_status" >"$dir/exit-code.txt"
	printf 'done\n' >&"${DESTINATION_PEER[1]}"
	wait "$peer_pid"
	peer_pid=""
	quiet_release
	if [[ "$leg" == startup-wt ]]; then
		python3 -B "$script_dir/replay-destination-peer.py" check wt "$dir" --profile rigid3d
		return
	fi
	python3 -B - "$leg" "$dir" <<'PYCHECK'
import json
import sys
from pathlib import Path

leg, directory = sys.argv[1], Path(sys.argv[2])
status = int((directory / "exit-code.txt").read_text())
connections = json.loads((directory / "listener.json").read_text())["connections"]
errors = [line for line in (directory / "godot.log").read_text().splitlines()
          if line.startswith("[receiver] error:")]
wanted = "[receiver] error: rigid3d takes --rigid3d (version 1), --rigid3d=2 or --rigid3d=3, got "
if status != 2 or connections or len(errors) != 1 or not errors[0].startswith(wanted):
    sys.exit(f"{leg}: exit {status}, {len(connections)} TCP connections, error lines {errors}; "
             "expected exit 2, no connection and the one option refusal")
print(f"{leg}: refused at startup, exit 2, no connection")
PYCHECK
}

# Version 3 through rigid3d-native.ts, which starts one receiver per case and judges the pictures.
run_version_3_leg() {
	local dir="$out/version-3"
	ensure_display
	mkdir -- "$dir"
	quiet_acquire shared run-materials-replay:version-3
	receiver_render_args "$RECEIVER_EDITOR" "$RECEIVER_DIR" --audio-driver Dummy --resolution 640x360 --max-fps 60 \
		--script res://tests/rigid3d/quit_frames.gd -- --rigid3d=3
	receiver_guard "$RECEIVER_DIR" "${RENDER_ARGV[@]}"
	(cd "$root" && env -u WAYLAND_DISPLAY XDG_SESSION_TYPE=x11 DISPLAY="$GS_DISPLAY" \
		node --import tsx --conditions=development render-stream/scripts/rigid3d-native.ts "$dir" "${RENDER_ARGV[@]}") \
		>"$dir/check.log" 2>&1 || { tail -30 "$dir/check.log" >&2; return 1; }
	quiet_release
	if grep -H "SCRIPT ERROR" "$dir"/*/godot.log >&2; then return 1; fi
	echo "version-3: $(grep -c '^ok' "$dir/check.log") pictures"
}

for leg in "${legs[@]}"; do
	case "$leg" in
		version-3) run_version_3_leg ;;
		startup-*) run_startup_leg "$leg" ;;
		*) run_leg "$leg" ;;
	esac
done

# The renderer as each engine named it.
if grep -rh --include=godot.log "^OpenGL API" "$out" | grep -v llvmpipe >&2; then
	echo "a leg was not drawn by the software renderer" >&2
	exit 1
fi

if "$subset"; then
	echo "${#legs[@]} selected legs passed. Evidence: $out"
	exit 0
fi

# Across legs, the same state is the same picture, whatever came before it.
for leg in retire hold mixed; do
	for seq in 1 2; do
		cmp "$out/replay/draw-1-$seq.png" "$out/$leg/draw-1-$seq.png"
	done
done
cmp "$out/replay/draw-1-3.png" "$out/late/draw-1-1.png"
for leg in small-cache one-byte-cache; do
	for seq in 1 2 3 4 5; do
		cmp "$out/replay/draw-1-$seq.png" "$out/$leg/draw-1-$seq.png"
	done
done
# What a timer or end-fetch leg drew is what the replay drew.
for leg in timer-fetch-mesh timer-fetch-texture timer-fetch-never timer-draw-resume timer-draw-never timer-lost timer-lost-timeout end-fetch; do
	cmp "$out/replay/draw-1-1.png" "$out/$leg/draw-1-1.png"
done
for leg in timer-fetch-texture timer-draw-resume; do
	cmp "$out/replay/draw-1-2.png" "$out/$leg/draw-1-2.png"
done
for leg in "${failures[@]}"; do
	cmp "$out/replay/draw-1-1.png" "$out/$leg/draw-1-1.png"
done
if cmp -s "$out/replay/draw-1-2.png" "$out/yaw/draw-1-1.png"; then
	echo "the yaw pose reproduced the picture without it" >&2
	exit 1
fi
echo "${#legs[@]} replay and startup legs passed. Evidence: $out"

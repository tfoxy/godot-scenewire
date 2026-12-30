#!/usr/bin/env bash
# Replay native rigid 3D wire fixtures and transport controls on a private 640x360 display.
# Usage: run-rigid3d-replay.sh /absolute/<new-run> [leg ...]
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
legs=(submit-partial-timeout
	normal reverse no-depth yaw reset quit-after item-meta overrun malformed apply-failure draw-failure png-short-write-failure
	send-failure observer-failure disconnect prediction-recovery recovery-malformed
	disconnect-before-draw lost-end-empty ready-short-write-failure invalidate-short-write-failure hello-failure early-grant hello-refused
	submit-drain submit-disconnect submit-timeout submit-quit submit-overrun submit-cross-deadline
	submit-peer-close submit-partial-peer-close submit-peer-close-policy
	submit-end-same-poll submit-end-before-drain end-before-draw end-with-picture submit-end-disconnect submit-end-timeout submit-end-quit
	end-peer-close submit-end-peer-close end-fetch-close
	timer-fetch-late timer-fetch-never timer-draw-never timer-draw-resume timer-submit-drain timer-stream-fetch timer-stream
	timer-backlog-drain timer-backlog-stuck timer-lost-refused timer-lost-accept timer-lost-undrawn timer-lost-idle
	timer-lost-replaced timer-stuck-close
	destination-validator fetch-end-allowance
	startup-userinfo startup-userinfo-rigid3d startup-query startup-query-rigid3d
	startup-port-zero startup-port-zero-rigid3d startup-port-range startup-port-range-rigid3d
	startup-port-sign startup-port-sign-rigid3d
	startup-loopback-v4 startup-loopback-v6 startup-loopback-whitespace startup-loopback-v4-lan-rigid3d
	startup-lan startup-lan-rigid3d startup-lan-allowed startup-lan-allowed-rigid3d
	startup-wt-rigid3d startup-wt-with-url-rigid3d startup-wt-cert-with-url-rigid3d)
subset=false
if [[ $# -gt 0 ]]; then
	subset=true
	for requested in "$@"; do
		if [[ " ${legs[*]} " != *" $requested "* && "$requested" != startup-userinfo-rigid3d-rendered ]]; then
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
	local filler_wire_bytes="${2:-}"
	retry_wire_bytes=""
	local control=""
	case "$leg" in
		reverse|no-depth|*-failure|disconnect-before-draw|end-before-draw|end-with-picture|end-peer-close|submit-*) control="$leg" ;;
		timer-draw-never) control=end-before-draw ;;
		timer-draw-resume) control=draw-resume ;;
		timer-submit-drain) control=submit-timeout ;;
		timer-backlog-*) control=received-backlog ;;
		timer-stuck-close) control=idle-backlog ;;
		lost-end-empty|timer-lost-undrawn|timer-lost-idle|timer-lost-replaced) control=disconnect-before-draw ;;
	esac
	ensure_display
	mkdir -- "$dir"
	quiet_acquire shared "run-rigid3d-replay:$leg"
	coproc RIGID3D_PEER {
		exec python3 -B "$script_dir/replay-rigid3d-peer.py" serve "$leg" "$dir" 2>"$dir/peer.log"
	}
	peer_pid="$RIGID3D_PEER_PID"
	read -r -t 10 -u "${RIGID3D_PEER[0]}" port
	GS_GODOT_ENV=(
		"XDG_CONFIG_HOME=$dir/config" "XDG_DATA_HOME=$dir/data" "XDG_CACHE_HOME=$dir/cache"
		"RS_RECEIVER_MODE=live" "RS_RECEIVER_URL=ws://127.0.0.1:$port/replay"
		"RS_RECEIVER_OUT=$dir/applied.json"
		"RS_RECEIVER_RIGID3D_OBSERVATIONS=$dir" "RS_RECEIVER_RIGID3D_REPLAY=$control"
	)
	if [[ -n "$filler_wire_bytes" ]]; then
		GS_GODOT_ENV+=("RS_RECEIVER_RIGID3D_FILLER_WIRE_BYTES=$filler_wire_bytes")
	fi
	case "$leg" in
		# The end-* losses run with loss reconnect on: it must not start past an end record.
		hello-refused|reset|disconnect-before-draw|lost-end-empty|submit-peer-close-policy|end-peer-close|submit-end-disconnect|submit-end-peer-close|end-fetch-close|timer-lost-*)
			GS_GODOT_ENV+=("RS_RECEIVER_RECONNECT_ON_LOSS=1") ;;
	esac
	if [[ "$leg" == end-fetch-close || "$leg" == timer-fetch-* || "$leg" == timer-stream-fetch
		|| "$leg" == timer-backlog-* || "$leg" == timer-lost-replaced ]]; then
		GS_GODOT_ENV+=("RS_RECEIVER_CACHE_DIR=$dir/resources")
	fi
	local observer=() program="$RECEIVER_BINARY"
	if [[ "$leg" == quit-after ]]; then
		# A normal ending with a picture up; quit_frames.gd saves the frames around the quit request.
		GS_GODOT_ENV+=("RS_RECEIVER_QUIT_AFTER_S=3")
		program="$RECEIVER_EDITOR"
		observer=(--script res://tests/rigid3d/quit_frames.gd)
	elif [[ "$leg" == submit-quit || "$leg" == submit-end-quit ]]; then
		# The timer is over with the submitted ACK queued; the session waits to its send deadline.
		GS_GODOT_ENV+=("RS_RECEIVER_QUIT_AFTER_S=3")
	elif [[ "$leg" == timer-* ]]; then
		# The timer is over with something unsettled.
		GS_GODOT_ENV+=("RS_RECEIVER_QUIT_AFTER_S=3")
		if [[ "$leg" == timer-fetch-never ]]; then
			# The peer's TIMER_FETCH_TIMEOUT_US.
			GS_GODOT_ENV+=("RS_RECEIVER_FETCH_TIMEOUT_MS=2000")
		elif [[ "$leg" == timer-stuck-close ]]; then
			# The peer's TIMER_STUCK_FETCH_TIMEOUT_US: the absolute limit is this plus 10 s.
			GS_GODOT_ENV+=("RS_RECEIVER_FETCH_TIMEOUT_MS=1000")
		elif [[ "$leg" == timer-lost-refused ]]; then
			# The peer's TIMER_CONNECT_TIMEOUT_US.
			GS_GODOT_ENV+=("RS_RECEIVER_CONNECT_TIMEOUT=6000")
		fi
	fi
	gs_launch_godot "$GS_DISPLAY" "$program" "$RECEIVER_DIR" "$dir/godot.log" \
		--audio-driver Dummy --resolution 640x360 --max-fps 60 "${observer[@]}" -- --rigid3d
	godot_pid="$GS_LAST_GODOT_PID"
	read -r -t 60 -u "${RIGID3D_PEER[0]}" connected
	[[ "$connected" == connected ]]
	gs_verify_display_ownership "$GS_DISPLAY" "$GS_PID" "$GS_SID" "$godot_pid" "$dir/display-ownership.json"
	case "$leg" in
		submit-*) printf 'go %s\n' "$godot_pid" >&"${RIGID3D_PEER[1]}" ;;
		*) printf 'go\n' >&"${RIGID3D_PEER[1]}" ;;
	esac

	wait "$peer_pid" || peer_status=$?
	peer_pid=""
	wait_receiver_exit "$godot_pid"
	wait "$godot_pid" || receiver_status=$?
	godot_pid=""
	quiet_release
	printf '%d\n' "$receiver_status" >"$dir/exit-code.txt"
	if [[ "$peer_status" != 0 ]]; then
		tail -20 "$dir/peer.log" >&2
		if [[ -n "$filler_wire_bytes" && -f "$dir/retry-fill-wire-bytes.txt" ]]; then
			read -r retry_wire_bytes <"$dir/retry-fill-wire-bytes.txt"
			[[ "$retry_wire_bytes" =~ ^[0-9]+$ && "$retry_wire_bytes" -ge 134 && "$retry_wire_bytes" -le 8388608 ]]
			return 0
		fi
		return 1
	fi
	local expected=3 check_status=0
	case "$leg" in
		normal|reverse|no-depth|yaw|reset|quit-after|prediction-recovery|disconnect-before-draw|submit-drain|submit-cross-deadline|submit-end-same-poll|submit-end-before-drain|end-before-draw|end-with-picture|end-peer-close|timer-fetch-late|timer-draw-resume|timer-submit-drain|timer-stream-fetch|timer-stream|timer-backlog-drain|timer-lost-accept|timer-lost-replaced) expected=0 ;;
	esac
	# The history is judged whatever the exit code says: a wrong verdict shows in both.
	python3 -B "$script_dir/replay-rigid3d-peer.py" check "$leg" "$dir" || check_status=$?
	if [[ "$receiver_status" != "$expected" ]]; then
		echo "$leg: receiver exited $receiver_status, expected $expected" >&2
		return 1
	fi
	return "$check_status"
}

run_partial_leg() {
	local leg="$1" filler_wire_bytes attempt probe stall_bytes
	if ! probe="$(python3 -B "$root/render-stream/scripts/lib/rigid3d-stall-probe.py")"; then
		echo "$leg: inconclusive: no first filler size from the socket stall probe" >&2
		return 1
	fi
	read -r stall_bytes filler_wire_bytes <<<"$probe"
	# Beside the leg's directory, which each attempt creates anew.
	echo "$leg: socket stall at $stall_bytes bytes, first filler $filler_wire_bytes wire bytes" |
		tee "$out/$leg-stall-probe.txt" >&2
	# Steps of three frames follow a stall that rose after the probe; a later attempt sizes and hits it.
	for ((attempt = 1; attempt <= 14; attempt++)); do
		run_leg "$leg" "$filler_wire_bytes"
		if [[ -z "$retry_wire_bytes" ]]; then
			return
		fi
		mkdir -p -- "$out/attempts"
		mv -- "$out/$leg" "$out/attempts/$leg-$attempt"
		echo "$leg: inconclusive at $filler_wire_bytes filler wire bytes; measured retry $retry_wire_bytes" >&2
		filler_wire_bytes="$retry_wire_bytes"
	done
	echo "$leg: inconclusive after $((attempt - 1)) partial-frame attempts" >&2
	return 1
}

run_script_leg() { # <leg> <script in this folder> <the start of its summary line>
	local dir="$out/$1"
	mkdir -- "$dir"
	quiet_acquire shared "run-rigid3d-replay:$1"
	receiver_guard "$RECEIVER_DIR" "$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --script "res://tests/rigid3d/$2"
	receiver_evidence "$dir" "$RECEIVER_EDITOR" "$RECEIVER_LAUNCH_HASH"
	env -u DISPLAY -u WAYLAND_DISPLAY \
		XDG_CONFIG_HOME="$dir/config" XDG_DATA_HOME="$dir/data" XDG_CACHE_HOME="$dir/cache" \
		timeout --kill-after=2s 15s "$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" \
		--script "res://tests/rigid3d/$2" >"$dir/godot.log" 2>&1
	quiet_release
	grep -F "$3" "$dir/godot.log"
}

# Wait for the connection report or the receiver's exit, whichever occurs first.
wait_startup_connection() {
	python3 -B -c '
import os
import select
import sys

try:
    pidfd = os.pidfd_open(int(sys.argv[1]))
except ProcessLookupError:
    sys.exit("inconclusive: receiver exited before reporting a connection")
with os.fdopen(pidfd, "rb") as proc:
    ready, _, _ = select.select([proc, sys.stdin], [], [], 20)
    if proc in ready:
        sys.exit("inconclusive: receiver exited before reporting a connection")
    if sys.stdin not in ready or sys.stdin.readline().strip() != "connected":
        sys.exit("inconclusive: no rendered startup connection reported")
' "$1"
}

run_startup_leg() {
	local leg="$1" dir="$out/$1" case_name="${1#startup-}" profile=ordinary rendered=false
	local url allow_lan=0 receiver_status=0 connect_timeout=5000
	local user_args=() listener_args=()
	if [[ "$case_name" == *-rendered ]]; then
		rendered=true
		case_name="${case_name%-rendered}"
		listener_args=(--hold-first)
		# Keep the handshake pending while display ownership is checked.
		connect_timeout=60000
		ensure_display
	fi
	if [[ "$case_name" == *-rigid3d ]]; then
		profile=rigid3d
		case_name="${case_name%-rigid3d}"
		user_args=(-- --rigid3d)
	fi
	if [[ "$case_name" == lan-allowed || "$case_name" == loopback-v4-lan ]]; then
		allow_lan=1
	fi
	mkdir -- "$dir"
	quiet_acquire shared "run-rigid3d-replay:$leg"
	coproc DESTINATION_PEER {
		exec python3 -B "$script_dir/replay-destination-peer.py" listen "$case_name" "$dir" "${listener_args[@]}" 2>"$dir/peer.log"
	}
	peer_pid="$DESTINATION_PEER_PID"
	IFS= read -r -t 10 -u "${DESTINATION_PEER[0]}" url
	local ws_url="$url" wt_url="" wt_hash=""
	case "$case_name" in
		wt) ws_url="" wt_url="https://${url#ws://}" wt_hash="$(printf 'ab%.0s' {1..32})" ;;
		wt-with-url) wt_url="https://${url#ws://}" wt_hash="$(printf 'ab%.0s' {1..32})" ;;
		wt-cert-with-url) wt_hash="$(printf 'ab%.0s' {1..32})" ;;
	esac
	GS_GODOT_ENV=(
		"XDG_CONFIG_HOME=$dir/config" "XDG_DATA_HOME=$dir/data" "XDG_CACHE_HOME=$dir/cache"
		"RS_RECEIVER_WT_URL=$wt_url" "RS_RECEIVER_WT_CERT_SHA256=$wt_hash"
		"RS_RECEIVER_MODE=live" "RS_RECEIVER_URL=$ws_url" "RS_RECEIVER_ALLOW_LAN=$allow_lan"
		"RS_RECEIVER_OUT=$dir/applied.json" "RS_RECEIVER_RIGID3D_OBSERVATIONS=$dir"
		"RS_RECEIVER_RIGID3D_REPLAY=" "RS_RECEIVER_CONNECT_TIMEOUT=$connect_timeout"
	)
	if "$rendered"; then
		# The rendered variant is a subset-only control for the old startup path.
		gs_launch_godot "$GS_DISPLAY" "$RECEIVER_BINARY" "$RECEIVER_DIR" "$dir/godot.log" \
			--audio-driver Dummy --resolution 640x360 --max-fps 60 "${user_args[@]}"
		godot_pid="$GS_LAST_GODOT_PID"
		wait_startup_connection "$godot_pid" <&"${DESTINATION_PEER[0]}"
		gs_verify_display_ownership "$GS_DISPLAY" "$GS_PID" "$GS_SID" "$godot_pid" "$dir/display-ownership.json"
		if ! kill -0 "$godot_pid" 2>/dev/null; then
			echo "inconclusive: receiver exited during display ownership verification" >&2
			return 1
		fi
		printf 'go\n' >&"${DESTINATION_PEER[1]}"
		wait_receiver_exit "$godot_pid"
	else
		receiver_guard "$RECEIVER_DIR" "$RECEIVER_BINARY" --headless
		receiver_evidence "$dir" "$RECEIVER_BINARY" "$RECEIVER_LAUNCH_HASH"
		env -C "$RECEIVER_DIR" -u DISPLAY -u WAYLAND_DISPLAY "${GS_GODOT_ENV[@]}" \
			timeout --kill-after=2s 15s "$RECEIVER_BINARY" --headless --audio-driver Dummy \
			"${user_args[@]}" >"$dir/godot.log" 2>&1 &
		godot_pid=$!
	fi
	wait "$godot_pid" || receiver_status=$?
	godot_pid=""
	printf '%d\n' "$receiver_status" >"$dir/exit-code.txt"
	printf 'done\n' >&"${DESTINATION_PEER[1]}"
	wait "$peer_pid"
	peer_pid=""
	quiet_release
	python3 -B "$script_dir/replay-destination-peer.py" check "$case_name" "$dir" --profile "$profile"
}

for leg in "${legs[@]}"; do
	case "$leg" in
		destination-validator) run_script_leg "$leg" destination_selftest.gd "destination self-test:" ;;
		fetch-end-allowance) run_script_leg "$leg" fetch_end_selftest.gd "fetch-end self-test:" ;;
		startup-*) run_startup_leg "$leg" ;;
		submit-partial-*) run_partial_leg "$leg" ;;
		*) run_leg "$leg" ;;
	esac
done

if "$subset"; then
	echo "${#legs[@]} selected legs passed. Evidence: $out"
	exit 0
fi

for seq in 1 2 3 4; do
	cmp "$out/normal/draw-1-$seq.png" "$out/reverse/draw-1-$seq.png"
done
cmp "$out/normal/draw-1-4.png" "$out/reset/draw-2-1.png"
cmp "$out/reset/draw-2-1.png" "$out/disconnect-before-draw/draw-2-1.png"
cmp "$out/reset/draw-2-1.png" "$out/prediction-recovery/draw-1-4.png"
for leg in no-depth yaw; do
	if cmp -s "$out/normal/draw-1-1.png" "$out/$leg/draw-1-1.png"; then
		echo "$leg control reproduced the normal image" >&2
		exit 1
	fi
done
echo "${#legs[@]} replay and startup legs passed. Evidence: $out"

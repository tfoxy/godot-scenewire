#!/usr/bin/env bash
# Replay the rigid 3D version 3 vectors, with payloads served over loopback HTTP, on a private
# 640x360 display, drawn by the software renderer. The startup legs run headless.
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
legs=(version-3 startup-value-1 startup-value-2 startup-value-4 startup-value-empty startup-both-forms startup-wt)
if [[ $# -gt 0 ]]; then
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

# A receiver option that names no version, or a WebTransport setting with version 3, must end the
# receiver before it connects anywhere.
run_startup_leg() {
	local leg="$1" dir="$out/$1" url receiver_status=0
	local options=() listener_case=loopback-v4 wt_url="" wt_hash=""
	case "$leg" in
		startup-value-1) options=(--rigid3d=1) ;;
		startup-value-2) options=(--rigid3d=2) ;;
		startup-value-4) options=(--rigid3d=4) ;;
		startup-value-empty) options=(--rigid3d=) ;;
		startup-both-forms) options=(--rigid3d --rigid3d=3) ;;
		startup-wt) options=(--rigid3d=3) listener_case=wt ;;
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
wanted = "[receiver] error: rigid3d takes --rigid3d (version 1) or --rigid3d=3, got "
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
	esac
done

# The renderer as each engine named it.
if grep -rh --include=godot.log "^OpenGL API" "$out" | grep -v llvmpipe >&2; then
	echo "a leg was not drawn by the software renderer" >&2
	exit 1
fi

echo "${#legs[@]} legs passed. Evidence: $out"

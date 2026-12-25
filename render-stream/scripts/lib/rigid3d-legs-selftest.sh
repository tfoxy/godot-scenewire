#!/usr/bin/env bash
set -euo pipefail
source "$(dirname -- "${BASH_SOURCE[0]}")/rigid3d-legs.sh"
mode="$1"
out="$2"
legs=(late-ack-end)
RIGID3D_MIN_FREE_GB=0
mkdir -p -- "$out"
manifest() { :; }
# A given stall figure, so no case depends on this kernel. A figure the helper cannot read fails it.
rigid3d_stall_probe+=(--measured "${3:-3776528}")

run_leg() {
	local dir="$out/$1"
	mkdir -p -- "$dir/receiver"
	if [[ "$mode" == interrupt ]]; then
		local child
		cleanup() {
			kill -TERM "$child" 2>/dev/null || true
			wait "$child" 2>/dev/null || true
			touch "$out/cleaned"
		}
		trap cleanup EXIT
		trap 'exit 143' TERM
		sleep 60 &
		child=$!
		echo "running $BASHPID $child"
		wait "$child"
		exit 0
	fi
	if [[ -d "$out/attempts/$1-1" ]]; then
		echo "attempt 2: $2 bytes"
		exit 0
	fi
	echo "attempt 1: $2 bytes"
	if [[ "$mode" == invalid ]]; then
		echo invalid >"$dir/receiver/retry-fill-wire-bytes.txt"
	else
		echo 16392 >"$dir/receiver/retry-fill-wire-bytes.txt"
	fi
	case "$mode" in
		hard) exit 1 ;;
		retry|invalid) exit 2 ;;
		success) exit 0 ;;
	esac
}

run_rigid3d_legs
exit "$result"

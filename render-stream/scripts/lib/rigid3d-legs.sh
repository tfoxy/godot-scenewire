#!/usr/bin/env bash
# Run fixture legs and own their interruption and retry.

run_rigid3d_legs() {
	local leg_name free_gb attempt_filler_bytes leg_status attempt retry retry_bytes
	# Run each leg in a child shell so its EXIT trap owns all its processes and secrets.
	leg_pid=""
	interrupt() {
		trap '' INT TERM
		# The leg can have forked before its PID assignment runs.
		local job_pid
		for job_pid in $(jobs -p); do
			kill -TERM "$job_pid" 2>/dev/null || true
			wait "$job_pid" || true
		done
		exit 130
	}
	trap interrupt INT TERM
	result=0
	for leg_name in "${legs[@]}"; do
		free_gb="$(df --output=avail -BG -- "$out" | tail -n 1 | tr -dc 0-9)"
		if (( free_gb < ${RIGID3D_MIN_FREE_GB:-10} )); then
			echo "$leg_name and later legs not run: ${free_gb} GB free, below the ${RIGID3D_MIN_FREE_GB:-10} GB limit" >&2
			manifest "$out"
			exit 2
		fi
		attempt_filler_bytes=""
		if [[ "$leg_name" == late-ack-* ]]; then attempt_filler_bytes=$((235 * 16392)); fi
		leg_status=0
		for attempt in {1..10}; do
			run_leg "$leg_name" "$attempt_filler_bytes" &
			leg_pid=$!
			leg_status=0
			wait "$leg_pid" || leg_status=$?
			leg_pid=""
			retry="$out/$leg_name/receiver/retry-fill-wire-bytes.txt"
			if [[ "$leg_status" == 2 && -n "$attempt_filler_bytes" && -f "$retry" ]]; then
				retry_bytes="$(cat -- "$retry")" || break
				[[ "$retry_bytes" =~ ^[1-9][0-9]{2,6}$ && "$retry_bytes" -ge 134 && "$retry_bytes" -le 8388608 ]] || break
				if [[ "$attempt" == 10 ]]; then break; fi
				attempt_filler_bytes="$retry_bytes"
				mkdir -p "$out/attempts"
				mv -- "$out/$leg_name" "$out/attempts/$leg_name-$attempt"
				echo "$leg_name: inconclusive partial frame, measured retry $attempt_filler_bytes bytes" >&2
			else
				break
			fi
		done
		echo "$leg_name: runner exit $leg_status"
		if [[ "$leg_status" != 0 ]]; then result=1; fi
	done
}

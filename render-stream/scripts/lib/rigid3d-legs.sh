#!/usr/bin/env bash
# Run fixture legs and own their interruption and retry.

# Prints a partial-write leg's measured stall and first filler size.
rigid3d_stall_probe=(python3 -B "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)/rigid3d-stall-probe.py")

# A launcher that was killed no longer names its processes by descent, so each launch marks
# them in their environment. This searches for the mark in $1 and ends what carries it. $2, when
# given, is the leg's shell: an own process of its session, started since that shell, whose
# environment cannot be read may carry the mark. It is left running. The PIDs after $2 were there
# before the leg: one of them that began in the shell's own clock tick was not started since it. When a process could not be
# ended or read, this prints the former's PIDs on one line, the latter's on the next and returns
# 3; another failure means it did not search.
rigid3d_sweep=(/usr/bin/python3 -B -)
sweep_marked() {
	"${rigid3d_sweep[@]}" "$@" <<'PY'
import errno
import os
import select
import signal
import sys
import time

mark = os.fsencode("RIGID3D_PROCESS_MARK=" + sys.argv[1])
unread = set()


def say(text):
    try:
        os.write(2, (text + "\n").encode())
    except OSError:
        pass  # A terminal that is gone must not stop the search.


def stat_fields(pid):
    """The fields of /proc/PID/stat from the state on."""
    with open(f"/proc/{pid}/stat", "rb") as stat:
        return stat.read().rpartition(b")")[2].split()


# The leg's session, the tick at which its shell started and the processes there before the leg.
leg = (os.getsid(0), int(stat_fields(sys.argv[2])[19]), set(map(int, sys.argv[3:]))) if len(sys.argv) > 2 else None


def of_leg(pid, fd):
    """Whether an unreadable process belongs to the leg and is still there."""
    if leg is None:
        return False
    try:
        fields = stat_fields(pid)
    except (FileNotFoundError, ProcessLookupError):
        return False
    # An ended or ending process has no environment to read, so give it time to end.
    session, started = int(fields[3]), int(fields[19])
    # A tick is coarse: a process from before the leg can share the shell's.
    if session != leg[0] or started < leg[1] or (started == leg[1] and pid in leg[2]):
        return False
    return not select.select([fd], [], [], 5)[0]


def marked():
    """The own processes that carry the mark, as {pidfd: pid}."""
    found = {}
    for name in os.listdir("/proc"):
        if not name.isdigit() or int(name) == os.getpid():
            continue
        try:
            if os.stat(f"/proc/{name}").st_uid != os.getuid():
                continue
        except (FileNotFoundError, ProcessLookupError):
            continue
        try:
            # Held before the check, so a reused PID is never signalled.
            fd = os.pidfd_open(int(name))
        except (FileNotFoundError, ProcessLookupError):
            continue
        except OSError as error:
            # Same reaped-leader check as pidfd_wait.
            if error.errno == errno.EINVAL:
                try:
                    os.stat(f"/proc/{name}")
                except FileNotFoundError:
                    continue
            raise
        try:
            with open(f"/proc/{name}/environ", "rb") as environ:
                match = mark in environ.read().split(b"\0")
        except (FileNotFoundError, ProcessLookupError):
            match = False
        except PermissionError:
            # Not dumpable, as session agents are, which are in other sessions.
            match = False
            if of_leg(int(name), fd):
                unread.add(int(name))
        if match:
            found[fd] = int(name)
        else:
            os.close(fd)
    return found


def end(found):
    """TERM, then KILL, each with 5 s. What stays in found did not end."""
    for number in (signal.SIGTERM, signal.SIGKILL):
        for fd in found:
            try:
                signal.pidfd_send_signal(fd, number)
                # A stopped process acts on TERM only once it continues.
                if number == signal.SIGTERM:
                    signal.pidfd_send_signal(fd, signal.SIGCONT)
            except ProcessLookupError:
                pass
        deadline = time.monotonic() + 5
        while found and (left := deadline - time.monotonic()) > 0:
            for fd in select.select(list(found), [], [], left)[0]:
                say(f"rigid3d: ended process {found.pop(fd)}, which outlived its launcher")
                os.close(fd)
    return found


# A marked process can start another while it is being ended, so search until none is found.
for attempt in range(4):
    found = marked()
    if not found or attempt == 3 or end(found):
        break
if found or unread:
    print(" ".join(map(str, found.values())))
    print(" ".join(map(str, sorted(unread))))
    sys.exit(3)
PY
}

# The caller has status, which cleanup_failed changes.
end_marked() {
	local left result=0 lines=()
	left="$(sweep_marked "$@")" || result=$?
	if [[ "$result" == 3 ]]; then
		mapfile -t lines <<<"$left"
		if [[ -n "${lines[0]:-}" ]]; then
			cleanup_failed "process ${lines[0]} of a launch survived SIGKILL"
		fi
		if [[ -n "${lines[1]:-}" ]]; then
			cleanup_failed "process ${lines[1]} of the leg's session cannot be read, so it was neither searched nor ended"
		fi
	elif [[ "$result" != 0 ]]; then
		cleanup_failed "search for processes that outlived their launcher"
	fi
}

run_rigid3d_legs() {
	local leg_name free_gb attempt_filler_bytes leg_status attempt retry retry_bytes probe stall_bytes
	# Run each leg in a child shell so its EXIT trap owns all its processes and secrets.
	leg_pid=""
	# The reader of the messages can be gone. A caught PIPE, unlike an ignored one, is the default
	# again in every program started from here, and no message below decides a status.
	trap ':' PIPE
	interrupt() {
		# PIPE too: a message to a terminal that is gone must not end this.
		trap '' INT TERM HUP PIPE
		set +e
		local job_pid job_status status=0 survivors=" "
		if [[ -n "${judging:-}" ]]; then
			# A judge can ignore the signal, so it gets the limits of any other child, and
			# what it started is then found by its mark.
			for job_pid in $(jobs -p); do
				if status_lost "$job_pid"; then
					echo "rigid3d: exit status of judge job $job_pid was lost to an interrupted wait" >&2
				else
					stop_child job_pid job_status
				fi
			done
			end_marked "$judge_mark"
			# A verdict whose judge was not compared again is not kept.
			rm -f -- "$judging/check.json" "$judging/check.log"
		else
			# The leg can have forked before its PID assignment runs.
			for job_pid in $(jobs -p); do
				kill -"$1" "$job_pid" 2>/dev/null
				wait "$job_pid"
			done
		fi
		exit "$2"
	}
	trap 'interrupt TERM 130' INT TERM
	# A closed terminal is passed on as such, for the leg to record it.
	trap 'interrupt HUP 129' HUP
	result=0
	for leg_name in "${legs[@]}"; do
		free_gb="$(df --output=avail -BG -- "$out" | tail -n 1 | tr -dc 0-9)"
		if (( free_gb < ${RIGID3D_MIN_FREE_GB:-10} )); then
			echo "$leg_name and later legs not run: ${free_gb} GB free, below the ${RIGID3D_MIN_FREE_GB:-10} GB limit" >&2 || true
			manifest "$out"
			exit 2
		fi
		attempt_filler_bytes=""
		if [[ "$leg_name" == late-ack-* ]]; then
			if ! probe="$("${rigid3d_stall_probe[@]}")"; then
				# The leg keeps a directory for the judge and the manifest.
				mkdir -p -- "$out/$leg_name"
				echo "$leg_name: inconclusive: no first filler size from the socket stall probe" >&2 || true
				echo "$leg_name: runner exit 2" || true
				result=1
				continue
			fi
			read -r stall_bytes attempt_filler_bytes <<<"$probe"
			echo "$leg_name: socket stall at $stall_bytes bytes, first filler $attempt_filler_bytes wire bytes" >&2 || true
		fi
		leg_status=0
		for attempt in {1..10}; do
			run_leg "$leg_name" "$attempt_filler_bytes" &
			leg_pid=$!
			leg_status=0
			# As in await: a message about a killed leg must not replace its status.
			trap '' PIPE
			wait "$leg_pid" || leg_status=$?
			trap ':' PIPE
			leg_pid=""
			retry="$out/$leg_name/receiver/retry-fill-wire-bytes.txt"
			if [[ "$leg_status" == 2 && -n "$attempt_filler_bytes" && -f "$retry" ]]; then
				retry_bytes="$(cat -- "$retry")" || break
				[[ "$retry_bytes" =~ ^[1-9][0-9]{2,6}$ && "$retry_bytes" -ge 134 && "$retry_bytes" -le 8388608 ]] || break
				if [[ "$attempt" == 10 ]]; then break; fi
				attempt_filler_bytes="$retry_bytes"
				mkdir -p "$out/attempts"
				mv -- "$out/$leg_name" "$out/attempts/$leg_name-$attempt"
				echo "$leg_name: inconclusive partial frame, measured retry $attempt_filler_bytes bytes" >&2 || true
			else
				break
			fi
		done
		echo "$leg_name: runner exit $leg_status" || true
		if [[ "$leg_status" != 0 ]]; then result=1; fi
	done
}

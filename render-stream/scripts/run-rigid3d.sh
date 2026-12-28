#!/usr/bin/env bash
# Run the original rigid 3D interaction fixture in two private rendered displays.
set -euo pipefail
umask 077
script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
root="$(cd -- "$script_dir/../.." && pwd -P)"
# Version 1's scene has no name. A leading --scene takes another one.
scene="" scene_args=()
select_scene() {
	scene="" scene_args=()
	if [[ "${1:-}" != --scene ]]; then return; fi
	if [[ "${2:-}" != materials ]]; then
		echo "rigid3d: --scene takes materials, before the binaries" >&2
		usage
	fi
	scene=materials scene_args=(--scene materials)
}
prepare_run() {
	usage() {
		echo "usage: $0 /absolute/godot-release /absolute/godot-editor $root/artifacts/<new-run> [leg ...]" >&2
		echo "the pose leg, which is among the default legs, needs RIGID3D_CAMERA_POSE" >&2
		exit 2
	}
	select_scene "$@"
	if [[ -n "$scene" ]]; then shift 2; fi
	release="${1:-}"
	editor="${2:-}"
	out="${3:-}"
	[[ $# -ge 3 && "$release" == /* && "$editor" == /* && "$out" == /* ]] || usage
	shift 3
	all_legs=(direct live local-reference no-send delay fault-none fault-submit fault-draw fault-malformed fault-disconnect invalid-camera invalid-geometry late-ack-close late-ack-end center-stuck pose unarmed-peer)
	if [[ -n "$scene" ]]; then all_legs=("${materials_legs[@]}"); fi
	legs=("${all_legs[@]}")
	if [[ $# -gt 0 ]]; then legs=("$@"); fi
	local -A named=()
	for leg in "${legs[@]}"; do
		found=false
		for known in "${all_legs[@]}"; do
			if [[ "$known" == "$leg" ]]; then found=true; break; fi
		done
		if ! "$found"; then echo "unknown rigid3d leg: $leg" >&2; exit 2; fi
		# A leg's name names its folder, so a second run of it would replace the first record.
		if [[ -n "${named[$leg]:-}" ]]; then echo "repeated rigid3d leg: $leg" >&2; exit 2; fi
		named[$leg]=1
	done
	pose="${RIGID3D_CAMERA_POSE:-}"
	unset RIGID3D_CAMERA_POSE
	# The pose leg shows that the receiver follows a moved camera. It takes what the host's
	# --camera-pose accepts, with at least one number that is not zero.
	if [[ -n "${named[pose]:-}" ]] && ! python3 -B - "$pose" <<'PY'
import math
import re
import sys

# What the host's is_valid_float() takes.
number = re.compile(r"([+-]?)([0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE]([+-]?)([0-9]*))?")


def to_float(match):
    """The value the host's to_float() reads, which is not always the written one."""
    sign, mantissa, exponent_sign, exponent_digits = match.groups()
    whole, _, fraction = mantissa.partition(".")
    # It keeps the first 18 digits, leading zeros included.
    kept = (whole + fraction)[:18]
    value = float(int(kept[:-9] or "0")) * 1e9 + float(int(kept[-9:]))
    # An exponent without digits also leaves out the scaling for the point and the dropped digits.
    if exponent_digits != "":
        exponent = int(exponent_digits or "0")
        # From 2^31 the host's integer overflows and it reads another number, so no exponent
        # past its largest power of ten is taken.
        if exponent > 511:
            return math.nan
        exponent = len(whole) - len(kept) + (-exponent if exponent_sign == "-" else exponent)
        # It builds the power of ten by squares, at most 511 of them, so the power can be
        # infinite and zero times it not a number.
        power = 1.0
        for bit in range(9):
            if min(abs(exponent), 511) >> bit & 1:
                power *= float(f"1e{1 << bit}")
        value = value / power if exponent < 0 else value * power
    return -value if sign == "-" else value


parts = [number.fullmatch(part) for part in sys.argv[1].split(",")]
if len(parts) != 6 or not all(parts):
    sys.exit(1)
values = [to_float(part) for part in parts]
limits = (8, 8, 8, 180, 89, 180)
if not all(math.isfinite(v) and abs(v) <= limit for v, limit in zip(values, limits)) or not any(values):
    sys.exit(1)
PY
	then
		echo "rigid3d: the pose leg needs RIGID3D_CAMERA_POSE: six comma-separated numbers, at most 8,8,8,180,89,180 either way, not all zero" >&2
		exit 2
	fi
	out="$(realpath -m -- "$out")"
	if [[ "$out" != "$root"/artifacts/* || -e "$out" ]]; then
		echo "rigid3d output must be new and resolve below $root/artifacts" >&2
		exit 2
	fi
	check_hash() {
		local binary="$1" expected="$2" actual
		if [[ ! -x "$binary" ]]; then echo "missing executable: $binary" >&2; exit 2; fi
		actual="$(sha256sum -- "$binary" | cut -d ' ' -f 1)"
		if [[ "$actual" != "$expected" ]]; then echo "wrong binary hash: $binary ($actual)" >&2; exit 2; fi
	}
	release_hash=54cc228405e5be61934192e3bc5461c91dcb4a3275578b29a869557a4322e79c
	editor_hash=db07cae7de644278a1884d4552bdf2bca3f5d30131b18faf3a0c4d730080b199
	check_hash "$release" "$release_hash"
	check_hash "$editor" "$editor_hash"
	if [[ "${RS_DISPLAY_MODE:-gamescope}" != gamescope ]]; then
		echo "rigid3d requires private headless gamescope" >&2
		exit 2
	fi
	extension="$root/render-stream/capture/build/render_stream_capture.gdextension"
	capture_library="$root/render-stream/capture/build/librender_stream_capture.so"
	receiver_library="$root/render-stream/receiver/ext/build/librs_core_ext.so"
	for prerequisite in "$extension" "$capture_library" "$receiver_library"; do
		[[ -f "$prerequisite" ]] || { echo "missing built prerequisite: $prerequisite" >&2; exit 2; }
	done
	mkdir -p -- "$out" "$root/.local"
	# shellcheck source=lib/gamescope.sh
	source "$script_dir/lib/gamescope.sh"
	# shellcheck source=lib/quiet.sh
	source "$script_dir/lib/quiet.sh"
	# The Linux system Python exposes the kernel pidfd APIs used by the waits.
	wait_python=/usr/bin/python3
	wait_helper="$script_dir/lib/rigid3d-wait.py"
	relay_script="$script_dir/lib/rigid3d-relay.py"
	driver_script="$script_dir/lib/rigid3d-driver.ts"
	probe_script="$script_dir/lib/rigid3d-probe.py"
	reduce_script="$probe_script"
	checks_script="$script_dir/lib/rigid3d-checks.ts"
	tsx=(mise exec -- pnpm exec tsx --conditions=development)
	cd -- "$root"
	# What the run starts from. Each leg and each judge process is compared with it.
	mapfile -t start_identity <<<"$(run_identity)"
	if [[ " ${start_identity[*]} " == *" unknown "* ]]; then
		echo "rigid3d: cannot hash the source or the built libraries" >&2
		exit 2
	fi
	source_hash="${start_identity[0]}" capture_hash="${start_identity[1]}" receiver_hash="${start_identity[2]}"
	# Name the staged tree when nothing else differs.
	source_tree=modified
	if git diff --quiet && [[ -z "$(git ls-files --others --exclude-standard)" ]]; then source_tree="$(git write-tree)"; fi
}

# One line each for the source, the capture library, the receiver library and the .gdextension
# file: its hash, or "unknown" when that cannot be taken. The source hash covers tracked names,
# modes, links and current bytes.
run_identity() {
	local hash file
	hash="$(cd -- "$root" && git ls-files -z | LC_ALL=C sort -z |
		tar -c --null --no-recursion -T - --mtime=@0 --owner=0 --group=0 --numeric-owner | sha256sum)" &&
		echo "${hash%% *}" || echo unknown
	for file in "$capture_library" "$receiver_library" "$extension"; do
		hash="$(sha256sum -- "$file")" && echo "${hash%% *}" || echo unknown
	done
}

# The names of the parts that no longer have the hash the run started with, or nothing.
identity_changes() {
	local names=(source capture receiver extension) now=() changed=() i
	# Not a process substitution, which Bash does not wait for and which could outlive the leg.
	mapfile -t now <<<"$(run_identity)"
	for i in "${!names[@]}"; do
		# The start has a hash for every part, so one that cannot be taken differs too.
		if [[ "${now[i]:-}" != "${start_identity[i]}" ]]; then changed+=("${names[i]}"); fi
	done
	echo "${changed[*]}"
}

# Whether the leg's record says that what it ran from changed.
leg_changed() {
	[[ -f "$1/leg.json" ]] &&
		python3 -B -c 'import json, sys; sys.exit("changed_during_run" not in json.load(open(sys.argv[1])))' "$1/leg.json"
}

# A message of the judge stage. One that cannot be written does not end the run.
note() {
	echo "$1" || true
}

# gs_teardown ends with a message, whose failed write would be its status: the terminal can be
# gone by then. A compositor that survives still ends this shell with a failure.
teardown_display() (
	echo() { builtin echo "$@" || true; }
	gs_teardown "$1"
)

manifest() {
	local dir="$1"
	(cd -- "$dir" && find . -type f ! -name manifest.sha256 -print0 | sort -z | xargs -0 -r sha256sum >manifest.sha256)
}

# Bash defers a trapped signal until a foreground command returns, but not while the wait builtin
# waits. Run a helper that can take long as a job, which cleanup stops before anything else.
await() {
	local stdout_file="$1" result=0
	shift
	"$@" >"$stdout_file" &
	helper_pid=$!
	# wait writes Bash's message about a killed job. With stderr's reader gone, a caught PIPE would
	# make 141 its result, so here, in reap and in the leg loop PIPE is ignored for the wait alone
	# and caught again before anything is started. run_leg, the only user of await and reap, catches it.
	trap '' PIPE
	wait "$helper_pid" || result=$?
	trap ':' PIPE
	helper_pid=""
	return "$result"
}

# A trapped signal can interrupt wait after Bash reaped a child and before it recorded the exit.
# Bash then lists a job with no process, and waiting for it blocks until every other child ends.
status_lost() {
	[[ ! -e "/proc/$1" && $'\n'"$(jobs -rp)"$'\n' == *$'\n'"$1"$'\n'* ]]
}

# Collect an exited child. Its PID and status change only after wait returns, so a signal inside
# the wait leaves both to cleanup.
reap() {
	local -n reap_pid="$1" reap_status="$2"
	local code=0
	trap '' PIPE
	wait "$reap_pid" || code=$?
	trap ':' PIPE
	reap_status=$code reap_pid=""
}

# A bounded child wait using a pidfd. It replaces its subshell, so a signal to the job reaches it.
# The shell subsequently reaps the recorded child. $3, when given, is the status of a deadline
# that passed, for a caller that must tell it from a helper that failed: 1 is also a Python
# error, 126 or 127 a helper that did not start, 128 and above one that was killed.
pidfd_wait() {
	exec "$wait_python" -B - "$1" "$2" "${3:-1}" <<'PY'
import errno
import os
import select
import sys
pid = int(sys.argv[1])
try:
    fd = os.pidfd_open(pid)
except ProcessLookupError:
    sys.exit(0)
except OSError as error:
    # A reaped leader whose group still has members can give EINVAL, as can a
    # live thread ID. Only a missing /proc entry confirms the leader is gone.
    if error.errno == errno.EINVAL:
        try:
            os.stat(f"/proc/{pid}")
        except FileNotFoundError:
            sys.exit(0)
    raise
try:
    if not select.select([fd], [], [], float(sys.argv[2]))[0]:
        try:
            print("inconclusive: process exit deadline", file=sys.stderr)
        finally:
            # A message that cannot be written would make Python end with 120 instead.
            os._exit(int(sys.argv[3]))
finally:
    os.close(fd)
PY
}
wait_exit() {
	await /dev/null pidfd_wait "$1" "${2:-60}"
}

# Wait for a complete port line or for the relay to exit, in a job that cleanup can stop.
wait_relay_port() {
	exec "$wait_python" -B - "$wait_helper" "$1" "$2" <<'PY'
from pathlib import Path
import runpy
import sys

wait_for = runpy.run_path(sys.argv[1])["wait_for"]
path = Path(sys.argv[2])

def port_line():
    try:
        with path.open("rb") as output:
            line = output.readline()
    except FileNotFoundError:
        return None
    return line if line.endswith(b"\n") else None

try:
    wait_for(path.parent, port_line, 10, int(sys.argv[3]))
except TimeoutError as error:
    sys.exit(f"relay port: {error}")
PY
}

# A caller of stop_child has status and survivors, which these change.
stop_child() {
	local -n child_pid="$1" child_status="$2"
	if [[ -n "$child_pid" ]]; then
		kill -TERM "$child_pid" 2>/dev/null || true
		# The receiver-stop waiter can be interrupted while its receiver is stopped.
		kill -CONT "$child_pid" 2>/dev/null || true
		# Signals are ignored during cleanup, so this wait stays in the foreground.
		if ! (pidfd_wait "$child_pid" 5); then
			kill -KILL "$child_pid" 2>/dev/null || true
			# wait would not return for a process that KILL does not end, so it is left.
			local waited=0 left=""
			(pidfd_wait "$child_pid" 5 75) || waited=$?
			if [[ "$waited" == 75 ]]; then
				left="child $child_pid survived SIGKILL"
			elif [[ "$waited" != 0 ]]; then
				# The helper failed, which says nothing about the child. It has ended when it is
				# gone, or a zombie with no other thread: Z alone is also a main thread that
				# ended while another lives, and wait does not return for that. It may still be
				# dying, so look again for 5 s of the clock, as sleep may fail to start as well.
				local limit=$((SECONDS + 5)) stat tasks
				while [[ -e "/proc/$child_pid" ]]; do
					stat=""
					IFS= read -r -d '' stat 2>/dev/null <"/proc/$child_pid/stat"
					tasks=("/proc/$child_pid/task/"*)
					# The state follows the last ")": the name may hold spaces and parentheses.
					[[ "${stat##*") "}" == Z* && "${tasks[*]}" == "/proc/$child_pid/task/$child_pid" ]] && break
					if ((SECONDS > limit)); then
						left="child $child_pid exit could not be verified"
						break
					fi
					sleep 0.05
				done
			fi
			if [[ -n "$left" ]]; then
				cleanup_failed "${1%_pid} $left"
				survivors+="$child_pid " child_status=null child_pid=""
				return
			fi
		fi
		if status_lost "$child_pid"; then
			echo "rigid3d: exit status of ${1%_pid} child $child_pid was lost to an interrupted wait" >&2
			child_status=null
		else
			child_status=0; wait "$child_pid" 2>/dev/null || child_status=$?
		fi
		child_pid=""
	fi
}
# A failed cleanup step fails the leg. Status 2 asks for a retry, so it is replaced too;
# a signal or an earlier failure stays.
cleanup_failed() {
	echo "rigid3d: cleanup failed: $1" >&2
	if [[ "$status" == 0 || "$status" == 2 ]]; then status=1; fi
}

run_leg() {
	# The leg owns its process. EXIT must see this state even after errexit unwinds the function.
	leg="$1" filler_bytes="$2" dir="$out/$1"
	# The processes there before the leg starts any, by a glob that starts none, for cleanup's search.
	before_leg=(/proc/[0-9]*)
	secret="" host_pid="" receiver_pid="" relay_pid="" driver_pid="" receiver2_pid="" driver2_pid=""
	helper_pid="" helper_status=null launch_mark=""
	host_status=null receiver_status=null receiver2_status=null relay_status=null driver_status=null driver2_status=null
	command_args=()
	changed=""
	local host_display="" host_gs_pid="" host_gs_sid="" receiver_display="" receiver_gs_pid="" receiver_gs_sid=""
	host_started=false receiver_started=false quiet_held=false
	plan=clicks first_seq=1 control="" reconnect=0 sabotage="" pause_after=0 fetch_timeout=""
	local host_args=() extra_host=() relay_args=() driver_args=() receiver_args=()
	# A log that contains a credential is removed from the evidence before the private directory is erased.
	# A search that did not finish is a failure, not evidence without matches.
	scrub_evidence() {
		local token file search_status found=0 failed=0
		for token in "$secret/evidence/live-token" "$secret/evidence/live-track-input-token"; do
			[[ -s "$token" ]] || continue
			# grep's status follows its NUL-ended paths as an unended field. It stays empty
			# when the list cannot be obtained.
			search_status=""
			while IFS= read -r -d '' file || { search_status="$file"; false; }; do
				echo "credential found in evidence file: ${file#"$dir"/}" >&2
				rm -f -- "$file"
				found=1
			done < <(
				rc=0
				grep -aFlrZ -f "$token" -- "$dir" || rc=$?
				printf '%s' "$rc"
			)
			if [[ "$search_status" != [01] ]]; then
				echo "rigid3d: credential search failed with status ${search_status:-unknown}: ${token##*/}" >&2
				failed=1
			fi
		done
		[[ "$found" == 0 && "$failed" == 0 ]]
	}
	record_command() {
		local name="$1"
		shift
		command_args+=("$name" "$#" "$@")
	}
	# Records cleanup's status, so it is written again when a later step changes that.
	write_record() {
		python3 -B - "$dir/leg.json" "$leg" "$release" "$editor" "$release_hash" "$editor_hash" "$capture_hash" "$receiver_hash" "$source_hash" "$source_tree" "$control" "$filler_bytes" "$pose" "$host_status" "$receiver_status" "$receiver2_status" "$relay_status" "$driver_status" "$driver2_status" "$status" "$secret" "$changed" "$scene" "$fetch_timeout" "${command_args[@]}" <<'PY'
import json
from pathlib import Path
import sys
(path, leg, release, editor, release_hash, editor_hash, capture, receiver, source, source_tree,
 control, filler, pose, host, receiver1, receiver2, relay, driver, driver2, status, secret, changed,
 scene, fetch_timeout, *argv) = sys.argv[1:]

def redact(arg):
    if not secret:
        return arg
    return (arg.replace(secret + "/evidence/live-track-input-token", "<input-credential-file>")
            .replace(secret + "/evidence/live-token", "<receiver-credential-file>")
            .replace(secret, "<private>"))

commands = {}
args = iter(argv)
for name in args:
    count = int(next(args))
    commands[name] = [redact(next(args)) for _ in range(count)]
exit_codes = {k: json.loads(v) for k, v in
              zip(("host", "receiver", "receiver2", "relay", "driver", "driver2", "runner"),
                  (host, receiver1, receiver2, relay, driver, driver2, status))
              if k in commands or k == "runner"}
data = dict(leg=leg, binaries=dict(release=release, editor=editor, release_sha256=release_hash,
                                  editor_sha256=editor_hash),
            capture_sha256=capture, receiver_sha256=receiver, source_sha256=source, source_tree=source_tree,
            commands=commands,
            options=dict(receiver_control=control, filler_wire_bytes=int(filler) if filler else None),
            exit_codes=exit_codes)
if leg == "pose":
    data["options"]["camera_pose"] = pose
if scene:
    data["options"].update(scene=scene, resource_hints="off")
if fetch_timeout:
    data["options"]["fetch_timeout_ms"] = int(fetch_timeout)
if changed:
    data["changed_during_run"] = changed.split()
Path(path).write_text(json.dumps(data, indent=2) + "\n")
PY
	}
	cleanup() {
		# PIPE too: a message to a terminal that is gone must not end cleanup.
		trap '' INT TERM HUP PIPE
		local status="$1"
		trap - EXIT
		set +e
		# PIDs that stop_child gave up on. Each has had its limits.
		local survivors=" "
		# The interrupted helper goes first: the receiver-stop waiter signals the receiver.
		stop_child helper_pid helper_status
		stop_child driver2_pid driver2_status
		stop_child driver_pid driver_status
		stop_child receiver2_pid receiver2_status
		stop_child receiver_pid receiver_status
		stop_child relay_pid relay_status
		stop_child host_pid host_status
		# gs_teardown uses the PID/start-ticks files in each session's own directory.
		# gs_teardown exits the shell when its compositor survives, so each call has its own.
		if "$receiver_started" && ! teardown_display "$dir/receiver-display"; then
			cleanup_failed "receiver display teardown"
		fi
		if "$host_started" && ! teardown_display "$dir/host-display"; then
			cleanup_failed "host display teardown"
		fi
		if "$quiet_held" && ! quiet_release; then cleanup_failed "quiet release"; fi
		# A signal may have interrupted a launch before its PID was assigned.
		local job_pid job_status
		# A lost child stays listed after its PID is dropped, with no process left to stop.
		for job_pid in $(jobs -p); do
			[[ "$survivors" == *" $job_pid "* ]] || status_lost "$job_pid" || stop_child job_pid job_status
		done
		# Every launcher is collected, so what one left behind is found by its mark, before
		# it can write into the evidence or the record.
		if [[ -n "$launch_mark" ]]; then end_marked "$launch_mark" "$BASHPID" "${before_leg[@]#/proc/}"; fi
		if [[ -n "$secret" ]]; then
			if [[ -f "$secret/evidence/live-summary.json" ]]; then
				cp -- "$secret/evidence/live-summary.json" "$dir/tap/"
			fi
			if ! scrub_evidence; then cleanup_failed "evidence scrubbing"; fi
			if ! rm -rf -- "$secret"; then cleanup_failed "private directory removal"; fi
		fi
		[[ -d "$dir" ]] || exit "$status"
		# Every process of the leg has ended, so what it ran from can be compared for good.
		local part
		for part in $(identity_changes); do
			[[ " $changed " == *" $part "* ]] || changed+=" $part"
		done
		if [[ -n "$changed" ]]; then
			echo "rigid3d: $leg: changed during the run:$changed" >&2
			if [[ "$status" == 0 || "$status" == 2 ]]; then status=1; fi
		fi
		if ! write_record; then cleanup_failed "leg.json"; fi
		if ! manifest "$dir"; then
			cleanup_failed "manifest"
			if ! write_record; then cleanup_failed "leg.json"; fi
		fi
		exit "$status"
	}
	trap 'cleanup "$?"' EXIT
	trap 'cleanup 129' HUP
	trap 'cleanup 130' INT
	trap 'cleanup 143' TERM
	# A message that cannot be written must not decide the leg's status. A caught PIPE, unlike an
	# ignored one, is the default again in every program the leg starts.
	trap ':' PIPE
	echo() { builtin echo "$@" || [[ /dev/fd/1 -ef /dev/fd/2 ]]; }
	mkdir -- "$dir"
	local start_changes
	start_changes="$(identity_changes)"
	if [[ -n "$start_changes" ]]; then
		changed=" $start_changes"
		echo "rigid3d: $leg not run: the build or source is not what the run started from" >&2
		exit 1
	fi
	# Name the leg's private directory before creating it, even if mkdir is interrupted.
	local candidate="$root/.local/rigid3d-run.$BASHPID.$RANDOM.$RANDOM"
	[[ ! -e "$candidate" && ! -L "$candidate" ]]
	secret="$candidate"
	mkdir -- "$secret"
	mkdir -p "$secret"/{evidence,host,receiver,control,host-xdg,receiver-xdg} "$dir"/{host,receiver,tap}

	local relayed=true receiver_flag=--rigid3d hook_log=off
	if [[ "$leg" == direct || "$leg" == pose ]]; then relayed=false; fi
	case "${scene:+$scene:}$leg" in
		materials:*) materials_configure ;;
		local-reference) host_args+=(--local-input); plan=observe ;;
		no-send) plan=no-send ;;
		pose) host_args+=("--camera-pose=$pose"); plan=observe ;;
		delay|fault-*|late-ack-*)
			host_args+=(--prelude)
			first_seq=2
			case "$leg" in
				delay) extra_host+=(GRC_RIGID3D_DELAY_FRAMES=6) ;;
				fault-submit) control=send-failure ;;
				fault-draw) control=draw-failure ;;
				fault-malformed) relay_args+=(--fault malformed:2) ;;
				fault-disconnect) relay_args+=(--fault drop:1) ;;
				late-ack-*) control=submit-partial-peer-close; first_seq=3
					relay_args+=(--late-ack "${leg#late-ack-}" --observations "$dir/receiver"
						--finish-file "$secret/control/finish" --tap "$dir/tap") ;;
			esac ;;
		invalid-*) pause_after=1 ;;
		center-stuck) sabotage=center-stuck ;;
		live) relay_args+=(--cut-file "$secret/control/cut"); reconnect=1 ;;
		unarmed-peer) plan=none ;;
	esac
	quiet_held=true
	# The lock's holder says when it waits. It ignores PIPE, or that message would end it and the
	# leg would run without the lock.
	trap '' PIPE
	quiet_acquire shared "run-rigid3d:$leg"
	trap ':' PIPE
	# Copy tracked fixture files only. The import below builds the project's cache.
	if [[ -n "$scene" ]]; then
		materials_stage_host
	else
		git ls-files -z render-stream/fixtures/rigid3d | tar -c --null -T - | tar -x -C "$secret/host" --strip-components=3
		cp -- "$root/render-stream/fixtures/rigid3d-adapter/adapter.gd" "$secret/host/"
	fi
	# Copy tracked receiver files only, excluding the source project's import cache.
	git ls-files -z render-stream/receiver | tar -c --null -T - | tar -x -C "$secret"
	# The isolated receiver project lives under this private staging directory.
	mv -- "$secret/render-stream/receiver/"* "$secret/receiver/"
	shopt -s dotglob nullglob
	mv -- "$secret/render-stream/receiver/"* "$secret/receiver/" 2>/dev/null || true
	shopt -u dotglob nullglob
	mkdir -p "$secret/receiver/ext/build"
	cp -- "$receiver_library" "$secret/receiver/ext/build/"
	local RECEIVER_PRIVATE_DIR="$secret"
	receiver_prepare "$secret/receiver" "$dir"
	import_project() {
		local program="$editor"
		if [[ "$1" == receiver ]]; then program="$RECEIVER_EDITOR"; fi
		HOST_EDITOR="$editor" receiver_guard "$secret/$1" "$program" --headless --path "$secret/$1" --import || return 1
		exec env -u DISPLAY -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" \
			XDG_CONFIG_HOME="$secret/$1-xdg/config" XDG_DATA_HOME="$secret/$1-xdg/data" \
			XDG_CACHE_HOME="$secret/$1-xdg/cache" RIGID3D_PROCESS_MARK="$launch_mark" \
			timeout --kill-after=5s 60s "$program" --headless --path "$secret/$1" --import 2>&1
	}
	# The import editors and the drivers carry this mark, by which cleanup finds what they leave.
	launch_mark="${secret##*/}"
	# Every process that a leg of another scene starts carries it, so what one leaves is found.
	if [[ -n "$scene" ]]; then local -x RIGID3D_PROCESS_MARK="$launch_mark"; fi
	for project in host receiver; do
		GS_GODOT_ENV=()
		gs_strip_env_args
		await "$dir/$project/import.log" import_project "$project"
	done

	host_started=true
	gs_start 640 360 "$dir/host-display"
	host_display="$GS_DISPLAY"; host_gs_pid="$GS_PID"; host_gs_sid="$GS_SID"
	GS_GODOT_ENV=(
		"XDG_CONFIG_HOME=$secret/host-xdg/config" "XDG_DATA_HOME=$secret/host-xdg/data" "XDG_CACHE_HOME=$secret/host-xdg/cache"
		"RS_RIGID3D_HOST_DIR=$dir/host" "RS_RIGID3D_CONTROL_DIR=$secret/control"
		"GRC_EXTENSION=$extension" GRC_MODE=standby "GRC_HOOK_LOG=$hook_log" GRC_ADOPT=arm
		"GRC_CALIBRATION=$root/render-stream/calibration/godot-4.5.1-stable-linux-release.json"
		"GRC_EVIDENCE_DIR=$secret/evidence" "GRC_LIVE_TAP_DIR=$dir/tap"
		GRC_LIVE_LISTEN=127.0.0.1:0 GRC_STREAM_VERSION=24 GRC_ROOT_SIZE=presentation:640x360
		GRC_LIVE_AUTH=token GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_INPUT_INJECT=reference
		GRC_LIVE_CREDIT_WINDOW_MAX=1 "${extra_host[@]}"
	)
	if [[ -n "$scene" ]]; then
		GS_GODOT_ENV+=(GRC_RIGID3D=2 GRC_RESOURCE_HINTS=off)
	elif [[ "$leg" != unarmed-peer ]]; then
		GS_GODOT_ENV+=(GRC_RIGID3D=1)
	fi
	launch_game() {
		local name="$1" display="$2" project="$3" log="$4"
		shift 4
		local args=(--audio-driver Dummy --resolution 640x360 --max-fps 60 -- "$@")
		local program="$release"
		if [[ "$project" == "$RECEIVER_DIR" ]]; then program="$RECEIVER_BINARY"; fi
		gs_launch_godot "$display" "$program" "$project" "$log" "${args[@]}"
		printf -v "${name}_pid" '%s' "$GS_LAST_GODOT_PID"
		# gs_launch_godot adds these project and renderer arguments.
		record_command "$name" "${RENDER_ARGV[@]}"
	}
	launch_game host "$host_display" "$secret/host" "$dir/host/godot.log" "${host_args[@]}"
	local info port view_port
	wait_row() {
		await /dev/null "$wait_python" -B "$wait_helper" "$@"
	}
	await "$secret/helper.out" "$wait_python" -B "$wait_helper" "$secret/evidence/live.json" --object --match '{"status":"listening"}' --pid "$host_pid"
	info="$(<"$secret/helper.out")"
	port="$(exec python3 -c 'import json,sys; print(json.load(sys.stdin)["port"])' <<<"$info")"
	wait_row "$secret/evidence/live-token" --file --pid "$host_pid"
	wait_row "$secret/evidence/live-track-input-token" --file --pid "$host_pid"
	gs_verify_display_ownership "$host_display" "$host_gs_pid" "$host_gs_sid" "$host_pid" "$dir/host/display-ownership.json"

	receiver_started=true
	gs_start 640 360 "$dir/receiver-display"
	receiver_display="$GS_DISPLAY"; receiver_gs_pid="$GS_PID"; receiver_gs_sid="$GS_SID"
	view_port="$port"
	if "$relayed"; then
		local relay_command=(python3 -B "$relay_script" --port "$port" --out "$dir/relay.jsonl" --start-file "$secret/control/relay-start" "${relay_args[@]}")
		"${relay_command[@]}" </dev/null >"$secret/relay-port" 2>"$dir/relay.log" &
		relay_pid=$!
		record_command relay "${relay_command[@]}"
		await /dev/null wait_relay_port "$secret/relay-port" "$relay_pid"
		read -r view_port <"$secret/relay-port"
	fi

	launch_receiver() {
		local name="$1" observation="$2"
		mkdir -p "$observation"
		GS_GODOT_ENV=(
			"XDG_CONFIG_HOME=$secret/receiver-xdg/config" "XDG_DATA_HOME=$secret/receiver-xdg/data" "XDG_CACHE_HOME=$secret/receiver-xdg/cache"
			RS_RECEIVER_MODE=live "RS_RECEIVER_URL=ws://127.0.0.1:$view_port/render-stream"
			"RS_RECEIVER_TOKEN_FILE=$secret/evidence/live-token" "RS_RECEIVER_OUT=$observation/applied.json"
			"RS_RECEIVER_RIGID3D_OBSERVATIONS=$observation" "RS_RECEIVER_RIGID3D_REPLAY=$control"
			"RS_RECEIVER_CACHE_DIR=$secret/cache-${observation##*/}"
		)
		if [[ "$reconnect" == 1 ]]; then GS_GODOT_ENV+=(RS_RECEIVER_RECONNECT_ON_LOSS=1); fi
		if [[ -n "$filler_bytes" ]]; then GS_GODOT_ENV+=("RS_RECEIVER_RIGID3D_FILLER_WIRE_BYTES=$filler_bytes"); fi
		if [[ -n "$fetch_timeout" ]]; then GS_GODOT_ENV+=("RS_RECEIVER_FETCH_TIMEOUT_MS=$fetch_timeout"); fi
		launch_game "$name" "$receiver_display" "$secret/receiver" "$observation/godot.log" "$receiver_flag"
	}
	launch_receiver receiver "$dir/receiver"
	# Before its first journal row the child may still be starting, without its final environment.
	wait_row "$dir/receiver/observations.jsonl" --match '{"event":"policies"}' --pid "$receiver_pid"
	gs_verify_display_ownership "$receiver_display" "$receiver_gs_pid" "$receiver_gs_sid" "$receiver_pid" "$dir/receiver/display-ownership.json"
	touch "$secret/control/relay-start"

	launch_driver() {
		local name="$1" observation="$2" mode="$3" log="$4"
		driver_args=(--observations "$observation" --port "$port" --credential-file "$secret/evidence/live-track-input-token"
			--out "$log" --plan "$mode" --first-seq "$first_seq")
		if [[ -n "$sabotage" ]]; then driver_args+=(--sabotage "$sabotage"); fi
		if [[ "$mode" != clicks ]]; then driver_args+=(--resume-file "$secret/control/observed"); fi
		if [[ "$pause_after" != 0 ]]; then driver_args+=(--pause-after "$pause_after" --resume-file "$secret/control/resume"); fi
		if [[ -n "$scene" ]]; then driver_args+=("${scene_args[@]}" --leg "$leg"); fi
		local command=("${tsx[@]}" "$driver_script" "${driver_args[@]}")
		RIGID3D_PROCESS_MARK="$launch_mark" "${command[@]}" >"$observation/driver.log" 2>&1 &
		printf -v "${name}_pid" '%s' "$!"
		record_command "$name" "${command[@]}"
	}
	if [[ "$plan" != none ]]; then launch_driver driver "$dir/receiver" "$plan" "$dir/driver.jsonl"; fi
	host_log="$dir/host/host.jsonl"
	observations="$dir/receiver/observations.jsonl"
	driver_log="$dir/driver.jsonl"
	# Capture announces no sample or selection once disarm is requested, yet can still send a
	# picture. Ending the view first leaves every presented picture with its host record.
	stop_observer() {
		local -n observer_pid="${1}_pid"
		touch "$secret/control/observed"
		wait_exit "$observer_pid" 10
		reap "${1}_pid" "${1}_status"
	}
	end_view() {
		wait_row "$observations" --end-after-ready --pid "$receiver_pid"
		wait_exit "$receiver_pid" 10
		reap receiver_pid receiver_status
	}
	barrier() {
		touch "$secret/control/barrier"
		wait_row "$host_log" --match '{"event":"drained","ok":true}' --pid "$host_pid"
	}
	# A new receiver with an empty cache joins after the first one has ended.
	join_second_receiver() {
		launch_receiver receiver2 "$dir/receiver-2"
		wait_row "$dir/receiver-2/observations.jsonl" --match '{"event":"policies"}' --pid "$receiver2_pid"
		gs_verify_display_ownership "$receiver_display" "$receiver_gs_pid" "$receiver_gs_sid" "$receiver2_pid" "$dir/receiver-2/display-ownership.json"
		launch_driver driver2 "$dir/receiver-2" observe "$dir/receiver-2/observer-driver.jsonl"
		wait_row "$dir/receiver-2/observations.jsonl" --match '{"event":"ready"}' --count 10 --pid "$receiver2_pid"
		stop_observer driver2
		wait_row "$dir/receiver-2/observations.jsonl" --end-after-ready --pid "$receiver2_pid"
		wait_exit "$receiver2_pid" 10
		reap receiver2_pid receiver2_status
	}
	if [[ "$pause_after" != 0 ]]; then
		wait_row "$driver_log" --match '{"event":"paused"}' --pid "$driver_pid"
		wait_row "$host_log" --match '{"event":"closed","ok":true}' --pid "$host_pid"
		touch "$secret/control/invalidate-${leg#invalid-}"
		wait_row "$host_log" --match '{"event":"refused"}' --after "{\"event\":\"state\",\"cause\":\"invalidate-${leg#invalid-}\"}" --count 30 --pid "$host_pid"
		touch "$secret/control/restore"
		wait_row "$host_log" --match '{"event":"refused"}' --after '{"event":"state","cause":"restore"}' --pid "$host_pid"
		touch "$secret/control/register"
		wait_row "$host_log" --match '{"event":"sample"}' --after '{"event":"state","cause":"register"}' --pid "$host_pid"
		touch "$secret/control/resume"
	fi
	case "${scene:+$scene:}$leg" in
		materials:*) materials_leg ;;
		late-ack-*)
			# The relay itself requests finish only after measuring the partial write.
			# A failed measurement exits the relay and leaves its requested retry size.
			wait_exit "$relay_pid" 60
			reap relay_pid relay_status
			# A relay that a signal ended measured nothing, whatever it wrote before.
			if ((relay_status <= 128)) && [[ -f "$dir/receiver/retry-fill-wire-bytes.txt" ]]; then exit 2; fi
			[[ "$relay_status" == 0 ]]
			;;
		fault-submit|fault-draw|fault-malformed|fault-disconnect)
			wait_row "$driver_log" --match '{"event":"stopped"}' --pid "$driver_pid"
			touch "$secret/control/finish"
			;;
		unarmed-peer)
			wait_exit "$receiver_pid"
			touch "$secret/control/finish"
			;;
		no-send)
			wait_row "$driver_log" --match '{"event":"complete"}' --pid "$driver_pid"
			barrier
			stop_observer driver
			end_view
			touch "$secret/control/finish"
			;;
		pose)
			wait_row "$observations" --match '{"event":"ready"}' --pid "$receiver_pid"
			barrier
			stop_observer driver
			end_view
			touch "$secret/control/finish"
			;;
		local-reference)
			wait_row "$host_log" --match '{"event":"closed","ok":true}' --count 3 --pid "$host_pid"
			# Wait for a ready joined to a selected sample of the final state.
			local selected final_seq
			await "$secret/helper.out" "$wait_python" -B "$wait_helper" "$host_log" --match '{"event":"selected","version":4}' --pid "$host_pid"
			selected="$(<"$secret/helper.out")"
			final_seq="$(exec python3 -c 'import json,sys; print(json.load(sys.stdin)["seq"])' <<<"$selected")"
			wait_row "$observations" --match "{\"event\":\"ready\",\"seq\":$final_seq}" --pid "$receiver_pid"
			barrier
			stop_observer driver
			end_view
			touch "$secret/control/finish"
			;;
		*)
			wait_row "$driver_log" --match '{"event":"complete"}' --pid "$driver_pid"
			wait_exit "$driver_pid"
			reap driver_pid driver_status
			[[ "$driver_status" == 0 ]]
			wait_row "$host_log" --match '{"event":"closed","ok":true}' --count 3 --pid "$host_pid"
			barrier
			if [[ "$leg" == direct ]]; then
				end_view
				join_second_receiver
			elif [[ "$leg" == live ]]; then
				touch "$secret/control/cut"
				wait_row "$observations" --match '{"event":"ready","generation":2}' --count 10 --pid "$receiver_pid"
			fi
			if [[ -n "$receiver_pid" ]]; then end_view; fi
			touch "$secret/control/finish"
			;;
	esac
	wait_exit "$host_pid" 60
	reap host_pid host_status
	if [[ -n "$scene" ]]; then materials_reduce; fi
	if [[ -n "$receiver_pid" ]]; then
		wait_exit "$receiver_pid" 60
		reap receiver_pid receiver_status
	fi
	if [[ -n "$receiver2_pid" ]]; then
		wait_exit "$receiver2_pid" 60
		reap receiver2_pid receiver2_status
	fi
	if [[ -n "$driver_pid" ]]; then
		wait_exit "$driver_pid" 10
		reap driver_pid driver_status
	fi
	if [[ -n "$relay_pid" ]]; then
		wait_exit "$relay_pid" 10
		reap relay_pid relay_status
	fi
	[[ "$host_status" == 0 && ( "$driver_status" == null || "$driver_status" == 0 ) && ( "$driver2_status" == null || "$driver2_status" == 0 ) && ( "$relay_status" == null || "$relay_status" == 0 ) ]]
	case "${scene:+$scene:}$leg" in
		materials:late-join) [[ "$receiver_status" == 143 && "$receiver2_status" == 143 ]] ;;
		materials:*) [[ "$receiver_status" == 143 ]] ;;
		fault-submit|fault-draw|fault-malformed|fault-disconnect|unarmed-peer|late-ack-close) [[ "$receiver_status" == 3 ]] ;;
		late-ack-end) [[ "$receiver_status" == 0 || "$receiver_status" == 3 ]] ;;
		direct) [[ "$receiver_status" == 143 && "$receiver2_status" == 143 ]] ;;
		*) [[ "$receiver_status" == 143 ]] ;;
	esac
}

# shellcheck source=lib/rigid3d-legs.sh
source "$script_dir/lib/rigid3d-legs.sh"
# shellcheck source=lib/rigid3d-materials-legs.sh
source "$script_dir/lib/rigid3d-materials-legs.sh"
main() {
	prepare_run "$@"
	run_rigid3d_legs
	# Judge after all legs, including direct's comparison to the relayed live leg.
	# The judge is part of the source. judging names the leg whose verdict is not yet known to
	# come from the judge the run started with.
	local leg judge_changes="" refusal status=0 reference=live
	# The leg whose record direct's verdict also reads.
	if [[ -n "$scene" ]]; then reference=local-reference; fi
	judging=""
	# The reader of the output can be gone without a HUP. No write to it may end the runner
	# before a verdict that has to go is removed.
	trap '' PIPE
	for leg in "${legs[@]}"; do
		refusal=""
		if leg_changed "$out/$leg"; then
			refusal="its record says that the build or source changed"
		elif [[ "$leg" == direct ]] && leg_changed "$out/$reference"; then
			refusal="the record of $reference, its reference, says that the build or source changed"
		else
			judge_changes="${judge_changes:-$(identity_changes)}"
			[[ -z "$judge_changes" ]] || refusal="changed since the run started: $judge_changes"
		fi
		if [[ -n "$refusal" ]]; then
			note "$leg: not judged: $refusal" >&2
			result=1
		else
			check_status=0
			judging="$out/$leg" judge_mark="judge.$BASHPID.$RANDOM.$RANDOM"
			# A job, so that the leg loop's signal trap runs while the judge works.
			RIGID3D_PROCESS_MARK="$judge_mark" "${tsx[@]}" "$checks_script" check "${scene_args[@]}" "$leg" "$out/$leg" >"$out/$leg/check.log" 2>&1 &
			wait "$!" || check_status=$?
			# A judge ended by a signal can leave processes that would write its verdict later.
			if ((check_status > 128)); then
				# A failed search has its message, and must not keep the verdict or its log.
				end_marked "$judge_mark" || true
				rm -f -- "$judging/check.json" "$judging/check.log"
			fi
			if [[ "$check_status" != 0 ]]; then result=1; fi
			judge_changes="$(identity_changes)"
			if [[ -n "$judge_changes" ]]; then
				rm -f -- "$judging/check.json" "$judging/check.log"
				result=1
			fi
			judging=""
			note "$leg: checker exit $check_status"
			if [[ -n "$judge_changes" ]]; then
				note "$leg: verdict removed: changed while the judge ran: $judge_changes" >&2
			fi
		fi
		manifest "$out/$leg"
	done
	manifest "$out"
	exit "$result"
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
	main "$@"
fi

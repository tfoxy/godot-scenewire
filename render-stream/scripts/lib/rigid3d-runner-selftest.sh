#!/usr/bin/env bash
# Exercise the real leg against synthetic display and launch functions.
set -euo pipefail
source "$(dirname -- "${BASH_SOURCE[0]}")/../run-rigid3d.sh"
mode="$1"
out="$2"
# From rigid3d-process-selftest.py, which alone runs this: the limit that only ends a hang, and how
# long a process stands in for one that never ends. The stubs below read them too.
: "${RIGID3D_TEST_TIMEOUT:?}" "${RIGID3D_TEST_STAND_IN:?}"
mkdir -p "$out/staging/.local"
# RIGID3D_TEST_CHANGE is <part>:<when> and RIGID3D_TEST_JUDGE runs the judge stage: both need the
# real identity of a source tree and of libraries that they can change.
change="${RIGID3D_TEST_CHANGE:-}"
judged="${RIGID3D_TEST_JUDGE:-}"
if [[ -n "${RIGID3D_TEST_SOURCE:-}$change$judged" ]]; then
	# A source tree of its own, whose fixture folder also holds files that git does not track.
	git -C "$root" ls-files -z render-stream/fixtures/rigid3d render-stream/fixtures/rigid3d-adapter render-stream/receiver \
		render-stream/fixtures/rigid3d-materials \
		render-stream/scripts/lib/rigid3d-checks.ts |
		tar -C "$root" -c --null -T - | tar -x -C "$out/staging"
	git -C "$out/staging" init -q
	git -C "$out/staging" add render-stream
	echo '.godot/' >"$out/staging/.gitignore"
	fixture="$out/staging/render-stream/fixtures/rigid3d"
	for folder in "$fixture" "$fixture-materials"; do
		mkdir "$folder/.godot"
		touch "$folder/.godot/uid_cache.bin" "$folder/untracked.gd"
	done
	cd -- "$out/staging"
else
	ln -s "$root/render-stream" "$out/staging/render-stream"
	cd -- "$root"
fi
root="$out/staging"
legs=(pose)
# "commands" runs whole legs of version 1's scene against stubs, "materials" of the material scene.
whole=false
if [[ "$mode" == commands || "$mode" == materials ]]; then whole=true; read -ra legs <<<"$3"; fi
if [[ "$mode" == materials ]]; then select_scene --scene materials; fi
# RIGID3D_TEST_LEAVE names a kind of process whose launch leaves a child behind, and
# RIGID3D_TEST_HELD runs the real relay between a stub host and a receiver that asks for the texture.
held="${RIGID3D_TEST_HELD:-}"
# A real obstacle for one cleanup step, only in a leg's first attempt.
fault="${RIGID3D_TEST_FAULT:-}"
RIGID3D_MIN_FREE_GB=0
rigid3d_stall_probe+=(--measured 3776528)
source "$script_dir/lib/receiver-engine.sh"
RS_RECEIVER_TEMPLATE=/bin/true
RS_RECEIVER_EDITOR=/bin/true
release=/bin/true
editor=/bin/true
release_hash=test editor_hash=test capture_hash=test receiver_hash=test source_hash=test source_tree=test
start_identity=(test test test test)
pose=0,0,0,0,0,0
extension="$script_dir/run-rigid3d.sh"
receiver_library="$extension"
if [[ -n "$change$judged" ]]; then
	capture_library="$out/capture.so" receiver_library="$out/receiver.so" extension="$out/ext.gdextension"
	echo capture >"$capture_library"
	echo receiver >"$receiver_library"
	echo extension >"$extension"
	mapfile -t start_identity <<<"$(run_identity)"
	source_hash="${start_identity[0]}" capture_hash="${start_identity[1]}" receiver_hash="${start_identity[2]}"
	printf '%s\n' "${start_identity[@]}" >"$out/start-identity"
else
	run_identity() {
		printf '%s\n' "${start_identity[@]}"
		# A hash process that is still running after its output has closed.
		if [[ -n "${RIGID3D_TEST_SLOW_IDENTITY:-}" ]]; then
			exec >&-
			sleep 0.3
		fi
	}
fi
# Change one part of what the run started from, at the moment named after the colon.
change_at() {
	[[ "${change#*:}" == "$1" ]] || return 0
	case "${change%:*}" in
		source) echo '#' >>"$root/render-stream/fixtures/rigid3d/rigid3d.gd" ;;
		capture) echo x >>"$capture_library" ;;
		receiver) echo x >>"$receiver_library" ;;
		extension) echo x >>"$extension" ;;
		lost-capture) rm -f -- "$capture_library" ;;
		lost-source) rm -f -- "$root/render-stream/fixtures/rigid3d/loader.gd" ;;
	esac
}
wait_python=/usr/bin/python3
wait_helper="$script_dir/lib/rigid3d-wait.py"
process_test="$script_dir/lib/rigid3d-process-selftest.py"
relay_script="$process_test"
driver_script="$script_dir/lib/rigid3d-driver.ts"
probe_script="$process_test" reduce_script="$process_test"
if [[ -n "$held" ]]; then relay_script="$script_dir/lib/rigid3d-relay.py"; fi
tsx=(python3 -B "$process_test" --stub-driver)
export RIGID3D_TEST_OUT="$out"
if "$whole"; then exec 9>&1; fi
# RIGID3D_TEST_SWEEP changes the search for processes that outlived their launcher: "stuck"
# cannot signal, "broken" does not run, and "watched" notes each search, checks its order and
# meets processes that vanish.
case "${RIGID3D_TEST_SWEEP:-}" in
	stuck) rigid3d_sweep=(/usr/bin/python3 -B -c 'import signal, sys; signal.pidfd_send_signal = lambda *_: None; exec(sys.stdin.read())') ;;
	broken) rigid3d_sweep=(false) ;;
	watched) rigid3d_sweep=(/usr/bin/python3 -B "$process_test" --stub-search) ;;
esac
window="${RIGID3D_TEST_WINDOW:-}"
# Hold one of the runner's waits open and announce it on fd 9, so a signal arrives inside it.
hold="${RIGID3D_TEST_HOLD:-}"
if [[ -n "$hold" ]]; then
	cat >"$out/wait-python" <<'SH'
#!/usr/bin/env bash
case "$RIGID3D_TEST_HOLD" in
	exit) if [[ "$2" == - && "$4" == 60 ]]; then echo "holding exit" >&9; fi ;;
	row|stopped) if [[ "$*" == *'"event":"closed"'* ]]; then echo "holding $RIGID3D_TEST_HOLD" >&9; fi ;;
	value) if [[ "$*" == *--object* ]]; then echo "holding value" >&9; fi ;;
	end) if [[ "$*" == *--end-after-ready* ]]; then echo "holding end" >&9; fi ;;
esac
exec /usr/bin/python3 "$@"
SH
	cat >"$out/held-command" <<'SH'
#!/usr/bin/env bash
echo "$$" >>"$RIGID3D_TEST_OUT/children"
echo "holding $RIGID3D_TEST_HOLD" >&9
exec sleep "$RIGID3D_TEST_STAND_IN"
SH
	chmod +x "$out/wait-python" "$out/held-command"
	wait_python="$out/wait-python"
	if [[ "$hold" == import ]]; then editor="$out/held-command"; fi
fi
# The material legs' order: every wait with its owner, every control file and the probe.
if [[ "$mode" == materials ]]; then
	cat >"$out/trace-python" <<'SH'
#!/usr/bin/env bash
if [[ "$2" != - ]]; then
	{ printf 'wait'; printf '\x1f%s' "${@:3}"; printf '\n'; } >>"$RIGID3D_TEST_OUT/trace"
	if [[ "${RIGID3D_TEST_LEAVE:-}" == wait && "$*" == *'"event":"drained"'* ]]; then
		sleep "$RIGID3D_TEST_STAND_IN" </dev/null >/dev/null 2>&1 9>&- &
		echo "$!" >"$RIGID3D_TEST_OUT/leftover"
	fi
fi
exec /usr/bin/python3 "$@"
SH
	chmod +x "$out/trace-python"
	wait_python="$out/trace-python"
	touch() {
		if [[ -n "${secret:-}" && "$1" == "$secret"/control/* ]]; then
			printf 'touch\x1f%s\n' "${1##*/}" >>"$out/trace"
		fi
		command touch "$@"
	}
fi
# The stub Godot: runs "${@:2}" with the environment the runner gave this launch, and says which
# mark that carried.
stub_godot() {
	local name="$1"
	shift
	env "${GS_GODOT_ENV[@]}" bash -c 'printf %s "${RIGID3D_PROCESS_MARK:-}" >"$1.part"; mv -- "$1.part" "$1"; shift; exec "$@"' \
		stub "$out/mark-$name" "$@" </dev/null >/dev/null 2>&1 9>&- &
	GS_LAST_GODOT_PID=$!
	local limit=$((SECONDS + RIGID3D_TEST_TIMEOUT))
	until [[ -e "$out/mark-$name" ]]; do
		((SECONDS < limit)) || exit 1
		sleep 0.01
	done
}
# The material legs' launches.
materials_launch() {
	local observation="${4%/godot.log}" name=host
	case "$4" in
		*/receiver/godot.log) name=receiver ;;
		*/receiver-2/godot.log) name=receiver2 ;;
	esac
	if [[ "$name" == host ]]; then
		cp -R -- "$3" "$out/staged-host"
		if [[ -n "$held" ]]; then
			stub_godot host python3 -B "$process_test" --stub-upstream "$secret" "$dir"
		else
			python3 -B "$process_test" --stub-records host "$dir" "$secret"
			stub_godot host python3 -B "$process_test" --stub-wait "$secret/control/finish"
		fi
	elif [[ -n "$held" ]]; then
		stub_godot "$name" python3 -B "$process_test" --stub-holder "$view_port" "$secret/evidence/live-token" "$observation"
	else
		python3 -B "$process_test" --stub-records receiver "$observation"
		if [[ "${observation##*/}" == "${RIGID3D_TEST_BAD_RECEIVER:-none}" ]]; then
			# A receiver that ends with 3 when the leg ends its view.
			rm -f -- "$out/bad-receiver-ready"
			stub_godot "$name" python3 -B -c 'import pathlib, signal, sys
signal.signal(signal.SIGTERM, lambda *_: sys.exit(3))
pathlib.Path(sys.argv[1]).touch()
signal.pause()' "$out/bad-receiver-ready"
			local limit=$((SECONDS + RIGID3D_TEST_TIMEOUT))
			until [[ -e "$out/bad-receiver-ready" ]]; do
				((SECONDS < limit)) || exit 1
				sleep 0.01
			done
		elif [[ "${RIGID3D_TEST_LEAVE:-}" == "$name" ]]; then
			stub_godot "$name" bash -c 'sleep "$RIGID3D_TEST_STAND_IN" </dev/null >/dev/null 2>&1 &
echo "$!" >"$RIGID3D_TEST_OUT/leftover"
exec sleep "$RIGID3D_TEST_STAND_IN"'
			local limit=$((SECONDS + RIGID3D_TEST_TIMEOUT))
			until [[ -s "$out/leftover" ]]; do
				((SECONDS < limit)) || exit 1
				sleep 0.01
			done
		else
			stub_godot "$name" sleep "$RIGID3D_TEST_STAND_IN"
		fi
	fi
	printf '%s\0' "${RENDER_ARGV[@]}" >"$out/actual-$name"
	printf '%s\0' "${GS_GODOT_ENV[@]}" >"$out/env-$name"
	echo "$GS_LAST_GODOT_PID" >"$out/pid-$name"
}
# A helper of cleanup's waits, which are the ones of 5 s, that fails without a deadline: "absent"
# does not start, "error" raises, "killed" dies, and "after-exit" dies only in the wait after
# KILL of the child that TERM did not end, once that child has ended. Each failure lists its PID.
# "unwritable" is no failure of the helper: its stderr takes no byte in the wait after KILL of the
# child the shell cannot end. That wait lists its PID too.
helper="${RIGID3D_TEST_HELPER:-}"
if [[ -n "$helper" ]]; then
	cat >"$out/failing-helper" <<'SH'
#!/usr/bin/env bash
lose() { echo "$1" >>"$RIGID3D_TEST_OUT/lost-helpers"; }
if [[ "$2" == - && "$4" == 5 ]]; then
	case "$RIGID3D_TEST_HELPER" in
		absent) lose "$3"; exit 127 ;;
		error) lose "$3"; exit 1 ;;
		killed) lose "$3"; kill -KILL "$$" ;;
		after-exit)
			read -r survivor _ <"$RIGID3D_TEST_OUT/survivor"
			if [[ "$3" == "$survivor" ]]; then
				if [[ -e "$RIGID3D_TEST_OUT/first-wait" ]]; then
					while [[ -e "/proc/$3" ]] && ! grep -q ') Z ' "/proc/$3/stat"; do sleep 0.05; done
					lose "$3"
					kill -KILL "$$"
				fi
				touch "$RIGID3D_TEST_OUT/first-wait"
			fi ;;
		unwritable)
			read -r survivor _ <"$RIGID3D_TEST_OUT/survivor"
			if [[ "$3" == "$survivor" && "$5" == 75 ]]; then
				lose "$3"
				exec /usr/bin/python3 "$@" 2>/dev/full
			fi ;;
	esac
fi
exec /usr/bin/python3 "$@"
SH
	chmod +x "$out/failing-helper"
	wait_python="$out/failing-helper"
fi
# The waits of a window end by the test's signal. Their limit only ends a hang, so that the window
# stays open until the signal is sent. One that reaches it says so, and its case fails.
window_wait() {
	local ready="${1:-}" deadline
	deadline=$((${EPOCHREALTIME/[.,]/} + RIGID3D_TEST_TIMEOUT * 1000000))
	# A timed read can abandon the cleanup trap if its deadline passes during the trap.
	# Short foreground sleeps let Bash handle a signal without a read deadline.
	while (( ${EPOCHREALTIME/[.,]/} < deadline )); do
		if [[ -n "$ready" && -e "$ready" ]]; then return 0; fi
		sleep 0.05
	done
	: >"$out/window-expired"
}
pause_window() {
	echo "window $window $BASHPID" >&9
	window_wait
}
# RIGID3D_TEST_MESSAGES makes the lock and the display say what the real ones do, the lock from a
# program of its own, which holds after it has spoken.
quiet_acquire() {
	if [[ -z "${RIGID3D_TEST_MESSAGES:-}" ]]; then touch "$out/quiet-held"; return; fi
	bash -c 'echo "quiet.sh: waits" >&2; touch "$1"' _ "$out/quiet-held"
}
# A release that fails keeps its hold.
quiet_release() {
	change_at release
	if [[ "$fault" == release ]]; then return 1; fi
	rm -f -- "$out/quiet-held"
}
# Only the credential search fails, after naming the credential file it was given.
if [[ "$fault" == search ]]; then
	grep() {
		if [[ "$1" == -aFlrZ ]]; then
			echo "${3##*/}" >>"$out/searched"
			return 2
		fi
		command grep "$@"
	}
fi
# The removal of the host's display marker fails in the first attempt only.
if [[ -n "${RIGID3D_TEST_STUCK_MARKER:-}" ]]; then
	rm() {
		if [[ "${*: -1}" == "$dir/host-display/started" && ! -e "$out/attempts" ]]; then return 1; fi
		command rm "$@"
	}
fi
gs_strip_env_args() { GS_STRIP_ARGS=(); }
# RIGID3D_TEST_IMPORT: what the host's import leaves running. "left" is a child that only the
# leg's mark finds, "zombie" one with an ended child that it never collects, and "unreadable" one
# whose environment cannot be read. "other-session" is such a process in a session of its own,
# and "before" one that the runner started before the leg.
if [[ -n "${RIGID3D_TEST_IMPORT:-}" ]]; then
	cat >"$out/leaving-editor" <<'SH'
#!/usr/bin/env bash
# <editor> --headless --path <project> --import
# Start what stays and name it in "stays", once it is as the case needs it.
leave() {
	rm -f -- "$RIGID3D_TEST_OUT/ready"
	"$@" </dev/null >/dev/null 2>&1 9>&- &
	echo "$!" >"$RIGID3D_TEST_OUT/stays"
	local limit=$((SECONDS + RIGID3D_TEST_TIMEOUT))
	until [[ -e "$RIGID3D_TEST_OUT/ready" ]]; do
		((SECONDS < limit)) || exit 1
		sleep 0.05
	done
}
unreadable=(python3 -B -c 'import ctypes, pathlib, sys, time
assert ctypes.CDLL(None).prctl(4, 0, 0, 0, 0) == 0  # PR_SET_DUMPABLE
pathlib.Path(sys.argv[1]).touch()
time.sleep(int(sys.argv[2]))' "$RIGID3D_TEST_OUT/ready" "$RIGID3D_TEST_STAND_IN")
if [[ "$RIGID3D_TEST_IMPORT" == before && "${1:-}" == now ]]; then leave "${unreadable[@]}"; exit 0; fi
[[ "${3:-}" == */host ]] || exit 0
case "$RIGID3D_TEST_IMPORT" in
	left) leave bash -c 'touch "$RIGID3D_TEST_OUT/ready"; exec sleep "$RIGID3D_TEST_STAND_IN"' ;;
	zombie) leave python3 -B -c 'import os, pathlib, sys, time
child = os.fork()
if not child:
    os._exit(0)
os.waitid(os.P_PID, child, os.WEXITED | os.WNOWAIT)
pathlib.Path(sys.argv[1]).touch()
time.sleep(int(sys.argv[2]))' "$RIGID3D_TEST_OUT/ready" "$RIGID3D_TEST_STAND_IN" ;;
	unreadable) leave "${unreadable[@]}" ;;
	other-session) leave setsid "${unreadable[@]}" ;;
esac
SH
	chmod +x "$out/leaving-editor"
	editor="$out/leaving-editor"
	RS_RECEIVER_EDITOR="$editor"
	if [[ "$RIGID3D_TEST_IMPORT" == before ]]; then "$editor" now; fi
fi
# The lingering receiver counts its own end from the end of the wait after KILL, the one that asks
# for the status 75, so that the file says when that wait is over.
if [[ "${RIGID3D_TEST_CHILD:-}" == lingering ]]; then
	eval "real_$(declare -f pidfd_wait)"
	pidfd_wait() {
		if [[ "${3:-}" != 75 ]]; then real_pidfd_wait "$@"; fi
		local status=0
		(real_pidfd_wait "$@") || status=$?
		if ((status == 75)); then : >"$out/last-deadline"; fi
		exit "$status"
	}
fi
# A process that only the test ends, named with its start ticks for the test to find.
survivor_pid=""
record_survivor() {
	survivor_pid="$1"
	echo "$1 $(gs_proc_start_ticks "$1")" >>"$out/survivor"
}
gs_start() {
	if [[ -n "${RIGID3D_TEST_MESSAGES:-}" ]]; then echo "gamescope.sh: compositor ready" >&2; fi
	mkdir -p "$3"
	touch "$3/started"
	local side="${3##*/}"
	if [[ "$fault" == "survivor-${side%-display}" || "$fault" == "late-${side%-display}" ]]; then
		# As the real gs_start launches it: a job of this shell in its own session.
		setsid bash -c 'exec -a gamescope sleep "$RIGID3D_TEST_STAND_IN"' </dev/null >/dev/null 2>&1 9>&- &
		record_survivor "$!"
		echo "$survivor_pid" >"$3/gamescope.pid"
		gs_proc_start_ticks "$survivor_pid" >"$3/gamescope.start-ticks"
	fi
	GS_DISPLAY=test GS_PID=0 GS_SID=0
}
# The real teardown and identity check against a job of the leg's shell. A shell kill that does
# nothing for it stands in for a process SIGKILL cannot end. A late or stubborn one still ends
# from the KILL of stop_child, which for a compositor is after gs_teardown has given up. A
# lingering child takes only the TERM, from which it counts down to its own end.
if [[ "$fault" == survivor-* || "$fault" == late-* || "$fault" == stubborn-* ]]; then
	eval "$(source "$script_dir/lib/gamescope.sh" && declare -f gs_die gs_is_ours gs_proc_cmdline gs_proc_start_ticks)"
	eval "real_$(source "$script_dir/lib/gamescope.sh" && declare -f gs_teardown)"
	GS_PROC_PATTERN=gamescope
	kill() {
		if [[ -n "$survivor_pid" && "${*: -1}" == "$survivor_pid" ]] &&
			! [[ "$fault" != survivor-* && "$1" == -KILL && "${FUNCNAME[1]}" == stop_child ]] &&
			! [[ "${RIGID3D_TEST_CHILD:-}" == lingering && "$1" == -TERM ]]; then
			return 0
		fi
		builtin kill "$@"
	}
fi
# A compositor that survives teardown: the real gs_teardown with every PID taken as its own,
# given a synthetic child of the test to signal.
if [[ "$fault" == teardown-* ]]; then
	eval "$(source "$script_dir/lib/gamescope.sh" && declare -f gs_die)"
	eval "real_$(source "$script_dir/lib/gamescope.sh" && declare -f gs_teardown)"
	gs_is_ours() { true; }
fi
gs_teardown() {
	local side="${1##*/}"
	if [[ "$fault" == "teardown-${side%-display}" ]]; then
		echo "$RIGID3D_TEST_SURVIVOR_PID" >"$1/gamescope.pid"
		real_gs_teardown "$1"
		return
	fi
	if [[ "$fault" == "survivor-${side%-display}" || "$fault" == "late-${side%-display}" ]]; then
		real_gs_teardown "$1"
		return
	fi
	if [[ "$1" == "$dir/receiver-display" && ( "$mode" == teardown || "$mode" == double ) ]]; then
		echo "first teardown $BASHPID"
		# Held until the test has sent what it sends here, or has said that it sends nothing.
		local held_limit=$((SECONDS + RIGID3D_TEST_TIMEOUT))
		until [[ -e "$out/teardown-release" ]]; do
			((SECONDS < held_limit)) || exit 1
			sleep 0.02 || true
		done
	fi
	rm -- "$1/started"; touch "$1/cleaned"
	# The real one ends with a message too.
	echo "gamescope.sh: torn down compositor (was pid 0)" >&2
}
gs_launch_godot() {
	receiver_render_args "$2" "$3" "${@:5}"
	if [[ "$3" == "$secret/host" ]]; then
		change_at launch
		if [[ -n "${RIGID3D_TEST_SOURCE:-}" ]]; then (cd -- "$3" && find . -type f | LC_ALL=C sort) >"$out/host-project"; fi
		if [[ "$mode" == materials ]]; then
			materials_launch "$@"
		elif [[ "$mode" == commands ]]; then
			python3 -B "$process_test" --stub-wait "$secret/control/finish" &
		else
			sleep "$RIGID3D_TEST_STAND_IN" </dev/null >/dev/null 2>&1 &
		fi
		GS_LAST_GODOT_PID=$!
		if [[ "$mode" == substitution ]]; then
			echo '{"status":"listening"}' >"$secret/evidence/live.json"
		elif [[ "$hold" != value && -z "$held" ]]; then
			echo '{"status":"listening","port":1}' >"$secret/evidence/live.json"
		fi
		printf 'test-credential\n' >"$secret/evidence/live-token"
		printf 'test-input-credential\n' >"$secret/evidence/live-track-input-token"
		if [[ -n "$fault" && ! -e "$out/attempts" ]]; then
			case "$fault" in
				private)
					mkdir "$secret/locked"
					touch "$secret/locked/file"
					chmod 500 "$secret/locked"
					;;
				record) mkdir "$dir/leg.json" ;;
				manifest) mkdir "$dir/manifest.sha256" ;;
				scrub|search) cp "$secret/evidence/live-token" "$dir/host/leaked.log" ;;
			esac
		fi
		if [[ "$mode" == commands ]]; then
			{
				printf '%s\n' '{"event":"closed","ok":true}' '{"event":"closed","ok":true}' '{"event":"closed","ok":true}' '{"event":"drained","ok":true}' '{"event":"selected","version":4,"seq":4}'
				printf '{"event":"state","cause":"invalidate-%s"}\n' "${leg#invalid-}"
				for _ in {1..30}; do echo '{"event":"refused"}'; done
				printf '%s\n' '{"event":"state","cause":"restore"}' '{"event":"refused"}' '{"event":"state","cause":"register"}' '{"event":"sample"}'
			} >"$dir/host/host.jsonl"
			if [[ "$hold" == row || "$hold" == stopped ]]; then : >"$dir/host/host.jsonl"; fi
		fi
	elif [[ "$mode" == materials ]]; then
		materials_launch "$@"
	elif [[ "$mode" == direct ]]; then
		false &
		GS_LAST_GODOT_PID=$!
	elif [[ "$mode" == commands ]]; then
		local observation="${4%/godot.log}"
		{
			echo '{"event":"policies"}'
			for seq in {1..10}; do printf '{"event":"ready","seq":%d,"generation":2}\n' "$seq"; done
			if [[ "$hold" == end ]]; then echo '{"event":"policies"}'; fi
		} >"$observation/observations.jsonl"
		local stub="$leg/$hold"
		# Only the first attempt's receiver lingers: once cleanup has begun to stop it, it ends 2 s
		# after the deadline of the wait after KILL.
		if [[ "${RIGID3D_TEST_CHILD:-}" == lingering && ! -e "$out/attempts" ]]; then stub=lingering; fi
		case "$stub" in
			lingering)
				python3 -B -c 'import pathlib, signal, sys, time
def end(*_):
    limit = time.monotonic() + int(sys.argv[3])
    while not pathlib.Path(sys.argv[2]).exists() and time.monotonic() < limit:
        time.sleep(0.05)
    time.sleep(2)
    sys.exit(0)
signal.signal(signal.SIGTERM, end)
pathlib.Path(sys.argv[1]).touch()
signal.pause()' "$out/lingering-ready" "$out/last-deadline" "$RIGID3D_TEST_STAND_IN" </dev/null >/dev/null 2>&1 9>&- & ;;
			unarmed-peer/exit) sleep "$RIGID3D_TEST_STAND_IN" </dev/null >/dev/null 2>&1 & ;;
			fault-submit/*|fault-draw/*|fault-malformed/*|fault-disconnect/*|late-ack-*|unarmed-peer/*) (exit 3) & ;;
			*) sleep "$RIGID3D_TEST_STAND_IN" </dev/null >/dev/null 2>&1 & ;;
		esac
		GS_LAST_GODOT_PID=$!
		if [[ "$stub" == lingering ]]; then
			# A TERM before the handler is installed would end it at once.
			local ready_limit=$((SECONDS + RIGID3D_TEST_TIMEOUT))
			until [[ -e "$out/lingering-ready" ]]; do
				((SECONDS < ready_limit)) || exit 1
				sleep 0.05
			done
			record_survivor "$GS_LAST_GODOT_PID"
		fi
		# The receiver-stop waiter can be interrupted while its receiver is stopped.
		if [[ "$hold" == stopped ]]; then kill -STOP "$GS_LAST_GODOT_PID"; fi
	else
		if [[ "${RIGID3D_TEST_CHILD:-}" == threaded ]]; then
			# The main thread leaves by the exit system call of one thread while another
			# sleeps: /proc shows Z, but the process has not ended.
			python3 -B -c 'import ctypes, platform, sys, threading, time
threading.Thread(target=time.sleep, args=(int(sys.argv[1]),)).start()
ctypes.CDLL(None).syscall({"x86_64": 60, "aarch64": 93}[platform.machine()], 0)' \
				"$RIGID3D_TEST_STAND_IN" </dev/null >/dev/null 2>&1 9>&- &
			GS_LAST_GODOT_PID=$!
			local state_limit=$((SECONDS + RIGID3D_TEST_TIMEOUT))
			until grep -q ') Z ' "/proc/$GS_LAST_GODOT_PID/stat"; do
				((SECONDS < state_limit)) || exit 1
				sleep 0.05
			done
		else
			sleep "$RIGID3D_TEST_STAND_IN" </dev/null >/dev/null 2>&1 &
			GS_LAST_GODOT_PID=$!
		fi
		if [[ "$fault" == *-child ]]; then record_survivor "$GS_LAST_GODOT_PID"; fi
		echo '{"event":"policies"}' >"$dir/receiver/observations.jsonl"
	fi
	if [[ "$mode" == commands ]]; then
		local name=host
		case "$4" in
			*/receiver/godot.log) name=receiver ;;
			*/receiver-2/godot.log) name=receiver2 ;;
		esac
		printf '%s\0' "${RENDER_ARGV[@]}" >"$out/actual-$name"
	fi
	echo "$GS_LAST_GODOT_PID" >>"$out/children"
	# The signals that a program started by the leg ignores, which grep reads about itself.
	grep SigIgn /proc/self/status >>"$out/launched-ignores" || true
	if [[ "$mode" == commands && "$window" == "$name" ]]; then pause_window; fi
	if [[ "$window" == parent && "$name" == host ]]; then
		: >"$out/parent-ready"
		window_wait
	fi
}
gs_verify_display_ownership() {
	if [[ "$5" == "$dir/receiver/display-ownership.json" ]]; then
		if [[ "$mode" == nested || "$mode" == teardown ]]; then
			fail_nested() { false; }
			fail_nested
		elif [[ "$mode" == earlier ]]; then
			return 3
		elif [[ "$mode" == term || "$mode" == double ]]; then
			echo "ready for TERM $BASHPID"
			wait "$receiver_pid"
		fi
	fi
}
if [[ -n "$window" ]]; then
	parent_pid=$BASHPID
	window_reached=false
	window_debug() {
		if "$window_reached"; then return; fi
		if [[ "$BASHPID" == "$parent_pid" ]]; then
			if [[ "$window" == parent && "$1" == 'leg_pid=$!' ]]; then
				window_reached=true
				window_wait "$out/parent-ready"
				pause_window
			fi
			return
		fi
		local reached=false
		case "$window" in
			offset)
				if [[ "$1" == 'mkdir -- "$dir"' ]]; then
					window_reached=true
					: >"$out/traps-installed"
				fi ;;
			exit) [[ "$2" == cleanup ]] && reached=true ;;
			empty-secret) [[ -n "${dir:-}" && -d "$dir" && -z "${secret:-}" ]] && reached=true ;;
			private) [[ -n "${secret:-}" && -d "$secret" && ! -d "$secret/evidence" ]] && reached=true ;;
			relay) [[ "$1" == 'relay_pid=$!' ]] && reached=true ;;
			driver|driver2) [[ "$1" == 'printf -v "${name}_pid" '\''%s'\'' "$!"' && "${name:-}" == "$window" ]] && reached=true ;;
		esac
		if "$reached"; then
			window_reached=true
			if [[ "$window" == relay || "$window" == driver* ]]; then echo "$!" >>"$out/children"; fi
			pause_window
		fi
	}
	set -T
	trap 'window_debug "$BASH_COMMAND" "${FUNCNAME[0]:-}"' DEBUG
fi
# The whole judge stage, with a stub judge and legs that only leave a record. RIGID3D_TEST_CHANGED
# names legs whose record says that they changed. The judge is changed after the leg that
# RIGID3D_TEST_BETWEEN names is judged, or by the judge of the leg that RIGID3D_TEST_DURING or
# RIGID3D_TEST_INTERRUPT names; the latter also sends the runner TERM. The judge of the leg that
# RIGID3D_TEST_AWAIT names waits until the test has made the file "resume". The change is undone after
# the leg that RIGID3D_TEST_UNDO names.
if [[ -n "$judged" ]]; then
	read -ra legs <<<"$judged"
	checks_script="$root/render-stream/scripts/lib/rigid3d-checks.ts"
	cat >"$out/stub-judge" <<'SH'
#!/usr/bin/env bash
# <checks script> check [--scene materials] <leg> <folder>
if [[ "$3" == --scene ]]; then set -- "$1" "$2" "${@:5}"; fi
echo "$3" >>"$RIGID3D_TEST_OUT/judged"
echo '{"verdict":"pass"}' >"$4/check.json"
echo "pass records: stub"
if [[ "$3" == "${RIGID3D_TEST_DURING:-}" ]]; then echo '#' >>"$1"; fi
if [[ "$3" == "${RIGID3D_TEST_AWAIT:-}" ]]; then
	echo "holding judge" >&9
	limit=$((SECONDS + RIGID3D_TEST_TIMEOUT))
	until [[ -e "$RIGID3D_TEST_OUT/resume" ]]; do
		((SECONDS < limit)) || exit 1
		sleep 0.05
	done
fi
# A judge that stays, with a child of its own. RIGID3D_TEST_DEAF makes both ignore signals.
if [[ "$3" == "${RIGID3D_TEST_HANG:-}" ]]; then
	if [[ -n "${RIGID3D_TEST_DEAF:-}" ]]; then trap '' HUP INT TERM; fi
	sleep "$RIGID3D_TEST_STAND_IN" </dev/null >/dev/null 2>&1 9>&- &
	echo "$$ $!" >>"$RIGID3D_TEST_OUT/children"
	echo "holding judge" >&9
	wait
fi
if [[ "$3" == "${RIGID3D_TEST_INTERRUPT:-}" ]]; then
	echo '#' >>"$1"
	# The case's time for the runner starts here, however long the run took to get this far.
	echo "judge sends TERM" >&9
	kill -TERM "$PPID"
	exec sleep "$RIGID3D_TEST_STAND_IN"
fi
SH
	chmod +x "$out/stub-judge"
	tsx=("$out/stub-judge")
	prepare_run() { :; }
	run_leg() {
		mkdir -- "$out/$1"
		if [[ " ${RIGID3D_TEST_CHANGED:-} " == *" $1 "* ]]; then
			echo '{"changed_during_run":["source"]}' >"$out/$1/leg.json"
		else
			echo '{}' >"$out/$1/leg.json"
		fi
	}
	manifest() {
		if [[ "${1##*/}" == "${RIGID3D_TEST_BETWEEN:-}" ]]; then echo '#' >>"$checks_script"; fi
		if [[ "${1##*/}" == "${RIGID3D_TEST_UNDO:-}" ]]; then git -C "$root" checkout -q -- "$checks_script"; fi
	}
	main
fi
# main with its arguments parsed, stubbed legs and a judge that prints its command.
if [[ "$mode" == judge ]]; then
	prepare_run() { select_scene "$@"; legs=(direct delay); }
	run_leg() { mkdir -- "$out/$1"; }
	tsx=(printf '%s\n')
	checks_script=checks
	main "${@:3}"
fi
# The judge runs in the parent shell, after legs that here only create their directory.
if [[ "$hold" == judge ]]; then
	prepare_run() { :; }
	run_leg() { mkdir -- "$out/$1"; }
	tsx=("$out/held-command")
	checks_script=unused
	main
fi
run_rigid3d_legs
exit "$result"

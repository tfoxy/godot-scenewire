#!/usr/bin/env bash
# Self-test of quiet's rig CPU-pool composition using private rig state and a private
# default lock under XDG_RUNTIME_DIR. No machine-wide resources are acquired.
# Usage: bash self-test-quiet-rig.sh [--out DIR]
set -uo pipefail
if ! command -v rig >/dev/null 2>&1; then
	echo "SKIP self-test-quiet-rig: rig not installed"
	exit 0
fi
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
Q="$SCRIPT_DIR/lib/quiet.sh"
OUT=""
if [ "${1:-}" = --out ]; then OUT="$2"; fi
[ -n "$OUT" ] || OUT="$(mktemp -d "${TMPDIR:-/tmp}/self-test-quiet-rig.XXXXXX")"
mkdir -p "$OUT"
OUT="$(realpath "$OUT")"
PASSES=0 FAILS=0
check() {
	local name="$1"
	shift
	if "$@"; then
		PASSES=$((PASSES + 1))
		echo "PASS $name"
	else
		FAILS=$((FAILS + 1))
		echo "FAIL $name"
	fi
}
# quiet_release when `rig release` fails: success only if rig answers that the hold is gone.
quiet_rig_release_cases() {
	local mode want real_rig
	real_rig="$(command -v rig)"
	mkdir -p "$OUT/rig-release-bin"
	cat >"$OUT/rig-release-bin/rig" <<'SH'
#!/usr/bin/env bash
case "$GSW_TEST_RELEASE:$1" in
reported:release) "$GSW_TEST_REAL_RIG" "$@" && exit 9 ;;
kept:release | blind:release) exit 9 ;;
blind:status) echo '{"holders":[]}' && exit 1 ;;
esac
exec "$GSW_TEST_REAL_RIG" "$@"
SH
	chmod +x "$OUT/rig-release-bin/rig"
	cat >"$OUT/rig-release.sh" <<'SH'
source "$1"
out="$2" mode="$3"
export QUIET_LOG="$out/rig-release-$mode.jsonl"
quiet_acquire exclusive "release-$mode"
hold="$QUIET__RIG_HOLD"
[ "$mode" != dropped ] || rig release --hold "$hold"
export PATH="$out/rig-release-bin:$PATH" GSW_TEST_RELEASE="$mode"
rc=0
quiet_release || rc=$?
printf '%s %s %s\n' "$rc" "$QUIET__DEPTH" "${QUIET__RIG_HOLD:-none}" >"$out/rig-release-$mode.result"
GSW_TEST_RELEASE=normal
rig status --json >"$out/rig-release-$mode.status"
[ -z "$QUIET__RIG_HOLD" ] || rig release --hold "$hold"
SH
	for mode in normal reported dropped kept blind; do
		GSW_TEST_REAL_RIG="$real_rig" GSW_TEST_RELEASE=normal timeout 20 \
			bash "$OUT/rig-release.sh" "$Q" "$OUT" "$mode" >"$OUT/rig-release-$mode.log" 2>&1
		case "$mode" in kept | blind) want=held ;; *) want=released ;; esac
		check "rig release: $mode leaves the hold $want and reports it" python3 - "$OUT" "$mode" "$want" <<'PY'
from pathlib import Path
import json, sys
p, mode, want = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
rc, depth, hold = (p / f'rig-release-{mode}.result').read_text().split()
owners = [h['owner'] for h in json.loads((p / f'rig-release-{mode}.status').read_text())['holders']]
events = [e['event'] for e in map(json.loads, (p / f'rig-release-{mode}.jsonl').read_text().splitlines())]
if want == 'released':
    assert (rc, depth, hold) == ('0', '0', 'none'), (rc, depth, hold)
    assert f'gsw:release-{mode}' not in owners, owners
    assert events == ['acquire', 'release'], events
else:
    # rig's own status is kept, and the hold stays this shell's to release.
    assert (rc, depth) == ('9', '1') and hold != 'none', (rc, depth, hold)
    assert f'gsw:release-{mode}' in owners, owners
    assert events == ['acquire'], events
PY
	done
}
quiet_rig_pool_cases() (
	unset GSW_QUIET_DIR GSW_QUIET_LOCK RS_QUIET_LOCK_DIR GSW_QUIET_WAIT_BUDGET_S GSW_QUIET_WAIT_LEDGER
	export XDG_RUNTIME_DIR="$OUT/rig-pool-runtime" GSW_QUIET_VIA_RIG=1 GSW_QUIET_SHARE_MAX_S=0
	export RIG_STATE_DIR="$OUT/rig-pool-state" RIG_CONFIG_DIR="$OUT/rig-pool-config" RIG_LEDGER="$OUT/rig-pool-ledger.jsonl"
	export XDG_STATE_HOME="$OUT/rig-pool-xdg-state"
	unset RIG_HOLD_ID RIG_HOLD_PID RIG_OWNER RIG_EXEC_HELD
	export QUIET_LOG="$OUT/rig-pool.jsonl"
	mkdir -p "$XDG_RUNTIME_DIR" "$RIG_STATE_DIR" "$RIG_CONFIG_DIR"
	chmod 700 "$RIG_STATE_DIR"
	cat >"$RIG_CONFIG_DIR/adapters.toml" <<TOML
[adapters.gsw-quiet]
kind = "command"
command = "$SCRIPT_DIR/lib/rig-quiet-adapter.sh"
[adapters.non-quiet]
kind = "flock"
path = "$OUT/non-quiet.lock"
TOML
	cat >"$RIG_CONFIG_DIR/pools.toml" <<'TOML'
[pools.cpu]
capacity = 2
[pools.mem]
capacity = 8192
TOML
	# Commands are tiny probes: preserve rig's admission path without a systemd scope.
	mkdir -p "$OUT/rig-pool-bin"
	cat >"$OUT/rig-pool-bin/systemd-run" <<'SH'
#!/usr/bin/env bash
while [ "$#" -gt 0 ] && [ "$1" != -- ]; do shift; done
shift
exec "$@"
SH
	chmod +x "$OUT/rig-pool-bin/systemd-run"
	export RIG_SYSTEMD_RUN="$OUT/rig-pool-bin/systemd-run"
	local holder="" job="" n rc=0
	trap '[ -z "$holder" ] || kill "$holder" 2>/dev/null; [ -z "$job" ] || kill "$job" 2>/dev/null; wait 2>/dev/null || true' EXIT
	# Detached from the exclusive owner: this job must queue, never nest.
	bash -c 'while [ ! -f "$1/start-job" ]; do sleep .02; done; exec rig exec --cpu 1 --mem 64M --timeout 15s -- bash -c '\''touch "$1/job-ran"; sleep .1'\'' _ "$1"' _ "$OUT" >"$OUT/rig-pool-job.log" 2>&1 &
	job=$!
	cat >"$OUT/rig-pool-holder.sh" <<'SH'
source "$1"
quiet_acquire exclusive pool-exclusive
printf '%s\n' "$BASHPID" >"$2/rig-pool-owner"
rig status --json >"$2/rig-pool-status.json"
GSW_QUIET_WAIT_BUDGET_S=invalid timeout 5 bash "$1" exclusive --label pool-nested -- rig status --json >"$2/rig-pool-nested.json" || exit $?
timeout 5 bash "$1" shared --label pool-nested-shared -- true || exit $?
touch "$2/holder-ready"
while [ ! -f "$2/release-holder" ]; do sleep .02; done
quiet_release
rig status --json >"$2/rig-pool-after.json"
SH
	timeout 20 bash "$OUT/rig-pool-holder.sh" "$Q" "$OUT" >"$OUT/rig-pool-holder.log" 2>&1 &
	holder=$!
	for n in $(seq 1 250); do [ ! -f "$OUT/holder-ready" ] || break; sleep .02; done
	check "rig pool: exclusive takes one all-or-nothing cpu and quiet hold" python3 - "$OUT/rig-pool-status.json" "$OUT/rig-pool-owner" <<'PY'
import json, sys
h, = json.load(open(sys.argv[1]))['holders']
assert h['owner'] == 'gsw:pool-exclusive', h
assert h['pid'] == int(open(sys.argv[2]).read()), h
assert sorted((r['name'], r['mode']) for r in h['resources']) == [('ext:gsw-quiet', 'exclusive'), ('pool:cpu', 'exclusive')], h
PY
	check "rig pool: nested exclusive adds no hold and returns" python3 - "$OUT/rig-pool-status.json" "$OUT/rig-pool-nested.json" <<'PY'
import json, sys
a, = json.load(open(sys.argv[1]))['holders']
b, = json.load(open(sys.argv[2]))['holders']
assert a['id'] == b['id']
PY
	touch "$OUT/start-job"
	for n in $(seq 1 100); do
		rig status --json >"$OUT/rig-pool-queued.json"
		python3 -c 'import json,sys; sys.exit(not json.load(open(sys.argv[1]))["requests"])' "$OUT/rig-pool-queued.json" && break
		sleep .02
	done
	check "rig pool: unrelated exec queues while exclusive holds" bash -c '[ ! -f "$1/job-ran" ] && python3 -c '\''import json,sys; assert json.load(open(sys.argv[1]))["requests"]'\'' "$1/rig-pool-queued.json"' _ "$OUT"
	GSW_QUIET_WAIT_BUDGET_S=0.2 GSW_QUIET_WAIT_LEDGER="$OUT/rig-timeout-ledger" timeout 5 bash "$Q" exclusive --label pool-timeout -- touch "$OUT/timed-out-command" >"$OUT/rig-timeout.log" 2>&1
	rc=$?
	check "rig pool: queue timeout exits 75, exhausts budget and skips command" bash -c '[ "$1" = 75 ] && [ -f "$2/rig-timeout-ledger.exhausted" ] && [ ! -f "$2/timed-out-command" ]' _ "$rc" "$OUT"
	local entry label ledger
	for entry in library cli; do
		label="pool-timeout-$entry"
		ledger="$OUT/rig-timeout-$entry-ledger"
		if [ "$entry" = library ]; then
			GSW_QUIET_WAIT_BUDGET_S=0.2 GSW_QUIET_WAIT_LEDGER="$ledger" timeout 5 bash -c \
				'source "$1"; quiet_run shared "$3" -- touch "$2/timed-out-$3"' _ "$Q" "$OUT" "$label" >"$OUT/$label.log" 2>&1
		else
			GSW_QUIET_WAIT_BUDGET_S=0.2 GSW_QUIET_WAIT_LEDGER="$ledger" timeout 5 bash "$Q" shared --label "$label" -- \
				touch "$OUT/timed-out-$label" >"$OUT/$label.log" 2>&1
		fi
		rc=$?
		check "rig pool: $entry shared queue timeout exhausts budget and skips command" bash -c \
			'[ "$1" = 75 ] && [ -f "$2.exhausted" ] && [ ! -f "$3/timed-out-$4" ]' _ "$rc" "$ledger" "$OUT" "$label"
		check "rig pool: $entry shared queue timeout logs wait-budget" python3 - "$QUIET_LOG" "$XDG_RUNTIME_DIR/godot-scene-web/quiet.lock.events.log" "$label" <<'PY'
import json, sys
for name in sys.argv[1:3]:
    events = [json.loads(line) for line in open(name)]
    assert any(e['event'] == 'wait-budget' and e.get('label') == sys.argv[3] for e in events), name
PY
		# A fresh 30-second budget still cannot reuse an exhausted ledger. The guard
		# expires first if a regression queues again rather than checking the sentinel.
		GSW_QUIET_WAIT_BUDGET_S=30 GSW_QUIET_WAIT_LEDGER="$ledger" timeout 3 bash "$Q" exclusive --label "$label-followup" -- \
			touch "$OUT/followup-$label" >"$OUT/$label-followup.log" 2>&1
		check "rig pool: $entry exhausted ledger rejects follow-up immediately" test "$?" = 75
	done
	# A different runner can spend the cumulative budget while this one is queued.
	for entry in exclusive shared; do
		check "rig pool: queued $entry observes cumulative exhaustion promptly" python3 - "$Q" "$OUT" "$entry" <<'PY'
from pathlib import Path
import json, os, subprocess, sys, time
q, out, mode = sys.argv[1:]
p = Path(out)
label = 'pool-cumulative-' + mode
ledger = p / (label + '.ledger')
ran = p / (label + '.ran')
env = dict(os.environ, GSW_QUIET_WAIT_BUDGET_S='10', GSW_QUIET_WAIT_LEDGER=str(ledger))
with (p / (label + '.log')).open('w') as log:
    start = time.monotonic()
    proc = subprocess.Popen(['bash', q, mode, '--label', label, '--', 'touch', str(ran)], env=env, stdout=log, stderr=log)
    try:
        deadline = start + 2
        while time.monotonic() < deadline:
            state = json.loads(subprocess.check_output(['rig', 'status', '--json']))
            if any(r.get('owner') == 'gsw:' + label for r in state['requests']):
                break
            time.sleep(.02)
        else:
            raise AssertionError('runner never queued')
        time.sleep(.5)
        target = ledger if mode == 'exclusive' else Path(str(ledger) + '.exhausted')
        target.write_text('20\n')
        rc = proc.wait(timeout=max(.1, start + 2.5 - time.monotonic()))
        elapsed = time.monotonic() - start
        (p / (label + '.result.json')).write_text(json.dumps(dict(rc=rc, elapsed_s=elapsed)))
        assert rc == 75, rc
        assert not ran.exists(), ran
        assert Path(str(ledger) + '.exhausted').exists()
        state = json.loads(subprocess.check_output(['rig', 'status', '--json']))
        assert not any(h.get('owner') == 'gsw:' + label for h in state['holders'] + state['requests']), state
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=5)
PY
	done
	rc=0
	touch "$OUT/release-holder"
	wait "$holder" || rc=$?
	holder=""
	check "rig pool: exclusive releases successfully" test "$rc" = 0
	rc=0; wait "$job" || rc=$?; job=""
	check "rig pool: unrelated exec runs after release" bash -c '[ "$1" = 0 ] && [ -f "$2/job-ran" ]' _ "$rc" "$OUT"

	# The rig wait runs in the sourcing shell; the caller's own signal handlers must survive it.
	timeout 10 bash -c '
		source "$1"
		trap "echo caller-term >>\"$2/traps-ran\"" TERM
		trap "" INT
		quiet_acquire exclusive keep-traps || exit $?
		quiet_release || exit $?
		trap -p TERM INT >"$2/traps-after"
		kill -TERM "$BASHPID"' _ "$Q" "$OUT" >"$OUT/rig-traps.log" 2>&1
	check "rig pool: exclusive acquire keeps the caller's signal handlers" bash -c \
		'grep -q "caller-term" "$1/traps-after" && grep -q "SIGINT" "$1/traps-after" && grep -qx caller-term "$1/traps-ran"' _ "$OUT"

	timeout 10 rig with exclusive:ext:non-quiet --owner non-quiet-outer -- bash -c '
		source "$1"
		outer="$RIG_HOLD_ID"
		quiet_acquire exclusive pool-under-with
		rig status --json >"$2/rig-under-with.json"
		quiet_release || exit $?
		rig status --json >"$2/rig-under-with-after.json"
		[ "$RIG_HOLD_ID" = "$outer" ]' _ "$Q" "$OUT" >"$OUT/rig-under-with.log" 2>&1
	check "rig pool: exclusive under a non-quiet rig hold returns successfully" test "$?" = 0
	check "rig pool: exclusive takes a separate hold and releases only its own" python3 - "$OUT" <<'PY'
from pathlib import Path
import json, sys
p = Path(sys.argv[1])
holds = json.loads((p / 'rig-under-with.json').read_text())['holders']
assert len(holds) == 2, holds
outer, = [h for h in holds if h['owner'] == 'non-quiet-outer']
quiet, = [h for h in holds if h['owner'] == 'gsw:pool-under-with']
assert {r['name'] for r in outer['resources']} == {'ext:non-quiet'}, outer
assert sorted((r['name'], r['mode']) for r in quiet['resources']) == [('ext:gsw-quiet', 'exclusive'), ('pool:cpu', 'exclusive')], quiet
after, = json.loads((p / 'rig-under-with-after.json').read_text())['holders']
assert after['id'] == outer['id'], after
PY
	GSW_QUIET_WAIT_BUDGET_S=30 timeout 5 rig exec --cpu 1 --mem 64M --timeout 5s -- \
		bash "$Q" exclusive --label pool-under-exec -- touch "$OUT/under-exec-command" >"$OUT/rig-under-exec.log" 2>&1
	rc=$?
	check "rig pool: exclusive under rig exec fails before queueing on its ancestor" python3 - "$rc" "$OUT" "$RIG_LEDGER" <<'PY'
from pathlib import Path
import json, sys
p = Path(sys.argv[2])
assert int(sys.argv[1]) not in (0, 75, 124), sys.argv[1]
assert 'cannot acquire exclusive under rig exec: ancestor holds the cpu pool' in (p / 'rig-under-exec.log').read_text()
assert not (p / 'under-exec-command').exists()
assert not any(e.get('owner') == 'gsw:pool-under-exec' for e in map(json.loads, open(sys.argv[3])))
PY

	check "rig pool: exclusive under rig with pool fails before queueing" python3 - "$Q" "$OUT" "$RIG_LEDGER" <<'PY'
from pathlib import Path
import json, os, subprocess, sys, time
q, out, ledger = sys.argv[1:]
p = Path(out)
start = time.monotonic()
proc = subprocess.run(['timeout', '10', 'rig', 'with', 'shared:pool:cpu=1', '--owner', 'pool-outer', '--',
                       'bash', q, 'exclusive', '--label', 'pool-under-pool-with', '--', 'touch', str(p / 'under-pool-with-command')],
                      env=dict(os.environ, GSW_QUIET_WAIT_BUDGET_S='30'), capture_output=True, text=True)
elapsed = time.monotonic() - start
(p / 'rig-under-pool-with.log').write_text(proc.stdout + proc.stderr)
(p / 'rig-under-pool-with.result.json').write_text(json.dumps(dict(rc=proc.returncode, elapsed_s=elapsed)))
assert proc.returncode == 2, proc.returncode
assert elapsed < 3, elapsed
assert 'cannot acquire exclusive under rig hold: ancestor holds the cpu pool' in proc.stderr, proc.stderr
assert not (p / 'under-pool-with-command').exists()
assert not any(e.get('owner') == 'gsw:pool-under-pool-with' for e in map(json.loads, open(ledger)))
PY

	# A pool-only parent makes rig exec skip the optional extension. Both quiet entry
	# points must still wait for the ordinary exclusive flock before running anything.
	for entry in cli library; do
		check "rig pool: $entry shared under a pool-only ancestor keeps the quiet lock" python3 - "$Q" "$OUT" "$entry" <<'PY'
from pathlib import Path
import json, os, subprocess, sys, time
q, out, entry = sys.argv[1:]
p = Path(out)
ready = p / ('uncovered-' + entry + '.ready')
released = p / ('uncovered-' + entry + '.released')
ran = p / ('uncovered-' + entry + '.ran')
exclusive = 'from pathlib import Path; import sys,time; Path(sys.argv[1]).touch(); time.sleep(2); Path(sys.argv[2]).write_text(str(time.time()))'
command = 'from pathlib import Path; import sys,time; Path(sys.argv[1]).write_text(str(time.time())); sys.exit(23)'
with (p / ('uncovered-' + entry + '.log')).open('w') as log:
    holder = subprocess.Popen(['bash', q, 'exclusive', '--label', 'uncovered-holder-' + entry, '--',
                               'python3', '-c', exclusive, str(ready), str(released)],
                              env=dict(os.environ, GSW_QUIET_VIA_RIG='0'), stdout=log, stderr=log)
    try:
        deadline = time.monotonic() + 5
        while not ready.exists() and holder.poll() is None and time.monotonic() < deadline:
            time.sleep(.02)
        assert ready.exists(), 'exclusive never acquired'
        label = 'pool-uncovered-' + entry
        if entry == 'cli':
            child = ['bash', q, 'shared', '--label', label, '--']
        else:
            child = ['bash', '-c', 'source "$1"; shift; quiet_run shared "$1" -- "${@:2}"', '_', q, label]
        proc = subprocess.run(['rig', 'exec', '--cpu', '1', '--mem', '64M', '--'] + child +
                              ['python3', '-c', command, str(ran)], stdout=log, stderr=log, timeout=8)
        assert proc.returncode == 23, proc.returncode
        assert released.exists(), 'OVERLAP: shared ran while exclusive held'
        assert float(ran.read_text()) >= float(released.read_text()), (ran.read_text(), released.read_text())
        assert holder.wait(timeout=5) == 0
        release, = [e for e in map(json.loads, open(os.environ['QUIET_LOG']))
                    if e.get('label') == 'uncovered-holder-' + entry and e['event'] == 'release']
        assert float(ran.read_text()) >= release['t'], (ran.read_text(), release)
    finally:
        if holder.poll() is None:
            holder.terminate()
            holder.wait(timeout=5)
PY
	done

	bash -c 'source "$1"; quiet_run shared pool-shared -- bash -c '\''rig status --json >"$1/rig-pool-shared.json"; exit 23'\'' _ "$2"' _ "$Q" "$OUT"
	rc=$?
	check "rig pool: quiet_run shared preserves command rc" test "$rc" = 23
	check "rig pool: quiet_run shared uses an exec hold" python3 - "$OUT/rig-pool-shared.json" <<'PY'
import json, sys
h, = json.load(open(sys.argv[1]))['holders']
assert h['exec'] and h['owner'] == 'gsw:pool-shared', h
assert {r['name'] for r in h['resources']} == {'pool:cpu', 'pool:mem', 'ext:gsw-quiet'}, h
PY
	# A shell function must keep the caller's unexported variables and shell state.
	bash -c 'source "$1"; private_value=unexported; result=before
		some_function() {
			result="$private_value"
			rig status --json >"$2/rig-pool-function.json"
			return 29
		}
		quiet_run shared pool-function -- some_function "$1" "$2"
		rc=$?
		printf "%s\n" "$result" >"$2/rig-pool-function-result"
		exit "$rc"' _ "$Q" "$OUT"
	rc=$?
	check "rig pool: function keeps unexported state and command rc" bash -c \
		'[ "$1" = 29 ] && [ "$(cat "$2/rig-pool-function-result")" = unexported ]' _ "$rc" "$OUT"
	check "rig pool: shell function stays on the in-process shared path" python3 - "$OUT/rig-pool-function.json" <<'PYTEST'
import json, sys
assert not json.load(open(sys.argv[1]))['holders']
PYTEST
	bash -c 'source "$1"; result=before; quiet_run shared pool-builtin -- read -r result <<<after; [ "$result" = after ]' _ "$Q"
	check "rig pool: builtin keeps caller shell state" test "$?" = 0
	GSW_QUIET_VIA_RIG=0 bash "$Q" exclusive --label pool-disabled -- rig status --json >"$OUT/rig-pool-disabled.json"
	check "rig pool: explicit opt-out uses only the old quiet hold" python3 - "$OUT/rig-pool-disabled.json" <<'PY'
import json, sys
assert not json.load(open(sys.argv[1]))['holders']
PY
	RS_QUIET_LOCK_DIR="$OUT/rig-private-lock" bash "$Q" exclusive -- rig status --json >"$OUT/rig-pool-private.json"
	check "rig pool: private lock bypasses rig" python3 - "$OUT/rig-pool-private.json" <<'PY'
import json, sys
assert not json.load(open(sys.argv[1]))['holders']
PY
	bash "$Q" shared --label pool-cli -- rig status --json >"$OUT/rig-pool-cli.json"
	check "rig pool: shared CLI uses an exec hold" python3 - "$OUT/rig-pool-cli.json" <<'PY'
import json, sys
h, = json.load(open(sys.argv[1]))['holders']
assert h['exec'] and h['owner'] == 'gsw:pool-cli', h
PY
	bash -c 'source "$1"; quiet_acquire shared in-process-shared; rig status --json >"$2/rig-in-process.json"; quiet_acquire exclusive upgrade; quiet_release; rig status --json >"$2/rig-upgrade.json"; quiet_release; rig status --json >"$2/rig-upgrade-after.json"' _ "$Q" "$OUT"
	check "rig pool: in-process shared is unchanged; upgrade releases shared before rig" python3 - "$OUT" <<'PY'
from pathlib import Path
import json, sys
p = Path(sys.argv[1])
assert not json.loads((p / 'rig-in-process.json').read_text())['holders']
h, = json.loads((p / 'rig-upgrade.json').read_text())['holders']
assert {r['name'] for r in h['resources']} == {'pool:cpu', 'ext:gsw-quiet'}, h
assert not json.loads((p / 'rig-upgrade-after.json').read_text())['holders']
PY
	GSW_QUIET_WAIT_BUDGET_S=1 GSW_QUIET_WAIT_LEDGER="$OUT/rig-spent-ledger" bash -c 'echo 2 >"$GSW_QUIET_WAIT_LEDGER"; exec bash "$1" exclusive --label pool-spent -- touch "$2/spent-command"' _ "$Q" "$OUT" >"$OUT/rig-spent.log" 2>&1
	rc=$?
	check "rig pool: prior cumulative wait prevents acquisition" bash -c '[ "$1" = 75 ] && [ ! -f "$2/spent-command" ]' _ "$rc" "$OUT"
	# Force the cumulative ledger to change after rig grants admission. The wait
	# shim delegates to real rig, so the exclusive cleanup must release a real hold.
	mkdir -p "$OUT/rig-admission-bin"
	local real_rig
	real_rig="$(command -v rig)"
	cat >"$OUT/rig-admission-bin/rig" <<'SH'
#!/usr/bin/env bash
"$GSW_TEST_REAL_RIG" "$@"
rc=$?
if [ "$1" = wait ] && [ "$rc" = 0 ]; then printf '20\n' >"$GSW_QUIET_WAIT_LEDGER"; fi
exit "$rc"
SH
	chmod +x "$OUT/rig-admission-bin/rig"
	for entry in exclusive shared; do
		check "rig pool: $entry rechecks budget after admission and releases" python3 - "$Q" "$OUT" "$entry" "$real_rig" <<'PY'
from pathlib import Path
import json, os, subprocess, sys
q, out, mode, real_rig = sys.argv[1:]
p = Path(out)
label = 'pool-post-admission-' + mode
ledger = p / (label + '.ledger')
ran = p / (label + '.ran')
env = dict(os.environ, GSW_QUIET_WAIT_BUDGET_S='10', GSW_QUIET_WAIT_LEDGER=str(ledger))
if mode == 'exclusive':
    env.update(PATH=str(p / 'rig-admission-bin') + ':' + env['PATH'], GSW_TEST_REAL_RIG=real_rig)
    command = ['bash', q, mode, '--label', label, '--', 'touch', str(ran)]
else:
    # Exercise the admitted bridge directly under a real rig holder. This isolates
    # its final check from the wrapper's independent queued-budget cancellation.
    admitted = p / (label + '.admitted')
    command = ['rig', 'with', 'shared:pool:cpu=1', 'shared:ext:gsw-quiet', '--owner', 'gsw:' + label, '--',
               'bash', '-c', 'printf "20\\n" >"$GSW_QUIET_WAIT_LEDGER"; exec bash "$1" rig-command "$2" "$QUIET_LOG" "$EPOCHREALTIME" "$3" -- touch "$4"',
               '_', q, label, str(admitted), str(ran)]
with (p / (label + '.log')).open('w') as log:
    proc = subprocess.run(command, env=env, stdout=log, stderr=log, timeout=5)
assert proc.returncode == 75, proc.returncode
assert not ran.exists(), ran
if mode == 'exclusive':
    assert Path(str(ledger) + '.exhausted').exists()
else:
    assert not admitted.exists(), admitted
state = json.loads(subprocess.check_output(['rig', 'status', '--json']))
assert not any(h.get('owner') == 'gsw:' + label for h in state['holders'] + state['requests']), state
# A rejected grant is never an acquired run hold.
assert not any(e.get('label') == label and e['event'] == 'acquire'
               for e in map(json.loads, open(os.environ['QUIET_LOG'])))
PY
	done

	GSW_QUIET_WAIT_BUDGET_S=5 GSW_QUIET_WAIT_LEDGER="$OUT/rig-rc75-ledger" bash "$Q" shared --label pool-rc75 -- bash -c 'exit 75'
	check "rig pool: shared CLI preserves a command exit of 75" test "$?" = 75
	check "rig pool: admitted exit 75 does not exhaust the ledger" test ! -e "$OUT/rig-rc75-ledger.exhausted"
	check "rig pool: exec profiles stay in private XDG state" test -f "$OUT/rig-pool-xdg-state/rig-lease/profiles.json"
	local sig
	for sig in TERM INT HUP; do
		check "rig pool: shared CLI forwards $sig and waits for command exit" python3 - "$Q" "$OUT" "$sig" <<'PY'
from pathlib import Path
import os, signal, subprocess, sys, time
q, out, name = sys.argv[1:]
p = Path(out)
ready = p / ('signal-' + name + '.ready')
stopped = p / ('signal-' + name + '.stopped')
command = '''
from pathlib import Path
import os, signal, sys, time
def stop(signum, frame):
    Path(sys.argv[2]).write_text(str(signum))
    sys.exit(42)
for signum in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
    signal.signal(signum, stop)
Path(sys.argv[1]).write_text(str(os.getpid()))
while True:
    time.sleep(.02)
'''
with (p / ('signal-' + name + '.log')).open('w') as log:
    proc = subprocess.Popen(['bash', q, 'shared', '--label', 'pool-signal-' + name, '--',
                             'python3', '-c', command, str(ready), str(stopped)], stdout=log, stderr=log)
    pid = None
    try:
        deadline = time.monotonic() + 5
        while not ready.exists() and proc.poll() is None and time.monotonic() < deadline:
            time.sleep(.02)
        assert ready.exists(), 'command did not start'
        pid = int(ready.read_text())
        # Signal only the CLI wrapper, so delivery cannot bypass its forwarding trap.
        os.kill(proc.pid, getattr(signal, 'SIG' + name))
        assert proc.wait(timeout=5) == 42, proc.returncode
        assert stopped.exists(), 'command did not handle the forwarded signal'
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            pid = None
        assert pid is None, 'CLI returned with the command still alive'
    finally:
        if pid is not None:
            try:
                os.kill(pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)
PY
	done
	check "rig pool: global and run logs have one rig acquire/release pair per command" python3 - "$QUIET_LOG" "$XDG_RUNTIME_DIR/godot-scene-web/quiet.lock.events.log" <<'PY'
import json, sys
for index, name in enumerate(sys.argv[1:]):
    events = [json.loads(line) for line in open(name)]
    for label in ('pool-exclusive', 'pool-shared', 'pool-cli', 'pool-rc75'):
        event_label = 'gsw:' + label if index else label
        rows = [e for e in events if e.get('label') == event_label and e['event'] in ('acquire', 'release')]
        assert [e['event'] for e in rows] == ['acquire', 'release'], (label, rows)
        assert all(e['via'] == 'rig' for e in rows), rows
    assert any(e['event'] == 'nested' and e['label'] == 'pool-nested-shared' for e in events)
    assert any(e['event'] == 'wait-budget' and e['label'] == 'pool-timeout' for e in events)
PY
	bash "$Q" summary "$QUIET_LOG" --out "$OUT/rig-pool-summary.json" >"$OUT/rig-pool-summary.log"
	check "rig pool: run events remain compatible with quiet summary" python3 - "$OUT/rig-pool-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['modes']['exclusive']['holds'] >= 2
assert s['modes']['shared']['holds'] >= 3
assert not s['open_holds'], s
PY
	quiet_rig_release_cases
	# The shim catches recursion. The approval check is the one call allowed: it reads files only and
	# takes no registry lock, so it cannot wait for the rig process that runs the adapter.
	cat >"$OUT/rig-pool-bin/rig" <<SH
#!/usr/bin/env bash
[ "\$1 \$2" != "quiet check" ] || exit 0
touch "$OUT/adapter-called-rig"
exit 99
SH
	chmod +x "$OUT/rig-pool-bin/rig"
	local token=""
	PATH="$OUT/rig-pool-bin:$PATH" "$SCRIPT_DIR/lib/rig-quiet-adapter.sh" try exclusive --owner "$BASHPID" --label no-recursion >"$OUT/rig-adapter-token"
	rc=$?
	read -r token <"$OUT/rig-adapter-token" || true
	[ -z "$token" ] || PATH="$OUT/rig-pool-bin:$PATH" "$SCRIPT_DIR/lib/rig-quiet-adapter.sh" release "$token"
	check "rig pool: adapter calls rig only to check the approval" bash -c '[ "$1" = 0 ] && [ -n "$2" ] && [ ! -f "$3/adapter-called-rig" ]' _ "$rc" "$token" "$OUT"
	printf '%s %s\n' "$PASSES" "$FAILS" >"$OUT/rig-pool-counts"
)
quiet_rig_pool_cases
read -r PASSES FAILS <"$OUT/rig-pool-counts"

echo "self-test-quiet-rig: $PASSES passed, $FAILS failed (evidence: $OUT)"
[ "$FAILS" = 0 ]

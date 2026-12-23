#!/usr/bin/env bash
# Sourced by self-test-quiet.sh: real rig, private quiet/config/state dirs, no adb or phone.
quiet_rig_cases() {
	local GSW_QUIET_DIR="$OUT/rig-quiet" GSW_QUIET_SCHED=v2 GSW_QUIET_SHARE_MAX_S=0
	local GSW_QUIET_WAIT_BUDGET_S=invalid GSW_QUIET_WAIT_LEDGER="$OUT/try-must-not-write"
	local RIG_STATE_DIR="$OUT/rig-state" RIG_CONFIG_DIR="$OUT/rig-config" RIG_LEDGER="$OUT/rig-ledger.jsonl"
	local rig="${RIG_BIN:-$(command -v rig 2>/dev/null || echo rig)}"
	[ -e "$rig" ] && rig=$(readlink -f "$rig")
	local RIG_ADB="${GSW_TEST_RIG_ADB:-$(dirname "$(dirname "$rig")")/test/fixtures/fake-adb}"
	local RIG_HOLD_ID="" RIG_HOLD_PID="" RIG_OWNER=""
	export GSW_QUIET_DIR GSW_QUIET_SCHED GSW_QUIET_SHARE_MAX_S GSW_QUIET_WAIT_BUDGET_S GSW_QUIET_WAIT_LEDGER
	export RIG_ADB RIG_STATE_DIR RIG_CONFIG_DIR RIG_LEDGER RIG_HOLD_ID RIG_HOLD_PID RIG_OWNER
	local adapter="$SCRIPT_DIR/lib/rig-quiet-adapter.sh"
	local owner waiter token="" rc output n hpid hticks rest
	mkdir -p "$GSW_QUIET_DIR" "$RIG_CONFIG_DIR" "$RIG_STATE_DIR"
	chmod 700 "$RIG_STATE_DIR"
	sleep 60 &
	owner=$!
	sleep 60 &
	waiter=$!
	qsh try shared --owner "$owner" --label try-idle >"$OUT/try-token" 2>"$OUT/try.err"
	rc=$?
	read -r token <"$OUT/try-token" || true
	check "try: idle shared returns a holder token" test "$rc" = 0
	check "try: token names the owner-bound shared holder" bash -c \
		'[ -n "$1" ] && read -r h ht o ot mode rest <"$2/quiet.lock.holders/$1" && [ "$o $mode" = "$3 shared" ]' _ "$token" "$GSW_QUIET_DIR" "$owner"
	check "try: ignores even invalid wait budget and never writes its ledger" test ! -e "$GSW_QUIET_WAIT_LEDGER"

	qsh try exclusive --owner "$waiter" --label try-busy >"$OUT/try-busy.out" 2>&1
	rc=$?
	check "try: exclusive with a shared holder exits 75 and prints no token" bash -c \
		'[ "$1" = 75 ] && [ ! -s "$2" ]' _ "$rc" "$OUT/try-busy.out"
	check "try: busy leaves exactly the original holder and no waiter markers" python3 - "$GSW_QUIET_DIR" "$token" <<'PYTEST'
from pathlib import Path
import sys
p = Path(sys.argv[1])
assert sorted(x.name for x in (p / 'quiet.lock.holders').glob('*')) == [sys.argv[2]]
assert not list((p / 'quiet.lock.waiters').glob('*'))
assert not list((p / 'quiet.lock.swaiters').glob('*'))
PYTEST
	kill "$owner"
	wait "$owner" 2>/dev/null || true
	for n in $(seq 1 100); do
		[ -f "$GSW_QUIET_DIR/quiet.lock.holders/$token" ] || break
		sleep 0.02
	done
	check "try: holder dies and removes its record with its owner" test ! -f "$GSW_QUIET_DIR/quiet.lock.holders/$token"

	qsh want exclusive --owner "$waiter" --label wanted-x
	rc=$?
	output="$(qsh status)"
	check "want: status sees the exclusive owner and label" bash -c \
		'[ "$1" = 0 ] && [[ "$2" == *"exclusive waiter: pid $3,"*wanted-x* ]] && [ -f "$4/quiet.lock.waiters/$3.v2" ]' _ "$rc" "$output" "$waiter" "$GSW_QUIET_DIR"
	qsh try shared --owner "$waiter" --label behind-wanted-x >"$OUT/try-waiter.out" 2>&1
	rc=$?
	check "try: shared behind a live v2 exclusive waiter exits 75" test "$rc" = 75
	check "try: scheduler refusal leaves no holder or shared marker" python3 - "$GSW_QUIET_DIR" <<'PYTEST'
from pathlib import Path
import sys
p = Path(sys.argv[1])
assert not list((p / 'quiet.lock.holders').glob('*'))
assert not list((p / 'quiet.lock.swaiters').glob('*'))
PYTEST
	qsh unwant exclusive --owner "$waiter" --label wanted-x
	check "unwant: removes the exclusive marker from status" bash -c \
		'[[ "$1" == *"exclusive waiters: none"* ]]' _ "$(qsh status)"
	qsh want shared --owner "$waiter" --label wanted-s
	check "want: status sees a shared waiter" bash -c '[[ "$1" == *"shared waiters (v2): 1"* ]]' _ "$(qsh status)"
	qsh unwant shared --owner "$waiter" --label wanted-s
	check "unwant: status sees no shared waiter" bash -c '[[ "$1" == *"shared waiters (v2): 0"* ]]' _ "$(qsh status)"

	# An open share window defers an exclusive first attempt; no blocking or deferred marker.
	printf '{"t":%s,"event":"release","mode":"exclusive","hold_s":60.000}\n' "$EPOCHREALTIME" >"$GSW_QUIET_DIR/quiet.lock.events.log"
	# (Only while shared work is waiting for the lock: an unused window would idle the machine.)
	qsh want shared --owner "$waiter" --label window-demand
	GSW_QUIET_SHARE_MAX_S=60 qsh try exclusive --owner "$waiter" --label window-x >"$OUT/try-window.out" 2>&1
	rc=$?
	check "try: exclusive respects an open share window" test "$rc" = 75
	check "try: deferral leaves no marker" python3 - "$GSW_QUIET_DIR" <<'PYTEST'
from pathlib import Path
import sys
p = Path(sys.argv[1])
assert not list((p / 'quiet.lock.deferred').glob('*'))
assert not list((p / 'quiet.lock.waiters').glob('*'))
PYTEST
	GSW_QUIET_SHARE_MAX_S=60 qsh want exclusive --owner "$waiter" --label window-x
	check "want: inside a window in use, the exclusive marker is one shared work may pass" bash -c \
		'[ -f "$1/$2" ] && [ ! -e "$1/$2.v2" ]' _ "$GSW_QUIET_DIR/quiet.lock.waiters" "$waiter"
	qsh unwant exclusive --owner "$waiter" --label window-x
	check "unwant: removes that marker too" test ! -e "$GSW_QUIET_DIR/quiet.lock.waiters/$waiter"
	qsh unwant shared --owner "$waiter" --label window-demand
	token="$(GSW_QUIET_SHARE_MAX_S=60 qsh try exclusive --owner "$waiter" --label window-unused)"
	rc=$?
	check "try: an open share window nobody can use does not hold an exclusive back" test "$rc" = 0
	"$adapter" release "$token"

	output="$("$adapter" watch)"
	rc=$?
	check "adapter: watch creates and lists holder and lock directories" bash -c \
		'[ "$1" = 0 ] && [ -d "$2/quiet.lock.holders" ] && [[ "$3" == *"$2/quiet.lock.holders"* ]] && [[ "$3" == *"$2"* ]]' _ "$rc" "$GSW_QUIET_DIR" "$output"
	"$adapter" want shared --owner "$waiter" --label adapter-want
	check "adapter: want registers demand" test -f "$GSW_QUIET_DIR/quiet.lock.swaiters/$waiter"
	"$adapter" unwant shared --owner "$waiter" --label adapter-want
	check "adapter: unwant removes demand" test ! -e "$GSW_QUIET_DIR/quiet.lock.swaiters/$waiter"
	token="$("$adapter" try exclusive --owner "$waiter" --label adapter-roundtrip)"
	rc=$?
	check "adapter: try returns a live exclusive holder" bash -c \
		'[ "$1" = 0 ] && [ -n "$2" ] && [ -f "$3/quiet.lock.holders/$2" ]' _ "$rc" "$token" "$GSW_QUIET_DIR"
	"$adapter" try shared --owner "$waiter" --label adapter-busy >"$OUT/adapter-busy.out" 2>&1
	check "adapter: shared try under an exclusive holder returns 75" test "$?" = 75
	"$adapter" release "$token"
	check "adapter: release removes only its holder" test ! -f "$GSW_QUIET_DIR/quiet.lock.holders/$token"
	"$adapter" release "$token"
	check "adapter: repeated release is harmless" test "$?" = 0
	"$adapter" unknown
	check "adapter: unsupported command returns 64" test "$?" = 64
	qsh try shared --owner nope --label invalid-owner >/dev/null 2>&1
	check "try: invalid owner returns usage error" test "$?" = 2
	qsh want exclusive --owner "$waiter" --label stale-want
	kill "$waiter"
	wait "$waiter" 2>/dev/null || true
	sleep 60 &
	owner=$!
	token="$(qsh try shared --owner "$owner" --label after-dead-waiter)"
	rc=$?
	check "want: dead-owner marker is reaped and cannot block try" test "$rc" = 0
	"$adapter" release "$token"
	kill "$owner"
	wait "$owner" 2>/dev/null || true

	cat >"$RIG_CONFIG_DIR/adapters.toml" <<TOML
[adapters.gsw-quiet]
kind = "command"
command = "$adapter"
TOML
	cat >"$RIG_CONFIG_DIR/devices.toml" <<'TOML'
[devices.phone]
serial = "FAKE0001"
TOML
	# The request has no Android resource; even an accidental adb invocation uses the fake.
	if [ -x "$rig" ]; then
		timeout 15 mise exec -- "$rig" with shared:ext:gsw-quiet --owner quiet-self-test -- \
			bash "$Q" status >"$OUT/rig-with-status.out" 2>"$OUT/rig-with-status.err"
		rc=$?
		check "rig: with shared:ext:gsw-quiet shows its quiet hold in the child" bash -c \
			'[ "$1" = 0 ] && grep -q "holders: shared quiet-self-test" "$2"' _ "$rc" "$OUT/rig-with-status.out"
		check "rig: child exit releases quiet and ledger records grant/release" python3 - "$GSW_QUIET_DIR" "$RIG_LEDGER" <<'PYTEST'
from pathlib import Path
import json, sys
assert not list((Path(sys.argv[1]) / 'quiet.lock.holders').glob('*'))
events = [json.loads(line) for line in Path(sys.argv[2]).read_text().splitlines()]
names = [e['event'] for e in events]
assert 'grant' in names and 'release' in names and names.index('grant') < names.index('release'), names
PYTEST
	else
		fail "rig: missing executable $rig (install rig (scripts/install.sh in the rig-lease repository) or set RIG_BIN)"
	fi
}
quiet_rig_cases

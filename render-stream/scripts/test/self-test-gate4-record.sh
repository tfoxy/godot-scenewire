#!/usr/bin/env bash
# run-gate4.sh --record-only and --editor with a fake engine -- no Godot, no gamescope, a private
# quiet-lock directory. The fake hands out recordings from gate4-record-recordings.ts. Checks: the
# refusals; which imports and captures run, side by side, at most 3 at once, each with its own HOME;
# that --editor leaves the checkout's fixtures alone; each way a recording can fail; that nothing
# which reads a gate's verdict accepts the folder; that a stopped run stops its engines. With
# --editor the fake capture engine refuses --path, as a 4.7.2 release template does.
#
#   bash test/self-test-gate4-record.sh
set -uo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
TMP="$(realpath "$(mktemp -d)")"
trap 'rm -rf "$TMP"' EXIT
export RS_QUIET_LOCK_DIR="$TMP/lock"
export FAKE_TMP="$TMP" FAKE_LOG="$TMP/fake.log" FAKE_REC="$TMP/rec"
mkdir -p "$RS_QUIET_LOCK_DIR" "$TMP/bin"

fails=0
check() {
	if eval "$2"; then
		echo "ok   $1"
	else
		echo "FAIL $1 ($2)"
		fails=$((fails + 1))
	fi
}

(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development \
	"$SCRIPT_DIR/test/gate4-record-recordings.ts" "$FAKE_REC") || exit 1

# The engine, both as --binary (captures) and as an editor (imports). FAKE_BAD names one capture
# folder (or "import") that goes wrong as FAKE_MODE says.
cat >"$TMP/bin/engine" <<'SH'
#!/usr/bin/env bash
project="" import=0
while [ $# -gt 0 ]; do
	case "$1" in
	--path) project="$2" && shift ;;
	--import) import=1 ;;
	esac
	shift
done
if [ "$import" = 1 ]; then
	echo "import $project HOME=$HOME" >>"$FAKE_LOG"
	# What an editor writes into a project; never into the checkout, whatever the runner asks.
	case "$project" in
	"$FAKE_TMP"/*) mkdir -p "$project/.godot" && touch "$project/.godot/imported" "$project/loader.gd.uid" ;;
	esac
	[ "${FAKE_BAD:-}" != import ] || exit 1
	exit 0
fi
# FAKE_NO_PATH: the project is the one beside the executable, whatever the current folder.
if [ -n "${FAKE_NO_PATH:-}" ]; then
	[ -z "$project" ] || { echo "compiled without support for path overrides" && exit 1; }
	project="$(dirname "$(realpath "$0")")"
	[ -f "$project/project.godot" ] || { echo "no project beside $0" && exit 1; }
fi
dir="${GRC_STREAM_OUT%/*}"
name="${dir#"$FAKE_OUT"/}"
quit="${RS_FIXTURE_QUIT_FRAME:-102}"
echo "begin $name pid=$$ quit=$quit project=$project HOME=$HOME calibration=${GRC_CALIBRATION:-} table=${GRC_ABI_TABLE:-}" >>"$FAKE_LOG"
mode=""
[ "${FAKE_BAD:-}" != "$name" ] || mode="$FAKE_MODE"
mkdir -p "$GRC_EVIDENCE_DIR" "$GRC_RESOURCE_STORE_DIR"
# A run to be stopped hears from each engine that it has started, and finds it still there.
if [ -n "${FAKE_READY:-}" ]; then
	echo "$$" >"$FAKE_READY"
	exec sleep 60
fi
# The capture writes armed.marker only once it is on.
[ "$mode" != hang ] || exec sleep 60
[ "$mode" = refused ] || touch "$GRC_EVIDENCE_DIR/armed.marker"
sleep "${FAKE_SLEEP:-0}"
status=armed
[ "$mode" != refused ] || status=refused
printf '{"status":"%s","stream":{"status":"closed"}}\n' "$status" >"$GRC_EVIDENCE_DIR/result.json"
printf '{"hooks_planned":["canvas_create"],"hooks_omitted":["canvas_item_add_line"]}\n' >"$GRC_EVIDENCE_DIR/counters.json"
full="full$quit" patch="patch$quit"
case "$mode" in
no-end) full="full-noend$quit" patch="patch-noend$quit" ;;
diverged) patch="patch-diverged$quit" ;;
short) full=full102 patch=patch102 ;;
esac
if [ "$mode" != missing ]; then
	cp "$FAKE_REC/$full.rs24" "$GRC_STREAM_OUT"
	cp "$FAKE_REC/$patch.rs24" "$GRC_STREAM_PATCH_OUT"
fi
if [ "$mode" = corrupt ]; then
	printf 'XXXXXXXX' | dd of="$GRC_STREAM_PATCH_OUT" bs=1 seek=2000 conv=notrunc status=none
fi
[ "$mode" = no-store ] || [ "$mode" = missing ] || cp -r "$FAKE_REC/store/." "$GRC_RESOURCE_STORE_DIR/"
echo "end $name" >>"$FAKE_LOG"
[ "$mode" != exit ] || exit 7
SH
# `mise exec -- godot` is the fake editor; everything else is the real mise.
REAL_MISE="$(command -v mise)"
cat >"$TMP/bin/mise" <<SH
#!/usr/bin/env bash
if [ "\${1:-} \${2:-} \${3:-}" = "exec -- godot" ]; then
	shift 3
	exec "$TMP/bin/engine" "\$@"
fi
exec "$REAL_MISE" "\$@"
SH
cat >"$TMP/bin/rs-core-reject" <<'SH'
#!/usr/bin/env bash
printf '%s\tfake-reason\tstub refusal\n' "$2"
exit 1
SH
cat >"$TMP/bin/rs-core-accept" <<'SH'
#!/usr/bin/env bash
printf '%s\tok\t\n' "$2"
SH
chmod +x "$TMP"/bin/*
: >"$TMP/extension" >"$TMP/calibration.json" >"$TMP/table.json"

# The real rs-core-check where it is built; the pure job does not build it. Its stand-in accepts
# every recording, so only the real one is expected to refuse the damaged ones; rs-core-refuses
# below covers what the runner does with a refusal either way.
RS_CORE="$EXPERIMENT_DIR/rs-core/target/release/rs-core-check"
core_refusal=(rs-core-check)
if [ -x "$RS_CORE" ]; then
	echo "self-test-gate4-record: rs-core-check: $RS_CORE"
else
	RS_CORE="$TMP/bin/rs-core-accept"
	core_refusal=()
	echo "self-test-gate4-record: rs-core-check is not built: a stand-in accepts every recording, and"
	echo "self-test-gate4-record: no-end-record and corrupt-patch do NOT check its refusal here"
fi

run_gate4() {
	local out="$1"
	shift
	: >"$FAKE_LOG"
	local no_path=""
	case " $* " in *" --editor "*) no_path=1 ;; esac
	FAKE_NO_PATH="$no_path" FAKE_OUT="$out" RS_GATE4_RS_CORE_CHECK="${RS_CORE_UNDER_TEST:-$RS_CORE}" PATH="$TMP/bin:$PATH" \
		bash "$SCRIPT_DIR/run-gate4.sh" --extension "$TMP/extension" --binary "$TMP/bin/engine" --out "$out" "$@" \
		>"$out.log" 2>&1
}
cal=(--calibration "$TMP/calibration.json")
record=(--record-only --editor "$TMP/bin/engine")
BANNER="run-gate4: recordings only, NOT a gate 4 result"
# procs_of <run folder>: every process of that run which still exists. All of them inherit FAKE_OUT.
procs_of() {
	grep -lsaxz -- "FAKE_OUT=$1" /proc/[0-9]*/environ 2>/dev/null | cut -d/ -f3
}
# exited <pid>...: every one of them exits within 5 s.
exited() {
	python3 "$SCRIPT_DIR/lib/wait-exit.py" 5 "$@" >/dev/null
}
# failed_ids <out>: the failing check ids of its recordings-result.json.
failed_ids() {
	python3 -c 'import json,sys; print(" ".join(c["id"] for c in json.load(open(sys.argv[1]))["checks"] if not c["passed"]))' \
		"$1/recordings-result.json" 2>/dev/null
}
# field <json file> <python expression on d>
field() {
	python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(eval(sys.argv[2]))' "$1" "$2" 2>/dev/null
}
# checkout_state: every file of the gate 4 fixtures with its mtime, the provisioned fonts aside.
checkout_state() {
	find "$EXPERIMENT_DIR"/fixtures/gate4 "$EXPERIMENT_DIR"/fixtures/gate4-* -not -path '*/fonts*' -printf '%p %T@\n' | sort
}

# --- refusals ---

mkdir -p "$TMP/held" && touch "$TMP/held/file" # a full gate stops here instead of running
rc=0
run_gate4 "$TMP/held" "${cal[@]}" --editor "$TMP/bin/engine" || rc=$?
check "--editor without --record-only is refused" '[ $rc = 2 ] && grep -q "only for --record-only" "$TMP/held.log" && [ ! -s "$FAKE_LOG" ]'
rc=0
run_gate4 "$TMP/no-editor" "${cal[@]}" --record-only --editor "$TMP/absent" || rc=$?
check "a missing editor is refused" '[ $rc = 1 ] && grep -q "editor not found" "$TMP/no-editor.log" && [ ! -e "$TMP/no-editor" ]'
rc=0
RS_CORE_UNDER_TEST="$TMP/absent" run_gate4 "$TMP/no-core" "${cal[@]}" "${record[@]}" || rc=$?
check "a missing rs-core-check is refused before recording" '[ $rc = 1 ] && grep -q "is not built" "$TMP/no-core.log" && [ ! -s "$FAKE_LOG" ]'

# --- a good run, every group, --editor ---

GROUPS_ARG=g4a,g4b,g4c,g4d,g4e
CAPTURES="capture layout/capture layout/lcd/capture rich-capture rich-underline/capture msdf/capture"
# g4f's fonts come from the engine checkout, which not every machine has.
if [ -e "$REPO_ROOT/../godot-4.5.1-stable/thirdparty" ]; then
	GROUPS_ARG=$GROUPS_ARG,g4f
	CAPTURES="$CAPTURES i18n/capture"
else
	echo "self-test-gate4-record: no engine checkout, g4f is left out"
fi
N=$(wc -w <<<"$CAPTURES")
before="$(checkout_state)"
good="$TMP/good"
rc=0
FAKE_SLEEP=1 run_gate4 "$good" "${cal[@]}" "${record[@]}" --legs "$GROUPS_ARG" || rc=$?
check "a good record-only run exits 0" '[ $rc = 0 ]'
[ $rc = 0 ] || tail -30 "$good.log"
check "its last line is the banner" '[ "$(tail -1 "$good.log")" = "$BANNER" ]'
check "exactly the main captures run" '[ "$(sed -n "s/^begin \([^ ]*\) .*/\1/p" "$FAKE_LOG" | sort | xargs)" = "$(xargs -n1 <<<"$CAPTURES" | sort | xargs)" ]'
check "no receiver, reference or sabotage leg" '! grep -q "path=$EXPERIMENT_DIR/receiver" "$FAKE_LOG" && ! grep -q "^import $EXPERIMENT_DIR/receiver" "$FAKE_LOG" && [ ! -e "$good/gamescope" ] && ! ls -d "$good"/reference* "$good"/sabotage* >/dev/null 2>&1'
check "the captures and imports use private copies of the fixtures" '[ "$(grep -c "^begin .* project=$good/projects/gate4" "$FAKE_LOG")" = $N ] && ! grep "^import " "$FAKE_LOG" | grep -qv "^import $good/projects/"'
check "no engine copy is left, and binary.json names the original" '[ -z "$(find "$good/projects" -name engine)" ] && [ "$(field "$good/binary.json" "d[\"path\"]")" = "$TMP/bin/engine" ]'
check "the checkout fixtures are untouched" '[ "$(checkout_state)" = "$before" ]'
check "each capture and editor import has its own HOME" '[ "$(grep -o "HOME=.*" "$FAKE_LOG" | cut -d" " -f1 | grep -c "^HOME=$good/home/")" = "$(grep -c "^begin \|^import " "$FAKE_LOG")" ] && [ "$(grep -o "HOME=[^ ]*" "$FAKE_LOG" | sort -u | wc -l)" = "$(grep -c "^begin \|^import " "$FAKE_LOG")" ]'
peak="$(awk '/^begin /{n++; if (n > max) max = n} /^end /{n--} END {print max + 0}' "$FAKE_LOG")"
check "captures run side by side, at most 3 at once (peak $peak)" '[ $peak -ge 2 ] && [ $peak -le 3 ]'
check "--calibration reaches every capture" '[ "$(grep -c "^begin .*calibration=$TMP/calibration.json table=$" "$FAKE_LOG")" = $N ]'
check "every check of every capture passes" '[ -z "$(failed_ids "$good")" ] && [ "$(field "$good/recordings-result.json" "len(d[\"checks\"])")" = $((N * 5)) ] && [ "$(field "$good/recordings-result.json" "d[\"recordings_ok\"]")" = True ]'
check "the report carries the omitted hooks" '[ "$(field "$good/recordings-result.json" "\" \".join(d[\"captures\"][\"capture\"][\"hooks_omitted\"])")" = canvas_item_add_line ]'
check "legs.json records mode, binary, editor and calibration path" '[ "$(field "$good/legs.json" "\" \".join((d[\"mode\"], d[\"binary\"][\"path\"], d[\"editor\"], d[\"calibration\"][\"kind\"], d[\"calibration\"][\"path\"]))")" = "record-only $TMP/bin/engine $TMP/bin/engine calibration $TMP/calibration.json" ]'
check "the binary's sha256 warning stays" 'grep -q "WARNING: .* sha256 is" "$good.log"'

# --- nothing that reads a gate's verdict accepts the folder ---

check "no result.json and no gate_passed anywhere" '[ ! -e "$good/result.json" ] && ! grep -rq --include="*.json" gate_passed "$good"'
rc=0
python3 "$SCRIPT_DIR/lib/tier-verdict.py" --run "$good" --runner-rc 0 >"$TMP/tier.json" 2>&1 || rc=$?
check "the tier verdict fails it" '[ $rc = 1 ]'
rc=0
GSW_SOURCE_CACHE="$TMP/cache" bash "$SCRIPT_DIR/source-cache.sh" publish 0000 gate4 all "$good" >"$TMP/publish.log" 2>&1 || rc=$?
check "the source cache refuses it" '[ $rc != 0 ] && grep -q "result.json missing" "$TMP/publish.log"'
# Each capture's evidence/result.json looks like a run to the pruner: none may count as passed.
python3 "$SCRIPT_DIR/lib/prune-run-evidence.py" --dry-run "$good" >"$TMP/prune.log" 2>&1
check "the evidence pruner keeps everything" 'grep -q "(not passed)" "$TMP/prune.log" && ! grep -q " entries) from " "$TMP/prune.log"'

# --- the default editor and an ABI table ---

rc=0
run_gate4 "$TMP/default" --abi-table "$TMP/table.json" --record-only --legs g4a || rc=$?
check "without --editor the checkout fixture is imported by mise's godot" '[ $rc = 0 ] && grep -q "^import $EXPERIMENT_DIR/fixtures/gate4 " "$FAKE_LOG" && grep -q "^begin capture .*project=$EXPERIMENT_DIR/fixtures/gate4 " "$FAKE_LOG" && [ ! -e "$TMP/default/projects" ]'
check "--abi-table reaches the capture" 'grep -q "^begin capture .*calibration= table=$TMP/table.json$" "$FAKE_LOG"'
check "legs.json names the table and the default editor" '[ "$(field "$TMP/default/legs.json" "\" \".join((d[\"editor\"], d[\"calibration\"][\"kind\"]))")" = "mise exec -- godot abi-table" ]'

# --- each way a recording fails ---

# bad <name> <legs> <capture> <mode> <failing check id>...: the run fails, ends with the banner, and
# every named check of that capture is among the failures.
bad() {
	local name="$1" legs="$2" capture="$3" mode="$4" rc=0 id missing=""
	shift 4
	FAKE_BAD="$capture" FAKE_MODE="$mode" run_gate4 "$TMP/$name" "${cal[@]}" "${record[@]}" --legs "$legs" || rc=$?
	for id in "$@"; do
		case " $(failed_ids "$TMP/$name") " in
		*" $capture:$id "*) ;;
		*) missing="$missing $id" ;;
		esac
	done
	check "$name: fails (missing:${missing:- none}; failed: $(failed_ids "$TMP/$name"))" \
		'[ $rc = 1 ] && [ -z "$missing" ] && [ "$(tail -1 "$TMP/$name.log")" = "$BANNER" ]'
}
bad no-switch-on g4a capture refused capture-switched-on
bad engine-exit g4a capture exit capture-switched-on
bad missing-recording g4a capture missing recording-decodes store-complete
bad no-end-record g4a capture no-end recording-decodes "${core_refusal[@]}"
bad short-recording g4a capture short recording-decodes
bad diverged-patch g4a capture diverged patch-resolves-to-full
bad corrupt-patch g4a capture corrupt recording-decodes "${core_refusal[@]}"
bad missing-store g4a capture no-store store-complete
bad no-end-default-quit g4c layout/lcd/capture no-end recordings-decode-2
RS_CORE_UNDER_TEST="$TMP/bin/rs-core-reject" bad rs-core-refuses g4a capture "" rs-core-check

rc=0
FAKE_BAD=import run_gate4 "$TMP/import-fails" "${cal[@]}" "${record[@]}" --legs g4a || rc=$?
check "a failed import fails the run and is named" '[ $rc = 1 ] && grep -q "recording scripts failed: g4a" "$TMP/import-fails.log" && [ "$(tail -1 "$TMP/import-fails.log")" = "$BANNER" ]'

# --- a capture that does not start ---

FAKE_BAD=layout/capture FAKE_MODE=exit run_gate4 "$TMP/on-then-fails" "${cal[@]}" "${record[@]}" --legs g4c
check "after a capture that switched on and failed, the group goes on" 'grep -q "^begin layout/lcd/capture " "$FAKE_LOG"'
hung="$TMP/hung"
rc=0
RS_GATE4_RECORD_TIMEOUT_S=2 FAKE_BAD=layout/capture FAKE_MODE=hang \
	run_gate4 "$hung" "${cal[@]}" "${record[@]}" --legs g4c,g4d || rc=$?
check "a capture that hangs is killed at the capture limit" '[ $rc = 1 ] && [ "$(cat "$hung/layout/capture/exit-code.txt")" = 124 ] && grep -q "exceeded 2s" "$hung/record/g4c.log"'
pid="$(sed -n 's/^begin layout\/capture pid=\([0-9]*\) .*/\1/p' "$FAKE_LOG")"
left="$pid $(procs_of "$hung" | xargs)"
check "nothing of the hung capture's run is left running (pid $pid)" '[ -n "$pid" ] && exited $left'
for pid in $left; do kill -KILL "$pid" 2>/dev/null; done
check "its group skips the next capture and fails it by name" '! grep -q "^begin layout/lcd/capture " "$FAKE_LOG" && grep -q "^\[FAIL\] layout/lcd/capture:capture-switched-on: skipped: layout/capture never switched on" "$hung.log"'
check "the other group is not affected" '[ "$(grep -c "^begin rich" "$FAKE_LOG")" = 2 ] && ! grep -q "^\[FAIL\] rich" "$hung.log"'

# --- a stopped run ---

stopped="$TMP/stopped"
: >"$FAKE_LOG"
mkfifo "$TMP/ready"
exec {ready}<>"$TMP/ready" # open both ways, so that no engine blocks on writing
FAKE_READY="$TMP/ready" FAKE_NO_PATH=1 FAKE_OUT="$stopped" RS_GATE4_RS_CORE_CHECK="$RS_CORE" PATH="$TMP/bin:$PATH" \
	bash "$SCRIPT_DIR/run-gate4.sh" --extension "$TMP/extension" --binary "$TMP/bin/engine" --out "$stopped" \
	"${cal[@]}" "${record[@]}" --legs g4a,g4c,g4d >"$stopped.log" 2>&1 &
runner=$!
engines=""
for _ in 1 2 3; do
	read -r -t 60 -u "$ready" pid || break
	engines="$engines $pid"
done
processes="$(procs_of "$stopped" | xargs)"
kill -TERM "$runner"
rc=0
wait "$runner" || rc=$?
exec {ready}>&-
left="$processes $(procs_of "$stopped" | xargs)"
check "a TERM stops every engine the run started (engines:${engines:- none})" '[ $(wc -w <<<"$engines") = 3 ] && exited $engines && [ $rc = 143 ]'
check "and leaves no other process of the run ($(wc -w <<<"$processes") were running)" '[ -n "$processes" ] && exited $left && [ -z "$(procs_of "$stopped")" ]'
check "a stopped run still ends with the banner and has no result" '[ "$(tail -1 "$stopped.log")" = "$BANNER" ] && [ ! -e "$stopped/result.json" ] && [ ! -e "$stopped/recordings-result.json" ]'
for pid in $left; do kill -KILL "$pid" 2>/dev/null; done

echo "self-test-gate4-record: $fails failed"
[ "$fails" = 0 ]

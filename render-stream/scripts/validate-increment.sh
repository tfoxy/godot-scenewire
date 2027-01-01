#!/usr/bin/env bash
# validate-increment.sh -- the GRT smoke tier:
# maps an increment's diff to the receivers, cores, gates and gate 7 groups it
# can reach (scripts/smoke-map.json, through lib/smoke-plan.py) and runs only those.
#
#   bash render-stream/scripts/validate-increment.sh [--base main] [--out DIR] \
#     [--plan] [--milestone] [--only id,id] [-j N] [--timing-jobs N] [--paths p1,p2]
#
#   --plan       print the plan (targets, sabotage decision, runs) and exit
#   --tier T     smoke (default): one representative Gate 7 source group when a diff reaches
#                several (see smoke-map.json); full: every reached group
#   --milestone  the complete sweep: every target, every sabotage leg. With an explicit --base REF,
#                the delta sweep (GRT4a): the full tier over the targets the diff since REF reaches,
#                every sabotage leg of those (a capture, wire or unmatched path still reaches
#                every target)
#   --fast-frames on|off
#                GRT3: run the allowlisted live correctness
#                legs faster than real time (RS_FAST_FRAMES=all, RS_FAST_FRAMES_MAX_FPS=--fast-fps,
#                default on for every tier). Every timing leg and every denylisted leg
#                stays real time (lib/legs.sh RS_FAST_ALLOW_LEGS / RS_FAST_DENY_LEGS).
#   --max-lock-wait S
#                cumulative lock-wait budget in seconds (RS_VALIDATE_MAX_LOCK_WAIT_S, default
#                10800; 0 disables). Explicit GSW_QUIET_WAIT_BUDGET_S takes precedence. Exit 75
#                means incomplete verdicts from an exhausted budget; check quiet.sh status/rerun.
#   --fast-fps N the fast-frame rate (default 240)
#   --base REF   the diff is `git diff --name-only REF...HEAD` plus uncommitted and untracked
#                files (default main; lib/smoke-plan.py --print-paths); --paths replaces it with an
#                explicit list
#   --only       run only these run ids (from --plan)
#   -j N         up to N runs at once within a phase (default 1). Phases run in order (each run's
#                plan `phase`, GRT4a): setup (pure self-tests, lock tests, builds, crates); native
#                (native correctness gates; rust-core full runs are published to the source cache,
#                so gate 7 reuses them); g7 (Gate 7 source groups); then
#                timing (native gate 6, Gate 7 rates and pacing, g7x), after everything else
#                so their exclusive legs never stall a correctness run of the same tier
#   --timing-jobs N
#                runs at once in the timing phase (default 1)
#
# The tiers:
#   pure     every run: golden checks and self-test-*.ts, holding no lock (test/run-pure-self-tests.sh)
#   scoped   the plan's targets; a changed file no rule matches reaches EVERY target
#   sabotage native sabotage legs run only when a checker, runner, sabotage or mutation file is in
#            the diff (smoke-map.json sabotage_paths / sabotage_content); otherwise the runners get
#            RS_SABOTAGE_TIER=skip. Checkers still fail checks that need skipped evidence and name
#            the affected leg directory only when every problem is skipped evidence. A receiver
#            with skipped.txt needs a marked sibling host or capture to count as skipped evidence.
#            lib/tier-verdict.py reports those checks
#            skipped-by-tier by matching the leg's directory name, or a sabotage/catches/caught
#            check id (any unexplained failing check still fails the run)
#   milestone --milestone: everything; the orchestrator's sweeps
#
# Typed unavailable rows (GRT4a): a native or gate 7 run whose runner exits 1 is re-judged by
# lib/tier-verdict.py --runner-rc 1. When the only failing rows are typed `unavailable`,
# the run passes and the summary lists those rows.
#
# Writes <out>/plan.json, one directory per run (with command.txt: the env and argv it launched),
# and <out>/validate-summary.json (per run: phase, wall time, quiet-lock wait and hold per mode from
# the run's own quiet-lock-summary.json files, unavailable rows); prints one line per run and exits
# non-zero when any run fails. Passing runs lose their raw evidence at the end (lib/prune-run-evidence.py;
# GSW_KEEP_EVIDENCE=1 keeps it). RS_VALIDATE_STUB=<script> (self-tests only) runs that script instead
# of every runner, with the same env plus RS_VALIDATE_ID/KIND/DIR/ARGV.
# Native macOS runs stay in the shared plan but are deferred locally on non-Darwin hosts. The
# summary lists them in deferred[] separately from executed runs; stubs still simulate every run.
# RS_VALIDATE_GROUPS (one gate 7 group) and RS_VALIDATE_LEGS (one leg shard: a native runner's
# --legs) are the remote workflow's matrix (lib/remote-matrix.py).

set -uo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
BASE=main
BASE_SET=0
TIMING_JOBS=1
OUT=""
PLAN_ONLY=0
MILESTONE=0
TIER=smoke
ONLY=""
JOBS=1
PATHS=""
FAST_FRAMES=""
FAST_FPS=240
MAX_LOCK_WAIT="${RS_VALIDATE_MAX_LOCK_WAIT_S:-10800}"
while [ $# -gt 0 ]; do
	case "$1" in
	--help|-h) sed -n '2,42p' "$0"; exit 0 ;;
	--base) BASE="$2" && BASE_SET=1 && shift 2 ;;
	--timing-jobs) TIMING_JOBS="$2" && shift 2 ;;
	--out) OUT="$2" && shift 2 ;;
	--plan) PLAN_ONLY=1 && shift ;;
	--milestone) MILESTONE=1 && shift ;;
	--tier) TIER="$2" && shift 2 ;;
	--only) ONLY="$2" && shift 2 ;;
	-j) JOBS="$2" && shift 2 ;;
	--paths) PATHS="$2" && shift 2 ;;
	--fast-frames) FAST_FRAMES="$2" && shift 2 ;;
	--fast-fps) FAST_FPS="$2" && shift 2 ;;
	--max-lock-wait) MAX_LOCK_WAIT="$2" && shift 2 ;;
	*) echo "validate-increment: unknown argument $1" >&2 && exit 2 ;;
	esac
done
if ! [[ "$MAX_LOCK_WAIT" =~ ^[0-9]+(\.[0-9]{1,6})?$ ]] ||
	! [[ "${GSW_QUIET_WAIT_BUDGET_S:-$MAX_LOCK_WAIT}" =~ ^[0-9]+(\.[0-9]{1,6})?$ ]]; then
	echo "validate-increment: --max-lock-wait and GSW_QUIET_WAIT_BUDGET_S must be non-negative seconds" >&2
	exit 2
fi
# An explicitly supplied lock budget (including 0) wins over the validation default and flag.
export GSW_QUIET_WAIT_BUDGET_S="${GSW_QUIET_WAIT_BUDGET_S-$MAX_LOCK_WAIT}"
# GRT3/GRT4a: fast frames on for every tier, milestone sweeps included: they apply to the
# allowlisted correctness legs only, and every timing leg keeps real time (lib/legs.sh).
[ -n "$FAST_FRAMES" ] || FAST_FRAMES=on
case "$FAST_FRAMES" in
on | off) ;;
*) echo "validate-increment: --fast-frames must be on or off" >&2 && exit 2 ;;
esac
OUT_SET=1
[ -n "$OUT" ] || { OUT_SET=0 && OUT="$REPO_ROOT/artifacts/render-stream/validate/$(date -u +%Y%m%dT%H%M%SZ)"; }
mkdir -p "$OUT"
OUT="$(realpath "$OUT")"

# One line at startup records the queue joined, including for --plan (status takes no lock).
queue=""
while IFS= read -r line; do
	case "$line" in
	"holders: no recorded holder" | "exclusive waiters: none" | "shared waiters (v2): 0") ;;
	holders:* | exclusive* | shared\ waiters*) queue+="${queue:+; }$line" ;;
	esac
done < <(bash "$SCRIPT_DIR/lib/quiet.sh" status)
echo "validate-increment: quiet lock ${queue:-idle}"

if [ -n "$PATHS" ]; then
	tr ',' '\n' <<<"$PATHS" >"$OUT/changed-paths.txt"
else
	python3 "$SCRIPT_DIR/lib/smoke-plan.py" --repo "$REPO_ROOT" --base "$BASE" --print-paths \
		>"$OUT/changed-paths.txt" || exit 2
fi
PLAN_ARGS=(--tier "$TIER")
# Sabotage-by-content reads only the lines the diff adds/removes against BASE (an explicit --paths
# list has no diff to read: the planner falls back to whole files and says so).
DIFF_BASE_ARGS=()
[ -n "$PATHS" ] || DIFF_BASE_ARGS=(--diff-base "$BASE")
[ "$MILESTONE" = 1 ] && PLAN_ARGS+=(--milestone)
# --milestone with an explicit --base is the delta sweep (the diff's targets, every leg).
[ "$MILESTONE" = 1 ] && [ "$BASE_SET" = 1 ] && PLAN_ARGS+=(--base "$BASE")
python3 "$SCRIPT_DIR/lib/smoke-plan.py" --map "$SCRIPT_DIR/smoke-map.json" --repo "$REPO_ROOT" \
	--only "$ONLY" "${PLAN_ARGS[@]}" ${DIFF_BASE_ARGS[@]+"${DIFF_BASE_ARGS[@]}"} --paths-from "$OUT/changed-paths.txt" >"$OUT/plan.json" || exit 2
python3 "$SCRIPT_DIR/lib/stress-policy.py" plan "$OUT/plan.json" "$ONLY" || exit 2
python3 - "$OUT/plan.json" "$SCRIPT_DIR/smoke-map.json" <<'PY'
import json, sys
p = json.load(open(sys.argv[1]))
refused_ids = json.load(open(sys.argv[2])).get("remote", {}).get("refuse", {}).get("ids", {})
if p["milestone"]:
    print(f"validate-increment: milestone sweep, {p['milestone']}" + (f" (the diff since {p['base']})" if p.get("base") else ""))
print(f"validate-increment: {len(p['paths'])} changed paths, {len(p['unmatched'])} unmatched (reach everything)")
for u in p["unmatched"][:10]:
    print(f"  unmatched: {u}")
print(f"validate-increment: {len(p['targets'])} targets; {len(p['skipped_targets'])} out of reach")
print(f"validate-increment: sabotage legs {'RUN' if p['sabotage']['run'] else 'skipped-by-tier'}"
      + (f" ({p['sabotage']['why'][0]}{' ...' if len(p['sabotage']['why']) > 1 else ''})" if p['sabotage']['why'] else ""))
smoke = full = 0
for r in p["runs"]:
    extra = r.get("groups") or r.get("gate") or r.get("crate") or ""
    sl = r.get("smoke_legs")
    note = ""
    if sl:
        note = "  [smoke: " + ", ".join(f"{g} {n} leg{'s' if n != 1 else ''}" for g, n in sl.items()) + (
            f" of {r['full_legs']}" if r.get("full_legs") else "") + "]"
        smoke += sum(sl.values())
    print(f"  run {r['id']}: [{r['phase']}] {r['kind']} {extra if isinstance(extra, str) else ','.join(extra)}{note}")
    for leg, state in r.get("gpu_stress", {}).items():
        print(f"    {leg}: {'RUN (gpu stress: opted in)' if state == 'run' else 'SKIPPED (' + state + ')'}")
    if r.get("skip_reason"):
        print(f"    SKIPPED ({r['skip_reason']})")
    if r['id'] in refused_ids:
        print(f"    refused-remote: {refused_ids[r['id']]}")
print(f"validate-increment: tier {p['tier']}; {smoke} representative legs in filtered runs "
      f"({sum(1 for r in p['runs'] if r.get('smoke_legs'))} runs); every other run is whole; "
      f"{len(p['smoke_deferred'])} group targets deferred to the full tier")
PY
echo "validate-increment: fast frames $FAST_FRAMES$([ "$FAST_FRAMES" = on ] && echo " (--max-fps $FAST_FPS on allowlisted live legs; lib/legs.sh)")"
# Cost block: the local timing-phase runs about to start, with idle-machine estimates, who holds or
# waits on the quiet lock, and the load (agents lost hours to timing they did not need to run).
cost_block() {
	local COST_BLOCK
	COST_BLOCK="$(python3 - "$OUT/plan.json" "$SCRIPT_DIR/smoke-map.json" "$ONLY" <<'PY'
import json, sys
p, m = json.load(open(sys.argv[1])), json.load(open(sys.argv[2]))
only = set(filter(None, sys.argv[3].split(",")))
t = [r for r in p["runs"] if r["phase"] == "timing" and (not only or r["id"] in only)]
if t:
    cost = m.get("local_cost_s", {})
    print("validate-increment: LOCAL TIMING about to run (agents/rs-increment.md, 'Local timing is a decision'):")
    known = 0
    for r in t:
        c = cost.get(r["id"])
        known += c or 0
        print(f"  {r['id']:<28} est idle wall {f'{c} s (~{c / 60:.0f} min)' if c else 'unknown'}")
    print("  legs that need the exclusive lock run only inside a quiet run the user approved (rig quiet --help)")
    print(f"  estimated idle total {known} s (known runs only; every other agent's lock use adds to it)")
PY
)"
if [ -n "$COST_BLOCK" ]; then
	echo "$COST_BLOCK"
	bash "$SCRIPT_DIR/lib/quiet.sh" status 2>&1 | sed 's/^/  quiet lock: /' | head -12 || true
	uptime | sed 's/^ */  uptime: /'
fi
}
if [ "$PLAN_ONLY" = 1 ]; then
	cost_block
	exit 0
fi
# Without --out, a plan with no timing run may write to the machine's evidence volume. Gate 7 pacing and
# bench runs always stay in the checkout.
if [ "$OUT_SET" = 0 ]; then
	# shellcheck source=lib/evidence-out.sh
	source "$SCRIPT_DIR/lib/evidence-out.sh"
	mapfile -t timing_gates < <(python3 - "$OUT/plan.json" "$ONLY" <<'PY'
import json, sys
only = set(filter(None, sys.argv[2].split(",")))
runs = [r for r in json.load(open(sys.argv[1]))["runs"] if not only or r["id"] in only]
if any(r["kind"] in ("g7x", "g7live") for r in runs):
    print("gate7")
if any(r["kind"] == "g7" for r in runs):
    print("sources")
for r in runs:
    if r["kind"] == "native":
        print(r["gate"])
PY
	)
	routed=1
	for gate in ${timing_gates[@]+"${timing_gates[@]}"}; do
		case "$gate" in
		gate7) routed=0 ;;
		# whole runs of these gates; --make-sources runs the same runners
		gate1) ! evidence_timing gate1 g1c || routed=0 ;;
		gate6) ! evidence_timing gate6 g6c || routed=0 ;;
		gate8 | sources) ! evidence_timing gate8 g8a || routed=0 ;;
		esac
	done
	if [ "$routed" = 1 ] && [ -n "$(evidence_root)" ]; then
		home="$OUT"
		mv "$home" "$home.plan"
		if ! evidence_route validate-increment validate "$home"; then
			mv "$home.plan" "$home"
			exit 2
		fi
		mv "$home.plan"/* "$OUT/" && rmdir "$home.plan"
		echo "validate-increment: evidence directory: $OUT"
	fi
fi
# Fresh accounting for this invocation, shared by every child runner and acquisition.
export GSW_QUIET_WAIT_LEDGER="$OUT/quiet-wait-ledger"
: >"$GSW_QUIET_WAIT_LEDGER"
rm -f "$GSW_QUIET_WAIT_LEDGER.exhausted"
printf 'fast_frames=%s\nfast_fps=%s\n' "$FAST_FRAMES" "$FAST_FPS" >"$OUT/fast-frames.txt"
FAST_ENV=()
[ "$FAST_FRAMES" = on ] && FAST_ENV=(RS_FAST_FRAMES=all RS_FAST_FRAMES_MAX_FPS="$FAST_FPS")
# HC4a: every gate leg of the full tier
# and of a milestone sweep runs once with the capture's shadow oracle on (HC_SHADOW=1 reaches every
# host as GRC_HC_SHADOW=1: lib/gamescope.sh gs_strip_env_args, run-hc1.sh). Never in the timing
# phase, whose legs it would slow (it builds every snapshot twice), nor in the cost and rate legs
# inside a correctness gate (lib/legs.sh legs_measures). After each such run,
# lib/hc-shadow-scan.py reads every host's counters.json into <run>/hc-shadow.json and fails the run
# on any mismatch.
SHADOW_ENV=()
if [ "$TIER" = full ] || [ "$MILESTONE" = 1 ]; then
	SHADOW_ENV=(HC_SHADOW=1)
fi

EXT="$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension"
CAL="$EXPERIMENT_DIR/calibration/godot-4.5.1-stable-linux-release.json"
Q="$SCRIPT_DIR/lib/quiet.sh"

# launch <dir> <env assignment...> -- <command...>: records the env and argv in <dir>/command.txt,
# then runs the command under that env (or RS_VALIDATE_STUB with the same env, for the self-tests).
launch() {
	local dir="$1" && shift
	local -a e=()
	while [ "$1" != -- ]; do e+=("$1") && shift; done
	shift
	{
		printf 'env:'
		printf ' %q' ${e[@]+"${e[@]}"}
		printf '\nargv:'
		printf ' %q' "$@"
		printf '\n'
	} >"$dir/command.txt"
	if [ -n "${RS_VALIDATE_STUB:-}" ]; then
		env ${e[@]+"${e[@]}"} RS_VALIDATE_ID="$(basename "$dir")" RS_VALIDATE_KIND="$LAUNCH_KIND" RS_VALIDATE_DIR="$dir" \
			RS_VALIDATE_ARGV="$*" bash "$RS_VALIDATE_STUB"
	else
		env ${e[@]+"${e[@]}"} "$@"
	fi
}

# run_one <id> <kind> <json>: one plan entry, into $OUT/<id>/, rc in $OUT/<id>/rc.
run_one() {
	local id="$1" kind="$2" js="$3" dir="$OUT/$1" rc=0 judged=0
	mkdir -p "$dir"
	local t0="$EPOCHREALTIME"
	LAUNCH_KIND="$kind"
	field() { python3 -c "import json,sys; v=json.loads(sys.argv[1]).get(sys.argv[2]); print('' if v is None else ','.join(v) if isinstance(v, list) else str(v).lower() if isinstance(v, bool) else v)" "$js" "$1"; }
	case "$kind" in
	pure)
		launch "$dir" -- bash "$SCRIPT_DIR/test/run-pure-self-tests.sh" --out "$dir" >"$dir/run.log" 2>&1 || rc=$?
		;;
	lock-tests)
		launch "$dir" -- bash -c 'rc=0; bash "$1" --out "$4/quiet" || rc=$?; bash "$2" --out "$4/sched" || rc=$?; bash "$3" --out "$4/rig" || rc=$?; python3 "$5" --out "$4/approval" || rc=$?; exit $rc' _ \
			"$SCRIPT_DIR/test/self-test-quiet.sh" "$SCRIPT_DIR/test/self-test-quiet-sched.sh" "$SCRIPT_DIR/test/self-test-quiet-rig.sh" "$dir" \
			"$SCRIPT_DIR/test/self-test-quiet-approval.py" >"$dir/run.log" 2>&1 || rc=$?
		;;
	libcxx)
		launch "$dir" -- bash "$SCRIPT_DIR/libcxx-control.sh" --extension "$EXT" --calibration "$CAL" --out "$dir/run" 2>&1 | tee "$dir/run.log" || rc=$?
		;;
	windows)
		launch "$dir" -- bash -c 'bash "$1" --target windows && bash "$2" --out "$3"' _ \
			"$SCRIPT_DIR/build-capture.sh" "$SCRIPT_DIR/wfile-linux-ref.sh" \
			"$EXPERIMENT_DIR/capture/build-windows/wfile-linux" >"$dir/run.log" 2>&1 || rc=$?
		;;
	macos)
		launch "$dir" -- python3 -I "$SCRIPT_DIR/lib/m-run.py" --repo "$REPO_ROOT" \
			--out "$dir/run" --label "macos-$(uname -m)" >"$dir/run.log" 2>&1 || rc=$?
		;;
	rtc)
		launch "$dir" -- python3 -I "$SCRIPT_DIR/lib/rtc-run.py" --out "$dir/run" >"$dir/run.log" 2>&1 || rc=$?
		;;
	capture-build)
		launch "$dir" -- bash "$SCRIPT_DIR/build-capture.sh" >"$dir/run.log" 2>&1 || rc=$?
		# CTest passes when a test skips, as this one does without the engine's release template. The
		# hosted job has the template and must run it.
		if grep 'rs_rigid3d_godot .*\*\*\*Skipped' "$dir/run.log" 2>/dev/null && [ "${GITHUB_ACTIONS:-}" = true ]; then
			rc=1
		fi
		;;
	cargo)
		local crate cmd
		crate="$(field crate)"
		cmd="cargo test --offline --release"
		# The standalone crates are held strict-clippy clean (every target, warnings denied), so lint drift
		# fails the leg that already builds them. rs-core, gsw-rs and rust-prototype are not in this list yet.
		case "$crate" in
		*/rs-net | */rs-wt-client | */rs-audio | */rs-core-capi | */decode-proto-rs | */rust-draw-list)
			cmd="cargo clippy --offline --all-targets -- -D warnings && $cmd"
			;;
		esac
		# web/gsw-rs is wasm-only (its executor is cfg(target_arch = "wasm32")) and has no host-runnable
		# test: check the target it ships on, run its tests in Node's WASM runtime (test-tweens.sh; the
		# leg already holds the shared quiet lock), then test the native canvas-items crate it links.
		case "$crate" in
		*/web/gsw-rs)
			cmd="cargo check --offline --release --target wasm32-unknown-unknown --all-targets && RS_TWEEN_TEST_LOCKED=1 bash test-tweens.sh '$dir/run' && RS_TWEEN_TEST_LOCKED=1 bash test-tweens.sh --world3d '$dir/run-world3d' && cd '$REPO_ROOT/packages/canvas-rs/rust-prototype' && cargo test --offline --release --features canvas-items --lib && cargo test --offline --release --features world3d --lib"
			;;
		esac
		launch "$dir" -- bash "$Q" shared --label "validate:cargo:$(basename "$crate")" -- \
			bash -c "cd '$REPO_ROOT/$crate' && $cmd" >"$dir/run.log" 2>&1 || rc=$?
		;;
	receiver-wt)
		# The capture tree (rs_live_host) and the adapter first; the runner builds the net module
		# and takes the quiet lock itself. Both builds are no-ops when fresh.
		launch "$dir" -- bash -c 'bash "$1" && bash "$2" --no-test && bash "$3" --out "$4"' _ \
			"$SCRIPT_DIR/build-capture.sh" "$SCRIPT_DIR/build-rs-core-ext.sh" \
			"$SCRIPT_DIR/test/run-receiver-wt.sh" "$dir/run" >"$dir/run.log" 2>&1 || rc=$?
		;;
	rigid3d-replay)
		# The replays play recorded streams, so they need the receiver's adapter but no capture build.
		# The project is imported once, then the two sets and the self-tests of their checkers run side
		# by side. Each leg takes the quiet lock, and a part that fails does not stop the others.
		launch "$dir" -- bash -c 'bash "$1/build-rs-core-ext.sh" --no-test && source "$1/lib/receiver-engine.sh" &&
			receiver_prepare "$2" && receiver_import && mkdir -p "$3" || exit
			bash "$2/tests/rigid3d/run-rigid3d-replay.sh" "$3/v1" >"$3/v1.log" 2>&1 & v1=$!
			bash "$2/tests/rigid3d/run-materials-replay.sh" "$3/v2" >"$3/v2.log" 2>&1 & v2=$!
			(cd "$2/tests/rigid3d" && python3 replay-rigid3d-peer.py --self-test &&
				python3 replay-materials-peer.py self-test) >"$3/self-test.log" 2>&1 & checks=$!
			rc=0; wait $v1 || rc=1; wait $v2 || rc=1; wait $checks || rc=1
			tail -n 5 "$3/v1.log" "$3/v2.log" "$3/self-test.log"; exit $rc' _ \
			"$SCRIPT_DIR" "$EXPERIMENT_DIR/receiver" "$dir/run" >"$dir/run.log" 2>&1 || rc=$?
		;;
	rigid3d-live)
		# Capture comes from the setup phase or the hosted build artifact.
		# Hosted setup also supplies a source-keyed receiver adapter.
		launch "$dir" -- bash -ec '
			bash "$1/run-rigid3d-live.sh" --self-test
			for file in "$2" "${2%/*}/librender_stream_capture.so"; do
				[ -s "$file" ] || { echo "rigid3d-live: missing $file (run build-capture.sh)" >&2; exit 2; }
			done
			if [ "${GITHUB_ACTIONS:-}" != true ]; then bash "$1/build-rs-core-ext.sh" --no-test; fi
			bash "$1/run-rigid3d-live.sh" "$3"
			if [ "${GITHUB_ACTIONS:-}" = true ]; then exit; fi
			bash "$1/run-rigid3d-live.sh" "$3/browser" b
			# The control clicks on B where A is planned. Only that finding proves the check.
			rc=0
			bash "$1/run-rigid3d-live.sh" "$3/control" bx >"$3/control.log" 2>&1 || rc=$?
			if [ "$rc" != 1 ] || grep "found in:" "$3/control.log" || ! grep "^run bx browser AssertionError .*: B instead of A: wrong pick$" "$3/control.log"; then
				cat "$3/control.log"
				echo "rigid3d-live: the control bx ended with $rc, not with a wrong pick" >&2
				exit 1
			fi' _ \
			"$SCRIPT_DIR" "$EXT" "$dir/run" >"$dir/run.log" 2>&1 || rc=$?
		;;
	input-godot)
		launch "$dir" -- bash "$Q" shared --label validate:input-godot -- \
			bash -c "cd '$REPO_ROOT' && mise exec -- pnpm test:input-godot" >"$dir/run.log" 2>&1 || rc=$?
		;;
	bench-instr)
		# R4: instruction counts, so load cannot disturb them: no timing lock, a shared one for the build
		launch "$dir" -- bash "$Q" shared --label validate:bench-instr -- \
			bash "$SCRIPT_DIR/bench-instr.sh" --out "$dir/run" >"$dir/run.log" 2>&1 || rc=$?
		;;
	pnpm-test)
		launch "$dir" -- bash "$Q" shared --label validate:pnpm-test -- bash -c "cd '$REPO_ROOT' && mise exec -- pnpm test" \
			>"$dir/run.log" 2>&1 || rc=$?
		;;
	canvas-pixel)
		launch "$dir" -- bash "$SCRIPT_DIR/run-canvas-pixel.sh" --out "$dir/run" \
			>"$dir/run.log" 2>&1 || rc=$?
		;;
	native)
		local gate core sab runner
		gate="$(field gate)"
		core="$(field core)"
		sab="$(field sabotage)"
		runner="$SCRIPT_DIR/run-${gate}.sh"
		local -a env=(RS_RECEIVER_CORE="$core" ${FAST_ENV[@]+"${FAST_ENV[@]}"})
		[ "$sab" = true ] || env+=(RS_SABOTAGE_TIER=skip)
		[ "$(field phase)" = timing ] || env+=(${SHADOW_ENV[@]+"${SHADOW_ENV[@]}"})
		# a remote leg shard (remote-validate.yml matrix.legs, lib/remote-matrix.py; never set locally):
		# the runner's --legs, one part of its groups; the merge folds the shards into the run's row
		local -a legs=()
		[ -z "${RS_VALIDATE_LEGS:-}" ] || legs=(--legs "$RS_VALIDATE_LEGS")
		launch "$dir" "${env[@]}" -- bash "$runner" --extension "$EXT" --calibration "$CAL" --out "$dir/run" \
			${legs[@]+"${legs[@]}"} >"$dir/run.log" 2>&1 || rc=$?
		# The tier verdict: with sabotage skipped, exactly the checks that name a skipped sabotage
		# leg may fail (lib/tier-verdict.py); a run with every leg keeps the runner's own verdict
		# (apart from typed unavailable rows, below).
		if [ "$sab" != true ]; then
			python3 "$SCRIPT_DIR/lib/tier-verdict.py" --run "$dir/run" --sabotage-skipped --runner-rc "$rc" \
				>"$dir/tier-verdict.json" 2>&1 && rc=0 || rc=$? # 3: incomplete
			judged=1
		fi
		# A rust-core full run with every leg feeds gate 7's source cache (a leg shard holds only part
		# of the groups, so it never does).
		if [ "$rc" = 0 ] && [ "$core" = rust ] && [ "$sab" = true ] && [ "$gate" != gate-minus1 ] && [ "$gate" != hc1 ] &&
			[ -z "${RS_VALIDATE_STUB:-}" ] && [ -z "${RS_VALIDATE_LEGS:-}" ]; then
			(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/gate7-tool.ts" \
				source-provenance --extension "$EXT" --calibration "$CAL" --out "$dir/run/gate7-source.json") >>"$dir/run.log" 2>&1 &&
				bash "$SCRIPT_DIR/source-cache.sh" publish "$(bash "$SCRIPT_DIR/source-cache.sh" key)" "$gate" all "$dir/run" \
					>"$dir/source-cache.txt" 2>&1 || true
		fi
		;;
	g7 | g7live | g7x)
		local groups
		groups="$(field groups)"
		# R3: a remote job runs one group of a multi-group gate 7 run (remote-validate.yml's matrix,
		# RS_VALIDATE_GROUPS; never set locally): the run keeps its id, the merge folds the jobs
		if [ -n "${RS_VALIDATE_GROUPS:-}" ]; then
			groups="$(python3 -c 'import sys; w=set(sys.argv[2].split(",")); print(",".join(g for g in sys.argv[1].split(",") if g in w))' \
				"$groups" "$RS_VALIDATE_GROUPS")"
			if [ -z "$groups" ]; then
				echo "validate-increment: $id has none of RS_VALIDATE_GROUPS=$RS_VALIDATE_GROUPS" >"$dir/run.log"
				echo 2 >"$dir/rc"
				echo 0 >"$dir/wall_s"
				echo "validate-increment: $id rc=2 (no group of RS_VALIDATE_GROUPS)"
				return
			fi
		fi
		local -a args=(--legs "$groups" --out "$dir/run" --extension "$EXT" --calibration "$CAL")
		[ "$kind" = g7 ] && args+=(--make-sources)
		[ "$kind" = g7live ] && args+=(--live)
		local -a genv=()
		[ "$(field phase)" = timing ] || genv+=(${SHADOW_ENV[@]+"${SHADOW_ENV[@]}"})
		launch "$dir" ${genv[@]+"${genv[@]}"} -- bash "$SCRIPT_DIR/run-gate7.sh" "${args[@]}" >"$dir/run.log" 2>&1 || rc=$?
		;;
	esac
	# Rejudge a selected run through the tier verdict and record any excused rows.
	if [ "$judged" = 0 ] && [ "$rc" = 1 ] && [ -f "$dir/run/result.json" ]; then
		python3 "$SCRIPT_DIR/lib/tier-verdict.py" --run "$dir/run" --runner-rc "$rc" \
			>"$dir/tier-verdict.json" 2>&1 && rc=0 || rc=$? # 3: incomplete
	elif [ "$judged" = 0 ] && [ "$rc" = 0 ] && [ -n "${RS_SKIP_TIMING_GROUPS:-}" ] && [ -f "$dir/run/result.json" ]; then
		# R3: a remote run that passed still lists the timing groups it skipped (a gate 7 run's
		# sources excuse theirs inside source-run-valid, so its runner exits 0): the verdict is
		# recorded for the summary's skipped_remote[], never to change the runner's pass
		python3 "$SCRIPT_DIR/lib/tier-verdict.py" --run "$dir/run" --runner-rc 0 >"$dir/tier-verdict.json" 2>&1 || true
	fi
	# HC4a: the shadow oracle's account of a run that had it on; a mismatch fails the run.
	if [ "${#SHADOW_ENV[@]}" -gt 0 ] && [ -d "$dir/run" ] && [ "$(field phase)" != timing ] &&
		{ [ "$kind" = native ] || [ "$kind" = g7 ] || [ "$kind" = g7live ]; }; then
		python3 "$SCRIPT_DIR/lib/hc-shadow-scan.py" "$dir/run" >"$dir/hc-shadow.json" 2>&1 || rc=1
	fi
	echo "$rc" >"$dir/rc"
	python3 -c "import sys; print(round(float(sys.argv[2].replace(',','.')) - float(sys.argv[1].replace(',','.')), 1))" \
		"$t0" "$EPOCHREALTIME" >"$dir/wall_s"
	echo "validate-increment: $id rc=$rc ($(cat "$dir/wall_s") s)"
}

# An --only id the plan does not contain would silently validate nothing ("0/0 runs pass"): say so.
if [ -n "$ONLY" ]; then
	python3 - "$OUT/plan.json" "$ONLY" <<'PY' >&2
import json, sys
planned = {r["id"] for r in json.load(open(sys.argv[1]))["runs"]}
bad = [i for i in sys.argv[2].split(",") if i and i not in planned]
if bad:
    print(f"validate-increment: WARNING --only {','.join(bad)}: not in this plan (it reaches: {', '.join(sorted(planned)) or 'nothing'}), so "
          "nothing runs for it. Force it in with --paths <a file it covers> or --milestone.")
PY
fi

mapfile -t RUNS < <(python3 -c "
import json, os, platform, sys
p = json.load(open(sys.argv[1]))
only = set(filter(None, sys.argv[2].split(',')))
phase = {'setup': 0, 'native': 1, 'g7': 2, 'timing': 3}
deferred = []
for r in p['runs']:
    if only and r['id'] not in only:
        continue
    if r.get('skip_reason'):
        deferred.append({'id': r['id'], 'reason': r['skip_reason']})
        continue
    if r['kind'] == 'macos' and platform.system() != 'Darwin' and not os.environ.get('RS_VALIDATE_STUB'):
        deferred.append({'id': r['id'], 'reason': 'needs scripts/remote-validate.sh --only macos'})
        continue
    print(f\"{phase[r['phase']]}\t{r['id']}\t{r['kind']}\t{json.dumps(r)}\")
json.dump(deferred, open(os.path.join(os.path.dirname(sys.argv[1]), 'deferred.json'), 'w'), indent=2)
" "$OUT/plan.json" "$ONLY")

python3 - "$OUT/deferred.json" <<'PY'
import json, sys
for r in json.load(open(sys.argv[1])):
    print(f"validate-increment: {r['id']} deferred: {r['reason']}")
PY

cost_block
t_all="$EPOCHREALTIME"
for phase in 0 1 2 3; do
	limit="$JOBS"
	[ "$phase" = 3 ] && limit="$TIMING_JOBS"
	for line in ${RUNS[@]+"${RUNS[@]}"}; do
		IFS=$'\t' read -r ph id kind js <<<"$line"
		[ "$ph" = "$phase" ] || continue
		while [ "$(jobs -rp | wc -l)" -ge "$limit" ]; do sleep 0.2; done
		run_one "$id" "$kind" "$js" &
	done
	wait
done

summary_rc=0
python3 "$SCRIPT_DIR/lib/validate-summary.py" "$OUT" "$t_all" "$EPOCHREALTIME" || summary_rc=$?
# Host deferrals are local dispatcher decisions, not changes to the shared/remote plan. Keep
# them out of the executed-run pass count and preserve any genuine runner failure above.
python3 - "$OUT" <<'PY' || exit 2
import json, os, pathlib, sys
out = pathlib.Path(sys.argv[1])
deferred = json.loads((out / "deferred.json").read_text())
summary_path = out / "validate-summary.json"
summary = json.loads(summary_path.read_text())
summary["deferred"] = deferred
ledger = out / "quiet-wait-ledger"
exhausted = pathlib.Path(str(ledger) + ".exhausted")
spent = sum(float(line) for line in ledger.read_text().splitlines())
# The failed acquisition is not a successful acquire in the ledger. Its sentinel records the
# cumulative spent value from the holder, so the summary includes the wait that exhausted it.
if exhausted.exists():
    spent = max([spent] + [float(line) for line in exhausted.read_text().splitlines()])
budget = float(os.environ.get("GSW_QUIET_WAIT_BUDGET_S") or 0)
summary["lock_wait_budget"] = {"budget_s": budget, "spent_s": round(spent, 3),
                               "exhausted": exhausted.exists()}
summary_path.write_text(json.dumps(summary, indent=2) + "\n")
print(f"validate-increment: {len(deferred)} runs deferred (see reasons above)")
if exhausted.exists():
    print(f"validate-increment: lock-wait budget exhausted (spent {spent:.3f} s of {budget:g} s): "
          "the verdicts above are INCOMPLETE, not code failures. Check quiet.sh status and rerun.")
PY
# Raw evidence of the passing runs goes last, after every phase, the source-cache publish and the
# summary have read it (lib/prune-run-evidence.py: recordings, stores, resources.jsonl). Failing
# runs stay whole; GSW_KEEP_EVIDENCE=1 keeps everything.
python3 "$SCRIPT_DIR/lib/prune-run-evidence.py" "$OUT" | tail -1 || true
[ ! -f "$GSW_QUIET_WAIT_LEDGER.exhausted" ] || exit 75
exit "$summary_rc"

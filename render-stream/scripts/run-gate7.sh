#!/usr/bin/env bash
# Native receiver and shared core checks.
#
#   bash run-gate7.sh --legs g7-0 --source gate0=/path/to/gate0-run
#   bash run-gate7.sh --legs g7-1 --make-sources
#   bash run-gate7.sh --live --legs g7-r,g7-p
#   bash run-gate7.sh --legs g7-dev,g7-bench
#
# g7-0 through g7-6, g7-55 and g7-8 exercise the core with native gate recordings. Pass --source
# with a comma-separated list of gateN=PATH or use --make-sources.
# g7-r and g7-p exercise native live rates and the presentation matrix.
# g7-dev captures and replays the pace fixture. g7-bench measures native replay
# over captured inputs (optional --bench-inputs and --repeats).
# --plan-only writes plans without launching anything.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
PACE_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate7-pace"
SCENE_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate6-scene"
HD_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate6-hd"
FIXTURE_DIR="$PACE_FIXTURE_DIR"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"

SOURCE_GROUPS=(0 1 2 3 4 5 55 6 8)
G8_SOURCE_LEGS=g8t,g8a,g8h,g8f,g8m,g8kp,g8ku,g8c,g8cg,g8w11,g8mm,g8pt,g8vp
KNOWN_GROUPS=(g7-0 g7-1 g7-2 g7-3 g7-4 g7-5 g7-55 g7-6 g7-8 g7-r g7-dev g7-bench g7-p)

# G7r: each receiver kind's g6c legs (lib/gate6c-legs.sh), and the native receivers' core.
G7R_PHASE=phase-60-r1,phase-60-r2,phase-60-r3,phase-60-r4,phase-60-r5
G7R_LATE=phase-60-late-poll-r1,phase-60-late-poll-r2,phase-60-late-poll-r3,phase-60-late-poll-r4,phase-60-late-poll-r5
G7R_LEGS_native="rate-baseline,$G7R_PHASE,$G7R_LATE"
# G7q (--credit-window 2): the window-2 lists (lib/gate7r-checks.ts g7rLegs(kind, 2)).
G7R_W2_LEGS_native="rate-baseline,$G7R_PHASE,sabotage-constrained-window-overrun"

OUT=""
LEGS_ARG=""
SOURCE_ARG=""
# GRT: the smoke tier's sabotage skip (lib/legs.sh) is for native gate runs only: a gate 7 source
# runs all of the source evidence, including sabotage recordings.
unset RS_SABOTAGE_TIER
MAKE_SOURCES=0
SOURCE_CACHE="${RS_SOURCE_CACHE:-1}"
SOURCE_KEY=""
declare -A SOURCE_CACHE_STATUS=()
HARNESS_ENV="desktop"
RECEIVER=""
BENCH_INPUTS=""
REPEATS=5
PLAN_ONLY=0
RS_BUILD=""
LIVE=0
EXTENSION="$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension"
CALIBRATION="$EXPERIMENT_DIR/calibration/godot-4.5.1-stable-linux-release.json"
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
HEADLESS_TIMEOUT_S=180
RENDERED_TIMEOUT_S=180
PACE_QUIT_FRAME=400
SCENE_QUIT_FRAME=400

usage() {
	sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
	case "$1" in
	--legs)
		LEGS_ARG="${2:-}"
		shift 2
		;;
	--out)
		OUT="${2:-}"
		shift 2
		;;
	--source)
		SOURCE_ARG="${2:-}"
		shift 2
		;;
	--make-sources)
		MAKE_SOURCES=1
		shift
		;;
	--no-source-cache)
		SOURCE_CACHE=0
		shift
		;;
	--env)
		HARNESS_ENV="${2:-}"
		shift 2
		;;
	--receiver)
		RECEIVER="${2:-}"
		shift 2
		;;
	--bench-inputs)
		BENCH_INPUTS="${2:-}"
		shift 2
		;;
	--repeats)
		REPEATS="${2:-}"
		shift 2
		;;
	--plan-only)
		PLAN_ONLY=1
		shift
		;;
	--live)
		LIVE=1
		shift
		;;
	--credit-window)
		# G7q/G7wd (fork F1): every live leg at this credit window (lib/gamescope.sh).
		export GATE7_CREDIT_WINDOW="$2"
		shift 2
		;;
	--rs-build)
		RS_BUILD="${2:-}"
		shift 2
		;;
	--extension)
		EXTENSION="${2:-}"
		shift 2
		;;
	--calibration)
		CALIBRATION="${2:-}"
		shift 2
		;;
	--binary)
		BINARY="${2:-}"
		shift 2
		;;
	-h | --help)
		usage
		exit 0
		;;
	--)
		# `pnpm render-stream:gate7 -- <flags>` forwards the separator itself (memory
		# pnpm-script-dashdash-forwarding).
		shift
		;;
	*)
		echo "run-gate7: unknown argument: $1" >&2
		exit 2
		;;
	esac
done
# G7wd (fork F1 resolved): a live run is at credit window 2 unless --credit-window 1 says otherwise.
[ "$LIVE" = 1 ] && export GATE7_CREDIT_WINDOW="${GATE7_CREDIT_WINDOW:-2}"

tool() {
	(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/gate7-phone-tool.ts" "$@")
}

if [ "$HARNESS_ENV" != desktop ] || { [ -n "$RECEIVER" ] && [ "$RECEIVER" != native ]; }; then
	echo "run-gate7: expected --env desktop and --receiver native" >&2
	exit 2
fi
RECEIVER=native

GROUPS_RUN=()
if [ -n "$LEGS_ARG" ]; then
	IFS=',' read -r -a requested <<<"$LEGS_ARG"
	for group in "${requested[@]}"; do
		case " ${KNOWN_GROUPS[*]} " in
		*" $group "*) ;;
		*)
			echo "run-gate7: unknown leg group: $group (known: ${KNOWN_GROUPS[*]})" >&2
			exit 2
			;;
		esac
		case "$LIVE:$group" in
		1:g7-r | 1:g7-p | 0:g7-0 | 0:g7-1 | 0:g7-2 | 0:g7-3 | 0:g7-4 | 0:g7-5 | 0:g7-55 | 0:g7-6 | 0:g7-8 | 0:g7-dev | 0:g7-bench) ;;
		*)
			echo "run-gate7: $group does not run in the selected live or file mode" >&2
			exit 2
			;;
		esac
		GROUPS_RUN+=("$group")
	done
fi

if [ -z "$OUT" ]; then
	OUT="$REPO_ROOT/artifacts/render-stream/gate7/$(date -u +%Y%m%dT%H%M%SZ)"
fi
if [ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
	echo "run-gate7: $OUT already holds files; pass a fresh --out" >&2
	exit 1
fi
mkdir -p "$OUT"
OUT="$(realpath "$OUT")"

# Each runner takes the quiet lock for its own legs.
source "$SCRIPT_DIR/lib/quiet.sh"
QUIET_LOG="$OUT/quiet-lock.jsonl"
QUIET_T0="$EPOCHREALTIME"
# Journal phase boundaries before the judge can block or be killed. These are diagnostics only.
printf '{"stage":"runner","event":"start","epoch_s":%s}\n' "${EPOCHREALTIME/,/.}" >"$OUT/runner-timing.jsonl"
gate7_heartbeat() {
	[ -n "${RS_PHASE_LOG:-}" ] || return 0
	printf 'render-stream phase %s judge %s %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$1" "$OUT${2:+ $2}" >>"$RS_PHASE_LOG" || true
}
gate7_checker() {
	local rc=0
	gate7_heartbeat start
	printf '{"stage":"judge","event":"start","epoch_s":%s}\n' "${EPOCHREALTIME/,/.}" >>"$OUT/runner-timing.jsonl"
	quiet_run shared run-gate7:checker -- "$@" || rc=$?
	# A source run may have left out timing groups for want of approval (lib/legs.sh).
	if [ -n "$(find "$OUT" -name quiet-not-run.txt -print -quit)" ]; then
		echo "run-gate7: INCOMPLETE, not a pass: a source run left out timing groups that need approved quiet time" >&2
		[ "$rc" != 0 ] || rc=1
	fi
	gate7_heartbeat end "exit=$rc"
	printf '{"stage":"judge","event":"end","epoch_s":%s,"exit_code":%s}\n' "${EPOCHREALTIME/,/.}" "$rc" >>"$OUT/runner-timing.jsonl"
	quiet_summary "$OUT" "$(quiet__secs "$QUIET_T0" "$EPOCHREALTIME")" | sed 's/^/run-gate7: /' >&2
	printf '{"stage":"runner","event":"end","epoch_s":%s,"exit_code":%s}\n' "${EPOCHREALTIME/,/.}" "$rc" >>"$OUT/runner-timing.jsonl"
	return "$rc"
}
echo "run-gate7: evidence directory: $OUT (groups: ${GROUPS_RUN[*]:-none}; env: $HARNESS_ENV)"

# D21 sources (G7e): --source gate0=<dir>, or --make-sources below.
declare -A SOURCES=()
if [ -n "$SOURCE_ARG" ]; then
	IFS=',' read -r -a pairs <<<"$SOURCE_ARG"
	for pair in "${pairs[@]}"; do
		SOURCES["${pair%%=*}"]="$(realpath "${pair#*=}")"
	done
fi
printf '{"env": "%s", "device": %s, "receiver": %s, "groups": "%s", "plan_only": %s}\n' "$HARNESS_ENV" \
	null "$([ -n "$RECEIVER" ] && echo "\"$RECEIVER\"" || echo null)" \
	"${GROUPS_RUN[*]:-}" "$([ "$PLAN_ONLY" = 1 ] && echo true || echo false)" >"$OUT/run.json"

has_group() {
	case " ${GROUPS_RUN[*]:-} " in
	*" $1 "*) return 0 ;;
	*) return 1 ;;
	esac
}

# These groups measure rates and cost under the exclusive lock, and are only ever asked for by name.
if [ "$PLAN_ONLY" != 1 ] && { has_group g7-r || has_group g7-p || has_group g7-bench; } && ! quiet_approved; then
	exit 77
fi

# --- Plans (always, cheap). -----------------------------------------------------------------
if has_group g7-bench; then
	plan_args=(plan --group g7-bench --out "$OUT/g7-bench/plan.json")
	[ -n "$BENCH_INPUTS" ] && plan_args+=(--inputs "$BENCH_INPUTS")
	tool "${plan_args[@]}"
fi
if [ "$PLAN_ONLY" = "1" ]; then
	echo "run-gate7: --plan-only: plans written, nothing launched"
	exit 0
fi

g7tool() {
	(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/gate7-tool.ts" "$@")
}

# GRT source cache (source-cache.sh): source_cache_lookup <gate> <legs|all> sets SOURCES[<gate>]
# on a hit; source_cache_publish <gate> <legs|all> copies a passing made source in.
source_cache_key() {
	[ -z "$SOURCE_KEY" ] || return 0
	SOURCE_KEY="$(g7tool source-key --extension "$EXTENSION" --calibration "$(realpath -m "$CALIBRATION")" | tail -1)" || SOURCE_KEY=""
	if ! [[ $SOURCE_KEY =~ ^[0-9a-f]{32}$ ]]; then
		echo "run-gate7: WARNING: no source key ($SOURCE_KEY); the source cache is off for this run" >&2
		SOURCE_KEY=""
		SOURCE_CACHE=0
		return 1
	fi
}
source_cache_lookup() {
	[ "$SOURCE_CACHE" = 1 ] || return 1
	source_cache_key || return 1
	local hit
	hit="$(bash "$SCRIPT_DIR/source-cache.sh" lookup "$SOURCE_KEY" "$1" "$2" --lease $$)" || {
		SOURCE_CACHE_STATUS[$1]="miss"
		return 1
	}
	SOURCES[$1]="$hit"
	SOURCE_CACHE_STATUS[$1]="hit"
	echo "run-gate7: $1 source: cache hit $hit (key $SOURCE_KEY)" >&2
}
# GRT4a single flight: source_cache_flight <gate> before a lookup that may lead to making the
# source, source_cache_land <gate> after its publish (or a hit). A second run missing the same key
# and gate waits for the first maker, then hits (source-cache.sh "Single flight").
source_cache_flight() {
	[ "$SOURCE_CACHE" = 1 ] || return 0
	source_cache_key || return 0
	bash "$SCRIPT_DIR/source-cache.sh" flight "$SOURCE_KEY" "$1" $$ || true
}
source_cache_land() {
	[ "$SOURCE_CACHE" = 1 ] && [ -n "$SOURCE_KEY" ] || return 0
	bash "$SCRIPT_DIR/source-cache.sh" land "$SOURCE_KEY" "$1" $$ || true
}
source_cache_publish() {
	[ "$SOURCE_CACHE" = 1 ] || return 0
	source_cache_key || return 0
	local at
	if at="$(bash "$SCRIPT_DIR/source-cache.sh" publish "$SOURCE_KEY" "$1" "$2" "${SOURCES[$1]}")"; then
		SOURCE_CACHE_STATUS[$1]="published"
		echo "run-gate7: $1 source published to $at" >&2
	else
		SOURCE_CACHE_STATUS[$1]="not-published"
	fi
}

if [ "$LIVE" = "1" ]; then
	if ! has_group g7-r && ! has_group g7-p; then
		echo "run-gate7: --live requires g7-r or g7-p" >&2
		exit 2
	fi
	if [ ! -f "$EXTENSION" ]; then
		echo "run-gate7: --live needs the capture extension ($EXTENSION)" >&2
		exit 1
	fi
	EXTENSION="$(realpath "$EXTENSION")"
	if [ ! -f "$EXPERIMENT_DIR/receiver/ext/build/librs_core_ext.so" ]; then
		bash "$SCRIPT_DIR/build-rs-core-ext.sh" --no-test >"$OUT/build-rs-core-ext.log" 2>&1
	fi
	mkdir -p "$OUT/gate6"
	if has_group g7-r; then
		g7r_legs="$G7R_LEGS_native"
		[ "$GATE7_CREDIT_WINDOW" = 2 ] && g7r_legs="$G7R_W2_LEGS_native"
		g7r_legs="${G7R_LEGS:-$g7r_legs}"
		G6C_STRESS_SELECTION="${G7R_LEGS:-}" G6C_LEGS="$g7r_legs" \
			bash "$SCRIPT_DIR/run-gate6.sh" --extension "$EXTENSION" --calibration "$CALIBRATION" \
			--binary "$BINARY" --out "$OUT/gate6/rates-native" --legs g6c >"$OUT/gate6/rates-native.log" 2>&1 ||
			echo "run-gate7: native g7-r exited $? (see gate6/rates-native.log)" >&2
	fi
	if has_group g7-p; then
		for w in ${G7P_WINDOWS:-1 2}; do
			run="$OUT/gate6/matrix-native-w$w"
			G7P_MATRIX=1 GATE7_CREDIT_WINDOW="$w" \
				bash "$SCRIPT_DIR/run-gate6.sh" --extension "$EXTENSION" --calibration "$CALIBRATION" \
				--binary "$BINARY" --out "$run" --legs g6p >"$run.log" 2>&1 ||
				echo "run-gate7: native g7-p window $w exited $? (see $run.log)" >&2
		done
	fi
	cd "$REPO_ROOT"
	set +e
	gate7_checker mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/check-gate7.ts" --out "$OUT" --legs "$LEGS_ARG" --live --receiver native \
		${G7P_WINDOWS:+--g7p-windows "${G7P_WINDOWS// /,}"} ${G7P_DECLARED:+--g7p-scenarios "$G7P_DECLARED"}
	exit $?
fi

CHECK_ARGS=(--out "$OUT" --legs "$LEGS_ARG" --receiver native --extension "$EXTENSION" --calibration "$CALIBRATION")
SOURCE_GATES=()
for g in "${SOURCE_GROUPS[@]}"; do
	has_group "g7-$g" || continue
	SOURCE_GATES+=("$g")
done
if [ "${#SOURCE_GATES[@]}" -gt 0 ]; then
	if [ ! -f "$EXTENSION" ]; then
		echo "run-gate7: source groups need the capture extension ($EXTENSION; build-capture.sh or --extension)" >&2
		exit 1
	fi
	EXTENSION="$(realpath "$EXTENSION")"
fi
for g in "${SOURCE_GATES[@]}"; do
	if [ -z "${SOURCES[gate$g]:-}" ]; then
		if [ "$MAKE_SOURCES" = 0 ]; then
			continue
		fi
		source_legs=()
		case "$g" in
		55) source_legs=(--legs g55b,g55c,g55d,g55e) ;;
		6) source_legs=(--legs g6a,g6h,g6b) ;;
		8) source_legs=(--legs "$G8_SOURCE_LEGS") ;;
		esac
		cache_legs="${source_legs[1]:-all}"
		source_cache_flight "gate$g"
		source_cache_lookup "gate$g" "$cache_legs" && source_cache_land "gate$g" && continue
		echo "run-gate7: making the gate $g source run (run-gate$g.sh)" >&2
		set +e
		bash "$SCRIPT_DIR/run-gate$g.sh" --extension "$EXTENSION" --calibration "$(realpath -m "$CALIBRATION")" \
			--out "$OUT/sources-made/gate$g" "${source_legs[@]}"
		gate_exit=$?
		set -e
		echo "run-gate7: run-gate$g.sh exit=$gate_exit (see the source report)" >&2
		SOURCES[gate$g]="$OUT/sources-made/gate$g"
		mkdir -p "${SOURCES[gate$g]}"
		g7tool source-provenance --extension "$EXTENSION" --calibration "$(realpath -m "$CALIBRATION")" \
			--out "${SOURCES[gate$g]}/gate7-source.json" --runner-exit "$gate_exit"
		if [ "$gate_exit" = 0 ] || { [ "$gate_exit" = 1 ] &&
			python3 "$SCRIPT_DIR/lib/tier-verdict.py" --run "${SOURCES[gate$g]}" --runner-rc "$gate_exit" >/dev/null; }; then
			source_cache_publish "gate$g" "$cache_legs"
		fi
		source_cache_land "gate$g"
	fi
done
{
	printf '{"sources": {'
	first=1
	for key in "${!SOURCES[@]}"; do
		[ "$first" = 1 ] || printf ', '
		first=0
		printf '"%s": "%s"' "$key" "${SOURCES[$key]}"
	done
	printf '}, "make_sources": %s, "source_key": "%s", "source_cache": {' \
		"$([ "$MAKE_SOURCES" = 1 ] && echo true || echo false)" "$SOURCE_KEY"
	first=1
	for key in "${!SOURCE_CACHE_STATUS[@]}"; do
		[ "$first" = 1 ] || printf ', '
		first=0
		printf '"%s": "%s"' "$key" "${SOURCE_CACHE_STATUS[$key]}"
	done
	printf '}}\n'
} >"$OUT/sources.json"

# --- Godot plumbing (desktop captures and rendered legs only). ------------------------------
NEED_GODOT=0
if has_group g7-dev || has_group g7-bench; then NEED_GODOT=1; fi

if [ "$NEED_GODOT" = "1" ]; then
	for f in "$EXTENSION" "$CALIBRATION"; do
		if [ ! -f "$f" ]; then
			echo "run-gate7: $f not found (build-capture.sh, or pass --extension/--calibration)" >&2
			exit 1
		fi
	done
	if [ ! -x "$BINARY" ]; then
		echo "run-gate7: binary not found or not executable: $BINARY" >&2
		exit 1
	fi
	EXTENSION="$(realpath "$EXTENSION")"
	CALIBRATION="$(realpath -m "$CALIBRATION")"
	BINARY="$(realpath "$BINARY")"
	printf '{"path": "%s", "sha256": "%s"}\n' "$BINARY" "$(sha256sum "$BINARY" | awk '{print $1}')" >"$OUT/binary.json"
	# shellcheck source=lib/gamescope.sh
	source "$SCRIPT_DIR/lib/gamescope.sh"
	receiver_prepare "$RECEIVER_DIR" "$OUT"
	receiver_import "$OUT/receiver-import.log"
	set -euo pipefail
	HAVE_STRACE=0
	command -v strace >/dev/null 2>&1 && HAVE_STRACE=1
	CURRENT_CHILD_PID=""
	cleanup() {
		if [ -n "${CURRENT_CHILD_PID:-}" ] && kill -0 "$CURRENT_CHILD_PID" 2>/dev/null; then
			echo "run-gate7: stopping owned process $CURRENT_CHILD_PID" >&2
			kill "$CURRENT_CHILD_PID" 2>/dev/null || true
		fi
		if [ -n "${GS_RUN_DIR:-}" ]; then
			gs_teardown "$GS_RUN_DIR" || true
		fi
	}
	trap cleanup EXIT
	RECORDING_NAME=recording.rs2
	PATCH_RECORDING_NAME=recording-patch.rs2
	CAPTURE_WITH_PATCH=1
	LEGS_LOG="run-gate7"
	# shellcheck source=lib/legs.sh
	source "$SCRIPT_DIR/lib/legs.sh"
fi

godot_import() {
	local dir="$1" project="$2"
	LEG_ENV=()
	if [[ "$project" == "$RECEIVER_DIR" ]]; then
		run_headless "$dir" none -- "$RECEIVER_EDITOR" --headless --path "$project" --import
	else
		run_headless "$dir" none -- mise exec -- godot --headless --path "$project" --import
	fi
	if [ "$(cat "$dir/exit-code.txt")" != "0" ]; then
		echo "run-gate7: import of $project failed, see $dir/stdout.log" >&2
		exit 1
	fi
}

# capture_into <dir> <fixture> <quit frame | ""> [extra env...]: headless capture host, both sinks
# and the store, GRC_ROOT_SIZE=enforce-min-size (as every gate 6 capture).
capture_into() {
	local dir="$1" fixture="$2" quit="$3"
	shift 3
	CAPTURE_FIXTURE_DIR="$fixture"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size "$@")
	run_capture "$dir" "$quit" none
}

# --- g7-dev ----------------------------------------------------------------------------------
run_g7_dev_desktop() {
	local P="$OUT/g7-dev/pace"
	mkdir -p "$P/import"
	echo "run-gate7: g7-dev: pace import (fixture, receiver)"
	godot_import "$P/import/fixture" "$PACE_FIXTURE_DIR"
	godot_import "$P/import/receiver" "$RECEIVER_DIR"
	echo "run-gate7: g7-dev: pace capture (400 frames, full + patch sinks)"
	capture_into "$P/capture" "$PACE_FIXTURE_DIR" "$PACE_QUIT_FRAME"
	echo "run-gate7: g7-dev: bringing up private gamescope 640x360"
	gs_start 640 360 "$OUT/gamescope-g7-dev"
	echo "run-gate7: g7-dev: pace reference (rendered, 8 shots)"
	mkdir -p "$P/reference/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$P/reference/shots" RS_FIXTURE_STEP_LOG="$P/reference/steps.jsonl")
	run_rendered "$P/reference" "$PACE_FIXTURE_DIR"
	echo "run-gate7: g7-dev: pace receiver (full sink)"
	run_rendered_receiver "$P/capture" "$P/receiver"
	echo "run-gate7: g7-dev: pace receiver-patch (patch sink)"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$P/capture" "$P/receiver-patch"
	gs_teardown "$OUT/gamescope-g7-dev"
	GS_RUN_DIR=""
}

# --- g7-bench --------------------------------------------------------------------------------
run_g7_bench() {
	local B="$OUT/g7-bench" inputs="$BENCH_INPUTS"
	mkdir -p "$B"
	if [ -z "$inputs" ]; then
		local I="$B/inputs"
		mkdir -p "$I/import"
		echo "run-gate7: g7-bench: importing the three fixtures and the receiver"
		godot_import "$I/import/scene" "$SCENE_FIXTURE_DIR"
		godot_import "$I/import/hd" "$HD_FIXTURE_DIR"
		godot_import "$I/import/pace" "$PACE_FIXTURE_DIR"
		godot_import "$I/import/receiver" "$RECEIVER_DIR"
		echo "run-gate7: g7-bench: capture scene (gate6-scene animate, 400 frames)"
		capture_into "$I/scene/capture" "$SCENE_FIXTURE_DIR" "$SCENE_QUIT_FRAME" RS_FIXTURE_VARIANT=animate
		echo "run-gate7: g7-bench: capture hd (gate6-hd native, its own 122-frame timeline)"
		capture_into "$I/hd/capture" "$HD_FIXTURE_DIR" ""
		echo "run-gate7: g7-bench: capture pace (400 frames)"
		capture_into "$I/pace/capture" "$PACE_FIXTURE_DIR" "$PACE_QUIT_FRAME"
		tool bench-inputs --root "$I" --out "$I/inputs.json"
		inputs="$I/inputs.json"
	fi
	local -a common=(--inputs "$inputs" --repeats "$REPEATS")
	bench() {
		(cd "$REPO_ROOT" && mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/gate7-bench.ts" "$@") ||
			echo "run-gate7: gate7-bench $* exited $?" >&2
	}
	if [ -n "$BENCH_INPUTS" ]; then
		godot_import "$B/import-receiver" "$RECEIVER_DIR"
	fi
	echo "run-gate7: g7-bench: native arm (receiver.gd file mode, headless)"
	bench --arm native "${common[@]}" --out "$B" --binary "$RECEIVER_BINARY" --receiver-dir "$RECEIVER_DIR"
}

if [ "${#SOURCE_GATES[@]}" -gt 0 ]; then
	SRC_LIST=""
	for g in "${SOURCE_GATES[@]}"; do
		[ -n "${SOURCES[gate$g]:-}" ] && SRC_LIST+="${SRC_LIST:+,}gate$g=${SOURCES[gate$g]}"
	done
fi
if [ -n "${SRC_LIST:-}" ]; then
	CHECK_ARGS+=(--source "$SRC_LIST")
	# Exercise the shared core once per source run.
	if [ -z "$RS_BUILD" ]; then
		bash "$SCRIPT_DIR/build-rs-core.sh" >"$OUT/build-rs-core.log" 2>&1 || {
			echo "run-gate7: build-rs-core.sh failed, see $OUT/build-rs-core.log" >&2
			exit 1
		}
		RS_BUILD="$REPO_ROOT/artifacts/render-stream/rs-core/$(sed -n 's/^sha=//p' "$OUT/build-rs-core.log" | tail -1)"
	fi
	RS_BUILD="$(realpath "$RS_BUILD")"
	mkdir -p "$OUT/rs-core"
	logged() {
		local log="$1"
		shift
		set +e
		"$@" >"$log" 2>&1
		echo "$?" >"$log.exit"
		set -e
	}
	echo "run-gate7: goldens through the core (native, wasm) and the differential" >&2
	logged "$OUT/rs-core/goldens-native.log" "$RS_BUILD/bin/rs-core-check" goldens --dir "$EXPERIMENT_DIR/protocol"
	logged "$OUT/rs-core/goldens-wasm.log" node "$SCRIPT_DIR/test/self-test-rs-core-wasm.mjs" --build "$RS_BUILD"
	g7tool source-inputs --source "$SRC_LIST" --out "$OUT/rs-core/source-inputs.json"
	logged "$OUT/rs-core/self-test-rs-core.log" bash -c "cd '$REPO_ROOT' && mise exec -- pnpm exec tsx --conditions=development '$SCRIPT_DIR/test/self-test-rs-core.ts' --inputs '$OUT/rs-core/source-inputs.json' --rs-core-check '$RS_BUILD/bin/rs-core-check'"
	if [ -n "${SOURCES[gate1]:-}" ] && has_group g7-1; then
		mkdir -p "$OUT/gate1"
		logged "$OUT/gate1/ordering-model.log" env \
			RS_CORE_ORDERING_RECORDING="${SOURCES[gate1]}/capture/recording.rs2" \
			RS_CORE_ORDERING_SEQS="$(cat "${SOURCES[gate1]}/receiver/shot-seqs.txt" 2>/dev/null || true)" \
			cargo test --offline --release --manifest-path "$EXPERIMENT_DIR/rs-core/Cargo.toml" \
			ordering_model -- --nocapture
	fi
fi
if has_group g7-dev; then
	run_g7_dev_desktop
fi
if has_group g7-bench; then
	run_g7_bench
fi

echo "run-gate7: running check-gate7.ts" >&2
cd "$REPO_ROOT"
gate7_checker mise exec -- pnpm exec tsx --conditions=development \
	"$SCRIPT_DIR/check-gate7.ts" "${CHECK_ARGS[@]}"

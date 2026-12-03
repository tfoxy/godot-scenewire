#!/usr/bin/env bash
# Gate 2 runner: drives fixtures/gate2/ through the legs
# for the groups that have landed, then runs check-gate2.ts.
#
#   bash run-gate2.sh --extension /abs/path/render_stream_capture.gdextension \
#     --calibration /abs/path/record.json [--binary /abs/path/linux_release.x86_64] [--out DIR] \
#     [--legs g2a,g2b,g2c,g2e,g2f]
#
# --extension and --calibration are required; without them the runner refuses before doing
# anything. --binary defaults to the pinned 4.5.1 release template. --out defaults to
# artifacts/render-stream/gate2/<UTC>/ and must not already hold files. --legs selects leg groups
# (comma-separated); the default is every group whose increment has landed: g2a (G2a: the fixture,
# its rendered reference and a same-build repeat, the extension-armed reference, the RS call
# census and the copy at the hook), g2b (G2b2: render-stream/2 with textures -- the store,
# inline records, cold/warm/patch/inline receivers, a live inline host, the unsupported variant
# and the sabotages), g2c (G2c2: live resources over HTTP -- live hosts serving payloads by
# hash with pins and retirement, rendered and headless live receivers fetching before they apply,
# warm, replay, stall, reconnect and animate legs, and the unpin, drop-resource and live
# wrong-hash sabotages), g2d (G2d: CanvasTexture -- per-command filter/repeat, the canvas-normal
# variant and its omit-op sabotage on a rendered host, and the typed headless refusal) and g2e
# (G2e: bearer-token authorization on the WebSocket upgrade and on every resource GET -- a
# live-auth leg with tokens, a receiver that sends none, and a receiver whose resource GETs carry
# the wrong token while its upgrade carries the right one). g2b, g2c and g2d need g2a's captures and
# reference, and g2d also needs g2b's, so each only runs together with the groups it needs; g2e
# needs none of them (three fresh live hosts of its own).
#
# g2f is OPT-IN (never in the default set, never reported not-run): the headless CanvasTexture
# shim experiment (GRC_HEADLESS_CANVAS_TEXTURE=synthesize). It is standalone -- its own import (when g2a did not
# run), its own rendered `canvas` reference, headless shim captures with rendered receivers, an
# omit-op sabotage, the explicit-off control, and the refusals on a rendered host and on an
# invalid value. Pass it explicitly: --legs g2f, or with the others.
#
# NEVER Xvfb and never a desktop window: rendered legs share ONE private
# `gamescope --backend headless` per group (scripts/lib/gamescope.sh). Headless legs strip DISPLAY
# and WAYLAND_DISPLAY. Every launch strips every inherited GRC_* and RS_* variable and passes only
# what its leg wants (env.txt records it). Captured payloads are written only under the run
# directory (each capture's store/, each receiver's cache/), never anywhere else.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate2"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"

# shellcheck source=lib/gamescope.sh
source "$SCRIPT_DIR/lib/gamescope.sh"
set -euo pipefail

EXPECTED_BINARY_SHA256="54cc228405e5be61934192e3bc5461c91dcb4a3275578b29a869557a4322e79c"

# Groups whose increment has landed, in run order.
LANDED_GROUPS=(g2a g2b g2c g2d g2e)
# Experiment groups that run only when --legs names them (and are never reported not-run).
OPTIN_GROUPS=(g2f)
KNOWN_GROUPS=(g2a g2b g2c g2d g2e g2f)

EXTENSION=""
CALIBRATION=""
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
OUT=""
LEGS_ARG=""

# The fixture's default timeline (fixtures/gate2/expected.json): step k >= 1 is applied at S + N*k.
# The main captures run 400 frames so the /proc maps/fd sample has time to run; the sabotage
# captures and the rendered legs run the fixture's default quit frame.
CAPTURE_QUIT_FRAME=400
HEADLESS_TIMEOUT_S=180
RENDERED_TIMEOUT_S=180
START_FRAME=1
STEP_FRAMES=10
LAST_STEP=11
# The live inline leg (G2b2 "Live before HTTP"): gate 1's live timeline, S = 300, N = 60; the
# fixture quits at its default S + N*LAST_STEP + 11 (971).
LIVE_START_FRAME=300
LIVE_STEP_FRAMES=60
LIVE_QUIT_FRAME=$((LIVE_START_FRAME + LIVE_STEP_FRAMES * LAST_STEP + 11))
step_frame() { echo $((START_FRAME + STEP_FRAMES * $1)); }

usage() {
	sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
	case "$1" in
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
	--out)
		OUT="${2:-}"
		shift 2
		;;
	--legs)
		LEGS_ARG="${2:-}"
		shift 2
		;;
	-h | --help)
		usage
		exit 0
		;;
	--)
		# `pnpm render-stream:gate2 -- <flags>` forwards the separator itself.
		shift
		;;
	*)
		echo "run-gate2: unknown argument: $1" >&2
		exit 2
		;;
	esac
done

if [ -z "$EXTENSION" ] || [ ! -f "$EXTENSION" ]; then
	echo "run-gate2: extension not found -- pass --extension /abs/path/to/render_stream_capture.gdextension" >&2
	exit 1
fi
if [ -z "$CALIBRATION" ] || [ ! -f "$CALIBRATION" ]; then
	echo "run-gate2: calibration not found -- pass --calibration /abs/path/to/record.json" >&2
	exit 1
fi
EXTENSION="$(realpath "$EXTENSION")"
CALIBRATION="$(realpath "$CALIBRATION")"
if [ ! -x "$BINARY" ]; then
	echo "run-gate2: binary not found or not executable: $BINARY" >&2
	exit 1
fi
BINARY="$(realpath "$BINARY")"
if [ ! -f "$FIXTURE_DIR/project.godot" ]; then
	echo "run-gate2: $FIXTURE_DIR/project.godot is missing" >&2
	exit 1
fi

GROUPS_RUN=()
if [ -z "$LEGS_ARG" ]; then
	GROUPS_RUN=("${LANDED_GROUPS[@]}")
else
	IFS=',' read -r -a requested <<<"$LEGS_ARG"
	for group in "${requested[@]}"; do
		case " ${KNOWN_GROUPS[*]} " in
		*" $group "*) ;;
		*)
			echo "run-gate2: unknown leg group: $group (known: ${KNOWN_GROUPS[*]})" >&2
			exit 2
			;;
		esac
		case " ${LANDED_GROUPS[*]} ${OPTIN_GROUPS[*]} " in
		*" $group "*) ;;
		*)
			echo "run-gate2: leg group $group has not landed yet (landed: ${LANDED_GROUPS[*]})" >&2
			exit 2
			;;
		esac
		GROUPS_RUN+=("$group")
	done
fi
for group in g2b g2c; do
	case " ${GROUPS_RUN[*]} " in
	*" $group "*)
		case " ${GROUPS_RUN[*]} " in
		*" g2a "*) ;;
		*)
			echo "run-gate2: $group needs g2a's captures and reference; pass --legs g2a,$group" >&2
			exit 2
			;;
		esac
		;;
	esac
done
case " ${GROUPS_RUN[*]} " in
*" g2d "*)
	case " ${GROUPS_RUN[*]} " in
	*" g2a "*) ;;
	*)
		echo "run-gate2: g2d needs g2a's captures and reference; pass --legs g2a,g2b,g2d" >&2
		exit 2
		;;
	esac
	case " ${GROUPS_RUN[*]} " in
	*" g2b "*) ;;
	*)
		echo "run-gate2: g2d needs g2b2's texture mirror and receiver; pass --legs g2a,g2b,g2d" >&2
		exit 2
		;;
	esac
	;;
esac

ACTUAL_BINARY_SHA256="$(sha256sum "$BINARY" | awk '{print $1}')"
if [ "$ACTUAL_BINARY_SHA256" != "$EXPECTED_BINARY_SHA256" ]; then
	echo "run-gate2: WARNING: $BINARY sha256 is $ACTUAL_BINARY_SHA256, expected $EXPECTED_BINARY_SHA256 (continuing: --binary may intentionally point at a different build)" >&2
fi

if [ -z "$OUT" ]; then
	OUT="$REPO_ROOT/artifacts/render-stream/gate2/$(date -u +%Y%m%dT%H%M%SZ)"
fi
if [ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
	echo "run-gate2: $OUT already holds files; pass a fresh --out" >&2
	exit 1
fi
mkdir -p "$OUT"
OUT="$(realpath "$OUT")"
echo "run-gate2: evidence directory: $OUT (groups: ${GROUPS_RUN[*]})"
printf '{"path": "%s", "sha256": "%s"}\n' "$BINARY" "$ACTUAL_BINARY_SHA256" >"$OUT/binary.json"
{
	printf '{"groups_run": ['
	sep=""
	for group in "${GROUPS_RUN[@]}"; do
		printf '%s"%s"' "$sep" "$group"
		sep=", "
	done
	printf '], "groups_landed": ['
	sep=""
	for group in "${LANDED_GROUPS[@]}"; do
		printf '%s"%s"' "$sep" "$group"
		sep=", "
	done
	printf ']}\n'
} >"$OUT/legs.json"

HAVE_STRACE=0
command -v strace >/dev/null 2>&1 && HAVE_STRACE=1
[ "$HAVE_STRACE" = "1" ] || echo "run-gate2: strace not installed -- headless-no-gpu will fail" >&2

# Whatever ends this script stops the Godot processes it owns and tears its own compositor down.
# Only recorded pids are touched (gs_teardown re-verifies pid + start ticks).
LIVE_HOST_PID=""
cleanup() {
	if declare -F legs_par_cleanup >/dev/null; then
		legs_par_cleanup
	fi
	if [ -n "${CURRENT_CHILD_PID:-}" ] && kill -0 "$CURRENT_CHILD_PID" 2>/dev/null; then
		echo "run-gate2: stopping owned process $CURRENT_CHILD_PID" >&2
		kill "$CURRENT_CHILD_PID" 2>/dev/null || true
	fi
	if [ -n "${LIVE_HOST_PID:-}" ] && kill -0 "$LIVE_HOST_PID" 2>/dev/null; then
		echo "run-gate2: stopping owned live host $LIVE_HOST_PID" >&2
		kill "$LIVE_HOST_PID" 2>/dev/null || true
	fi
	if [ -n "${GS_RUN_DIR:-}" ]; then
		gs_teardown "$GS_RUN_DIR" || true
	fi
}
trap cleanup EXIT

# render-stream/2 (G2b2): every capture writes both sinks (recording.rs2 full,
# recording-patch.rs2 patch) and its payload store <capture>/store.
RECORDING_NAME=recording.rs2
PATCH_RECORDING_NAME=recording-patch.rs2
CAPTURE_WITH_PATCH=1
LEGS_LOG="run-gate2"
# shellcheck source=lib/legs.sh
source "$SCRIPT_DIR/lib/legs.sh"

# A rendered fixture run (reference, reference-repeat, reference-armed, reference-unsupported):
# shots step-0..10 at the settle frames, the step log and the fixture's texture log.
# REFERENCE_ARMED=1 loads the capture extension armed with a full-sink stream and its store (so
# the texture hooks copy and hash at the hook); REFERENCE_VARIANT sets RS_FIXTURE_VARIANT.
REFERENCE_ARMED=0
REFERENCE_VARIANT=""
run_reference() {
	local dir="$1" armed="$REFERENCE_ARMED" variant="$REFERENCE_VARIANT"
	REFERENCE_ARMED=0
	REFERENCE_VARIANT=""
	mkdir -p "$dir/shots"
	LEG_ENV=(
		RS_FIXTURE_SHOT_DIR="$dir/shots" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl"
		RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl"
	)
	[ -n "$variant" ] && LEG_ENV+=(RS_FIXTURE_VARIANT="$variant")
	if [ "$armed" = "1" ]; then
		mkdir -p "$dir/evidence"
		LEG_ENV+=(
			GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm GRC_VALIDATION_LOG=on
			GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
			GRC_RESOURCE_STORE_DIR="$dir/store"
		)
	fi
	run_rendered "$dir" "$FIXTURE_DIR"
}

# g2_capture <dir> <quit frame|""> <strace mode> [extra env words...]: a capture host on the
# gate 2 fixture (both sinks, the store at <dir>/store, GRC_ROOT_SIZE=enforce-min-size, the
# fixture's texture log), plus the extra words (sabotage, variant, inline policy).
# G2_NO_STORE=1 (reset after the call) leaves GRC_RESOURCE_STORE_DIR unset.
G2_NO_STORE=0
g2_capture() {
	local dir="$1" quit="$2" mode="$3"
	shift 3
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl" "$@")
	if [ "$G2_NO_STORE" = "1" ]; then
		CAPTURE_STORE_DIR=none
	else
		CAPTURE_EXTRA_ENV+=(GRC_RESOURCE_STORE_DIR="$dir/store")
	fi
	G2_NO_STORE=0
	run_capture "$dir" "$quit" "$mode"
}

# g2_receiver <capture dir> <dir> <rendered|headless> [extra env words...]: a file-mode receiver
# on a copy of the capture's full recording (G2_SOURCE, reset after the call, names another
# recording of that capture, e.g. the patch sink), with a fresh cache at <dir>/cache (the extra
# words may override it) and the capture's store as the origin when it has one. Rendered: shots
# and state dumps at the settle seqs. Headless: state dumps at the settle seqs; G2_TRACE=openat
# (reset after the call) runs it under strace.
G2_SOURCE=""
G2_TRACE=none
g2_receiver() {
	local capture_dir="$1" dir="$2" kind="$3" source="${G2_SOURCE:-$RECORDING_NAME}" trace="$G2_TRACE"
	shift 3
	G2_SOURCE=""
	G2_TRACE=none
	local seqs
	prepare_recording "$capture_dir/$source" "$dir" || return 0
	seqs="$(settle_seqs "$capture_dir" "$dir")" || return 0
	LEG_ENV=(RS_RECEIVER_RECORDING="$dir/$RECORDING_NAME" RS_RECEIVER_OUT="$dir/applied.json"
		RS_RECEIVER_CACHE_DIR="$dir/cache" RS_RECEIVER_STATE_SEQS="$seqs")
	[ -d "$capture_dir/store" ] && LEG_ENV+=(RS_RECEIVER_STORE_DIR="$capture_dir/store")
	LEG_ENV+=("$@")
	if [ "$kind" = "rendered" ]; then
		mkdir -p "$dir/shots"
		LEG_ENV+=(RS_RECEIVER_SHOT_SEQS="$seqs")
		run_rendered "$dir" "$RECEIVER_DIR"
	else
		run_headless "$dir" "$trace" -- "$BINARY" --headless --path "$RECEIVER_DIR"
	fi
}

# g2b_cache_pair: receiver-cold, then receiver-warm on its cache. Under RS_LEG_SHARDS this is ONE
# parallel unit (lib/legs.sh legs_par_unit), so the pair stays in order on one worker.
g2b_cache_pair() {
	echo "run-gate2: receiver-cold (fresh cache, store = capture/store)"
	g2_receiver "$OUT/capture" "$OUT/receiver-cold" rendered
	echo "run-gate2: receiver-warm (a new process on receiver-cold's cache, mode warm)"
	g2_receiver "$OUT/capture" "$OUT/receiver-warm" rendered \
		RS_RECEIVER_CACHE_DIR="$OUT/receiver-cold/cache" RS_RECEIVER_CACHE_MODE=warm
}

run_g2a() {
	# import: the release template cannot load a loose project until the editor generated .godot/.
	echo "run-gate2: import"
	for project in fixture receiver; do
		local project_dir="$FIXTURE_DIR"
		[ "$project" = "receiver" ] && project_dir="$RECEIVER_DIR"
		LEG_ENV=()
		run_headless "$OUT/import/$project" none -- mise exec -- godot --headless --path "$project_dir" --import
		if [ "$(cat "$OUT/import/$project/exit-code.txt")" != "0" ]; then
			echo "run-gate2: import of $project_dir failed, see $OUT/import/$project/stdout.log" >&2
			exit 1
		fi
	done

	# Capture hosts (headless, release template, extension armed, both sinks and the store, the
	# texture hook log in evidence/resources.jsonl).
	echo "run-gate2: capture"
	g2_capture "$OUT/capture" "$CAPTURE_QUIT_FRAME" capture

	echo "run-gate2: capture-unsupported (RS_FIXTURE_VARIANT=unsupported)"
	g2_capture "$OUT/capture-unsupported" "" none RS_FIXTURE_VARIANT=unsupported

	# Rendered legs: one private gamescope for all of them.
	echo "run-gate2: bringing up private gamescope for rendered legs"
	gs_start 640 360 "$OUT/gamescope"
	legs_par_begin

	echo "run-gate2: reference"
	run_reference "$OUT/reference"
	echo "run-gate2: reference-repeat"
	run_reference "$OUT/reference-repeat"
	echo "run-gate2: reference-armed (extension armed, copy and hash at the hook active)"
	REFERENCE_ARMED=1
	run_reference "$OUT/reference-armed"

	legs_par_end
	gs_teardown "$OUT/gamescope"
	GS_RUN_DIR=""
}

# start_live_host <host dir> [extra env words...]: the gate 2 capture host (headless, armed, both
# file sinks and their store, --max-fps 60, the live timeline) serving on 127.0.0.1:0 in the
# background, plus the extra words (variant, sabotage, inline policy). Waits for
# evidence/live.json and sets LIVE_PORT ("" when the host is not listening).
start_live_host() {
	local dir="$1" waited=0
	shift
	mkdir -p "$dir/evidence" "$dir/tap"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm GRC_VALIDATION_LOG=on
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_RESOURCE_STORE_DIR="$dir/store"
		GRC_ROOT_SIZE=enforce-min-size GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_TAP_DIR="$dir/tap"
		RS_FIXTURE_START_FRAME="$LIVE_START_FRAME" RS_FIXTURE_STEP_FRAMES="$LIVE_STEP_FRAMES"
		RS_FIXTURE_QUIT_FRAME="$LIVE_QUIT_FRAME" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl"
		RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl" "$@"
	)
	start_headless_bg "$dir" -- "$BINARY" --headless --max-fps 60 --path "$FIXTURE_DIR"
	LIVE_HOST_PID="$BG_PID"
	LIVE_PORT=""
	while [ "$waited" -lt 400 ] && [ ! -s "$dir/evidence/live.json" ] && kill -0 "$LIVE_HOST_PID" 2>/dev/null; do
		sleep 0.05
		waited=$((waited + 1))
	done
	# Plain text parsing on purpose: a tsx start-up here would eat into the receiver's join budget.
	if grep -q '"status": "listening"' "$dir/evidence/live.json" 2>/dev/null; then
		LIVE_PORT="$(sed -n 's/^ *"port": \([0-9][0-9]*\),*$/\1/p' "$dir/evidence/live.json")"
	fi
	echo "run-gate2: ${dir#"$OUT"/} listening on port ${LIVE_PORT:-<none>}"
}

run_g2b() {
	local f2 f6 f7 f21
	f2="$(step_frame 2)"
	f6="$(step_frame 6)"
	f7="$(step_frame 7)"
	f21="$f2"

	# Headless captures.
	echo "run-gate2: capture-inline (every payload in band, no store)"
	G2_NO_STORE=1
	g2_capture "$OUT/capture-inline" "$CAPTURE_QUIT_FRAME" none \
		GRC_RESOURCE_INLINE_MAX_BYTES=16777216 GRC_RESOURCE_MAX_PAYLOAD_BYTES=16777216

	echo "run-gate2: sabotage-omit-update (omit-op texture_2d_update @$f6)"
	g2_capture "$OUT/sabotage-omit-update/capture" "" none \
		GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=texture_2d_update GRC_SABOTAGE_FRAME="$f6"
	echo "run-gate2: sabotage-omit-replace (omit-op texture_replace @$f7)"
	g2_capture "$OUT/sabotage-omit-replace/capture" "" none \
		GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=texture_replace GRC_SABOTAGE_FRAME="$f7"
	echo "run-gate2: sabotage-stale-texture (stale-texture @$f6)"
	g2_capture "$OUT/sabotage-stale-texture/capture" "" none \
		GRC_SABOTAGE=stale-texture GRC_SABOTAGE_FRAME="$f6"
	echo "run-gate2: sabotage-wrong-hash (wrong-hash @$f6)"
	g2_capture "$OUT/sabotage-wrong-hash/capture" "" none \
		GRC_SABOTAGE=wrong-hash GRC_SABOTAGE_FRAME="$f6"
	echo "run-gate2: sabotage-spurious-update (spurious-texture-update @$f21)"
	g2_capture "$OUT/sabotage-spurious-update/capture" "" none \
		GRC_SABOTAGE=spurious-texture-update GRC_SABOTAGE_FRAME="$f21"

	# Headless receivers.
	echo "run-gate2: receiver-headless-trace (strace -e openat)"
	G2_TRACE=openat
	g2_receiver "$OUT/capture" "$OUT/receiver-headless-trace" headless
	echo "run-gate2: sabotage-wrong-hash receiver (fresh cache, the corrupted store)"
	g2_receiver "$OUT/sabotage-wrong-hash/capture" "$OUT/sabotage-wrong-hash/receiver" headless
	echo "run-gate2: sabotage-stale-texture receiver"
	g2_receiver "$OUT/sabotage-stale-texture/capture" "$OUT/sabotage-stale-texture/receiver" headless
	echo "run-gate2: sabotage-spurious-update receiver"
	g2_receiver "$OUT/sabotage-spurious-update/capture" "$OUT/sabotage-spurious-update/receiver" headless
	echo "run-gate2: sabotage-receiver-reupload (RS_RECEIVER_SABOTAGE=reupload)"
	g2_receiver "$OUT/capture" "$OUT/sabotage-receiver-reupload/receiver" headless \
		RS_RECEIVER_SABOTAGE=reupload

	# Live inline: every payload a resource record before its transaction. Since G2c2 live
	# connections follow the configured policy, so this host asks for inline delivery (1 MiB, the
	# live inline cap, covers the fixture's largest payload).
	echo "run-gate2: live-inline (host + headless live receiver, credit stage applied)"
	start_live_host "$OUT/live-inline/host" \
		GRC_RESOURCE_INLINE_MAX_BYTES=1048576 GRC_RESOURCE_MAX_PAYLOAD_BYTES=1048576
	mkdir -p "$OUT/live-inline/receiver"
	if [ -z "$LIVE_PORT" ]; then
		echo "the live host is not listening (see live-inline/host/evidence/live.json)" >"$OUT/live-inline/receiver/skipped.txt"
	else
		LEG_ENV=(
			RS_RECEIVER_MODE=live RS_RECEIVER_URL="ws://127.0.0.1:$LIVE_PORT/render-stream"
			RS_RECEIVER_OUT="$OUT/live-inline/receiver/applied.json"
			RS_RECEIVER_CACHE_DIR="$OUT/live-inline/receiver/cache" RS_RECEIVER_CREDIT_STAGE=applied
		)
		run_headless "$OUT/live-inline/receiver" none -- "$BINARY" --headless --max-fps 60 --path "$RECEIVER_DIR"
	fi
	finish_bg "$OUT/live-inline/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""

	# Rendered legs: one private gamescope.
	echo "run-gate2: bringing up private gamescope for g2b rendered legs"
	gs_start 640 360 "$OUT/gamescope-g2b"
	legs_par_begin

	echo "run-gate2: reference-unsupported (rendered fixture, RS_FIXTURE_VARIANT=unsupported)"
	REFERENCE_VARIANT=unsupported
	run_reference "$OUT/reference-unsupported"
	# receiver-warm reuses receiver-cold's cache: one parallel unit, in order (lib/legs.sh)
	legs_par_unit g2b_cache_pair
	echo "run-gate2: receiver-patch (the patch recording, its own fresh cache)"
	G2_SOURCE="$PATCH_RECORDING_NAME"
	g2_receiver "$OUT/capture" "$OUT/receiver-patch" rendered
	echo "run-gate2: receiver-inline (capture-inline, no store)"
	g2_receiver "$OUT/capture-inline" "$OUT/receiver-inline" rendered
	echo "run-gate2: unsupported-textures receiver (capture-unsupported)"
	g2_receiver "$OUT/capture-unsupported" "$OUT/unsupported-textures/receiver" rendered
	echo "run-gate2: sabotage-omit-update receiver"
	g2_receiver "$OUT/sabotage-omit-update/capture" "$OUT/sabotage-omit-update/receiver" rendered
	echo "run-gate2: sabotage-omit-replace receiver"
	g2_receiver "$OUT/sabotage-omit-replace/capture" "$OUT/sabotage-omit-replace/receiver" rendered

	legs_par_end
	gs_teardown "$OUT/gamescope-g2b"
	GS_RUN_DIR=""

	# A warm receiver that fetches anyway, on a copy of receiver-cold's cache (receiver-cold's own
	# stays as it left it).
	echo "run-gate2: sabotage-receiver-ignore-cache (warm, RS_RECEIVER_SABOTAGE=ignore-cache)"
	mkdir -p "$OUT/sabotage-receiver-ignore-cache/receiver"
	if [ -d "$OUT/receiver-cold/cache" ]; then
		cp -a "$OUT/receiver-cold/cache" "$OUT/sabotage-receiver-ignore-cache/receiver/warm-cache"
	fi
	g2_receiver "$OUT/capture" "$OUT/sabotage-receiver-ignore-cache/receiver" headless \
		RS_RECEIVER_CACHE_DIR="$OUT/sabotage-receiver-ignore-cache/receiver/warm-cache" \
		RS_RECEIVER_CACHE_MODE=warm RS_RECEIVER_SABOTAGE=ignore-cache
}

# The live receiver's shot windows for the live timeline: <step>:<from>-<to>, steps 0..LAST_STEP
# (gate 1's rule: from the settle frame to the frame before the next step; the last to the quit).
live_windows() {
	local k from to out="" sep=""
	for k in $(seq 0 "$LAST_STEP"); do
		from=$((LIVE_START_FRAME + LIVE_STEP_FRAMES * k + 7))
		to=$((LIVE_START_FRAME + LIVE_STEP_FRAMES * (k + 1) - 1))
		[ "$k" -eq "$LAST_STEP" ] && to=$LIVE_QUIT_FRAME
		out+="$sep$k:$from-$to"
		sep=","
	done
	echo "$out"
}

# g2c_receiver <leg dir> <rendered|headless> [extra env words...]: a live receiver on the current
# host's port with a fresh cache at <leg>/receiver/cache (the extra words may override it) and
# --max-fps 60. Rendered receivers shoot the step windows (credit stage submitted); headless ones
# run with credit stage applied under strace -e openat.
g2c_receiver() {
	local leg="$1" kind="$2" dir="$1/receiver"
	shift 2
	mkdir -p "$dir"
	if [ -z "$LIVE_PORT" ]; then
		echo "the live host is not listening (see $leg/host/evidence/live.json)" >"$dir/skipped.txt"
		echo "run-gate2: ${dir#"$OUT"/} skipped: the host is not listening" >&2
		return 0
	fi
	LEG_ENV=(
		RS_RECEIVER_MODE=live RS_RECEIVER_URL="ws://127.0.0.1:$LIVE_PORT/render-stream"
		RS_RECEIVER_OUT="$dir/applied.json" RS_RECEIVER_CACHE_DIR="$dir/cache" "$@"
	)
	if [ "$kind" = "headless" ]; then
		LEG_ENV+=(RS_RECEIVER_CREDIT_STAGE=applied)
		run_headless "$dir" openat -- "$BINARY" --headless --max-fps 60 --path "$RECEIVER_DIR"
	else
		LEG_ENV+=(RS_RECEIVER_SHOT_WINDOWS="$(live_windows)")
		RENDERED_EXTRA_ARGS=(--max-fps 60)
		run_rendered "$dir" "$RECEIVER_DIR"
	fi
}

# g2c_leg <leg> <rendered|headless> <host words...> -- <receiver words...>: one live host and one
# receiver against it, then the host to its quit frame.
g2c_leg() {
	local leg="$1" kind="$2"
	shift 2
	local -a host_words=() receiver_words=()
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do
		host_words+=("$1")
		shift
	done
	[ $# -gt 0 ] && shift
	receiver_words=("$@")
	start_live_host "$OUT/$leg/host" ${host_words[@]+"${host_words[@]}"}
	g2c_receiver "$OUT/$leg" "$kind" ${receiver_words[@]+"${receiver_words[@]}"}
	finish_bg "$OUT/$leg/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""
}

# g2c (G2c2): live resources over HTTP. Every host is the live timeline (S = 300, N = 60, quit 971)
# with both file sinks, the store, GRC_LIVE_LISTEN and GRC_LIVE_TAP_DIR, and the configured
# out-of-band policy (fetch http). The stall ends inside step 6's window, so step 6's texture
# update lands inside it and the first post-stall transaction carries A1 (G2c2
# "As built"); unpin is armed from frame 1, before the receiver's first fetch, because ANIM has
# only six contents and a fresh cache holds all of them long before S + N.
# GRT3: in host frames at 60 fps; legs_stall_spec converts them at the leg's own host rate
# (exactly these milliseconds at 60 fps).
G2C_STALL_STEP=5
G2C_STALL_FRAMES=78 # 1300 ms
G2C_STALL_SPEC=""
G2C_RECONNECT_STEP=7
G2C_FETCH_DELAY_FRAMES=6 # 100 ms
G2C_FETCH_DELAY_MS=""
G2C_UNPIN_FRAME=1
run_g2c() {
	local f6 seqs live_store
	f6=$((LIVE_START_FRAME + LIVE_STEP_FRAMES * 6))

	echo "run-gate2: live-headless (host + headless live receiver, fresh cache)"
	g2c_leg live-headless headless
	echo "run-gate2: sabotage-drop-resource (drop-resource @$f6, headless receiver)"
	g2c_leg sabotage-drop-resource headless GRC_SABOTAGE=drop-resource GRC_SABOTAGE_FRAME="$f6"
	echo "run-gate2: sabotage-wrong-hash-live (wrong-hash @$f6 served over HTTP, headless receiver)"
	g2c_leg sabotage-wrong-hash-live headless GRC_SABOTAGE=wrong-hash GRC_SABOTAGE_FRAME="$f6"

	echo "run-gate2: bringing up private gamescope for g2c rendered legs"
	gs_start 640 360 "$OUT/gamescope-g2c"

	echo "run-gate2: live (host + rendered live receiver, fresh cache, shot windows $(live_windows))"
	g2c_leg live rendered
	echo "run-gate2: live-replay (rendered file-mode receiver on live/receiver/$LIVE_RECEIVED_NAME, store = live's cache)"
	if prepare_recording "$OUT/live/receiver/$LIVE_RECEIVED_NAME" "$OUT/live-replay" &&
		seqs="$(gate0_tool live-shot-seqs "$OUT/live/receiver/applied.json")"; then
		mkdir -p "$OUT/live-replay/shots"
		# A browser receiver has no cache directory (its cache is the browser's HTTP cache), so
		# under GATE7_LIVE_KIND the replay's store is the live host's own store, which holds every
		# payload that host served.
		live_store="$OUT/live/receiver/cache"
		[ -n "$GATE7_LIVE_KIND" ] && live_store="$OUT/live/host/store"
		LEG_ENV=(
			RS_RECEIVER_RECORDING="$OUT/live-replay/$RECORDING_NAME"
			RS_RECEIVER_OUT="$OUT/live-replay/applied.json" RS_RECEIVER_SHOT_SEQS="$seqs"
			RS_RECEIVER_STATE_SEQS="$seqs" RS_RECEIVER_CACHE_DIR="$OUT/live-replay/cache"
			RS_RECEIVER_STORE_DIR="$live_store"
		)
		run_rendered "$OUT/live-replay" "$RECEIVER_DIR"
	fi
	echo "run-gate2: live-warm (a new host + a new rendered receiver on live's cache, mode warm)"
	g2c_leg live-warm rendered -- \
		RS_RECEIVER_CACHE_DIR="$OUT/live/receiver/cache" RS_RECEIVER_CACHE_MODE=warm
	G2C_STALL_SPEC="$(legs_stall_spec "$OUT/live-stall/host" "$G2C_STALL_STEP" "$G2C_STALL_FRAMES")"
	echo "run-gate2: live-stall (RS_RECEIVER_STALL=$G2C_STALL_SPEC)"
	g2c_leg live-stall rendered -- RS_RECEIVER_STALL="$G2C_STALL_SPEC"
	echo "run-gate2: live-reconnect (RS_RECEIVER_RECONNECT=$G2C_RECONNECT_STEP)"
	g2c_leg live-reconnect rendered -- RS_RECEIVER_RECONNECT="$G2C_RECONNECT_STEP"
	# The live-animate pins (live-animate, sabotage-unpin) are timing legs: each holds the
	# exclusive quiet lock from its host's start to its finish (lib/legs.sh).
	if ! legs_skip_group g2c-pins "$OUT/live-animate" "$OUT/sabotage-unpin"; then
		LEGS_TIMING_GROUP=g2c-pins
		G2C_FETCH_DELAY_MS="$(legs_frames_ms "$OUT/live-animate/host" "$G2C_FETCH_DELAY_FRAMES")"
		echo "run-gate2: live-animate (RS_FIXTURE_VARIANT=animate, RS_RECEIVER_FETCH_DELAY_MS=$G2C_FETCH_DELAY_MS)"
		g2c_leg live-animate rendered RS_FIXTURE_VARIANT=animate -- \
			RS_RECEIVER_FETCH_DELAY_MS="$G2C_FETCH_DELAY_MS"
		G2C_FETCH_DELAY_MS="$(legs_frames_ms "$OUT/sabotage-unpin/host" "$G2C_FETCH_DELAY_FRAMES")"
		echo "run-gate2: sabotage-unpin (as live-animate, unpin @$G2C_UNPIN_FRAME)"
		g2c_leg sabotage-unpin rendered RS_FIXTURE_VARIANT=animate GRC_SABOTAGE=unpin \
			GRC_SABOTAGE_FRAME="$G2C_UNPIN_FRAME" -- RS_RECEIVER_FETCH_DELAY_MS="$G2C_FETCH_DELAY_MS"
		LEGS_TIMING_GROUP=""
	fi

	gs_teardown "$OUT/gamescope-g2c"
	GS_RUN_DIR=""
}

# g2e (G2e): bearer-token authorization. Three fresh live hosts of its
# own (the live timeline, S=300, N=60, quit 971, as g2c's), each with GRC_LIVE_AUTH=token so it
# generates and writes evidence/live-token: live-auth's receiver gets it
# (RS_RECEIVER_TOKEN_FILE), sabotage-no-token's gets none at all, and
# sabotage-bad-http-token's gets it for the WebSocket upgrade but a deliberately wrong one for
# every resource GET (RS_RECEIVER_SABOTAGE=wrong-http-token). The sabotage receivers fail fast
# (the upgrade itself is refused, or the very first texture fetch is), so both run headless;
# only live-auth needs the gamescope compositor.
run_g2e() {
	echo "run-gate2: sabotage-no-token (the receiver sends none)"
	start_live_host "$OUT/sabotage-no-token/host" GRC_LIVE_AUTH=token
	g2c_receiver "$OUT/sabotage-no-token" headless
	finish_bg "$OUT/sabotage-no-token/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""

	echo "run-gate2: sabotage-bad-http-token (correct on the upgrade, wrong on every GET)"
	start_live_host "$OUT/sabotage-bad-http-token/host" GRC_LIVE_AUTH=token
	g2c_receiver "$OUT/sabotage-bad-http-token" headless \
		RS_RECEIVER_TOKEN_FILE="$OUT/sabotage-bad-http-token/host/evidence/live-token" \
		RS_RECEIVER_SABOTAGE=wrong-http-token
	finish_bg "$OUT/sabotage-bad-http-token/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""

	# G7l (g7-2): two legs only a browser receiver can run, under
	# GATE7_LIVE_KIND only. origin-refused: the page is served from a second harness port that no
	# host allows, so the WebSocket upgrade gets 403 (OriginRejected, `live: 403 origin` in the
	# host's stdout.log) and the receiver fails live-connect-failed. sabotage-no-cors: the host
	# omits every Access-Control-* header (GRC_SABOTAGE=no-cors), so the browser withholds the
	# first payload the host served: resource-unavailable at seq 1.
	if [ -n "$GATE7_LIVE_KIND" ]; then
		echo "run-gate2: origin-refused (the page from a non-allowed origin)"
		start_live_host "$OUT/origin-refused/host"
		GATE7_PAGE_PORT="$(legs_free_port)"
		echo "run-gate2: origin-refused page origin http://127.0.0.1:$GATE7_PAGE_PORT (allowed: http://127.0.0.1:$GATE7_HARNESS_PORT)"
		g2c_receiver "$OUT/origin-refused" headless
		finish_bg "$OUT/origin-refused/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
		LIVE_HOST_PID=""

		echo "run-gate2: sabotage-no-cors (the host omits every Access-Control-* header)"
		start_live_host "$OUT/sabotage-no-cors/host" GRC_SABOTAGE=no-cors
		g2c_receiver "$OUT/sabotage-no-cors" headless
		finish_bg "$OUT/sabotage-no-cors/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
		LIVE_HOST_PID=""
	fi

	# G8kz: the HTTP content-coding legs. live-auth above is the
	# default host (GRC_HTTP_ENCODING unset = zstd); these pin the others. Headless receivers: the
	# coding is on the wire, not in the pixels. coding-receiver-off is native only (a browser
	# always sends Accept-Encoding).
	echo "run-gate2: coding-gzip (GRC_HTTP_ENCODING=gzip)"
	start_live_host "$OUT/coding-gzip/host" GRC_HTTP_ENCODING=gzip
	g2c_receiver "$OUT/coding-gzip" headless
	finish_bg "$OUT/coding-gzip/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""

	echo "run-gate2: coding-off (GRC_HTTP_ENCODING=off)"
	start_live_host "$OUT/coding-off/host" GRC_HTTP_ENCODING=off
	g2c_receiver "$OUT/coding-off" headless
	finish_bg "$OUT/coding-off/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""

	if [ -z "$GATE7_LIVE_KIND" ]; then
		echo "run-gate2: coding-receiver-off (RS_RECEIVER_ACCEPT_ENCODING=off)"
		start_live_host "$OUT/coding-receiver-off/host"
		g2c_receiver "$OUT/coding-receiver-off" headless RS_RECEIVER_ACCEPT_ENCODING=off
		finish_bg "$OUT/coding-receiver-off/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
		LIVE_HOST_PID=""
	fi

	echo "run-gate2: sabotage-corrupt-coded-body (every coded body has a byte flipped)"
	start_live_host "$OUT/sabotage-corrupt-coded-body/host" GRC_SABOTAGE=corrupt-coded-body
	g2c_receiver "$OUT/sabotage-corrupt-coded-body" headless
	finish_bg "$OUT/sabotage-corrupt-coded-body/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""

	echo "run-gate2: bringing up private gamescope for the g2e rendered leg"
	gs_start 640 360 "$OUT/gamescope-g2e"

	echo "run-gate2: live-auth (as live, with tokens)"
	start_live_host "$OUT/live-auth/host" GRC_LIVE_AUTH=token
	g2c_receiver "$OUT/live-auth" rendered \
		RS_RECEIVER_TOKEN_FILE="$OUT/live-auth/host/evidence/live-token"
	finish_bg "$OUT/live-auth/host" "$LIVE_HOST_PID" "$HEADLESS_TIMEOUT_S"
	LIVE_HOST_PID=""

	gs_teardown "$OUT/gamescope-g2e"
	GS_RUN_DIR=""
}

# g2_capture_rendered <dir> [extra env words...]: a RENDERED capture host (gamescope, the real
# GPU) on the gate 2 fixture, armed, writing <dir>/recording.rs2, its store and the fixture's own
# step shots (<dir>/shots), at the fixture's default quit frame. HOST-RENDERER EVIDENCE, not
# headless support: a headless host never allocates a CanvasTexture (the dummy storage's
# canvas_texture_allocate returns RID(), servers/rendering/dummy/storage/texture_storage.h:54) and
# refuses it typed (canvas-texture-headless), so the
# CanvasTexture path itself can only be exercised on a host with a real renderer.
g2_capture_rendered() {
	local dir="$1"
	shift
	mkdir -p "$dir/evidence" "$dir/store" "$dir/shots"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm GRC_VALIDATION_LOG=on
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_RESOURCE_STORE_DIR="$dir/store" GRC_ROOT_SIZE=enforce-min-size
		RS_FIXTURE_TEXTURE_LOG="$dir/textures.jsonl" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl"
		RS_FIXTURE_SHOT_DIR="$dir/shots"
		"$@"
	)
	run_rendered "$dir" "$FIXTURE_DIR"
}

# G2d (CanvasTexture). The `canvas` variant draws the main fixture's pixels, but SC's step-11
# nearest/enabled come from a CanvasTexture CT while SC's own item says linear/disabled.
#   canvas-headless              headless capture + headless receiver: the typed refusal
#                                (unsupported, canvas-texture-headless)
#   canvas-host                  rendered capture + rendered receiver: success
#   canvas-normal                rendered, CT.normal_texture = B: unsupported (unsupported-texture,
#                                canvas-texture-channel), mismatch confined to region sc
#   sabotage-omit-canvas-filter  rendered, canvas_texture_set_texture_filter dropped from step 11's
#                                frame on: pixel-mismatch {11}
# The last three are host-renderer evidence (g2_capture_rendered), not headless support.
run_g2d() {
	local f11
	f11="$(step_frame 11)"

	echo "run-gate2: canvas-headless (RS_FIXTURE_VARIANT=canvas, headless capture host)"
	g2_capture "$OUT/canvas-headless/capture" "" none RS_FIXTURE_VARIANT=canvas
	echo "run-gate2: canvas-headless receiver (headless)"
	g2_receiver "$OUT/canvas-headless/capture" "$OUT/canvas-headless/receiver" headless

	echo "run-gate2: bringing up private gamescope for g2d rendered legs (host-renderer evidence)"
	gs_start 640 360 "$OUT/gamescope-g2d"
	legs_par_begin

	echo "run-gate2: canvas-host (RS_FIXTURE_VARIANT=canvas, rendered capture host)"
	g2_capture_rendered "$OUT/canvas-host/capture" RS_FIXTURE_VARIANT=canvas
	echo "run-gate2: canvas-normal (RS_FIXTURE_VARIANT=canvas-normal, rendered capture host)"
	g2_capture_rendered "$OUT/canvas-normal/capture" RS_FIXTURE_VARIANT=canvas-normal
	echo "run-gate2: sabotage-omit-canvas-filter (canvas, omit-op canvas_texture_set_texture_filter @$f11, rendered)"
	g2_capture_rendered "$OUT/sabotage-omit-canvas-filter/capture" RS_FIXTURE_VARIANT=canvas \
		GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=canvas_texture_set_texture_filter GRC_SABOTAGE_FRAME="$f11"

	# the receivers below replay the rendered captures above
	legs_par_wait
	echo "run-gate2: canvas-host receiver"
	g2_receiver "$OUT/canvas-host/capture" "$OUT/canvas-host/receiver" rendered
	echo "run-gate2: canvas-normal receiver (compared against the plain reference)"
	g2_receiver "$OUT/canvas-normal/capture" "$OUT/canvas-normal/receiver" rendered
	echo "run-gate2: sabotage-omit-canvas-filter receiver"
	g2_receiver "$OUT/sabotage-omit-canvas-filter/capture" "$OUT/sabotage-omit-canvas-filter/receiver" rendered

	legs_par_end
	gs_teardown "$OUT/gamescope-g2d"
	GS_RUN_DIR=""
}

# g2f (opt-in): the headless CanvasTexture shim experiment.
# Standalone: every leg is its own process, none replays another's
# capture.
#   reference-canvas                  rendered fixture, `canvas` variant, extension absent: the
#                                     pixels Godot itself draws for this variant
#   shim-headless                     headless capture (strace, no GPU), `canvas` variant,
#                                     GRC_HEADLESS_CANVAS_TEXTURE=synthesize, + a rendered receiver:
#                                     success, every step byte-exact against reference-canvas
#   shim-sabotage-omit-canvas-filter  as shim-headless, omit-op canvas_texture_set_texture_filter
#                                     from step 11's frame: pixel-mismatch {11} (the CT's filter
#                                     reaches the pixels)
#   shim-off                          headless capture with GRC_HEADLESS_CANVAS_TEXTURE=off, + a
#                                     headless receiver: unsupported (canvas-texture-headless),
#                                     exactly the default refusal
#   shim-refused-rendered             a rendered capture host (gamescope) with the opt-in: the
#                                     capture refuses (canvas-texture-shim-not-headless), nothing is
#                                     hooked, the fixture still renders
#   shim-invalid                      headless with GRC_HEADLESS_CANVAS_TEXTURE=bogus: refused
#                                     (canvas-texture-shim-invalid)
#   shim-gate5-canvas                 fixtures/gate5's `canvas` variant, headless, the opt-in: gate
#                                     5's D11 refuses nothing (success, the main fixture's commands)
G2F_SHIM=GRC_HEADLESS_CANVAS_TEXTURE=synthesize
GATE5_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate5"
run_g2f() {
	local f11 project project_dir
	f11="$(step_frame 11)"

	if [ ! -f "$OUT/import/fixture/exit-code.txt" ]; then
		echo "run-gate2: import (g2f without g2a)"
		for project in fixture receiver; do
			project_dir="$FIXTURE_DIR"
			[ "$project" = "receiver" ] && project_dir="$RECEIVER_DIR"
			LEG_ENV=()
			run_headless "$OUT/import/$project" none -- mise exec -- godot --headless --path "$project_dir" --import
			if [ "$(cat "$OUT/import/$project/exit-code.txt")" != "0" ]; then
				echo "run-gate2: import of $project_dir failed, see $OUT/import/$project/stdout.log" >&2
				exit 1
			fi
		done
	fi

	echo "run-gate2: shim-headless (canvas, $G2F_SHIM, headless capture host under strace)"
	g2_capture "$OUT/shim-headless/capture" "$CAPTURE_QUIT_FRAME" capture RS_FIXTURE_VARIANT=canvas "$G2F_SHIM"
	echo "run-gate2: shim-sabotage-omit-canvas-filter (as shim-headless, omit-op canvas_texture_set_texture_filter @$f11)"
	g2_capture "$OUT/shim-sabotage-omit-canvas-filter/capture" "" none RS_FIXTURE_VARIANT=canvas "$G2F_SHIM" \
		GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=canvas_texture_set_texture_filter GRC_SABOTAGE_FRAME="$f11"
	echo "run-gate2: shim-off (canvas, GRC_HEADLESS_CANVAS_TEXTURE=off, headless capture host)"
	g2_capture "$OUT/shim-off/capture" "" none RS_FIXTURE_VARIANT=canvas GRC_HEADLESS_CANVAS_TEXTURE=off
	echo "run-gate2: shim-off receiver (headless)"
	g2_receiver "$OUT/shim-off/capture" "$OUT/shim-off/receiver" headless
	echo "run-gate2: shim-invalid (GRC_HEADLESS_CANVAS_TEXTURE=bogus, headless)"
	g2_capture "$OUT/shim-invalid/capture" "" none RS_FIXTURE_VARIANT=canvas GRC_HEADLESS_CANVAS_TEXTURE=bogus

	# Gate 5's D11 under the shim: fixtures/gate5's `canvas` variant (a CanvasTexture created in
	# _ready, never drawn) on a headless host. Without the shim gate 5's capture-canvas refuses
	# every RID() geometry draw from then on; with it the capture must equal the main fixture's.
	if [ ! -f "$OUT/import/gate5-fixture/exit-code.txt" ]; then
		echo "run-gate2: import (fixtures/gate5, for shim-gate5-canvas)"
		LEG_ENV=()
		run_headless "$OUT/import/gate5-fixture" none -- mise exec -- godot --headless --path "$GATE5_FIXTURE_DIR" --import
	fi
	echo "run-gate2: shim-gate5-canvas (fixtures/gate5 canvas variant, $G2F_SHIM, headless)"
	CAPTURE_FIXTURE_DIR="$GATE5_FIXTURE_DIR"
	g2_capture "$OUT/shim-gate5-canvas" "" none RS_FIXTURE_VARIANT=canvas "$G2F_SHIM"

	echo "run-gate2: bringing up private gamescope for g2f rendered legs"
	gs_start 640 360 "$OUT/gamescope-g2f"
	legs_par_begin

	echo "run-gate2: reference-canvas (rendered fixture, RS_FIXTURE_VARIANT=canvas, extension absent)"
	REFERENCE_VARIANT=canvas
	run_reference "$OUT/reference-canvas"
	echo "run-gate2: shim-refused-rendered (canvas, $G2F_SHIM, rendered capture host: must refuse)"
	g2_capture_rendered "$OUT/shim-refused-rendered/capture" RS_FIXTURE_VARIANT=canvas "$G2F_SHIM"
	echo "run-gate2: shim-headless receiver (rendered)"
	g2_receiver "$OUT/shim-headless/capture" "$OUT/shim-headless/receiver" rendered
	echo "run-gate2: shim-sabotage-omit-canvas-filter receiver (rendered)"
	g2_receiver "$OUT/shim-sabotage-omit-canvas-filter/capture" "$OUT/shim-sabotage-omit-canvas-filter/receiver" rendered

	legs_par_end
	gs_teardown "$OUT/gamescope-g2f"
	GS_RUN_DIR=""
}

for group in "${GROUPS_RUN[@]}"; do
	case "$group" in
	g2a) run_g2a ;;
	g2b) run_g2b ;;
	g2c) run_g2c ;;
	g2d) run_g2d ;;
	g2e) run_g2e ;;
	g2f) run_g2f ;;
	esac
done

# Checker: writes $OUT/result.json and exits non-zero unless gate_passed.
echo "run-gate2: running checker"
cd "$REPO_ROOT"
# The checker only reads files, but it is heavy: it holds the shared quiet lock (lib/legs.sh),
# then the run's lock summary is written.
legs_run_checker mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/check-gate2.ts" --out "$OUT"

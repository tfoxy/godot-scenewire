#!/usr/bin/env bash
# Gate 3 runner: drives fixtures/gate3/ through the legs
# for the groups that have landed, then runs check-gate3.ts.
#
#   bash run-gate3.sh --extension /abs/path/render_stream_capture.gdextension \
#     --calibration /abs/path/record.json [--binary /abs/path/linux_release.x86_64] [--out DIR] \
#     [--legs g3a,g3c]
#
# --extension and --calibration are required; without them the runner refuses before doing
# anything. --binary defaults to the pinned 4.5.1 release template. --out defaults to
# artifacts/render-stream/gate3/<UTC>/ and must not already hold files. --legs selects leg groups
# (comma-separated); the default is every group whose increment has landed: g3a (G3a: the
# axis-aligned fixture's import, a 400-frame headless capture with both sinks, its rendered
# reference, a same-build repeat and an extension-armed reference), g3b (G3b: the receiver on
# g3a's capture, full and patch, a headless trace, the host sabotages freeze/perturb/omit-clip/
# omit-custom-rect on their own fresh captures, the receiver sabotages ignore-clip and
# clip-before-clear on g3a's capture, and root-size-observe), g3c (G3c: the rotated/scaled
# fixture fixtures/gate3-xform's import, capture, three rendered references, two rendered
# receivers, a perturb sabotage and the receiver's ignore-clip sabotage) and g3d (G3d: calibrator
# 6, `canvas_item_add_clip_ignore` -- refused and typed on render-stream/3, a real command replayed
# by the receiver since G5d (render-stream/4) -- a headless capture of the `clip-ignore` variant,
# its rendered reference and a rendered receiver on the capture's recording).
#
# NEVER Xvfb and never a desktop window: rendered legs share ONE private
# `gamescope --backend headless` per group (scripts/lib/gamescope.sh). Headless legs strip DISPLAY
# and WAYLAND_DISPLAY. Every launch strips every inherited GRC_* and RS_* variable and passes only
# what its leg wants (env.txt records it). Every capture runs with GRC_ROOT_SIZE=enforce-min-size.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate3"
XFORM_DIR="$EXPERIMENT_DIR/fixtures/gate3-xform"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"

# shellcheck source=lib/gamescope.sh
source "$SCRIPT_DIR/lib/gamescope.sh"
set -euo pipefail

EXPECTED_BINARY_SHA256="54cc228405e5be61934192e3bc5461c91dcb4a3275578b29a869557a4322e79c"

# Groups whose increment has landed, in run order.
LANDED_GROUPS=(g3a g3b g3c g3d)
KNOWN_GROUPS=(g3a g3b g3c g3d)

EXTENSION=""
CALIBRATION=""
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
OUT=""
LEGS_ARG=""

# The fixture's default timeline (fixtures/gate3/expected.json start_frame_default,
# step_frames_default): step k is applied at S + N*k.
START_FRAME=1
STEP_FRAMES=10

# The main capture runs 400 frames so the /proc maps/fd sample has time to run; the rendered legs
# run the fixture's default quit frame (S + N*9 + 11 = 102).
CAPTURE_QUIT_FRAME=400
HEADLESS_TIMEOUT_S=180
RENDERED_TIMEOUT_S=180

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
		# `pnpm render-stream:gate3 -- <flags>` forwards the separator itself.
		shift
		;;
	*)
		echo "run-gate3: unknown argument: $1" >&2
		exit 2
		;;
	esac
done

if [ -z "$EXTENSION" ] || [ ! -f "$EXTENSION" ]; then
	echo "run-gate3: extension not found -- pass --extension /abs/path/to/render_stream_capture.gdextension" >&2
	exit 1
fi
if [ -z "$CALIBRATION" ] || [ ! -f "$CALIBRATION" ]; then
	echo "run-gate3: calibration not found -- pass --calibration /abs/path/to/record.json" >&2
	exit 1
fi
EXTENSION="$(realpath "$EXTENSION")"
CALIBRATION="$(realpath "$CALIBRATION")"
if [ ! -x "$BINARY" ]; then
	echo "run-gate3: binary not found or not executable: $BINARY" >&2
	exit 1
fi
BINARY="$(realpath "$BINARY")"
if [ ! -f "$FIXTURE_DIR/project.godot" ]; then
	echo "run-gate3: $FIXTURE_DIR/project.godot is missing" >&2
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
			echo "run-gate3: unknown leg group: $group (known: ${KNOWN_GROUPS[*]})" >&2
			exit 2
			;;
		esac
		case " ${LANDED_GROUPS[*]} " in
		*" $group "*) ;;
		*)
			echo "run-gate3: leg group $group has not landed yet (landed: ${LANDED_GROUPS[*]})" >&2
			exit 2
			;;
		esac
		GROUPS_RUN+=("$group")
	done
fi

ACTUAL_BINARY_SHA256="$(sha256sum "$BINARY" | awk '{print $1}')"
if [ "$ACTUAL_BINARY_SHA256" != "$EXPECTED_BINARY_SHA256" ]; then
	echo "run-gate3: WARNING: $BINARY sha256 is $ACTUAL_BINARY_SHA256, expected $EXPECTED_BINARY_SHA256 (continuing: --binary may intentionally point at a different build)" >&2
fi

if [ -z "$OUT" ]; then
	# shellcheck source=lib/evidence-out.sh
	source "$SCRIPT_DIR/lib/evidence-out.sh"
	evidence_default_out run-gate3 gate3 "${GROUPS_RUN[@]}" || exit 2
fi
if [ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
	echo "run-gate3: $OUT already holds files; pass a fresh --out" >&2
	exit 1
fi
mkdir -p "$OUT"
OUT="$(realpath "$OUT")"
echo "run-gate3: evidence directory: $OUT (groups: ${GROUPS_RUN[*]})"
printf '{"path": "%s", "sha256": "%s"}\n' "$BINARY" "$ACTUAL_BINARY_SHA256" >"$OUT/binary.json"
receiver_prepare "$RECEIVER_DIR" "$OUT"
receiver_import "$OUT/receiver-import.log"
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
[ "$HAVE_STRACE" = "1" ] || echo "run-gate3: strace not installed -- headless-no-gpu will fail" >&2

# Whatever ends this script stops the Godot process it owns and tears its own compositor down.
# Only recorded pids are touched (gs_teardown re-verifies pid + start ticks).
cleanup() {
	if declare -F legs_par_cleanup >/dev/null; then
		legs_par_cleanup
	fi
	if [ -n "${CURRENT_CHILD_PID:-}" ] && kill -0 "$CURRENT_CHILD_PID" 2>/dev/null; then
		echo "run-gate3: stopping owned process $CURRENT_CHILD_PID" >&2
		kill "$CURRENT_CHILD_PID" 2>/dev/null || true
	fi
	if [ -n "${GS_RUN_DIR:-}" ]; then
		gs_teardown "$GS_RUN_DIR" || true
	fi
}
trap cleanup EXIT

# render-stream/2: every capture writes both sinks (recording.rs2 full, recording-patch.rs2 patch)
# and its payload store <capture>/store (the engine's hue-strip texture is the only payload).
RECORDING_NAME=recording.rs2
PATCH_RECORDING_NAME=recording-patch.rs2
CAPTURE_WITH_PATCH=1
LEGS_LOG="run-gate3"
# shellcheck source=lib/legs.sh
source "$SCRIPT_DIR/lib/legs.sh"

# A rendered fixture run (reference, reference-repeat, reference-armed): shots step-<k> at the
# settle frames and the step log. REFERENCE_ARMED=1 loads the capture extension armed with a
# full-sink stream and its store. REFERENCE_FIXTURE (reset after the call) picks the project
# (default fixtures/gate3); REFERENCE_EXTRA_ENV (reset after the call) adds fixture words, e.g.
# RS_FIXTURE_VARIANT=clip-ignore (G3d).
REFERENCE_ARMED=0
REFERENCE_FIXTURE=""
REFERENCE_EXTRA_ENV=()
run_reference() {
	local dir="$1" armed="$REFERENCE_ARMED" fixture="${REFERENCE_FIXTURE:-$FIXTURE_DIR}"
	local -a extra_env=()
	if [ "${#REFERENCE_EXTRA_ENV[@]}" -gt 0 ]; then
		extra_env=("${REFERENCE_EXTRA_ENV[@]}")
	fi
	REFERENCE_ARMED=0
	REFERENCE_FIXTURE=""
	REFERENCE_EXTRA_ENV=()
	mkdir -p "$dir/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$dir/shots" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl")
	if [ "$armed" = "1" ]; then
		mkdir -p "$dir/evidence"
		LEG_ENV+=(
			GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm GRC_STREAM_VERSION=24 GRC_VALIDATION_LOG=on
			GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
			GRC_RESOURCE_STORE_DIR="$dir/store"
		)
	fi
	if [ "${#extra_env[@]}" -gt 0 ]; then
		LEG_ENV+=("${extra_env[@]}")
	fi
	run_rendered "$dir" "$fixture"
}

run_g3a() {
	# import: the release template cannot load a loose project until the editor generated .godot/.
	echo "run-gate3: import"
	LEG_ENV=()
	run_headless "$OUT/import/fixture" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --import
	if [ "$(cat "$OUT/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate3: import of $FIXTURE_DIR failed, see $OUT/import/fixture/stdout.log" >&2
		exit 1
	fi

	# The capture host (headless, release template, extension armed, both sinks and the store,
	# strace + /proc maps/fd sample).
	echo "run-gate3: capture"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size)
	run_capture "$OUT/capture" "$CAPTURE_QUIT_FRAME" capture

	# Rendered legs: one private gamescope for all of them.
	echo "run-gate3: bringing up private gamescope for rendered legs"
	gs_start 640 360 "$OUT/gamescope"
	legs_par_begin

	echo "run-gate3: reference"
	run_reference "$OUT/reference"
	echo "run-gate3: reference-repeat"
	run_reference "$OUT/reference-repeat"
	echo "run-gate3: reference-armed (extension armed, stream on)"
	REFERENCE_ARMED=1
	run_reference "$OUT/reference-armed"

	legs_par_end
	gs_teardown "$OUT/gamescope"
	GS_RUN_DIR=""
}

# G3b: the receiver on g3a's capture (full and patch, a headless trace), the host sabotages
# (freeze-frame, perturb-transform, omit-op canvas_item_set_clip / canvas_item_set_custom_rect) on
# their own fresh captures, the two receiver sabotages on g3a's capture, and root-size-observe.
run_g3b() {
	local f1=$((START_FRAME + STEP_FRAMES * 1))
	local f2=$((START_FRAME + STEP_FRAMES * 2))
	local f3=$((START_FRAME + STEP_FRAMES * 3))
	local f7=$((START_FRAME + STEP_FRAMES * 7))

	# import: the release template cannot load a loose project until the editor generated .godot/.
	echo "run-gate3: import (receiver)"
	LEG_ENV=()
	run_headless "$OUT/import/receiver" none -- "$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --import
	if [ "$(cat "$OUT/import/receiver/exit-code.txt")" != "0" ]; then
		echo "run-gate3: import of $RECEIVER_DIR failed, see $OUT/import/receiver/stdout.log" >&2
		exit 1
	fi

	# Fresh captures for the host sabotages (freeze-frame, perturb-transform, the two omit-op
	# legs), and for root-size-observe (GRC_ROOT_SIZE left unset).
	echo "run-gate3: sabotage-freeze (capture, freeze-frame @$f2)"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size GRC_SABOTAGE=freeze-frame GRC_SABOTAGE_FRAME="$f2")
	run_capture "$OUT/sabotage-freeze/capture" "" none

	echo "run-gate3: sabotage-perturb (capture, perturb-transform @$f1)"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size GRC_SABOTAGE=perturb-transform GRC_SABOTAGE_FRAME="$f1")
	run_capture "$OUT/sabotage-perturb/capture" "" none

	echo "run-gate3: sabotage-omit-clip (capture, omit-op canvas_item_set_clip @$f3)"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=canvas_item_set_clip GRC_SABOTAGE_FRAME="$f3")
	run_capture "$OUT/sabotage-omit-clip/capture" "" none

	echo "run-gate3: sabotage-omit-custom-rect (capture, omit-op canvas_item_set_custom_rect @$f7)"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=canvas_item_set_custom_rect GRC_SABOTAGE_FRAME="$f7")
	run_capture "$OUT/sabotage-omit-custom-rect/capture" "" none

	echo "run-gate3: root-size-observe (capture, GRC_ROOT_SIZE unset)"
	CAPTURE_EXTRA_ENV=()
	run_capture "$OUT/root-size-observe/capture" "" none

	echo "run-gate3: receiver-headless-trace"
	if prepare_recording "$OUT/capture/$RECORDING_NAME" "$OUT/receiver-headless-trace"; then
		RECEIVER_STORE_DIR="$OUT/capture/store"
		run_receiver_headless "$OUT/receiver-headless-trace" openat
	fi

	# Rendered legs: one private gamescope for all of them.
	echo "run-gate3: bringing up private gamescope for g3b rendered legs"
	gs_start 640 360 "$OUT/gamescope-g3b"
	legs_par_begin

	echo "run-gate3: receiver"
	run_rendered_receiver "$OUT/capture" "$OUT/receiver"

	echo "run-gate3: receiver-patch (also dumps resolved state at every settle seq, for clip-rects-derived)"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	RECEIVER_STATE=1
	run_rendered_receiver "$OUT/capture" "$OUT/receiver-patch"

	echo "run-gate3: sabotage-receiver-ignore-clip (receiver on g3a's capture, RS_RECEIVER_SABOTAGE=ignore-clip)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_SABOTAGE=ignore-clip)
	run_rendered_receiver "$OUT/capture" "$OUT/sabotage-receiver-ignore-clip"

	echo "run-gate3: sabotage-receiver-clip-before-clear (receiver on g3a's capture, RS_RECEIVER_SABOTAGE=clip-before-clear)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_SABOTAGE=clip-before-clear)
	run_rendered_receiver "$OUT/capture" "$OUT/sabotage-receiver-clip-before-clear"

	echo "run-gate3: sabotage-freeze (receiver)"
	run_rendered_receiver "$OUT/sabotage-freeze/capture" "$OUT/sabotage-freeze/receiver"

	echo "run-gate3: sabotage-perturb (receiver)"
	run_rendered_receiver "$OUT/sabotage-perturb/capture" "$OUT/sabotage-perturb/receiver"

	echo "run-gate3: sabotage-omit-clip (receiver)"
	run_rendered_receiver "$OUT/sabotage-omit-clip/capture" "$OUT/sabotage-omit-clip/receiver"

	echo "run-gate3: sabotage-omit-custom-rect (receiver)"
	run_rendered_receiver "$OUT/sabotage-omit-custom-rect/capture" "$OUT/sabotage-omit-custom-rect/receiver"

	echo "run-gate3: root-size-observe (receiver)"
	run_rendered_receiver "$OUT/root-size-observe/capture" "$OUT/root-size-observe/receiver"

	legs_par_end
	gs_teardown "$OUT/gamescope-g3b"
	GS_RUN_DIR=""
}

# step_frame <k>: the frame step k is applied at (S + N*k with the fixture defaults).
step_frame() {
	echo $((START_FRAME + STEP_FRAMES * $1))
}

run_g3c() {
	# import-xform: the rotated/scaled fixture and the receiver project.
	echo "run-gate3: import-xform"
	for project in fixture receiver; do
		local project_dir="$XFORM_DIR"
		[ "$project" = "receiver" ] && project_dir="$RECEIVER_DIR"
		LEG_ENV=()
		if [[ "$project_dir" == "$RECEIVER_DIR" ]]; then
			run_headless "$OUT/import-xform/$project" none -- "$RECEIVER_EDITOR" --headless --path "$project_dir" --import
		else
			run_headless "$OUT/import-xform/$project" none -- mise exec -- godot --headless --path "$project_dir" --import
		fi
		if [ "$(cat "$OUT/import-xform/$project/exit-code.txt")" != "0" ]; then
			echo "run-gate3: import of $project_dir failed, see $OUT/import-xform/$project/stdout.log" >&2
			exit 1
		fi
	done

	# Capture hosts (headless, release template, armed, both sinks and the store, the fixture's
	# default quit frame S + N*4 + 11).
	echo "run-gate3: capture-xform"
	CAPTURE_FIXTURE_DIR="$XFORM_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size)
	run_capture "$OUT/capture-xform" "" none
	local f1
	f1="$(step_frame 1)"
	echo "run-gate3: sabotage-xform-perturb (perturb-transform @$f1)"
	CAPTURE_FIXTURE_DIR="$XFORM_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size GRC_SABOTAGE=perturb-transform GRC_SABOTAGE_FRAME="$f1")
	run_capture "$OUT/sabotage-xform-perturb/capture" "" none

	echo "run-gate3: bringing up private gamescope for g3c's rendered legs"
	gs_start 640 360 "$OUT/gamescope-xform"
	legs_par_begin

	echo "run-gate3: reference-xform"
	REFERENCE_FIXTURE="$XFORM_DIR"
	run_reference "$OUT/reference-xform"
	echo "run-gate3: reference-xform-repeat"
	REFERENCE_FIXTURE="$XFORM_DIR"
	run_reference "$OUT/reference-xform-repeat"
	echo "run-gate3: reference-xform-armed (extension armed, stream on)"
	REFERENCE_FIXTURE="$XFORM_DIR"
	REFERENCE_ARMED=1
	run_reference "$OUT/reference-xform-armed"

	echo "run-gate3: receiver-xform"
	run_rendered_receiver "$OUT/capture-xform" "$OUT/receiver-xform"
	echo "run-gate3: receiver-xform-patch"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/capture-xform" "$OUT/receiver-xform-patch"
	echo "run-gate3: sabotage-xform-perturb (receiver)"
	run_rendered_receiver "$OUT/sabotage-xform-perturb/capture" "$OUT/sabotage-xform-perturb/receiver"
	echo "run-gate3: sabotage-xform-receiver-ignore-clip"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_SABOTAGE=ignore-clip)
	run_rendered_receiver "$OUT/capture-xform" "$OUT/sabotage-xform-receiver-ignore-clip"

	legs_par_end
	gs_teardown "$OUT/gamescope-xform"
	GS_RUN_DIR=""
}

# group g3d: calibrator 6, canvas_item_add_clip_ignore (refused and typed on render-stream/3, a real command since G5d).
# RS_FIXTURE_VARIANT=clip-ignore adds the static raw item RI; it is disjoint from every other
# fixture region, so the main (non-variant) legs of g3a are untouched. Now that g3b's receiver
# apply-order fix has landed, receiver-clip-ignore replays and compares every one of the ten
# settle steps, same as g3a's own receiver would -- RI never redraws, so the only question is
# whether the base scene's own clipping Controls still replay correctly alongside it, which g3b's
# own legs already answer. On /3 this leg showed region `ri` alone disagreeing; since G5d the
# receiver replays add_clip_ignore and matches the reference everywhere.
run_g3d() {
	echo "run-gate3: capture-clip-ignore"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_VARIANT=clip-ignore)
	run_capture "$OUT/capture-clip-ignore" "$CAPTURE_QUIT_FRAME" none

	echo "run-gate3: bringing up private gamescope for rendered legs (g3d)"
	gs_start 640 360 "$OUT/gamescope-g3d"
	legs_par_begin

	echo "run-gate3: reference-clip-ignore"
	REFERENCE_EXTRA_ENV=(RS_FIXTURE_VARIANT=clip-ignore)
	run_reference "$OUT/reference-clip-ignore"

	echo "run-gate3: receiver-clip-ignore"
	run_rendered_receiver "$OUT/capture-clip-ignore" "$OUT/receiver-clip-ignore"

	legs_par_end
	gs_teardown "$OUT/gamescope-g3d"
	GS_RUN_DIR=""
}

for group in "${GROUPS_RUN[@]}"; do
	case "$group" in
	g3a) run_g3a ;;
	g3b) run_g3b ;;
	g3c) run_g3c ;;
	g3d) run_g3d ;;
	esac
done

# Checker: writes $OUT/result.json and exits non-zero unless gate_passed.
echo "run-gate3: running checker"
cd "$REPO_ROOT"
# The checker only reads files, but it is heavy: it holds the shared quiet lock (lib/legs.sh),
# then the run's lock summary is written.
legs_run_checker mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/check-gate3.ts" --out "$OUT"

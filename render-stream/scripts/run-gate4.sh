#!/usr/bin/env bash
# Gate 4 runner: drives fixtures/gate4/ through the legs
# for the groups that have landed, then runs check-gate4.ts.
#
#   bash run-gate4.sh --extension /abs/path/render_stream_capture.gdextension \
#     (--calibration /abs/path/record.json | --abi-table /abs/path/table.json) [--binary /abs/path/linux_release.x86_64] [--out DIR] \
#     [--legs g4a,g4b] [--record-only [--editor FILE]]
#
# --extension and one of --calibration or --abi-table are required; without them the runner
# refuses before doing anything. --binary defaults to the pinned 4.5.1 release template. --out defaults to
# artifacts/render-stream/gate4/<UTC>/ and must not already hold files. --legs selects leg groups
# (comma-separated); the default is every group whose increment has landed.
#
# --record-only (off by default) records, and judges nothing but the recordings. For the chosen
# groups it runs the import and the main captures (capture, layout/capture, layout/lcd/capture,
# rich-capture, rich-underline/capture, i18n/capture, msdf/capture) headless, one child script per
# group and at most 3 at once, each capture with its own HOME under <out>/home/: no gamescope, no
# reference, no receiver or receiver import, no sabotage legs. A capture is killed after 45 s; after
# one that never switched on, its group's remaining captures are skipped and reported as failed.
# check-gate4-recordings.ts then
# requires of every capture that it switched on and exited 0, that both sinks decode up to an end
# record, that the patch sink equals the full one, that the store is complete and that
# rs-core-check accepts both sinks. It writes <out>/recordings-result.json, never result.json, so
# nothing that reads a gate's verdict accepts the folder, and the last line says "recordings only,
# NOT a gate 4 result". --out defaults to artifacts/render-stream/gate4-record/<UTC>/.
# --editor FILE (with --record-only only) imports with that editor binary instead of
# `mise exec -- godot`, for a --binary of another engine version. An import writes .godot/, .import
# and .uid files into its project, so it and the captures then use private copies of the fixtures
# under <out>/projects/ and leave the checkout's fixtures alone. Official 4.7.2 release templates
# refuse --path and load the project beside their own executable, so each capture then starts a
# copy of --binary inside its fixture copy, without --path; the copy is removed afterwards.
#
# The groups: g4a (G4a: font
# provisioning and the Latin grayscale fixture's import, a 400-frame headless capture with both
# sinks and the store, its rendered reference and a same-build repeat with the glyph oracle on,
# and an extension-armed reference with the oracle off), g4b (G4b: the unchanged receiver on the
# main capture's full and patch sinks plus a headless openat trace, and three sabotage captures
# -- freeze-frame, perturb-transform and omit-op texture_2d_update -- each with its own rendered
# receiver). g4b needs g4a's capture and reference in the same run (pass --legs g4a,g4b). g4c (G4c:
# fixtures/gate4-layout -- sizes, pages, wrapping, alignment, clip_text, outline, shadow, subpixel,
# page lifetime -- through G4a's and G4b's legs under <out>/layout/, plus the LCD variant's
# capture, reference and receiver and sabotage-layout-omit-atlas; independent of g4a/g4b). g4d
# (G4d: fixtures/gate4-rich/, a RichTextLabel with colour, font_size, bold, italic, bgcolor and
# outlined spans plus an append_text step, under its own rich-*/ directories so it never collides
# with g4a/g4b; three rendered references, two rendered receivers, and an underline variant --
# rich-underline/{capture,reference,receiver} -- whose add_line was typed unsupported on /3 and is
# a replayed wide line since G5d, render-stream/4) is also
# independent of g4a/g4b and can run alone. g4f (G4f: fixtures/gate4-i18n -- multilingual shaping
# with Open Sans and the three pinned engine fallbacks: Greek, Cyrillic, NFD Vietnamese, Arabic,
# Persian, Hebrew with niqqud, mixed bidi, Devanagari and a hex box -- through G4a's and G4b's legs
# under <out>/i18n/, plus sabotage-i18n-omit-atlas) is independent of the others too. g4e (G4e2:
# fixtures/gate4-msdf -- MSDF text on render-stream/3 -- under <out>/msdf/: a capture, three
# references, two receivers and a headless trace, sabotage-msdf-perturb-glyph,
# sabotage-msdf-receiver-drop, and sabotage-gray-perturb-glyph on fixtures/gate4, which is judged
# against g4a's reference, so g4e needs g4a in the same run). Every capture speaks render-stream/3
# since G4e2 (recording files keep their .rs2 names).
#
# NEVER Xvfb and never a desktop window: rendered legs share ONE private
# `gamescope --backend headless` per group (scripts/lib/gamescope.sh). Headless legs strip DISPLAY
# and WAYLAND_DISPLAY. Every launch strips every inherited GRC_* and RS_* variable and passes only
# what its leg wants (env.txt records it). Every capture runs with GRC_ROOT_SIZE=enforce-min-size.
# Fonts are provisioned (scripts/lib/provision-fonts.sh, Q6a) before the
# import; a mismatching or missing font stops the run.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate4"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"

# shellcheck source=lib/gamescope.sh
source "$SCRIPT_DIR/lib/gamescope.sh"
set -euo pipefail

EXPECTED_BINARY_SHA256="54cc228405e5be61934192e3bc5461c91dcb4a3275578b29a869557a4322e79c"

# Groups whose increment has landed, in run order.
LANDED_GROUPS=(g4a g4b g4c g4d g4e g4f)
KNOWN_GROUPS=(g4a g4b g4c g4d g4e g4f)

# The fixture's default timeline (fixtures/gate4/expected.json): S=1, N=10, so step k's applied
# frame is S+N*k and its "early" shot (one frame after an upload, Q6b "Intermediate shots") is
# S+N*k+1.
START_FRAME4=1
STEP_FRAMES4=10
step_frame4() { echo $((START_FRAME4 + STEP_FRAMES4 * $1)); }

# fixtures/gate4-rich/ (G4d): its own fixture (RichTextLabel spans), so its legs live under
# rich-*/ to avoid colliding with g4a/g4b's capture/, reference/, receiver/. Its timeline is
# S=1, N=10 too, but only 6 steps (0..5, no "early" shots).
RICH_FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/gate4-rich"
step_frame4d() { echo $((START_FRAME4 + STEP_FRAMES4 * $1)); }

EXTENSION=""
CALIBRATION=""
ABI_TABLE=""
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
OUT=""
LEGS_ARG=""
RECORD_ONLY=0
RECORD_CHILD="" # internal: the leg group a --record-only child script records
EDITOR_BIN=""
RECORD_ENV=() # words a --record-only child adds to a main capture's environment (its private HOME)

# The main capture runs 400 frames so the /proc maps/fd sample has time to run (as gates 0-3; the
# contract's leg table said 102); the rendered legs run the
# fixture's default quit frame (S + N*9 + 11 = 102).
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
	--abi-table)
		ABI_TABLE="${2:-}"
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
	--record-only)
		RECORD_ONLY=1
		shift
		;;
	--record-child)
		RECORD_CHILD="${2:-}"
		shift 2
		;;
	--editor)
		[ -n "${2:-}" ] || { echo "run-gate4: --editor needs a file" >&2; exit 2; }
		EDITOR_BIN="$2"
		shift 2
		;;
	-h | --help)
		usage
		exit 0
		;;
	--)
		# `pnpm render-stream:gate4 -- <flags>` forwards the separator itself.
		shift
		;;
	*)
		echo "run-gate4: unknown argument: $1" >&2
		exit 2
		;;
	esac
done

if [ "$RECORD_ONLY" = 0 ] && [ -n "$EDITOR_BIN$RECORD_CHILD" ]; then
	echo "run-gate4: --editor is only for --record-only: the full gate imports with mise's godot" >&2
	exit 2
fi
if [ -n "$EDITOR_BIN" ]; then
	[ -f "$EDITOR_BIN" ] && [ -x "$EDITOR_BIN" ] || { echo "run-gate4: editor not found or not executable: $EDITOR_BIN" >&2; exit 1; }
	EDITOR_BIN="$(realpath "$EDITOR_BIN")"
fi
if [ -z "$EXTENSION" ] || [ ! -f "$EXTENSION" ]; then
	echo "run-gate4: extension not found -- pass --extension /abs/path/to/render_stream_capture.gdextension" >&2
	exit 1
fi
if { [ -z "$CALIBRATION" ] && [ -z "$ABI_TABLE" ]; } ||
   { [ -n "$CALIBRATION" ] && [ -n "$ABI_TABLE" ]; }; then
	echo "run-gate4: pass exactly one of --calibration or --abi-table" >&2
	exit 1
fi
EXTENSION="$(realpath "$EXTENSION")"
if [ -n "$CALIBRATION" ]; then
	[ -f "$CALIBRATION" ] || { echo "run-gate4: calibration not found: $CALIBRATION" >&2; exit 1; }
	CALIBRATION="$(realpath "$CALIBRATION")"
else
	[ -f "$ABI_TABLE" ] || { echo "run-gate4: ABI table not found: $ABI_TABLE" >&2; exit 1; }
	ABI_TABLE="$(realpath "$ABI_TABLE")"
fi
if [ ! -x "$BINARY" ]; then
	echo "run-gate4: binary not found or not executable: $BINARY" >&2
	exit 1
fi
BINARY="$(realpath "$BINARY")"
if [ ! -f "$FIXTURE_DIR/project.godot" ]; then
	echo "run-gate4: $FIXTURE_DIR/project.godot is missing" >&2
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
			echo "run-gate4: unknown leg group: $group (known: ${KNOWN_GROUPS[*]})" >&2
			exit 2
			;;
		esac
		case " ${LANDED_GROUPS[*]} " in
		*" $group "*) ;;
		*)
			echo "run-gate4: leg group $group has not landed yet (landed: ${LANDED_GROUPS[*]})" >&2
			exit 2
			;;
		esac
		GROUPS_RUN+=("$group")
	done
fi
case " ${GROUPS_RUN[*]} " in
*" g4b "*)
	case " ${GROUPS_RUN[*]} " in
	*" g4a "*) ;;
	*)
		echo "run-gate4: g4b needs g4a's capture and reference; pass --legs g4a,g4b" >&2
		exit 2
		;;
	esac
	;;
esac
case " ${GROUPS_RUN[*]} " in
*" g4e "*)
	case " ${GROUPS_RUN[*]} " in
	*" g4a "*) ;;
	*)
		echo "run-gate4: g4e needs g4a's reference (sabotage-gray-perturb-glyph); pass --legs g4a,g4e" >&2
		exit 2
		;;
	esac
	;;
esac

if [ -z "$RECORD_CHILD" ]; then
	ACTUAL_BINARY_SHA256="$(sha256sum "$BINARY" | awk '{print $1}')"
	if [ "$ACTUAL_BINARY_SHA256" != "$EXPECTED_BINARY_SHA256" ]; then
		echo "run-gate4: WARNING: $BINARY sha256 is $ACTUAL_BINARY_SHA256, expected $EXPECTED_BINARY_SHA256 (continuing: --binary may intentionally point at a different build)" >&2
	fi

	if [ -z "$OUT" ]; then
		# shellcheck source=lib/evidence-out.sh
		source "$SCRIPT_DIR/lib/evidence-out.sh"
		gate_dir=gate4
		[ "$RECORD_ONLY" = 0 ] || gate_dir=gate4-record
		evidence_default_out run-gate4 "$gate_dir" "${GROUPS_RUN[@]}" || exit 2
	fi
	if [ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
		echo "run-gate4: $OUT already holds files; pass a fresh --out" >&2
		exit 1
	fi
	mkdir -p "$OUT"
	OUT="$(realpath "$OUT")"
	echo "run-gate4: evidence directory: $OUT (groups: ${GROUPS_RUN[*]})"
	printf '{"path": "%s", "sha256": "%s"}\n' "$BINARY" "$ACTUAL_BINARY_SHA256" >"$OUT/binary.json"
	if [ "$RECORD_ONLY" = 0 ]; then
		receiver_prepare "$RECEIVER_DIR" "$OUT"
		receiver_import "$OUT/receiver-import.log"
	fi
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
		printf ']'
		if [ "$RECORD_ONLY" = 1 ]; then
			python3 -c '
import json, sys
binary, sha, editor, calibration, table = sys.argv[1:6]
print(", " + json.dumps({
    "mode": "record-only",
    "binary": {"path": binary, "sha256": sha},
    "editor": editor or "mise exec -- godot",
    "calibration": {"kind": "calibration", "path": calibration} if calibration else {"kind": "abi-table", "path": table},
})[1:-1], end="")
' "$BINARY" "$ACTUAL_BINARY_SHA256" "$EDITOR_BIN" "$CALIBRATION" "$ABI_TABLE"
		fi
		printf '}\n'
	} >"$OUT/legs.json"
fi

HAVE_STRACE=0
command -v strace >/dev/null 2>&1 && HAVE_STRACE=1
[ "$HAVE_STRACE" = "1" ] || echo "run-gate4: strace not installed -- headless-no-gpu will fail" >&2

# Whatever ends this script stops the Godot process it owns and tears its own compositor down.
# Only recorded pids are touched (gs_teardown re-verifies pid + start ticks).
cleanup() {
	if [ -n "${CURRENT_CHILD_PID:-}" ] && kill -0 "$CURRENT_CHILD_PID" 2>/dev/null; then
		echo "run-gate4: stopping owned process $CURRENT_CHILD_PID" >&2
		kill "$CURRENT_CHILD_PID" 2>/dev/null || true
	fi
	if [ -n "${GS_RUN_DIR:-}" ]; then
		gs_teardown "$GS_RUN_DIR" || true
	fi
}
trap cleanup EXIT

# render-stream/3 since G4e2 (the file names keep their .rs2 spelling, as the rs2 modules do): every
# capture writes both sinks (recording.rs2 full, recording-patch.rs2 patch)
# and its payload store <capture>/store (the glyph atlas pages and the engine's hue strip).
RECORDING_NAME=recording.rs2
PATCH_RECORDING_NAME=recording-patch.rs2
CAPTURE_WITH_PATCH=1
LEGS_LOG="run-gate4"
# shellcheck source=lib/legs.sh
source "$SCRIPT_DIR/lib/legs.sh"

# A rendered fixture run (reference, reference-repeat, reference-armed): shots step-0..9 at the
# settle frames and early-1,4,7 one frame after the steps that upload, the step log and env.json.
# REFERENCE_ORACLE=1 turns the glyph oracle on (oracle/glyphs.jsonl, oracle/pages/);
# REFERENCE_ARMED=1 loads the capture extension armed with a full-sink stream and its store (the
# oracle is then off: the fixture refuses it next to any GRC_* variable).
# REFERENCE_FIXTURE_DIR picks another fixture project (g4c: fixtures/gate4-layout) and
# REFERENCE_VARIANT sets RS_FIXTURE_VARIANT; all four are reset after the call.
REFERENCE_ARMED=0
REFERENCE_ORACLE=0
REFERENCE_FIXTURE_DIR=""
REFERENCE_VARIANT=""
run_reference() {
	local dir="$1" armed="$REFERENCE_ARMED" oracle="$REFERENCE_ORACLE"
	local project="${REFERENCE_FIXTURE_DIR:-$FIXTURE_DIR}" variant="$REFERENCE_VARIANT"
	REFERENCE_ARMED=0
	REFERENCE_ORACLE=0
	REFERENCE_FIXTURE_DIR=""
	REFERENCE_VARIANT=""
	mkdir -p "$dir/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$dir/shots" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_ENV_LOG="$dir/env.json")
	if [ -n "$variant" ]; then
		LEG_ENV+=(RS_FIXTURE_VARIANT="$variant")
	fi
	if [ "$oracle" = "1" ]; then
		mkdir -p "$dir/oracle"
		LEG_ENV+=(RS_FIXTURE_GLYPH_LOG="$dir/oracle/glyphs.jsonl")
	fi
	if [ "$armed" = "1" ]; then
		mkdir -p "$dir/evidence"
		LEG_ENV+=(
			GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_ABI_TABLE="$ABI_TABLE" GRC_MODE=arm GRC_STREAM_VERSION=24
			GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
			GRC_RESOURCE_STORE_DIR="$dir/store"
		)
	fi
	run_rendered "$dir" "$project"
}

# The main captures, one function each: the full gate and --record-only run the same ones.
capture_main() {
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_ENV_LOG="$OUT/capture/env.json" ${RECORD_ENV[@]+"${RECORD_ENV[@]}"})
	run_capture "$OUT/capture" "$CAPTURE_QUIT_FRAME" capture
}

run_g4a() {
	# Fonts first: the lock's bytes, verified, into the ignored fonts/.
	echo "run-gate4: provisioning fonts"
	mkdir -p "$OUT/import"
	if ! bash "$SCRIPT_DIR/lib/provision-fonts.sh" "$FIXTURE_DIR" >"$OUT/import/fonts.log" 2>&1; then
		cat "$OUT/import/fonts.log" >&2
		echo "run-gate4: font provisioning failed, see $OUT/import/fonts.log" >&2
		exit 1
	fi

	# import: the release template cannot load a loose project until the editor generated .godot/.
	echo "run-gate4: import"
	LEG_ENV=()
	run_headless "$OUT/import/fixture" none -- mise exec -- godot --headless --path "$FIXTURE_DIR" --import
	if [ "$(cat "$OUT/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate4: import of $FIXTURE_DIR failed, see $OUT/import/fixture/stdout.log" >&2
		exit 1
	fi

	# The capture host (headless, release template, extension armed, both sinks and the store,
	# strace + /proc maps/fd sample, env.json; the oracle never runs here).
	echo "run-gate4: capture"
	capture_main

	# Rendered legs: one private gamescope for all of them.
	echo "run-gate4: bringing up private gamescope for rendered legs"
	gs_start 640 360 "$OUT/gamescope"

	echo "run-gate4: reference (oracle on)"
	REFERENCE_ORACLE=1
	run_reference "$OUT/reference"
	echo "run-gate4: reference-repeat (oracle on)"
	REFERENCE_ORACLE=1
	run_reference "$OUT/reference-repeat"
	echo "run-gate4: reference-armed (extension armed, stream on, oracle off)"
	REFERENCE_ARMED=1
	run_reference "$OUT/reference-armed"

	gs_teardown "$OUT/gamescope"
	GS_RUN_DIR=""
}

# early_shots_csv <recording>: CSV of the seqs published at the gate 4 fixture's early frames
# (12, 42, 72 -- S+N*k+1 for k in {1,4,7}; G4a's As-built
# note: receivers must also shoot these, or a page published one frame late would be missed).
early_shots_csv() {
	local rec="$1" out="" sep="" seq
	for k in 1 4 7; do
		seq="$(seq_at_frame "$rec" "$(($(step_frame4 "$k") + 1))" || true)"
		if [ -n "$seq" ]; then
			out="$out$sep$seq"
			sep=","
		fi
	done
	echo "$out"
}

# g4_capture <dir> [extra env words...]: a headless capture host on fixtures/gate4 at the
# fixture's own default quit frame (102, unlike g4a's 400-frame main capture), both sinks and its
# store, for a sabotage leg.
g4_capture() {
	local dir="$1"
	shift
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size "$@")
	run_capture "$dir" "" none
}

run_g4b() {
	# The unchanged receiver on the main capture: full sink, patch sink, and a headless trace
	# (openat, for receiver-never-loaded-fixture / receiver-never-shapes).
	echo "run-gate4: receiver-headless-trace"
	if prepare_recording "$OUT/capture/$RECORDING_NAME" "$OUT/receiver-headless-trace"; then
		RECEIVER_STORE_DIR="$OUT/capture/store"
		run_receiver_headless "$OUT/receiver-headless-trace" openat
	fi

	# Sabotage captures (headless, the fixture's default 102-frame run): freeze-frame at step 1's
	# applied frame (11), perturb-transform at step 2's (21), omit-op texture_2d_update at step
	# 4's (41) -- leg table; predictions are fixtures/gate4/expected.json
	# "predictions" (make_expected.py, never hand-edited).
	echo "run-gate4: sabotage-freeze (capture, freeze-frame @$(step_frame4 1))"
	g4_capture "$OUT/sabotage-freeze/capture" GRC_SABOTAGE=freeze-frame GRC_SABOTAGE_FRAME="$(step_frame4 1)"
	echo "run-gate4: sabotage-perturb (capture, perturb-transform @$(step_frame4 2))"
	g4_capture "$OUT/sabotage-perturb/capture" GRC_SABOTAGE=perturb-transform GRC_SABOTAGE_FRAME="$(step_frame4 2)"
	echo "run-gate4: sabotage-omit-atlas (capture, omit-op texture_2d_update @$(step_frame4 4))"
	g4_capture "$OUT/sabotage-omit-atlas/capture" GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=texture_2d_update GRC_SABOTAGE_FRAME="$(step_frame4 4)"

	# Rendered receiver legs: one private gamescope for all of them (the main receiver, its patch
	# twin, and the three sabotage receivers).
	echo "run-gate4: bringing up private gamescope for g4b receiver legs"
	gs_start 640 360 "$OUT/gamescope-g4b"

	echo "run-gate4: receiver (full sink)"
	RECEIVER_EXTRA_SHOTS="$(early_shots_csv "$OUT/capture/$RECORDING_NAME")"
	run_rendered_receiver "$OUT/capture" "$OUT/receiver"

	echo "run-gate4: receiver-patch"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	RECEIVER_EXTRA_SHOTS="$(early_shots_csv "$OUT/capture/$RECORDING_NAME")"
	run_rendered_receiver "$OUT/capture" "$OUT/receiver-patch"

	for kind in freeze perturb omit-atlas; do
		echo "run-gate4: sabotage-$kind (receiver)"
		run_rendered_receiver "$OUT/sabotage-$kind/capture" "$OUT/sabotage-$kind/receiver"
	done

	gs_teardown "$OUT/gamescope-g4b"
	GS_RUN_DIR=""
}

# --- g4c: fixtures/gate4-layout, every leg under $OUT/layout/ ---

LAYOUT_DIR="$EXPERIMENT_DIR/fixtures/gate4-layout"
# The layout fixture's early shots (one frame after each step that uploads: its expected.json
# early_shot_steps) and its multi-page step (sabotage-layout-omit-atlas).
LAYOUT_EARLY_STEPS=(1 2 3 4 6 7 8)
LAYOUT_OMIT_STEP=7

# layout_early_csv <recording>: CSV of the seqs published at S+N*k+1 for the layout's early steps.
layout_early_csv() {
	local rec="$1" out="" sep="" seq k
	for k in "${LAYOUT_EARLY_STEPS[@]}"; do
		seq="$(seq_at_frame "$rec" "$(($(step_frame4 "$k") + 1))" || true)"
		if [ -n "$seq" ]; then
			out="$out$sep$seq"
			sep=","
		fi
	done
	echo "$out"
}

capture_layout() {
	CAPTURE_FIXTURE_DIR="$LAYOUT_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_ENV_LOG="$OUT/layout/capture/env.json" ${RECORD_ENV[@]+"${RECORD_ENV[@]}"})
	run_capture "$OUT/layout/capture" "$CAPTURE_QUIT_FRAME" capture
}

capture_lcd() {
	CAPTURE_FIXTURE_DIR="$LAYOUT_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_VARIANT=lcd ${RECORD_ENV[@]+"${RECORD_ENV[@]}"})
	run_capture "$OUT/layout/lcd/capture" "" none
}

run_g4c() {
	local L="$OUT/layout"
	mkdir -p "$L/import"
	echo "run-gate4: g4c: provisioning fonts for fixtures/gate4-layout"
	if ! bash "$SCRIPT_DIR/lib/provision-fonts.sh" "$LAYOUT_DIR" >"$L/import/fonts.log" 2>&1; then
		cat "$L/import/fonts.log" >&2
		echo "run-gate4: font provisioning failed, see $L/import/fonts.log" >&2
		exit 1
	fi
	# import: the release template cannot load a loose project (or resolve the receiver's
	# class_name scripts) until the editor generated its .godot/; a fresh worktree has none.
	echo "run-gate4: g4c: import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$L/import/fixture" none -- mise exec -- godot --headless --path "$LAYOUT_DIR" --import
	if [ "$(cat "$L/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate4: import of $LAYOUT_DIR failed, see $L/import/fixture/stdout.log" >&2
		exit 1
	fi
	LEG_ENV=()
	run_headless "$L/import/receiver" none -- "$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --import
	if [ "$(cat "$L/import/receiver/exit-code.txt")" != "0" ]; then
		echo "run-gate4: import of $RECEIVER_DIR failed, see $L/import/receiver/stdout.log" >&2
		exit 1
	fi

	# capture-layout: as g4a's capture (400 frames, both sinks, store, strace + maps, env.json).
	echo "run-gate4: capture-layout"
	capture_layout

	echo "run-gate4: sabotage-layout-omit-atlas (capture, omit-op texture_2d_update @$(step_frame4 "$LAYOUT_OMIT_STEP"))"
	CAPTURE_FIXTURE_DIR="$LAYOUT_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=texture_2d_update
		GRC_SABOTAGE_FRAME="$(step_frame4 "$LAYOUT_OMIT_STEP")")
	run_capture "$L/sabotage-omit-atlas/capture" "" none

	echo "run-gate4: capture-lcd (RS_FIXTURE_VARIANT=lcd)"
	capture_lcd

	echo "run-gate4: g4c: receiver-headless-trace"
	if prepare_recording "$L/capture/$RECORDING_NAME" "$L/receiver-headless-trace"; then
		RECEIVER_STORE_DIR="$L/capture/store"
		run_receiver_headless "$L/receiver-headless-trace" openat
	fi

	echo "run-gate4: bringing up private gamescope for g4c rendered legs"
	gs_start 640 360 "$OUT/gamescope-g4c"

	echo "run-gate4: reference-layout (oracle on)"
	REFERENCE_FIXTURE_DIR="$LAYOUT_DIR"
	REFERENCE_ORACLE=1
	run_reference "$L/reference"
	echo "run-gate4: reference-layout-repeat (oracle on)"
	REFERENCE_FIXTURE_DIR="$LAYOUT_DIR"
	REFERENCE_ORACLE=1
	run_reference "$L/reference-repeat"
	echo "run-gate4: reference-layout-armed (extension armed, stream on, oracle off)"
	REFERENCE_FIXTURE_DIR="$LAYOUT_DIR"
	REFERENCE_ARMED=1
	run_reference "$L/reference-armed"
	echo "run-gate4: reference-lcd (RS_FIXTURE_VARIANT=lcd, oracle off)"
	REFERENCE_FIXTURE_DIR="$LAYOUT_DIR"
	REFERENCE_VARIANT=lcd
	run_reference "$L/lcd/reference"

	echo "run-gate4: receiver-layout (full sink)"
	RECEIVER_EXTRA_SHOTS="$(layout_early_csv "$L/capture/$RECORDING_NAME")"
	run_rendered_receiver "$L/capture" "$L/receiver"
	echo "run-gate4: receiver-layout-patch"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	RECEIVER_EXTRA_SHOTS="$(layout_early_csv "$L/capture/$RECORDING_NAME")"
	run_rendered_receiver "$L/capture" "$L/receiver-patch"
	echo "run-gate4: sabotage-layout-omit-atlas (receiver)"
	run_rendered_receiver "$L/sabotage-omit-atlas/capture" "$L/sabotage-omit-atlas/receiver"
	echo "run-gate4: receiver-lcd"
	run_rendered_receiver "$L/lcd/capture" "$L/lcd/receiver"

	gs_teardown "$OUT/gamescope-g4c"
	GS_RUN_DIR=""
}

# run_rich_reference <dir> [variant]: as run_reference, for fixtures/gate4-rich. `variant`
# (optional, e.g. "underline") sets RS_FIXTURE_VARIANT. REFERENCE_ARMED/REFERENCE_ORACLE as
# run_reference (both reset to 0 after the call).
run_rich_reference() {
	local dir="$1" variant="${2:-}" armed="$REFERENCE_ARMED" oracle="$REFERENCE_ORACLE"
	REFERENCE_ARMED=0
	REFERENCE_ORACLE=0
	mkdir -p "$dir/shots"
	LEG_ENV=(RS_FIXTURE_SHOT_DIR="$dir/shots" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl" RS_FIXTURE_ENV_LOG="$dir/env.json")
	if [ -n "$variant" ]; then
		LEG_ENV+=(RS_FIXTURE_VARIANT="$variant")
	fi
	if [ "$oracle" = "1" ]; then
		mkdir -p "$dir/oracle"
		LEG_ENV+=(RS_FIXTURE_GLYPH_LOG="$dir/oracle/glyphs.jsonl")
	fi
	if [ "$armed" = "1" ]; then
		mkdir -p "$dir/evidence"
		LEG_ENV+=(
			GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_ABI_TABLE="$ABI_TABLE" GRC_MODE=arm GRC_STREAM_VERSION=24
			GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
			GRC_RESOURCE_STORE_DIR="$dir/store"
		)
	fi
	run_rendered "$dir" "$RICH_FIXTURE_DIR"
}

# run_g4d: fixtures/gate4-rich/ (RichTextLabel spans). Its own fixture, provisioned and imported
# like g4a's, then a 400-frame capture (env.json, both sinks, store), three rendered references
# (oracle on, oracle on again, extension-armed with oracle off) and two rendered receivers (full
# and patch sinks) -- all under rich-*/ so they never collide with g4a/g4b's directories in the
# same --out. The underline variant (RS_FIXTURE_VARIANT=underline) gets its own fresh capture,
# rendered reference and rendered receiver under rich-underline/ ("capture-
# underline and receiver-underline -> unsupported, mismatch only in its region" on /3; both
# success, receiver equal to the reference, since G5d), which needs a rendered reference-underline
# too, to know where the real stroke pixels are -- not named in the contract's leg list, added
# here as built, mirroring G4c's three-leg LCD variant).
capture_rich() {
	CAPTURE_FIXTURE_DIR="$RICH_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_ENV_LOG="$OUT/rich-capture/env.json" ${RECORD_ENV[@]+"${RECORD_ENV[@]}"})
	run_capture "$OUT/rich-capture" "$CAPTURE_QUIT_FRAME" capture
}

capture_rich_underline() {
	CAPTURE_FIXTURE_DIR="$RICH_FIXTURE_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_VARIANT=underline ${RECORD_ENV[@]+"${RECORD_ENV[@]}"})
	run_capture "$OUT/rich-underline/capture" "" none
}

run_g4d() {
	echo "run-gate4: provisioning fonts (gate4-rich)"
	mkdir -p "$OUT/rich-import"
	if ! bash "$SCRIPT_DIR/lib/provision-fonts.sh" "$RICH_FIXTURE_DIR" >"$OUT/rich-import/fonts.log" 2>&1; then
		cat "$OUT/rich-import/fonts.log" >&2
		echo "run-gate4: font provisioning failed (gate4-rich), see $OUT/rich-import/fonts.log" >&2
		exit 1
	fi

	echo "run-gate4: import (gate4-rich)"
	LEG_ENV=()
	run_headless "$OUT/rich-import/fixture" none -- mise exec -- godot --headless --path "$RICH_FIXTURE_DIR" --import
	if [ "$(cat "$OUT/rich-import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate4: import of $RICH_FIXTURE_DIR failed, see $OUT/rich-import/fixture/stdout.log" >&2
		exit 1
	fi

	echo "run-gate4: rich-capture"
	capture_rich

	echo "run-gate4: rich-underline capture (headless, fixture's own default quit)"
	capture_rich_underline

	echo "run-gate4: bringing up private gamescope for g4d rendered legs"
	gs_start 640 360 "$OUT/gamescope-g4d"

	echo "run-gate4: rich-reference (oracle on)"
	REFERENCE_ORACLE=1
	run_rich_reference "$OUT/rich-reference"
	echo "run-gate4: rich-reference-repeat (oracle on)"
	REFERENCE_ORACLE=1
	run_rich_reference "$OUT/rich-reference-repeat"
	echo "run-gate4: rich-reference-armed (extension armed, stream on, oracle off)"
	REFERENCE_ARMED=1
	run_rich_reference "$OUT/rich-reference-armed"
	echo "run-gate4: rich-underline reference (no oracle)"
	run_rich_reference "$OUT/rich-underline/reference" underline

	echo "run-gate4: rich-receiver (full sink)"
	run_rendered_receiver "$OUT/rich-capture" "$OUT/rich-receiver"
	echo "run-gate4: rich-receiver-patch"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	run_rendered_receiver "$OUT/rich-capture" "$OUT/rich-receiver-patch"
	echo "run-gate4: rich-underline receiver"
	run_rendered_receiver "$OUT/rich-underline/capture" "$OUT/rich-underline/receiver"

	gs_teardown "$OUT/gamescope-g4d"
	GS_RUN_DIR=""
}

# --- g4f: fixtures/gate4-i18n, every leg under $OUT/i18n/ ---

I18N_DIR="$EXPERIMENT_DIR/fixtures/gate4-i18n"
# The i18n fixture's early shots (one frame after each step that uploads: its expected.json
# early_shot_steps) and the step that first shows Devanagari (sabotage-i18n-omit-atlas).
I18N_EARLY_STEPS=(1 2 3 4 5)
I18N_OMIT_STEP=5

# i18n_early_csv <recording>: CSV of the seqs published at S+N*k+1 for the i18n early steps.
i18n_early_csv() {
	local rec="$1" out="" sep="" seq k
	for k in "${I18N_EARLY_STEPS[@]}"; do
		seq="$(seq_at_frame "$rec" "$(($(step_frame4 "$k") + 1))" || true)"
		if [ -n "$seq" ]; then
			out="$out$sep$seq"
			sep=","
		fi
	done
	echo "$out"
}

capture_i18n() {
	CAPTURE_FIXTURE_DIR="$I18N_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_ENV_LOG="$OUT/i18n/capture/env.json" ${RECORD_ENV[@]+"${RECORD_ENV[@]}"})
	run_capture "$OUT/i18n/capture" "$CAPTURE_QUIT_FRAME" capture
}

run_g4f() {
	local I="$OUT/i18n"
	mkdir -p "$I/import"
	echo "run-gate4: g4f: provisioning fonts for fixtures/gate4-i18n (Open Sans and the three engine fallbacks)"
	if ! bash "$SCRIPT_DIR/lib/provision-fonts.sh" "$I18N_DIR" >"$I/import/fonts.log" 2>&1; then
		cat "$I/import/fonts.log" >&2
		echo "run-gate4: font provisioning failed, see $I/import/fonts.log" >&2
		exit 1
	fi
	# import: the release template cannot load a loose project (or resolve the receiver's
	# class_name scripts) until the editor generated its .godot/; a fresh worktree has none.
	echo "run-gate4: g4f: import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$I/import/fixture" none -- mise exec -- godot --headless --path "$I18N_DIR" --import
	if [ "$(cat "$I/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate4: import of $I18N_DIR failed, see $I/import/fixture/stdout.log" >&2
		exit 1
	fi
	LEG_ENV=()
	run_headless "$I/import/receiver" none -- "$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --import
	if [ "$(cat "$I/import/receiver/exit-code.txt")" != "0" ]; then
		echo "run-gate4: import of $RECEIVER_DIR failed, see $I/import/receiver/stdout.log" >&2
		exit 1
	fi

	# capture-i18n: as g4a's capture (400 frames, both sinks, store, strace + maps, env.json).
	echo "run-gate4: capture-i18n"
	capture_i18n

	echo "run-gate4: sabotage-i18n-omit-atlas (capture, omit-op texture_2d_update @$(step_frame4 "$I18N_OMIT_STEP"))"
	CAPTURE_FIXTURE_DIR="$I18N_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size GRC_SABOTAGE=omit-op GRC_SABOTAGE_OP=texture_2d_update
		GRC_SABOTAGE_FRAME="$(step_frame4 "$I18N_OMIT_STEP")")
	run_capture "$I/sabotage-omit-atlas/capture" "" none

	echo "run-gate4: g4f: receiver-headless-trace"
	if prepare_recording "$I/capture/$RECORDING_NAME" "$I/receiver-headless-trace"; then
		RECEIVER_STORE_DIR="$I/capture/store"
		run_receiver_headless "$I/receiver-headless-trace" openat
	fi

	echo "run-gate4: bringing up private gamescope for g4f rendered legs"
	gs_start 640 360 "$OUT/gamescope-g4f"

	echo "run-gate4: reference-i18n (oracle on)"
	REFERENCE_FIXTURE_DIR="$I18N_DIR"
	REFERENCE_ORACLE=1
	run_reference "$I/reference"
	echo "run-gate4: reference-i18n-repeat (oracle on)"
	REFERENCE_FIXTURE_DIR="$I18N_DIR"
	REFERENCE_ORACLE=1
	run_reference "$I/reference-repeat"
	echo "run-gate4: reference-i18n-armed (extension armed, stream on, oracle off)"
	REFERENCE_FIXTURE_DIR="$I18N_DIR"
	REFERENCE_ARMED=1
	run_reference "$I/reference-armed"

	echo "run-gate4: receiver-i18n (full sink)"
	RECEIVER_EXTRA_SHOTS="$(i18n_early_csv "$I/capture/$RECORDING_NAME")"
	run_rendered_receiver "$I/capture" "$I/receiver"
	echo "run-gate4: receiver-i18n-patch"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	RECEIVER_EXTRA_SHOTS="$(i18n_early_csv "$I/capture/$RECORDING_NAME")"
	run_rendered_receiver "$I/capture" "$I/receiver-patch"
	echo "run-gate4: sabotage-i18n-omit-atlas (receiver)"
	run_rendered_receiver "$I/sabotage-omit-atlas/capture" "$I/sabotage-omit-atlas/receiver"

	gs_teardown "$OUT/gamescope-g4f"
	GS_RUN_DIR=""
}

# --- g4e: fixtures/gate4-msdf, every leg under $OUT/msdf/ ---

MSDF_DIR="$EXPERIMENT_DIR/fixtures/gate4-msdf"
# The MSDF fixture's upload steps (early shots at S+N*k+1, its expected.json early_shot_steps) and
# the new-glyph step perturb-glyph starts at (leg table). The gray twin
# perturbs fixtures/gate4 from its step 1.
MSDF_EARLY_STEPS=(1 7)
MSDF_PERTURB_STEP=1
GRAY_PERTURB_STEP=1

msdf_early_csv() {
	local rec="$1" out="" sep="" seq k
	for k in "${MSDF_EARLY_STEPS[@]}"; do
		seq="$(seq_at_frame "$rec" "$(($(step_frame4 "$k") + 1))" || true)"
		if [ -n "$seq" ]; then
			out="$out$sep$seq"
			sep=","
		fi
	done
	echo "$out"
}

capture_msdf() {
	CAPTURE_FIXTURE_DIR="$MSDF_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size RS_FIXTURE_ENV_LOG="$OUT/msdf/capture/env.json" ${RECORD_ENV[@]+"${RECORD_ENV[@]}"})
	run_capture "$OUT/msdf/capture" "$CAPTURE_QUIT_FRAME" capture
}

run_g4e() {
	local M="$OUT/msdf"
	mkdir -p "$M/import"
	echo "run-gate4: g4e: provisioning fonts for fixtures/gate4-msdf"
	if ! bash "$SCRIPT_DIR/lib/provision-fonts.sh" "$MSDF_DIR" >"$M/import/fonts.log" 2>&1; then
		cat "$M/import/fonts.log" >&2
		echo "run-gate4: font provisioning failed, see $M/import/fonts.log" >&2
		exit 1
	fi
	echo "run-gate4: g4e: import (fixture, receiver)"
	LEG_ENV=()
	run_headless "$M/import/fixture" none -- mise exec -- godot --headless --path "$MSDF_DIR" --import
	if [ "$(cat "$M/import/fixture/exit-code.txt")" != "0" ]; then
		echo "run-gate4: import of $MSDF_DIR failed, see $M/import/fixture/stdout.log" >&2
		exit 1
	fi
	LEG_ENV=()
	run_headless "$M/import/receiver" none -- "$RECEIVER_EDITOR" --headless --path "$RECEIVER_DIR" --import
	if [ "$(cat "$M/import/receiver/exit-code.txt")" != "0" ]; then
		echo "run-gate4: import of $RECEIVER_DIR failed, see $M/import/receiver/stdout.log" >&2
		exit 1
	fi

	# capture-msdf: as g4a's capture (400 frames, both sinks, store, strace + maps, env.json).
	echo "run-gate4: capture-msdf"
	capture_msdf

	echo "run-gate4: sabotage-msdf-perturb-glyph (capture, perturb-glyph @$(step_frame4 "$MSDF_PERTURB_STEP"))"
	CAPTURE_FIXTURE_DIR="$MSDF_DIR"
	CAPTURE_EXTRA_ENV=(GRC_ROOT_SIZE=enforce-min-size GRC_SABOTAGE=perturb-glyph
		GRC_SABOTAGE_FRAME="$(step_frame4 "$MSDF_PERTURB_STEP")")
	run_capture "$M/sabotage-perturb-glyph/capture" "" none

	echo "run-gate4: sabotage-gray-perturb-glyph (capture of fixtures/gate4, perturb-glyph @$(step_frame4 "$GRAY_PERTURB_STEP"))"
	g4_capture "$M/sabotage-gray-perturb-glyph/capture" GRC_SABOTAGE=perturb-glyph GRC_SABOTAGE_FRAME="$(step_frame4 "$GRAY_PERTURB_STEP")"

	echo "run-gate4: g4e: receiver-msdf-headless-trace"
	if prepare_recording "$M/capture/$RECORDING_NAME" "$M/receiver-headless-trace"; then
		RECEIVER_STORE_DIR="$M/capture/store"
		run_receiver_headless "$M/receiver-headless-trace" openat
	fi

	echo "run-gate4: bringing up private gamescope for g4e rendered legs"
	gs_start 640 360 "$OUT/gamescope-g4e"

	echo "run-gate4: reference-msdf (oracle on)"
	REFERENCE_FIXTURE_DIR="$MSDF_DIR"
	REFERENCE_ORACLE=1
	run_reference "$M/reference"
	echo "run-gate4: reference-msdf-repeat (oracle on)"
	REFERENCE_FIXTURE_DIR="$MSDF_DIR"
	REFERENCE_ORACLE=1
	run_reference "$M/reference-repeat"
	echo "run-gate4: reference-msdf-armed (extension armed, stream on, oracle off)"
	REFERENCE_FIXTURE_DIR="$MSDF_DIR"
	REFERENCE_ARMED=1
	run_reference "$M/reference-armed"

	echo "run-gate4: receiver-msdf (full sink)"
	RECEIVER_EXTRA_SHOTS="$(msdf_early_csv "$M/capture/$RECORDING_NAME")"
	run_rendered_receiver "$M/capture" "$M/receiver"
	echo "run-gate4: receiver-msdf-patch"
	RECEIVER_SOURCE="$PATCH_RECORDING_NAME"
	RECEIVER_EXTRA_SHOTS="$(msdf_early_csv "$M/capture/$RECORDING_NAME")"
	run_rendered_receiver "$M/capture" "$M/receiver-patch"
	echo "run-gate4: sabotage-msdf-perturb-glyph (receiver)"
	run_rendered_receiver "$M/sabotage-perturb-glyph/capture" "$M/sabotage-perturb-glyph/receiver"
	echo "run-gate4: sabotage-msdf-receiver-drop (receiver, RS_RECEIVER_SABOTAGE=drop-msdf)"
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_SABOTAGE=drop-msdf)
	run_rendered_receiver "$M/capture" "$M/sabotage-receiver-drop/receiver"
	echo "run-gate4: sabotage-gray-perturb-glyph (receiver)"
	run_rendered_receiver "$M/sabotage-gray-perturb-glyph/capture" "$M/sabotage-gray-perturb-glyph/receiver"

	gs_teardown "$OUT/gamescope-g4e"
	GS_RUN_DIR=""
}

if [ "$RECORD_ONLY" = 1 ]; then
	# shellcheck source=lib/gate4-record.sh
	source "$SCRIPT_DIR/lib/gate4-record.sh"
	if [ -n "$RECORD_CHILD" ]; then
		record_child "$RECORD_CHILD"
	else
		record_parent
	fi
	exit
fi

for group in "${GROUPS_RUN[@]}"; do
	case "$group" in
	g4a) run_g4a ;;
	g4b) run_g4b ;;
	g4c) run_g4c ;;
	g4d) run_g4d ;;
	g4e) run_g4e ;;
	g4f) run_g4f ;;
	esac
done

# Checker: writes $OUT/result.json and exits non-zero unless gate_passed.
echo "run-gate4: running checker"
cd "$REPO_ROOT"
# The checker only reads files, but it is heavy: it holds the shared quiet lock (lib/legs.sh),
# then the run's lock summary is written.
legs_run_checker mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/check-gate4.ts" --out "$OUT"

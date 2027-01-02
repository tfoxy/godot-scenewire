#!/usr/bin/env bash
# Canvas inputs runner: records fixtures/canvas-inputs and judges the recordings and the hook log
# (check-canvas-inputs.ts). With --core, the production browser client then replays the mips and
# globals-rendered recordings (client-replay-check.ts --canvas-mips). No leg measures time.
#
#   capture, refuse-*, globals-unread
#                      headless
#   globals-headless, globals-rendered
#                      early-globals/, its own project, which loads the capture before any script
#                      changes a global; the rendered one in the session below
#   globals-listed     that project with the capture as a listed extension, headless
#   globals-late       canvas_inputs.tscn with GRC_GLOBALS=project, headless
#   c2d, c2d-noviewports, c2d-off
#                      canvas2d.tscn, rendered: a headless engine gives every canvas texture the
#                      null RID, so their maps and shading need a renderer. A private gamescope
#                      session (lib/gamescope.sh) and Mesa llvmpipe; the GPU draws nothing.
#   mips-<delivery>, mips-<delivery>-rendered
#                      mips.tscn under GRC_TEXTURE_DELIVERY passthrough, astc and basis-uastc,
#                      headless and in the session above (Godot's own picture of it)
#   mips-off           mips.tscn without GRC_CANVAS2D, headless
#
#   bash run-canvas-inputs.sh (--calibration record.json | --abi-table table.json) \
#     [--extension FILE] [--binary linux_release.x86_64] [--editor FILE] [--out DIR] [--core DIR]
#
# --extension defaults to the capture build's .gdextension and --binary to the pinned 4.5.1 release
# template. --out defaults to artifacts/render-stream/canvas-inputs/<binary's folder>/<UTC>/ and
# must not already hold files. The import and the capture use a private copy of the fixture under
# <out>/projects/, so runs of two engine versions can go side by side. --editor FILE imports with
# that editor binary instead of `mise exec -- godot`, for a --binary of another engine version; the
# captures then start a copy of --binary inside the fixture copy, without --path (official 4.7.2
# release templates refuse it), and remove the copy afterwards. --core is a client core built by
# packages/render-stream-client/scripts/build-web.sh; the replay draws in headless Chromium with
# SwiftShader (run client-replay-check.ts with --renderer gpu on the out directory for the GPU).
# Exits non-zero on any miss.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
FIXTURE_DIR="$EXPERIMENT_DIR/fixtures/canvas-inputs"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"

# shellcheck source=lib/gamescope.sh
source "$SCRIPT_DIR/lib/gamescope.sh"

EXTENSION="$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension"
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
CALIBRATION=""
ABI_TABLE=""
EDITOR_BIN=""
OUT=""
CORE=""

while [ "$#" -gt 0 ]; do
	case "$1" in
	--extension) EXTENSION="${2:-}" ;;
	--calibration) CALIBRATION="${2:-}" ;;
	--abi-table) ABI_TABLE="${2:-}" ;;
	--binary) BINARY="${2:-}" ;;
	--editor) EDITOR_BIN="${2:-}" ;;
	--out) OUT="${2:-}" ;;
	--core) CORE="${2:-}" ;;
	*)
		echo "run-canvas-inputs: unknown argument: $1" >&2
		exit 2
		;;
	esac
	shift 2 || { echo "run-canvas-inputs: the last argument needs a value" >&2; exit 2; }
done

if { [ -z "$CALIBRATION" ] && [ -z "$ABI_TABLE" ]; } || { [ -n "$CALIBRATION" ] && [ -n "$ABI_TABLE" ]; }; then
	echo "run-canvas-inputs: pass exactly one of --calibration or --abi-table" >&2
	exit 2
fi
for required in "$EXTENSION" "${CALIBRATION:-$ABI_TABLE}" "$BINARY" ${EDITOR_BIN:+"$EDITOR_BIN"}; do
	[ -f "$required" ] || { echo "run-canvas-inputs: not found: $required" >&2; exit 1; }
done
EXTENSION="$(realpath "$EXTENSION")"
BINARY="$(realpath "$BINARY")"
[ -z "$CALIBRATION" ] || CALIBRATION="$(realpath "$CALIBRATION")"
[ -z "$ABI_TABLE" ] || ABI_TABLE="$(realpath "$ABI_TABLE")"
if [ -n "$CORE" ]; then
	[ -f "$CORE/build.json" ] || { echo "run-canvas-inputs: not a client core: $CORE" >&2; exit 1; }
	CORE="$(realpath "$CORE")"
fi
[ -z "$EDITOR_BIN" ] || EDITOR_BIN="$(realpath "$EDITOR_BIN")"

if [ -z "$OUT" ]; then
	# shellcheck source=lib/evidence-out.sh
	source "$SCRIPT_DIR/lib/evidence-out.sh"
	evidence_default_out run-canvas-inputs "canvas-inputs/$(basename "$(dirname "$BINARY")")" || exit 2
fi
if [ -d "$OUT" ] && [ -n "$(ls -A "$OUT" 2>/dev/null)" ]; then
	echo "run-canvas-inputs: $OUT already holds files; pass a fresh --out" >&2
	exit 1
fi
mkdir -p "$OUT"
OUT="$(realpath "$OUT")"
echo "run-canvas-inputs: evidence directory: $OUT"

HAVE_STRACE=0
HEADLESS_TIMEOUT_S=60
RENDERED_TIMEOUT_S=90
RECORDING_NAME=recording.rs2
PATCH_RECORDING_NAME=recording-patch.rs2
CAPTURE_WITH_PATCH=1
CAPTURE_EXTRA_ARGS=()
CAPTURE_EXTRA_ENV=()
LEGS_LOG="run-canvas-inputs"
# shellcheck source=lib/legs.sh
source "$SCRIPT_DIR/lib/legs.sh"
# record_home and record_without_path, as run-gate4.sh --record-only uses them.
# shellcheck source=lib/gate4-record.sh
source "$SCRIPT_DIR/lib/gate4-record.sh"

cleanup() {
	if [ -n "${CURRENT_CHILD_PID:-}" ] && kill -0 "$CURRENT_CHILD_PID" 2>/dev/null; then
		echo "run-canvas-inputs: stopping owned process $CURRENT_CHILD_PID" >&2
		kill "$CURRENT_CHILD_PID" 2>/dev/null || true
	fi
}
trap cleanup EXIT

LEG_ENV=()
editor=(mise exec -- godot)
if [ -n "$EDITOR_BIN" ]; then
	editor=("$EDITOR_BIN")
	record_home import
	LEG_ENV=("${RECORD_ENV[@]}")
fi
IMPORT_ENV=(${LEG_ENV[@]+"${LEG_ENV[@]}"})

# make_project <name> <main scene> [folder]: a private, imported copy of the fixture, or of the
# project in its <folder>, that runs that scene. The scene is set in the copy because official 4.7.2
# release templates take no scene argument.
make_project() {
	local project="$OUT/projects/$1"
	mkdir -p "$project"
	# The copy starts without what an import wrote into the checkout.
	tar -C "$FIXTURE_DIR/${3:-}" --exclude=./.godot --exclude='*.import' --exclude='*.uid' \
		--exclude=./early-globals -cf - . | tar -C "$project" -xf -
	sed -i "s|^run/main_scene=.*|run/main_scene=\"res://$2\"|" "$project/project.godot"
	LEG_ENV=(${IMPORT_ENV[@]+"${IMPORT_ENV[@]}"})
	run_headless "$OUT/import-$1" none -- "${editor[@]}" --headless --path "$project" --import
	if [ "$(cat "$OUT/import-$1/exit-code.txt")" != "0" ]; then
		echo "run-canvas-inputs: import failed, see $OUT/import-$1/stdout.log" >&2
		exit 1
	fi
	[ -z "$EDITOR_BIN" ] || ln "$OUT/projects/canvas-inputs/${BINARY##*/}" "$project/" 2>/dev/null ||
		cp --reflink=auto "$BINARY" "$project/${BINARY##*/}"
}

make_project canvas-inputs canvas_inputs.tscn
make_project canvas2d canvas2d.tscn
make_project early-globals globals.tscn early-globals
make_project early-listed globals.tscn early-globals
make_project late-globals canvas_inputs.tscn
make_project mips mips.tscn
PROJECT="$OUT/projects/canvas-inputs"
CANVAS2D_PROJECT="$OUT/projects/canvas2d"
EARLY_PROJECT="$OUT/projects/early-globals"
MIPS_PROJECT="$OUT/projects/mips"
# Listed only after the import, so that the editor does not load the capture.
cp "$EXTENSION" "$OUT/projects/early-listed/capture.gdextension"
echo "res://capture.gdextension" >"$OUT/projects/early-listed/.godot/extension_list.cfg"
cat >>"$OUT/projects/late-globals/project.godot" <<'EOF'

[shader_globals]

rs_color={
"type": "color",
"value": Color(1, 0, 0, 1)
}
EOF
if [ -n "$EDITOR_BIN" ]; then
	record_without_path
	# As gs_launch_godot, without --path and from the copy inside the project.
	gs_launch_godot() {
		local display="$1" binary="$2" project_dir="$3" log_file="$4"
		shift 4
		gs_require_live
		gs_strip_env_args
		env -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" \
			XDG_SESSION_TYPE=x11 DISPLAY="$display" "${GS_GODOT_ENV[@]}" \
			"$project_dir/${binary##*/}" --rendering-driver opengl3 --display-driver x11 "$@" \
			>"$log_file" 2>&1 &
		GS_LAST_GODOT_PID=$!
	}
fi
record_home capture
# The fixtures load the extension themselves, mid-run: the capture arms late and adopts.
ARM_ENV=(GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_ROOT_SIZE=enforce-min-size "${RECORD_ENV[@]}")

# headless_leg <name> <env word...>: the canvas inputs scene.
headless_leg() {
	local dir="$OUT/$1"
	shift
	CAPTURE_EXTRA_ENV=("${ARM_ENV[@]}" "$@")
	CAPTURE_FIXTURE_DIR="$PROJECT"
	run_capture "$dir" "" none
}

# globals_leg <name> <project> <env word...>: a headless leg with GRC_GLOBALS=project and a
# resource store.
globals_leg() {
	local dir="$OUT/$1" project="$2"
	shift 2
	CAPTURE_EXTRA_ENV=("${ARM_ENV[@]}" GRC_CANVAS2D=1 GRC_GLOBALS=project "$@")
	CAPTURE_FIXTURE_DIR="$project"
	run_capture "$dir" "" ""
}

# canvas2d_leg <name> <env word...>: rendered, canvas2d.tscn or the RENDERED_PROJECT, armed after
# canvas2d.tscn's standby frame (GRC_ARM_DEFER_FRAMES counts from the load).
canvas2d_leg() {
	local dir="$OUT/$1"
	shift
	mkdir -p "$dir/evidence"
	LEG_ENV=(
		GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=arm
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_OUT="$dir/$RECORDING_NAME"
		GRC_STREAM_PATCH_OUT="$dir/$PATCH_RECORDING_NAME" GRC_STREAM_VERSION=24
		GRC_RESOURCE_STORE_DIR="$dir/store" GRC_VALIDATION_LOG=on GRC_ARM_DEFER_FRAMES=6
		LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe __GLX_VENDOR_LIBRARY_NAME=mesa
		"${ARM_ENV[@]}" "$@"
	)
	[ -z "$ABI_TABLE" ] || LEG_ENV+=(GRC_ABI_TABLE="$ABI_TABLE")
	run_rendered "$dir" "${RENDERED_PROJECT:-$CANVAS2D_PROJECT}"
}

# mips_leg <name> <env word...>: mips.tscn headless, with its resource store.
mips_leg() {
	local dir="$OUT/$1"
	shift
	CAPTURE_EXTRA_ENV=("${ARM_ENV[@]}" "$@")
	CAPTURE_FIXTURE_DIR="$MIPS_PROJECT"
	run_capture "$dir" "" ""
}

# The frame at which a recording's ASTC and Basis variants are attached: after mips.gd builds its
# textures and before it quits. The publish waits for the encodes, so no variant is left out.
MIPS_DELIVERIES=(passthrough astc basis-uastc)
MIPS_ENV=(GRC_TEXTURE_ENCODE_WAIT_FRAME=24)

headless_leg capture
headless_leg refuse-value GRC_CANVAS2D=4
headless_leg refuse-rigid3d GRC_CANVAS2D=1 GRC_RIGID3D=1
# GRC_GLOBALS is read only with the switch: another value refuses the load there alone.
headless_leg refuse-globals GRC_CANVAS2D=1 GRC_GLOBALS=off
headless_leg globals-unread GRC_GLOBALS=off
# Arming inside the autoload's _enter_tree finds no tree yet, so these arm two frames later.
globals_leg globals-headless "$EARLY_PROJECT" GRC_ARM_DEFER_FRAMES=2
globals_leg globals-listed "$OUT/projects/early-listed" GRC_ARM_DEFER_FRAMES=2 RS_FIXTURE_LISTED=1
globals_leg globals-late "$OUT/projects/late-globals"
for delivery in "${MIPS_DELIVERIES[@]}"; do
	mips_leg "mips-$delivery" GRC_CANVAS2D=1 GRC_TEXTURE_DELIVERY="$delivery" "${MIPS_ENV[@]}"
done
mips_leg mips-off GRC_TEXTURE_DELIVERY=passthrough

gs_start 640 360 "$OUT/display"
canvas2d_leg c2d GRC_CANVAS2D=1
canvas2d_leg c2d-noviewports GRC_CANVAS2D=1 GRC_VIEWPORTS=off
canvas2d_leg c2d-off
RENDERED_PROJECT="$EARLY_PROJECT" canvas2d_leg globals-rendered GRC_CANVAS2D=1 GRC_GLOBALS=project \
	GRC_ARM_DEFER_FRAMES=2 RS_FIXTURE_STEP_LOG="$OUT/globals-rendered/steps.jsonl"
for delivery in "${MIPS_DELIVERIES[@]}"; do
	RENDERED_PROJECT="$MIPS_PROJECT" canvas2d_leg "mips-$delivery-rendered" GRC_CANVAS2D=1 \
		GRC_TEXTURE_DELIVERY="$delivery" "${MIPS_ENV[@]}" \
		RS_FIXTURE_STEP_LOG="$OUT/mips-$delivery-rendered/steps.jsonl"
done
gs_teardown "$OUT/display"
[ -z "$EDITOR_BIN" ] || rm -f "$OUT"/projects/*/"${BINARY##*/}"

echo "run-canvas-inputs: checking the recording"
cd "$REPO_ROOT"
legs_run_checker mise exec -- pnpm exec tsx --conditions=development "$SCRIPT_DIR/check-canvas-inputs.ts" --out "$OUT"

if [ -n "$CORE" ]; then
	echo "run-canvas-inputs: replaying in the production client"
	quiet_run shared "$LEGS_LOG:replay" -- mise exec -- pnpm exec tsx --conditions=development \
		"$SCRIPT_DIR/client-replay-check.ts" --canvas-mips --source "$OUT" --core "$CORE"
fi

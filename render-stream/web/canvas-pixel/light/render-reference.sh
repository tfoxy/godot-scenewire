#!/usr/bin/env bash
# Render the hand-written light cases with Godot 4.7.2's mobile renderer on lavapipe.
# Run through scripts/heavy.sh; the output directory contains the reference pictures and log.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../.." && pwd)"
OUT="$(realpath -m "${1:?usage: render-reference.sh OUT}")"
mkdir -p "$OUT/project"
cp "$HERE/"{project.godot,reference.tscn,reference.gd} "$OUT/project/"
cd "$ROOT"
mise exec -- pnpm exec tsx --conditions=development "$HERE/dump.ts" "$OUT/cases.json"
GODOT="${GODOT_472:-$(mise where godot@4.7.2-stable)/bin/godot}"
source "$ROOT/render-stream/scripts/lib/gamescope.sh"
trap 'gs_teardown "$OUT/display"' EXIT
gs_start 640 360 "$OUT/display"
gs_require_live
gs_strip_env_args
env -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" XDG_SESSION_TYPE=x11 DISPLAY="$GS_DISPLAY" \
    VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json \
    timeout 180s "$GODOT" --path "$OUT/project" --display-driver x11 --rendering-method mobile \
    --rendering-driver vulkan --resolution 128x128 --max-fps 30 -- "$OUT" >"$OUT/godot.log" 2>&1

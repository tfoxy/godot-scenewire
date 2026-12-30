#!/usr/bin/env bash
# Render all cases in one private session, using the mobile RD shaders.
set -euo pipefail
scripts="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
fixtures="$1"
out="$2"
source "$scripts/lib/gamescope.sh"
binary="${GRC_TEMPLATE_472:-$HOME/.cache/godot-render-stream/templates/4.7.2-stable/linux_release.x86_64}"
[[ $("$binary" --version) = 4.7.2.stable.* ]]
[[ $GS_DISPLAY_MODE = gamescope ]]
cp "$binary" "$out/reference"
mise exec -- godot --headless --path "$fixtures" --script res://pack.gd -- "$out/reference.pck"
gs_start 256 256 "$out"
trap 'gs_teardown "$out"' EXIT
gs_require_live
gs_strip_env_args
# gs_launch_godot pins opengl3. This reference uses the RD mobile shader.
env -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" XDG_SESSION_TYPE=x11 DISPLAY="$GS_DISPLAY" \
	VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json \
	timeout 60 "$out/reference" --display-driver x11 --rendering-driver vulkan \
	--rendering-method mobile --max-fps 30 -- "$out" >"$out/godot.log" 2>&1
grep -i 'llvmpipe' "$out/godot.log"
if grep -E 'ERROR|SCRIPT ERROR' "$out/godot.log"; then exit 1; fi

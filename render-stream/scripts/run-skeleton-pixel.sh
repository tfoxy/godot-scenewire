#!/usr/bin/env bash
# Compare the /24 browser receiver with 256 x 256 Godot 4.7.2 mobile pictures.
# Regenerate: render-stream/scripts/run-skeleton-pixel.sh --renderer swiftshader --out artifacts/skeleton-pixel --references
# Check:      render-stream/scripts/run-skeleton-pixel.sh --renderer swiftshader --out artifacts/skeleton-pixel
set -euo pipefail
scripts="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$scripts/../.." && pwd)"
fixtures="$root/render-stream/web/canvas-pixel/skeleton"
renderer=gpu
out=
references=0
while (( $# )); do
	case "$1" in
		--renderer) renderer="$2"; shift 2 ;;
		--out) out="$2"; shift 2 ;;
		--references) references=1; shift ;;
		*) echo "unknown argument $1" >&2; exit 2 ;;
	esac
done
[[ -n $out && ( $renderer = swiftshader || $renderer = gpu ) ]] || exit 2
mkdir -p "$out"
out="$(realpath "$out")"
cd "$root"
if [[ -z ${SKELETON_PIXEL_LOCKED:-} ]]; then
	args=(--renderer "$renderer" --out "$out")
	if ((references)); then args+=(--references); fi
	export SKELETON_PIXEL_LOCKED=1
	exec bash "$scripts/lib/quiet.sh" shared --label skeleton-pixel --log "$out/quiet-lock.jsonl" -- \
		bash "$scripts/run-skeleton-pixel.sh" "${args[@]}"
fi
python3 -B "$scripts/skeleton-pixel/cases.py" "$out"
if ((references)); then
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
	for name in base item group vertex eight; do
		cp "$out/$name.png" "$fixtures/$name.png"
	done
	exit 0
fi
mise exec -- bash "$scripts/build-rs-core.sh" --wasm-only
mise exec -- pnpm exec tsx --conditions=development "$scripts/skeleton-pixel/browser.mjs" \
	"$out" "$renderer" "$root/artifacts/render-stream/rs-core/latest/gsw-rs"
python3 -B "$scripts/skeleton-pixel/compare.py" "$out" "$fixtures"

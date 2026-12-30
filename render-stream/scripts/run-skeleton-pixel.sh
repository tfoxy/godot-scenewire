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
	bash "$scripts/lib/pixel-replay/reference.sh" "$fixtures" "$out"
	for name in base item group vertex eight; do
		cp "$out/$name.png" "$fixtures/$name.png"
	done
	exit 0
fi
mise exec -- bash "$scripts/build-rs-core.sh" --wasm-only
mise exec -- pnpm exec tsx --conditions=development "$scripts/skeleton-pixel/browser.mjs" \
	"$out" "$renderer" "$root/artifacts/render-stream/rs-core/latest/gsw-rs"
python3 -B "$scripts/skeleton-pixel/compare.py" "$out" "$fixtures"

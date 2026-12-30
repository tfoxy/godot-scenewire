#!/usr/bin/env bash
# Replay the rendered directory from run-lights-2d.sh and the generated fixtures:
# run-lights-pixel.sh --recording DIR --renderer swiftshader --out artifacts/lights
# Regenerate just the mobile references: run-lights-pixel.sh --references --out artifacts/light-refs
set -euo pipefail
scripts="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$scripts/../.." && pwd)"
renderer=gpu
out=
recording=
references=0
while (( $# )); do
	case "$1" in
		--references) references=1; shift ;;
		--renderer) renderer="$2"; shift 2 ;;
		--out) out="$2"; shift 2 ;;
		--recording) recording="$2"; shift 2 ;;
		*) echo "unknown argument $1" >&2; exit 2 ;;
	esac
done
[[ -n $out && ( -n $recording || $references = 1 ) && ( $renderer = swiftshader || $renderer = gpu ) ]] || exit 2
mkdir -p "$out"
out="$(realpath "$out")"
if (( ! references )); then recording="$(realpath "$recording")"; fi
cd "$root"
if [[ -z ${LIGHTS_PIXEL_LOCKED:-} ]]; then
	args=(--references)
	if (( ! references )); then args=(--recording "$recording"); fi
	export LIGHTS_PIXEL_LOCKED=1
	exec bash "$scripts/lib/quiet.sh" shared --label lights-pixel --log "$out/quiet-lock.jsonl" -- \
		bash "$scripts/run-lights-pixel.sh" --renderer "$renderer" --out "$out" "${args[@]}"
fi
python3 -B "$scripts/lights-pixel/cases.py" "$out"
if (( references )); then
	exec bash "$scripts/lights-pixel/references.sh" "$out"
fi
python3 -B "$scripts/lights-pixel/recording.py" "$out" "$recording"
mise exec -- bash "$scripts/build-rs-core.sh" --wasm-only
mise exec -- pnpm exec tsx --conditions=development "$scripts/lights-pixel/browser.mjs" \
	"$out" "$renderer" "$root/artifacts/render-stream/rs-core/latest/gsw-rs" "$recording"
python3 -B "$scripts/lights-pixel/check.py" "$out" "$recording"
mise exec -- pnpm exec tsx --conditions=development "$scripts/lights-pixel/fixtures.mjs" \
	"$out" "$renderer" "$root/artifacts/render-stream/rs-core/latest/gsw-rs"
python3 -B "$scripts/lights-pixel/compare_cases.py" "$out" "$root/render-stream/web/canvas-pixel/lights"

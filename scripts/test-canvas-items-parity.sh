#!/usr/bin/env bash
# Build the canvas-items test wasm and compare the Rust and TypeScript executors.
# Own wasm and target dirs: run-canvas-pixel.sh builds the same crate into artifacts/canvas-items-pixel,
# and two builds into one output race.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OUT="${GSW_CANVAS_ITEMS_PARITY_OUT:-$ROOT/artifacts/canvas-items-parity}"
mkdir -p "$OUT"
rc=0
bash "$ROOT/experiments/render-stream/scripts/lib/quiet.sh" shared --label test:canvas-items-parity --log "$OUT/quiet-lock.jsonl" -- \
	bash -euo pipefail -c '
		cd "$1"
		export GSW_CANVAS_ITEMS_PIXEL=1
		export GSW_CANVAS_ITEMS_OUT="$1/artifacts/canvas-items-parity/wasm"
		export GSW_CANVAS_ITEMS_TARGET="$1/artifacts/canvas-items-parity/target"
		export GSW_CANVAS_ITEMS_WASM="$GSW_CANVAS_ITEMS_OUT"
		mise exec -- bash packages/canvas/rust-prototype/scripts/build-canvas-items-test.sh
		mise exec -- pnpm exec vitest run --no-file-parallelism \
			packages/test-harness/test/canvasItemsRustPixel.test.ts
	' _ "$ROOT" || rc=$?
bash "$ROOT/experiments/render-stream/scripts/lib/quiet.sh" summary "$OUT/quiet-lock.jsonl" \
	--out "$OUT/quiet-lock-summary.json" >/dev/null
exit "$rc"

#!/usr/bin/env bash
# Build the `canvas-items-test` module (no wgpu renderer, no `RustRenderer`): the canvas-items
# executor plus `CanvasItemsTestHarness`, for packages/test-harness/test/canvasItemsRustPixel.test.ts.
# It is also the proof that `--no-default-features --features canvas-items` builds for wasm32.
# Output (ignored): artifacts/canvas-items-pixel/wasm/canvas_items.js and canvas_items_bg.wasm.
# GSW_CANVAS_ITEMS_WORLD3D=1 adds the `world3d` feature and its harness exports.
set -euo pipefail
[ -n "${RIG_EXEC_HELD:-}${GSW_HEAVY_REENTRY:-}" ] || GSW_HEAVY_REENTRY=1 exec "$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)/scripts/heavy.sh" canvas-rust-prototype-build-canvas-items-test -- bash "$0" "$@"
unset GSW_HEAVY_REENTRY
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
CRATE="$ROOT/packages/canvas-rs/rust-prototype"
OUT="${GSW_CANVAS_ITEMS_OUT:-$ROOT/artifacts/canvas-items-pixel/wasm}"
TARGET="${GSW_CANVAS_ITEMS_TARGET:-$ROOT/artifacts/canvas-items-pixel/target}"
mkdir -p "$OUT"
FEATURES=canvas-items-test
[ "${GSW_CANVAS_ITEMS_WORLD3D:-}" != 1 ] || FEATURES+=,world3d
cargo build --manifest-path "$CRATE/Cargo.toml" --locked --offline --target wasm32-unknown-unknown \
  --no-default-features --features "$FEATURES" --release --target-dir "$TARGET"
"${GSW_WASM_BINDGEN_CLI:-wasm-bindgen}" --target web --out-name canvas_items --out-dir "$OUT" \
  "$TARGET/wasm32-unknown-unknown/release/scenewire_canvas.wasm"

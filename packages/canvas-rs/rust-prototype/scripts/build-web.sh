#!/usr/bin/env bash
set -euo pipefail
[ -n "${RIG_EXEC_HELD:-}${GSW_HEAVY_REENTRY:-}" ] || GSW_HEAVY_REENTRY=1 exec "$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)/scripts/heavy.sh" canvas-rust-prototype-build-web -- bash "$0" "$@"
unset GSW_HEAVY_REENTRY
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
CRATE="$ROOT/packages/canvas-rs/rust-prototype"
OUT="${GSW_RUST_PROTOTYPE_OUT:-$ROOT/.sts2/rust-prototype-web}"
TARGET="${GSW_RUST_PROTOTYPE_TARGET:-$ROOT/.sts2/rust-prototype-target}"
FEATURES="${GSW_RUST_PROTOTYPE_FEATURES:-webgl,gl-backend}"
OUT_NAME="${GSW_RUST_PROTOTYPE_OUT_NAME:-rust_prototype}"
mkdir -p "$OUT"
cargo build --manifest-path "$CRATE/Cargo.toml" --locked --target wasm32-unknown-unknown --features "$FEATURES" --release --target-dir "$TARGET"
"${GSW_WASM_BINDGEN_CLI:-wasm-bindgen}" --target web --out-name "$OUT_NAME" --out-dir "$OUT" "$TARGET/wasm32-unknown-unknown/release/scenewire_canvas.wasm"
# -g keeps the function names, which the CPU profiles need.
"$ROOT/scripts/wasm-opt.sh" "$OUT/${OUT_NAME}_bg.wasm" -Os -g

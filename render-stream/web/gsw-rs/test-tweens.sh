#!/usr/bin/env bash
# Run the browser adapter's regressions in Node's WASM runtime: the crate is wasm-only (its executor is
# cfg(target_arch = "wasm32")), so `cargo test` has no host target. Two runs, both with no test names:
# the named run (test-tweens.mjs) calls the exported regressions one by one so a failure names its test;
# libtest's own entry point then runs every #[test], exported or not, for completeness. The fake-canvas
# export (src/test_item_respecification.cjs) runs after them.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
if [ -z "${RS_TWEEN_TEST_LOCKED:-}" ]; then
  RS_TWEEN_TEST_LOCKED=1 exec bash "$ROOT/render-stream/scripts/lib/quiet.sh" shared \
    --label tween-wasm-tests -- bash "${BASH_SOURCE[0]}" "$@"
fi
FEATURES=()
if [ "${1:-}" = --world3d ]; then
  export GSW_WORLD3D=1
  FEATURES=(--features world3d)
  shift
fi
OUT="${1:?usage: test-tweens.sh [--world3d] /absolute/ignored-output [test-name ...]}"
shift
mkdir -p "$OUT"
OUT="$(realpath "$OUT")"
cd "$HERE"
cargo test --offline --release --target wasm32-unknown-unknown --lib --no-run "${FEATURES[@]}" \
  --message-format=json > "$OUT/build.jsonl"
TEST_WASM="$(python3 - "$OUT/build.jsonl" <<'PY'
import json, sys
for line in open(sys.argv[1]):
    row = json.loads(line)
    if row.get('reason') == 'compiler-artifact' and (row.get('executable') or '').endswith('.wasm'):
        print(row['executable'])
PY
)"
[ -f "$TEST_WASM" ] || { echo "missing WASM test artifact" >&2; exit 1; }
wasm-bindgen --target nodejs --out-name tween_tests --out-dir "$OUT" "$TEST_WASM"
node "$HERE/test-tweens.mjs" "$OUT" "$@"
[ "$#" -eq 0 ] || exit 0
# libtest's entry point runs every #[test]. It has no stdout in WASM; a failed test traps and node exits 1.
# The glue is CommonJS and the repo root is "type": "module", hence the .cjs copy.
cp "$OUT/tween_tests.js" "$OUT/tween_tests_libtest.cjs"
node "$OUT/tween_tests_libtest.cjs"
echo "PASS libtest entry point (all #[test]s)"
node "$HERE/src/test_item_respecification.cjs" "$OUT/tween_tests.cjs"

#!/usr/bin/env bash
# rig run leg adapter; rig owns device snapshots and Chrome force-stop after this returns.
# Tracing is opt-in; gate7-bench starts it before replay and stops when the page reports done.
# The generator's --repeats counts full cycles through each leg's arms_json array.
# Generate a lane:
# mise exec -- node --conditions=development --import tsx experiments/render-stream/scripts/rig-legs-gate7.ts \
#   --input <inputs.json> --rs-build <build-dir> --window <from-to> --repeats <N> \
#   --load-arm '<candidate>={"extra_query":"backing=<scale>"}' > <legs.jsonl>
# rig run --legs <legs.jsonl> --out <results-dir> --device <phone> --owner <owner> \
#   --ext shared:gsw-quiet --leg-cmd experiments/render-stream/scripts/rig-leg-gate7.sh
set -euo pipefail
SCRIPT_DIR="$(dirname "$(realpath "${BASH_SOURCE[0]}")")"
ROOT="$(realpath "$SCRIPT_DIR/../../..")"
cd "$ROOT"
exec mise exec -- node --conditions=development --import tsx "$SCRIPT_DIR/lib/rig-gate7-leg.ts"

#!/usr/bin/env bash
# rig run leg adapter; rig owns device snapshots and Chrome force-stop after this returns.
# Tracing is opt-in until gate7-bench stops its trace when the page reports done.
# After that change, a default --trace-seconds 1800 is safe as an upper bound.
# Example lane: rig legs abba --base control --arm candidate --pairs 2 --block-size 4 \
#   --template '{"input":"/path/inputs.json","from":10,"to":20,"rs_build":"/path/build"}' > legs.jsonl
# rig run --legs legs.jsonl --out results --device phone --owner gsw --ext exclusive:gsw-quiet \
#   --leg-cmd /absolute/path/to/rig-leg-gate7.sh
set -euo pipefail
SCRIPT_DIR="$(dirname "$(realpath "${BASH_SOURCE[0]}")")"
ROOT="$(realpath "$SCRIPT_DIR/../../..")"
cd "$ROOT"
exec mise exec -- node --conditions=development --import tsx "$SCRIPT_DIR/lib/rig-gate7-leg.ts"

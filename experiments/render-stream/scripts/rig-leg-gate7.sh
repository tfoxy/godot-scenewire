#!/usr/bin/env bash
# rig run leg adapter; rig owns device snapshots and Chrome force-stop after this returns.
# Tracing is opt-in; gate7-bench traces before replay through page done, with proto + gzip by default.
# Proto avoids the on-device JSON export cost; pinned host traceconv converts it for frame budgets.
# Run python3 experiments/render-stream/scripts/fetch-traceconv.py once before tracing.
# Use --trace-compression none (leg args trace_compression: "none") for an uncompressed trace.
# Leg arg warm_frames: N opts into a short GL warm pass (requires extra_query ff=1),
# avoiding a first-use GPU flush on measured repeat 0. Omit it to keep the existing replay.
# Use --trace-format json (leg args trace_format: "json") to opt into Chrome's JSON export.
# Use --trace-categories a,b,c (leg args trace_categories: ["a", "b", "c"]) to select categories.
# The generator's --repeats counts full cycles through each leg's arms_json array.
# Generate a lane:
# mise exec -- node --conditions=development --import tsx experiments/render-stream/scripts/rig-legs-gate7.ts \
#   --input <inputs.json> --rs-build <build-dir> --window <from-to> --repeats <N> \
#   --load-arm '<candidate>={"extra_query":"backing=<scale>"}' > <legs.jsonl>
# rig run --legs <legs.jsonl> --out <results-dir> --device <phone> --owner <owner> \
#   --ext shared:gsw-quiet --temp-guard-c 4 --block-timeout <bound> \
#   --leg-cmd experiments/render-stream/scripts/rig-leg-gate7.sh
# Block shape for phone throughput (each page load measures many windows):
# - Windows mode with --ff: the trace starts before the replay, and the fast-forward prefix memo
#   makes repeats 2..N of a window cheap. Add --trace-seconds and --shot-seqs as the lane needs.
# - --repeats 6 when CPU-side numbers (rAF, decode, apply) matter, since a longer continuous load
#   warms the phone and drifts them; up to 9 when only GPU-side numbers matter.
# - Runtime arms (policy, ablate) share one leg through --arms-json. Load-time arms (sabotage,
#   backing) are separate legs, ordered ABBA with --load-arm.
# - 3-4 legs per block (--block-size), so the block cool-down is paid once; keep a block near
#   30 minutes and let rig yield between blocks.
set -euo pipefail
SCRIPT_DIR="$(dirname "$(realpath "${BASH_SOURCE[0]}")")"
ROOT="$(realpath "$SCRIPT_DIR/../../..")"
cd "$ROOT"
exec mise exec -- node --conditions=development --import tsx "$SCRIPT_DIR/lib/rig-gate7-leg.ts"

#!/usr/bin/env bash
# Pure self-test of lib/wire-budget.py: its record reader, category split,
# churn counters, message-size estimates, delta and quantization arithmetic on a
# protocol 24 fixture, and BIN-D's zero-run and metadata round trips. The zstd rows
# run under Python 3.14 and report a skip under older Python versions.
set -uo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PY=(python3)
if mise exec -- python3 -c 'import compression.zstd' >/dev/null 2>&1; then
	PY=(mise exec -- python3)
fi
"${PY[@]}" -I "$SCRIPT_DIR/lib/wire-budget.py" self-test

#!/usr/bin/env bash
# Judge whether the capture's RenderingServer slot table holds for an x86-64 Linux engine,
# by reading the engine file. One line per wanted call names the evidence that proves its
# slot; the direct-call census runs on the same disassembly. Nothing is enabled.
#
# The full calibration record holds addresses of the engine it was read from, so it goes to
# an ignored folder. An insertion file under calibration/forks/ is picked by build ID.
#
# Usage: render-stream/scripts/verify-fork-calibration.sh ENGINE [options]
#   --insertions FILE  judge the official 4.7.2 table with these insertions
#   --no-insertions    judge the official 4.7.2 table as it is
#   --table FILE       judge this ABI table instead
#   --out DIR          record folder (default: artifacts/fork-calibration/<engine digest>)
#   --keep-listing     keep the disassembly in DIR for the next run on the same engine
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

for tool in python3 objdump; do
  command -v "${tool}" >/dev/null || {
    echo "verify-fork-calibration: FAILED: missing tool: ${tool}" >&2
    exit 1
  }
done
case "${1:-}" in
  -h | --help)
    sed -n '2,/^set -euo/{/^set -euo/d;s/^# \{0,1\}//;p}' "${BASH_SOURCE[0]}"
    exit 0
    ;;
esac
# -I would drop the tool directory, which the verifier imports its readers from.
exec python3 -E -s "${HERE}/../capture/tools/verify_fork.py" "$@"

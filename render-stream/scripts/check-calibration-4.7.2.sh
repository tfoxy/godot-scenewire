#!/usr/bin/env bash
# Regenerate the committed Godot 4.7.2 calibration files and compare them byte for byte:
# the RenderingServer ABI table and the official Linux template record. calibrate.py runs
# the direct-call census while it derives the record, and fails if a required slot is
# devirtualized. Then check the CanvasTexture storage patterns of engine_profile.h against
# the template's own code. The three derivations read none of each other's output and
# run side by side; each one that fails says so.
#
# Nothing is skipped: a missing input or tool is a failure.
#
# Usage: render-stream/scripts/check-calibration-4.7.2.sh [--template FILE] [--header FILE]
#   --template  official 4.7.2 linux_release.x86_64 template (env GRC_TEMPLATE_472)
#   --header    4.7.2 servers/rendering/rendering_server.h (env GRC_HEADER_472)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT="$(cd "${HERE}/.." && pwd)"
REPO="$(cd "${EXPERIMENT}/.." && pwd)"
CALIBRATE="${EXPERIMENT}/capture/tools/calibrate.py"
TABLE="${EXPERIMENT}/calibration/abi/godot-4.7.2-rendering-server.json"
RECORD="${EXPERIMENT}/calibration/godot-4.7.2-stable-linux-release.json"

fail() {
  echo "check-calibration-4.7.2: FAILED: $*" >&2
  exit 1
}

TEMPLATE="${GRC_TEMPLATE_472:-${HOME}/.cache/godot-render-stream/templates/4.7.2-stable/linux_release.x86_64}"
HEADER="${GRC_HEADER_472:-}"
while (($#)); do
  case "$1" in
    --template)
      (($# >= 2)) || fail "--template needs a file"
      TEMPLATE="$2"
      shift 2
      ;;
    --header)
      (($# >= 2)) || fail "--header needs a file"
      HEADER="$2"
      shift 2
      ;;
    -h | --help)
      sed -n '2,/^set -euo/{/^set -euo/d;s/^# \{0,1\}//;p}' "${BASH_SOURCE[0]}"
      exit 0
      ;;
    *) fail "unknown argument: $1" ;;
  esac
done

if [[ -z "${HEADER}" ]]; then
  # Sibling checkouts live beside the main checkout, which is not this directory
  # when the script runs from a worktree.
  MAIN_CHECKOUT="$(dirname "$(git -C "${REPO}" rev-parse --path-format=absolute --git-common-dir)")"
  HEADER="$(dirname "${MAIN_CHECKOUT}")/godot-4.7.2-stable/servers/rendering/rendering_server.h"
fi

for tool in python3 objdump; do
  command -v "${tool}" >/dev/null || fail "missing tool: ${tool}"
done
[[ -f "${TEMPLATE}" ]] || fail "missing template: ${TEMPLATE}"
[[ -f "${HEADER}" ]] || fail "missing header: ${HEADER}"
[[ -f "${TABLE}" ]] || fail "missing committed table: ${TABLE}"
[[ -f "${RECORD}" ]] || fail "missing committed record: ${RECORD}"

SCRATCH="$(mktemp -d)"
trap 'rm -rf "${SCRATCH}"' EXIT

check_table() {
  python3 -I "${CALIBRATE}" --emit-abi-table --header "${HEADER}" --out "${SCRATCH}/table.json" ||
    fail "could not generate the ABI table"
  cmp "${TABLE}" "${SCRATCH}/table.json" || {
    diff -u "${TABLE}" "${SCRATCH}/table.json" | head -40 >&2 || true
    fail "ABI table differs: ${TABLE}"
  }
  echo "ABI table is identical: ${TABLE}"
}

check_record() {
  python3 -I "${CALIBRATE}" --binary "${TEMPLATE}" --header "${HEADER}" --out "${SCRATCH}/record.json" ||
    fail "could not derive the record, or the direct-call census refused it"
  cmp "${RECORD}" "${SCRATCH}/record.json" || {
    diff -u "${RECORD}" "${SCRATCH}/record.json" | head -40 >&2 || true
    fail "record differs: ${RECORD}"
  }
  echo "record is identical: ${RECORD}"
}

check_canvas() {
  # -I would drop the tool directory, which the tool imports calibrate from.
  python3 -E -s "${EXPERIMENT}/capture/tools/calibrate_canvas_textures.py" \
    --binary "${TEMPLATE}" --base "${RECORD}" --out "${SCRATCH}/canvas.json" >/dev/null ||
    fail "the template's CanvasTexture storage is not the recorded shape"
  python3 -E -s - "${EXPERIMENT}/capture" "${TEMPLATE}" "${SCRATCH}/canvas.storage-evidence.json" <<'PY' ||
import json, re, sys
from pathlib import Path

capture, template, evidence_path = sys.argv[1:]
sys.path.insert(0, capture + "/tools")
from calibrate import Elf

header = Path(capture, "src/engine_profile.h").read_text()
block = re.search(r"kGodot472CanvasTextureCode\{(.*?)\n\};", header, re.S)[1]
image = Elf(template)
evidence = json.loads(Path(evidence_path).read_text())


def at(address, length):
    offset = image.vaddr_to_offset(int(address, 16))
    return image.data[offset:offset + length]


prologue = re.search(r"\.create_prologue = \{(.*?)\}", block, re.S)[1]
expected = {"create": (evidence["create"], bytes(int(b, 16) for b in prologue.split(",")))}
for backend, prefix in (("rd", "rd"), ("gles3", "gl")):
    for name, key in (("channel", "setter"), ("filter", "filter"), ("repeat", "repeat")):
        literals = re.search(rf'\.{prefix}_{name} =\s*((?:"[0-9a-f]+"\s*)+),', block)[1]
        pattern = bytes.fromhex("".join(re.findall('"([0-9a-f]+)"', literals)))
        expected[f"{prefix}_{name}"] = (evidence["backends"][backend][key], pattern)
wrong = [name for name, (address, pattern) in expected.items() if at(address, len(pattern)) != pattern]
if wrong or len(expected) != 7:
    sys.exit("profile patterns differ from the template: " + ", ".join(wrong))
print(f"canvas texture patterns are identical: {len(expected)} of 7")
PY
    fail "engine_profile.h does not match the template"
}

jobs=(check_table check_record check_canvas)
pids=()
for job in "${jobs[@]}"; do
  "${job}" >"${SCRATCH}/${job}.out" 2>"${SCRATCH}/${job}.err" &
  pids+=($!)
done
failed=0
for i in "${!jobs[@]}"; do
  wait "${pids[i]}" || failed=1
  cat "${SCRATCH}/${jobs[i]}.out"
  cat "${SCRATCH}/${jobs[i]}.err" >&2
done
((failed == 0)) || exit 1
echo "check-calibration-4.7.2: passed (ABI table, record, direct-call census, canvas patterns)"

#!/usr/bin/env bash
# Use the same 256 x 256 project, packer and template as the mesh replay.
set -euo pipefail
scripts="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
fixtures="$scripts/../web/canvas-pixel"
out="$1"
mkdir -p "$out/project"
cp "$fixtures/skeleton/"{pack.gd,project.godot,reference.tscn} "$fixtures/lights/reference.gd" "$out/project/"
bash "$scripts/lib/pixel-replay/reference.sh" "$out/project" "$out"
python3 - "$out" "$fixtures/lights" <<'PY'
import json
from pathlib import Path
import shutil
import sys

src, dest = map(Path, sys.argv[1:])
for case in json.loads((src / "cases.json").read_text()):
    for suffix in (["", "-first"] if case["name"] in ("covered", "groups") else [""]):
        name = case["name"] + suffix + ".png"
        shutil.copyfile(src / name, dest / name)
PY

#!/usr/bin/env bash
# Run the gsw-input Godot selftests (packages/input/godot/tests/*_selftest.gd) headless.
#
#   mise exec -- pnpm test:input-godot          (or: scripts/test-godot.sh [name_selftest ...])
#
# A fresh checkout has no packages/input/godot/.godot/ (gitignored), and without its global class
# cache every `class_name` reference degrades to Variant, so one editor import pass runs first.
# A selftest passes only when Godot exits 0, prints its "<tag> ok" line and logs no script error:
# a parse error can leave a --script run exiting 0 with nothing tested.
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
project="$root/packages/input/godot"
godot="${GODOT:-godot}"
command -v "$godot" >/dev/null || { echo "error: $godot not on PATH (run through mise exec --)" >&2; exit 2; }

log="$(mktemp)"
display_dir=
cleanup() {
  [[ -z $display_dir ]] || { gs_teardown "$display_dir"; rm -rf "$display_dir"; }
  rm -f "$log"
}
trap cleanup EXIT

import_args=(--import)
if [[ $("$godot" --version) == 4.1.* ]]; then
  import_args=(--editor --quit)
fi
if ! timeout 300 "$godot" --headless --path "$project" "${import_args[@]}" >"$log" 2>&1 || grep -q 'SCRIPT ERROR' "$log"; then
  cat "$log"
  echo "error: the editor import failed" >&2
  exit 1
fi
cache="$project/.godot/global_script_class_cache.cfg"
for file in "$project"/addons/gsw_input/*.gd; do
  class=$(awk '/^class_name / {print $2; exit}' "$file")
  if [[ -z $class ]] || ! grep -Fq "\"class\": &\"$class\"" "$cache"; then
    echo "error: $cache does not list the class from $file" >&2
    exit 1
  fi
done

if (($#)); then
  tests=("$@")
else
  tests=()
  for file in "$project"/tests/*_selftest.gd; do tests+=("$(basename "$file" .gd)"); done
fi

# Godot 4.1's headless display discards every input event (servers/display_server_headless.h:82),
# so there the tests run in a private compositor session.
run=("$godot" --headless)
if [[ ${import_args[0]} == --editor ]]; then
  source "$(dirname "${BASH_SOURCE[0]}")/../render-stream/scripts/lib/gamescope.sh"
  display_dir="$(mktemp -d)"
  gs_start 1152 648 "$display_dir"
  run=(env -u WAYLAND_DISPLAY XDG_SESSION_TYPE=x11 DISPLAY="$GS_DISPLAY" "$godot"
    --display-driver x11 --rendering-driver opengl3 --audio-driver Dummy)
fi

failed=0
for name in "${tests[@]}"; do
  status=0
  timeout 300 "${run[@]}" --path "$project" --script "res://tests/$name.gd" >"$log" 2>&1 || status=$?
  if ((status == 0)) && ! grep -qE 'SCRIPT ERROR|Parse Error' "$log" && grep -qE '^\[[a-z-]+-selftest\] ok( |$)' "$log"; then
    grep -E '^\[[a-z-]+-selftest\] ok( |$)' "$log" | tail -1
  else
    grep -vE '^Godot Engine v|^$' "$log" | tail -60
    echo "FAIL: $name (exit $status)"
    failed=1
  fi
done
exit "$failed"

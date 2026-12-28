#!/usr/bin/env bash
# Godot-free test of the sizes the executor passes for antialiased shapes.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="$HERE/../ext/build"
mkdir -p "$OUT"
"${CXX:-g++}" -std=c++20 -Wall -Wextra -Werror "$HERE/../ext/host_shapes_test.cpp" -o "$OUT/host-shapes-test"
"$OUT/host-shapes-test"

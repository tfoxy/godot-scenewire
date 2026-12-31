#!/usr/bin/env bash
# Regenerate and compare the official Godot 4.1.1 Linux x86-64 ABI table and record.
# Use --fetch to install missing inputs and print their paths and hashes.
set -euo pipefail

cache="${HOME}/.cache/godot-render-stream"
release=https://github.com/godotengine/godot/releases/download/4.1.1-stable
header=servers/rendering_server.h
template=linux_release.x86_64
fetch=false
case "$*" in
  --fetch) fetch=true ;;
  "") ;;
  *) echo "Usage: $0 [--fetch]" >&2; exit 1 ;;
esac

fail() {
  echo "check-calibration-4.1.1: FAILED: $*" >&2
  exit 1
}

verify() {
  printf '%s  %s\n' "$1" "$2" | sha256sum -c --quiet - || fail "SHA-256 mismatch: $2"
}

ensure_input() (
  local group=$1 file=$2 digest=$3 archive=$4 published=$5
  local dest="$cache/$group/4.1.1-stable"
  if [[ ! -f "$dest/$file" ]]; then
    "$fetch" || fail "missing $dest/$file (run with --fetch)"
    [[ ! -e "$dest" ]] || fail "incomplete cache directory: $dest"
    mkdir -p "$cache/$group"
    (( $(df -B1 --output=avail "$cache" | tail -1) >= 5000000000 )) || fail "need 5 GB free"
    local stage
    stage=$(mktemp -d "$cache/$group/.411.XXXXXXXX")
    trap 'rm -rf "$stage"' EXIT
    curl -fsSL --retry 3 -o "$stage/$archive" "$release/$archive"
    printf '%s  %s\n' "$published" "$stage/$archive" | sha512sum -c --quiet - ||
      fail "SHA-512 mismatch: $archive"
    mkdir "$stage/install"
    case "$group" in
      sources) tar -xJf "$stage/$archive" --strip-components=1 -C "$stage/install" ;;
      editors) unzip -p "$stage/$archive" "${archive%.zip}" >"$stage/install/$file" ;;
      templates) unzip -p "$stage/$archive" "*/$file" >"$stage/install/$file" ;;
    esac
    rm "$stage/$archive"
    verify "$digest" "$stage/install/$file"
    if [[ "$group" != sources ]]; then chmod +x "$stage/install/$file"; fi
    mv -T "$stage/install" "$dest"
  else
    verify "$digest" "$dest/$file"
  fi
  printf '%s  %s\n' "$digest" "$dest/$file"
)

ensure_input sources "$header" \
  c736ff8b9167e54c3e2a38e15fa663f14bee2cc38d1229b8b3b5deff8682663b \
  godot-4.1.1-stable.tar.xz \
  9fc4bdff2ef3f5ad173514709591941f1dff32dd7cc54224a85691b34b6a5f1d01addc9b4f8d996bc6f774cee5c722181122a39b498b23e48e8d70629ff8ff0b
ensure_input editors godot \
  801bb59a9cfacc54200bfb7eef34feac734e01db2eb157d339a4111ad92b9e4b \
  Godot_v4.1.1-stable_linux.x86_64.zip \
  2c66d76227d9e3d76744db57cb9837a1a5472352f0725c3f1c78403342e78cb934a15ba3f448e9f43f2d83f4ed4f21e8901940900d5d39c6f84d9951a6ba6934
ensure_input templates "$template" \
  9ee46f3566b8216d13a3c53f28c080cfbbbfb5de8c6371f800b42a9995ae3c42 \
  Godot_v4.1.1-stable_export_templates.tpz \
  7173e685d6220a7884a868986f493832a6ec772a744d2fce9e6a28e4ba954298992c388ecf24e77aa6907e84972b934311ab7f7130f51c696a8b1a6862ac83b8

if "$fetch"; then exit 0; fi

root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
calibrate="$root/capture/tools/calibrate.py"
table="$root/calibration/abi/godot-4.1.1-rendering-server.json"
record="$root/calibration/godot-4.1.1-stable-linux-release.json"
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
python3 -I "$calibrate" --emit-abi-table --absent-set 4.1.1 \
  --header "$cache/sources/4.1.1-stable/$header" --out "$scratch/table.json"
cmp "$table" "$scratch/table.json" || fail "ABI table differs: $table"
echo "ABI table is identical: $table"
# The record derivation includes the direct-call census.
python3 -I "$calibrate" --abi-table "$scratch/table.json" \
  --binary "$cache/templates/4.1.1-stable/$template" --out "$scratch/record.json"
cmp "$record" "$scratch/record.json" || fail "record differs: $record"
echo "record is identical: $record"

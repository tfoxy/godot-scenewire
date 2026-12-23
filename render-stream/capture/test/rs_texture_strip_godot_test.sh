#!/usr/bin/env bash
# Decodes strips of block rows with the engine's own decoders and compares them with whole decodes,
# and makes payloads again from their recipes.
set -euo pipefail
binary="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
probe="$1"
if [[ ! -x "$binary" ]]; then
	echo 'SKIP: the strip check requires the cached 4.5.1 release template'
	exit 77
fi
work="$(mktemp -d "$(dirname "$probe")/rs-texture-strip.XXXXXX")"
trap 'rm -rf -- "$work"' EXIT
cp "$probe" "$work/probe.so"
printf 'config_version=5\n' > "$work/project.godot"
printf '[configuration]\nentry_symbol = "strip_probe_init"\ncompatibility_minimum = "4.5"\n[libraries]\nlinux.release.x86_64 = "res://probe.so"\n' > "$work/probe.gdextension"
cat > "$work/main.gd" <<'GD'
extends SceneTree
func _initialize() -> void:
	quit(0 if GDExtensionManager.load_extension("res://probe.gdextension") == GDExtensionManager.LOAD_STATUS_OK else 1)
GD
env -u DISPLAY -u WAYLAND_DISPLAY timeout 60 "$binary" --headless --path "$work" --script res://main.gd > "$work/log" 2>&1 || { cat "$work/log"; exit 1; }
cat "$work/log"
grep -qx 'verified 13 block formats: ok' "$work/log"

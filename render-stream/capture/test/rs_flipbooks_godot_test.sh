#!/usr/bin/env bash
# Exercise the flip-book capture API with the same Godot release binary used by capture calibration.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
binary="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
extension="$1"
if [[ ! -x "$binary" ]]; then
	echo 'SKIP: flip-books require the cached 4.5.1 release template'
	exit 77
fi

work="$(mktemp -d "$(dirname "$extension")/rs-flipbooks-godot.XXXXXX")"
trap 'rm -rf -- "$work"' EXIT
mkdir "$work/evidence"
printf 'config_version=5\n' > "$work/project.godot"
env -u DISPLAY -u WAYLAND_DISPLAY -u GRC_LIVE_TRACK_CAPS \
	GRC_MODE=arm GRC_EXTENSION="$extension" GRC_CALIBRATION="$here/../../calibration/godot-4.5.1-stable-linux-release.json" \
	GRC_EVIDENCE_DIR="$work/evidence" GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_TRACKS=audio \
	GRC_AUDIO=sample GRC_AUDIO_ABI_TABLE="$here/../../calibration/abi/godot-4.5.1-audio-driver.json" \
	GRC_STREAM_VERSION=24 GRC_HOOK_LOG=off \
	timeout 30 "$binary" --headless --path "$work" --script "$here/rs_flipbooks_godot_test.gd" > "$work/godot.log" 2>&1 || {
		cat "$work/godot.log"
		exit 1
	}
cat "$work/godot.log"
if grep -qE 'SCRIPT ERROR|Parse Error' "$work/godot.log"; then
	exit 1
fi
grep -qx 'verified Godot AtlasTexture flip-book begin, cancel and page release' "$work/godot.log"
grep -qx 'verified audio track using the root credential on arm 2' "$work/godot.log"

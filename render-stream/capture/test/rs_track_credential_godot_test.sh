#!/usr/bin/env bash
# Seat track credentials with no evidence folder, on the cached calibrated Godot release template:
# two API arms with an audio track grant and token auth serve each arm's credential from memory
# (the audio cue ABI's `credential` entry) and write no file.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
binary="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
extension="$1"
probe="$2"
library="$(dirname "$extension")/librender_stream_capture.so"
if [[ ! -x "$binary" ]]; then
	echo 'SKIP: the track credential test requires the cached 4.5.1 release template'
	exit 77
fi

work="$(mktemp -d "$(dirname "$extension")/rs-track-credential.XXXXXX")"
trap 'rm -rf -- "$work"' EXIT
mkdir -p "$work/project/.godot" "$work/xdg/data" "$work/xdg/config" "$work/xdg/cache" "$work/run"
printf 'config_version=5\n' > "$work/project/project.godot"
printf 'list=[]\n' > "$work/project/.godot/global_script_class_cache.cfg"
clean_env=(env -u DISPLAY -u WAYLAND_DISPLAY -u GRC_EVIDENCE_DIR)
while IFS= read -r name; do
	if [[ "$name" == GRC_* || "$name" == RSTEST_* ]]; then clean_env+=(-u "$name"); fi
done < <(compgen -e)

list_files() {
	# Everything but the project's own import cache and Godot's own user data.
	(cd "$work" && find . -type f ! -path './project/.godot/*' ! -path './xdg/*/godot/*' ! -name 'godot*.log' | sort)
}
before="$(list_files)"
status=0
(cd "$work/run" && "${clean_env[@]}" \
	XDG_DATA_HOME="$work/xdg/data" XDG_CONFIG_HOME="$work/xdg/config" XDG_CACHE_HOME="$work/xdg/cache" \
	LD_PRELOAD="$probe" RSTEST_CAPTURE_LIBRARY="$library" \
	GRC_MODE=standby GRC_EXTENSION="$extension" GRC_HOOK_LOG=off \
	GRC_CALIBRATION="$here/../../calibration/godot-4.5.1-stable-linux-release.json" \
	GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_TRACKS=audio GRC_LIVE_AUTH=token \
	timeout 60 "$binary" --headless --path "$work/project" --script "$here/rs_track_credential_godot_test.gd" \
	> "$work/godot.log" 2>&1) || status=$?
if [[ "$status" != 0 ]] || grep -qE 'SCRIPT ERROR|Parse Error' "$work/godot.log" ||
		! grep -q '^credential-check: arms=2 failures=\[\]$' "$work/godot.log"; then
	cat "$work/godot.log"
	echo "FAIL: track credential check (exit $status)"
	exit 1
fi

# A born arm whose listener cannot bind (the port is held here) comes up ended with no credential.
coproc HOLDER { python3 -I -c 'import socket, sys
s = socket.socket(); s.bind(("127.0.0.1", 0)); s.listen()
print(s.getsockname()[1], flush=True); sys.stdin.read()'; }
read -r held_port <&"${HOLDER[0]}"
status=0
(cd "$work/run" && "${clean_env[@]}" \
	XDG_DATA_HOME="$work/xdg/data" XDG_CONFIG_HOME="$work/xdg/config" XDG_CACHE_HOME="$work/xdg/cache" \
	LD_PRELOAD="$probe" RSTEST_CAPTURE_LIBRARY="$library" RSTEST_LEG=ended \
	GRC_MODE=arm GRC_EXTENSION="$extension" GRC_HOOK_LOG=off \
	GRC_CALIBRATION="$here/../../calibration/godot-4.5.1-stable-linux-release.json" \
	GRC_LIVE_LISTEN="127.0.0.1:$held_port" GRC_LIVE_TRACKS=audio GRC_LIVE_AUTH=token \
	timeout 60 "$binary" --headless --path "$work/project" --script "$here/rs_track_credential_godot_test.gd" \
	> "$work/godot-ended.log" 2>&1) || status=$?
exec {HOLDER[1]}>&-
wait "$HOLDER_PID" || true
if [[ "$status" != 0 ]] || grep -qE 'SCRIPT ERROR|Parse Error' "$work/godot-ended.log" ||
		! grep -q '^credential-ended: failures=\[\]$' "$work/godot-ended.log"; then
	cat "$work/godot-ended.log"
	echo "FAIL: ended-arm credential check (exit $status)"
	exit 1
fi
# hmac capabilities have no in-memory consumer: without a folder the arm is refused.
status=0
(cd "$work/run" && "${clean_env[@]}" \
	XDG_DATA_HOME="$work/xdg/data" XDG_CONFIG_HOME="$work/xdg/config" XDG_CACHE_HOME="$work/xdg/cache" \
	RSTEST_LEG=hmac GRC_MODE=standby GRC_EXTENSION="$extension" GRC_HOOK_LOG=off \
	GRC_CALIBRATION="$here/../../calibration/godot-4.5.1-stable-linux-release.json" \
	GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_TRACKS=audio GRC_LIVE_AUTH=token GRC_LIVE_TRACK_CAPS=hmac \
	timeout 60 "$binary" --headless --path "$work/project" --script "$here/rs_track_credential_godot_test.gd" \
	> "$work/godot-hmac.log" 2>&1) || status=$?
if [[ "$status" != 0 ]] || ! grep -q '^credential-hmac: failures=\[\]$' "$work/godot-hmac.log" ||
		! grep -qF '[grc] live: refused (track-caps-need-evidence-dir' "$work/godot-hmac.log"; then
	cat "$work/godot-hmac.log"
	echo "FAIL: hmac-without-folder check (exit $status)"
	exit 1
fi
after="$(list_files)"
if [[ "$before" != "$after" ]]; then
	diff <(printf '%s\n' "$before") <(printf '%s\n' "$after") || true
	echo 'FAIL: an evidence-free arm created files'
	exit 1
fi
# Development builds log evidence (tokens, hashes) when no folder is set; no credential may be there.
python3 - "$work/godot.log" <<'PY_LOG'
import hashlib, re, sys
log = open(sys.argv[1], encoding="utf-8", errors="replace").read()
digests = set(re.findall(r"^credential-sha256: ([0-9a-f]{64})$", log, re.M))
assert len(digests) == 2, digests
leaked = [h for h in re.findall(r"[0-9a-f]{64}", log) if hashlib.sha256(h.encode()).hexdigest() in digests]
assert not leaked, "a track credential reached the log"
PY_LOG
echo 'track credential: 2 arms served their credential from memory, an ended arm serves none; no file created'

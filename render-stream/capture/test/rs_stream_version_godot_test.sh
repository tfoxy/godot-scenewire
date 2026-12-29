#!/usr/bin/env bash
# Check stream version and live admission settings at load with the calibrated release template.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
binary="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
extension="$1"
if [[ ! -x "$binary" ]]; then
	echo 'SKIP: the stream version test requires the cached 4.5.1 release template'
	exit 77
fi

work="$(mktemp -d "$(dirname "$extension")/rs-stream-version.XXXXXX")"
trap 'rm -rf -- "$work"' EXIT
printf 'config_version=5\n' > "$work/project.godot"
mkdir "$work/.godot"
printf 'list=[]\n' > "$work/.godot/global_script_class_cache.cfg"
clean_env=(env -u DISPLAY -u WAYLAND_DISPLAY)
while IFS= read -r name; do
	if [[ "$name" == GRC_* ]]; then clean_env+=(-u "$name"); fi
done < <(compgen -e)

run() {
	local leg="$1" mode="$2" version="$3"
	local dir="$work/$leg"
	local -a settings=()
	mkdir -p "$dir/evidence"
	if [[ "$version" != '<unset>' ]]; then settings+=(GRC_STREAM_VERSION="$version"); fi
	if [[ "$leg" == live-* ]]; then
		settings+=(GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_TRACKS=input "$4")
	elif [[ "$leg" != sinkless ]]; then
		settings+=(GRC_STREAM_OUT="$dir/recording.rs24" GRC_RESOURCE_STORE_DIR="$dir/store")
	fi
	"${clean_env[@]}" "${settings[@]}" \
		XDG_DATA_HOME="$work/user-data" \
		GRC_MODE="$mode" GRC_EXTENSION="$extension" GRC_HOOK_LOG=off \
		GRC_CALIBRATION="$here/../../calibration/godot-4.5.1-stable-linux-release.json" \
		GRC_EVIDENCE_DIR="$dir/evidence" \
		timeout 15 "$binary" --headless --path "$work" --script "$here/rs_stream_version_godot_test.gd" \
		> "$dir/godot.log" 2>&1 || { cat "$dir/godot.log"; return 1; }
	if grep -qE 'SCRIPT ERROR|Parse Error' "$dir/godot.log"; then
		cat "$dir/godot.log"
		return 1
	fi
}

run unset arm '<unset>'
run explicit arm 24
for mode in arm validate; do
	for version in 23 abc; do run "$mode-$version" "$mode" "$version"; done
done
run standby standby 23
run detached detached abc
run sinkless arm 23

limits=()
for key in GRC_LIVE_MAX_CONNECTIONS GRC_LIVE_MAX_TRACKS; do
	for value in 64 65 0 many; do
		limits+=("$key=$value")
		run "live-$key=$value" arm 24 "$key=$value"
	done
done

python3 - "$work" "${limits[@]}" <<'PY_CHECK'
import json
from pathlib import Path
import struct
import sys

work = Path(sys.argv[1])


def evidence(leg, name):
    return json.loads((leg / "evidence" / f"{name}.json").read_text())


def accepted(name, version):
    leg = work / name
    log = (leg / "godot.log").read_text()
    assert f"fixture: GRC_STREAM_VERSION={version}\n" in log, log
    data = (leg / "recording.rs24").read_bytes()
    assert data[:8] == b"GRSO\r\n\x1a\n", (name, data[:8])
    status = evidence(leg, "result")
    assert status["status"] == "armed" and status["vptr_written"] is True, status
    state = evidence(leg, "arm-state")
    assert state["state"] == "armed" and state["stream_version"] == 24, state
    _, meta_len = struct.unpack_from("<II", data, 8)
    session = json.loads(data[16:16 + meta_len])
    assert session["type"] == "session" and session["protocol"] == "render-stream/24", session
    hook_families = {"canvas_item_set_copy_to_backbuffer", "multimesh_create",
                     "particles_create", "texture_set_size_override"}
    assert hook_families.issubset(session["capture"]["hooks_planned"]), session
    session.pop("session_id")
    session["stream"].pop("stream_id")
    return session


assert accepted("unset", "<unset>") == accepted("explicit", "24"), "the /24 session records differ"
for name, version in [("arm-23", "23"), ("arm-abc", "abc"), ("validate-23", "23"),
                      ("validate-abc", "abc"), ("standby", "23"), ("detached", "abc"),
                      ("sinkless", "23")]:
    leg = work / name
    log = (leg / "godot.log").read_text()
    error = f"invalid GRC_STREAM_VERSION={version} (render-stream/24 is the only version; leave it unset or set 24)"
    assert log.count(error) == 1, (name, log)
    status = evidence(leg, "result")
    assert status["status"] == "refused" and status["reason"] == "stream-version-invalid", status
    assert status["vptr_written"] is False, status
    assert not evidence(leg, "calibration-check")["checks"], name
    assert not (leg / "recording.rs24").exists(), name
print("stream version: 2 armed and 7 refused as expected")

failures = []
for setting in sys.argv[2:]:
    key, value = setting.split("=")
    live = evidence(work / f"live-{setting}", "live")
    reason = live["reason"] or ""
    if value == "64":
        ok = live["status"] == "listening"
    else:
        ok = live["status"] == "refused" and key in reason and "1..64" in reason
    if not ok:
        failures.append(f"{setting}: {live['status']} {reason}")
if failures:
    raise SystemExit("\n".join(failures))
print("live limits: 2 listening and 6 refused as expected")
PY_CHECK

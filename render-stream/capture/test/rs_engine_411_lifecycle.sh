#!/usr/bin/env bash
# Run against the release template with a private display and one project per engine.
set -euo pipefail
if [[ ${1:-} != --batch ]]; then
	exec scripts/heavy.sh capture-411 --cpu 5 -- bash "$0" --batch "$@"
fi
shift
extension=$(realpath "${1:?expected absolute path to render_stream_capture_4_1.gdextension}")
here=$(dirname "$(realpath "$0")")
binary="$HOME/.cache/godot-render-stream/templates/4.1.1-stable/linux_release.x86_64"
[[ -x "$binary" && -f "$extension" ]] || { echo "Missing template or descriptor" >&2; exit 1; }
source render-stream/scripts/lib/gamescope.sh
[[ $GS_DISPLAY_MODE == gamescope ]] || exit 1
mkdir -p "$PWD/artifacts"
work=$(mktemp -d "$PWD/artifacts/capture-411.XXXXXXXX")
echo "logs in $work"
gs_strip_env_args
gs_start 640 360 "$work/display"
trap 'gs_teardown "$work/display"' EXIT

launch() {
	local name=$1 dir=$2 model=1 mode=standby
	local -a args=() display=(--rendering-driver opengl3 --display-driver x11 --resolution 640x360)
	local -a sink=(GRC_LIVE_LISTEN=127.0.0.1:0 GRC_LIVE_AUTH=token GRC_LIVE_TRACKS=input
		GRC_LIVE_TRACK_INPUT_INJECT=reference GRC_LIVE_MAX_CONNECTIONS=2 GRC_LIVE_CREDIT_WINDOW_MAX=1
		GRC_RIGID3D=1)
	case $name in
		record|physics|nested|one) sink=("GRC_STREAM_OUT=$dir/record.bin" "GRC_RESOURCE_STORE_DIR=$dir/store") ;;
		refuse) args=(--render-thread separate) ;;
		refuse-game) args=(--render-thread separate -- --render-thread safe) ;;
		refuse-setting) model=2 ;;
		safe) args=(--render-thread safe -- --render-thread separate) ;;
		override) model=2; args=(--render-thread separate --render-thread safe ++ --render-thread separate) ;;
	esac
	# With a separate render thread the official template crashes in a window before any extension loads.
	if [[ $name == refuse* ]]; then display=(--headless); fi
	if [[ $name == one ]]; then mode=arm sink+=(GRC_DISARM_AFTER_FRAMES=1); fi
	mkdir -p "$dir/.godot"
	printf 'list=[]\n' > "$dir/.godot/global_script_class_cache.cfg"
	if [[ $name == early ]]; then
		cp "$extension" "$dir/capture.gdextension"
		echo res://capture.gdextension > "$dir/.godot/extension_list.cfg"
	fi
	cat > "$dir/project.godot" <<PROJECT
config_version=5
[display]
window/size/viewport_width=640
window/size/viewport_height=360
[rendering]
driver/threads/thread_model=$model
PROJECT
	if [[ $name == detach ]]; then
		cp "$here/rs_detach_in_draw_godot_test.gd" "$dir/main.gd"
	else
		cp "$here/rs_engine_411_lifecycle.gd" "$dir/main.gd"
	fi
	env -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" XDG_SESSION_TYPE=x11 DISPLAY="$GS_DISPLAY" \
		XDG_CONFIG_HOME="$dir/config" XDG_DATA_HOME="$dir/data" XDG_CACHE_HOME="$dir/cache" \
		GRC_EXTENSION="$extension" GRC_CALIBRATION="$PWD/render-stream/calibration/godot-4.1.1-stable-linux-release.json" \
		GRC_MODE=$mode GRC_ADOPT=arm GRC_HOOK_LOG=on GRC_EVIDENCE_DIR="$dir/evidence" \
		GRC_STREAM_VERSION=24 GRC_ROOT_SIZE=presentation:640x360 LIFECYCLE_CASE="$name" "${sink[@]}" \
		timeout -k 5 30 "$binary" --path "$dir" "${display[@]}" \
		--audio-driver Dummy --script res://main.gd "${args[@]}" >"$dir/host.log" 2>&1
	python3 - "$name" "$dir" <<'PY'
import errno
import json
from pathlib import Path
import re
import socket
import struct
import sys

name, path = sys.argv[1:]
directory = Path(path)
log = (directory / "host.log").read_text()
def require(condition, message):
    if not condition:
        raise SystemExit(f"{path}: {message}")

if name == "early":
    require("ERROR:" not in log and "verified early refusal" in log, "expected refusal")
    sys.exit(0)
require("ERROR:" not in log and "shutdown: root-finalized" in log, "unclean shutdown")
if name == "detach":
    require("verified detach in draw" in log, "expected busy during a draw")
    sys.exit(0)
if name.startswith("refuse"):
    require("verified render-thread-separate" in log and "stream: open" not in log, "expected refusal")
    sys.exit(0)
require(log.count("stream: open full=") == 1, "expected one open stream")
verdict = {"exit": "verified armed exit", "late": "verified armed exit", "one": "verified one frame"}
require(verdict.get(name, "verified disarm published=") in log,
        "missing lifecycle verdict")
require(re.search(r"(?:standby restore from shutdown|disarmed from shutdown .*was_shadow=true) restored=true", log),
        "engine table was not restored")
result = json.loads((directory / "evidence/result.json").read_text())
stats = result["stream"]["gate8"]["adopt_stats"]["material_adoption"]
require(stats["nodes_added"] == (0 if name == "one" else 1), f"expected one node_added, got {stats['nodes_added']}")
require("late disarmed delivered" not in log, "late listener heard disarmed")
if name == "late":
    require(log.count("queue late disarmed") == 1 and log.count("shutdown: suppressed_late_signals=1\n") == 1,
            "late delivery was not suppressed exactly once")
if name in ("record", "physics", "nested", "one"):
    data = (directory / "record.bin").read_bytes()
    require(data[:8] == b"GRSO\r\n\x1a\n", "recording magic")
    offset = 8
    kinds = []
    change = struct.pack("<3f", 0.1234, 0.2345, 0.3456)
    changed = 0
    while offset < len(data):
        length, size = struct.unpack_from("<II", data, offset)
        kinds.append(json.loads(data[offset+8:offset+8+size])["type"])
        changed += change in data[offset:offset+4+length]
        offset += 4 + length
    require(offset == len(data) and kinds[0] == "session" and kinds[-1] == "end", f"unexpected records {kinds}")
    if name in ("record", "one"):
        require(len(kinds) == (3 if name == "one" else 2), f"unexpected records {kinds}")
        require(changed == 0, "a drawn state beyond the limit was recorded")
    else:
        require(changed == 1, f"expected the drawn change in one record, got {changed} of {kinds}")
else:
    require("live: built-in input injection mode=reference" in log, "missing reference injector")
    match = re.search(r"^listening 127\.0\.0\.1:(\d+)$", log, re.M)
    require(match, "missing listener")
    with socket.socket() as sock:
        sock.settimeout(2)
        require(sock.connect_ex(("127.0.0.1", int(match[1]))) == errno.ECONNREFUSED, "port still open")
PY
}

run_cases() {
	local name=$1 total=$2 start i pid rc
	local -a children
	for ((start=1; start<=total; start+=3)); do
		children=()
		for ((i=start; i<=total && i<start+3; i++)); do
			launch "$name" "$work/$name-$i" &
			children+=("$!")
		done
		rc=0
		for pid in "${children[@]}"; do
			wait "$pid" || rc=1
		done
		if (( rc )); then
			for ((i=start; i<=total && i<start+3; i++)); do
				tail -n 30 "$work/$name-$i/host.log" >&2
			done
			return 1
		fi
	done
	echo "$name $total/$total"
}

repeats=${RS_411_REPEATS:-20}
[[ $repeats =~ ^[1-9][0-9]*$ ]] || exit 2
run_cases draw "$repeats"
run_cases idle "$repeats"
for scenario in record one physics nested force exit late refuse refuse-game refuse-setting early detach safe override; do
	run_cases "$scenario" 1
done

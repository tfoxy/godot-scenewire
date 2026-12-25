#!/usr/bin/env bash
# Real root scene, public capture API and a loopback /24 peer in one release template.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
binary="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
extension="$1"
if [[ ! -x "$binary" ]]; then
	echo 'SKIP: rigid3d requires the cached 4.5.1 release template'
	exit 77
fi

work="$(mktemp -d "$(dirname "$extension")/rs-rigid3d-godot.XXXXXX")"
trap 'rm -rf -- "$work"' EXIT
mkdir "$work/.godot"
printf 'list=[]\n' > "$work/.godot/global_script_class_cache.cfg"
cat > "$work/project.godot" <<'EOF'
config_version=5
[display]
window/size/viewport_width=640
window/size/viewport_height=360
[rendering]
environment/defaults/default_clear_color=Color(0, 0, 0, 1)
EOF
cp "$here/../../fixtures/rigid3d-adapter/adapter.gd" "$work/"
cp "$here/../../rs-core/test/rigid3d/hello.txt" "$work/"
cp "$here/rs_rigid3d_godot_test.gd" "$work/"

clean_env=(env -u DISPLAY -u WAYLAND_DISPLAY)
while IFS= read -r name; do
	if [[ "$name" == GRC_* ]]; then clean_env+=(-u "$name"); fi
done < <(compgen -e)

run() {
	local dir="$work/$1"
	shift
	mkdir -p "$dir/evidence"
	"${clean_env[@]}" GRC_MODE=standby GRC_EXTENSION="$extension" GRC_HOOK_LOG=off \
		GRC_CALIBRATION="$here/../../calibration/godot-4.5.1-stable-linux-release.json" \
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_LIVE_LISTEN=127.0.0.1:0 GRC_STREAM_VERSION=24 \
		GRC_ADOPT=arm GRC_ROOT_SIZE=presentation:640x360 "$@" \
		timeout 30 "$binary" --headless --path "$work" --script "$work/rs_rigid3d_godot_test.gd" \
		> "$dir/godot.log" 2>&1 || {
			cat "$dir/godot.log"
			exit 1
		}
	cat "$dir/godot.log"
	if grep -qE 'SCRIPT ERROR|Parse Error' "$dir/godot.log"; then exit 1; fi
}

run invalid-mode GRC_RIGID3D=2
grep -Fxq 'verified invalid mode stays refused' "$work/invalid-mode/godot.log"
run invalid-delay GRC_RIGID3D=1 GRC_RIGID3D_DELAY_FRAMES=invalid
grep -Fxq 'verified invalid delay stays refused' "$work/invalid-delay/godot.log"

run disabled
grep -Fxq 'verified valid reattachment' "$work/disabled/godot.log"
grep -Fxq 'verified disabled API' "$work/disabled/godot.log"

run ordinary GRC_RIGID3D=1
for state in \
	'missing camera' 'invalid geometry' 'front culling' h_offset visible 'other world' \
	cull_mask shading_mode transparency albedo_texture no_depth_test grow emission_enabled \
	visibility_range_end environment attributes compositor 'other camera' \
	'mesh base' custom_aabb 'surface LOD' shadow_mesh 'stale bounds' \
	'surface override' 'surface override after base reset' \
	disable_3d debug_draw transparent_bg use_xr size content_scale_factor \
	'canvas_items scaling' 'viewport scaling' \
	'world environment' fallback_environment camera_attributes visibility_parent 'inherited visibility' \
	'camera notifications' 'mesh notifications' physics_interpolation 'camera interpolation' 'mesh interpolation' \
	'parent interpolation' SoftBody3D XRCamera3D 'queued camera' 'queued mesh' 'queued parent'; do
	grep -Fxq "verified refusal $state" "$work/ordinary/godot.log"
done
for property in \
	'valid reattachment' \
	'adapter refusals' \
	'first full world and HUD joined to sample' \
	'camera-only patch' \
	'missing camera refusal and fresh recovery' \
	'invalid geometry refusal and fresh recovery' \
	'front culling refusal and fresh recovery' \
	'mesh base refusal and fresh recovery' \
	'fallback_environment refusal and fresh recovery' \
	'inherited visibility refusal and fresh recovery' \
	'camera notifications refusal and fresh recovery' \
	'SoftBody3D refusal and fresh recovery' \
	'XRCamera3D refusal and fresh recovery' \
	'adapter teardown' \
	'disarm cleared registration'; do
	grep -Fxq "verified $property" "$work/ordinary/godot.log"
done

run delayed GRC_RIGID3D=1 GRC_RIGID3D_DELAY_FRAMES=6 GRC_LIVE_TAP_DIR="$work/delayed/tap"
grep -Fxq 'verified delayed pose and HUD' "$work/delayed/godot.log"
# Read the sender's actual callback frame after disarm flushes its log.
python3 - "$work/delayed" <<'PY'
import json
from pathlib import Path
import re
import sys

leg = Path(sys.argv[1])
match = re.search(r"^delay seq=(\d+) first=(\d+) waiting=(\d+)$",
                  (leg / "godot.log").read_text(), re.M)
if not match:
    raise SystemExit("missing delayed sample evidence")
seq, first, waiting = map(int, match.groups())
log, = (leg / "tap").glob("live-*.jsonl")
rows = (json.loads(line) for line in log.read_text().splitlines())
matches = [row["sent"] for row in rows if (row.get("sent") or {}).get("seq") == seq]
if len(matches) != 1:
    raise SystemExit(f"expected one sent entry for {seq=}, got {matches}")
sent = matches[0]
if not sent["sample_frame"] == first < waiting <= sent["delivery_frame"]:
    raise SystemExit(f"expected a newer sample before delivery: {first=} {waiting=} {sent=}")
print(f"verified delivery after sample: {first=} {waiting=} delivery={sent['delivery_frame']}")
PY

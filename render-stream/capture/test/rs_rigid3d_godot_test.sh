#!/usr/bin/env bash
# Real root scene, public capture API and a loopback /24 peer in one release template.
# Usage: rs_rigid3d_godot_test.sh <extension descriptor> [4.5.1|4.1.1]
# Headless Godot 4.1.1 drops the LODs of a mesh and makes no materials, so the refusals of a mesh
# with LODs and the case order-unrealized are left out there. The refusals of a compositor and of
# physics interpolation are left out because that engine has neither in 3D. The cases
# loader-reload-* are left out because it answers a replacing load of a cached file from the cache
# and loads nothing. The `settings` cases, except `settings-v3-arm-option`, run on 4.5.1 alone: the
# capture judges those, not the engine.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
extension="$1"
engine="${2:-4.5.1}"
if [[ "$engine" != 4.5.1 && "$engine" != 4.1.1 ]]; then
	echo "unknown engine $engine" >&2
	exit 2
fi
binary="$HOME/.cache/godot-render-stream/templates/$engine-stable/linux_release.x86_64"
if [[ ! -x "$binary" ]]; then
	echo "SKIP: rigid3d requires the cached $engine release template"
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
cp "$here/../../fixtures/rigid3d-adapter/"adapter_v{2,4}.gd "$here/../../fixtures/rigid3d-table/table.gd" "$work/"
cp "$here/../../rs-core/test/rigid3d/hello.txt" "$work/"
cp "$here/../../rs-core/test/rigid3d/v3/hello.txt" "$work/hello_v3.txt"
cp "$here/../../rs-core/test/rigid3d/v3/plate.grg1" "$work/"
cp "$here/../../rs-core/test/rigid3d/v3/texture.grt1" "$work/"
cp "$here/../../rs-core/test/rigid3d/v4/hello.txt" "$work/hello_v4.txt"
cp "$here/rs_rigid3d_godot_test.gd" "$here/rs_rigid3d_table_test.gd" "$work/"
cp "$here/rs_rigid3d_adapter_v2_test.gd" "$work/"
cp "$here/rs_rigid3d_fixture_order_test.gd" "$work/"
cp "$here/rs_rigid3d_adapter_lifetime_test.gd" "$work/"
cp "$here/rs_detach_in_draw_godot_test.gd" "$work/"

clean_env=(env -u DISPLAY -u WAYLAND_DISPLAY)
while IFS= read -r name; do
	if [[ "$name" == GRC_* ]]; then clean_env+=(-u "$name"); fi
done < <(compgen -e)

# SCRIPT picks another test script of the same project.
run() {
	local dir="$work/$1"
	shift
	mkdir -p "$dir/evidence"
	"${clean_env[@]}" GRC_MODE=standby GRC_EXTENSION="$extension" GRC_HOOK_LOG=off \
		GRC_CALIBRATION="$here/../../calibration/godot-$engine-stable-linux-release.json" \
		GRC_EVIDENCE_DIR="$dir/evidence" GRC_LIVE_LISTEN=127.0.0.1:0 GRC_STREAM_VERSION=24 \
		GRC_ADOPT=arm GRC_ROOT_SIZE=presentation:640x360 "$@" \
		timeout 30 "$binary" --headless --path "$work" --script "$work/${SCRIPT:-rs_rigid3d_godot_test.gd}" \
		> "$dir/godot.log" 2>&1 || {
			cat "$dir/godot.log"
			exit 1
		}
	cat "$dir/godot.log"
	if grep -qE 'SCRIPT ERROR|Parse Error|Message queue out of memory' "$dir/godot.log"; then exit 1; fi
}

SCRIPT=rs_detach_in_draw_godot_test.gd run detach-in-draw
grep -Fxq 'verified detach in draw' "$work/detach-in-draw/godot.log"

run invalid-mode GRC_RIGID3D=2
grep -Fxq 'verified invalid mode stays refused' "$work/invalid-mode/godot.log"
run invalid-delay GRC_RIGID3D=1 GRC_RIGID3D_DELAY_FRAMES=invalid
grep -Fxq 'verified invalid delay stays refused' "$work/invalid-delay/godot.log"

run "v3-no-token" GRC_RIGID3D=3
grep -Fxq "verified version 3 without token auth stays refused" "$work/v3-no-token/godot.log"
run "v3-inline" GRC_RIGID3D=3 GRC_LIVE_AUTH=token GRC_RESOURCE_INLINE_MAX_BYTES=1
grep -Fxq "verified version 3 with inline payloads stays refused" "$work/v3-inline/godot.log"
run "v3-views" GRC_RIGID3D=3 GRC_LIVE_AUTH=token GRC_RESOURCE_INLINE_MAX_BYTES=0 \
	RIGID3D_TEST_CASE=views
for property in \
	'valid version 3 views' \
	'version 1 view refused by version 3' \
	'registrations views'; do
	grep -Fxq "verified $property" "$work/v3-views/godot.log"
done
grep -Eq '^verified version 3 view rules: [0-9]+$' "$work/v3-views/godot.log"
run v3-limit GRC_RIGID3D=3 GRC_LIVE_AUTH=token GRC_RESOURCE_MAX_PAYLOAD_BYTES=4096 RIGID3D_TEST_CASE=limit
grep -Fxq 'verified payload limit at registration' "$work/v3-limit/godot.log"
run v3-formats GRC_RIGID3D=3 GRC_LIVE_AUTH=token GRC_RESOURCE_INLINE_MAX_BYTES=0 \
	GRC_RESOURCE_FORMATS=RGB8 RIGID3D_TEST_CASE=formats
grep -Fxq 'verified texture format at registration' "$work/v3-formats/godot.log"
SCRIPT=rs_rigid3d_adapter_v2_test.gd run v3-adapter GRC_RIGID3D=3 GRC_LIVE_AUTH=token \
	GRC_RESOURCE_INLINE_MAX_BYTES=0
for property in \
	'own and override materials' \
	'shared mesh and texture' \
	'reads once' \
	'removed object and last use' \
	'changed signals' \
	'changed signals from another thread' \
	'adapter v2 list rules' \
	'adapter v2'; do
	grep -Fxq "verified $property" "$work/v3-adapter/godot.log"
done
grep -Eq '^verified adapter v2 refusals: [0-9]+$' "$work/v3-adapter/godot.log"
if grep -qE 'nonexistent connection|already connected' "$work/v3-adapter/godot.log"; then
	echo 'rigid3d: the version 3 adapter lost track of a signal connection'
	exit 1
fi
# A scene built before arming, under the rigid3d runner's arm options: GRC_ADOPT=arm
# comes from run(), the input track and the one-picture window from here. Resource
# hints are off: with the default `on`, the host announces a texture that exists at the
# arm with a `resource_hint` record in the stream and keeps it served while a viewer is
# connected and the texture exists unchanged, unless the hint budget drops it. The claim
# that the texture is released after its last use holds with hints off only.
order() {
	local name="$1" verified="$2"
	shift 2
	SCRIPT=rs_rigid3d_fixture_order_test.gd run "order-$name" GRC_RIGID3D=3 GRC_LIVE_AUTH=token \
		GRC_RESOURCE_INLINE_MAX_BYTES=0 GRC_RESOURCE_HINTS=off GRC_LIVE_TRACKS=input \
		GRC_LIVE_TRACK_INPUT_INJECT=reference GRC_LIVE_CREDIT_WINDOW_MAX=1 \
		GRC_LIVE_TAP_DIR="$work/order-$name/tap" RIGID3D_ORDER_CASE="$name" "$@"
	grep -Fxq "verified $verified" "$work/order-$name/godot.log"
}
order states 'fixture order states 0 to 4'
order retire 'fixture order retire'
order unsent 'a dropped view releases a body that no sent picture names'
order freed 'a freed adapter releases a body that no sent picture names'
order sent 'a dropped view keeps a body that the last sent picture names'
order textures2d 'a dropped view keeps a sent 2D body and serves no unsent one'
# The scene's items draw at most two commands at the arm, and one is redrawn past this cap.
order failure 'a failed capture releases a body that no sent picture names' \
	GRC_MIRROR_MAX_COMMANDS=8
order kept 'control: a texture kept in use fails the 404 check'
order given 'control: a texture given to a material while armed fails the 2D check'
[[ "$engine" == 4.1.1 ]] || order unrealized 'materials without a server object before arming put the texture in a 2D table'
run v1-registrations GRC_RIGID3D=1 RIGID3D_TEST_CASE=version-1
grep -Fxq 'verified registrations version-1' "$work/v1-registrations/godot.log"

# Version 3's stream settings, changed by the game after load. Each leg serves a fixed port, so a
# refused arm can be checked for a listener. Version 1 arms with the same changes.
settings() {
	[[ "$engine" != 4.1.1 ]] || return 0
	local version="$1" setting="$2" text="$3" name="settings-v$1-$2" port turn outcome
	port="$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')"
	run "$name" GRC_RIGID3D="$version" GRC_LIVE_LISTEN="127.0.0.1:$port" GRC_LIVE_AUTH=token \
		GRC_RESOURCE_INLINE_MAX_BYTES=0 RIGID3D_TEST_CASE=settings RIGID3D_SETTING="$setting"
	for turn in 'first arm' 're-arm'; do
		for outcome in armed $([[ "$version" == 3 ]] && echo refused); do
			grep -Fxq "verified $setting $turn $outcome" "$work/$name/godot.log"
		done
	done
	if [[ "$version" == 3 ]]; then
		[[ "$(grep -F '[grc] live: refused' "$work/$name/godot.log" | grep -Fc "($text)")" == 2 ]]
	fi
}
for version in 3 1; do
	settings "$version" GRC_LIVE_AUTH 'GRC_RIGID3D=3 requires GRC_LIVE_AUTH=token'
	settings "$version" GRC_RESOURCE_INLINE_MAX_BYTES \
		'GRC_RIGID3D=3 requires GRC_RESOURCE_INLINE_MAX_BYTES unset or 0'
done
# Publishing unfinished textures is refused for version 3 alone, and an arm that sets `hold`
# starts in the same process. A stream without rigid3d (no GRC_RIGID3D) starts with `publish`.
settings_pending() {
	[[ "$engine" != 4.1.1 ]] || return 0
	local version="$1" name="settings-v$1-GRC_TEXTURE_PENDING" turn outcome mode=()
	local port
	port="$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')"
	if [[ "$version" != off ]]; then mode=(GRC_RIGID3D="$version"); fi
	run "$name" "${mode[@]}" GRC_LIVE_LISTEN="127.0.0.1:$port" GRC_LIVE_AUTH=token \
		GRC_RESOURCE_INLINE_MAX_BYTES=0 GRC_TEXTURE_WORKERS=2 GRC_TEXTURE_PENDING=publish \
		RIGID3D_TEST_CASE=settings RIGID3D_SETTING=GRC_TEXTURE_PENDING
	for turn in 'first arm' 're-arm'; do
		for outcome in armed $([[ "$version" == 3 ]] && echo refused); do
			grep -Fxq "verified GRC_TEXTURE_PENDING $turn $outcome" "$work/$name/godot.log"
		done
	done
	if [[ "$version" == 3 ]]; then
		[[ "$(grep -F '[grc] live: refused' "$work/$name/godot.log" |
			grep -Fc '(GRC_RIGID3D=3 requires GRC_TEXTURE_PENDING unset or hold)')" == 2 ]]
	fi
}
for version in 3 1 off; do
	settings_pending "$version"
done
# The same value as an option of one arm, in a process that loaded without it: that arm is refused
# with the reason, and the next one, without options, starts.
port="$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')"
run settings-v3-arm-option GRC_RIGID3D=3 GRC_LIVE_LISTEN="127.0.0.1:$port" GRC_LIVE_AUTH=token \
	GRC_RESOURCE_INLINE_MAX_BYTES=0 GRC_TEXTURE_WORKERS=2 RIGID3D_TEST_CASE=settings \
	RIGID3D_SETTING=GRC_TEXTURE_PENDING RIGID3D_AS_ARM_OPTION=1
for turn in 'first arm' 're-arm'; do
	for outcome in refused armed; do
		grep -Fxq "verified GRC_TEXTURE_PENDING $turn $outcome" "$work/settings-v3-arm-option/godot.log"
	done
done
[[ "$(grep -F '[grc] live: refused' "$work/settings-v3-arm-option/godot.log" |
	grep -Fc '(GRC_RIGID3D=3 requires GRC_TEXTURE_PENDING unset or hold)')" == 2 ]]

# An adapter freed without teardown(), a view touched inside a capture_sample handler or from a
# resource loading thread, and whose view teardown() and a refusal clear, one run per case. A release
# template reports a refused deferred call but no script error.
lifetime() {
	local version="$1" which="$2" name="lifetime-v$1-$2"
	local options=(GRC_RIGID3D="$version" RIGID3D_LIFETIME_CASE="$which")
	if [[ "$version" != 1 ]]; then
		options+=(GRC_LIVE_AUTH=token GRC_RESOURCE_INLINE_MAX_BYTES=0)
	fi
	SCRIPT=rs_rigid3d_adapter_lifetime_test.gd run "$name" "${options[@]}"
	grep -Fxq "verified adapter lifetime $which" "$work/$name/godot.log"
	if grep -q 'Error calling deferred method' "$work/$name/godot.log"; then exit 1; fi
}
for version in 1 3; do
	for which in capture-first capture-gone freed replaced thread-freed thread-replaced sample-freed \
		sample-notify sample-refused register-after reregister two-handles loader-freed loader-replaced \
		old-teardown old-refused new-refused sample-old-teardown direct-view torn-direct-teardown \
		torn-direct-freed refused-busy-direct-freed refused-invalid-direct-freed; do
		lifetime "$version" "$which"
	done
done
# Version 4's adapter takes the clearing of a view from version 1's, and adds its handles.
for which in capture-first capture-gone freed thread-freed sample-freed sample-notify loader-freed \
	two-handles; do
	lifetime 4 "$which"
done
# Version 1 watches no resource.
for which in old-changed thread-changed sample-mesh sample-texture register-after-mesh \
	register-after-texture loader-changed capture-gone-changed; do
	lifetime 3 "$which"
done
if [[ "$engine" != 4.1.1 ]]; then
	lifetime 3 loader-reload-mesh
	lifetime 3 loader-reload-texture
fi

# Version 4: the made-up table, in a window that stretches a 960x540 picture.
SCRIPT=rs_rigid3d_table_test.gd run v4-table GRC_RIGID3D=4 GRC_LIVE_AUTH=token \
	GRC_ROOT_SIZE=presentation:1280x720 GRC_RESOURCE_HINTS=off RIGID3D_TABLE=check
grep -Fxq 'verified table check' "$work/v4-table/godot.log"

run disabled
grep -Fxq 'verified valid reattachment' "$work/disabled/godot.log"
grep -Fxq 'verified disabled API' "$work/disabled/godot.log"

run ordinary GRC_RIGID3D=1
later=()
if [[ "$engine" != 4.1.1 ]]; then
	later=(compositor 'surface LOD' physics_interpolation 'camera interpolation' 'mesh interpolation'
		'parent interpolation')
fi
for state in "${later[@]}" \
	'missing camera' 'invalid geometry' 'front culling' h_offset visible 'other world' \
	cull_mask shading_mode transparency albedo_texture no_depth_test grow emission_enabled \
	visibility_range_end environment attributes 'other camera' \
	'mesh base' custom_aabb shadow_mesh 'stale bounds' \
	'surface override' 'surface override after base reset' \
	disable_3d debug_draw transparent_bg use_xr size content_scale_factor \
	'canvas_items scaling' 'viewport scaling' \
	'world environment' fallback_environment camera_attributes visibility_parent 'inherited visibility' \
	'camera notifications' 'mesh notifications' SoftBody3D XRCamera3D 'queued camera' 'queued mesh' 'queued parent'; do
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

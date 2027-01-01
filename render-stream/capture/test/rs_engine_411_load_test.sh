#!/usr/bin/env bash
set -euo pipefail
binary="$HOME/.cache/godot-render-stream/templates/4.1.1-stable/linux_release.x86_64"
if [[ ! -x "$binary" ]]; then
	echo 'SKIP: requires the cached 4.1.1 release template'
	exit 77
fi
extension="$1"
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
work="$(mktemp -d "$(dirname "$extension")/rs-engine-411.XXXXXX")"
trap 'rm -rf -- "$work"' EXIT
mkdir "$work/.godot"
printf 'list=[]\n' > "$work/.godot/global_script_class_cache.cfg"
printf 'config_version=5\n' > "$work/project.godot"
cat > "$work/load.gd" <<'EOF'
extends SceneTree

func _initialize():
	if GDExtensionManager.load_extension(OS.get_environment("GRC_EXTENSION")) != OK:
		quit(1)
		return
	if OS.get_environment("GRC_MODE") == "validate":
		print("capture state validate")
		quit(2 if Engine.has_singleton("RenderStreamCapture") else 0)
		return
	if not Engine.has_singleton("RenderStreamCapture"):
		quit(2)
		return
	var capture = Engine.get_singleton("RenderStreamCapture")
	var status = capture.state()
	var reason = OS.get_environment("EXPECTED_REFUSAL")
	var expected = "standby" if reason.is_empty() else "refused"
	print("capture state ", status.state, " ", status.last_reason)
	if OS.get_environment("GRC_MODE") == "arm":
		expected = "armed"
		var item = ColorRect.new()
		root.add_child(item)
	if not capture.has_method("_rs_node_added") or not capture.has_method("_rs_tree_exiting") or not capture.has_method("_rs_process_frame"):
		print("missing capture callbacks")
		quit(4)
		return
	# Run after the capture's own tree_exiting handler, while its object is still alive.
	capture.disarmed.connect(func(info): print("emission ", info.probe))
	capture.call("_rs_emit_deferred", &"disarmed", {"probe": "before exit"})
	root.tree_exiting.connect(func():
		print("checking late emission")
		capture.call("_rs_emit_deferred", &"disarmed", {"probe": "after exit"}))
	quit(0 if status.state == expected and status.last_reason == reason else 3)
EOF
clean_env=(env -u DISPLAY -u WAYLAND_DISPLAY)
while IFS= read -r name; do
	if [[ "$name" == GRC_* ]]; then clean_env+=(-u "$name"); fi
done < <(compgen -e)
run() {
	local name="$1" reason="$2"
	shift 2
	"${clean_env[@]}" GRC_MODE=standby GRC_EXTENSION="$extension" GRC_EVIDENCE_DIR="$work/$name" \
		GRC_CALIBRATION="$here/../../calibration/godot-4.1.1-stable-linux-release.json" \
		EXPECTED_REFUSAL="$reason" "$@" timeout 20 "$binary" --headless --audio-driver Dummy \
		--path "$work" --script "$work/load.gd" > "$work/$name.log" 2>&1 || {
			cat "$work/$name.log"
			exit 1
		}
	cat "$work/$name.log"
	grep -q '^capture state ' "$work/$name.log"
	grep -q 'shutdown: root-finalized' "$work/$name.log"
	if [[ $name != validate ]]; then
		grep -q '^emission before exit' "$work/$name.log"
		grep -q '^checking late emission' "$work/$name.log"
	fi
	if grep -Eq 'ERROR:|emission after exit' "$work/$name.log"; then exit 1; fi
}
run standby ""
run validate "" GRC_MODE=validate
grep -q 'decision: validated' "$work/validate.log"
run adopt "" GRC_MODE=arm GRC_ADOPT=arm GRC_STREAM_OUT="$work/adopt.bin" \
	GRC_RESOURCE_STORE_DIR="$work/store"
grep -q 'stream: open full=' "$work/adopt.log"
grep -q 'predraw pump: connected' "$work/adopt.log"
# Only a build with developer paths writes the evidence files.
if [[ ${2:-1} == 1 ]]; then
	grep -Eq '"nodes_added": *1,' "$work/adopt/result.json"
else
	[[ ! -e "$work/adopt/result.json" ]]
fi
run rigid "rigid3d version 3 is not supported on engine 4.1.1" GRC_RIGID3D=3 GRC_LIVE_AUTH=token
run canvas "canvas2d is not supported on engine 4.1.1" GRC_CANVAS2D=1

#!/usr/bin/env bash
# Run from a source checkout with capture and the receiver adapter built.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here/../.."
self="$here/run-rigid3d-live.sh"
play=(node --import tsx --conditions=development "$here/rigid3d-live.ts")
source "$here/lib/gamescope.sh"

# The driver owns each engine's process group. Replace this shell so its PID
# and exit status belong to Godot, including on deliberate receiver shutdown.
if [[ ${1:-} == --engine ]]; then
	name=$2
	RECEIVER_DIR="$stage/receiver"
	gs_strip_env_args
	envs=("XDG_CONFIG_HOME=$stage/$name-xdg/config" "XDG_DATA_HOME=$stage/$name-xdg/data" "XDG_CACHE_HOME=$stage/$name-xdg/cache")
	if [[ $name == host ]]; then
		args=()
		envs+=("RS_RIGID3D_HOST_DIR=$dir/host" "RS_RIGID3D_CONTROL_DIR=$stage/control"
			"GRC_EXTENSION=$PWD/render-stream/capture/build/render_stream_capture.gdextension"
			"GRC_CALIBRATION=$PWD/render-stream/calibration/godot-4.5.1-stable-linux-release.json"
			GRC_MODE=standby GRC_ADOPT=arm GRC_HOOK_LOG=on "GRC_EVIDENCE_DIR=$stage/evidence"
			GRC_LIVE_LISTEN=127.0.0.1:0 GRC_STREAM_VERSION=24 GRC_ROOT_SIZE=presentation:640x360
			GRC_LIVE_AUTH=token GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_INPUT_INJECT=reference
			GRC_LIVE_MAX_CONNECTIONS=2 GRC_LIVE_CREDIT_WINDOW_MAX=1 "GRC_RIGID3D=$version" "DISPLAY=$host_display")
		if [[ $version == 2 ]]; then envs+=(GRC_RESOURCE_HINTS=off); fi
		if [[ $run == 1 ]]; then args+=(--prelude); envs+=(GRC_RIGID3D_DELAY_FRAMES=6); fi
		if [[ $run == 4 ]]; then args+=(--camera-pose=0.4,0.25,0.5,14,-8,20); fi
		project="$stage/host"
		program="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
	else
		args=(--rigid3d)
		if [[ $version == 2 ]]; then args=(--rigid3d=2); fi
		project="$RECEIVER_DIR"
		program="$project/receiver-engine.x86_64"
		envs+=("DISPLAY=$player_display" RS_RECEIVER_MODE=live "RS_RECEIVER_URL=ws://127.0.0.1:$3/render-stream"
			"RS_RECEIVER_TOKEN_FILE=$stage/evidence/live-token" "RS_RECEIVER_OUT=$dir/$name/applied.json"
			"RS_RECEIVER_RIGID3D_OBSERVATIONS=$dir/$name" "RS_RECEIVER_CACHE_DIR=$stage/cache-$name")
	fi
	receiver_render_args "$program" "$project" --audio-driver Dummy --resolution 640x360 --max-fps 60 -- "${args[@]}"
	receiver_guard "$project" "${RENDER_ARGV[@]}"
	cd "${RECEIVER_CWD:-$PWD}"
	exec env -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" XDG_SESSION_TYPE=x11 "${envs[@]}" "${RENDER_ARGV[@]}"
fi

if [[ ${1:-} == --run ]]; then
	export run=$2 dir=$3 stage version=1 host_display player_display RECEIVER_TEMPLATE_HASH
	mkdir "$dir" || { echo "run $run needs a fresh directory: $dir" >&2; exit 2; }
	stage=$(mktemp -d "$dir/.stage.XXXXXXXX") || exit 2
	starting=1
	cleanup() {
		local rc=$?
		trap - EXIT
		if (( starting )); then rc=2; fi
		(gs_teardown "$dir/player-display") || rc=2
		(gs_teardown "$dir/host-display") || rc=2
		rm -rf "$stage"
		exit "$rc"
	}
	trap cleanup EXIT
	trap 'exit 2' TERM INT HUP
	trap 'echo "run $run setup failed at line $LINENO" >&2; exit 2' ERR
	mkdir -p "$dir"/{host,receiver,late} "$stage"/{host,receiver,control,evidence}
	fixture=rigid3d
	if [[ $run == [24] ]]; then fixture=rigid3d-materials; version=2; fi
	for project in host receiver; do
		src=render-stream/receiver
		if [[ $project == host ]]; then src="render-stream/fixtures/$fixture"; fi
		git ls-files -z "$src" | tar -c --null -T - | tar -x -C "$stage/$project" --strip-components="$(awk -F/ '{print NF}' <<<"$src")"
		# A player ends by a signal, which would lose the lines a release engine still buffers.
		printf '[application]\nrun/flush_stdout_on_print=true\n' >"$stage/$project/override.cfg"
	done
	cp render-stream/fixtures/rigid3d/{rigid3d,loader}.gd render-stream/fixtures/rigid3d-adapter/{adapter,adapter_v2}.gd "$stage/host/"
	mkdir -p "$stage/receiver/ext/build"
	cp render-stream/receiver/ext/build/librs_core_ext.so "$stage/receiver/ext/build/"
	receiver_prepare "$stage/receiver"
	gs_strip_env_args
	for project in host receiver; do
		editor=$(command -v godot)
		if [[ $project == receiver ]]; then editor=$RECEIVER_EDITOR; fi
		log="$dir/$project/import.log"
		env -u DISPLAY -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" XDG_DATA_HOME="$stage/$project-xdg/data" \
			XDG_CONFIG_HOME="$stage/$project-xdg/config" XDG_CACHE_HOME="$stage/$project-xdg/cache" \
			timeout --foreground -k 5 60 "$editor" --headless --path "$stage/$project" --import >"$log" 2>&1 ||
			{ echo "run $run import failed: $log" >&2; exit 2; }
	done
	gs_start 640 360 "$dir/host-display"
	host_display=$GS_DISPLAY
	gs_start 640 360 "$dir/player-display"
	player_display=$GS_DISPLAY
	starting=0
	trap - ERR
	rc=0
	"${play[@]}" "$dir" "$run" || rc=$?
	# The engines are gone. What they leave behind must not hold a credential.
	for token in live-token live-track-input-token; do
		if [[ ! -s "$stage/evidence/$token" ]]; then
			(( rc )) || { echo "run $run: no $token to search for" >&2; rc=2; }
			continue
		fi
		found=0
		files=$(grep -rlaF --exclude-dir='.stage.*' -f "$stage/evidence/$token" -- "$dir") || found=$?
		case $found in
			0) echo "run $run: $token found in: $files" >&2; if (( rc == 0 )); then rc=1; fi ;;
			1) ;;
			*) echo "run $run: search for $token failed" >&2; rc=2 ;;
		esac
	done
	exit "$rc"
fi

if [[ ${1:-} == --self-test ]]; then exec mise exec -- "${play[@]}" --self-test; fi
if [[ ${1:-} != --batch ]]; then
	[[ $# -gt 0 ]] || { echo "usage: $0 <out> [run ...] | --self-test" >&2; exit 2; }
	exec scripts/heavy.sh rigid3d-live --cpu 2 --mem 2500 -- mise exec -- bash "$self" --batch "$@"
fi
out=$(realpath -m "$2")
shift 2
mkdir -p "$out"
if [[ $# == 0 ]]; then set -- 1 2 3 3g 4; fi
rc=0
pids=()
stop() {
	for pid in "${pids[@]}"; do kill -TERM -- "-$pid" 2>/dev/null || true; done
	wait
}
trap 'stop; exit 2' INT TERM HUP
while (( $# )); do
	pids=()
	for run in "${@:1:2}"; do
		[[ $run == [1234] || $run == 3g ]] || { echo "unknown run $run" >&2; stop; exit 2; }
		setsid bash "$self" --run "$run" "$out/$run" &
		pids+=("$!")
		shift
	done
	for pid in "${pids[@]}"; do
		status=0
		wait "$pid" || status=$?
		if (( status > 1 )); then rc=2; elif (( status > rc )); then rc=$status; fi
	done
done
exit "$rc"

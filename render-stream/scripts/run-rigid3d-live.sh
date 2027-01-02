#!/usr/bin/env bash
# Run from a source checkout with capture and the receiver adapter built.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
cd "$here/../.."
self="$here/run-rigid3d-live.sh"
play=(node --import tsx --conditions=development "$here/rigid3d-live.ts")
source "$here/lib/gamescope.sh"
source "$here/lib/scratch.sh"

usage() {
	echo "usage: $0 [--host 4.5.1|4.1.1] <out> [run ...] | --self-test" >&2
	exit 2
}

# Only the engine choice crosses the batch, run and engine process boundaries.
host_profile() {
	local cache="$HOME/.cache/godot-render-stream" build="$PWD/render-stream/capture/build"
	host_template="$cache/templates/$host_engine-stable/linux_release.x86_64"
	host_record="$PWD/render-stream/calibration/godot-$host_engine-stable-linux-release.json"
	case $host_engine in
		4.5.1)
			host_editor=godot
			host_extension="$build/render_stream_capture.gdextension"
			host_import=(--import)
			host_fps=(--max-fps 60)
			host_runs=(1 2m 3 3g 4 5)
			;;
		4.1.1)
			host_editor="$cache/editors/4.1.1-stable/godot"
			host_extension="$build/render_stream_capture_4_1.gdextension"
			host_import=(--editor --quit)
			host_fps=()
			host_runs=(1 2m 3 3g 4 5 6 6l)
			;;
		*) usage ;;
	esac
}

# The driver owns each engine's process group. Replace this shell so its PID
# and exit status belong to Godot, including on deliberate receiver shutdown.
if [[ ${1:-} == --engine ]]; then
	name=$2
	RECEIVER_DIR="$stage/receiver"
	gs_strip_env_args
	envs=("XDG_CONFIG_HOME=$stage/$name-xdg/config" "XDG_DATA_HOME=$stage/$name-xdg/data" "XDG_CACHE_HOME=$stage/$name-xdg/cache")
	if [[ $name == host ]]; then
		host_profile
		fps=("${host_fps[@]}")
		args=()
		envs+=("RS_RIGID3D_HOST_DIR=$dir/host" "RS_RIGID3D_CONTROL_DIR=$stage/control"
			"GRC_EXTENSION=$host_extension" "GRC_CALIBRATION=$host_record"
			GRC_MODE=standby GRC_ADOPT=arm GRC_HOOK_LOG=on "GRC_EVIDENCE_DIR=$stage/evidence"
			GRC_LIVE_LISTEN=127.0.0.1:0 GRC_STREAM_VERSION=24 GRC_ROOT_SIZE=presentation:640x360
			GRC_LIVE_AUTH=token GRC_LIVE_TRACKS=input GRC_LIVE_TRACK_INPUT_INJECT=reference
			GRC_LIVE_MAX_CONNECTIONS=2 GRC_LIVE_CREDIT_WINDOW_MAX=1 "GRC_RIGID3D=$version" "DISPLAY=$host_display")
		if [[ $version != 1 ]]; then envs+=(GRC_RESOURCE_HINTS=off); fi
		if [[ $run == b* ]]; then envs+=("GRC_LIVE_ALLOWED_ORIGINS=$page_origin"); fi
		if [[ $run == 1 ]]; then args+=(--prelude); envs+=(GRC_RIGID3D_DELAY_FRAMES=6); fi
		if [[ $run == 6 ]]; then args+=(--undrawn=loop); fi
		if [[ $run == 6l ]]; then args+=(--undrawn=low-processor); fi
		if [[ $run == [45] ]]; then args+=(--camera-pose=0.4,0.25,0.5,14,-8,20); fi
		project="$stage/host"
		program="$host_template"
	else
		fps=(--max-fps 60)
		args=(--rigid3d)
		if [[ $version != 1 ]]; then args=("--rigid3d=$version"); fi
		project="$RECEIVER_DIR"
		program="$project/receiver-engine.x86_64"
		envs+=("DISPLAY=$player_display" RS_RECEIVER_MODE=live "RS_RECEIVER_URL=ws://127.0.0.1:$3/render-stream"
			"RS_RECEIVER_TOKEN_FILE=$stage/evidence/live-token" "RS_RECEIVER_OUT=$dir/$name/applied.json"
			"RS_RECEIVER_RIGID3D_OBSERVATIONS=$dir/$name" "RS_RECEIVER_CACHE_DIR=$stage/cache-$name")
	fi
	receiver_render_args "$program" "$project" --audio-driver Dummy --resolution 640x360 "${fps[@]}" -- "${args[@]}"
	receiver_guard "$project" "${RENDER_ARGV[@]}"
	cd "${RECEIVER_CWD:-$PWD}"
	exec env -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" XDG_SESSION_TYPE=x11 "${envs[@]}" "${RENDER_ARGV[@]}"
fi

if [[ ${1:-} == --run ]]; then
	host_profile
	export run=$2 dir=$3 stage version=1 host_display player_display RECEIVER_TEMPLATE_HASH
	mkdir "$dir" || { echo "run $run needs a fresh directory: $dir" >&2; exit 2; }
	stage=$(scratch_dir "$dir" 250) || exit 2
	starting=1
	cleanup() {
		local rc=$?
		trap - EXIT
		if (( starting )); then rc=2; fi
		# First: a cancelled job may be killed while a compositor is still ending.
		rm -rf "$stage" || true
		(gs_teardown "$dir/player-display") || rc=2
		(gs_teardown "$dir/host-display") || rc=2
		exit "$rc"
	}
	trap cleanup EXIT
	trap 'exit 2' TERM INT HUP
	trap 'echo "run $run setup failed at line $LINENO" >&2; exit 2' ERR
	mkdir -p "$dir"/{host,receiver,late} "$stage"/{host,receiver,control,evidence}
	fixture=rigid3d
	if [[ $run == 2m || $run == 4 || $run == b* ]]; then fixture=rigid3d-materials; version=3; fi
	for project in host receiver; do
		src=render-stream/receiver
		if [[ $project == host ]]; then src="render-stream/fixtures/$fixture"; fi
		git ls-files -z "$src" | tar -c --null -T - | tar -x -C "$stage/$project" --strip-components="$(awk -F/ '{print NF}' <<<"$src")"
		# A player ends by a signal, which would lose the lines a release engine still buffers.
		printf '[application]\nrun/flush_stdout_on_print=true\n' >"$stage/$project/override.cfg"
	done
	if (( ${#host_fps[@]} == 0 )); then printf 'run/max_fps=60\n' >>"$stage/host/override.cfg"; fi
	cp render-stream/fixtures/rigid3d/{rigid3d,loader}.gd render-stream/fixtures/rigid3d-adapter/adapter.gd "$stage/host/"
	if [[ $version != 1 ]]; then cp render-stream/fixtures/rigid3d-adapter/adapter_v2.gd "$stage/host/"; fi
	mkdir -p "$stage/receiver/ext/build"
	cp render-stream/receiver/ext/build/librs_core_ext.so "$stage/receiver/ext/build/"
	receiver_prepare "$stage/receiver"
	gs_strip_env_args
	for project in host receiver; do
		if [[ $project == receiver ]]; then
			editor=$RECEIVER_EDITOR
			import=(--import)
		else
			editor=$host_editor
			import=("${host_import[@]}")
		fi
		log="$dir/$project/import.log"
		env -u DISPLAY -u WAYLAND_DISPLAY "${GS_STRIP_ARGS[@]}" XDG_DATA_HOME="$stage/$project-xdg/data" \
			XDG_CONFIG_HOME="$stage/$project-xdg/config" XDG_CACHE_HOME="$stage/$project-xdg/cache" \
			timeout --foreground -k 5 60 "$editor" --headless --path "$stage/$project" "${import[@]}" >"$log" 2>&1 ||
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
	export host_engine=4.5.1
	if [[ ${1:-} == --host ]]; then
		(( $# >= 3 )) || usage
		host_engine=$2
		shift 2
	fi
	(( $# )) || usage
	host_profile
	out=$1
	shift
	if (( $# == 0 )); then set -- "${host_runs[@]}"; fi
	for run in "$@"; do
		if [[ $run =~ ^bx?$ ]]; then continue; fi
		[[ $run == [13456] || $run == 2m || $run == 3g || $run == 6l ]] || { echo "unknown run $run" >&2; exit 2; }
		if [[ " ${host_runs[*]} " != *" $run "* ]]; then
			echo "run $run: not for Godot $host_engine (6 and 6l test 4.1.1)" >&2
			exit 2
		fi
	done
	# Two runs at a time, each with its stage in memory.
	exec scripts/heavy.sh rigid3d-live --cpu 2 --mem 3000 -- mise exec -- bash "$self" --batch "$out" "$@"
fi
out=$(realpath -m "$2")
shift 2
mkdir -p "$out"
if [[ " $* " == *" b"* ]]; then
	export core="$out/core"
	bash packages/render-stream-client/scripts/build-web.sh --world3d "$core" >"$out/core.log" 2>&1 ||
		{ echo "the browser core did not build: $out/core.log" >&2; exit 2; }
fi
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

#!/usr/bin/env bash
# Rendered late-load evidence, standby counters, and resident detach/attach browser proof.
# Uses runner-owned projects; never changes the source fixtures or capture implementation.
# Usage: probe-capture-attach.sh --out DIR [--gsw-bundle DIR] [--cycle [--sabotage-detach]] [--resources] [--large-textures] [--extension FILE] [--canvas-texture-resolve 0|1] [--census-seed N] [--census-only]
# Prerequisites: build-capture.sh. Default replay also needs receiver --import + build-rs-core-ext.sh.
# --cycle requires --gsw-bundle (build-rs-core.sh + gate7-tool.ts gsw-bundle) and Python Pillow.
# --resource-baseline checks an older extension without the identity/census reuse counters.
# --census-seed N seeds a large listing after import; --census-only times its first arm only.
# --shader-fixture collects rendered first-arm/re-arm/re-attach timings without a receiver.
# Pair --extension builds and --rendering-method forward_plus|gl_compatibility for shader A/B.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/../.." && pwd)"
OUT=""
BUNDLE=""
CYCLE=0
SABOTAGE_DETACH=0
RESOURCES=0
LARGE_TEXTURES=0
PROBE_CALIBRATION=""
PROBE_EXTENSION=""
RESOURCE_BASELINE=0
CANVAS_TEXTURE_RESOLVE=""
CENSUS_SEED=0
CENSUS_ONLY=0
SHADER_FIXTURE=0
RENDERING_METHOD=gl_compatibility
while [ "$#" -gt 0 ]; do
	case "$1" in
	--out) OUT="$2"; shift 2 ;;
	--shader-fixture) SHADER_FIXTURE=1; shift ;;
	--rendering-method)
		case "${2:-}" in forward_plus|gl_compatibility) RENDERING_METHOD="$2" ;; *) echo 'unsupported rendering method' >&2; exit 2 ;; esac
		shift 2 ;;
	--census-seed)
		[[ "${2:-}" =~ ^[0-9]+$ ]] || { echo '--census-seed requires a nonnegative integer' >&2; exit 2; }
		CENSUS_SEED="$2"; shift 2 ;;
	--census-only) CENSUS_ONLY=1; shift ;;
	--gsw-bundle) BUNDLE="$(realpath "$2")"; shift 2 ;;
	--calibration) PROBE_CALIBRATION="$(realpath "$2")"; shift 2 ;;
	--canvas-texture-resolve)
		case "${2:-}" in 0|1) CANVAS_TEXTURE_RESOLVE="$2" ;; *) echo '--canvas-texture-resolve requires 0 or 1' >&2; exit 2 ;; esac
		shift 2 ;;
	--resource-baseline) RESOURCE_BASELINE=1; shift ;;
	--extension) PROBE_EXTENSION="$(realpath "$2")"; shift 2 ;;
	--cycle) CYCLE=1; shift ;;
	--resources) RESOURCES=1; CYCLE=1; shift ;;
	--large-textures) LARGE_TEXTURES=1; RESOURCES=1; CYCLE=1; shift ;;
	--sabotage-detach) SABOTAGE_DETACH=1; shift ;;
	--help|-h) sed -n '2,10p' "$0"; exit 0 ;;
	*) echo "unknown argument: $1" >&2; exit 2 ;;
	esac
done
[ -n "$OUT" ] || { echo '--out is required' >&2; exit 2; }
if [ "$SHADER_FIXTURE" = 1 ] && { [ "$CYCLE" = 1 ] || [ "$CENSUS_ONLY" = 1 ] || [ "$CENSUS_SEED" -gt 0 ]; }; then
	echo '--shader-fixture cannot be combined with cycle/resource/census options' >&2; exit 2
fi
if [ "$CYCLE" = 1 ] && { [ "$CENSUS_ONLY" = 1 ] || [ "$CENSUS_SEED" -gt 0 ]; }; then
	echo 'census options cannot be combined with resident cycles' >&2; exit 2
fi
if [ -n "$PROBE_EXTENSION" ]; then
	[ -f "$PROBE_EXTENSION" ] || { echo "missing extension: $PROBE_EXTENSION" >&2; exit 2; }
else
	[ -f "$EXPERIMENT_DIR/capture/build/librender_stream_capture.so" ] || {
	echo 'run build-capture.sh first' >&2; exit 2;
	}
fi
if [ "$CYCLE" != 1 ] && [ "$CENSUS_ONLY" != 1 ] && [ "$SHADER_FIXTURE" != 1 ] && [ ! -f "$EXPERIMENT_DIR/receiver/ext/build/librs_core_ext.so" ]; then
	echo 'run the receiver import and build-rs-core-ext.sh first' >&2; exit 2
fi
if [ -n "$BUNDLE" ] && [ ! -f "$BUNDLE/build.json" ]; then
	echo "no GSW build.json in $BUNDLE" >&2; exit 2
fi
if [ "$SABOTAGE_DETACH" = 1 ] && [ "$CYCLE" != 1 ]; then
	echo '--sabotage-detach requires --cycle' >&2; exit 2
fi
if [ "$CYCLE" = 1 ] && [ -z "$BUNDLE" ]; then
	echo '--cycle requires --gsw-bundle' >&2; exit 2
fi
OUT="$(realpath -m "$OUT")"
[ ! -e "$OUT" ] || { echo "output already exists: $OUT" >&2; exit 2; }
mkdir -p "$OUT"
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
EXTENSION="${PROBE_EXTENSION:-$EXPERIMENT_DIR/capture/build/render_stream_capture.gdextension}"
CALIBRATION="${PROBE_CALIBRATION:-$EXPERIMENT_DIR/calibration/godot-4.5.1-stable-linux-release.json}"
RECEIVER_DIR="$EXPERIMENT_DIR/receiver"
FIXTURE_DIR=""
HEADLESS_TIMEOUT_S=120
RENDERED_TIMEOUT_S=60
HAVE_STRACE=0
LEGS_LOG=probe-capture-attach
# This by-hand correctness probe never inherits a gate's filtering or acceleration.
unset RS_SMOKE_LEGS RS_SABOTAGE_TIER RS_FAST_FRAMES GATE7_SMOKE_LEGS GATE7_FAST_FRAMES RS_LEG_SHARDS
source "$SCRIPT_DIR/lib/gamescope.sh"
# Use the existing private browser daemon and provenance checks for resident cycles.
GATE7_LIVE_KIND=""
if [ "$CYCLE" = 1 ]; then
	GATE7_LIVE_KIND=gsw
	GATE7_BUNDLE_DIR="$BUNDLE"
fi
source "$SCRIPT_DIR/lib/legs.sh"
RESIDENT_RUNNER_PID=""
cleanup() {
	if [ -n "$RESIDENT_RUNNER_PID" ]; then
		kill -TERM "$RESIDENT_RUNNER_PID" 2>/dev/null || true
		wait "$RESIDENT_RUNNER_PID" 2>/dev/null || true
	fi
	gate7_daemon_stop
	if [ -n "${CURRENT_CHILD_PID:-}" ] && kill -0 "$CURRENT_CHILD_PID" 2>/dev/null; then
		kill "$CURRENT_CHILD_PID" 2>/dev/null || true
	fi
	if [ -n "${GS_RUN_DIR:-}" ]; then gs_teardown "$GS_RUN_DIR" || true; fi
}
trap cleanup EXIT
if [ "$SHADER_FIXTURE" = 1 ]; then
	python3 "$SCRIPT_DIR/lib/late-attach-hitch.py" prepare-shaders "$OUT/project"
	LEG_ENV=()
	run_headless "$OUT/import" none -- mise exec -- godot --headless --path "$OUT/project" --import
	[ "$(cat "$OUT/import/exit-code.txt")" = 0 ]
	gs_start 640 360 "$OUT/gamescope-shaders"
	mkdir -p "$OUT/shaders/evidence"
	LEG_ENV=(GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=detached
		GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_STREAM_VERSION=8 GRC_VALIDATION_LOG=off
		GRC_EVIDENCE_DIR="$OUT/shaders/evidence" RS_SHADER_PROBE_OUT="$OUT/shaders"
		GRC_STREAM_OUT="$OUT/shaders/recording.rs8" GRC_RESOURCE_STORE_DIR="$OUT/shaders/store"
		RS_FIXTURE_QUIT_FRAME=600 XDG_DATA_HOME="$OUT/shaders/xdg-data")
	RENDERED_EXTRA_ARGS=(--max-fps 60 --rendering-method "$RENDERING_METHOD")
	if [ "$RENDERING_METHOD" = forward_plus ]; then
		RENDERED_EXTRA_ARGS+=(--rendering-driver vulkan)
	fi
	timing_leg_begin shader-attach
	cat /proc/loadavg >"$OUT/shaders/loadavg.txt"
	run_rendered "$OUT/shaders/host" "$OUT/project"
	timing_leg_end
	[ "$(cat "$OUT/shaders/host/exit-code.txt")" = 0 ]
	if rg -q 'SCRIPT ERROR|ERROR:' "$OUT/shaders/host/stdout.log"; then
		echo 'shader probe: host error; see shaders/host/stdout.log' >&2; exit 1
	fi
	if [ "$RENDERING_METHOD" = forward_plus ]; then
		rg -q 'Vulkan.*Forward\+' "$OUT/shaders/host/stdout.log"
	else
		rg -q 'OpenGL.*Compatibility' "$OUT/shaders/host/stdout.log"
	fi
	python3 "$SCRIPT_DIR/lib/late-attach-hitch.py" shaders "$OUT" >"$OUT/shaders/summary.json"
	gs_teardown "$GS_RUN_DIR"
	GS_RUN_DIR=""
	quiet_summary "$OUT" "$(quiet__secs "$LEGS_QUIET_T0" "$EPOCHREALTIME")"
	echo "probe-capture-attach: shader evidence $OUT"
	exit 0
fi
if [ "$CYCLE" = 1 ]; then
	# One rendered host and three browser streams; resources keeps the first re-arm attached.
	fixture="$OUT/project"
	mkdir -p "$fixture" "$OUT/resident/evidence"
	cp "$EXPERIMENT_DIR/fixtures/live-swap/loader.gd" "$fixture/"
	cp "$SCRIPT_DIR/lib/resident-attach-probe.gd" "$fixture/resident_probe.gd"
	if [ "$RESOURCES" = 1 ]; then
		cp "$SCRIPT_DIR/lib/late-attach-resources.gd" "$fixture/late_resources.gd"
		# Time API calls in the runner-owned copy; the fixture source stays unchanged.
		python3 - "$fixture/resident_probe.gd" <<'PYTIMING'
from pathlib import Path
import sys
path = Path(sys.argv[1])
source = path.read_text()
needle = '\tvar status: int = _api.call(method, options)'
assert source.count(needle) == 1
source = source.replace(needle, '\tvar invoke_start_us := Time.get_ticks_usec()\n' + needle +
    '\n\t_write("api-timing.jsonl", {"method": method, "round": _round, "frame": _frame, '
    '"elapsed_us": Time.get_ticks_usec() - invoke_start_us})')
path.write_text(source)
PYTIMING
	fi
	python3 - "$EXPERIMENT_DIR/fixtures/live-swap/project.godot" "$fixture" <<'PYPROJECT'
from pathlib import Path
import sys
source, dest = Path(sys.argv[1]), Path(sys.argv[2])
project = source.read_text().replace('res://live_swap.tscn', 'res://main.tscn')
project = project.replace('GrcLoader="*res://loader.gd"', '')
project = project.replace('SwapDriver="*res://swap_driver.gd"', 'ResidentProbe="*res://resident_probe.gd"')
if (dest / 'late_resources.gd').exists():
    project = project.replace('res://resident_probe.gd', 'res://late_resources.gd')
(dest / 'project.godot').write_text(project)
(dest / 'main.tscn').write_text('[gd_scene format=3]\n\n[node name="Main" type="Node2D"]\n')
PYPROJECT
	if [ "$RESOURCES" = 1 ]; then
		python3 "$SCRIPT_DIR/lib/make-rearm-textures.py" "$fixture"
	fi
	LEG_ENV=()
	run_headless "$OUT/import" none -- mise exec -- godot --headless --path "$fixture" --import
	[ "$(cat "$OUT/import/exit-code.txt")" = 0 ]
	if rg -q 'SCRIPT ERROR|Parse Error' "$OUT/import/stdout.log"; then
		echo "resident probe: fixture import failed; see import/stdout.log" >&2; exit 1
	fi
	gs_start 640 360 "$OUT/gamescope-resident"
	RESIDENT_PROTOCOL=12
	if [ "$RESOURCES" = 1 ]; then RESIDENT_PROTOCOL=16; fi
	LEG_ENV=(GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION" GRC_MODE=detached
		GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_STREAM_VERSION="$RESIDENT_PROTOCOL" GRC_VALIDATION_LOG=off
		GRC_PARTICLES=on GRC_TEXTURE_CACHE_DIR= GRC_TEXTURE_WORKERS=2 GRC_TEXTURE_WORKER_MIN_BYTES=0
		GRC_EVIDENCE_DIR="$OUT/resident/evidence" GRC_LIVE_LISTEN="127.0.0.1:0"
		GRC_LIVE_ALLOWED_ORIGINS="http://127.0.0.1:$GATE7_HARNESS_PORT"
		RS_RESIDENT_REARM="$RESOURCES" RS_RESIDENT_LARGE_TEXTURES="$LARGE_TEXTURES" RS_RESIDENT_OUT="$OUT/resident" RS_RESIDENT_SKIP_DETACH="$SABOTAGE_DETACH" XDG_DATA_HOME="$OUT/resident/xdg-data")
	if [ -n "$CANVAS_TEXTURE_RESOLVE" ]; then
		LEG_ENV+=(GRC_CANVAS_TEXTURE_RESOLVE="$CANVAS_TEXTURE_RESOLVE")
	fi
	RENDERED_TIMEOUT_S=300
	RENDERED_EXTRA_ARGS=(--max-fps 60)
	(
		trap 'if [ -n "${CURRENT_CHILD_PID:-}" ]; then kill "$CURRENT_CHILD_PID" 2>/dev/null || true; wait "$CURRENT_CHILD_PID" 2>/dev/null || true; fi' EXIT
		trap 'exit 143' TERM INT
		run_rendered "$OUT/resident/host" "$fixture"
	) &
	RESIDENT_RUNNER_PID=$!
	wait_marker() {
		local ticks=0
		while [ ! -s "$1" ]; do
			if ! kill -0 "$RESIDENT_RUNNER_PID" 2>/dev/null || [ -f "$OUT/resident/failure.json" ] || [ "$ticks" -ge 1800 ]; then
				echo "resident probe: waiting for $1 failed; see resident/host/stdout.log" >&2
				return 1
			fi
			sleep 0.1
			ticks=$((ticks + 1))
		done
	}
	# Large payload fetch/transcode can exceed the small fixture's one-second receiver window.
	# Leave time for the attached proxy update after the complete first snapshot is applied.
	RECEIVER_STOP_S=1
	if [ "$RESOURCES" = 1 ]; then RECEIVER_STOP_S=3; fi
	if [ "$LARGE_TEXTURES" = 1 ]; then RECEIVER_STOP_S=5; fi
	for round in 0 1 2; do
		wait_marker "$OUT/resident/ready-$round.json"
		dir="$OUT/resident/browser-$round"
		mkdir -p "$dir"
		python3 - "$OUT/resident/ready-$round.json" "$dir" <<'PYTOKEN'
import json, sys
from pathlib import Path
info = json.loads(Path(sys.argv[1]).read_text())['info']
Path(sys.argv[2], 'token').write_text(info['token'])
Path(sys.argv[2], 'url').write_text(info['listen'])
PYTOKEN
		LEG_ENV=(RS_RECEIVER_MODE=live RS_RECEIVER_PROTOCOL="$RESIDENT_PROTOCOL"
			RS_RECEIVER_URL="ws://$(cat "$dir/url")/render-stream"
			RS_RECEIVER_TOKEN_FILE="$dir/token" RS_RECEIVER_OUT="$dir/applied.json"
			RS_RECEIVER_LIVE_STOP_S="$RECEIVER_STOP_S" RS_RECEIVER_SHOT_FINAL=1)
		if [ "$RESOURCES" = 1 ]; then
			LEG_ENV+=(RS_RECEIVER_PERF_OUT="$dir/perf.json" RS_RECEIVER_SHOT_WINDOWS="0:1-18000")
		fi
		local_resolution=640x360
		if [ "$RESOURCES" = 1 ] && [ "$round" = 1 ]; then local_resolution=800x360; fi
		RENDERED_EXTRA_ARGS=(--resolution "$local_resolution" --max-fps 60)
		run_rendered "$dir" "$RECEIVER_DIR"
		[ "$(cat "$dir/exit-code.txt")" = 0 ]
		echo '{}' >"$OUT/resident/stream-$round.done"
		wait_marker "$OUT/resident/busy-$round.done"
		# Independent OS proof: the former live listener cannot accept while detached.
		if [ "$RESOURCES" != 1 ] || [ "$round" != 0 ]; then
			python3 "$SCRIPT_DIR/lib/check-attach-resident.py" --offline "$OUT/resident" "$round"
		fi
		echo '{}' >"$OUT/resident/resume-$round.done"
	done
	wait_marker "$OUT/resident/finished.json"
	wait "$RESIDENT_RUNNER_PID"
	RESIDENT_RUNNER_PID=""
	[ "$(cat "$OUT/resident/host/exit-code.txt")" = 0 ]
	resident_args=()
	if [ "$RESOURCES" = 1 ]; then resident_args+=(--rearm); fi
	legs_run_checker python3 "$SCRIPT_DIR/lib/check-attach-resident.py" "$OUT/resident" "${resident_args[@]}"
	if [ "$RESOURCES" = 1 ]; then
		resource_args=()
		if [ "$RESOURCE_BASELINE" = 1 ]; then resource_args+=(--baseline); fi
		legs_run_checker python3 "$SCRIPT_DIR/lib/check-late-attach-resources.py" "$OUT/resident" "${resource_args[@]}"
	fi
	echo "probe-capture-attach: resident evidence $OUT"
	exit 0
fi
census_groups=(g8mm g8pt)
census_modes=(reference standby late)
if [ "$CENSUS_ONLY" = 1 ]; then census_groups=(g8mm); census_modes=(late); fi
census_first_arm() {
	# Record launch conditions after acquiring the timing lock, including any queue wait.
	python3 - "$OUT/census-run-state.json" "$CENSUS_SEED" <<'PYSTATE'
import datetime, json, os, sys
from pathlib import Path
Path(sys.argv[1]).write_text(json.dumps({
    'at_utc': datetime.datetime.now(datetime.timezone.utc).isoformat(),
    'load_average': os.getloadavg(), 'seed_entries': int(sys.argv[2]),
}, indent=2) + '\n')
PYSTATE
	run_rendered "$@"
}
for group in "${census_groups[@]}"; do
	fixture="$OUT/projects/$group"
	mkdir -p "$fixture"
	cp "$EXPERIMENT_DIR/fixtures/gate8-${group#g8}"/* "$fixture/"
	cp "$SCRIPT_DIR/lib/attach-probe.gd" "$fixture/attach_probe.gd"
	python3 - "$fixture/project.godot" <<'PY'
from pathlib import Path
import sys
p = Path(sys.argv[1])
p.write_text(p.read_text().replace('[autoload]', '[autoload]\nAttachProbe="*res://attach_probe.gd"'))
PY
	if [ "$CENSUS_ONLY" = 1 ]; then
		# Exercise attach's sliced drain, as a resident consumer does on its first arm.
		python3 - "$fixture/loader.gd" <<'PYATTACH'
from pathlib import Path
import sys
path = Path(sys.argv[1])
path.write_text(path.read_text() + '''
\tif status == GDExtensionManager.LOAD_STATUS_OK:
\t\tvar capture: Object = Engine.get_singleton("RenderStreamCapture")
\t\tfor method: String in ["attach", "arm"]:
\t\t\tvar result: int = capture.call(method, {})
\t\t\tif result != OK:
\t\t\t\tpush_error("census probe " + method + " failed: " + str(result))
\t\t\t\tget_tree().quit(1)
''')
PYATTACH
	fi
	LEG_ENV=()
	run_headless "$OUT/$group/import" none -- mise exec -- godot --headless --path "$fixture" --import
	[ "$(cat "$OUT/$group/import/exit-code.txt")" = 0 ]
	if [ "$CENSUS_SEED" -gt 0 ]; then
		# Seed after import so these census-only sidecars are never passed to an importer.
		python3 - "$fixture" "$CENSUS_SEED" <<'PYSEED'
from pathlib import Path
import sys
project, count = Path(sys.argv[1]), int(sys.argv[2])
source, imported = project / 'census-seed', project / '.godot/imported'
source.mkdir(exist_ok=True)
imported.mkdir(parents=True, exist_ok=True)
for index in range(count):
    (source / f'entry-{index:06}.opaque').write_bytes(b'')
    (source / f'entry-{index:06}.opaque.import').write_text('')
    (imported / f'entry-{index:06}.ctex').write_bytes(b'')
PYSEED
	fi
	gs_start 640 360 "$OUT/gamescope-$group"
	for mode in "${census_modes[@]}"; do
		dir="$OUT/$group/$mode"
		[ "$mode" = late ] && dir="$OUT/$group/capture"
		mkdir -p "$dir/shots" "$dir/evidence" "$dir/store"
		LEG_ENV=(RS_FIXTURE_SHOT_DIR="$dir/shots" RS_FIXTURE_STEP_LOG="$dir/steps.jsonl"
			RS_FIXTURE_QUIT_FRAME=120 RS_ATTACH_PROBE_LOG="$dir/readback.jsonl"
			XDG_DATA_HOME="$dir/xdg-data")
		if [ "$mode" != reference ]; then
			LEG_ENV+=(GRC_EXTENSION="$EXTENSION" GRC_CALIBRATION="$CALIBRATION"
				GRC_ADOPT=arm GRC_UNKNOWN_ITEM=skip GRC_VALIDATION_LOG=off
				GRC_EVIDENCE_DIR="$dir/evidence" GRC_STREAM_VERSION=12)
			if [ "$mode" = standby ]; then
				LEG_ENV+=(GRC_MODE=standby)
			else
				if [ "$CENSUS_ONLY" = 1 ]; then LEG_ENV+=(GRC_MODE=detached); else LEG_ENV+=(GRC_MODE=arm); fi
				LEG_ENV+=(RS_FIXTURE_ARM=late RS_FIXTURE_ARM_FRAME=12
					GRC_STREAM_OUT="$dir/recording.rs12" GRC_RESOURCE_STORE_DIR="$dir/store")
			fi
		fi
		RENDERED_EXTRA_ARGS=(--max-fps 60)
		if [ "$CENSUS_ONLY" = 1 ]; then
			timing_leg census:first-arm census_first_arm "$dir" "$fixture"
		else
			run_rendered "$dir" "$fixture"
		fi
		[ "$(cat "$dir/exit-code.txt")" = 0 ]
	done
	if [ "$CENSUS_ONLY" = 1 ]; then
		python3 - "$dir/evidence/result.json" "$CENSUS_SEED" <<'PYRESULT'
import json, sys
from pathlib import Path
stats = json.loads(Path(sys.argv[1]).read_text())['stream']['gate8']['adopt_stats']
assert stats['ran'], 'census probe did not adopt'
assert stats['resources']['census_slices'] > 0, 'census probe did not walk'
assert stats['resources']['cache_paths'] >= 2 * int(sys.argv[2]), 'census probe missed seeded paths'
assert stats['staged']['pending'] == 0, 'census probe did not finish'
assert stats['staged']['arm_to_first_publish_us'] > 0, 'census probe did not publish'
PYRESULT
		gs_teardown "$OUT/gamescope-$group"
		GS_RUN_DIR=""
		continue
	fi
	RECORDING_NAME=recording.rs12
	RECEIVER_EXTRA_ENV=(RS_RECEIVER_PROTOCOL=12)
	RECEIVER_STATE=1
	RENDERED_EXTRA_ARGS=(--max-fps 60)
	run_rendered_receiver "$OUT/$group/capture" "$OUT/$group/receiver"
	[ "$(cat "$OUT/$group/receiver/exit-code.txt")" = 0 ]
	gs_teardown "$OUT/gamescope-$group"
	GS_RUN_DIR=""
done
if [ -n "$BUNDLE" ] && [ "$CENSUS_ONLY" != 1 ]; then
	mise exec -- pnpm exec tsx --conditions=development -e '
		const { readFileSync, writeFileSync } = require("node:fs");
		const { join } = require("node:path");
		const [scripts, source, bundle] = process.argv.slice(1);
		const { gswLegSpecs } = require(join(scripts, "lib/gate7-gsw.ts"));
		const { runWebLegs } = require(join(scripts, "lib/gate7-web-legs.ts"));
		const out = join(source, "browser");
		const wanted = new Set(["g8mm/receiver", "g8pt/receiver"]);
		const specs = gswLegSpecs("gate8", source, join(out, "gate8/gsw"))
			.filter(s => wanted.has(s.leg));
		const build = JSON.parse(readFileSync(join(bundle, "build.json"), "utf8"));
		runWebLegs({out, gate: "gate8", sourceDir: source, bundleDir: bundle,
			buildSha256: build.sha256, kind: "gsw"}, specs).then(results => {
			writeFileSync(join(out, "results.json"), JSON.stringify(results, null, 2) + "\n");
			if (results.length !== 2 || results.some(r => r.exitCode !== 0 || !r.provenanceOk))
				process.exitCode = 1;
		}).catch(error => { console.error(error); process.exitCode = 1; });
	' "$SCRIPT_DIR" "$OUT" "$BUNDLE"
fi
quiet_summary "$OUT" "$(quiet__secs "$LEGS_QUIET_T0" "$EPOCHREALTIME")"
echo "probe-capture-attach: evidence $OUT"

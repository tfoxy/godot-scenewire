#!/usr/bin/env bash
# Compare capture instruction counts for two built Linux x86-64 extensions.
#
#   bash render-stream/scripts/bench-capture-instr.sh --old EXT --new EXT [--out DIR]
#     [--frames N] [--repeats N] [--threshold PCT] [--binary PATH] [--calibration PATH]
#
# The file-mode capture-scale fixture arms at birth and runs headless at a fixed 60 fps with
# synchronous texture preparation and file writes. It exercises frame callbacks, mirror, file
# sinks, texture/resource paths and hooks. Arming at birth does little adoption work.
# Adoption changes need a separate late-arm workload.
#
# Capture Ir sums inclusive costs on arcs entering the capture library, including work done by
# callees. For both builds, re-entry through a named outside object (capture -> engine -> capture)
# counts again even though the enclosing entry already includes its cost.
# An unresolved caller reached only from capture is classified as a local PLT stub.
# Its entry arcs are skipped. The report records both caller counts and the skipped costs.
# The verdict checks median Ir for the total, the frame callback, the recording hooks as a
# group (excluding texture creation), and entry points at or above the baseline share cutoff.
# Separate checks catch regressions hidden by the total. For every item, including the total, the
# limit is the larger of --threshold and three times that item's spread across old runs.
# Runs alternate old and new. --out must be absent or empty. It receives bench-capture-instr.json,
# result.json and per-run profiles and evidence.
# Defaults are 241 frames and a 1% growth threshold. Exit 1 means regression or incomplete evidence,
# 2 means invalid usage, and 3 means Valgrind is missing. RS_BENCH_VALGRIND overrides valgrind.
set -euo pipefail
unset TMPDIR
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EXPERIMENT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
REPO_ROOT="$(cd "$EXPERIMENT_DIR/.." && pwd)"
FIXTURE="$EXPERIMENT_DIR/fixtures/capture-scale"
HELPER="$SCRIPT_DIR/lib/bench-capture-instr.py"
source "$SCRIPT_DIR/lib/capture-scale-env.sh"

usage_error() {
	echo "bench-capture-instr: $*" >&2
	exit 2
}

OLD="" NEW="" OUT="" FRAMES=241 REPEATS=1 THRESHOLD=1
BINARY="$HOME/.cache/godot-render-stream/templates/4.5.1-stable/linux_release.x86_64"
CALIBRATION="$EXPERIMENT_DIR/calibration/godot-4.5.1-stable-linux-release.json"
while [ "$#" -gt 0 ]; do
	case "$1" in
	-h | --help) sed -n '2,24p' "${BASH_SOURCE[0]}"; exit 0 ;;
	--old | --new | --out | --frames | --repeats | --threshold | --binary | --calibration)
		[ "$#" -ge 2 ] && [[ -n "$2" && "$2" != --* ]] || usage_error "missing value for $1"
		;;
	*) usage_error "unknown argument $1" ;;
	esac
	case "$1" in
	--old) OLD="$2" ;;
	--new) NEW="$2" ;;
	--out) OUT="$2" ;;
	--frames) FRAMES="$2" ;;
	--repeats) REPEATS="$2" ;;
	--threshold) THRESHOLD="$2" ;;
	--binary) BINARY="$2" ;;
	--calibration) CALIBRATION="$2" ;;
	esac
	shift 2
done
[[ "$FRAMES" =~ ^[1-9][0-9]{0,8}$ ]] && (( FRAMES >= 122 )) || usage_error "--frames must be an integer >= 122"
[[ "$REPEATS" =~ ^[1-9][0-9]{0,8}$ ]] || usage_error "--repeats must be a positive integer"
[[ "$THRESHOLD" =~ ^([0-9]+([.][0-9]*)?|[.][0-9]+)$ ]] || usage_error "--threshold must be a non-negative percent"
[ -f "$OLD" ] && [ -f "$NEW" ] || usage_error "pass existing capture descriptors with --old and --new"
[ -f "$CALIBRATION" ] || usage_error "no calibration at $CALIBRATION"
[ -x "$BINARY" ] && [ -f "$BINARY" ] || usage_error "no executable template at $BINARY"

OUT="${OUT:-$REPO_ROOT/artifacts/render-stream/bench-capture-instr/$(date -u +%Y%m%dT%H%M%SZ)}"
OUT="$(realpath -m -- "$OUT")" || usage_error "could not resolve output directory"
if [ -e "$OUT" ]; then
	[ -d "$OUT" ] || usage_error "output path is not a directory"
	entries="$(find "$OUT" -mindepth 1 -maxdepth 1 -print -quit)" ||
		usage_error "could not inspect output directory"
	[ -z "$entries" ] || usage_error "output directory must be empty"
fi

VALGRIND="${RS_BENCH_VALGRIND:-valgrind}"
VALGRIND="$(command -v "$VALGRIND")" || {
	echo "bench-capture-instr: ${RS_BENCH_VALGRIND:-valgrind} is not installed" >&2
	exit 3
}
VALGRIND="$(realpath "$VALGRIND")"
VALGRIND_VERSION="$("$VALGRIND" --command-line-only=yes --version)" ||
	usage_error "could not read the Valgrind version"
OLD="$(realpath "$OLD")"
NEW="$(realpath "$NEW")"
BINARY="$(realpath "$BINARY")"
CALIBRATION="$(realpath "$CALIBRATION")"
OLD_LIB="$(python3 "$HELPER" library "$OLD")" || exit 2
NEW_LIB="$(python3 "$HELPER" library "$NEW")" || exit 2
OLD_SHA="$(sha256sum <"$OLD_LIB" | cut -d' ' -f1)"
NEW_SHA="$(sha256sum <"$NEW_LIB" | cut -d' ' -f1)"

mkdir -p "$OUT" || usage_error "could not create output directory"
mkdir "$OUT/old-1" || usage_error "choose an unused output directory"

run() {
	local label="$1" extension="$2" library="$3" sha256="$4" dir="$OUT/$1" rc=0
	local -a fixture_env
	mkdir -p "$dir/evidence"
	capture_scale_env fixture_env "$dir" 1 file "$FRAMES" "$extension" "$CALIBRATION" "" \
		GRC_TEXTURE_WORKERS=sync GRC_FILE_WRITER=sync
	printf '%s\n' "${fixture_env[@]}" >"$dir/env.txt"
	echo "bench-capture-instr: running $label ($FRAMES frames)"
	# The optional bench adapter keeps heavy.sh from attaching its default quiet lock.
	# Start the 30-minute watchdog and the wall clock after CPU admission.
	bash "$REPO_ROOT/scripts/heavy.sh" bench-capture-instr --optional-ext shared:bench-capture-instr -- \
		bash -c '
			export LC_ALL=C
			TIMEFORMAT=%R
			run_dir="$1"
			python3 "$2" check-library "$run_dir" "$3" "$4" "$5" || exit 1
			shift 5
			{ time timeout --kill-after=10s 30m "$@" >"$run_dir/run.log" 2>&1; } 2>"$run_dir/wall-s.txt"
		' bash "$dir" "$HELPER" "$extension" "$library" "$sha256" \
		env -i "${fixture_env[@]}" "$VALGRIND" --command-line-only=yes --tool=callgrind \
		--cache-sim=no --branch-sim=no \
		--separate-threads=no --dump-instr=no --callgrind-out-file="${dir//%/%%}/callgrind.out" \
		"$BINARY" --headless --fixed-fps 60 --path "$FIXTURE" || rc=$?
	# The admitted pre-check already recorded a failed input identity check.
	[ ! -f "$dir/run.json" ] || return 1
	if [ "$rc" = 75 ] && [ ! -f "$dir/wall-s.txt" ]; then
		echo "bench-capture-instr: CPU admission timed out for $label" >&2
	fi
	local wall_s=0
	[ ! -s "$dir/wall-s.txt" ] || wall_s="$(tail -1 "$dir/wall-s.txt")"
	if ! python3 "$HELPER" record "$dir" "$extension" "$library" "$sha256" "$FRAMES" "$rc" "$wall_s"; then
		[ ! -f "$dir/run.log" ] || tail -20 "$dir/run.log" >&2
		return 1
	fi
}

for ((repeat = 1; repeat <= REPEATS; repeat++)); do
	[ "$repeat" = 1 ] || mkdir "$OUT/old-$repeat"
	run "old-$repeat" "$OLD" "$OLD_LIB" "$OLD_SHA" || break
	mkdir "$OUT/new-$repeat"
	run "new-$repeat" "$NEW" "$NEW_LIB" "$NEW_SHA" || break
done
python3 "$HELPER" compare "$OUT" "$OLD_SHA" "$NEW_SHA" "$VALGRIND_VERSION" "$FRAMES" "$REPEATS" "$THRESHOLD"

#!/usr/bin/env bash
# Check the library itself, including pooled Rust literals and every universal Mach-O slice.
set -euo pipefail
export LC_ALL=C

usage() {
	printf 'usage: %s --kind capture|net <lib> [--on]\n' "$0" >&2
	exit 2
}

[[ $# = 3 || $# = 4 ]] || usage
[[ $1 = --kind && ${4---on} = --on ]] || usage
kind=$2
lib=$3
[[ -f $lib && -r $lib ]] || { printf 'Cannot read library: %s\n' "$lib" >&2; exit 2; }

case $kind in
capture)
	required=(GRC_EVIDENCE_DIR live-token live-track-)
	retained=(derived-calibration.json)
	dev_present=result.json
	forbidden=(
		GRC_HOOK_LOG GRC_ITEM_META_LOG GRC_VALIDATION_LOG GRC_VALIDATION_LOG_SABOTAGE
		GRC_LATENCY_TRACE GRC_LIVE_TAP_DIR GRC_PERF_TIMELINE_MAX_BYTES
		GRC_TEST_MEMORY_ACCOUNTING GRC_TEST_MEMORY_PHASE GRC_TEST_EVICT_RSS
		GRC_AUDIO_TEST_ASSETS GRC_AUDIO_TEST_VARIANT_DIR GRC_AUDIO_TEST_BENCH_VOICES
		GRC_AUDIO_TEST_BENCH_VALIDATE
		result.json calibration-check.json fingerprint.json registry.json
		counters.json perf.json perf-timeline.jsonl live.json live-carriers.json
		live-tracks.json live-audio.json live-summary.json item-meta.json v2_sweep_p95_ns root.json
		reload.json warm.json refusals.json canvas-texture-resolver.json at-rest.json
		disarm.json texture-cache.json teardown.json headless-texture-release.json
		canvas-texture-shim.json hold.json evict.json capture-api.json armed.marker
		hints.jsonl swap-cycle.jsonl resources.jsonl
		.malloc.xml .smaps /proc/self/smaps_rollup
		audio-probe.json audio-commands.jsonl voice-clock-round.json audio-messages.jsonl
		reader-after-release.json reader-delay-arm- admission-texture-hot.json
		admission-adopted-code.txt
		GRC_ADOPT_FAULT GRC_API_FAULT GRC_AT_REST_FAULT GRC_HEADLESS_TEXTURE_RELEASE_FAULT
		GRC_PLATFORM_FAULT GRC_REARM_FAULT GRC_SHADER_CLOCK_FAULT GRC_STANDBY_FAULT
		GRC_TEXTURE_ENCODE_FAULT GRC_TEXTURE_WORKER_FAULT
		GRC_SABOTAGE GRC_SABOTAGE_FRAME GRC_SABOTAGE_OP GRC_CTRES_SABOTAGE GRC_HC_SABOTAGE
		GRC_HINT_SABOTAGE GRC_ITEM_META_SABOTAGE GRC_VIEWPORT_SABOTAGE
		GRC_TEST_ALLOW_RD_READBACK GRC_TEST_NON2D_RID GRC_TEST_INFLIGHT_DELAY_MS
		GRC_TEST_INFLIGHT_SITE GRC_TEST_TRIM_AT_DISARM
		GRC_AUDIO_TEST_NO_END GRC_AUDIO_TEST_OGG_REMUX_FAIL
	)
	;;
net)
	required=(live-cert-sha256)
	retained=()
	dev_present=wt-audio.json
	forbidden=(wt-audio.json GRC_NET_DEBUG_STATS_MS GRC_NET_FAULT)
	;;
*) usage ;;
esac

for marker in "${forbidden[@]}"; do
	for keep in "${required[@]}" ${retained[@]+"${retained[@]}"}; do
		if [[ $keep = *"$marker"* ]]; then
			printf 'Forbidden %s marker %q overlaps retained marker %q\n' "$kind" "$marker" "$keep" >&2
			exit 2
		fi
	done
done

failed=0
has_marker() {
	local status=0
	grep -aFq -- "$1" "$lib" || status=$?
	if (( status > 1 )); then
		exit "$status"
	fi
	return "$status"
}
for marker in "${required[@]}"; do
	if ! has_marker "$marker"; then
		printf '%s: missing required %s marker %q\n' "$lib" "$kind" "$marker" >&2
		failed=1
	fi
done
if [[ $# = 3 ]]; then
	for marker in "${forbidden[@]}"; do
		if has_marker "$marker"; then
			printf '%s: found forbidden %s marker %q\n' "$lib" "$kind" "$marker" >&2
			failed=1
		fi
	done
elif ! has_marker "$dev_present"; then
	printf '%s: missing development %s marker %q\n' "$lib" "$kind" "$dev_present" >&2
	failed=1
fi

if [[ $kind = capture ]]; then
	source_dir="$(dirname -- "${BASH_SOURCE[0]}")/../capture/src"
	python3 -I - "$source_dir" "${forbidden[@]}" <<'PYTHON' || failed=1
from pathlib import Path
import re
import sys

source_dir = Path(sys.argv[1])
sources = sorted((*source_dir.glob("*.cpp"), *source_dir.glob("*.h")))
if not (source_dir / "entry.cpp").is_file():
    sys.exit(f"Capture source tree is missing: {source_dir}")

# Strip comments and literals while preserving line offsets for the guard diagnostic.
ignored = re.compile(
    r'''//[^\n]*|/\*.*?\*/|R"(?P<delimiter>[^\s()\\]{0,16})\(.*?\)(?P=delimiter)"'''
    r"""|"(?:\\.|[^"\\\n])*"|(?<!\w)'(?:\\.|[^'\\\n])*'""",
    re.DOTALL,
)
code = {}
knobs = set()
for path in sources:
    source = path.read_text()
    knobs.update(match[0][1:-1] for match in ignored.finditer(source)
                 if re.fullmatch(r'"GRC_[A-Z0-9_]+"', match[0]))
    code[path] = ignored.sub(lambda match: re.sub(r"[^\n]", " ", match[0]), source)
forbidden = set(sys.argv[2:])
for knob in sorted(knobs - forbidden):
    for marker in sorted(forbidden):
        if marker in knob:
            sys.exit(f"Forbidden capture marker {marker!r} overlaps retained knob {knob!r}")
histograms = set(re.findall(r"\bHistogram\s+(\w+)\s*(?:\[|[;{=])", "\n".join(code.values())))
histogram_add = re.compile(r"\b(\w+)\s*(?:\[[^\]\n]+\])?\s*(?:\.|->)\s*add\s*\(")
# The entry sources and their shared header contain the evidence writers.
evidence_emit = re.compile(r"\bemit(?:_load)?\s*\(")
directive = re.compile(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)")
failed = False
for path, source in code.items():
    guarded = []
    checked_calls = [match.start() for match in histogram_add.finditer(source)
                     if match[1] in histograms]
    if path.name in ("entry.cpp", "entry_internal.h") or path.match("entry_*.cpp"):
        checked_calls.extend(match.start() for match in evidence_emit.finditer(source))
    checked_lines = {source.count("\n", 0, offset) + 1 for offset in checked_calls}
    for line_number, line in enumerate(source.splitlines(), 1):
        if match := directive.match(line):
            op, condition = match.groups()
            if op in ("if", "ifdef", "ifndef"):
                guarded.append(op == "if" and condition.strip() == "SCENEWIRE_DEV_PATHS")
            elif op == "endif":
                guarded.pop()
            else:
                guarded[-1] = False
        elif line_number in checked_lines and not any(guarded):
            print(f"{path}:{line_number}: evidence or histogram call outside #if SCENEWIRE_DEV_PATHS",
                  file=sys.stderr)
            failed = True
sys.exit(failed)
PYTHON
fi

if (( failed != 0 )); then
	exit 1
fi
printf '%s: %s development-path checks passed\n' "$lib" "$kind"

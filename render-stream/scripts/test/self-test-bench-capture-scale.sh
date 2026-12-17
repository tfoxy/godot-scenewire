#!/usr/bin/env bash
# Pure self-test of bench-capture-scale.sh (P3-CAP): its summary and verdict logic on synthetic legs
# (lib/bench-capture-scale.py self-test), its fixture environment and its argument refusals.
set -uo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
B="$SCRIPT_DIR/bench-capture-scale.sh"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
pass=0 fail=0
check() { # name cmd...
	local n="$1" && shift
	if "$@" >/dev/null 2>&1; then pass=$((pass + 1)) && echo "ok   $n"; else fail=$((fail + 1)) && echo "FAIL $n"; fi
}
python3 "$SCRIPT_DIR/lib/bench-capture-scale.py" self-test >"$T/py.log" 2>&1 && { pass=$((pass + 1)) && echo "ok   bench-capture-scale.py self-test"; } ||
	{ fail=$((fail + 1)) && echo "FAIL bench-capture-scale.py self-test" && tail -3 "$T/py.log"; }
refuses() { # expected-exit cmd...
	local want="$1" && shift
	"$@" >/dev/null 2>&1
	[ "$?" = "$want" ]
}
check "no --extension: exit 2" refuses 2 bash "$B" --out "$T/a"
check "an unknown argument: exit 2" refuses 2 bash "$B" --bogus
check "a bad --mode: exit 2" refuses 2 bash "$B" --extension "$B" --binary /bin/true --mode wire --out "$T/b"
check "no template: exit 2" refuses 2 bash "$B" --extension "$B" --binary "$T/none" --out "$T/c"

source "$SCRIPT_DIR/lib/capture-scale-env.sh"
check_env() {
	local armed="$1" mode="$2" assertion="$3"
	shift 3
	local -a fixture_env
	capture_scale_env fixture_env "$T/leg" "$armed" "$mode" 241 /fixture/capture.gdextension /fixture/cal.json 12345 "$@"
	env -i "${fixture_env[@]}" bash -c '
		set -u
		[[ "$RS_FIXTURE_QUIT_FRAME" = 241 && "$RS_SCALE_REPORT" = "$1/scale-report.json" ]] || exit 1
		eval "$2"
	' bash "$T/leg" "$assertion"
}
check "unarmed environment has no capture settings" check_env 0 file '
	[[ "$RS_FIXTURE_ARM" = born && -z "${!GRC_*}" && -z "${!RS_SCALE_NODE*}" ]]
'
check "armed file environment has the file sink and store" check_env 1 file '
	[[ "$RS_FIXTURE_ARM" = born && ! -v RS_FIXTURE_ARM_FRAME && ! -v GRC_ADOPT_FRAME_BUDGET_US &&
		! -v RS_SCALE_NODES && ! -v RS_SCALE_NODE_MATERIALS && ! -v RS_SCALE_REDRAWS && ! -v RS_SCALE_PARAMS &&
		"$GRC_EXTENSION" = /fixture/capture.gdextension && "$GRC_CALIBRATION" = /fixture/cal.json &&
		"$GRC_MODE" = arm && "$GRC_EVIDENCE_DIR" = "$1/evidence" && "$GRC_STREAM_VERSION" = 24 &&
		"$GRC_ADOPT" = arm && "$GRC_UNKNOWN_ITEM" = skip && "$GRC_TEXTURE_DECODE" = engine &&
		"$GRC_TEXTURE_WORKERS" = 2 && "$GRC_ROOT_SIZE" = presentation:1920x1080 &&
		"$GRC_STREAM_PATCH_OUT" = "$1/recording-patch.rs24" && "$GRC_RESOURCE_STORE_DIR" = "$1/store" &&
		! -v GRC_LIVE_LISTEN ]]
'
check "armed live environment has a listener and no file sink" check_env 1 live '
	[[ "$RS_FIXTURE_ARM" = born && "$GRC_MODE" = arm && "$GRC_LIVE_LISTEN" = 127.0.0.1:12345 &&
		! -v GRC_STREAM_PATCH_OUT && ! -v GRC_RESOURCE_STORE_DIR ]]
'
check "armed overrides win over defaults" check_env 1 file '
	[[ "$GRC_TEXTURE_WORKERS" = sync && "$GRC_RESOURCE_STORE_DIR" = "/store with spaces" ]]
' GRC_TEXTURE_WORKERS=sync "GRC_RESOURCE_STORE_DIR=/store with spaces"
check "late-arm overrides set the adoption fixture environment" check_env 1 file '
	[[ "$RS_FIXTURE_ARM" = late && "$RS_FIXTURE_ARM_FRAME" = 12 && "$RS_SCALE_NODES" = 10 &&
		"$RS_SCALE_REDRAWS" = 20 && "$RS_SCALE_NODE_MATERIALS" = 4 && "$RS_SCALE_PARAMS" = 8 &&
		"$GRC_ADOPT_FRAME_BUDGET_US" = 1000000 && "$GRC_ADOPT" = arm && "$GRC_TEXTURE_WORKERS" = sync ]]
' RS_FIXTURE_ARM=late RS_FIXTURE_ARM_FRAME=12 RS_SCALE_NODES=10 RS_SCALE_REDRAWS=20 \
	RS_SCALE_NODE_MATERIALS=4 RS_SCALE_PARAMS=8 GRC_ADOPT_FRAME_BUDGET_US=1000000 GRC_TEXTURE_WORKERS=sync
check "unarmed also gets overrides" check_env 0 file '
	[[ "$RS_SCALE_RESOURCE_CHURN" = 1 && "$GRC_TEXTURE_WORKERS" = sync ]]
' RS_SCALE_RESOURCE_CHURN=1 GRC_TEXTURE_WORKERS=sync
echo "self-test-bench-capture-scale: $pass passed, $fail failed"
[ "$fail" = 0 ]

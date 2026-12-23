#!/usr/bin/env bash
# self-test-evidence-out.sh -- lib/evidence-out.sh: where a run without --out writes. Pure: the mount and
# the free space are stubs on PATH, quiet approval is a stub beside a copy of the helper.
set -uo pipefail
SCRIPTS="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
fail=0
check() { # <what> <expected> <actual>
	if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1: expected '$2', got '$3'" && fail=1; fi
}

mkdir -p "$T/lib" "$T/bin" "$T/repo" "$T/home" "$T/vol" "$T/empty"
cp "$SCRIPTS/lib/evidence-out.sh" "$T/lib/"
echo 'quiet_approved() { [ "${APPROVED:-0}" = 1 ]; }' >"$T/lib/quiet.sh"
printf '#!/bin/sh\nfor last; do :; done\n[ "$last" = "%s" ]\n' "$T/vol" >"$T/bin/mountpoint"
printf '#!/bin/sh\necho Avail\necho "${FREE:-9000000000}"\n' >"$T/bin/df"
chmod +x "$T/bin/"*

# run <NAME=value...> -- <gate> [group...]: prints "<status> <where> <routed>".
run() {
	local -a env=(HOME="$T/home" PATH="$T/bin:$PATH")
	while [ "$1" != -- ]; do env+=("$1") && shift; done
	shift
	rm -rf "$T/repo/artifacts"
	env -u XDG_CONFIG_HOME -u GSW_EVIDENCE_ROOT -u GSW_EVIDENCE_ROUTED -u GSW_EVIDENCE_MIN_FREE_GB \
		-u RS_SKIP_TIMING_GROUPS "${env[@]}" bash -euo pipefail -c '
		REPO_ROOT="$1/repo"; OUT=""; shift
		source "$REPO_ROOT/../lib/evidence-out.sh"
		rc=0; evidence_default_out test "$@" 2>"$REPO_ROOT/../err" || rc=$?
		case "$OUT" in "$REPO_ROOT"/artifacts/render-stream/*) w=checkout ;; *) w=volume ;; esac
		echo "$rc $w ${GSW_EVIDENCE_ROUTED:-0}"; echo "$OUT" >"$REPO_ROOT/../out"' _ "$T" "$@"
}
vol=(GSW_EVIDENCE_ROOT="$T/vol")

check "no setting: the checkout" "0 checkout 0" "$(run -- gate2 g2a)"
check "a mounted volume takes a run" "0 volume 1" "$(run "${vol[@]}" -- gate2 g2a)"
out="$(cat "$T/out")"
check "its directory exists" yes "$([ -d "$out" ] && echo yes)"
check "the default path links to it" "$out" "$(readlink "$T"/repo/artifacts/render-stream/gate2/*)"
check "an empty variable turns it off" "0 checkout 0" "$(run GSW_EVIDENCE_ROOT= -- gate2 g2a)"

mkdir -p "$T/home/.config/godot-scenewire"
echo "$T/vol" >"$T/home/.config/godot-scenewire/evidence-root"
check "the per-user file sets it" "0 volume 1" "$(run -- gate0)"
check "the variable wins over the file" "0 checkout 0" "$(run GSW_EVIDENCE_ROOT= -- gate0)"
rm -r "$T/home/.config"

check "unmounted: refused" "2 checkout 0" "$(run GSW_EVIDENCE_ROOT="$T/empty" -- gate2 g2a)"
check "unmounted: says so" 1 "$(grep -c 'not mounted at' "$T/err")"
check "unmounted: nothing written beneath" "" "$(ls -A "$T/empty")"
check "a relative root: refused" "2 checkout 0" "$(run GSW_EVIDENCE_ROOT=vol -- gate2 g2a)"
rm -rf "$T/vol/render-stream"
check "under 3 GB free: refused" "2 checkout 0" "$(run "${vol[@]}" FREE=2999999999 -- gate2 g2a)"
check "full: says so" 1 "$(grep -c 'has 2 GB free and a run needs 3 GB' "$T/err")"
check "full: nothing written" "" "$(ls -A "$T/vol")"
check "exactly 3 GB free: allowed" "0 volume 1" "$(run "${vol[@]}" FREE=3000000000 -- gate2 g2a)"
check "a lower limit" "0 volume 1" "$(run "${vol[@]}" FREE=1000000000 GSW_EVIDENCE_MIN_FREE_GB=1 -- gate2 g2a)"

for case in "gate1 g1a g1c" "gate6 g6a g6c" "gate6 g6p" "gate8 g8t" "gate8 g8a" "gate8 g8id14" "gate8 g8htr" "gate8 g8sw"; do
	# shellcheck disable=SC2086
	check "$case with approved quiet time: the checkout" "0 checkout 0" "$(run "${vol[@]}" APPROVED=1 -- $case)"
	# shellcheck disable=SC2086
	check "$case without it: the volume" "0 volume 1" "$(run "${vol[@]}" -- $case)"
done
check "correctness groups with approval: the volume" "0 volume 1" "$(run "${vol[@]}" APPROVED=1 -- gate6 g6a g6l)"
check "timing skipped on this runner: the volume" "0 volume 1" \
	"$(run "${vol[@]}" APPROVED=1 RS_SKIP_TIMING_GROUPS=1 -- gate6 g6c)"

# The timing groups above are the ones the runners bracket: a new one must be added to evidence_timing.
declared="$(grep -hoE '(legs_skip_group|timing_leg) "?[a-z][a-z0-9-]*' "$SCRIPTS"/run-gate*.sh | awk '{print $2}' | tr -d '"' | sort -u | tr '\n' ' ')"
check "the runners' timing legs are the known ones" \
	"decode-cost g1c-rate g1d g2c-pins g55f g5f g8a-registry-cost- g8a-validation-log-cost- g8htr-cost- g8sw-cycle-control g8sw-cycle-swap g8t-decode-cost-capture g8t-decode-cost-oracle g8t-decode-cost-workers htr-cost id-cost registry-cost swap-cycle validation-log-cost " \
	"$declared"

# lib/legs.sh: on the volume a timing group is not run even with approval, and a timing leg is refused.
legs() { # <routed> <command>
	GSW_EVIDENCE_ROUTED="$1" RS_QUIET_LOCK_DIR="$T/lock" bash -c '
		OUT="$1/legs"; LEGS_LOG=test; mkdir -p "$OUT"; source "$2/lib/legs.sh"; quiet_approved() { return 0; }
		quiet_acquire() { echo "acquired $1"; }; eval "$3"' _ "$T" "$SCRIPTS" "$2" 2>/dev/null
}
check "routed: a timing group is skipped" skipped "$(legs 1 'legs_skip_group g1c-rate && echo skipped')"
check "routed: a paced shared group runs" runs "$(legs 1 'legs_skip_group g1d || echo runs')"
check "not routed: a timing group runs" runs "$(legs 0 'legs_skip_group g1c-rate || echo runs')"
check "routed: a timing leg is refused" "" "$(legs 1 'timing_leg_begin x; echo went on')"
check "not routed: a timing leg opens" "acquired exclusive" "$(legs 0 'timing_leg_begin x')"

# validate-increment.sh, with stub runners: a routed sweep, an explicit --out and an unmounted volume.
validate() { # <NAME=value...> -- <args...>
	local -a env=(HOME="$T/home" PATH="$T/bin:$PATH" RS_VALIDATE_STUB="$T/stub.sh" RS_QUIET_LOCK_DIR="$T/lock")
	while [ "$1" != -- ]; do env+=("$1") && shift; done
	shift
	env -u XDG_CONFIG_HOME -u RS_SKIP_TIMING_GROUPS "${env[@]}" bash "$SCRIPTS/validate-increment.sh" "$@" \
		--paths render-stream/scripts/check-gate2.ts --only native-rust-gate2 >"$T/validate.log" 2>&1
	echo $?
}
printf 'mkdir -p "$RS_VALIDATE_DIR/run"\necho "{\\"pass\\": true, \\"checks\\": []}" >"$RS_VALIDATE_DIR/run/result.json"\necho "${GSW_EVIDENCE_ROUTED:-0}" >"$RS_VALIDATE_DIR/routed"\n' >"$T/stub.sh"
rm -rf "$T/vol/render-stream"
check "validate: a routed run passes" 0 "$(validate "${vol[@]}" --)"
sweep="$(ls -d "$T"/vol/render-stream/validate/*/ 2>/dev/null | head -1)"
check "validate: plan, summary and run are on the volume" 3 \
	"$(ls "$sweep"plan.json "$sweep"validate-summary.json "$sweep"native-rust-gate2/run/result.json 2>/dev/null | wc -l)"
check "validate: its runners know" 1 "$(cat "$sweep"native-rust-gate2/routed 2>/dev/null)"
link="$(find "$SCRIPTS/../../artifacts/render-stream/validate" -maxdepth 1 -lname "$T/vol/*" 2>/dev/null)"
check "validate: linked from the checkout" yes "$([ -n "$link" ] && echo yes)"
[ -z "$link" ] || rm -f "$link"
check "validate: an explicit --out is kept" 0 "$(validate "${vol[@]}" -- --out "$T/explicit")"
check "validate: written there, not routed" 0 "$(cat "$T/explicit/native-rust-gate2/routed" 2>/dev/null)"
check "validate: an unmounted volume stops it" 2 "$(validate GSW_EVIDENCE_ROOT="$T/empty" --)"
check "validate: before any run" "" "$(ls -A "$T/empty")$(grep -c 'rc=' "$T/validate.log" | grep -v '^0$')"

[ "$fail" = 0 ] && echo "self-test-evidence-out: ok" || echo "self-test-evidence-out: FAILED"
exit "$fail"

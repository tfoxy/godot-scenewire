#!/usr/bin/env bash
# Synthetic self-test for scripts/remote-validate.sh and scripts/remote-run-branch.sh. Nothing here
# touches the network or the real origin: a temporary clone pushes to a local bare repository, and
# a fake `gh` on PATH records every call, simulates the dispatch, a failed dispatch and a hung
# watch, and deletes refs in that bare repository.
set -uo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
ROOT="$PWD"

pass=0; fail=0
TMP="$(mktemp -d)" || { echo "mktemp failed" >&2; exit 1; }
trap 'rm -rf "$TMP"' EXIT
check() { # check <desc> <command...>
  local desc="$1"; shift
  if "$@" >/dev/null 2>&1; then pass=$((pass+1)); else fail=$((fail+1)); echo "FAIL  $desc" >&2; fi
}

BARE="$TMP/origin.git"; CLONE="$TMP/clone"; BIN="$TMP/bin"; export FAKE_GH_LOG="$TMP/gh.log" FAKE_BARE="$BARE"
mkdir -p "$BIN"
git init -q --bare -b main "$BARE"
git init -q -b main "$TMP/seed"
(
	cd "$TMP/seed" || exit 1
	git config user.email t@example.com && git config user.name t
	printf 'ign/\nartifacts/\n' >.gitignore
	echo one >a.txt && echo two >b.txt
	mkdir -p render-stream/scripts scripts
	cp "$ROOT/render-stream/scripts/smoke-map.json" "$ROOT/render-stream/scripts/remote-jobs.json" \
		"$ROOT/render-stream/scripts/run-gate7.sh" "$ROOT/render-stream/scripts/run-gate8.sh" render-stream/scripts/
	mkdir -p render-stream/scripts/lib && cp "$ROOT/render-stream/scripts/lib/remote-matrix.py" render-stream/scripts/lib/
	cp "$ROOT/scripts/remote-validate.sh" "$ROOT/scripts/remote-run-branch.sh" "$ROOT/scripts/check-public-tree.py" \
		"$ROOT/scripts/public-tree.conf" scripts/
	git add -A && git commit -qm seed && git remote add origin "$BARE" && git push -q origin main
)
git clone -q "$BARE" "$CLONE"
git -C "$CLONE" config user.email t@example.com && git -C "$CLONE" config user.name t

# ---- fake gh ---------------------------------------------------------------------------------------
cat >"$BIN/gh" <<'GH'
#!/usr/bin/env bash
echo "$*" >>"$FAKE_GH_LOG"
G="git --git-dir=$FAKE_BARE"
case "$1 $2" in
"workflow run")
	[ "${FAKE_GH_MODE:-ok}" = dispatch-fail ] && { echo "HTTP 422: no workflow" >&2; exit 1; }
	br=""; prev=""
	for a in "$@"; do [ "$prev" = --ref ] && br="$a"; prev="$a"; done
	$G ls-tree -r --name-only "refs/heads/$br" >"$FAKE_BARE/../snapshot-files.txt"
	$G for-each-ref --format='%(refname)' >"$FAKE_BARE/../refs-at-dispatch.txt"
	$G rev-parse "refs/heads/$br^" >"$FAKE_BARE/../snapshot-parent.txt"
	$G log -1 --format=%B "refs/heads/$br" >"$FAKE_BARE/../snapshot-msg.txt"
	;;
"run list")
	key="$(grep -o 'run_key=[^ ]*' "$FAKE_GH_LOG" | tail -1 | cut -d= -f2)"
	printf '[{"databaseId":4242,"displayTitle":"remote-validate %s","url":"https://example.invalid/runs/4242"}]\n' "$key"
	;;
"run watch")
	if [ "${FAKE_GH_MODE:-ok}" = hang ]; then touch "$FAKE_BARE/../watching"; exec sleep 120; fi
	[ "${FAKE_GH_MODE:-ok}" = watch-dies ] && { echo "HTTP 403: API rate limit exceeded" >&2; exit 1; }
	;;
"run view")
	echo "${FAKE_GH_STATUS:-completed}"
	;;
"run download")
	name=""; dir=""; prev=""
	for a in "$@"; do [ "$prev" = -n ] && name="$a"; [ "$prev" = -D ] && dir="$a"; prev="$a"; done
	mkdir -p "$dir"
	if [ "$name" = summary ]; then
		f="${FAKE_GH_FAILED:-0}"
		printf '{"schema":"render-stream-validate-summary/2","wall_s":1.0,"failed":%s,"runs":[{"id":"pure","phase":"setup","rc":"0","wall_s":1.0%s}],"remote":{"run_url":"u","setup_s":[3.0],"refused":[],"determinism":"%s"}}\n' "$f" "${FAKE_GH_SKIPPED:+,\"skipped_remote_groups\":[\"$FAKE_GH_SKIPPED\"]}" "${FAKE_GH_DET_REQ:-}" >"$dir/validate-summary.json"
        if [ -n "${FAKE_GH_SUMMARY_FILE:-}" ]; then
            cp "$FAKE_GH_SUMMARY_FILE" "$dir/validate-summary.json"
        fi
		[ -n "${FAKE_GH_DET:-}" ] && printf '{"ok":%s,"runs":4,"shots":{"agree":3,"total":3},"dumps":{"agree":2,"total":2},"cpu_models":{"x-det1x2":"AMD EPYC 9V45 96-Core Processor","x-det2x1":"INTEL(R) XEON(R) PLATINUM 8573C"}}\n' "$FAKE_GH_DET" >"$dir/determinism.json"
	else
		[ "${FAKE_GH_FAILED:-0}" = 1 ] && echo x >"$dir/pure-evidence.txt"
	fi
	;;
"run cancel") ;;
api*)
	if [ "$1 $2" = "api -X" ] && [ "$3" = DELETE ]; then
		ref="${4#*git/refs/}"
		$G rev-parse -q --verify "refs/$ref" >/dev/null || { echo "gh: Not Found (HTTP 404)" >&2; exit 1; }
		$G update-ref -d "refs/$ref"
	elif [[ "$2" == *matching-refs* ]]; then
		$G for-each-ref --format='%(refname)	%(objectname)' refs/heads/remote-run/
	elif [[ "$2" == */commits/* ]]; then
		$G log -1 --format=%cI "${2##*/}"
	fi
	;;
esac
exit 0
GH
chmod +x "$BIN/gh"

# ---- stub planner: a canned plan.json ---------------------------------------------------------------
cat >"$TMP/planner.sh" <<'PL'
#!/usr/bin/env bash
out=""; prev=""
for a in "$@"; do [ "$prev" = --out ] && out="$a"; prev="$a"; done
mkdir -p "$out"
cat >"$out/plan.json" <<'JSON'
{"runs":[
 {"id":"pure","kind":"pure","phase":"setup"},
 {"id":"cargo-rs-core","kind":"cargo","phase":"setup","crate":"x/rs-core"},
 {"id":"pnpm-test","kind":"pnpm-test","phase":"setup"},
 {"id":"lock-tests","kind":"lock-tests"},
 {"id":"native-rust-gate0","kind":"native","phase":"native","gate":"gate0"},
 {"id":"native-rust-gate1","kind":"native","phase":"native","gate":"gate1"},
 {"id":"native-rust-gate6","kind":"native","phase":"timing","gate":"gate6"},
 {"id":"g7-native","kind":"g7","phase":"g7","groups":["g7-1","g7-2"]},
 {"id":"g7live-native-timing","kind":"g7live","phase":"timing","groups":["g7-r","g7-p"]},
 {"id":"g7-future","kind":"g7","phase":"g7","groups":["g7-9"]},
 {"id":"device-probe","kind":"g7live","phase":"g7","groups":["device-probe"]},
 {"id":"g7x","kind":"g7x","phase":"timing","groups":["g7-bench"]}]}
JSON
PL
echo '{}' >"$TMP/dummy"

export PATH="$BIN:$PATH" RV_PLANNER="$TMP/planner.sh" RV_POLL_S=0.1 RV_FIND_TRIES=5
WRAP="$CLONE/scripts/remote-validate.sh"
remote_branches() { git --git-dir="$BARE" for-each-ref --format='%(refname)' refs/heads/remote-run/; }

# ---- refusals (dry run) -------------------------------------------------------------------------------
( cd "$CLONE" && bash "$WRAP" --dry-run ) >"$TMP/dry.out" 2>&1
check "dry run exits 0" grep -q 'dry run: would snapshot' "$TMP/dry.out"
check "remote-capable runs are pure, cargo-*, pnpm-test, the native gates and Gate 7 core checks only" grep -q 'remote runs: pure,cargo-rs-core,pnpm-test,native-rust-gate0,native-rust-gate1,g7-native$' "$TMP/dry.out"
check "a gate 7 timing run refused" grep -q 'refused g7live-native-timing: timing run' "$TMP/dry.out"
check "timing run refused" grep -q 'refused native-rust-gate6: timing run' "$TMP/dry.out"
check "lock-tests refused" grep -q 'refused lock-tests: lock self-tests' "$TMP/dry.out"
check "g7x refused" grep -q 'refused g7x:' "$TMP/dry.out"
check "device run refused" grep -q 'refused device-probe: device-related' "$TMP/dry.out"
check "not-yet-capable run refused with its reason" grep -q 'refused g7-future: not yet remote-capable' "$TMP/dry.out"
( cd "$CLONE" && bash "$WRAP" --dry-run --browser-renderer lavapipe ) >"$TMP/dry-br.out" 2>&1
check "--browser-renderer reaches the dispatch inputs" grep -q 'browser_renderer=lavapipe' "$TMP/dry-br.out"
( cd "$CLONE" && bash "$WRAP" --dry-run --browser-renderer nvidia ) >"$TMP/dry-br2.out" 2>&1
check "--browser-renderer refuses an unknown renderer (exit 2)" test "$?" = 2
check "--browser-renderer refuses swiftshader, dropped in R3 (exit 2)" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --browser-renderer swiftshader >/dev/null 2>&1; test \$? = 2"
check "--leg-shards refuses an unknown mode (exit 2)" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --leg-shards some >/dev/null 2>&1; test \$? = 2"
check "--leg-shards reaches the dispatch inputs; the dry run shows the matrix estimate" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --leg-shards off 2>&1 | grep -q 'leg_shards=off\$' && cd '$CLONE' && bash '$WRAP' --dry-run --leg-shards off 2>&1 | grep -q 'dry run: remote-matrix: [0-9]* jobs'"
check "the plan job's sparse checkout lists every file lib/remote-matrix.py reads" python3 - "$ROOT" <<'PY'
import json, re, sys
root = sys.argv[1]
wf = open(root + "/.github/workflows/remote-validate.yml").read()
block = wf[wf.index("  plan:"):wf.index("  validate:")]
need = {"render-stream/scripts/lib/remote-matrix.py", "render-stream/scripts/remote-jobs.json"}
need |= {s["groups"]["from"] for s in json.load(open(root + "/render-stream/scripts/remote-jobs.json"))["leg_shards"].values()}
sys.exit(0 if all(n in block for n in need) and "max-parallel: ${{ fromJSON(needs.plan.outputs.max_parallel) }}" in wf else 1)
PY
check "--determinism rejects a non-count" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --determinism 3,x >/dev/null 2>&1; test \$? = 2"
check "--determinism rejects a zero count" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --determinism 0 >/dev/null 2>&1; test \$? = 2"
check "--determinism is shown in the dry run's inputs" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --only native-rust-gate0 --determinism 3,1 2>&1 | grep -q 'runs=\[\"native-rust-gate0\"\] determinism=3,1\$'"
check "--only narrows the plan" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --only pure 2>&1 | grep -q 'remote runs: pure\$'"
check "--only an id the plan does not contain fails loudly (rc 2) and names it" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --only native-rust-gate9 >'$TMP/unplanned.out' 2>&1; test \$? = 2 && grep -q 'only native-rust-gate9: not in this plan' '$TMP/unplanned.out' && grep -q -- '--paths' '$TMP/unplanned.out' && grep -q -- '--milestone' '$TMP/unplanned.out'"
check "--only with one planned and one unplanned id still fails" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --only pure,nope >/dev/null 2>&1; test \$? = 2"
check "--toolchain-smoke plans exactly the toolchain-smoke run" bash -c "cd '$CLONE' && bash '$WRAP' --dry-run --toolchain-smoke 2>&1 | grep -q 'remote runs: toolchain-smoke\$'"
check "dry run pushed nothing" test -z "$(remote_branches)"

# ---- snapshot -------------------------------------------------------------------------------------------
cd "$CLONE" || exit 1
echo changed >a.txt; echo fresh >new.txt; mkdir -p ign; echo hidden >ign/x
git add b.txt 2>/dev/null; echo staged >>b.txt; git add b.txt # a staged change must not be committed to the branch
before_head="$(git rev-parse HEAD)"; before_branch="$(git rev-parse refs/heads/main)"
before_index="$(cksum <.git/index)"; before_status="$(git status --porcelain)"
: >"$FAKE_GH_LOG"
FAKE_GH_MODE=ok bash "$WRAP" --tier full >"$TMP/ok.out" 2>&1; rc=$?
check "a green remote run exits 0" test "$rc" = 0
check "HEAD unchanged" test "$(git rev-parse HEAD)" = "$before_head"
check "the branch ref unchanged" test "$(git rev-parse refs/heads/main)" = "$before_branch"
check "the real index file byte-identical" test "$(cksum <.git/index)" = "$before_index"
check "git status identical" test "$(git status --porcelain)" = "$before_status"
check "snapshot parent is HEAD" test "$(cat "$TMP/snapshot-parent.txt")" = "$before_head"
check "snapshot has the modified tracked file" grep -qx 'a.txt' "$TMP/snapshot-files.txt"
check "snapshot has the untracked file" grep -qx 'new.txt' "$TMP/snapshot-files.txt"
check "snapshot omits the ignored file" bash -c "! grep -q '^ign/' '$TMP/snapshot-files.txt'"
check "only main and the run branch exist on origin at dispatch" bash -c \
	"[ \"\$(grep -vc '^refs/heads/remote-run/wt-[0-9a-f]\{10\}-' '$TMP/refs-at-dispatch.txt')\" = 1 ] && grep -qx refs/heads/main '$TMP/refs-at-dispatch.txt'"
check "dispatch carried run_key, sha, base, tier and the run list" bash -c \
	"grep -q 'workflow run remote-validate.yml --ref remote-run/wt-' '$FAKE_GH_LOG' && grep -q 'run_key=rv-' '$FAKE_GH_LOG' && grep -q 'sha=' '$FAKE_GH_LOG' && grep -q 'base=' '$FAKE_GH_LOG' && grep -q 'tier=full' '$FAKE_GH_LOG' && grep -q 'runs=\[\"pure\", \"cargo-rs-core\", \"pnpm-test\", \"native-rust-gate0\", \"native-rust-gate1\", \"g7-native\"\]' '$FAKE_GH_LOG' && grep -q 'worktree=wt-[0-9a-f]\{10\} ' '$FAKE_GH_LOG'"
check "a plain dispatch carries no determinism input" bash -c "! grep -q 'determinism=' '$FAKE_GH_LOG'"
check "a plain dispatch carries no browser_renderer input (the workflow default)" bash -c "! grep -q 'browser_renderer=' '$FAKE_GH_LOG'"
check "a plain dispatch carries no leg_shards input (the workflow default, auto)" bash -c "! grep -q 'leg_shards=' '$FAKE_GH_LOG'"
check "a multi-group gate 7 run is dispatched with its groups (one job per group)" grep -qF 'run_groups={"g7-native": ["g7-1", "g7-2"]}' "$FAKE_GH_LOG"
check "nothing pushed or dispatched names the worktree" bash -c \
	"grep -q 'workflow run' '$FAKE_GH_LOG' && ! grep 'workflow run' '$FAKE_GH_LOG' | grep -q clone && grep -q '^remote-run snapshot wt-' '$TMP/snapshot-msg.txt' && ! grep -q clone '$TMP/snapshot-msg.txt'"
check "the summary landed under artifacts/render-stream/remote/" bash -c "ls '$CLONE'/artifacts/render-stream/remote/*/validate-summary.json"
check "the branch is deleted after a normal finish" test -z "$(remote_branches)"
check "the output names the results directory" grep -q 'results in .*artifacts/render-stream/remote/' "$TMP/ok.out"
check "the watch polls once a minute by default" grep -q 'run watch 4242 --interval 60' "$FAKE_GH_LOG"

: >"$FAKE_GH_LOG"
FAKE_GH_MODE=watch-dies FAKE_GH_STATUS=in_progress bash "$WRAP" >"$TMP/lost.out" 2>&1; rc=$?
check "a watcher that dies mid-run exits 4 (unjudged), not 1" test "$rc" = 4
check "a lost watch says how to collect the run" grep -q -- '--collect rv-' "$TMP/lost.out"
check "a lost watch never cancels the run" bash -c "! grep -q 'run cancel' '$FAKE_GH_LOG'"
check "a lost watch keeps the branch the run still uses" test -n "$(remote_branches)"
for b in $(remote_branches); do git --git-dir="$BARE" update-ref -d "$b"; done
FAKE_GH_MODE=watch-dies FAKE_GH_STATUS=completed bash "$WRAP" >"$TMP/lost-done.out" 2>&1; rc=$?
check "a watcher that dies after the run ended still downloads and judges it" bash -c "test $rc = 0 && grep -q 'results in ' '$TMP/lost-done.out'"
RV_WATCH_S=5 FAKE_GH_MODE=ok bash "$WRAP" >/dev/null 2>&1
check "RV_WATCH_S sets the watch interval" grep -q 'run watch 4242 --interval 5' "$FAKE_GH_LOG"

FAKE_GH_FAILED=1 FAKE_GH_MODE=ok bash "$WRAP" >"$TMP/red.out" 2>&1; rc=$?
check "a summary with failed > 0 exits non-zero" test "$rc" != 0
check "failing evidence is downloaded" bash -c "ls '$CLONE'/artifacts/render-stream/remote/*/failing-evidence/pure-evidence.txt"

FAKE_GH_MODE=ok FAKE_GH_SKIPPED=g1d bash "$WRAP" >"$TMP/skipped.out" 2>&1
check "skipped timing groups are printed with how to run them locally" grep -q 'skipped timing group g1d (pure), run it locally: bash render-stream/scripts/run-gate1.sh --legs g1a,g1d' "$TMP/skipped.out"

FAKE_GH_MODE=ok FAKE_GH_DET_REQ=3,1 FAKE_GH_DET=true bash "$WRAP" --only native-rust-gate0 --determinism 3,1 >"$TMP/det.out" 2>&1; rc=$?
check "an agreeing determinism run exits 0 and says so" bash -c "test $rc = 0 && grep -q 'determinism AGREES over 4 runs: 3/3 shots, 2/2 dumps' '$TMP/det.out'"
check "the determinism dispatch carries its repeat counts" grep -q 'determinism=3,1' "$FAKE_GH_LOG"
FAKE_GH_MODE=ok FAKE_GH_DET_REQ=3,1 FAKE_GH_DET=false bash "$WRAP" --only native-rust-gate0 --determinism 3,1 >"$TMP/det.out" 2>&1; rc=$?
check "a disagreeing determinism run exits non-zero" bash -c "test $rc != 0 && grep -q 'determinism DISAGREES' '$TMP/det.out'"
check "a disagreement across CPU vendors names the runner CPUs and says so (GRT6)" bash -c "grep -q 'runner CPUs: x-det1x2: AMD EPYC.*x-det2x1: INTEL' '$TMP/det.out' && grep -q 'different CPU vendors' '$TMP/det.out'"
FAKE_GH_MODE=ok FAKE_GH_DET_REQ=3,1 bash "$WRAP" --only native-rust-gate0 --determinism 3,1 >"$TMP/det.out" 2>&1; rc=$?
check "a requested determinism report that never came back exits non-zero" bash -c "test $rc != 0 && grep -q 'no determinism.json came back' '$TMP/det.out'"

# ---- the public-tree check runs before the --no-verify push --------------------------------------------
: >"$FAKE_GH_LOG"
mkdir -p docs && echo x >docs/x-handoff.md
FAKE_GH_MODE=ok bash "$WRAP" >"$TMP/ptc.out" 2>&1; rc=$?
check "a snapshot failing check-public-tree aborts with exit 2" test "$rc" = 2
check "…naming the denied file and saying nothing was pushed" bash -c "grep -q 'docs/x-handoff.md' '$TMP/ptc.out' && grep -q 'nothing was pushed' '$TMP/ptc.out'"
check "…and pushes and dispatches nothing" bash -c "[ -z \"\$(git --git-dir='$BARE' for-each-ref refs/heads/remote-run/)\" ] && ! grep -q 'workflow run' '$FAKE_GH_LOG'"
rm -rf docs

# ---- failed dispatch, SIGINT, SIGTERM ---------------------------------------------------------------------
FAKE_GH_MODE=dispatch-fail bash "$WRAP" >"$TMP/df.out" 2>&1; rc=$?
check "a failed dispatch exits non-zero" test "$rc" != 0
check "a failed dispatch deletes the branch" test -z "$(remote_branches)"
check "a failed dispatch never cancels (nothing to cancel)" bash -c "! grep -q 'run cancel' '$FAKE_GH_LOG' || ! tail -3 '$FAKE_GH_LOG' | grep -q 'run cancel'"

signal_case() { # signal_case SIGNAL
	local sig="$1"
	rm -f "$TMP/watching"; : >"$FAKE_GH_LOG"
	FAKE_GH_MODE=hang python3 - "$sig" "$TMP/watching" "$WRAP" "$CLONE" >"$TMP/sig-$sig.out" 2>&1 <<'PY'
import os, signal, subprocess, sys, time
sig, marker, wrap, cwd = sys.argv[1:5]
p = subprocess.Popen(["bash", wrap], cwd=cwd)
for _ in range(300):
    if os.path.exists(marker):
        break
    time.sleep(0.1)
else:
    p.kill(); sys.exit(3)
p.send_signal(getattr(signal, "SIG" + sig))
try:
    sys.exit(0 if p.wait(timeout=30) != 0 else 4)
except subprocess.TimeoutExpired:
    p.kill(); sys.exit(5)
PY
	return $?
}
signal_case INT; rc=$?
check "SIGINT during the wait: wrapper exits non-zero promptly" test "$rc" = 0
check "SIGINT cancels the run" grep -q 'run cancel 4242' "$FAKE_GH_LOG"
check "SIGINT deletes the branch" test -z "$(remote_branches)"
signal_case TERM; rc=$?
check "SIGTERM during the wait: wrapper exits non-zero promptly" test "$rc" = 0
check "SIGTERM cancels the run" grep -q 'run cancel 4242' "$FAKE_GH_LOG"
check "SIGTERM deletes the branch" test -z "$(remote_branches)"

# ---- --no-wait keeps the branch (the workflow deletes it) ------------------------------------------------------
FAKE_GH_MODE=ok bash "$WRAP" --no-wait >"$TMP/nw.out" 2>&1
check "--no-wait prints the collect command" grep -q 'collect with: scripts/remote-validate.sh --collect rv-' "$TMP/nw.out"
check "--no-wait leaves the run branch for the workflow's cleanup job" test -n "$(remote_branches)"
key="$(grep -o -- '--collect rv-[^ ]*' "$TMP/nw.out" | cut -d' ' -f2)"
FAKE_GH_MODE=ok bash "$WRAP" --collect "$key" >"$TMP/col.out" 2>&1; rc=$?
check "--collect downloads and judges the run" test "$rc" = 0
git push -q origin ":refs/heads/$(remote_branches | sed 's#refs/heads/##')" 2>/dev/null

# ---- macOS suspension reporting (simulated dispatch and collection) -----------------------------
check "wrapper reports both switch positions, collected suspensions and refuses an unreadable planner" python3 - "$ROOT" "$CLONE" "$TMP" <<'PYTEST'
import json, os, pathlib, re, subprocess, sys
root, clone, tmp = map(pathlib.Path, sys.argv[1:])
matrix = clone / "render-stream/scripts/lib/remote-matrix.py"
original = matrix.read_text()
planner = tmp / "macos-planner.sh"
planner.write_text((tmp / "planner.sh").read_text().replace(
    ' {"id":"pure","kind":"pure","phase":"setup"},',
    ' {"id":"macos","kind":"macos","phase":"setup"},\n'
    ' {"id":"rtc","kind":"rtc","phase":"setup"},\n'
    ' {"id":"pure","kind":"pure","phase":"setup"},'))
env = dict(os.environ, RV_PLANNER=str(planner))
wrapper = ["bash", str(clone / "scripts/remote-validate.sh")]
gh_log = pathlib.Path(os.environ["FAKE_GH_LOG"])
reason = "arm64 macOS runners suspended by the user on 2026-12-23"
names = {"macos": ["macos-arm64", "macos-off-arm64", "macos-live-arm64", "macos-swap-arm64",
                   "macos-equiv (arm64 comparison)"], "rtc": ["rtc-macos"]}

def run(*args, code=0, extra_env=None):
    result = subprocess.run(wrapper + list(args), cwd=clone, env=env | (extra_env or {}),
                            capture_output=True, text=True)
    assert result.returncode == code, result.stdout + result.stderr
    return result.stdout + result.stderr

def assert_report(output, enabled, requested, *, final=False):
    checks = [name for run_id in requested for name in names.get(run_id, [])] if not enabled else []
    lines = [line for line in output.splitlines() if "NOT RUN (suspended)" in line]
    assert len(lines) == len(checks), output
    assert all(any(name in line and reason in line for line in lines) for name in checks), output
    if final:
        count = len(requested)
        total = f"{count}/{count} runs pass"
        if checks:
            total += f", {len(checks)} suspended checks not run"
        assert total + ";" in output, output
    elif checks:
        assert "not run and not passed" in output, output
    else:
        assert "suspended checks not run" not in output, output

try:
    for enabled in (False, True):
        content, count = re.subn(r"^MACOS_ARM64 = (True|False)$", f"MACOS_ARM64 = {enabled}", original, flags=re.M)
        assert count == 1
        matrix.write_text(content)
        for requested in (["macos", "rtc"], ["macos"], ["rtc"], ["pure"]):
            output = run("--dry-run", "--only", ",".join(requested))
            assert_report(output, enabled, requested)
        requested = ["macos", "rtc"]
        suspended = {} if enabled else {run_id: [{"check": name, "reason": reason} for name in names[run_id]]
                                       for run_id in requested}
        summary_file = tmp / "macos-summary.json"
        summary_file.write_text(json.dumps({"runs": [
            {"id": run_id, "phase": "setup", "rc": "0", "wall_s": 1.0, **(
                {"suspended": suspended[run_id]} if run_id in suspended else {})} for run_id in requested],
            "failed": 0, "remote": {"suspended": suspended}}))
        summary_env = {"FAKE_GH_SUMMARY_FILE": str(summary_file)}
        dispatched = run("--only", "macos,rtc", extra_env=summary_env)
        before, final = dispatched.split("remote-validate: watching ", 1)
        assert_report(before, enabled, requested)
        assert_report(final, enabled, requested, final=True)
        key = re.findall(r"run_key=(rv-[^ ]+)", gh_log.read_text())[-1]
        # Collection uses the saved summary, even if the switch has since changed.
        matrix.write_text(re.sub(r"^MACOS_ARM64 = (True|False)$", f"MACOS_ARM64 = {not enabled}", content, flags=re.M))
        assert_report(run("--collect", key, extra_env=summary_env), enabled, requested, final=True)
    assert_report(run("--only", "pure"), False, ["pure"], final=True)
    for broken in (None, "raise RuntimeError('broken planner')\n"):
        if broken is None:
            matrix.unlink()
        else:
            matrix.write_text(broken)
        gh_log.write_text("")
        output = run("--only", "macos,rtc", code=2)
        assert "cannot determine suspended checks" in output, output
        assert "workflow run" not in gh_log.read_text()
        assert subprocess.check_output(["git", f"--git-dir={os.environ['FAKE_BARE']}", "for-each-ref",
                                        "refs/heads/remote-run/"], text=True) == ""
finally:
    matrix.write_text(original)
PYTEST

# ---- remote-run-branch.sh delete ----------------------------------------------------------------------------------------
RRB="$CLONE/scripts/remote-run-branch.sh"
git --git-dir="$BARE" tag lightweight main
git --git-dir="$BARE" update-ref refs/heads/remote-run/keep main
for bad in refs/heads/main refs/tags/lightweight refs/heads/remote-run refs/heads/remote-run/ \
	refs/heads/remote-run/../main refs/heads/remote-run/a/../../main heads/remote-run/keep \
	refs/heads/remote-run//keep refs/heads/remote-run/.hidden refs/heads/remote-runner/keep 'refs/heads/remote-run/k eep'; do
	bash "$RRB" delete "$bad" >/dev/null 2>&1; rc=$?
	check "delete refuses '$bad'" test "$rc" = 2
done
check "main and the tag survive the refusals" bash -c \
	"git --git-dir='$BARE' rev-parse -q --verify refs/heads/main && git --git-dir='$BARE' rev-parse -q --verify refs/tags/lightweight && git --git-dir='$BARE' rev-parse -q --verify refs/heads/remote-run/keep"
check "a missing ref counts as deleted (404)" bash "$RRB" delete refs/heads/remote-run/never-existed
check "a real run ref is deleted" bash -c "bash '$RRB' delete refs/heads/remote-run/keep && ! git --git-dir='$BARE' rev-parse -q --verify refs/heads/remote-run/keep"

# ---- janitor ----------------------------------------------------------------------------------------------------------------

oldc="$(cd "$TMP/seed" && GIT_COMMITTER_DATE="$(date -u -d '3 days ago' +%Y-%m-%dT%H:%M:%SZ)" git commit-tree 'HEAD^{tree}' -p HEAD -m old)"
newc="$(cd "$TMP/seed" && git commit-tree 'HEAD^{tree}' -p HEAD -m new)"
(cd "$TMP/seed" && git push -q "$BARE" "$oldc:refs/heads/remote-run/stale" "$newc:refs/heads/remote-run/fresh" \
	"$oldc:refs/heads/feature-old" "$oldc:refs/heads/remote-runner/old")
have() { git --git-dir="$BARE" rev-parse -q --verify "$1" >/dev/null; }
: >"$FAKE_GH_LOG"
bash "$RRB" janitor --dry-run >"$TMP/jd.out" 2>&1
check "janitor --dry-run names the stale ref" grep -q 'would delete refs/heads/remote-run/stale' "$TMP/jd.out"
check "janitor --dry-run deletes nothing" have refs/heads/remote-run/stale
bash "$RRB" janitor >"$TMP/j.out" 2>&1
check "janitor deletes a stale remote-run ref" bash -c "! git --git-dir='$BARE' rev-parse -q --verify refs/heads/remote-run/stale"
check "janitor keeps a fresh remote-run ref" have refs/heads/remote-run/fresh
check "janitor keeps a stale ref outside remote-run/" have refs/heads/feature-old
check "janitor keeps a lookalike prefix" have refs/heads/remote-runner/old
check "janitor keeps main" have refs/heads/main
# injected listing: stale entries outside remote-run/ in the input are skipped, --max-age-h applies
printf 'refs/heads/main\t2001-01-01T00:00:00Z\nrefs/tags/v1\t2001-01-01T00:00:00Z\nrefs/heads/remote-run/a\t2026-01-01T00:00:00Z\nrefs/heads/remote-run/b\t2026-01-01T10:00:00Z\n' >"$TMP/list.tsv"
git --git-dir="$BARE" update-ref refs/heads/remote-run/a main; git --git-dir="$BARE" update-ref refs/heads/remote-run/b main
RR_LIST_FILE="$TMP/list.tsv" RR_NOW="$(date -u -d 2026-01-01T12:00:00Z +%s)" bash "$RRB" janitor --max-age-h 5 >"$TMP/ji.out" 2>&1
check "injected listing: 12 h old ref deleted at 5 h" bash -c "! git --git-dir='$BARE' rev-parse -q --verify refs/heads/remote-run/a"
check "injected listing: 2 h old ref kept at 5 h" have refs/heads/remote-run/b
check "injected listing: main and tags never touched" bash -c "git --git-dir='$BARE' rev-parse -q --verify refs/heads/main && git --git-dir='$BARE' rev-parse -q --verify refs/tags/lightweight"

# ---- validate-summary.py --merge --------------------------------------------------------------------------------------------------
VS="$ROOT/render-stream/scripts/lib/validate-summary.py"
mkdir -p "$TMP/jobs/job-pure" "$TMP/jobs/job-cargo-a"
mk() { # mk <dir> <id> <phase> <rc> <setup_s>
	printf '{"schema":"render-stream-validate-summary/2","wall_s":%s,"runs":[{"id":"%s","phase":"%s","rc":"%s","wall_s":2.5,"lock_wait_s":0.0,"lock_hold_s":0.0,"lock":{},"lock_summaries":0,"skipped_by_tier":0,"unavailable":[],"failing":[]}],"phases":{},"milestone":null,"base":"abc","sabotage":{"run":false,"why":[]},"skipped_targets":7,"failed":0}\n' "2.5" "$2" "$3" "$4" >"$1/validate-summary.json"
	echo "$5" >"$1/setup_s"
}
mk "$TMP/jobs/job-pure" pure setup 0 41; mk "$TMP/jobs/job-cargo-a" cargo-a setup 1 55
echo '{"run_url":"https://x/runs/1","sha":"deadbeef","run_key":"rv-1","refused":[{"id":"g7x","reason":"r"}]}' >"$TMP/remote.json"
python3 "$VS" --merge --out "$TMP/merged" --expect pure,cargo-a,pnpm-test --remote-json "$TMP/remote.json" "$TMP/jobs"/*/ >"$TMP/merge.out" 2>&1; rc=$?
check "merge exits 1 when a run failed or is missing" test "$rc" = 1
check "merged summary: schema, 3 runs, failed 2 (cargo-a rc 1 + missing pnpm-test)" python3 - "$TMP/merged/validate-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s["schema"] == "render-stream-validate-summary/2"
assert [r["id"] for r in s["runs"]] == ["pure", "cargo-a", "pnpm-test"], [r["id"] for r in s["runs"]]
assert s["failed"] == 2 and s["base"] == "abc" and s["skipped_targets"] == 7
assert s["runs"][2]["rc"] == "missing"
assert s["phases"]["setup"]["runs"] == 2
r = s["remote"]
assert r["run_url"] == "https://x/runs/1" and r["sha"] == "deadbeef" and r["run_key"] == "rv-1"
assert sorted(r["setup_s"]) == [41.0, 55.0] and r["refused"][0]["id"] == "g7x"
PY
python3 "$VS" --merge --out "$TMP/merged2" --expect pure "$TMP/jobs/job-pure" >/dev/null 2>&1
check "an all-green merge exits 0 with failed 0" bash -c "[ \$? = 0 ] && python3 -c 'import json,sys; sys.exit(json.load(open(\"$TMP/merged2/validate-summary.json\"))[\"failed\"])'"

# a job whose validate-increment ran nothing (an --only id the plan did not reach: "0/0 pass") writes a
# summary with zero rows; the merge must still fail that expected run, never report a pass for it
mkdir -p "$TMP/jobs0/job-native"
printf '{"schema":"render-stream-validate-summary/2","wall_s":0.1,"runs":[],"phases":{},"milestone":null,"base":"abc","sabotage":{"run":false,"why":[]},"skipped_targets":9,"failed":0}\n' >"$TMP/jobs0/job-native/validate-summary.json"
python3 "$VS" --merge --out "$TMP/merged0" --expect native-rust-gate1 "$TMP/jobs0"/*/ >/dev/null 2>&1; rc=$?
check "a job that executed no run (0/0 pass) merges as a missing, failed run" bash -c "[ $rc = 1 ] && python3 - '$TMP/merged0/validate-summary.json' <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s['failed'] == 1 and s['runs'][0]['id'] == 'native-rust-gate1' and s['runs'][0]['rc'] == 'missing'
PY"
python3 "$VS" --merge --out "$TMP/merged00" --expect native-rust-gate1 >/dev/null 2>&1; rc=$?
check "no job summary at all (every job died) is still a failed run, never an empty pass" bash -c "[ $rc = 1 ]"

# A partial Windows row must never supply the plan metadata, even when it arrives first.
mkdir -p "$TMP/wjobs/win" "$TMP/wjobs/linux"
mk "$TMP/wjobs/win" windows setup 0 0
mk "$TMP/wjobs/linux" windows setup 0 1
python3 - "$TMP/wjobs/win/validate-summary.json" <<'PYTEST'
import json, sys
p = sys.argv[1]
s = json.load(open(p))
s.update(partial=True, base=None, milestone=None, sabotage=None, skipped_targets=0)
json.dump(s, open(p, "w"))
PYTEST
echo '{"shards":{"windows":2}}' >"$TMP/wjobs/remote.json"
python3 "$VS" --merge --out "$TMP/wmerged" --expect windows --remote-json "$TMP/wjobs/remote.json" \
    "$TMP/wjobs/win" "$TMP/wjobs/linux" >/dev/null 2>&1; rc=$?
check "Windows partial rows fold without replacing the full plan header" python3 - "$TMP/wmerged/validate-summary.json" "$rc" <<'PYTEST'
import json, sys
s = json.load(open(sys.argv[1]))
assert sys.argv[2] == "0" and s["failed"] == 0
assert s["base"] == "abc" and s["skipped_targets"] == 7
assert s["sabotage"] == {"run": False, "why": []}
assert "partial" not in s
assert len(s["runs"]) == 1 and len(s["runs"][0]["shards"]) == 2
PYTEST
python3 "$VS" --merge --out "$TMP/wmissing" --expect windows --remote-json "$TMP/wjobs/remote.json" \
    "$TMP/wjobs/linux" >/dev/null 2>&1; rc=$?
check "a missing hosted Windows job fails the combined windows row" python3 - "$TMP/wmissing/validate-summary.json" "$rc" <<'PYTEST'
import json, sys
s = json.load(open(sys.argv[1]))
assert sys.argv[2] == "1" and s["failed"] == 1 and s["runs"][0]["rc"] == "missing"
PYTEST
python3 "$VS" --merge --out "$TMP/wpartial" --expect windows --remote-json "$TMP/wjobs/remote.json" \
    "$TMP/wjobs/win" >/dev/null 2>&1; rc=$?
check "a lone partial summary supplies no plan header and fails the missing build shard" python3 - "$TMP/wpartial/validate-summary.json" "$rc" <<'PYTEST'
import json, sys
s = json.load(open(sys.argv[1]))
assert sys.argv[2] == "1" and s["base"] is None and s["sabotage"] is None
assert s["skipped_targets"] == 0 and s["runs"][0]["rc"] == "missing"
PYTEST

# Both switch positions come from the repository script, with no runtime override.
check "macOS switch: both plans, sparse cache planner, workflow runner resolution and shard merges" python3 - "$ROOT" "$TMP" <<'PYTEST'
import json, pathlib, re, subprocess, sys, yaml
root, tmp = map(pathlib.Path, sys.argv[1:])
source = root / "render-stream/scripts/lib/remote-matrix.py"
table = root / "render-stream/scripts/remote-jobs.json"
validate = yaml.safe_load((root / ".github/workflows/remote-validate.yml").read_text())["jobs"]
seed_workflow = yaml.safe_load((root / ".github/workflows/remote-cache-seed.yml").read_text())
seed = seed_workflow["jobs"]
reason = "arm64 macOS runners suspended by the user on 2026-12-23"
checks = {"macos": ["macos-arm64", "macos-off-arm64", "macos-live-arm64", "macos-swap-arm64", "macos-equiv (arm64 comparison)"],
          "rtc": ["rtc-macos"]}
expected_suspended = {run: [{"check": name, "reason": reason} for name in names] for run, names in checks.items()}
assert str(source.relative_to(root)) not in seed_workflow[True]["push"]["paths"]
for enabled in (False, True):
    directory = tmp / str(enabled)
    directory.mkdir()
    script = directory / source.name
    content, count = re.subn(r"^MACOS_ARM64 = (True|False)$", f"MACOS_ARM64 = {enabled}", source.read_text(), flags=re.M)
    assert count == 1
    script.write_text(content)
    command = [sys.executable, "-I", "-B", str(script)]
    planner = command + ["--table", str(table), "--repo", str(root)]
    runs = ["macos", "rtc", "windows"]
    plan = json.loads(subprocess.check_output(planner + ["--runs", json.dumps(runs)]))
    expected_matrix = ([{"runner": "macos-15", "arch": "arm64"}] if enabled else []) + [
        {"runner": "macos-15-intel", "arch": "x86_64"}]
    assert plan["shards"] == {"macos": 9 if enabled else 5, "rtc": 2 if enabled else 1, "windows": 5}
    assert plan["suspended"] == ({} if enabled else expected_suspended)
    for requested in (runs, ["macos"], ["rtc"], ["windows"], []):
        output = directory / "output"
        output.unlink(missing_ok=True)
        subprocess.run(planner + ["--runs", json.dumps(requested), "--github-output", str(output)], check=True)
        outputs = dict(line.split("=", 1) for line in output.read_text().splitlines())
        assert json.loads(outputs["macos_arm64"]) is enabled
        assert json.loads(outputs["macos_matrix"]) == expected_matrix
        expected = {k: v for k, v in expected_suspended.items() if k in requested and not enabled}
        assert json.loads(outputs["suspended"]) == expected
        report = subprocess.check_output(planner + ["--runs", json.dumps(requested), "--suspended"], text=True)
        assert len(report.splitlines()) == sum(map(len, expected.values()))
        assert all(row["check"] in report and row["reason"] in report for rows in expected.values() for row in rows)
    # The sparse checkout has only the copied script.
    output.unlink()
    subprocess.run(command + ["--macos-runners", "--github-output", str(output)], check=True)
    assert output.read_text().splitlines() == ["macos_matrix=" + json.dumps(expected_matrix)]
    for key in ("macos_arm64", "macos_matrix", "suspended"):
        assert validate["plan"]["outputs"][key] == "${{ steps.expand.outputs." + key + " }}"
    assert seed["plan-macos"]["if"] == "github.ref == 'refs/heads/main'"
    assert seed["plan-macos"]["runs-on"] == "ubuntu-24.04"
    assert "--macos-runners" in seed["plan-macos"]["steps"][-1]["run"]
    assert seed["plan-macos"]["steps"][0]["with"]["sparse-checkout"].strip() == str(source.relative_to(root))
    assert seed["seed-macos"]["needs"] == "plan-macos"
    for name in ("macos", "macos-live", "macos-swap", "rtc-macos"):
        assert "needs.plan.result == 'success'" in validate[name]["if"]
    assert "needs.plan.outputs.macos_arm64 == 'true'" in validate["rtc-macos"]["if"]
    for name in ("macos", "macos-live", "macos-swap"):
        assert validate[name]["strategy"]["matrix"]["include"] == "${{ fromJSON(needs.plan.outputs.macos_matrix) }}"
    assert seed["seed-macos"]["strategy"]["matrix"]["include"] == "${{ fromJSON(needs.plan-macos.outputs.macos_matrix) }}"
    # Resolve all runner expressions using the actual plan matrix, including the static jobs.
    for workflow in (validate, seed):
        arm64_jobs = []
        for name, job in workflow.items():
            runner = job["runs-on"]
            matrix = job.get("strategy", {}).get("matrix", {})
            include = matrix.get("include", [{}])
            if isinstance(include, str):
                output_key = re.fullmatch(r"\$\{\{ fromJSON\(needs\.[\w-]+\.outputs\.(\w+)\) \}\}", include)[1]
                include = expected_matrix if output_key == "macos_matrix" else plan["include"]
            if name == "rtc-macos" and not enabled:
                continue
            for row in include:
                resolved = row["runner"] if runner == "${{ matrix.runner }}" else runner
                assert "${{" not in resolved
                if resolved == "macos-15":
                    arm64_jobs.append(name)
        assert arm64_jobs == ((["rtc-macos", "macos", "macos-off", "macos-swap", "macos-live"] if workflow is validate else ["seed-macos"]) if enabled else [])
    download = next(s for s in validate["macos-equiv"]["steps"] if s.get("with", {}).get("name") == "job-macos-arm64")
    assert "needs.plan.outputs.macos_arm64 == 'true'" in download["if"]
    judge = next(s for s in validate["macos-equiv"]["steps"] if "lib/m-equiv.py" in s.get("run", ""))
    assert "--not-run arm64" in judge["run"]
    merge = next(s for s in validate["merge"]["steps"] if s.get("id") == "merge")
    assert merge["env"]["SUSPENDED"] == "${{ needs.plan.outputs.suspended }}"
    assert '"suspended": json.loads(os.environ["SUSPENDED"]' in merge["run"]
    # Check the expected count on every prefix of macOS shards, including none.
    for run_id in ("macos", "windows"):
        total = plan["shards"][run_id]
        remote = directory / "remote.json"
        remote.write_text(json.dumps(plan))
        jobs = []
        for n in range(total + 1):
            if n:
                job = directory / f"{run_id}-{n}"
                job.mkdir()
                row = {"id": run_id, "phase": "setup", "rc": "0", "wall_s": 2.5,
                       "lock_wait_s": 0, "lock_hold_s": 0, "lock": {}, "lock_summaries": 0,
                       "skipped_by_tier": 0, "unavailable": [], "failing": []}
                (job / "validate-summary.json").write_text(json.dumps({"runs": [row]}))
                jobs.append(str(job))
            out = directory / "merged"
            result = subprocess.run([sys.executable, str(root / "render-stream/scripts/lib/validate-summary.py"),
                "--merge", "--out", str(out), "--expect", run_id, "--remote-json", str(remote), *jobs],
                capture_output=True, text=True)
            missing = n < total
            assert result.returncode == int(missing), result.stdout + result.stderr
            summary = json.loads((out / "validate-summary.json").read_text())
            assert summary["failed"] == int(missing) and len(summary["runs"]) == 1
            row = summary["runs"][0]
            assert row["id"] == run_id and row["rc"] == ("missing" if missing else "0"), row
            assert len(row.get("shards", [])) == n
            assert summary["remote"]["shards"][run_id] == total
            assert summary["remote"]["suspended"] == plan["suspended"]
            assert row.get("suspended", []) == plan["suspended"].get(run_id, [])
            assert ("NOT RUN (suspended)" in result.stdout) == bool(row.get("suspended"))
PYTEST

# ---- pure shards: the fold in --merge ------------------------------------------------------------------------------------------------
mkdir -p "$TMP/sh"
mks() { # mks <dir> <rc> <wall> <failing-json> <lock-hold>
	mkdir -p "$1"
	printf '{"schema":"render-stream-validate-summary/2","wall_s":%s,"runs":[{"id":"pure","phase":"setup","rc":"%s","wall_s":%s,"lock_wait_s":0.0,"lock_hold_s":%s,"lock":{},"lock_summaries":0,"skipped_by_tier":0,"unavailable":[],"failing":%s}],"phases":{},"milestone":null,"base":"abc","sabotage":{"run":false,"why":[]},"skipped_targets":3,"failed":0}\n' "$3" "$2" "$3" "$5" "$4" >"$1/validate-summary.json"
}
mks "$TMP/sh/1" 0 100.5 '[]' 1; mks "$TMP/sh/2" 1 250.0 '["a"]' 2; mks "$TMP/sh/3" 0 180.0 '[]' 3; mks "$TMP/sh/4" 2 90.0 '["a","b"]' 4
echo '{"run_url":"u","sha":"s","run_key":"k","refused":[],"shards":{"pure":4}}' >"$TMP/sh/remote.json"
python3 "$VS" --merge --out "$TMP/shm" --expect pure --remote-json "$TMP/sh/remote.json" "$TMP/sh"/[1-4]/ >/dev/null 2>&1; rc=$?
check "four pure shards fold into ONE pure run: rc worst, wall max, failing union" python3 - "$TMP/shm/validate-summary.json" "$rc" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert sys.argv[2] == "1"
assert [r["id"] for r in s["runs"]] == ["pure"], s["runs"]
r = s["runs"][0]
assert r["rc"] == "2" and r["wall_s"] == 250.0 and r["failing"] == ["a", "b"], r
assert r["lock_hold_s"] == 10.0 and len(r["shards"]) == 4 and s["failed"] == 1
PY
mks "$TMP/sh/5" 0 10 '[]' 0
echo '{"shards":{"pure":4}}' >"$TMP/sh/remote2.json"
python3 "$VS" --merge --out "$TMP/shm2" --expect pure --remote-json "$TMP/sh/remote2.json" "$TMP/sh"/[1,3,5]/ >/dev/null 2>&1
check "a pure shard that never wrote a summary makes the folded rc missing" python3 - "$TMP/shm2/validate-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert [r["rc"] for r in s["runs"]] == ["missing"] and s["failed"] == 1, s["runs"]
PY
python3 "$VS" --merge --out "$TMP/shm3" --expect pure "$TMP/sh/1" "$TMP/sh/3" >/dev/null 2>&1
check "without a shard count the fold still leaves one pure row" python3 - "$TMP/shm3/validate-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert [r["id"] for r in s["runs"]] == ["pure"] and s["runs"][0]["rc"] == "0" and s["runs"][0]["wall_s"] == 180.0
PY

# ---- bench-instr: per-case counts ride on the row ---------------------------------------------------------------------------------
mkb() { # mkb <dir> <rc> <delta> : one bench-instr job whose row carries bench_instr
	mkdir -p "$1"
	python3 - "$1/validate-summary.json" "$2" "$3" <<'PY'
import json, sys
row = {"id": "bench-instr", "phase": "setup", "rc": sys.argv[2], "wall_s": 37.0, "lock_wait_s": 0.0, "lock_hold_s": 0.0, "lock": {},
       "lock_summaries": 0, "skipped_by_tier": 0, "unavailable": [], "failing": []}
if sys.argv[3] != "none":
    row["bench_instr"] = {"cpu_model": "AMD EPYC 7763", "baseline_cpu_model": "AMD EPYC 9V45",
                          "cases": [{"case": "g5-inline", "ir": 92908617, "baseline_ir": 92800000, "delta_pct": float(sys.argv[3]),
                                     "threshold_pct": 1.0, "status": "ok" if sys.argv[2] == "0" else "regression"}]}
json.dump({"schema": "render-stream-validate-summary/2", "wall_s": 37.0, "runs": [row], "phases": {}, "milestone": None, "base": "abc",
           "sabotage": {"run": False, "why": []}, "skipped_targets": 0, "failed": 0}, open(sys.argv[1], "w"))
PY
}
mkb "$TMP/bi/pass" 0 0.117; mkb "$TMP/bi/fail" 1 2.33; mkb "$TMP/bi/nocount" 3 none
mkdir -p "$TMP/bi/other"; mk "$TMP/bi/other" cargo-a setup 0 20
python3 "$VS" --merge --out "$TMP/bim" --expect bench-instr,cargo-a "$TMP/bi/pass" "$TMP/bi/other" >/dev/null 2>&1
check "merge carries bench_instr of a passing bench-instr row; other rows have no such key" python3 - "$TMP/bim/validate-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
r = {x["id"]: x for x in s["runs"]}
b = r["bench-instr"]["bench_instr"]
assert r["bench-instr"]["rc"] == "0" and b["cpu_model"] == "AMD EPYC 7763" and b["baseline_cpu_model"] == "AMD EPYC 9V45"
assert b["cases"][0] == {"case": "g5-inline", "ir": 92908617, "baseline_ir": 92800000, "delta_pct": 0.117, "threshold_pct": 1.0, "status": "ok"}
assert "bench_instr" not in r["cargo-a"]
PY
python3 "$VS" --merge --out "$TMP/bimf" --expect bench-instr "$TMP/bi/fail" >/dev/null 2>&1
check "merge carries bench_instr of a failing bench-instr row" python3 - "$TMP/bimf/validate-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert s["failed"] == 1 and s["runs"][0]["bench_instr"]["cases"][0]["status"] == "regression"
PY
python3 "$VS" --merge --out "$TMP/bimn" --expect bench-instr,pnpm-test "$TMP/bi/nocount" >/dev/null 2>&1
check "a row without counts and a missing-run row have no bench_instr key" python3 - "$TMP/bimn/validate-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert [r["id"] for r in s["runs"]] == ["bench-instr", "pnpm-test"] and s["failed"] == 2
assert all("bench_instr" not in r for r in s["runs"]) and s["runs"][1]["rc"] == "missing"
PY
mkb "$TMP/bi/rep1" 0 0.117; mkb "$TMP/bi/rep2" 0 0.118
python3 "$VS" --merge --out "$TMP/bimr" --expect bench-instr "$TMP/bi/rep1" "$TMP/bi/rep2" >/dev/null 2>&1
check "determinism repeats fold into one row keeping every repeat's cases in bench_instr.repeats" python3 - "$TMP/bimr/validate-summary.json" <<'PY'
import json, sys
s = json.load(open(sys.argv[1]))
assert len(s["runs"]) == 1
b = s["runs"][0]["bench_instr"]
assert [r["cases"][0]["delta_pct"] for r in b["repeats"]] == [0.117, 0.118] and all("cpu_model" in r for r in b["repeats"]) and b["cases"][0]["delta_pct"] == 0.117
PY
# collect_rows over a fake run dir (the write path, validate-increment.sh)
mkdir -p "$TMP/cr/bench-instr/run" "$TMP/cr/pure"
echo 0 >"$TMP/cr/bench-instr/rc"; echo 0 >"$TMP/cr/pure/rc"
python3 - "$TMP/cr" <<'PY'
import json, sys
d = sys.argv[1] + "/bench-instr/run"
json.dump({"schema": "render-stream-instr-result/1", "cpu_model": "EPYC", "baseline_cpu_model": "EPYC B", "checks": [
    {"id": "bench-instr-g3-inline", "passed": True, "status": "ok", "detail": "d", "ir": 10, "baseline_ir": 10, "delta_pct": 0.0, "threshold_pct": 1.0}]},
    open(d + "/result.json", "w"))
json.dump({"schema": "render-stream-instr-bench/1", "cpu_model": "EPYC"}, open(d + "/bench-instr.json", "w"))
json.dump({"runs": [{"id": "bench-instr", "phase": "setup"}, {"id": "pure", "phase": "setup"}]}, open(sys.argv[1] + "/plan.json", "w"))
PY
check "collect_rows adds bench_instr to the bench-instr row only" python3 - "$VS" "$TMP/cr" <<'PY'
import importlib.util, json, sys
sp = importlib.util.spec_from_file_location("vs", sys.argv[1]); vs = importlib.util.module_from_spec(sp); sp.loader.exec_module(vs)
rows, failed = vs.collect_rows(sys.argv[2], json.load(open(sys.argv[2] + "/plan.json")))
r = {x["id"]: x for x in rows}
assert failed == 0 and "bench_instr" not in r["pure"]
b = r["bench-instr"]["bench_instr"]
assert b["cpu_model"] == "EPYC" and b["baseline_cpu_model"] == "EPYC B" and b["cases"] == [
    {"case": "g3-inline", "ir": 10, "baseline_ir": 10, "delta_pct": 0.0, "threshold_pct": 1.0, "status": "ok"}], b
import shutil; shutil.rmtree(sys.argv[2] + "/bench-instr/run")
rows, _ = vs.collect_rows(sys.argv[2], json.load(open(sys.argv[2] + "/plan.json")))
assert "bench_instr" not in {x["id"]: x for x in rows}["bench-instr"]
PY

# ---- pure shards: the split ---------------------------------------------------------------------------------------------------------
PURE="$ROOT/render-stream/scripts/test/run-pure-self-tests.sh"
bash "$PURE" --list >"$TMP/all.txt"
check "--list names the whole suite when RS_PURE_SHARD is unset" test "$(wc -l <"$TMP/all.txt")" -gt 20
RS_PURE_SHARD= bash "$PURE" --list >"$TMP/empty.txt"
check "an empty RS_PURE_SHARD is the whole suite, byte for byte" cmp -s "$TMP/all.txt" "$TMP/empty.txt"
PARTS="$ROOT/render-stream/scripts/test/pure-shard-weights.json"
for n in 2 3 4 5 6 7; do
	: >"$TMP/cat$n.txt"
	for i in $(seq 1 "$n"); do RS_PURE_SHARD="$i/$n" bash "$PURE" --list >>"$TMP/cat$n.txt"; done
	check "shards 1..$n cover every test exactly once (a split test: each of its parts exactly once)" python3 -I - "$TMP/all.txt" "$TMP/cat$n.txt" "$PARTS" <<'PY'
import json, sys
whole = open(sys.argv[1]).read().split()
got = open(sys.argv[2]).read().split()
parts = json.load(open(sys.argv[3])).get("parts", {})
want = []
for t in whole:
    p = int(parts.get(t, 1))
    want += [t] if p <= 1 else [f"{t}@{k}of{p}" for k in range(1, p + 1)]
assert sorted(got) == sorted(want), sorted(set(got) ^ set(want))
assert len(got) == len(set(got))
PY
done
RS_PURE_SHARD=2/4 bash "$PURE" --list >"$TMP/s24a.txt"; RS_PURE_SHARD=2/4 bash "$PURE" --list >"$TMP/s24b.txt"
check "the split is deterministic" cmp -s "$TMP/s24a.txt" "$TMP/s24b.txt"
check "a bad shard spec is refused" bash -c "! RS_PURE_SHARD=5/4 bash '$PURE' --list >/dev/null 2>&1"
check "6 shards balance: the heaviest is within one unit of the mean" python3 -I - "$ROOT" <<'PY'
import importlib.util, json, subprocess, sys
d = sys.argv[1] + "/render-stream/scripts/test/"
spec = importlib.util.spec_from_file_location("ps", d + "pure-shard.py")
ps = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ps)
cfg = json.load(open(d + "pure-shard-weights.json"))
names = subprocess.run(["bash", d + "run-pure-self-tests.sh", "--list"], capture_output=True, text=True).stdout.split()
_, load = ps.shards(names, cfg["weights"], cfg["parts"], 6)
heaviest_unit = max(u[1] for u in ps.units(names, cfg["weights"], cfg["parts"]))
assert max(load) <= sum(load) / 6 + heaviest_unit, load
PY

# ---- workflows -----------------------------------------------------------------------------------------------------------------------
check "workflow YAML parses" python3 - "$ROOT" <<'PY'
import glob, sys
try:
    import yaml
except ImportError:
    sys.exit(0)
for f in glob.glob(sys.argv[1] + "/.github/workflows/*.yml") + glob.glob(sys.argv[1] + "/.github/actions/*/action.yml"):
    yaml.safe_load(open(f))
PY
check "the libc++ seed restores the default Linux tree its CTest reads" python3 - "$ROOT" <<'PYTEST'
import sys, yaml
from pathlib import Path
job = yaml.safe_load((Path(sys.argv[1]) / '.github/workflows/remote-cache-seed.yml').read_text())['jobs']['seed-libcxx']
assert job['needs'] == 'seed'
setup = next(s for s in job['steps'] if s.get('uses', '').endswith('rs-setup'))['with']
assert setup['capture-build'] == 'true' and setup['libcxx'] == 'true'
PYTEST

check "libcxx setup, flags, artifacts and watchdog are explicit" python3 - "$ROOT" <<'PYTEST'
import importlib.util, json, pathlib, sys, yaml
root = pathlib.Path(sys.argv[1])
w = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())
a = yaml.safe_load((root / '.github/actions/rs-setup/action.yml').read_text())
steps = w['jobs']['validate']['steps']
setup = next(s for s in steps if s.get('uses', '').endswith('rs-setup'))['with']
for key in ('libcxx', 'swrast', 'rs-core-ext', 'apt', 'godot', 'templates'):
    assert "matrix.id == 'libcxx-control'" in setup[key], key
for key in ('chromium', 'chromium-pinned', 'emsdk'):
    assert 'libcxx-control' not in setup[key], key
run = next(s for s in steps if 'RS_LEG_SHARDS' in s.get('env', {}))
for key in ('RS_LEG_SHARDS', 'RS_SKIP_TIMING_GROUPS'):
    assert "matrix.id == 'libcxx-control'" in run['env'][key], key
assert a['inputs']['libcxx']['default'] == 'false'
install = next(s for s in a['runs']['steps'] if s.get('name') == 'libcxx')
assert install['if'] == "inputs.libcxx == 'true'"
for package in ('clang-20', 'libc++-20-dev', 'libc++abi-20-dev'):
    assert package in install['run']
assert '24.04' in install['run'] and '_LIBCPP_VERSION' in install['run']
assert 'libcxx-provenance.json' in install['run']
trim = next(s for s in steps if s.get('name') == 'Trim artifact')['run']
assert 'run/libcxx-control.json' in trim and 'cp ' in trim
spec = importlib.util.spec_from_file_location('matrix', root / 'render-stream/scripts/lib/remote-matrix.py')
m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
jobs = m.expand(['libcxx-control'])['include']
assert len(jobs) == 1 and jobs[0]['id'] == 'libcxx-control' and jobs[0]['watchdog'] == '60', jobs
assert setup['capture-build'] == '${{ matrix.capture_build }}' and jobs[0]['capture_build'], jobs
PYTEST
check "libcxx trim preserves build diagnostics, provenance and gate log tails" python3 - "$ROOT" <<'PYTEST'
import json, os, pathlib, subprocess, sys, tempfile, yaml
root = pathlib.Path(sys.argv[1])
w = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())
trim = next(s for s in w['jobs']['validate']['steps'] if s.get('name') == 'Trim artifact')['run']
with tempfile.TemporaryDirectory() as tmp:
    p = pathlib.Path(tmp)
    run = p / 'v/libcxx-control/run'
    run.mkdir(parents=True)
    (run / 'build-libcxx.log').write_text('early error: compile failed\n' + 'build output\n' * 450)
    (run / 'provenance.json').write_text('{"compiler":"fixture"}\n')
    for label in ('gcc-a', 'libcxx', 'gcc-b'):
        for gate in ('gate0', 'gate1', 'gate2', 'gate8'):
            d = run / label / gate
            d.mkdir(parents=True)
            (d / 'tier-verdict.json').write_text('{"verdict":"fail"}\n')
            d.with_suffix('.log').write_text(''.join(f'runner line {i}\n' for i in range(450)))
    env = dict(os.environ, RUNNER_TEMP=tmp, ID='libcxx-control', LABEL='libcxx-control', LEGS='', GROUP='')
    subprocess.run(['bash', '-c', trim], cwd=root, env=env, capture_output=True, text=True, check=True, timeout=30)
    art = p / 'art'
    assert (art / 'build-libcxx.log').read_bytes() == (run / 'build-libcxx.log').read_bytes()
    assert (art / 'libcxx-provenance.json').read_bytes() == (run / 'provenance.json').read_bytes()
    for label in ('gcc-a', 'libcxx', 'gcc-b'):
        for gate in ('gate0', 'gate1', 'gate2', 'gate8'):
            d = art / 'libcxx-gates' / label / gate
            assert json.loads((d / 'tier-verdict.json').read_text()) == {'verdict': 'fail'}
            assert (d / 'runner.log').read_text().splitlines() == [f'runner line {i}' for i in range(50, 450)]
PYTEST
check "Windows swap shards hand evidence to one judge and preserve the windows report" python3 - "$ROOT" <<'PYTEST'
import re, runpy, sys, yaml
from collections import Counter
from pathlib import Path, PurePosixPath

root = Path(sys.argv[1])
jobs = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())['jobs']
driver = runpy.run_path(str(root / 'render-stream/scripts/lib/wswap-driver.py'))
shard, judge = (jobs[name] for name in ('windows-swap', 'windows-swap-judge'))
assert shard['strategy']['fail-fast'] is False
matrix = shard['strategy']['matrix']['include']
assert matrix == [
    {'shard': 1, 'legs': 'swap,control,sabotage-keep-served'},
    {'shard': 2, 'legs': 'warm-workers,sabotage-keep-listener'},
    {'shard': 3, 'legs': 'sabotage-keep-hub,sabotage-skip-mirror-reset'},
]
groups = [entry['legs'].split(',') for entry in matrix]
assert Counter(leg for group in groups for leg in group) == Counter(driver['LEGS'])
for group in groups:
    for colocated in driver['COLOCATED']:
        assert set(colocated).isdisjoint(group) or set(colocated).issubset(group), group
assert shard['name'] == 'windows-swap-${{ matrix.shard }}'
assert judge['if'] == shard['if'] == "${{ !cancelled() && contains(fromJSON(inputs.runs), 'windows') }}"
assert judge['runs-on'] == shard['runs-on'] == 'windows-latest'

def action(job, name):
    return [step for step in job['steps'] if step.get('uses', '').startswith(f'actions/{name}@')]

for job in (shard, judge):
    for step in job['steps']:
        if 'uses' in step and step['uses'] != './.github/actions/wait-wbundle':
            assert re.fullmatch(r'actions/[^@]+@[a-f0-9]{40}', step['uses']), step
    runner, = [step for step in job['steps'] if 'w-run.py --suite swap' in step.get('run', '')]
    assert runner['shell'] == 'pwsh'
    assert '--id windows --label windows-swap' in runner['run']
    assert runner['env']['WSWAP_REPO_ROOT'] == '${{ github.workspace }}'

shard_run, = [s for s in shard['steps'] if 'w-run.py --suite swap' in s.get('run', '')]
assert shard_run['env']['WSWAP_LEGS'] == '${{ matrix.legs }}'
assert '--legs "$env:WSWAP_LEGS"' in shard_run['run']
assert '--judge' not in shard_run['run']
shard_upload, = action(shard, 'upload-artifact')
assert shard_upload['if'] == 'always()'
assert shard_upload['with']['name'] == 'wswap-legs-${{ matrix.shard }}'
assert shard_upload['with']['path'] == '${{ runner.temp }}/art/artifacts/wswap'
assert shard_upload['with']['retention-days'] == 1

shard_inputs = [step for step in action(judge, 'download-artifact')
                if step['with']['name'] != '${{ steps.wait-wbundle.outputs.artifact }}']
assert [step['with']['name'] for step in shard_inputs] == [f"wswap-legs-{entry['shard']}" for entry in matrix]
for k, step in enumerate(shard_inputs, 1):
    assert step['continue-on-error'] is True
    assert step['with']['path'] == f'${{{{ runner.temp }}}}/wswap-legs-{k}'
judge_run, = [s for s in judge['steps'] if 'w-run.py --suite swap' in s.get('run', '')]
collect_logs, = [s for s in judge['steps'] if s.get('name') == 'Collect Windows swap shard logs']
assert all(judge['steps'].index(step) < judge['steps'].index(collect_logs) for step in shard_inputs)
assert judge['steps'].index(collect_logs) < judge['steps'].index(judge_run)
logs_script = collect_logs['run']
assert collect_logs['shell'] == 'pwsh'
assert f'foreach ($shard in 1..{len(matrix)})' in logs_script
shard_log = PurePosixPath('${{ runner.temp }}/art/artifacts/wswap/wswap.log')
downloaded_log = shard_log.relative_to(shard_upload['with']['path'])
assert f'"$env:RUNNER_TEMP/wswap-legs-$shard/{downloaded_log}"' in logs_script
assert 'Test-Path -LiteralPath $log -PathType Leaf' in logs_script
assert '$evidence = "$env:RUNNER_TEMP/art/evidence/windows-swap"' in logs_script
assert 'Copy-Item -LiteralPath $log -Destination "$evidence/shard-$shard-wswap.log"' in logs_script
assert judge_run['env']['WSWAP_SHARDS_RESULT'] == '${{ needs.windows-swap.result }}'
assert '--judge --shards-result "$env:WSWAP_SHARDS_RESULT" --from' in judge_run['run']
for k in range(1, len(matrix) + 1):
    assert f'"$env:RUNNER_TEMP/wswap-legs-{k}"' in judge_run['run']
judge_upload, = action(judge, 'upload-artifact')
assert judge_upload['if'] == 'always()' and judge_upload['with']['name'] == 'job-windows-swap'
assert [name for name, job in jobs.items()
        if any(s['with'].get('name') == 'job-windows-swap' for s in action(job, 'upload-artifact'))] == ['windows-swap-judge']
assert 'windows-swap-judge' in jobs['merge']['needs'] and 'windows-swap-judge' in jobs['cleanup']['needs']
assert any(step['with'].get('pattern') == 'job-*' for step in action(jobs['merge'], 'download-artifact'))
cleanup = next(step['run'] for step in jobs['cleanup']['steps'] if step.get('name') == 'Delete between-job artifacts')
assert '^wswap-legs-' in cleanup
PYTEST
check "macOS swap runs both native arches under the macos run and merges their summaries" python3 - "$ROOT/.github/workflows/remote-validate.yml" <<'PYTEST'
import sys, yaml
w = yaml.safe_load(open(sys.argv[1]))
j = w['jobs']['macos-swap']
assert j['needs'] == ['plan']
assert "contains(fromJSON(inputs.runs), 'macos')" in j['if']
assert j['runs-on'] == '${{ matrix.runner }}' and j['timeout-minutes'] <= 45 + 150
assert j['strategy']['fail-fast'] is False
assert j['strategy']['matrix']['include'] == '${{ fromJSON(needs.plan.outputs.macos_matrix) }}'
steps = j['steps']
assert any(s.get('uses', '').endswith('rs-setup') for s in steps)
assert any(s.get('with', {}).get('name') == 'mruntime' for s in steps)
run = next(s for s in steps if '--phase runtime' in s.get('run', ''))
assert '--suite swap' in run['run']
assert run['env']['MACOS_ARCH'] == '${{ matrix.arch }}'
assert 'uname -m' in run['run'] and 'lib/m-run.py' in run['run']
assert '--runtime-bundle "$RUNNER_TEMP/mruntime"' in run['run']
artifact = next(s for s in steps if s.get('with', {}).get('name') == 'job-macos-swap-${{ matrix.arch }}')
assert artifact['if'] == 'always()' and artifact['with']['path'] == '${{ runner.temp }}/art'
assert 'macos-swap' in w['jobs']['merge']['needs']
prepare = '\n'.join(s.get('run', '') for s in w['jobs']['macos-bundle']['steps'])
assert 'lib/mswap-bundle.py --target macos --out "$RUNNER_TEMP/mruntime"' in prepare
assert 'scripts/m-swap-test.py' in prepare
PYTEST
check "macOS keeps the original job dependencies and m-run steps with compile counts" python3 - "$ROOT" <<'PYTEST'
import pathlib, re, sys, yaml
root = pathlib.Path(sys.argv[1])
workflow = (root / '.github/workflows/remote-validate.yml').read_text()
jobs = yaml.safe_load(workflow)['jobs']
guard = 'render-stream/scripts/lib/macos-restore-guard.sh'
assert not any(job.startswith('macos-build-') for job in jobs)
assert 'macos-build-' not in workflow and 'macos-capture-' not in workflow
assert guard not in workflow and not (root / guard).exists()
assert guard not in (root / 'render-stream/scripts/smoke-map.json').read_text()
for job_id, checks in (
    ('macos', ['m-build m-net-build']),
    ('macos-off', ['m-capture-dev-paths-off m-net-dev-paths-off']),
    ('macos-swap', ['m-build']),
):
    job = jobs[job_id]
    assert job['needs'] == ['plan']
    steps = job['steps']
    # Every m-run stage that compiles; the runtime phase builds nothing.
    builds = [i for i, step in enumerate(steps) if 'lib/m-run.py' in step.get('run', '')
              and '--phase runtime' not in step['run']]
    assert len(builds) == len(checks)
    for build, names in zip(builds, checks):
        counts = steps[build + 1]
        assert '!cancelled()' in counts['if'] and counts['continue-on-error'] is True
        assert counts['env']['MACOS_BUILD_CHECKS'] == names
        assert 'macos-compile:' in counts['run']

# Preserve the original steps verbatim, including flags, failure handling and order.
expected = r'''      - name: Native macOS capture, net and FMOD builds, tests and binary checks
        id: build
        # A failure is reported by the runtime step below, which then runs no check.
        continue-on-error: true
        env:
          MACOS_ARCH: ${{ matrix.arch }}
        run: |
          test "$(uname -m)" = "$MACOS_ARCH"
          python3 -I render-stream/scripts/lib/m-run.py --phase build --job-start "$MACOS_JOB_START" \
            --repo "$GITHUB_WORKSPACE" --out "$RUNNER_TEMP/art" --label "macos-$MACOS_ARCH"

      - name: macOS runtime, file sink and sabotage checks
        if: ${{ !cancelled() && (steps.build.outcome == 'failure' || steps.mruntime.outcome == 'success') }}
        env:
          MACOS_ARCH: ${{ matrix.arch }}
          MRUNTIME_WAITED: ${{ steps.wait-mruntime.outputs.waited }}
        run: |
          test "$(uname -m)" = "$MACOS_ARCH"
          python3 -I render-stream/scripts/lib/m-run.py --phase runtime ${MRUNTIME_WAITED:+--waited "$MRUNTIME_WAITED"} \
            --repo "$GITHUB_WORKSPACE" --out "$RUNNER_TEMP/art" --label "macos-$MACOS_ARCH" \
            --runtime-bundle "$RUNNER_TEMP/mruntime"

      - name: Build and scan macOS libraries with development paths disabled
        # A shard of the macos row of its own: its summary carries the OFF verdict under the same label.
        env:
          MACOS_ARCH: ${{ matrix.arch }}
        run: |
          test "$(uname -m)" = "$MACOS_ARCH"
          python3 -I render-stream/scripts/lib/m-run.py --suite dev-paths-off --repo "$GITHUB_WORKSPACE" \
            --out "$RUNNER_TEMP/art" --label "macos-$MACOS_ARCH"

      - name: Native macOS swap capture build
        id: build
        # A failure is reported by the runtime step below, which then runs no check.
        continue-on-error: true
        env:
          MACOS_ARCH: ${{ matrix.arch }}
        run: |
          test "$(uname -m)" = "$MACOS_ARCH"
          python3 -I -B render-stream/scripts/lib/m-run.py --suite swap --phase build \
            --job-start "$MACOS_JOB_START" --repo "$GITHUB_WORKSPACE" --out "$RUNNER_TEMP/art" \
            --label "macos-swap-$MACOS_ARCH"

      - name: Native macOS swap cycles
        if: ${{ !cancelled() && (steps.build.outcome == 'failure' || steps.mruntime.outcome == 'success') }}
        env:
          MACOS_ARCH: ${{ matrix.arch }}
          MRUNTIME_WAITED: ${{ steps.wait-mruntime.outputs.waited }}
        run: |
          test "$(uname -m)" = "$MACOS_ARCH"
          python3 -I -B render-stream/scripts/lib/m-run.py --suite swap --phase runtime ${MRUNTIME_WAITED:+--waited "$MRUNTIME_WAITED"} \
            --repo "$GITHUB_WORKSPACE" --out "$RUNNER_TEMP/art" \
            --label "macos-swap-$MACOS_ARCH" --runtime-bundle "$RUNNER_TEMP/mruntime"

'''
macos = workflow.split('\n  macos:\n', 1)[1].split('\n  macos-live:\n', 1)[0]
steps = re.findall(r'^      - .*?(?=^      - |\n  macos-swap:|\Z)', macos, re.M | re.S)
assert ''.join(step for step in steps if 'lib/m-run.py' in step) == expected
PYTEST
check "macOS native and swap jobs start after plan and wait for mruntime between their phases" \
    python3 - "$ROOT" "$TMP" <<'PYTEST'
import importlib.util, os, pathlib, stat, subprocess, sys, yaml
root, temp = map(pathlib.Path, sys.argv[1:])
jobs = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())['jobs']

def load(name, path):
    spec = importlib.util.spec_from_file_location(name, root / path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module

budgets = load('m_run', 'render-stream/scripts/lib/m-run.py').PHASE_BUDGET_S
bound = load('wait', '.github/actions/wait-mruntime/wait.py').WAIT_SECONDS
assert budgets == {'capture': 100 * 60, 'swap': 45 * 60}
assert bound == 60 * (jobs['capture']['timeout-minutes'] + jobs['macos-bundle']['timeout-minutes'])
assert jobs['macos-live']['needs'] == ['plan', 'macos-bundle', 'macos']
assert jobs['macos-equiv']['needs'] == ['plan', 'macos-bundle', 'macos']

fake = temp / 'phase-bin'
fake.mkdir()
(fake / 'python3').write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n')
(fake / 'python3').chmod(0o755)
arch = subprocess.check_output(['uname', '-m'], text=True).strip()
outcome = "steps.build.outcome == 'success'"
for job_id, suite in (('macos', 'capture'), ('macos-swap', 'swap')):
    job = jobs[job_id]
    assert job['needs'] == ['plan'], job_id
    assert job['permissions'] == {'actions': 'read', 'contents': 'read'}, job_id
    assert job['timeout-minutes'] * 60 == budgets[suite] + bound, job_id
    steps = job['steps']

    def only(match):
        found = [i for i, step in enumerate(steps) if match(step)]
        assert len(found) == 1, (job_id, found)
        return found[0]

    # The active-time clock starts before the checkout and every other setup step.
    assert steps[0]['run'] == 'echo "MACOS_JOB_START=$(date +%s)" >> "$GITHUB_ENV"', job_id
    setup = only(lambda s: s.get('uses', '').endswith('rs-setup'))
    build = only(lambda s: s.get('id') == 'build')
    wait = only(lambda s: s.get('uses') == './.github/actions/wait-mruntime')
    download = only(lambda s: s.get('with', {}).get('name') == 'mruntime')
    runtime = only(lambda s: '--phase runtime' in s.get('run', ''))
    upload = only(lambda s: s.get('with', {}).get('name', '').startswith('job-macos'))
    assert setup < build < wait < download < runtime < upload, job_id
    assert steps[build]['continue-on-error'] is True
    assert steps[wait]['id'] == 'wait-mruntime' and steps[download]['id'] == 'mruntime'
    # No status function: a failed wait must skip the download, and a failed download the checks.
    assert steps[wait]['if'] == steps[download]['if'] == outcome, job_id
    assert 'continue-on-error' not in steps[wait] and 'continue-on-error' not in steps[download]
    assert steps[runtime]['if'] == ("${{ !cancelled() && (steps.build.outcome == 'failure' || "
                                    "steps.mruntime.outcome == 'success') }}"), job_id
    assert 'continue-on-error' not in steps[runtime]
    assert steps[runtime]['env']['MRUNTIME_WAITED'] == '${{ steps.wait-mruntime.outputs.waited }}'

    def argv(step, **env):
        env = dict(os.environ, PATH=f'{fake}:{os.environ["PATH"]}', RUNNER_TEMP='/runner',
                   GITHUB_WORKSPACE='/repo', MACOS_ARCH=arch, MACOS_JOB_START='100', **env)
        script = step['run'].replace('${{ matrix.arch }}', arch)
        return subprocess.check_output(['bash', '-eo', 'pipefail', '-c', script], env=env, text=True).splitlines()

    built = argv(steps[build])
    assert built[built.index('--phase') + 1] == 'build' and built[built.index('--job-start') + 1] == '100'
    assert '--runtime-bundle' not in built
    for waited, passed in (('250.375', ['--waited', '250.375']), ('', [])):
        ran = argv(steps[runtime], MRUNTIME_WAITED=waited)
        assert [a for i, a in enumerate(ran) if a == '--waited' or ran[i - 1] == '--waited'] == passed, ran
        assert ran[ran.index('--runtime-bundle') + 1] == '/runner/mruntime'
    for flag in ('--suite', '--label', '--out', '--repo'):
        assert (flag in built) == (flag in ran), (job_id, flag)
        if flag in built:
            assert built[built.index(flag) + 1] == ran[ran.index(flag) + 1], (job_id, flag)
PYTEST
check "macOS builds with development paths disabled in a job of its own, without the bundle" \
    python3 - "$ROOT" "$TMP" <<'PYTEST'
import os, pathlib, subprocess, sys, yaml
root, temp = map(pathlib.Path, sys.argv[1:])
jobs = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())['jobs']
off, native = jobs['macos-off'], jobs['macos']
assert off['name'] == 'macos-off-${{ matrix.arch }}' and off['needs'] == ['plan']
for key in ('if', 'runs-on', 'strategy'):
    assert off[key] == native[key], key
# Setup and the two 1800 s checks.
assert off['timeout-minutes'] == 75 and off['timeout-minutes'] * 60 > 2 * 1800
assert 'macos-off' in jobs['merge']['needs']
assert not any('dev-paths-off' in str(step) for step in native['steps'])
assert not any('mruntime' in str(step) for step in off['steps'])


def only(job, match):
    found = [step for step in job['steps'] if match(step)]
    assert len(found) == 1, found
    return found[0]


for job in (off, native):
    assert only(job, lambda s: s.get('uses', '').endswith('rs-setup'))['with'] == {
        'ccache': 'true', 'ccache-target': 'macos', 'rs-net-target': 'true'}
run = only(off, lambda s: 'lib/m-run.py' in s.get('run', ''))
# A failed build fails the job, and its summary and logs still travel.
assert 'continue-on-error' not in run and 'if' not in run
upload = only(off, lambda s: s.get('with', {}).get('name') == 'job-macos-off-${{ matrix.arch }}')
assert upload['if'] == 'always()' and upload['with']['path'] == '${{ runner.temp }}/art'

# The label is the native job's, so check and failure names are those of one job.
fake = temp / 'off-bin'
fake.mkdir()
(fake / 'python3').write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n')
(fake / 'python3').chmod(0o755)
arch = subprocess.check_output(['uname', '-m'], text=True).strip()


def argv(step):
    env = dict(os.environ, PATH=f'{fake}:{os.environ["PATH"]}', RUNNER_TEMP='/runner',
               GITHUB_WORKSPACE='/repo', MACOS_ARCH=arch, MACOS_JOB_START='100')
    return subprocess.check_output(['bash', '-eo', 'pipefail', '-c', step['run']], env=env, text=True).splitlines()


built = argv(only(native, lambda s: s.get('id') == 'build'))
ran = argv(run)
assert ran[ran.index('--suite') + 1] == 'dev-paths-off' and '--phase' not in ran
for flag in ('--repo', '--out', '--label'):
    assert ran[ran.index(flag) + 1] == built[built.index(flag) + 1], flag
assert ran[ran.index('--label') + 1] == f'macos-{arch}'
PYTEST
check "macOS runtime bundle wait follows a delayed producer and bounds failures" \
    python3 - "$ROOT/.github/actions/wait-mruntime" <<'PYTEST'
import io, os, runpy, subprocess, sys, tempfile, yaml
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest.mock import patch

action = Path(sys.argv[1])
spec = yaml.safe_load((action / 'action.yml').read_text())
step, = spec['runs']['steps']
assert step['env'] == {'GH_TOKEN': '${{ github.token }}', 'MRUNTIME_WAITER': '${{ github.action_path }}/wait.py'}
assert step['id'] == 'wait' and step['shell'] == 'bash' and step['run'] == 'python3 -I "$MRUNTIME_WAITER"'
assert spec['outputs']['waited']['value'] == '${{ steps.wait.outputs.waited }}'

waiter = runpy.run_path(str(action / 'wait.py'))
jobs = 'repos/fixture/repo/actions/runs/123/jobs?per_page=100'
artifacts = 'repos/fixture/repo/actions/runs/123/artifacts?per_page=100'
pending = [(jobs, ''), (artifacts, '')]
ready = [(jobs, ''), (artifacts, 'mruntime\n')]
cases = (
    ('ready at once', ready, [], ''),
    ('delayed producer', pending * 200 + ready, [30] * 200, ''),
    ('producer finished between the queries', [(jobs, 'success\n'), (artifacts, 'mruntime\n')], [], ''),
    ('missing artifact', [(jobs, 'success\n'), (artifacts, '')], [],
     'macos-bundle finished with success without mruntime'),
    ('producer failure', pending + [(jobs, 'failure\n'), (artifacts, '')], [30],
     'macos-bundle finished with failure without mruntime'),
    ('producer skipped', [(jobs, 'skipped\n'), (artifacts, '')], [],
     'macos-bundle finished with skipped without mruntime'),
    ('transient API failure',
     [(jobs, ''), (artifacts, subprocess.TimeoutExpired('gh', 30))] + ready, [30], ''),
    ('wait timeout', pending * 300, [30] * 300, 'Timed out after 150 minutes waiting for mruntime'),
)


def exercise(output, name, replies, sleeps, error, late=0):
    output.unlink(missing_ok=True)
    elapsed, intervals, remaining = 0, [], iter(replies)

    def sleep(seconds):
        nonlocal elapsed
        intervals.append(seconds)
        elapsed += seconds + late

    def api(command, *, timeout, encoding):
        path, reply = next(remaining)
        assert command[:5] == ['gh', 'api', '--paginate', path, '--jq'], (name, command)
        assert timeout == min(30, 9000 - elapsed) and encoding == 'utf-8', (name, timeout)
        if path == jobs:
            assert '.name == "macos-bundle"' in command[5] and '.status == "completed"' in command[5], command
        else:
            assert '.expired == false' in command[5] and '.name == "mruntime"' in command[5], command
        if isinstance(reply, Exception):
            raise reply
        return reply

    stdout, stderr = io.StringIO(), io.StringIO()
    env = {'GITHUB_REPOSITORY': 'fixture/repo', 'GITHUB_RUN_ID': '123', 'GITHUB_OUTPUT': str(output)}
    with patch.dict(os.environ, env), patch('time.monotonic', side_effect=lambda: elapsed), \
            patch('time.time', side_effect=lambda: 1000 + elapsed), \
            patch('time.sleep', side_effect=sleep), patch('subprocess.check_output', side_effect=api), \
            redirect_stdout(stdout), redirect_stderr(stderr):
        rc = waiter['main']()
    assert next(remaining, None) is None, name
    assert intervals == sleeps, (name, len(intervals))
    assert f'macos-runtime-wait: s={elapsed:.0f}' in stdout.getvalue(), (name, stdout.getvalue())
    if error:
        assert rc == 1 and f'::error::{error}' in stderr.getvalue() and not output.exists(), (name, rc, stderr.getvalue())
    else:
        assert rc == 0 and output.read_text() == f'waited={elapsed}\n', (name, rc, output.read_text())


with tempfile.TemporaryDirectory() as tmp:
    for case in cases:
        exercise(Path(tmp) / 'output', *case)
    # The reported wait keeps its fraction of a second.
    exercise(Path(tmp) / 'output', 'late wake-up', pending + ready, [30], '', late=0.375)
PYTEST
check "macOS compile counts include Make, Ninja and Cargo compile lines" python3 - "$ROOT" "$TMP" <<'PYTEST'
import os, pathlib, subprocess, sys, yaml
root, temp = map(pathlib.Path, sys.argv[1:])
jobs = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())['jobs']
logs = temp / 'art/logs'
logs.mkdir(parents=True)
(logs / 'm-capture-dev-paths-off.log').write_text('[ 23%] Building CXX object off.o\n')
(logs / 'm-build.log').write_text(
    '[ 56%] Building CXX object a.o\n[2/4] Building C object b.o\n[3/4] Linking CXX executable test\n')
(logs / 'm-net-build.log').write_text('   Compiling rs-net v0.1.0\n    Finished release\n')
for job, expected in (
    ('macos', [['macos-compile: m-build cxx=2 rust=0', 'macos-compile: m-net-build cxx=0 rust=1']]),
    ('macos-off', [['macos-compile: m-capture-dev-paths-off cxx=1 rust=0']]),
    ('macos-swap', [['macos-compile: m-build cxx=2 rust=0']]),
):
    counts = [s for s in jobs[job]['steps'] if 'MACOS_BUILD_CHECKS' in s.get('env', {})]
    assert len(counts) == len(expected)
    for step, lines in zip(counts, expected):
        env = dict(os.environ, RUNNER_TEMP=str(temp), **step['env'])
        actual = subprocess.check_output(['bash', '-eo', 'pipefail', '-c', step['run']], env=env, text=True)
        assert actual.splitlines() == lines, actual
PYTEST
check "Windows job runs only the bundle, with sparse checkout and no setup or build" python3 - "$ROOT/.github/workflows/remote-validate.yml" <<'PYTEST'
import sys, yaml
w = yaml.safe_load(open(sys.argv[1]))
j = w["jobs"]["windows"]
assert j["runs-on"] == "windows-latest"
assert "!cancelled()" in j["if"] and "'windows'" in j["if"]
steps = j["steps"]
assert not any("rs-setup" in s.get("uses", "") or "setup-python" in s.get("uses", "") or "cmake" in s.get("run", "") for s in steps)
checkout = steps[0]["with"]
assert checkout["persist-credentials"] is False and checkout["sparse-checkout-cone-mode"] is False
assert checkout["sparse-checkout"].splitlines() == [".github/actions/wait-wbundle", "render-stream/scripts/lib/w-run.py",
                                                   "render-stream/scripts/w-imports.py"]
run = next(s for s in steps if s.get("name") == "Windows tests")
assert run["shell"] == "pwsh" and "python -I" in run["run"] and "--imports-tool" in run["run"]
assert "windows" in w["jobs"]["merge"]["needs"]
PYTEST
check "the Windows bundle has its own watchdog, artifacts and dependent jobs" python3 - "$ROOT/.github/workflows/remote-validate.yml" <<'PYTEST'
import sys, yaml
jobs = yaml.safe_load(open(sys.argv[1]))['jobs']
bundle = jobs['windows-bundle']
assert bundle['name'] == 'windows' and bundle['needs'] == ['plan']
assert bundle['if'] == "${{ !cancelled() && needs.plan.result == 'success' && contains(fromJSON(inputs.runs), 'windows') }}"
assert bundle['permissions'] == {'actions': 'read', 'contents': 'read'}
assert bundle['timeout-minutes'] >= 240
steps = bundle['steps']
assert steps[0]['with']['fetch-depth'] == 0
setup = next(s for s in steps if s.get('uses', '').endswith('rs-setup'))
for feature in ('capture-artifact', 'ccache', 'llvm-mingw',
                'godot', 'templates', 'emsdk', 'wasm-bindgen'):
    assert setup['with'][feature] == 'true', feature
assert setup['with']['capture-build'] == 'false'
assert setup['with']['ccache-target'] == 'windows'
clock = next(s for s in steps if s.get('name') == 'Record setup time')
prebuild = next(s for s in steps if s.get('name') == 'Pre-build Windows capture')
assert prebuild['continue-on-error'] is True and 'if' not in prebuild
assert prebuild['run'].splitlines()[-1] == (
    'CMAKE=cmake timeout -k 60 3540 bash render-stream/scripts/build-capture.sh --target windows'
)
assert 'windows-prebuild: s=' in prebuild['run']
assert not any(key.startswith('CCACHE') for key in prebuild.get('env', {}))
wait = next(s for s in steps if s.get('name') == 'Wait for capture')
assert wait['env']['GH_TOKEN'] == '${{ github.token }}'
restore = next(s for s in steps if s.get('uses', '').endswith('capture-tree'))
assert restore['with'] == {
    'key': '${{ steps.setup.outputs.capture-key }}',
    'runner-image': '${{ steps.setup.outputs.runner-image }}',
    'capture-artifact': 'true', 'ccache': 'true', 'ccache-target': 'windows',
}
run = next(s for s in steps if s.get('name') == 'validate-increment')
matrix_steps = jobs['validate']['steps']
matrix_run = next(s for s in matrix_steps if s.get('name') == 'validate-increment')
assert run['run'] == matrix_run['run']
ordered = [steps.index(s) for s in (setup, clock, prebuild, wait, restore, run)]
assert ordered == sorted(ordered)
assert set(run) == {'name', 'env', 'run'}
assert set(run['env']) == {'ID', 'LABEL', 'BASE', 'TIER', 'MILESTONE', 'CHANGED_PATHS', 'WATCHDOG_MIN'}
assert run['env']['ID'] == run['env']['LABEL'] == 'windows' and 'REPEAT' not in run['env']
for key in ('BASE', 'TIER', 'MILESTONE', 'CHANGED_PATHS'):
    assert run['env'][key] == matrix_run['env'][key], key
assert jobs['plan']['outputs']['windows_watchdog'] == '${{ steps.expand.outputs.windows_watchdog }}'
assert run['env']['WATCHDOG_MIN'] == '${{ needs.plan.outputs.windows_watchdog }}'
trim = next(s for s in steps if s.get('name') == 'Trim artifact')
matrix_trim = next(s for s in matrix_steps if s.get('name') == 'Trim artifact')
assert trim['run'] == matrix_trim['run'] and trim['env'] == {'ID': 'windows', 'LABEL': 'windows'}
artifacts = {s['with']['name']: s for s in steps if s.get('uses', '').startswith('actions/upload-artifact@')}
assert set(artifacts) == {'job-windows', 'wbundle', 'wbundle-early', 'wfile-linux'}
digest = next(s for s in steps if s.get('name') == 'Write early Windows bundle digest')
assert digest['if'] == "${{ steps.windows-prebuild.outcome == 'success' }}"
assert prebuild['id'] == 'windows-prebuild'
early = artifacts['wbundle-early']
assert early['id'] == 'wbundle-early'
assert early['if'] == "${{ steps.wbundle-digest.outputs.ready == 'true' }}"
assert early['with'] == {'name': 'wbundle-early', 'path': 'render-stream/capture/build-windows/bundle',
                         'retention-days': 1, 'if-no-files-found': 'error'}
verify = next(s for s in steps if s.get('name') == 'Check early Windows bundle digest')
assert verify['if'] == 'always()'
assert verify['env']['EARLY_UPLOAD_OUTCOME'] == '${{ steps.wbundle-early.outcome }}'
assert steps.index(prebuild) + 1 == steps.index(digest) == steps.index(early) - 1
assert steps.index(early) < steps.index(wait) and steps.index(run) < steps.index(verify) < steps.index(trim)
for name, path in [('job-windows', '${{ runner.temp }}/art'), ('wbundle', 'render-stream/capture/build-windows/bundle'),
                   ('wfile-linux', 'render-stream/capture/build-windows/wfile-linux')]:
    artifact = artifacts[name]
    assert artifact['if'] == 'always()' and artifact['with']['path'] == path
    assert artifact['with']['retention-days'] == 1 and artifact['with']['if-no-files-found'] == 'ignore'
assert all(s.get('with', {}).get('name') not in artifacts for s in matrix_steps)
equiv = jobs['windows-equiv']
assert equiv['needs'] == ['plan', 'windows-bundle', 'windows']
assert [s['with']['name'] for s in equiv['steps'] if s.get('uses', '').startswith('actions/download-artifact@')] == [
    'wfile-linux', 'job-windows-win',
]
assert all('windows-bundle' in jobs[name]['needs'] for name in ('merge', 'cleanup'))
assert any(step.get('with', {}).get('pattern') == 'job-*' for step in jobs['merge']['steps'])
PYTEST
check "a changed early bundle fails the merged Windows row" python3 - "$ROOT" <<'PYTEST'
import json, os, shutil, subprocess, sys, tempfile, yaml
from pathlib import Path

root = Path(sys.argv[1])
steps = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())['jobs']['windows-bundle']['steps']
by_name = {s.get('name'): s['run'] for s in steps if 'run' in s}
with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    runner = work / 'runner'
    row = runner / 'v/validate-summary.json'
    row.parent.mkdir(parents=True)
    green = {'schema': 'render-stream-validate-summary/2', 'failed': 0, 'runs': [
        {'id': 'windows', 'phase': 'setup', 'rc': '0', 'wall_s': 1, 'lock_wait_s': 0,
         'lock_hold_s': 0, 'lock': {}, 'lock_summaries': 0, 'skipped_by_tier': 0,
         'unavailable': [], 'failing': []}], 'phases': {}, 'skipped_targets': 0}
    row.write_text(json.dumps(green))
    bundle = work / 'render-stream/capture/build-windows/bundle'
    bundle.mkdir(parents=True)
    (work / 'render-stream/scripts').symlink_to(root / 'render-stream/scripts', target_is_directory=True)
    dll = bundle / 'render_stream_net.dll'
    dll.write_bytes(b'original')
    editor_cache = bundle / 'wlive/imports/tag-scene/editor/filesystem_cache10'
    editor_cache.parent.mkdir(parents=True)
    editor_cache.write_text('pre-build directory timestamp')
    env = dict(os.environ, RUNNER_TEMP=str(runner), GITHUB_OUTPUT=str(work / 'output'), ID='windows', LABEL='windows')

    def step(name, outcome='success'):
        return subprocess.run(['bash', '-eo', 'pipefail', '-c', by_name[name]], cwd=work,
                              env=dict(env, EARLY_UPLOAD_OUTCOME=outcome), capture_output=True, text=True, timeout=5)

    written = step('Write early Windows bundle digest')
    assert written.returncode == 0, written
    assert (work / 'output').read_text() == 'ready=true\n'
    assert (bundle / 'wbundle-digest.json').read_bytes() == (runner / 'wbundle-digest.json').read_bytes()
    shutil.rmtree(bundle)
    bundle.mkdir()
    dll.write_bytes(b'original')
    editor_cache.parent.mkdir(parents=True)
    editor_cache.write_text('final build directory timestamp')
    verified = step('Check early Windows bundle digest')
    assert verified.returncode == 0 and json.loads(row.read_text()) == green, verified
    dll.write_bytes(b'changed')
    for outcome, expected_rc in [('success', 1), ('failure', 1), ('skipped', 0)]:
        row.write_text(json.dumps(green))
        checked = step('Check early Windows bundle digest', outcome)
        assert checked.returncode == expected_rc, (outcome, checked)
        if expected_rc:
            assert 'changed: render_stream_net.dll' in checked.stderr, checked
        else:
            assert 'early bundle upload was skipped' in checked.stdout, checked
            assert json.loads(row.read_text()) == green
        assert step('Trim artifact').returncode == 0
        merged_dir = work / f'merged-{outcome}'
        merged = subprocess.run([sys.executable, str(root / 'render-stream/scripts/lib/validate-summary.py'),
                                 '--merge', '--out', str(merged_dir), '--expect', 'windows', str(runner / 'art')],
                                capture_output=True, text=True, timeout=5)
        assert merged.returncode == expected_rc, (outcome, merged)
        result = json.loads((merged_dir / 'validate-summary.json').read_text())
        assert result['failed'] == expected_rc and result['runs'][0]['rc'] == str(expected_rc), (outcome, result)
        assert result['runs'][0]['failing'] == (['wbundle-digest'] if expected_rc else []), (outcome, result)
PYTEST
check "Windows waits for capture completion and falls through on missing jobs or timeout" python3 - "$ROOT/.github/workflows/remote-validate.yml" <<'PYTEST'
import os, re, subprocess, sys, tempfile, yaml
steps = yaml.safe_load(open(sys.argv[1]))['jobs']['windows-bundle']['steps']
wait = next(s for s in steps if s.get('name') == 'Wait for capture')['run']
mock = r'''
timeout() {
    shift
    [[ "$1 $2" == "gh api" && " $* " == *" --paginate "* ]] || return 2
    [[ " $* " == *" repos/fixture/repo/actions/runs/123/jobs "* ]] || return 2
    reply=$(head -n1 "$REPLIES")
    sed -i '1d' "$REPLIES"
    if [ "$reply" = error ]; then return 1; fi
    printf '%s' "$reply"
}
sleep() {
    [[ "$1" == 10 ]]
    SECONDS=$((SECONDS + ADVANCE))
}
'''
with tempfile.TemporaryDirectory() as tmp:
    for replies, advance, timed_out in (
        ('queued\nin_progress\ncompleted\n', 10, False),
        ('completed\n', 10, False),
        ('\n', 10, False),
        ('error\ncompleted\n', 10, False),
        ('in_progress\n', 3600, True),
    ):
        path = os.path.join(tmp, 'replies')
        with open(path, 'w') as stream:
            stream.write(replies + 'unused\n')
        env = dict(os.environ, REPLIES=path, ADVANCE=str(advance), GITHUB_REPOSITORY='fixture/repo', GITHUB_RUN_ID='123')
        result = subprocess.run(['bash', '-eo', 'pipefail', '-c', mock + wait], env=env,
                                check=True, capture_output=True, text=True, timeout=5)
        assert re.search(r'^windows-capture-wait: s=\d+$', result.stdout, re.M), result
        assert ('::warning::' in result.stdout) == timed_out, result
        with open(path) as stream:
            assert stream.read() == 'unused\n', result
PYTEST
check "Windows consumers wait after setup and download the selected bundle" python3 - "$ROOT" <<'PYTEST'
import sys, yaml
from pathlib import Path

root = Path(sys.argv[1])
jobs = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())['jobs']
action_path = '.github/actions/wait-wbundle'
action = yaml.safe_load((root / action_path / 'action.yml').read_text())
assert action['runs']['using'] == 'composite'
step, = action['runs']['steps']
assert step['id'] == 'wait' and step['shell'] == 'pwsh'
assert step['env'] == {'GH_TOKEN': '${{ github.token }}', 'WBUNDLE_WAITER': '${{ github.action_path }}/wait.py'}
assert step['run'] == 'python -I "$env:WBUNDLE_WAITER"'
assert action['outputs']['artifact']['value'] == '${{ steps.wait.outputs.artifact }}'

for name in ('windows', 'windows-live', 'windows-swap', 'windows-swap-judge'):
    job = jobs[name]
    assert job['needs'] == (['plan', 'windows-swap'] if name == 'windows-swap-judge' else ['plan']), name
    assert job['timeout-minutes'] == 90 and job['runs-on'] == 'windows-latest', name
    assert job['permissions'] == {'actions': 'read', 'contents': 'read'}, name
    steps = job['steps']
    wait, = [s for s in steps if s.get('uses') == f'./{action_path}']
    assert wait == {'id': 'wait-wbundle', 'uses': f'./{action_path}'}, name
    setup = steps[0] if name == 'windows' else next(s for s in steps if s.get('run') == 'pnpm install --frozen-lockfile')
    assert steps.index(wait) == steps.index(setup) + 1, name
    download = steps[steps.index(wait) + 1]
    assert download['uses'].startswith('actions/download-artifact@') and download['continue-on-error'] is True, name
    assert download['with'] == {'name': '${{ steps.wait-wbundle.outputs.artifact }}',
                                'path': '${{ runner.temp }}/wbundle'}, name
    run, = [s for s in steps if 'w-run.py' in s.get('run', '')]
    assert steps.index(download) < steps.index(run), name

cleanup = next(s['run'] for s in jobs['cleanup']['steps'] if s.get('name') == 'Delete between-job artifacts')
assert '^wbundle-early$' in cleanup and '^wbundle$' in cleanup
PYTEST
check "Windows bundle wait selects early and fallback artifacts and bounds failures" \
    python3 - "$ROOT/.github/actions/wait-wbundle/wait.py" <<'PYTEST'
import io, os, runpy, subprocess, sys, tempfile
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest.mock import patch

waiter = runpy.run_path(sys.argv[1])
jobs = 'repos/fixture/repo/actions/runs/123/jobs'
artifacts = 'repos/fixture/repo/actions/runs/123/artifacts'
cases = (
    ('early', [(jobs, ''), (artifacts, ''), (jobs, ''), (artifacts, 'wbundle-early\n')],
     [10], 'wbundle-early', ''),
    ('fallback after producer completes',
     [(jobs, ''), (artifacts, 'wbundle\n'), (jobs, 'success\n'), (artifacts, 'wbundle\n')],
     [10], 'wbundle', ''),
    ('fallback after producer failure',
     [(jobs, 'failure\n'), (artifacts, 'wbundle\n')], [], 'wbundle', ''),
    ('producer failure without artifacts', [(jobs, 'failure\n'), (artifacts, '')], [], '',
     'Windows bundle producer finished with failure without wbundle-early or wbundle'),
    ('producer success without artifacts', [(jobs, 'success\n'), (artifacts, '')], [], '',
     'Windows bundle producer finished with success without wbundle-early or wbundle'),
    ('producer failure after publishing early',
     [(jobs, 'failure\n'), (artifacts, 'wbundle\nwbundle-early\n')], [], 'wbundle-early', ''),
    ('transient API failure',
     [(jobs, ''), (artifacts, subprocess.TimeoutExpired('gh', 30)), (jobs, ''), (artifacts, 'wbundle-early\n')],
     [10], 'wbundle-early', ''),
    ('wait timeout', [(jobs, ''), (artifacts, '')] * 360, [10] * 360, '',
     'Timed out after 60 minutes waiting for wbundle-early or wbundle'),
)


def exercise(output, name, replies, sleeps, artifact, error):
    output.unlink(missing_ok=True)
    elapsed, intervals, remaining = 0, [], iter(replies)

    def sleep(seconds):
        nonlocal elapsed
        intervals.append(seconds)
        elapsed += seconds

    def api(command, *, timeout, encoding):
        path, reply = next(remaining)
        assert command[:5] == ['gh', 'api', '--paginate', path, '--jq'], (name, command)
        assert timeout == min(30, 3600 - elapsed) and encoding == 'utf-8', (name, timeout)
        if path == jobs:
            assert '.name == "windows"' in command[5] and '.status == "completed"' in command[5], command
        else:
            assert '.expired == false' in command[5] and '"wbundle-early"' in command[5], command
        if isinstance(reply, Exception):
            raise reply
        return reply

    stdout, stderr = io.StringIO(), io.StringIO()
    env = {'GITHUB_REPOSITORY': 'fixture/repo', 'GITHUB_RUN_ID': '123', 'GITHUB_OUTPUT': str(output)}
    with patch.dict(os.environ, env), patch('time.monotonic', side_effect=lambda: elapsed), \
            patch('time.sleep', side_effect=sleep), patch('subprocess.check_output', side_effect=api), \
            redirect_stdout(stdout), redirect_stderr(stderr):
        rc = waiter['main']()
    assert next(remaining, None) is None, name
    assert intervals == sleeps, (name, intervals)
    assert f'windows-bundle-wait: s={elapsed}' in stdout.getvalue(), (name, stdout.getvalue())
    if error:
        assert rc == 1 and f'::error::{error}' in stderr.getvalue() and not output.exists(), (name, rc, stderr.getvalue())
    else:
        assert rc == 0 and output.read_text() == f'artifact={artifact}\n', (name, rc, stderr.getvalue())


with tempfile.TemporaryDirectory() as tmp:
    for case in cases:
        exercise(Path(tmp) / 'output', *case)
PYTEST
check "llvm-mingw setup installs gnullvm on the pinned Rust toolchain before fetching crates" python3 - "$ROOT/.github/actions/rs-setup/action.yml" <<'PYTEST'
import os, subprocess, sys, tempfile, yaml
action = yaml.safe_load(open(sys.argv[1]))
assert str(action["inputs"]["rust-version"]["default"]) == "1.95.0"
steps = action["runs"]["steps"]
target_steps = [s for s in steps if "x86_64-pc-windows-gnullvm" in s.get("run", "")]
assert len(target_steps) == 1
target = target_steps[0]
assert target["if"] == "inputs.llvm-mingw == 'true'" and target["shell"] == "bash"
assert target["env"]["RUST_VERSION"] == "${{ inputs.rust-version }}"
names = [s.get("name") for s in steps]
assert names.index("Rust toolchain") < steps.index(target) < names.index("cargo fetch")
with tempfile.TemporaryDirectory() as tmp:
    stub = os.path.join(tmp, "rustup")
    with open(stub, "w") as f:
        f.write('#!/bin/sh\nprintf "%s\\n" "$@"\n')
    os.chmod(stub, 0o755)
    env = dict(os.environ, PATH=tmp + os.pathsep + os.environ["PATH"], RUST_VERSION="1.95.0")
    result = subprocess.run(["bash", "-eu", "-c", target["run"]], env=env,
                            text=True, capture_output=True, check=True)
    assert result.stdout.splitlines() == ["target", "add", "--toolchain", "1.95.0", "x86_64-pc-windows-gnullvm"]
PYTEST
check "every action is pinned to a full commit sha" bash -c "! grep -hE '^\s*-?\s*uses: ' '$ROOT'/.github/workflows/*.yml '$ROOT'/.github/actions/*/action.yml | grep -v '\./' | grep -vE 'uses: [^@]+@[0-9a-f]{40} # v'"
check "run branches only restore caches and setup saves are gated by inputs.save" python3 - "$ROOT" <<'PYTEST'
import pathlib, sys, yaml
root = pathlib.Path(sys.argv[1])
for path in (root / '.github/actions').glob('*/action.yml'):
    composite = yaml.safe_load(path.read_text())
    for step in composite['runs']['steps']:
        action = step.get('uses', '')
        assert not action.startswith('actions/cache@')
        if action.startswith('actions/cache/save@'):
            assert "inputs.save == 'true'" in step['if']
for path in (root / '.github/workflows').glob('remote-*.yml'):
    workflow = yaml.safe_load(path.read_text())
    for job in workflow['jobs'].values():
        for step in job['steps']:
            assert not step.get('uses', '').startswith(('actions/cache@', 'actions/cache/save@'))
            if path.name == 'remote-validate.yml':
                assert 'save' not in step.get('with', {})
PYTEST
check "the seed workflow runs on main only, saves, and is cron plus dispatch" bash -c \
	"grep -q \"github.ref == 'refs/heads/main'\" '$ROOT/.github/workflows/remote-cache-seed.yml' && grep -q 'save: \"true\"' '$ROOT/.github/workflows/remote-cache-seed.yml' && grep -q 'cron:' '$ROOT/.github/workflows/remote-cache-seed.yml' && ! grep -q pull_request '$ROOT/.github/workflows/remote-cache-seed.yml'"
check "macOS restores rs-net target outputs by runner and only seeds them after both variants build" python3 - "$ROOT" <<'PYTEST'
import pathlib, re, shlex, sys, yaml
root = pathlib.Path(sys.argv[1])
action = yaml.safe_load((root / '.github/actions/rs-setup/action.yml').read_text())
steps = action['runs']['steps']
assert action['inputs']['rs-net-target']['default'] == 'false'
image = next(s for s in steps if s.get('id') == 'image')
toolchain = next(s for s in steps if s.get('id') == 'apple-toolchain')
restore = next(s for s in steps if s.get('id') == 'rsnet-target-cache')
dating = next(s for s in steps if s.get('id') == 'date-rsnet-sources')
warm = next(s for s in steps if s.get('id') == 'seed-rsnet-target')
save = next(s for s in steps if s.get('with', {}).get('key') ==
            '${{ steps.rsnet-target-cache.outputs.cache-primary-key }}')
order = [steps.index(s) for s in (image, toolchain, restore, dating, warm, save)]
assert order == sorted(order)
assert "inputs.rs-net-target == 'true'" in image['if']
for step in (toolchain, restore):
    assert step['if'] == "runner.os == 'macOS' && inputs.rs-net-target == 'true'"
assert dating['if'] == "steps.rsnet-target-cache.outcome == 'success'"
assert dating['env'] == {
    'KEY': '${{ steps.rsnet-target-cache.outputs.cache-primary-key }}',
    'MATCHED': '${{ steps.rsnet-target-cache.outputs.cache-matched-key }}'}
assert warm['env'] == {'KEY': '${{ steps.rsnet-target-cache.outputs.cache-primary-key }}'}
prefix = 'rsnet-target-macOS-${{ steps.image.outputs.os }}-${{ runner.arch }}-${{ inputs.rust-version }}-'
assert restore['uses'].startswith('actions/cache/restore@')
assert restore['with'] == {
    'path': 'render-stream/rs-net/target',
    'key': prefix + '${{ steps.apple-toolchain.outputs.xcode }}-sdk${{ steps.apple-toolchain.outputs.sdk }}-' +
           "${{ hashFiles('render-stream/rs-net/**', 'render-stream/capture/src/grc_net_rtc.h', "
           "'render-stream/rs-wt-client/**', 'render-stream/scripts/build-rs-net.sh') }}",
    'restore-keys': prefix,
}
assert save['uses'].startswith('actions/cache/save@')
assert save['with']['path'] == restore['with']['path']
assert "inputs.save == 'true'" in warm['if'] and "inputs.save == 'true'" in save['if']
assert "steps.seed-rsnet-target.outcome == 'success'" in save['if']
mrun = (root / 'render-stream/scripts/lib/m-run.py').read_text()
mrun_flags = re.findall(r'str\(scripts / "build-rs-net\.sh"\),\s*([^\]]+)\]', mrun)
expected = [('--target', 'macos'), ('--target', 'macos', '--no-dev-paths', '--no-test')]
assert {tuple(re.findall(r'"([^"]+)"', args)) for args in mrun_flags} == set(expected)
# Seeds fill caches only: both builds run even if one's tests fail, the step cannot fail the job,
# the cache is saved after either outcome, and a warning step reports the failure.
builds = [line.removesuffix(' || rc=$?') for line in warm['run'].splitlines() if 'build-rs-net.sh' in line]
assert [shlex.split(line) for line in builds] == [
    ['bash', 'render-stream/scripts/build-rs-net.sh', *flags] for flags in expected]
assert all(line.endswith(' || rc=$?') for line in warm['run'].splitlines() if 'build-rs-net.sh' in line)
assert warm['run'].rstrip().endswith('exit "$rc"') and warm.get('continue-on-error') is True
assert "steps.seed-rsnet-target.outcome == 'failure'" in save['if']
capture_seed = next(s for s in steps if s.get('id') == 'seed-ccache')
assert capture_seed.get('continue-on-error') is True and capture_seed['run'].rstrip().endswith('exit "$rc"')
report = next(s for s in steps if s.get('name') == 'Report seed build failures')
assert steps.index(save) < steps.index(report) and '::warning::' in report['run']
workflow = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())
setup = next(s['with'] for s in workflow['jobs']['macos']['steps'] if s.get('uses', '').endswith('/rs-setup'))
assert setup['rs-net-target'] == 'true' and 'save' not in setup
seed = yaml.safe_load((root / '.github/workflows/remote-cache-seed.yml').read_text())
job = seed['jobs']['seed-macos']
assert job['strategy']['matrix']['include'] == '${{ fromJSON(needs.plan-macos.outputs.macos_matrix) }}'
assert job['if'] == "github.ref == 'refs/heads/main'"
setup = next(s['with'] for s in job['steps'] if s.get('uses', '').endswith('/rs-setup'))
assert setup['rs-net-target'] == setup['save'] == 'true'
assert 'render-stream/rs-net/**' in seed[True]['push']['paths']
assert 'render-stream/scripts/build-rs-net.sh' in seed[True]['push']['paths']
PYTEST
check "the rs-net cache key names the Apple toolchain the outputs were built with" python3 - "$ROOT" "$TMP" <<'PYTEST'
import os, pathlib, subprocess, sys, yaml
root, tmp = map(pathlib.Path, sys.argv[1:])
steps = yaml.safe_load((root / '.github/actions/rs-setup/action.yml').read_text())['runs']['steps']
step = next(s for s in steps if s.get('id') == 'apple-toolchain')
stubs = tmp / 'apple-toolchain-stubs'
stubs.mkdir()
(stubs / 'xcodebuild').write_text('#!/bin/sh\nprintf "Xcode 16.4\\nBuild version 16F6\\n"\n')
(stubs / 'xcrun').write_text('#!/bin/sh\necho 15.5\n')
for stub in stubs.iterdir():
    stub.chmod(0o755)
output = tmp / 'apple-toolchain-output'
env = dict(os.environ, PATH=f'{stubs}:{os.environ["PATH"]}', GITHUB_OUTPUT=str(output))
command = ['bash', '-eo', 'pipefail', '-c', step['run']]
subprocess.run(command, env=env, check=True, timeout=10)
assert output.read_text().splitlines() == ['xcode=Xcode-16.4-Build-version-16F6', 'sdk=15.5']
# A version that cannot be read fails the step: it never becomes an empty part of the key.
for tool in ('xcodebuild', 'xcrun'):
    working = (stubs / tool).read_text()
    (stubs / tool).write_text('#!/bin/sh\nexit 1\n')
    output.write_text('')
    assert subprocess.run(command, env=env, timeout=10).returncode != 0, tool
    assert output.read_text() == '', tool
    (stubs / tool).write_text(working)
PYTEST
if cargo --version >/dev/null 2>&1; then
check "rs-net cache reuse: exact seeded restores stay fresh; prefix, unseeded and failed-seed restores rebuild" python3 - "$ROOT" "$TMP" <<'PYTEST'
import os, pathlib, re, shutil, subprocess, sys, yaml
root, tmp = map(pathlib.Path, sys.argv[1:])
steps = yaml.safe_load((root / '.github/actions/rs-setup/action.yml').read_text())['runs']['steps']
dating = next(step['run'] for step in steps if step.get('id') == 'date-rsnet-sources')
seeding = next(step['run'] for step in steps if step.get('id') == 'seed-rsnet-target')
workspace = tmp / 'rs-net-cache-workspace'
net = workspace / 'render-stream/rs-net'
dependency = net / 'vendor/probe-dep'
header = workspace / 'render-stream/capture/src/grc_net_rtc.h'
target = net / 'target'
marker = target / '.seeded-key'

for crate, name, deps in (
    (net, 'probe-rs-net', '[dependencies]\nprobe-dep = {path = "vendor/probe-dep"}\n'),
    (dependency, 'probe-dep', ''),
):
    (crate / 'src').mkdir(parents=True)
    (crate / 'Cargo.toml').write_text(f'[package]\nname = "{name}"\nversion = "0.1.0"\nedition = "2021"\n{deps}')
net_src = net / 'src/lib.rs'
dep_src = dependency / 'src/lib.rs'
header.parent.mkdir(parents=True)
env = dict(os.environ, CARGO_TARGET_DIR=str(target), CARGO_TERM_COLOR='never', LC_ALL='C')
host = re.search(r'^host: (\S+)$', subprocess.check_output(['cargo', '-vV'], text=True), re.M)[1]

# The seed step calls the build script; this one builds the fixture's crates, or fails without
# building anything, as a broken toolchain would.
builder = workspace / 'render-stream/scripts/build-rs-net.sh'
builder.parent.mkdir(parents=True)
builder.write_text(f"""#!/usr/bin/env bash
[ -z "${{SEED_FAILS:-}}" ] || exit 1
cd render-stream/rs-net
case "$*" in
  *--no-test*) [ -z "${{OFF_FAILS:-}}" ] || exit 1; cargo build --offline --release --target {host} ;;
  *) cargo test --offline --release --target {host} ;;
esac
""")


def checkout(expected, actual, written=None):
    """A fresh checkout: the tracked sources, dated now unless `written` says otherwise."""
    net_src.write_text('#[test] fn checkout_source() { assert_eq!(probe_dep::value(), '
                       f'{expected}); let _ = include_str!("../../capture/src/grc_net_rtc.h"); }}\n')
    dep_src.write_text(f'pub fn value() -> i32 {{ {actual} }}\n')
    header.write_text('/* abi */\n')
    if written:
        for source in (net_src, dep_src, header):
            os.utime(source, (written, written))


def step(script, **values):
    return subprocess.run(['bash', '-eo', 'pipefail', '-c', script], cwd=workspace, env=dict(env, **values),
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)


def restore(cache):
    shutil.rmtree(target, ignore_errors=True)
    if cache:
        shutil.copytree(cache, target)  # keeps file times, as the cache action's tar does


def cargo_test():
    return subprocess.run(['cargo', 'test', '--offline', '--locked', '--release', '--target', host],
                          cwd=net, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, timeout=120)


def compiled(result):
    return sorted(set(re.findall(r'^\s*Compiling (\S+)', result.stdout, re.M)))


OLD = 1600000000
BOTH = ['probe-dep', 'probe-rs-net']
# No cache: nothing to reuse, and everything compiles.
checkout(1, 1)
subprocess.run(['git', 'init', '-q', str(workspace)], check=True)
subprocess.run(['git', 'add', 'render-stream'], cwd=workspace, check=True)
restore(None)
result = step(dating, KEY='key-a', MATCHED='')
assert result.returncode == 0 and 'local crates rebuild' in result.stdout, result.stdout
result = step(seeding, KEY='key-a')
assert result.returncode == 0 and set(BOTH) <= set(compiled(result)), result.stdout
assert marker.read_text() == 'key-a\n'
seeded = tmp / 'rs-net-seeded-a'
shutil.copytree(target, seeded)

# Exact key and matching marker: a newer checkout compiles nothing and still runs the tests.
# The control shows Cargo would rebuild it without the dating step.
checkout(1, 1)
restore(seeded)
control = cargo_test()
assert control.returncode == 0 and compiled(control) == BOTH, control.stdout
checkout(1, 1)
restore(seeded)
result = step(dating, KEY='key-a', MATCHED='key-a')
assert result.returncode == 0 and 'dated 2000-01-01' in result.stdout, result.stdout
for source in (net_src, dep_src, header):
    assert source.stat().st_mtime == 946684800, source
result = cargo_test()
assert result.returncode == 0 and compiled(result) == [], result.stdout
assert '1 passed; 0 failed' in result.stdout, result.stdout

# Prefix hit: the cache is newer than the checkout's changed sources, so only the dating step
# makes Cargo see them.
checkout(2, 3, written=OLD)
restore(seeded)
stale = cargo_test()
assert stale.returncode == 0 and compiled(stale) == [], stale.stdout
restore(seeded)
result = step(dating, KEY='key-b', MATCHED='key-a')
assert result.returncode == 0 and 'local crates rebuild' in result.stdout, result.stdout
assert all(source.stat().st_mtime > OLD for source in (net_src, dep_src, header))
result = cargo_test()
assert compiled(result) == BOTH and result.returncode == 101, result.stdout
assert re.search(r'left: 3\s+right: 2', result.stdout), result.stdout

# A seed that fails on a prefix restore drops the restored marker and writes none. The cache is
# saved all the same, here holding the older, passing build.
checkout(2, 3, written=OLD)
restore(seeded)
assert step(dating, KEY='key-b', MATCHED='key-a').returncode == 0
result = step(seeding, KEY='key-b', SEED_FAILS='1')
assert result.returncode == 1 and not marker.exists(), result.stdout
failed = tmp / 'rs-net-seeded-b'
shutil.copytree(target, failed)
# The exact restore of that save must rebuild: left alone, Cargo reports the stale success.
checkout(2, 3, written=OLD)
restore(failed)
stale = cargo_test()
assert stale.returncode == 0 and compiled(stale) == [] and '1 passed; 0 failed' in stale.stdout, stale.stdout
restore(failed)
result = step(dating, KEY='key-b', MATCHED='key-b')
assert result.returncode == 0 and 'local crates rebuild' in result.stdout, result.stdout
result = cargo_test()
assert compiled(result) == BOTH and result.returncode == 101, result.stdout
# So does an exact restore of a cache that carries another key's marker.
checkout(2, 3, written=OLD)
restore(seeded)
assert step(dating, KEY='key-b', MATCHED='key-b').returncode == 0
result = cargo_test()
assert compiled(result) == BOTH and result.returncode == 101, result.stdout

# A seed whose second variant alone fails writes no marker either.
checkout(1, 1)
restore(seeded)
result = step(seeding, KEY='key-c', OFF_FAILS='1')
assert result.returncode == 1 and not marker.exists(), result.stdout
print('exact+marker: 0 compiled; prefix, no cache, failed seed and foreign marker: both crates compiled')
PYTEST
else
  echo "SKIP rs-net cache reuse fixture (cargo unavailable)"
fi
check "capture compiler caches restore by target and only save after the matching seed build" python3 - "$ROOT" "$TMP" <<'PYTEST'
import os, pathlib, subprocess, sys, yaml
root, tmp = map(pathlib.Path, sys.argv[1:])
w = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())
seed = yaml.safe_load((root / '.github/workflows/remote-cache-seed.yml').read_text())
a = yaml.safe_load((root / '.github/actions/rs-setup/action.yml').read_text())
steps = a['runs']['steps']
install = next(s for s in steps if s.get('name') == 'Install ccache')
restore = next(s for s in steps if s.get('id') == 'ccache-cache')
linux = next(s for s in steps if s.get('uses', '').endswith('capture-tree'))
warm = next(s for s in steps if s.get('name') == 'Seed capture compiler cache')
save = next(s for s in steps if s.get('with', {}).get('key') == '${{ steps.ccache-cache.outputs.cache-primary-key }}')
assert a['inputs']['ccache']['default'] == 'false'
assert a['inputs']['ccache-target']['default'] == 'linux'
assert 'apt-get update -qq' in install['run']
for var in ('CMAKE_C_COMPILER_LAUNCHER=ccache', 'CMAKE_CXX_COMPILER_LAUNCHER=ccache',
            'CCACHE_DIR=', 'CCACHE_MAXSIZE='):
    assert var in install['run'] and 'GITHUB_ENV' in install['run'], var
assert steps.index(install) < steps.index(restore) < steps.index(linux) < steps.index(warm) < steps.index(save)
# A seed saves only what its builds used: the start is marked before the first build, the trim runs
# after the last one and before the save, and only a seed that saves does either.
mark = next(s for s in steps if s.get('name') == 'Mark the compiler cache seed start')
trim = next(s for s in steps if s.get('name') == 'Trim the seeded compiler cache')
assert steps.index(restore) < steps.index(mark) < steps.index(linux)
assert steps.index(warm) < steps.index(trim) < steps.index(save)
for step, phase in ((mark, 'start'), (trim, 'trim')):
    assert step['if'] == "inputs.ccache == 'true' && inputs.ccache-seed == 'true' && inputs.save == 'true'"
    assert step['run'] == f'bash scripts/trim-ccache-seed.sh {phase} "$RUNNER_TEMP/ccache-seed-start"'
assert 'scripts/trim-ccache-seed.sh' in seed[True]['push']['paths']
assert restore['uses'].startswith('actions/cache/restore@')
pin = next(s for s in steps if s.get('id') == 'llvm-mingw-pin')
assert steps.index(pin) < steps.index(install)
assert install['env']['LLVM_MINGW_SHA256'] == '${{ steps.llvm-mingw-pin.outputs.sha256 }}'
prefix = '${{ steps.ccache-config.outputs.prefix }}'
arch_prefix = prefix + '${{ runner.arch }}-'
assert restore['with']['key'].startswith(arch_prefix)
assert restore['with']['restore-keys'].splitlines() == [arch_prefix, prefix]
def cache_prefix(target, pin):
    output = tmp / 'ccache-key-output'
    output.write_text('')
    env = dict(os.environ, TARGET=target, RUNNER_OS='Linux', RUNNER_IMAGE='ubuntu24',
               LLVM_MINGW_SHA256=pin, GITHUB_OUTPUT=str(output),
               GITHUB_ENV=str(tmp / 'ccache-env'), RUNNER_TEMP=str(tmp))
    result = subprocess.run(['bash', '-e', '-c', 'sudo() { :; }\n' + install['run']],
                            env=env, capture_output=True, text=True)
    return result.returncode, output.read_text()

for sha in ('a' * 64, 'b' * 64):
    assert cache_prefix('windows', sha) == (0, f'prefix=ccache-windows-Linux-ubuntu24-{sha}-\n')
assert cache_prefix('windows', '')[0] != 0
assert cache_prefix('linux', '') == (0, 'prefix=ccache-linux-Linux-ubuntu24-\n')
assert save['uses'].startswith('actions/cache/save@') and "inputs.save == 'true'" in save['if']
assert 'build-capture.sh --target "$TARGET"' in warm['run']
assert "steps.capture-tree.outputs.cache-hit == 'true'" in warm['if']
assert 'steps.ccache-cache.outputs.cache-matched-key' in warm['if']
assert seed['env']['CMAKE'] == 'cmake'
for job, target, feature in [('seed', 'linux', 'capture-build'), ('seed-libcxx', 'linux-libcxx', 'libcxx'),
                             ('seed-windows', 'windows', 'llvm-mingw'), ('seed-macos', 'macos', None)]:
    assert seed['jobs'][job]['if'] == "github.ref == 'refs/heads/main'"
    cfg = next(s['with'] for s in seed['jobs'][job]['steps'] if s.get('uses', '').endswith('rs-setup'))
    assert cfg['ccache'] == cfg['ccache-seed'] == cfg['save'] == 'true'
    assert feature is None or cfg[feature] == 'true'
    assert cfg['ccache-target'] == target
assert seed['jobs']['seed-windows']['runs-on'] == w['jobs']['windows-bundle']['runs-on']
assert seed['jobs']['seed-macos']['runs-on'] == '${{ matrix.runner }}'
assert seed['jobs']['seed-macos']['strategy']['matrix']['include'] == '${{ fromJSON(needs.plan-macos.outputs.macos_matrix) }}'
assert 'build-capture.sh --target macos --no-dev-paths' in warm['run']
for job in ('macos', 'macos-swap', 'windows-bundle'):
    steps = w['jobs'][job]['steps']
    cfg = next(s['with'] for s in steps if s.get('uses', '').endswith('rs-setup'))
    assert cfg['ccache'] == 'true' and cfg['ccache-target'] == ('windows' if job == 'windows-bundle' else 'macos')
    assert any('ccache -s' in s.get('run', '') for s in steps)
for job in w['jobs'].values():
    for step in job['steps']:
        assert not step.get('uses', '').startswith(('actions/cache/save@', 'actions/cache@'))
        assert step.get('with', {}).get('save') != 'true'
        assert step.get('with', {}).get('ccache-seed') != 'true'
cfg = next(s['with'] for s in w['jobs']['validate']['steps'] if s.get('uses', '').endswith('rs-setup'))
assert cfg['ccache'] == "${{ matrix.capture_build || matrix.id == 'capture-build' }}"
assert cfg['ccache-target'] == "${{ matrix.id == 'libcxx-control' && 'linux-libcxx' || 'linux' }}"
assert any('ccache -s' in s.get('run', '') for s in w['jobs']['validate']['steps'])
PYTEST
check "macOS installs and verifies the pinned ccache binary for the runner architecture" python3 - "$ROOT" "$TMP" <<'PYTEST'
import os, pathlib, re, subprocess, sys, tarfile, yaml
root, tmp = map(pathlib.Path, sys.argv[1:])
action = (root / '.github/actions/rs-setup/action.yml').read_text()
assert not re.search(r'\bbrew\b', action)
steps = yaml.safe_load(action)['runs']['steps']
install = next(s for s in steps if s.get('id') == 'ccache-config')['run']
assert 'https://github.com/ccache/ccache/releases/download/v4.14.4/ccache-4.14.4-darwin.tar.gz' in install
assert 'de1429cbcd37d761c5b01153aa99f6f7df7b9a6796d0bd6661bea72782954c72' in install
archive = tmp / 'ccache-release.tar.gz'
binary = tmp / 'ccache-test-binary'
binary.write_text('#!/bin/bash\n[ "$1" = --version ] && exit "$CCACHE_TEST_VERSION_RC"\nexit 2\n')
binary.chmod(0o755)
with tarfile.open(archive, 'w:gz') as tar:
    tar.add(binary, 'ccache-4.14.4-darwin/ccache')
stubs = '''
curl() {
  while [ "$1" != -o ]; do shift; done
  cp "$CCACHE_TEST_ARCHIVE" "$2"
}
shasum() { cat >/dev/null; return "$CCACHE_TEST_HASH_RC"; }
lipo() { [ "$1" = -archs ] && [ -f "$2" ] && printf '%s\n' "$CCACHE_TEST_ARCHES"; }
uname() { [ "$1" = -m ] && printf '%s\n' "$CCACHE_TEST_HOST"; }
'''

def install_on(arch, available, hash_rc=0, version_rc=0):
    path = tmp / 'ccache-path'
    path.write_text('')
    env = dict(os.environ, TARGET='macos', RUNNER_OS='macOS', RUNNER_IMAGE='macos15',
               RUNNER_TEMP=str(tmp), GITHUB_OUTPUT=str(tmp / 'ccache-config'),
               GITHUB_ENV=str(tmp / 'ccache-env'), GITHUB_PATH=str(path),
               CCACHE_TEST_ARCHIVE=str(archive), CCACHE_TEST_HOST=arch, CCACHE_TEST_ARCHES=available,
               CCACHE_TEST_HASH_RC=str(hash_rc), CCACHE_TEST_VERSION_RC=str(version_rc))
    result = subprocess.run(['bash', '-eo', 'pipefail', '-c', stubs + install],
                            env=env, capture_output=True, text=True)
    return result, path.read_text().strip()

for arch in ('x86_64', 'arm64'):
    result, path = install_on(arch, 'x86_64 arm64')
    assert result.returncode == 0 and (pathlib.Path(path) / 'ccache').is_file(), result
for result, path in (install_on('x86_64', 'arm64'), install_on('arm64', 'arm64', hash_rc=1),
                     install_on('arm64', 'arm64', version_rc=1)):
    assert result.returncode != 0 and not path, result
PYTEST
check "capture planning shares the Linux tree only with jobs that use it" python3 - "$ROOT" "$TMP" <<'PYTEST'
import json, pathlib, subprocess, sys, yaml
root, tmp = map(pathlib.Path, sys.argv[1:])
workflow = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())
jobs = workflow['jobs']
assert jobs['plan']['outputs']['capture_needed'] == '${{ steps.expand.outputs.capture_needed }}'
capture = jobs['capture']
assert capture['needs'] == 'plan'
assert capture['if'] == "${{ needs.plan.outputs.capture_needed == 'true' }}"
cfg = next(s['with'] for s in capture['steps'] if s.get('uses', '').endswith('rs-setup'))
assert cfg['capture-build'] == cfg['ccache'] == 'true' and cfg['ccache-target'] == 'linux'
for job in ('validate', 'macos-bundle'):
    assert jobs[job]['needs'] == ['plan', 'capture'] and '!cancelled()' in jobs[job]['if']
    assert 'needs.capture.result' not in jobs[job]['if']
    cfg = next(s['with'] for s in jobs[job]['steps'] if s.get('uses', '').endswith('rs-setup'))
    if job == 'validate':
        assert cfg['capture-build'] == cfg['capture-artifact'] == '${{ matrix.capture_build }}'
        assert cfg['ccache-artifact'] == "${{ matrix.id == 'capture-build' && needs.capture.result == 'success' }}"
    else:
        assert cfg['capture-artifact'] == cfg['capture-build'] == cfg['ccache'] == 'true'
        assert cfg['ccache-target'] == 'linux'

output = tmp / 'capture-plan'
def plan(runs):
    output.write_text('')
    subprocess.run([sys.executable, root / 'render-stream/scripts/lib/remote-matrix.py',
                    '--runs', json.dumps(runs), '--github-output', output], cwd=root, check=True)
    fields = dict(line.split('=', 1) for line in output.read_text().splitlines())
    return json.loads(fields['capture_needed']), json.loads(fields['matrix'])

tree_runs = ['pure', 'native-rust-gate1', 'g7-native', 'libcxx-control']
other_runs = ['pnpm-test', 'capture-build']
assert plan(other_runs)[0] is False
assert plan(['macos']) == (True, [])
assert plan(['windows']) == (True, [])
for run_id in tree_runs:
    assert plan([run_id])[0] is True, run_id
needed, rows = plan(tree_runs + other_runs + ['windows'])
assert needed and {row['id'] for row in rows if row['capture_build']} == set(tree_runs)
assert all(row['id'] != 'windows' for row in rows)
PYTEST
check "the capture producer supplies the audited CTest inputs and reports the verdict counts" python3 - "$ROOT" <<'PYTEST'
import os, pathlib, subprocess, sys, yaml
root = pathlib.Path(sys.argv[1])
workflow = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())
setup = yaml.safe_load((root / '.github/actions/rs-setup/action.yml').read_text())
cfg = next(s['with'] for s in workflow['jobs']['capture']['steps'] if s.get('uses', '').endswith('rs-setup'))
# The Basis round-trip and audio imports need the editor. Texture, flip-book and audio tests use the release template.
for feature in ('godot', 'templates'):
    assert cfg.get(feature) == 'true', feature
steps = setup['runs']['steps']
restore = next(s for s in steps if s.get('uses', '').endswith('capture-tree'))
assert all(next(i for i, s in enumerate(steps) if s.get('name') == name) < steps.index(restore)
           for name in ('Godot editor', 'Export templates'))
tree = yaml.safe_load((root / '.github/actions/capture-tree/action.yml').read_text())
build = next(s for s in tree['runs']['steps'] if s.get('name') == 'Capture build')

def capture_summary(rows, rc):
    env = dict(os.environ, CAPTURE_TEST_ROWS=rows, CAPTURE_TEST_RC=str(rc), CCACHE_DIR='')
    result = subprocess.run(['bash', '-eo', 'pipefail', '-c',
                             'bash() { printf "%s\\n" "$CAPTURE_TEST_ROWS"; return "$CAPTURE_TEST_RC"; }\n'
                             + build['run']], env=env, capture_output=True, text=True)
    assert result.returncode == rc, result
    return next(line for line in result.stdout.splitlines() if line.startswith('capture-ctest:'))

passed = '1/4 Test #1: good ......................   Passed    0.00 sec'
skipped = '2/4 Test #2: missing ...................***Skipped   0.00 sec'
failed = '3/4 Test #3: bad .......................***Failed    0.00 sec'
not_run = '4/4 Test #4: unavailable ...............***Not Run   0.00 sec'
assert capture_summary('\n'.join((passed, skipped)), 0) == 'capture-ctest: passed=1 skipped=1 failed=0'
assert capture_summary('\n'.join((passed, skipped, failed, not_run)), 8) == 'capture-ctest: passed=1 skipped=1 failed=2'
assert capture_summary('compile failed before CTest', 2) == 'capture-ctest: no test results'
PYTEST
check "capture artifacts preserve runtime files and fall back to local builds after both misses" python3 - "$ROOT" "$TMP" <<'PYTEST'
import os, pathlib, re, shutil, subprocess, sys, yaml
root, tmp = map(pathlib.Path, sys.argv[1:])
workflow = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())
setup = yaml.safe_load((root / '.github/actions/rs-setup/action.yml').read_text())
tree = yaml.safe_load((root / '.github/actions/capture-tree/action.yml').read_text())
assert setup['inputs']['capture-artifact']['default'] == setup['inputs']['ccache-artifact']['default'] == 'false'
setup_steps = setup['runs']['steps']
steps = tree['runs']['steps']
def step(id, steps=steps):
    return next(s for s in steps if s.get('id') == id)

capture = workflow['jobs']['capture']['steps']
pack = next(s for s in capture if s.get('name') == 'Archive capture build and compiler cache')
assert '-C render-stream/capture build' in pack['run']
assert 'ccache-linux' in pack['run']
cleanup = workflow['jobs']['cleanup']['steps'][-1]['run']
archives = {'capture-tree': 'capture-tree.tar.zst', 'capture-ccache': 'capture-ccache.tar'}
for artifact, archive in archives.items():
    upload = next(s for s in capture if s.get('with', {}).get('name') == artifact)
    assert upload['uses'].startswith('actions/upload-artifact@')
    assert 'if' not in upload and capture.index(pack) < capture.index(upload)
    assert upload['with']['retention-days'] == 1 and upload['with']['if-no-files-found'] == 'error'
    assert upload['with']['path'].endswith('/' + archive) and f'^{artifact}$' in cleanup
    if artifact == 'capture-tree':
        assert upload['with']['compression-level'] == 0
    action_steps = steps if artifact == 'capture-tree' else setup_steps
    download = step('download-' + artifact, action_steps)
    unpack = step(artifact, action_steps)
    assert download['uses'].startswith('actions/download-artifact@') and download['with']['name'] == artifact
    assert unpack['if'] == f"steps.download-{artifact}.outcome == 'success'"
    assert download['continue-on-error'] is True and unpack['continue-on-error'] is True
    assert archive in unpack['run'] and action_steps.index(download) < action_steps.index(unpack)

prepare = step('capture-key', setup_steps)
restore = next(s for s in setup_steps if s.get('uses', '').endswith('capture-tree'))
assert setup_steps.index(prepare) < setup_steps.index(restore)
assert prepare['if'] == "inputs.capture-build == 'true' || inputs.capture-artifact == 'true'"
assert restore['if'] == "inputs.capture-build == 'true'"
assert restore['with']['key'] == setup['outputs']['capture-key']['value'] == '${{ steps.capture-key.outputs.key }}'
producer_job, windows_job = (workflow['jobs'][name] for name in ('capture', 'windows-bundle'))
assert producer_job['runs-on'] == windows_job['runs-on']
assert producer_job['steps'][0]['with']['ref'] == windows_job['steps'][0]['with']['ref'] == '${{ inputs.sha }}'
build = next(s for s in steps if s.get('name') == 'Capture build')
ccache = next(s for s in steps if s.get('with', {}).get('path', '').endswith('/ccache-linux'))
clock = step('capture-tree-clock')
assert steps.index(step('capture-cache')) < steps.index(clock) < steps.index(step('download-capture-tree'))
assert step('capture-cache')['with']['key'] == '${{ inputs.key }}'
assert "steps.capture-cache.outputs.cache-hit != 'true'" in clock['if']
assert "inputs.capture-artifact == 'true'" in clock['if']
assert step('download-capture-tree')['if'] == "steps.capture-tree-clock.outcome == 'success'"
assert step('capture-tree')['env']['CAPTURE_TREE_START_S'] == '${{ steps.capture-tree-clock.outputs.start_s }}'
assert steps.index(step('capture-tree')) < steps.index(ccache) < steps.index(build)
assert ccache['if'] == ("inputs.ccache == 'true' && inputs.ccache-target != 'linux' && "
                        "steps.capture-cache.outputs.cache-hit != 'true' && steps.capture-tree.outcome != 'success'")
assert 'build-capture.sh' in build['run'] and 'export CCACHE_DIR="$RUNNER_TEMP/ccache-linux"' in build['run']
assert "steps.capture-cache.outputs.cache-hit != 'true'" in build['if']
assert "steps.capture-tree.outcome != 'success'" in build['if']
assert setup_steps.index(step('capture-ccache', setup_steps)) < setup_steps.index(step('ccache-cache', setup_steps))
assert "steps.capture-ccache.outcome != 'success'" in step('ccache-cache', setup_steps)['if']
assert "inputs.capture-build != 'true'" in step('download-capture-ccache', setup_steps)['if']

# Exercise the workflow's actual tar commands without building capture or starting a runner.
producer, consumer, runner_temp = (tmp / p for p in ('capture-producer', 'capture-consumer', 'runner-temp'))
capture_path = pathlib.Path('render-stream/capture')
binary = producer / capture_path / 'build/rs_ws_echo'
binary.parent.mkdir(parents=True)
binary.write_bytes(b'capture fixture')
binary.chmod(0o755)
os.utime(binary, (1700000000, 1700000000))
binary.with_name('echo-link').symlink_to(binary.name)
runtime_files = ('librender_stream_capture.so', 'render_stream_capture.gdextension',
                 'generated/config.h', 'CMakeCache.txt', 'CTestTestfile.cmake', 'nested/output')
intermediates = ('CMakeFiles/rs_ws_echo.dir/echo.cpp.o', 'nested/CMakeFiles/compile.d')
for name in runtime_files + intermediates:
    path = binary.parent / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(name)
(consumer / capture_path).mkdir(parents=True)
cache_dir = runner_temp / 'ccache-linux'
cache_dir.mkdir(parents=True)
(cache_dir / 'compile-result').write_bytes(b'cache fixture')
output = runner_temp / 'clock-output'
env = dict(os.environ, RUNNER_TEMP=str(runner_temp), CCACHE_DIR=str(cache_dir), GITHUB_OUTPUT=str(output))
source = producer / capture_path / 'source.cpp'
source.touch()
windows_obj = producer / capture_path / 'build-windows/generated/object.o'
windows_obj.parent.mkdir(parents=True)
windows_obj.touch()
windows_mtime = windows_obj.stat().st_mtime
env['CAPTURE_KEY'] = 'capture-build-Linux-ubuntu24-fixture/repo-sourcehash'
prepared = subprocess.run(['bash', '-e', '-c', prepare['run']], cwd=producer, env=env,
                          check=True, capture_output=True, text=True)
assert prepared.stdout.strip() == f'capture-tree: key={env["CAPTURE_KEY"]}'
assert output.read_text() == f'key={env["CAPTURE_KEY"]}\n'
assert source.stat().st_mtime < 1000000000
assert binary.stat().st_mtime == 1700000000 and windows_obj.stat().st_mtime == windows_mtime
output.unlink()
packed = subprocess.run(['bash', '-e', '-c', pack['run']], cwd=producer, env=env,
                        check=True, capture_output=True, text=True)
tree_archive = runner_temp / archives['capture-tree']
assert f'capture-tree: bytes={tree_archive.stat().st_size}' in packed.stdout
assert tree_archive.read_bytes()[:4] == bytes.fromhex('28b52ffd')
subprocess.run(['bash', '-e', '-c', clock['run']], cwd=consumer, env=env, check=True)
env['CAPTURE_TREE_START_S'] = output.read_text().strip().split('=', 1)[1]
shutil.rmtree(cache_dir)
for artifact, archive in archives.items():
    download_dir = runner_temp / f'{artifact}-artifact'
    download_dir.mkdir()
    (runner_temp / archive).rename(download_dir / archive)
    action_steps = steps if artifact == 'capture-tree' else setup_steps
    unpacked = subprocess.run(['bash', '-e', '-c', step(artifact, action_steps)['run']], cwd=consumer, env=env,
                              check=True, capture_output=True, text=True)
    if artifact == 'capture-tree':
        assert re.search(r'^capture-tree: download_unpack_s=\d+$', unpacked.stdout, re.M)

restored = consumer / binary.relative_to(producer)
assert restored.stat().st_mtime == 1700000000 and restored.stat().st_mode & 0o777 == 0o755
assert restored.with_name('echo-link').readlink() == pathlib.Path(restored.name)
assert restored.read_bytes() == b'capture fixture'
assert all((restored.parent / name).read_text() == name for name in runtime_files)
assert all(not (restored.parent / name).exists() for name in intermediates)
assert (cache_dir / 'compile-result').read_bytes() == b'cache fixture'
PYTEST
check "the seed runs on the validate jobs' image, and locally built native caches key on the image" python3 - "$ROOT" <<'PYTEST'
import pathlib, re, sys, yaml
root = pathlib.Path(sys.argv[1])
seed = yaml.safe_load((root / '.github/workflows/remote-cache-seed.yml').read_text())
validate = yaml.safe_load((root / '.github/workflows/remote-validate.yml').read_text())
images = {j.get('runs-on') for j in validate['jobs'].values() if 'ubuntu' in str(j.get('runs-on'))}
assert len(images) == 1 and 'latest' not in next(iter(images)), images
assert seed['jobs']['seed']['runs-on'] in images, (seed['jobs']['seed']['runs-on'], images)
steps = yaml.safe_load((root / '.github/actions/rs-setup/action.yml').read_text())['runs']['steps']
keys = {s['id']: s['with']['key'] for s in steps if s.get('id') in ('capture-cache', 'rs-core-ext-cache')}
keys['capture-cache'] = next(s for s in steps if s.get('id') == 'capture-key')['env']['CAPTURE_KEY']
assert len(keys) == 2 and all('steps.image.outputs.os' in k for k in keys.values()), keys
PYTEST
check "only the cleanup job and the janitor may write contents" bash -c \
	"[ \"\$(grep -c 'contents: write' '$ROOT/.github/workflows/remote-validate.yml')\" = 1 ]"
# the Trim artifact step must not follow symlinks (a run dir holds symlinks into
# itself and the source cache; python glob("**") looped on them and hung the job until cancelled).
check "trim step: no recursive glob over the run dir" bash -c "! grep -n 'glob.glob(sys.argv\\[2\\]' '$ROOT/.github/workflows/remote-validate.yml'"
check "trim step has a timeout-minutes" bash -c "grep -A3 'name: Trim artifact' '$ROOT/.github/workflows/remote-validate.yml' | grep -q 'timeout-minutes'"
walker="$TMP/walker.py"
python3 -I - "$ROOT/.github/workflows/remote-validate.yml" "$walker" <<'PY'
import re, sys
t = open(sys.argv[1]).read()
m = re.search(r"( +)def walk_files\(root, name\):\n((?:\1 .*\n)+)", t)
ind = len(m.group(1))
body = "\n".join(l[ind:] for l in (m.group(0)).splitlines())
open(sys.argv[2], "w").write("import os, sys\n" + body + "\nprint('\\n'.join(walk_files(sys.argv[1], sys.argv[2])))\n")
PY
sym="$TMP/symtree"
mkdir -p "$sym/run/g8ku/live" "$sym/run/g8kp"
echo x >"$sym/run/g8ku/live/stdout.log"
ln -s "$sym/run" "$sym/run/g8ku/loop"           # a cycle back to the root
ln -s "$sym/run/g8ku" "$sym/run/g8kp/sources"   # a sibling link
ln -s /nonexistent "$sym/run/dangling"
ln -s "$sym/run/g8ku/live/stdout.log" "$sym/run/g8kp/stdout.log"
check "trim walker finds the real file, follows no symlink, and terminates" bash -c "out=\$(timeout 20 python3 -I '$walker' '$sym/run' stdout.log) && [ \"\$out\" = '$sym/run/g8ku/live/stdout.log' ]"
check "the old glob form does loop or double-count here (the test is meaningful)" bash -c "n=\$(timeout 20 python3 -I -c \"import glob,sys; print(len(glob.glob(sys.argv[1]+'/**/stdout.log', recursive=True)))\" '$sym/run'); [ \"\${n:-99}\" -gt 1 ]"
if command -v actionlint >/dev/null 2>&1; then AL=actionlint; elif mise exec actionlint@latest -- actionlint -version >/dev/null 2>&1; then AL="mise exec actionlint@latest -- actionlint"; else AL=""; fi
if [ -n "$AL" ]; then
	check "actionlint is clean" bash -c "cd '$ROOT' && $AL .github/workflows/remote-validate.yml .github/workflows/remote-run-janitor.yml .github/workflows/remote-cache-seed.yml .github/workflows/native-release.yml"
else
	echo "note: actionlint unavailable, skipped"
fi

echo
if [ "$fail" -eq 0 ]; then
	echo "remote-validate self-test: $pass checks passed, 0 failures"
else
	echo "remote-validate self-test: $pass passed, $fail FAILED" >&2
	exit 1
fi

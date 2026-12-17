#!/usr/bin/env bash
# Exercise the bench through fake Callgrind and Godot executables with controlled costs and evidence.
set -uo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
B="$SCRIPT_DIR/bench-capture-instr.sh"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
pass=0 fail=0

cat >"$T/valgrind" <<'FAKE'
#!/usr/bin/env bash
set -euo pipefail
test "$1" = --command-line-only=yes
shift
if [ "$1" = --version ]; then
	echo valgrind-fake
	exit 0
fi
for expected in --tool=callgrind --cache-sim=no --branch-sim=no --separate-threads=no --dump-instr=no; do
	test "$1" = "$expected"
	shift
done
[[ "$1" == --callgrind-out-file=* ]]
profile_path="${1#*=}"
if [[ "${profile_path//%%/}" == *%* ]]; then
	echo "unescaped percent in Callgrind output path" >&2
	exit 1
fi
export FAKE_CALLGRIND_OUT="${profile_path//%%/%}"
shift
exec "$@"
FAKE

cat >"$T/template" <<'FAKE'
#!/usr/bin/env python3
import json
import os
from pathlib import Path
import sys

env = os.environ
assert sys.argv[1:5] == ["--headless", "--fixed-fps", "60", "--path"]
assert Path(sys.argv[5]).name == "capture-scale"
assert env["RS_FIXTURE_ARM"] == "born"
assert env["GRC_TEXTURE_WORKERS"] == env["GRC_FILE_WRITER"] == "sync"
assert "GRC_LIVE_LISTEN" not in env
extension = Path(env["GRC_EXTENSION"])
library = extension.parent / json.loads(extension.read_text().split(" = ", 1)[1])
case = library.stem
frames = int(env["RS_FIXTURE_QUIT_FRAME"])
evidence = Path(env["GRC_EVIDENCE_DIR"])
label = evidence.parent.name
scenario = evidence.parent.parent.name
delta = {"regression": 11, "improvement": -20, "boundary": 19}.get(case, 0)
if case == "medians":
    delta = {"new-1": -20, "new-2": 0, "new-3": 1000}[label]
outside_target = 1 if case == "zero" else 2

profile = f"""# callgrind format
positions: line
events: Ir
summary: {962 + delta}
ob=(1) /engine
fn=(1) engine
1 7
cob=({outside_target}) {library if outside_target == 2 else '/engine'}
cfn=(2) (anonymous namespace)::entry() [clone .isra.0]
calls=1 10
* {950 + delta}
fn=(3) host
2 9
cob=({outside_target})
cfn=(4) entry_impl::helper() [clone .cold]
calls=1 17
* 50
ob={library}
fn=(2)
10 {100 + delta}
cfn=(5) entry_impl::helper().part.2 [clone .cold]
calls=1 12
* 850
fn=(5)
12 791
cob=(1)
cfn=(3)
calls=1 2
* 59
fn=(4)
17 50
ob=(1)
fn=(1)
3 5
"""
total_self = 962 + delta
if scenario in {"plt-stub", "unresolved-entry"}:
    total_self = 101
    profile = f"""# callgrind format
positions: line
events: Ir
summary: {total_self}
ob=(1) /engine
fn=(1) driver
1 1
cob=(2) {library}
cfn=(2) capture()
calls=1 1
* 100
ob=(2)
fn=(2)
1 10
cob=(3) ???
cfn=(3) 0x000000000e230760
calls=1 1
* 90
ob=(3)
fn=(3)
1 2
cob=(2)
cfn=(4) nested()
calls=1 1
* 88
ob=(2)
fn=(4)
1 88
"""
    if scenario == "unresolved-entry":
        profile += """ob=(1)
fn=(1)
cob=(3)
cfn=(3)
calls=1 1
* 90
"""
if scenario in {"hidden-frame", "small-entry", "cutoff-entry", "entry-spread", "item-limit"}:
    candidate = label.startswith("new-")
    frame = 1000
    hooks = 6000
    tiny = 4999
    texture = 988001
    if scenario == "hidden-frame" and candidate:
        frame = 1500
    if scenario == "small-entry" and candidate:
        tiny = 9999
    if scenario == "cutoff-entry":
        tiny = 5100 if candidate else 5000
        texture -= 1
    if scenario in {"entry-spread", "item-limit"}:
        frame = 1250 if candidate else (1100 if label == "old-2" else 1000)
    if scenario == "item-limit" and candidate:
        hooks = 6120
    entries = [
        ("grc::(anonymous namespace)::on_frame() [clone .isra.0]", frame // 2),
        ("grc::entry_impl::on_frame() [clone .cold]", frame - frame // 2),
        ("grc::entry_impl::AttachmentThunk<1, &grc::entry_impl::hook_draw>::call()", hooks),
        ("grc::entry_impl::AttachmentThunk<2, &grc::entry_impl::hook_texture_2d_create>::call()", texture),
        ("tiny()", tiny),
    ]
    total_self = 1 + sum(cost for _, cost in entries)
    lines = ["# callgrind format", "positions: line", "events: Ir", f"summary: {total_self}",
             "ob=(1) /engine", "fn=(1) driver", "1 1"]
    for ident, (name, cost) in enumerate(entries, 2):
        obj = f"(2) {library}" if ident == 2 else "(2)"
        lines.extend([f"cob={obj}", f"cfn=({ident}) {name}", "calls=1 1", f"* {cost}"])
    lines.append("ob=(2)")
    for ident, (_, cost) in enumerate(entries, 2):
        lines.extend([f"fn=({ident})", f"1 {cost}"])
    profile = "\n".join(lines) + "\n"
if case != "truncated":
    profile += f"\ntotals: {total_self + (case == 'bad-total')}\n"
Path(env["FAKE_CALLGRIND_OUT"]).write_text(profile)

def write_json(path, value):
    path.write_text(json.dumps(value))

if case != "refused":
    (evidence / "armed.marker").touch()
stream = {
    "status": "closed",
    "reason": "write failed" if case == "partial" else None,
    "transactions": 119 if case == "unequal-transactions" else 120,
}
if case == "unequal-coalesced":
    stream["texture_workers"] = {"coalesced": 1}
write_json(evidence / "result.json", {
    "schema": "render-stream-capture-result/1",
    "status": "refused" if case == "refused" else "armed",
    "stream": stream,
})
write_json(evidence / "at-rest.json", {"texture_workers": "2" if case == "async" else "sync"})
write_json(evidence / "perf.json", {
    "schema": "render-stream-capture-perf/1",
    "histograms": {"frame_callback_us": {"count": frames - (case == "short")}},
})
write_json(Path(env["RS_SCALE_REPORT"]), {"frames": frames - 121 - (case == "fixture-short")})
Path(env["GRC_STREAM_PATCH_OUT"]).write_text("fake stream")
store = Path(env["GRC_RESOURCE_STORE_DIR"])
store.mkdir()
if case != "empty-store":
    (store / "resource").write_text("fake resource")
if label == "old-1" and scenario == "library-change":
    library.write_text("rebuilt\n")
if label == "old-1" and scenario == "descriptor-change":
    replacement = library.with_name("replacement.so")
    replacement.write_bytes(library.with_name("improvement.so").read_bytes())
    extension.with_name("improvement.gdextension").write_text(
        f"[libraries]\nlinux.x86_64 = {json.dumps(replacement.name)}\n"
    )
FAKE
chmod +x "$T/valgrind" "$T/template"

export RS_BENCH_VALGRIND="$T/valgrind" RIG_HEAVY_DISABLE=1

run() {
	local name="$1" variant="$2"
	shift 2
	for lib in base "$variant"; do
		printf '%s\n' "$lib" >"$T/$lib.so"
		printf '[libraries]\nlinux.x86_64 = "%s.so"\n' "$lib" >"$T/$lib.gdextension"
	done
	bash "$B" --old "$T/base.gdextension" --new "$T/$variant.gdextension" \
		--binary "$T/template" --out "$T/$name" "$@"
}

expect() {
	local name="$1" variant="$2" want="$3" pattern="$4" rc=0
	shift 4
	run "$name" "$variant" "$@" >"$T/$name.log" 2>&1 || rc=$?
	if [ "$rc" = "$want" ] && grep -Fq -- "$pattern" "$T/$name.log"; then
		pass=$((pass + 1))
		echo "ok   $name"
	else
		fail=$((fail + 1))
		echo "FAIL $name (expected exit $want and '$pattern', got exit $rc)"
		tail -12 "$T/$name.log"
	fi
}

mkdir "$T/pass" "$T/nonempty-out" "$T/hidden-out"
printf 'keep\n' >"$T/nonempty-out/existing"
printf 'keep\n' >"$T/hidden-out/.existing"
expect pass base 0 "OK:"
expect nonempty-out base 2 "output directory must be empty"
expect hidden-out base 2 "output directory must be empty"
expect '100%ready' base 0 "OK:"
expect library-change improvement 1 "INCOMPLETE: library changed after leg" --repeats 2
expect descriptor-change improvement 1 "INCOMPLETE: library changed before leg"
comma_locale=
while IFS= read -r candidate; do
	if [ "$(LC_ALL="$candidate" locale decimal_point)" = , ]; then
		comma_locale="$candidate"
		break
	fi
done < <(locale -a)
if [ -n "$comma_locale" ]; then
	LC_ALL="$comma_locale" expect decimal-comma base 0 "OK:"
else
	echo "skip decimal-comma (no installed comma-decimal locale)"
fi
expect boundary boundary 0 "OK:" --frames 122 --threshold 2
expect regression regression 1 "REGRESSION:"
expect threshold-override regression 0 "OK:" --threshold 2
expect improvement improvement 0 "IMPROVEMENT:"
expect median medians 0 "OK:" --repeats 3
RS_BENCH_VALGRIND="$T/nonexistent" expect missing-valgrind base 3 "is not installed"
expect missing-value base 2 "missing value for --old" --old
expect too-few-frames base 2 "--frames must be an integer >= 122" --frames 121
expect truncated truncated 1 "missing trailing Callgrind totals"
expect bad-total bad-total 1 "do not match self costs"
expect async async 1 "expected 'sync'"
expect refused refused 1 "capture did not arm"
expect short short 1 "frame callback count 240, expected 241"
expect zero zero 1 "capture Ir is zero"
expect partial partial 1 "reason='write failed'"
expect unequal-transactions unequal-transactions 1 "new-1=119 transactions/0 coalesced"
expect unequal-coalesced unequal-coalesced 1 "new-1=120 transactions/1 coalesced"
expect fixture-short fixture-short 1 "fixture reported 119 intervals, expected 120"
expect empty-store empty-store 1 "resource store was not written"
expect plt-stub base 0 "old-1: 100 Ir"
expect unresolved-entry base 0 "old-1: 188 Ir"
expect hidden-frame base 1 "over limit: frame"
expect small-entry base 0 "OK:"
expect cutoff-entry base 1 "over limit: tiny()"
expect entry-spread base 0 "OK:" --repeats 2
expect item-limit base 1 "over limit: hooks" --repeats 2

if python3 - "$T" <<'PY'
import hashlib
import json
from pathlib import Path
import re
import sys

root = Path(sys.argv[1])

for name, filename in (("nonempty-out", "existing"), ("hidden-out", ".existing")):
    files = list((root / name).iterdir())
    assert [file.name for file in files] == [filename], files
    assert files[0].read_text() == "keep\n"

def read(name):
    return json.loads((root / name / "bench-capture-instr.json").read_text())

def result(name):
    check, = json.loads((root / name / "result.json").read_text())["checks"]
    return check

def sha256(text):
    return hashlib.sha256(text.encode()).hexdigest()

changed = read("library-change")
assert [run["run"] for run in changed["old"]["runs"]] == ["old-1"]
assert not changed["new"]["runs"]
error = changed["old"]["runs"][0]["error"]
assert str(root / "base.so") in error
assert sha256("base\n") in error and sha256("rebuilt\n") in error
assert result("library-change")["status"] == "incomplete"
changed = read("descriptor-change")
error = changed["new"]["runs"][0]["error"]
assert str(root / "improvement.so") in error and str(root / "replacement.so") in error
assert sha256("improvement\n") in error
assert result("descriptor-change")["status"] == "incomplete"
assert not (root / "descriptor-change" / "new-1" / "scale-report.json").exists()

report = read("pass")
old = report["old"]
run = old["runs"][0]
assert old["library_sha256"] == hashlib.sha256(b"base\n").hexdigest()
assert old["valgrind"] == "valgrind-fake"
assert old["ir"] == run["ir"] == 1000, run["ir"]
assert run["entry_points"] == {"<impl>::entry()": 950, "<impl>::helper()": 50}
assert run["skipped_unknown_caller"] == {"arcs": 0, "inclusive_ir": 0}
assert run["frames"] == 241 and run["intervals"] == 120
assert read("boundary")["requested_frames"] == 122
assert read("boundary")["items"]["entry_points"]["<impl>::entry()"]["delta_pct"] == 2
assert run["coalesced"] == 0 and run["transactions"] == 120
assert run["top_functions"] == [
    {"name": "<impl>::entry()", "self_ir": 100, "inclusive_ir": 950},
    {"name": "<impl>::helper()", "self_ir": 841, "inclusive_ir": 900},
], run["top_functions"]
assert read("regression")["delta_functions"] == [{
    "name": "<impl>::entry()", "old_self_ir": 100, "new_self_ir": 111, "delta_self_ir": 11,
    "old_inclusive_ir": 950, "new_inclusive_ir": 961, "delta_inclusive_ir": 11,
}]
median = read("median")
assert median["new"]["ir"] == 1000
assert [r["ir"] for r in median["new"]["runs"]] == [980, 1000, 2000]
assert re.findall(r"running (\S+)", (root / "median.log").read_text()) == [
    "old-1", "new-1", "old-2", "new-2", "old-3", "new-3",
]
plt = read("plt-stub")["old"]["runs"][0]
assert plt["entry_points"] == {"capture()": 100}
assert plt["skipped_unknown_caller"] == {"arcs": 1, "inclusive_ir": 88}
assert plt["unresolved_callers"] == {"capture_local": 1, "counted_as_entries": 0}
assert plt["functions"]["nested()"]["self_ir"] == 88
external = read("unresolved-entry")["old"]["runs"][0]
assert external["entry_points"] == {"capture()": 100, "nested()": 88}
assert external["skipped_unknown_caller"] == {"arcs": 0, "inclusive_ir": 0}
assert external["unresolved_callers"] == {"capture_local": 0, "counted_as_entries": 1}

hidden = read("hidden-frame")
frame_name = "grc::<impl>::on_frame()"
texture_name = "grc::<impl>::AttachmentThunk<2, &grc::<impl>::hook_texture_2d_create>::call()"
assert hidden["old"]["runs"][0]["entry_points"][frame_name] == 1000
assert hidden["old"]["runs"][0]["groups"] == {"frame": 1000, "hooks": 6000}
assert hidden["items"]["total"]["passed"] and hidden["items"]["total"]["delta_pct"] == 0.05
assert hidden["items"]["groups"]["frame"]["delta_pct"] == 50
assert hidden["items"]["groups"]["frame"]["limit_pct"] == 1
assert hidden["items"]["entry_points"][texture_name]["judged"]
assert result("hidden-frame")["failed_items"] == ["frame"]
assert "total +0.0500%" in result("hidden-frame")["detail"]
assert "frame +50.0000%, hooks +0.0000%" in result("hidden-frame")["detail"]

tiny = read("small-entry")["items"]["entry_points"]["tiny()"]
assert tiny["old_median_ir"] == 4999 and tiny["new_median_ir"] == 9999
assert not tiny["judged"] and tiny["passed"] is None
cutoff = read("cutoff-entry")["items"]
assert cutoff["total"]["old_median_ir"] == 1000000
assert cutoff["entry_points"]["tiny()"]["old_median_ir"] == 5000
assert result("cutoff-entry")["failed_items"] == ["tiny()"]

spread = read("entry-spread")["items"]
frame = spread["groups"]["frame"]
assert frame["old_median_ir"] == 1050 and frame["new_median_ir"] == 1250
assert frame["old_spread_pct"] == 10 and frame["limit_pct"] == 30 and frame["passed"]
assert spread["total"]["limit_pct"] == spread["groups"]["hooks"]["limit_pct"] == 1
assert result("item-limit")["failed_items"] == [
    "hooks", "grc::<impl>::AttachmentThunk<1, &grc::<impl>::hook_draw>::call()",
]

for name, metric, count in (("unequal-transactions", "transactions", 119),
                            ("unequal-coalesced", "coalesced", 1)):
    check = result(name)
    assert check["status"] == "incomplete" and not check["passed"]
    assert check["counts"]["new-1"][metric] == count
    assert "ir" not in read(name)["new"]
PY
then
	pass=$((pass + 1))
	echo "ok   profile totals, normalized functions, interleaving and verdict evidence"
else
	fail=$((fail + 1))
	echo "FAIL profile totals, normalized functions, interleaving or verdict evidence"
fi
echo "self-test-bench-capture-instr: $pass passed, $fail failed"
[ "$fail" = 0 ]

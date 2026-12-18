#!/usr/bin/env python3
"""Read Callgrind profiles and judge the capture instruction-count bench."""

import argparse
from collections import Counter, defaultdict
from decimal import Decimal
from fnmatch import fnmatchcase
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import re
from statistics import median
import sys


COMPRESSED = re.compile(r"^\((\d+)\)(?: (.*))?$")
IMPL_NAMESPACE = re.compile(r"\(anonymous namespace\)|\b\w+_impl(?=::)")
CLONE_SUFFIX = re.compile(r"(?:\s+\[clone [^\]]+\]|\.(?:isra|constprop|part|cold|llvm)(?:\.\w+)*)+$")
FRAME_ENTRY = re.compile(r"(?:^|::)on_frame\(\)$")
HOOK_ENTRY = re.compile(r"(?:^|::)AttachmentThunk<(.+)>::call\(")
TEXTURE_CREATE_HOOK = re.compile(r"\bhook_texture_2d_create\b")
MIN_ENTRY_SHARE = Fraction("0.005")
# Source items are smaller than whole entry points by construction (one file family's own lines), so they use
# a lower cutoff: high enough that an item with only a sliver of capture work is reported, not judged.
MIN_SOURCE_SHARE = Fraction("0.001")
UNRESOLVED_OBJECTS = ("", "???")
SOURCE_ITEMS = {"src:rs_adopt": "rs_adopt*", "src:hooks": "hooks*"}


def expand_name(value, names):
    match = COMPRESSED.fullmatch(value)
    if match is None:
        return value
    key, name = match.groups()
    if name is not None:
        names[key] = name
    if key not in names:
        raise ValueError(f"Callgrind name id {key} used before definition")
    return names[key]


def normalize(name):
    return CLONE_SUFFIX.sub("", IMPL_NAMESPACE.sub("<impl>", name))


def entry_groups(entry_points):
    groups = {"frame": 0, "hooks": 0}
    for name, cost in entry_points.items():
        if FRAME_ENTRY.search(name):
            groups["frame"] += cost
        elif (hook := HOOK_ENTRY.search(name)) and not TEXTURE_CREATE_HOOK.search(hook[1]):
            groups["hooks"] += cost
    return groups


def parse_profile(path, library):
    objects = {}
    functions = {}
    files = {}
    self_cost = Counter()
    source_cost = Counter()
    call_cost = Counter()
    entry_points = Counter()
    unresolved_incoming = {}
    unresolved_outgoing = defaultdict(list)
    obj = name = source = ""
    callee_obj = callee_name = None
    pending_call = False
    total_self = 0
    positions = 1
    events = []
    last = ""

    with path.open(encoding="utf-8", errors="replace") as profile:
        for raw in profile:
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if last.startswith("totals:"):
                raise ValueError("data follows Callgrind totals")
            last = line
            if pending_call:
                if line[0] not in "0123456789*+-":
                    raise ValueError("Callgrind calls= record is missing its cost")
                cost = int(line.split()[positions])
                target_obj = obj if callee_obj is None else callee_obj
                if target_obj in UNRESOLVED_OBJECTS:
                    unresolved_incoming[callee_name] = (
                        obj == library and unresolved_incoming.get(callee_name, True)
                    )
                if obj == library:
                    call_cost[name] += cost
                elif target_obj == library:
                    callee = normalize(callee_name)
                    if obj in UNRESOLVED_OBJECTS:
                        unresolved_outgoing[name].append((callee, cost))
                    else:
                        entry_points[callee] += cost
                pending_call = False
                # An arc without cob stays in the caller's object.
                callee_obj = callee_name = None
            elif line.startswith("ob="):
                obj = expand_name(line[3:], objects)
            elif line.startswith("cob="):
                callee_obj = expand_name(line[4:], objects)
            elif line.startswith("fn="):
                name = expand_name(line[3:], functions)
                if obj == library:
                    name = normalize(name)
            elif line.startswith("cfn="):
                callee_name = expand_name(line[4:], functions)
            elif line.startswith(("fl=", "fi=", "fe=")):
                source = expand_name(line[3:], files).rsplit("/", 1)[-1]
            elif line.startswith(("cfl=", "cfi=")):
                # Callee directives share file IDs with the caller but leave its source active.
                expand_name(line[4:], files)
            elif line.startswith("calls="):
                if callee_name is None:
                    raise ValueError("Callgrind calls= record is missing its callee")
                pending_call = True
            elif line[0] in "0123456789*+-":
                cost = int(line.split()[positions])
                total_self += cost
                if obj == library:
                    self_cost[name] += cost
                    if source:
                        source_cost[source] += cost
            elif line.startswith("positions:"):
                positions = len(line.split()) - 1
            elif line.startswith("events:"):
                events = line.split()[1:]

    if events != ["Ir"]:
        raise ValueError(f"expected Callgrind events: Ir, got {events}")
    if pending_call or not last.startswith(("totals:", "summary:")):
        raise ValueError("missing trailing Callgrind totals")
    reported = int(last.split(":", 1)[1])
    if reported != total_self:
        raise ValueError(f"Callgrind totals {reported} do not match self costs {total_self}")

    local_callers = skipped_arcs = skipped_ir = 0
    for caller, arcs in unresolved_outgoing.items():
        # Classify after reading every incoming arc, including arcs later in the profile.
        if unresolved_incoming.get(caller):
            local_callers += 1
            skipped_arcs += len(arcs)
            skipped_ir += sum(cost for _, cost in arcs)
        else:
            for callee, cost in arcs:
                entry_points[callee] += cost

    capture_ir = sum(entry_points.values())
    if capture_ir <= 0:
        raise ValueError("capture Ir is zero")

    return {
        "ir": capture_ir,
        "entry_points": dict(sorted(entry_points.items())),
        "groups": entry_groups(entry_points),
        "source_items": {
            name: sum(cost for source, cost in source_cost.items() if fnmatchcase(source, pattern))
            for name, pattern in SOURCE_ITEMS.items()
        },
        "top_sources": [
            {"name": source, "self_ir": cost}
            for source, cost in sorted(source_cost.items(), key=lambda item: (-item[1], item[0]))[:30]
        ],
        "skipped_unknown_caller": {"arcs": skipped_arcs, "inclusive_ir": skipped_ir},
        "unresolved_callers": {
            "capture_local": local_callers,
            "counted_as_entries": len(unresolved_outgoing) - local_callers,
        },
        "functions": {
            name: {"self_ir": self_cost[name], "inclusive_ir": self_cost[name] + call_cost[name]}
            for name in sorted(self_cost.keys() | call_cost.keys())
        },
    }


def library_for(extension):
    """Resolve the built Linux x86-64 library selected by the capture descriptor."""
    in_libraries = False
    for raw in extension.read_text().splitlines():
        line = raw.strip()
        if line.startswith("["):
            in_libraries = line == "[libraries]"
        key, sep, value = line.partition("=")
        if in_libraries and sep and key.strip() == "linux.x86_64":
            library = (extension.parent / json.loads(value.strip())).resolve(strict=True)
            if library.is_file():
                return library
    raise ValueError(f"no linux.x86_64 library in {extension}")


def verify_library(extension, library, library_sha256, phase):
    actual_library = actual_sha256 = "unavailable"
    detail = ""
    try:
        path = library_for(extension)
        actual_library = str(path)
        digest = hashlib.sha256()
        with path.open("rb") as source:
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                digest.update(chunk)
        actual_sha256 = digest.hexdigest()
    except (OSError, RuntimeError, TypeError, ValueError) as error:
        detail = f" ({error})"
    if (actual_library, actual_sha256) != (library, library_sha256):
        raise ValueError(
            f"library changed {phase} leg: expected path {library!r}, SHA-256 {library_sha256}; "
            f"actual path {actual_library!r}, SHA-256 {actual_sha256}{detail}"
        )


def read_json(path):
    return json.loads(path.read_text())


def positive_int(value):
    return type(value) is int and value > 0


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def top_functions(functions):
    names = sorted(functions, key=lambda name: (-functions[name]["inclusive_ir"], name))
    return [{"name": name, **functions[name]} for name in names[:30]]


def collect_adoption(stream, settings):
    adoption = stream.get("gate8", {}).get("adopt_stats")
    require(adoption is not None, "capture result has no stream.gate8.adopt_stats")
    require(adoption["ran"] is True and adoption["error"] is None,
            f"adoption refused (ran={adoption['ran']!r}, error={adoption['error']!r})")
    scene = settings["scene"]
    items = adoption["items"]
    require(type(items) is int and items >= scene["nodes"],
            f"adopted item count {items!r}, expected at least {scene['nodes']}")
    resources = adoption["resources"]
    for name in ("textures", "meshes"):
        require(positive_int(resources[name]), f"no lazily adopted {name} (count={resources[name]!r})")
    # Each material uses its own shader with a tint and the configured floats.
    # Every other material also has one non-default instance uniform on its item.
    materials = scene["node_materials"]
    expected = {"shader_materials": materials, "shaders": materials,
                "params": materials * (scene["params"] + 1), "instance_params": materials // 2}
    resolved = adoption["material_adoption"]
    for name, count in expected.items():
        require(type(resolved[name]) is int and resolved[name] == count,
                f"adopted {name} count {resolved[name]!r}, expected {count}")
    for counters, names in (
        (resources, ("textures_refused", "meshes_refused")),
        (resolved, ("materials_refused", "shaders_refused", "shaders_include_refused")),
    ):
        for name in names:
            require(type(counters[name]) is int and counters[name] == 0,
                    f"adoption refused resources ({name}={counters[name]!r})")
    staged = adoption["staged"]
    require(staged["budget_us"] == settings["adopt_frame_budget_us"],
            f"unexpected adoption frame budget: {staged['budget_us']!r} us")
    require(staged["frames_to_drain"] == 1 and staged["pending"] == 0,
            f"adoption did not drain in the arm frame "
            f"(frames_to_drain={staged['frames_to_drain']!r}, pending={staged['pending']!r})")
    return {
        "items": items,
        "items_with_materials": adoption["materials"],
        "textures": resources["textures"],
        "meshes": resources["meshes"],
        **{name: resolved[name] for name in expected},
        "staged": staged,
    }


def collect_run(run_dir, library, frames, settings):
    evidence = run_dir / "evidence"
    require((evidence / "armed.marker").is_file(), "capture did not arm (no armed.marker)")
    capture = read_json(evidence / "result.json")
    require(capture["status"] == "armed", f"capture status={capture['status']!r}")
    stream = capture["stream"]
    require(stream["status"] == "closed" and stream["reason"] is None,
            f"stream did not close cleanly (status={stream['status']!r}, reason={stream['reason']!r})")
    transactions = stream["transactions"]
    require(positive_int(transactions), f"invalid stream transaction count: {transactions!r}")
    workers = read_json(evidence / "at-rest.json")["texture_workers"]
    require(workers == "sync", f"texture_workers={workers!r}, expected 'sync'")
    coalesced = stream.get("texture_workers", {}).get("coalesced", 0)
    require(type(coalesced) is int and coalesced >= 0, f"invalid coalesced count: {coalesced!r}")
    callbacks = read_json(evidence / "perf.json")["histograms"]["frame_callback_us"]["count"]
    # The loader arms in _process before the capture callback of frame K. The callback also runs
    # on the quit frame, so late arm counts K through frames inclusive (frames - K + 1).
    expected_callbacks = frames if settings["arm_frame"] is None else frames - settings["arm_frame"] + 1
    require(type(callbacks) is int and callbacks == expected_callbacks,
            f"frame callback count {callbacks!r}, expected {expected_callbacks}")
    intervals = read_json(run_dir / "scale-report.json")["frames"]
    # The fixture starts measuring intervals after taking its frame 121 timestamp.
    require(type(intervals) is int and intervals == frames - 121,
            f"fixture reported {intervals!r} intervals, expected {frames - 121}")
    stream_file = run_dir / "recording-patch.rs24"
    require(stream_file.is_file() and stream_file.stat().st_size > 0, "stream file was not written")
    store = run_dir / "store"
    require(store.is_dir() and any(file.is_file() and file.stat().st_size > 0
                                   for file in store.rglob("*")), "resource store was not written")
    adoption = None
    if settings["workload"] == "adopt":
        # The synchronous patch sink writes one transaction per callback unless publication is
        # held. Pending adoption on the arm frame suppresses that frame's transaction.
        require(transactions == expected_callbacks,
                f"adopt stream transaction count {transactions}, expected {expected_callbacks}")
        adoption = collect_adoption(stream, settings)
    profile = parse_profile(run_dir / "callgrind.out", library)
    if adoption is not None:
        require(profile["source_items"]["src:rs_adopt"] > 0, "adoption source Ir (src:rs_adopt) is zero")
    return {
        **profile,
        "adoption": adoption,
        "top_functions": top_functions(profile["functions"]),
        "frames": callbacks,
        "intervals": intervals,
        "transactions": transactions,
        "coalesced": coalesced,
    }


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n")


def record_failure(run_dir, run, error):
    run["error"] = str(error)
    write_json(run_dir / "run.json", run)
    print(f"bench-capture-instr: {run_dir.name}: INCOMPLETE: {run['error']}", file=sys.stderr)
    return 1


def check_library(run_dir, extension, library, library_sha256, settings):
    try:
        verify_library(extension, library, library_sha256, "before")
    except ValueError as error:
        return record_failure(run_dir, {"run": run_dir.name, "wall_s": 0, "exit_code": 1, **settings}, error)
    return 0


def record(run_dir, extension, library, library_sha256, settings, frames, exit_code, wall_s):
    run = {"run": run_dir.name, "wall_s": wall_s, "exit_code": exit_code, **settings}
    try:
        verify_library(extension, library, library_sha256, "after")
        require(exit_code == 0, f"Callgrind/fixture exited {exit_code}")
        run.update(collect_run(run_dir, library, frames, settings))
    except (ValueError, OSError, KeyError, IndexError, TypeError) as error:
        return record_failure(run_dir, run, error)
    write_json(run_dir / "run.json", run)
    print(f"bench-capture-instr: {run_dir.name}: {run['ir']} Ir, {run['transactions']} transactions, "
          f"{run['coalesced']} coalesced, {wall_s} s")
    return 0


def function_medians(runs):
    by_name = [run["functions"] for run in runs]
    names = set().union(*by_name)
    return {
        name: {
            metric: median(functions.get(name, {}).get(metric, 0) for functions in by_name)
            for metric in ("self_ir", "inclusive_ir")
        }
        for name in names
    }


def function_deltas(old, new):
    rows = []
    for name in old.keys() | new.keys():
        row = {"name": name}
        for metric in ("self_ir", "inclusive_ir"):
            row[f"old_{metric}"] = old.get(name, {}).get(metric, 0)
            row[f"new_{metric}"] = new.get(name, {}).get(metric, 0)
            row[f"delta_{metric}"] = row[f"new_{metric}"] - row[f"old_{metric}"]
        if row["delta_inclusive_ir"] or row["delta_self_ir"]:
            rows.append(row)
    return sorted(rows, key=lambda row: (-abs(row["delta_inclusive_ir"]),
                                         -abs(row["delta_self_ir"]), row["name"]))[:30]


def item_verdict(old_values, new_values, threshold, min_old_ir=0):
    old, new = median(old_values), median(new_values)
    low, high = min(old_values), max(old_values)
    # A zero-to-positive baseline range has unbounded relative spread.
    spread = Fraction(100 * (high - low), low) if low else (None if high else Fraction(0))
    limit = None if spread is None else max(threshold, 3 * spread)
    delta = 100 * (Fraction(new) / Fraction(old) - 1) if old else (None if new else Fraction(0))
    judged = old >= min_old_ir
    # A zero median has a zero instruction budget, even if an old repeat was nonzero.
    within_limit = (limit is None or delta <= limit) if old else new == 0
    return {
        "old_median_ir": old,
        "new_median_ir": new,
        "delta_pct": None if delta is None else float(delta),
        "old_spread_pct": None if spread is None else float(spread),
        "limit_pct": None if limit is None else float(limit),
        "judged": judged,
        "passed": within_limit if judged else None,
    }


def compare_items(old_runs, new_runs, threshold):
    threshold = Fraction(threshold)
    total = item_verdict([run["ir"] for run in old_runs], [run["ir"] for run in new_runs], threshold)
    groups = {
        name: item_verdict([run["groups"][name] for run in old_runs],
                           [run["groups"][name] for run in new_runs], threshold)
        for name in ("frame", "hooks")
    }
    # Below its cutoff an item is reported, not judged: a percentage limit on a sliver of capture work flags a
    # few instructions per call.
    minimum = Fraction(total["old_median_ir"]) * MIN_ENTRY_SHARE
    source_minimum = Fraction(total["old_median_ir"]) * MIN_SOURCE_SHARE
    sources = {
        name: item_verdict([run["source_items"][name] for run in old_runs],
                           [run["source_items"][name] for run in new_runs], threshold, source_minimum)
        for name in SOURCE_ITEMS
    }
    for item in sources.values():
        for side in ("old", "new"):
            item[f"{side}_share_pct"] = 100 * item[f"{side}_median_ir"] / total[f"{side}_median_ir"]
    entries = sorted({name for run in old_runs + new_runs for name in run["entry_points"]})
    entry_points = {
        name: item_verdict([run["entry_points"].get(name, 0) for run in old_runs],
                           [run["entry_points"].get(name, 0) for run in new_runs], threshold, minimum)
        for name in entries
    }
    return {"total": total, "groups": groups, "entry_points": entry_points, "sources": sources}


def format_delta(item):
    delta = item["delta_pct"]
    return "increase from zero" if delta is None else f"{delta:+.4f}%"


def compare(out, old_sha, new_sha, valgrind, frames, repeats, threshold, settings):
    report = {"schema": "render-stream-capture-instr/1", "requested_frames": frames,
              "repeats": repeats, "threshold_pct": float(threshold), "delta_functions": [], **settings}
    runs = []
    for name, sha in (("old", old_sha), ("new", new_sha)):
        build = {"library_sha256": sha, "valgrind": valgrind, "runs": []}
        report[name] = build
        for repeat in range(1, repeats + 1):
            label = f"{name}-{repeat}"
            path = out / label / "run.json"
            if path.is_file():
                run = read_json(path)
                build["runs"].append(run)
                runs.append(run)

    errors = [f"{run['run']}: {run['error']}" for run in runs if "error" in run]
    metrics = ("transactions", "coalesced")
    counts = {run["run"]: {key: run[key] for key in metrics} for run in runs if "error" not in run}
    check = {"id": "bench-capture-instr", "passed": False, "status": "incomplete", "counts": counts}
    profile_fields = {"entry_points", "groups", "skipped_unknown_caller", "unresolved_callers", "source_items"}
    if errors:
        check["detail"] = "; ".join(errors)
    elif len(runs) != 2 * repeats:
        check["detail"] = f"collected {len(runs)} runs, expected {2 * repeats}"
    elif any(key not in run or run[key] != value for run in runs for key, value in settings.items()):
        check["detail"] = "unequal workload settings in saved runs"
    elif any(not profile_fields <= run.keys() for run in runs):
        check["detail"] = "missing entry-point, unresolved-caller or source profile data in saved runs"
    elif any(len({count[key] for count in counts.values()}) != 1 for key in metrics):
        check["detail"] = "unequal stream work: " + ", ".join(
            f"{name}={count['transactions']} transactions/{count['coalesced']} coalesced"
            for name, count in counts.items()
        )
    else:
        by_build = {}
        for name in ("old", "new"):
            build = report[name]
            by_build[name] = function_medians(build["runs"])
            build.update(ir=median(run["ir"] for run in build["runs"]), frames=frames,
                         top_functions=top_functions(by_build[name]))
        report["delta_functions"] = function_deltas(by_build["old"], by_build["new"])
        items = compare_items(report["old"]["runs"], report["new"]["runs"], threshold)
        report["items"] = items
        total = items["total"]
        groups = items["groups"]
        rows = [("total", total), *groups.items(), *items["sources"].items(), *items["entry_points"].items()]
        failed = [name for name, item in rows if item["passed"] is False]
        old, new = total["old_median_ir"], total["new_median_ir"]
        status = "regression" if failed else "improvement" if new < old else "ok"
        detail = (f"total {format_delta(total)} ({new} Ir vs {old} Ir), "
                  f"frame {format_delta(groups['frame'])}, hooks {format_delta(groups['hooks'])}")
        for name, item in items["sources"].items():
            unjudged = "" if item["judged"] else ", below the share cutoff: not judged"
            detail += f", {name} {format_delta(item)} ({item['new_share_pct']:.4f}% of capture Ir{unjudged})"
        if failed:
            detail += "; over limit: " + ", ".join(failed)
        check.update(passed=status != "regression", status=status, ir=new, baseline_ir=old,
                     delta_pct=total["delta_pct"], threshold_pct=float(threshold),
                     failed_items=failed, detail=detail)
    report["counts"] = counts
    write_json(out / "bench-capture-instr.json", report)
    write_json(out / "result.json", {"schema": "render-stream-capture-instr-result/1", "checks": [check]})
    print(f"bench-capture-instr: {check['status'].upper()}: {check['detail']}")
    return 0 if check["passed"] else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    parse = commands.add_parser("parse")
    parse.add_argument("path", type=Path)
    parse.add_argument("library")
    library = commands.add_parser("library")
    library.add_argument("extension", type=Path)
    check = commands.add_parser("check-library")
    collect = commands.add_parser("record")
    for command in (check, collect):
        command.add_argument("run_dir", type=Path)
        command.add_argument("extension", type=Path)
        command.add_argument("library")
        command.add_argument("library_sha256")
        command.add_argument("settings", type=json.loads)
    collect.add_argument("frames", type=int)
    collect.add_argument("exit_code", type=int)
    collect.add_argument("wall_s", type=float)
    judge = commands.add_parser("compare")
    judge.add_argument("out", type=Path)
    judge.add_argument("old_sha")
    judge.add_argument("new_sha")
    judge.add_argument("valgrind")
    judge.add_argument("frames", type=int)
    judge.add_argument("repeats", type=int)
    judge.add_argument("threshold", type=Decimal)
    judge.add_argument("settings", type=json.loads)
    args = vars(parser.parse_args())
    command = args.pop("command")
    try:
        if command == "parse":
            print(json.dumps(parse_profile(**args), indent=2))
        elif command == "library":
            print(library_for(**args))
        elif command == "check-library":
            return check_library(**args)
        elif command == "record":
            return record(**args)
        else:
            return compare(**args)
    except (ValueError, OSError, IndexError, TypeError) as error:
        print(f"bench-capture-instr: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

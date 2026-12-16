#!/usr/bin/env python3
"""Drop the heavy raw evidence of PASSING gate runs, keeping everything a verdict is read from.

  prune-run-evidence.py [--dry-run] [--json] PATH...
  prune-run-evidence.py --self-test

Each PATH is a gate run (a run-gate<N>.sh --out holding result.json) or any directory above runs
(a validate-increment.sh --out, a worker's .local/<step>/): every result.json below it names one run.
A run is pruned only when it passed, either through result.json's `gate_passed: true` or through a
sibling `../tier-verdict.json` with `"verdict": "pass"` (validate-increment.sh's tier verdict for a
run that skipped legs by tier). A failing or unjudged run keeps everything, so it can be debugged.

What goes: recordings (`*.rs<N>`, `*.rs<N>.arm-*`, `*.grt`, `*.grt<N>`), resource stores (`store/`,
`store.arm-*/`), `resources.jsonl` logs, copied `*.wasm` builds and browser profile dirs
(`profiles/`). What stays: every other file: result.json, reports, logs, counters, timings and
shots. Each pruned run gets PRUNED.json, listing the removed paths and bytes. A symlink is unlinked
and its target is left alone; content-addressed `library/sha256/` stores are kept (small, and
checkers read them).

Recordings are inputs to later work as well as evidence, so a run is left alone when:
  - GSW_KEEP_EVIDENCE=1 is set (to rejudge with a changed checker, or checker-identity.py);
  - the run, or a directory above it, holds a KEEP-EVIDENCE file (a byte oracle, a bench input);
  - it lies inside gate 7's source cache (source-cache.sh owns and prunes its own entries).
Prune a native gate run only once nothing will replay it as a gate 7 source (`--source
gate<N>=<dir>`, or validate-increment.sh's source-cache publish, which copies the run after its
runner exits).

Exit 0 on success (nothing to prune included), 2 on a usage error.
"""

import argparse
import json
import os
import pathlib
import re
import shutil
import sys
import tempfile

HEAVY_FILE = re.compile(r"(\.rs\d+(\.arm-.*)?|\.grt\d*|\.wasm)$|^resources\.jsonl$")
HEAVY_DIR = re.compile(r"^(store(\.arm-.*)?|profiles)$")
KEEP_MARKER = "KEEP-EVIDENCE"
SOURCE_CACHE_PART = ("render-stream", "source-cache")


def read_json(path):
    try:
        return json.loads(path.read_text())
    except (OSError, ValueError):
        return None


def run_passed(run):
    result = read_json(run / "result.json")
    if isinstance(result, dict) and result.get("gate_passed") is True:
        return True
    tier = read_json(run.parent / "tier-verdict.json")
    return isinstance(tier, dict) and tier.get("verdict") == "pass"


def held_back(run, roots):
    if os.environ.get("GSW_KEEP_EVIDENCE") == "1":
        return "GSW_KEEP_EVIDENCE=1"
    parts = run.resolve().parts
    for i in range(len(parts) - 1):
        if parts[i:i + 2] == SOURCE_CACHE_PART:
            return "inside gate 7's source cache"
    # A KEEP-EVIDENCE marker anywhere from the run up to the path it was found under.
    d = run
    while True:
        if (d / KEEP_MARKER).exists():
            return f"{d / KEEP_MARKER} present"
        if d in roots or d.parent == d:
            return None
        d = d.parent


def heavy_paths(run):
    """Heavy entries under run, not descending into removed dirs or symlinked dirs."""
    out = []
    for dirpath, dirnames, filenames in os.walk(run):
        base = pathlib.Path(dirpath)
        keep_dirs = []
        for name in dirnames:
            p = base / name
            if HEAVY_DIR.match(name):
                out.append(p)
            elif not p.is_symlink():
                keep_dirs.append(name)
        dirnames[:] = keep_dirs
        for name in filenames:
            if HEAVY_FILE.search(name):
                out.append(base / name)
    return out


def size_of(p):
    if p.is_symlink():
        return 0
    if p.is_file():
        return p.stat().st_size
    total = 0
    for dirpath, _, filenames in os.walk(p):
        for name in filenames:
            q = pathlib.Path(dirpath) / name
            if not q.is_symlink():
                try:
                    total += q.stat().st_size
                except OSError:
                    pass
    return total


def remove(p):
    if p.is_symlink() or p.is_file():
        p.unlink()
    else:
        # Entries copied from read-only caches may lack the write bit.
        for dirpath, dirnames, _ in os.walk(p):
            for name in dirnames:
                q = pathlib.Path(dirpath) / name
                if not q.is_symlink():
                    q.chmod(q.stat().st_mode | 0o700)
        p.chmod(p.stat().st_mode | 0o700)
        shutil.rmtree(p)


def find_runs(path):
    if (path / "result.json").is_file():
        return [path]
    # os.walk never follows a symlinked directory: a run linked in from elsewhere (a source-cache
    # entry a gate 7 run replays) is not this tree's to prune.
    return sorted(pathlib.Path(d) for d, _, files in os.walk(path) if "result.json" in files)


def prune(paths, dry_run):
    roots = {p.resolve() for p in paths}
    report = []
    for root in paths:
        for run in find_runs(root.resolve()):
            # A run nested in an already-handled run (a gate's own sub-run) is covered by it.
            if any(r["run"] != str(run) and str(run).startswith(r["run"] + os.sep) for r in report):
                continue
            entry = {"run": str(run)}
            if not run_passed(run):
                entry["skipped"] = "not passed"
            elif (why := held_back(run, roots)):
                entry["skipped"] = why
            else:
                removed = [(p, size_of(p)) for p in heavy_paths(run)]
                entry["removed_bytes"] = sum(s for _, s in removed)
                entry["removed"] = [str(p.relative_to(run)) for p, _ in removed]
                if not dry_run and removed:
                    for p, _ in removed:
                        remove(p)
                    prior = read_json(run / "PRUNED.json") or {"removed": [], "removed_bytes": 0}
                    (run / "PRUNED.json").write_text(json.dumps({
                        "tool": "render-stream/scripts/lib/prune-run-evidence.py",
                        "removed_bytes": prior["removed_bytes"] + entry["removed_bytes"],
                        "removed": prior["removed"] + entry["removed"],
                    }, indent=2) + "\n")
            report.append(entry)
    return report


def self_test():
    with tempfile.TemporaryDirectory() as tmp:
        t = pathlib.Path(tmp)

        def run(name, passed, tier=None):
            r = t / name / "run"
            (r / "leg" / "host" / "evidence").mkdir(parents=True)
            (r / "result.json").write_text(json.dumps({"gate_passed": passed}))
            (r / "leg" / "host" / "rec.rs24").write_bytes(b"x" * 100)
            (r / "leg" / "host" / "rec.rs24.arm-1").write_bytes(b"x" * 10)
            (r / "leg" / "host" / "evidence" / "resources.jsonl").write_bytes(b"y" * 50)
            (r / "leg" / "host" / "evidence" / "perf.json").write_text("{}")
            (r / "leg" / "host" / "store" / "sha256").mkdir(parents=True)
            (r / "leg" / "host" / "store" / "sha256" / "a.bin").write_bytes(b"z" * 30)
            (r / "leg" / "shot.png").write_bytes(b"p")
            (r / "leg" / "library" / "sha256").mkdir(parents=True)
            (r / "leg" / "library" / "sha256" / "k.grp").write_bytes(b"g")
            if tier:
                (r.parent / "tier-verdict.json").write_text(json.dumps({"verdict": tier}))
            return r

        ok, bad, tiered, kept = run("ok", True), run("bad", False), run("tier", False, "pass"), run("kept", True)
        (kept.parent / KEEP_MARKER).write_text("")
        cache = t / "render-stream" / "source-cache" / "k" / "gate0--all"
        cache.mkdir(parents=True)
        (cache / "result.json").write_text(json.dumps({"gate_passed": True}))
        (cache / "a.rs24").write_bytes(b"x")
        target = t / "outside.rs24"
        target.write_bytes(b"x")
        (ok / "linked.rs24").symlink_to(target)
        (t / "linked-run").symlink_to(kept.parent, target_is_directory=True)

        dry = {r["run"]: r for r in prune([t], dry_run=True)}
        assert dry[str(ok)]["removed_bytes"] == 190, dry[str(ok)]
        assert (ok / "leg" / "host" / "rec.rs24").exists(), "dry run removed a file"

        rep = {r["run"]: r for r in prune([t], dry_run=False)}
        assert not any("linked-run" in r for r in rep), "followed a symlinked run"
        assert rep[str(bad)]["skipped"] == "not passed"
        assert "KEEP-EVIDENCE" in rep[str(kept)]["skipped"]
        assert "source cache" in rep[str(cache.resolve())]["skipped"]
        for r in (ok, tiered):
            assert not (r / "leg" / "host" / "rec.rs24").exists()
            assert not (r / "leg" / "host" / "rec.rs24.arm-1").exists()
            assert not (r / "leg" / "host" / "evidence" / "resources.jsonl").exists()
            assert not (r / "leg" / "host" / "store").exists()
            assert (r / "leg" / "host" / "evidence" / "perf.json").exists()
            assert (r / "leg" / "shot.png").exists()
            assert (r / "leg" / "library" / "sha256" / "k.grp").exists()
            assert (r / "result.json").exists()
            assert read_json(r / "PRUNED.json")["removed_bytes"] == 190
        assert not (ok / "linked.rs24").is_symlink() and target.exists(), "symlink target touched"
        for r in (bad, kept):
            assert (r / "leg" / "host" / "rec.rs24").exists()
        assert (cache / "a.rs24").exists()

        os.environ["GSW_KEEP_EVIDENCE"] = "1"
        try:
            again = run("again", True)
            assert prune([again.parent], dry_run=False)[0]["skipped"] == "GSW_KEEP_EVIDENCE=1"
        finally:
            del os.environ["GSW_KEEP_EVIDENCE"]
    print("prune-run-evidence: self-test passed")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("paths", nargs="*", type=pathlib.Path)
    ap.add_argument("--dry-run", action="store_true", help="list what would go, change nothing")
    ap.add_argument("--json", action="store_true", help="print the per-run report as JSON")
    ap.add_argument("--self-test", action="store_true")
    a = ap.parse_args()
    if a.self_test:
        self_test()
        return 0
    if not a.paths:
        ap.error("name at least one run or directory")
    for p in a.paths:
        if not p.is_dir():
            ap.error(f"{p}: not a directory")
    report = prune(a.paths, a.dry_run)
    if a.json:
        print(json.dumps(report, indent=2))
    else:
        verb = "would remove" if a.dry_run else "removed"
        total = 0
        for r in report:
            if "skipped" in r:
                print(f"prune-run-evidence: kept {r['run']} ({r['skipped']})")
            else:
                total += r["removed_bytes"]
                print(f"prune-run-evidence: {verb} {r['removed_bytes'] / 1048576:.1f} MB "
                      f"({len(r['removed'])} entries) from {r['run']}")
        print(f"prune-run-evidence: {verb} {total / 1048576:.1f} MB from {len(report)} runs")
    return 0


if __name__ == "__main__":
    sys.exit(main())

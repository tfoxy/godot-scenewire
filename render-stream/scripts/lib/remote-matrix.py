#!/usr/bin/env python3
"""The remote workflow's job matrix (.github/workflows/remote-validate.yml, plan job).

  remote-matrix.py --runs JSON [--run-groups JSON] [--determinism 3,1] [--pure-shards 6]
                   [--max-parallel 16] [--leg-shards auto|off|force] [--tier smoke|full] [--table FILE] [--repo DIR]
                   [--github-output FILE] [--explain]
  remote-matrix.py [--table FILE] --refresh RUN_ID...     update job and setup minutes from finished runs
  remote-matrix.py --macos-runners --github-output FILE
  remote-matrix.py --suspended --runs JSON
  remote-matrix.py --self-test

Prints {"include": [...], "shards": {id: jobs}, "max_parallel": P, "estimate": {...}} (or appends
matrix=, shards= and max_parallel= to --github-output). Three things happen here:

1. Expansion, as the workflow always did: a gate 7 run of several groups is one job per group
   (<id>@<group>), `pure` is --pure-shards jobs (RS_PURE_SHARD k/n), --determinism repeats each job.
   Windows and macOS run outside the validate matrix. The merge still expects all of their summaries.
2. Leg shards: a Gate 8 run named in the table's `leg_shards` can be
   split into k jobs by gate 8 group, each running `--legs` of one part (RS_VALIDATE_LEGS). A part
   written ["*"] takes every group of the runner's own list (read from the runner script) that no
   other part names, so a group added to a runner lands in a shard rather than nowhere. k is chosen
   first to keep expected validate minutes within WATCHDOG_SHARE (0.6) of each job's watchdog:
   a job over that share must take the smallest safe k, even if makespan grows. Above that minimum,
   simulation on --max-parallel slots chooses a shorter makespan when it saves more than a minute.
   Every shard repeats its job's setup, so sharding can cost time when all slots are busy and save time
   when one long job determines the finish. A busy tier still shards when needed for watchdog safety.
   `off` disables sharding and `force` takes each eligible run's largest k. Determinism mode disables
   sharding. Smoke shards only native gate 8.
   If no listed partition fits the watchdog share, auto reports an error rather than an unsafe plan.
3. Order: GitHub starts a matrix's jobs in `include` order as max-parallel slots free up, i.e. list
   scheduling, so `include` is sorted by expected minutes, longest first (LPT). Expected minutes come
   from the table (median job minutes, setup included, of named finished runs: `provenance`); a
   label the table does not know falls back to the longest matching `fallback_minutes` prefix, so a
   new job is still ordered sensibly. The per-job watchdog is 2x the expected validate minutes,
   clamped to [35, 60].
"""
import heapq
import json
import math
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_TABLE = os.path.join(HERE, "..", "remote-jobs.json")
DEFAULT_REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
WATCHDOG_MIN, WATCHDOG_MAX = 35, 60
WATCHDOG_SHARE = 0.6  # maximum expected validate time as a fraction of a job's watchdog
GAIN_MIN = 1.0  # a leg shard must cut the simulated makespan by more than this many minutes


# Hosted arm64 macOS runners were suspended by the user on 2026-12-23.
# Only the user lifts the suspension. True restores the jobs; the arm64 caches
# are cold until remote-cache-seed.yml has run again.
MACOS_ARM64 = False
SUSPENSION_REASON = "arm64 macOS runners suspended by the user on 2026-12-23"
SUSPENDED_CHECKS = {
    "macos": ["macos-arm64", "macos-off-arm64", "macos-live-arm64", "macos-swap-arm64", "macos-equiv (arm64 comparison)"],
    "rtc": ["rtc-macos"],  # desktop Safari, iPhone Simulator Safari, and Apple library sizes for both arches
}


def macos_matrix():
    runners = [{"runner": "macos-15-intel", "arch": "x86_64"}]
    if MACOS_ARM64:
        runners.insert(0, {"runner": "macos-15", "arch": "arm64"})
    return runners


def suspended_checks(runs):
    if MACOS_ARM64:
        return {}
    return {run: [{"check": check, "reason": SUSPENSION_REASON} for check in checks]
            for run, checks in SUSPENDED_CHECKS.items() if run in runs}


def prefix_lookup(pairs, label, default):
    best = None
    for p, v in pairs:
        if label.startswith(p) and (best is None or len(p) > len(best[0])):
            best = (p, v)
    return best[1] if best else default


def expected_minutes(table, label):
    m = table.get("minutes", {})
    if label in m:
        return float(m[label])
    return float(prefix_lookup(table.get("fallback_minutes", []), label, 5.0))


def setup_kind(setup, label):
    run = re.sub(r"-(?:\d+of\d+|det\d+x\d+)$", "", label).split("@", 1)[0]
    if run in setup:
        return run
    # Family keys such as native- and g7- pool related runs. Other keys are run IDs.
    return prefix_lookup(((key, key) for key in setup if key.endswith("-")), run, run)


def setup_minutes(table, label):
    setup = dict(table.get("setup_minutes", []))
    return float(setup.get(setup_kind(setup, label), setup.get("", 0.0)))


def watchdog(table, est, label):
    validate = max(0.0, est - setup_minutes(table, label))
    return str(min(WATCHDOG_MAX, max(WATCHDOG_MIN, math.ceil(2 * validate))))


def runner_groups(repo, spec):
    """The runner's own group list: a bash array (`array`) or a comma-separated variable (`var`)."""
    text = open(os.path.join(repo, spec["from"])).read()
    if "array" in spec:
        m = re.search(r"^%s=\(([^)]*)\)" % re.escape(spec["array"]), text, re.M)
        return m.group(1).split() if m else None
    m = re.search(r"^%s=([A-Za-z0-9_,]+)\s*$" % re.escape(spec["var"]), text, re.M)
    return m.group(1).split(",") if m else None


def resolve_partition(parts, groups, together):
    """Explicit groups per part (runner order), "*" expanded to the rest; None when the partition is
    not exactly a disjoint cover of `groups` or splits a `together` set."""
    named = [g for p in parts for g in p if g != "*"]
    if len(set(named)) != len(named) or any(g not in groups for g in named):
        return None
    if sum(1 for p in parts if "*" in p) > 1:
        return None
    rest = [g for g in groups if g not in named]
    out = []
    for p in parts:
        want = set(x for x in p if x != "*") | (set(rest) if "*" in p else set())
        out.append([g for g in groups if g in want])
    if any(not p for p in out) or sorted(g for p in out for g in p) != sorted(groups):
        return None
    for t in together:
        if len({i for i, p in enumerate(out) for g in t if g in p}) > 1:
            return None
    return out


def shard_options(table, label, repo, warn):
    """{k: [(legs, minutes)] } for a leg-shardable label, k = 1 meaning the whole job; {} otherwise."""
    spec = table.get("leg_shards", {}).get(label)
    if not spec:
        return {}
    groups = runner_groups(repo, spec["groups"])
    if not groups:
        warn(f"{label}: cannot read its group list from {spec['groups']}; not sharded")
        return {}
    total = expected_minutes(table, label)
    setup = setup_minutes(table, label)
    fixed = float(spec.get("fixed_minutes", 0))
    w = spec.get("weights", {})
    known = [float(w[g]) for g in groups if g in w]
    mean = sum(known) / len(known) if known else 1.0
    weight = {g: float(w.get(g, mean)) for g in groups}
    wsum = sum(weight.values())
    body = max(0.0, total - setup - fixed)
    opts = {1: [("", total)]}
    for k, parts in sorted(spec.get("partitions", {}).items(), key=lambda kv: int(kv[0])):
        res = resolve_partition(parts, groups, spec.get("together", []))
        if res is None or len(res) != int(k):
            warn(f"{label}: partition {k} is not a disjoint cover of {','.join(groups)} "
                 f"(or splits {spec.get('together', [])}); not offered")
            continue
        opts[int(k)] = [(",".join(p), round(setup + fixed + body * sum(weight[g] for g in p) / wsum, 1)) for p in res]
    return opts


def makespan(durations, slots):
    """List scheduling of `durations` (in the given order) on `slots` parallel slots."""
    h = [0.0] * max(1, slots)
    for d in durations:
        heapq.heappush(h, heapq.heappop(h) + d)
    return max(h) if durations else 0.0


def sim(jobs, slots):
    return makespan(sorted((j["est"] for j in jobs), reverse=True), slots)


def uses_capture_tree(run_id):
    return run_id in ("pure", "libcxx-control", "windows", "rigid3d-live") or run_id.startswith(("native-", "g7"))


def expand(runs, run_groups=None, determinism=(), pure_shards=6, max_parallel=16, leg_shards="auto",
           table=None, repo=DEFAULT_REPO, warn=None, tier="full"):
    warn = warn or (lambda m: print(f"::warning::remote-matrix: {m}", file=sys.stderr))
    table = table if table is not None else json.load(open(DEFAULT_TABLE))
    rg = run_groups or {}
    det = list(determinism)
    jobs = []  # one per matrix entry, before leg shards: {"base": label, "entry": {...}, "est": m}
    for i in runs:
        # These runs have their own build and platform jobs outside the validate matrix.
        if i in ("macos", "windows"):
            continue
        gs = rg.get(i) or [""]
        if i == "rtc":
            jobs.append({"base": i, "est": expected_minutes(table, i),
                         "entry": {"id": i, "shard": "", "legs": "", "label": i}})
        elif det:
            for g in gs:
                for k, r in enumerate(det, 1):
                    base = f"{i}{'@' + g if g else ''}"
                    jobs.append({"base": base, "est": expected_minutes(table, base),
                                 "entry": {"id": i, "shard": "", "group": g, "repeat": r, "legs": "",
                                           "label": f"{base}-det{k}x{r}"}})
        elif gs != [""]:
            for g in gs:
                base = f"{i}@{g}"
                jobs.append({"base": base, "est": expected_minutes(table, base),
                             "entry": {"id": i, "shard": "", "group": g, "legs": "", "label": base}})
        elif i == "pure" and pure_shards > 1:
            for k in range(1, pure_shards + 1):
                lab = f"pure-{k}of{pure_shards}"
                jobs.append({"base": lab, "est": expected_minutes(table, lab),
                             "entry": {"id": i, "shard": f"{k}/{pure_shards}", "legs": "", "label": lab}})
        else:
            jobs.append({"base": i, "est": expected_minutes(table, i),
                         "entry": {"id": i, "shard": "", "legs": "", "label": i}})
    # leg shards: grow k where it pays (auto), all the way (force), never (off, determinism)
    opts = {}
    if not det and leg_shards != "off":
        for n, job in enumerate(jobs):
            label = job["base"]
            if tier == "full" or (tier == "smoke" and label == "native-rust-gate8"):
                options = shard_options(table, label, repo, warn)
                if len(options) > 1:
                    opts[n] = options
    choice = {n: 1 for n in opts}

    def with_choice(ch):
        out = []
        for n, j in enumerate(jobs):
            k = ch.get(n, 1)
            if k == 1:
                out.append(dict(j))
                continue
            for s, (legs, est) in enumerate(opts[n][k], 1):
                e = dict(j["entry"], legs=legs, label=f"{j['base']}-{s}of{k}")
                out.append({"base": j["base"], "est": est, "entry": e})
        return out

    if leg_shards == "force":
        choice = {n: max(o) for n, o in opts.items()}
    elif opts:
        # Safety precedes throughput. Keep only safe partitions for an at-risk job, so the
        # makespan search cannot undo the minimum or pick a larger but unbalanced unsafe part.
        for n, o in opts.items():
            label = jobs[n]["base"]
            def safe(parts):
                return all(max(0.0, m - setup_minutes(table, label))
                           <= WATCHDOG_SHARE * float(watchdog(table, m, label)) for _, m in parts)
            if not safe(o[1]):
                eligible = {k: parts for k, parts in o.items() if k > 1 and safe(parts)}
                if not eligible:
                    raise ValueError(f"{label}: no partition fits the watchdog share; refresh weights or partitions")
                opts[n] = eligible
                choice[n] = min(eligible)
        # a global search, not greedy: several long poles only shorten the makespan together. For
        # each target T (every shard estimate seen), every job takes its smallest k whose longest
        # shard fits T; keep the choice with the shortest simulated makespan (ties: fewer job-min),
        # and only when it beats the watchdog-safe baseline by more than GAIN_MIN.
        def score(ch):
            js = with_choice(ch)
            return (sim(js, max_parallel), sum(j["est"] for j in js))

        best = score(choice)
        base = best[0]
        targets = sorted({max(m for _, m in parts) for o in opts.values() for parts in o.values()})
        for t in targets:
            ch = {n: min([k for k, parts in o.items() if max(m for _, m in parts) <= t] or [max(o)])
                  for n, o in opts.items()}
            sc = score(ch)
            if sc[0] < base - GAIN_MIN and sc < best:
                best, choice = sc, ch
    final = with_choice(choice)
    # longest first; ties keep the plan's order (sorted() is stable)
    final.sort(key=lambda j: -j["est"])
    include, shards = [], {}
    for j in final:
        e = dict(j["entry"])
        e["capture_build"] = uses_capture_tree(e["id"])
        e["watchdog"] = watchdog(table, j["est"], j["base"])
        e["est_min"] = j["est"]
        include.append(e)
        shards[e["id"]] = shards.get(e["id"], 0) + 1
    if "windows" in runs:
        shards["windows"] = 5  # bundle, tests, live, swap judge, file equivalence
    if "macos" in runs:
        shards["macos"] = 4 * len(macos_matrix()) + 1  # native, OFF, live, swap slices and Ubuntu equivalence
    if "rtc" in runs:
        shards["rtc"] = 2 if MACOS_ARM64 else 1  # Linux matrix job and optional macOS/Safari job
    shards = {i: n for i, n in shards.items() if n > 1 or i == "rtc"}
    est = {"makespan_min": round(sim(final, max_parallel), 1), "job_minutes": round(sum(j["est"] for j in final), 1),
           "longest_min": round(max([j["est"] for j in final] + [0]), 1), "max_parallel": max_parallel,
           "leg_shards": {jobs[n]["base"]: k for n, k in choice.items()}}
    if "windows" in runs:
        bundle, win, live, equiv, judge = (expected_minutes(table, label) for label in
                                          ("windows", "windows-win", "windows-live",
                                           "windows-equiv", "windows-swap-judge"))
        swap_shards = [expected_minutes(table, f"windows-swap-{k}") for k in range(1, 4)]
        # Both judges wait for their inputs after the bundle is ready.
        est["windows"] = {"job_minutes": round(bundle + win + live + equiv + sum(swap_shards) + judge, 1),
                          "makespan_min": round(bundle + max(live, max(swap_shards) + judge, win + equiv), 1),
                          "watchdog": watchdog(table, bundle, "windows")}
    return {"include": include, "shards": shards, "max_parallel": max_parallel, "estimate": est,
            "suspended": suspended_checks(runs)}


# --------------------------------------------------------------------------------- --refresh

def refresh(table_path, run_ids):
    """Merge observed job and rs-setup medians into the timing table."""
    import statistics
    import subprocess
    from datetime import datetime

    def duration(entry):
        start, end = entry.get("started_at"), entry.get("completed_at")
        if start and end:
            start = datetime.fromisoformat(start.replace("Z", "+00:00"))
            end = datetime.fromisoformat(end.replace("Z", "+00:00"))
            return (end - start).total_seconds() / 60
        return None

    with open(table_path) as f:
        table = json.load(f)
    setup = dict(table.get("setup_minutes", []))
    seen, setup_seen, setup_runs = {}, {}, []
    for rid in run_ids:
        pages = json.loads(subprocess.check_output(
            ["gh", "api", "--paginate", "--slurp", f"repos/{{owner}}/{{repo}}/actions/runs/{rid}/jobs"], text=True))
        timed_setup = False
        for job in (job for page in pages for job in page["jobs"]):
            name = job["name"]
            if job["conclusion"] not in ("success", "failure") or name in ("plan", "merge", "cleanup", "determinism"):
                continue
            minutes = duration(job)
            if minutes is None:
                continue
            # Leg shards repeat the same setup, but their total cannot update the whole job's estimate.
            if name.startswith("pure-") or not re.search(r"-\d+of\d+$", name):
                seen.setdefault(name, []).append(minutes)
            for step in job.get("steps") or []:
                if step["name"] not in ("rs-setup", "Run ./.github/actions/rs-setup") or step["conclusion"] != "success":
                    continue
                minutes = duration(step)
                if minutes is None:
                    continue
                kind = setup_kind(setup, name)
                setup_seen.setdefault(kind, []).append(minutes)
                timed_setup = True
        if timed_setup:
            setup_runs.append(int(rid))
    old_table = {"setup_minutes": [list(pair) for pair in setup.items()]}
    table.setdefault("minutes", {}).update({k: round(statistics.median(v), 1) for k, v in sorted(seen.items())})
    provenance = table.setdefault("provenance", {})
    provenance["runs"] = [int(r) for r in run_ids]
    provenance["statistic"] = "median job minutes (setup included) for labels observed in the named runs; other labels retain their previous values"
    provenance["jobs_seen"] = {k: len(v) for k, v in sorted(seen.items())}
    if setup_seen:
        setup.update({k: round(statistics.median(v), 1) for k, v in sorted(setup_seen.items())})
        table["setup_minutes"] = [list(pair) for pair in setup.items()]
        provenance["setup_minutes"] = "median completed rs-setup step minutes per job kind in setup_runs; other kinds retain their previous values"
        provenance["setup_runs"] = setup_runs
        # A label the runs did not sample keeps its measured minutes, but those include its kind's setup
        # as it was then: swap in the kind's new median so a faster (or slower) setup reaches every label.
        adjusted = 0
        for label, minutes in table["minutes"].items():
            if label in seen:
                continue
            before, after = setup_minutes(old_table, label), setup_minutes(table, label)
            if abs(before - after) >= 0.1:
                table["minutes"][label] = round(max(after, minutes - before + after), 1)
                adjusted += 1
        if adjusted:
            provenance["unobserved_adjustment"] = ("labels not sampled in setup_runs keep their measured minutes with "
                                                   "their kind's old setup median replaced by the new one")
    with open(table_path, "w") as f:
        json.dump(table, f, indent=1)
        f.write("\n")
    # The table is checked in: write it in the repo formatter's layout, or say how to.
    biome = os.path.join(DEFAULT_REPO, "node_modules", ".bin", "biome")
    if not (os.path.exists(biome) and subprocess.run([biome, "format", "--write", table_path],
                                                     capture_output=True).returncode == 0):
        print(f"remote-matrix: format {table_path} with `pnpm exec biome format --write` before committing")
    print(f"remote-matrix: {len(seen)} labels and {len(setup_seen)} setup kinds from runs {', '.join(run_ids)} -> {table_path}")


# --------------------------------------------------------------------------------- --self-test

def self_test():
    import fnmatch
    import importlib.util
    import tempfile
    from unittest.mock import patch
    fails = []

    def check(name, ok):
        print(("PASS " if ok else "FAIL ") + name)
        if not ok:
            fails.append(name)

    for enabled in (False, True):
        with patch.dict(globals(), MACOS_ARM64=enabled):
            for det in ([], [3, 1]):
                rtc = expand(["rtc"], determinism=det)
                check(f"rtc: Linux matrix job, arm64={enabled}, determinism={det}",
                      len(rtc["include"]) == 1 and rtc["include"][0]["id"] == "rtc"
                      and rtc["shards"] == {"rtc": 2 if enabled else 1})
                mac = expand(["macos"], determinism=det)
                check(f"macos: no validate matrix job, arm64={enabled}, determinism={det}",
                      mac["include"] == [] and mac["shards"] == {"macos": 9 if enabled else 5})
                win = expand(["windows"], determinism=det)
                check(f"windows: no validate matrix job and five expected shards, determinism={det}",
                      win["include"] == [] and win["shards"] == {"windows": 5})
    windows_table = {"minutes": {"windows": 20, "windows-win": 4, "windows-equiv": 5, "windows-live": 2,
                                 "windows-swap-1": 3, "windows-swap-2": 7, "windows-swap-3": 4,
                                 "windows-swap-judge": 3, "native-rust-gate1": 10}}
    mixed = expand(["windows", "native-rust-gate1"], max_parallel=1, table=windows_table)
    check("Windows cost and watchdog come from the table without taking a validate slot",
          [e["id"] for e in mixed["include"]] == ["native-rust-gate1"]
          and mixed["estimate"]["job_minutes"] == mixed["estimate"]["makespan_min"] == 10
          and mixed["estimate"]["windows"] == {"job_minutes": 48, "makespan_min": 30, "watchdog": "40"})
    real = json.load(open(DEFAULT_TABLE))
    warns = []
    w = warns.append
    # the real table against the real runners: every partition resolves, each together set stays
    for label, spec in real["leg_shards"].items():
        groups = runner_groups(DEFAULT_REPO, spec["groups"])
        check(f"{label}: the runner's group list is readable", bool(groups))
        o = shard_options(real, label, DEFAULT_REPO, w)
        check(f"{label}: every listed partition resolves", len(o) == 1 + len(spec["partitions"]))
        for k, parts in o.items():
            if k == 1:
                continue
            legs = [p.split(",") for p, _ in parts]
            check(f"{label} k={k}: the parts are a disjoint cover of the runner's groups",
                  sorted(g for p in legs for g in p) == sorted(groups))
            for t in spec.get("together", []):
                check(f"{label} k={k}: {'/'.join(t)} share a part",
                      all(len({g in p for g in t}) == 1 for p in legs))
            check(f"{label} k={k}: every shard is estimated shorter than the whole job",
                  all(m < o[1][0][1] for _, m in parts))
        check(f"{label}: the weights name only the runner's groups", set(spec.get("weights", {})) <= set(groups))
        unweighted = [g for g in groups if g not in spec.get("weights", {})]
        check(f"{label}: every group of the runner has a weight (without: {','.join(unweighted) or 'none'})",
              not unweighted)
    check("the real table resolves without warnings", not warns)
    # A complete, busy matrix used to hide gate 8's watchdog risk behind throughput.
    loader = importlib.util.spec_from_file_location("smoke_plan", os.path.join(HERE, "smoke-plan.py"))
    planner = importlib.util.module_from_spec(loader)
    loader.loader.exec_module(planner)
    smap = json.load(open(os.path.join(HERE, "..", "smoke-map.json")))
    sweep = planner.plan(smap, [], DEFAULT_REPO, milestone=True)
    remote, refuse = smap["remote"], smap["remote"]["refuse"]
    full_runs, full_groups = [], {}
    for run in sweep["runs"]:
        label = run["id"]
        if (not any(fnmatch.fnmatch(label, pat) for pat in remote["capable"])
                or run.get("phase") in refuse.get("phases", {}) or label in refuse.get("ids", {})
                or any(re.search(pat, json.dumps(run)) for pat in refuse.get("match", {}))):
            continue
        if run.get("kind") in ("g7", "g7live"):
            blocked = {g for pat, gs in refuse.get("groups", {}).items()
                       if fnmatch.fnmatch(label, pat) for g in gs}
            groups = [g for g in run["groups"] if g not in blocked]
            if not groups:
                continue
            full_groups[label] = groups
        full_runs.append(label)
    complete = expand(full_runs, full_groups, tier="full", leg_shards="auto")
    rigid = {e["id"]: e["capture_build"] for e in complete["include"] if e["id"].startswith("rigid3d-")}
    check("both rigid 3D runs are hosted and only the live one needs the capture build",
          rigid == {"rigid3d-replay": False, "rigid3d-live": True})
    gate8 = [e for e in complete["include"] if e["id"] == "native-rust-gate8"]
    check("full-tier auto shards native-rust-gate8", len(gate8) > 1 and all(e["legs"] for e in gate8))
    check(f"full-tier gate 8 takes 5 shards, none estimated over 24 min (got {[e['est_min'] for e in gate8]})",
          len(gate8) == 5 and max(e["est_min"] for e in gate8) <= 24)
    check("full-tier gate 8 shard watchdogs cover at least 1.5x expected validate minutes",
          all(float(e["watchdog"]) >= 1.5 * (e["est_min"] - setup_minutes(real, e["id"]))
              and float(e["watchdog"]) <= WATCHDOG_MAX for e in gate8))

    smoke_groups = {"g7-native": ["g7-8"]}
    smoke_runs = ["native-rust-gate8", *smoke_groups]
    for mode in ("auto", "force", "off"):
        smoke = expand(smoke_runs, smoke_groups, tier="smoke", leg_shards=mode)
        native = [e for e in smoke["include"] if e["id"] == "native-rust-gate8"]
        core = [e for e in smoke["include"] if e["id"] == "g7-native"]
        check(f"smoke {mode}: only native gate 8 can leg-shard",
              set(smoke["shards"]) == (set() if mode == "off" else {"native-rust-gate8"})
              and (len(native) == 1 and not native[0]["legs"] if mode == "off"
                   else len(native) > 1 and all(e["legs"] for e in native)))
        check(f"smoke {mode}: g7-8 runs as one core job",
              len(core) == 1 and core[0]["group"] == "g7-8" and not core[0]["legs"])
    smoke = expand(["native-rust-gate8"], tier="smoke", leg_shards="auto", max_parallel=1)
    check("smoke auto: watchdog safety still requires shards with only one slot",
          smoke["shards"].get("native-rust-gate8", 1) > 1
          and all((e["est_min"] - setup_minutes(real, e["id"])) <= WATCHDOG_SHARE * float(e["watchdog"])
                  for e in smoke["include"]))
    smoke = expand(smoke_runs, smoke_groups, tier="smoke", leg_shards="force", determinism=[3, 1])
    check("smoke determinism: force still never leg-shards",
          len(smoke["include"]) == 2 * len(smoke_runs) and all(not e["legs"] for e in smoke["include"]))

    with tempfile.TemporaryDirectory() as d:
        os.makedirs(os.path.join(d, "s"))
        open(os.path.join(d, "s", "run-x.sh"), "w").write("A=1\nGROUPS=(ga gb gc gd)\nLEGS=ga,gb,gc,gd\n")
        tab = {
            "minutes": {"long": 60, "mid": 20, "g7-x@g7-8": 40, "pure-1of2": 10, "pure-2of2": 10},
            "fallback_minutes": [["", 5], ["g7-", 18], ["native-", 11]],
            "setup_minutes": [["", 0.5], ["long", 10], ["g7-", 10]],
            "leg_shards": {"long": {"groups": {"from": "s/run-x.sh", "array": "GROUPS"}, "fixed_minutes": 2,
                                    "weights": {"ga": 3, "gb": 1, "gc": 1, "gd": 1},
                                    "together": [["gc", "gd"]],
                                    "partitions": {"2": [["ga"], ["*"]], "3": [["ga"], ["gb"], ["*"]],
                                                   "4": [["ga"], ["gb"], ["gc"], ["gd"]]}}},
        }
        ex = lambda runs, **kw: expand(runs, table=tab, repo=d, warn=w, **kw)
        warns.clear()
        r = ex(["mid", "long", "unknown", "native-rust-gate9"], max_parallel=10, leg_shards="off")
        labs = [e["label"] for e in r["include"]]
        check("off: longest first, unknown labels ordered by their prefix fallback",
              labs == ["long", "mid", "native-rust-gate9", "unknown"])
        check("off: no leg shards, no shard counts", all(e["legs"] == "" for e in r["include"]) and r["shards"] == {})
        check("watchdog: 2x expected validate minutes, clamped to [35, 60]",
              [e["watchdog"] for e in r["include"]] == ["60", "39", "35", "35"])
        r = ex(["long", "mid"], max_parallel=10)
        legs = sorted(e["legs"] for e in r["include"] if e["id"] == "long")
        check("auto with free slots: the long pole is sharded, k=2 (k=3 does not shorten the makespan: ga is the pole)",
              legs == ["ga", "gb,gc,gd"] and r["shards"] == {"long": 2})
        check("auto: shard labels are <label>-<k>of<n>",
              sorted(e["label"] for e in r["include"] if e["id"] == "long") == ["long-1of2", "long-2of2"])
        check("a partition splitting a together set warns and is not offered", any("partition 4" in x for x in warns))
        warns.clear()
        check("a shard is estimated setup + fixed + body x weight share",
              next(e["est_min"] for e in r["include"] if e["legs"] == "ga") == round(10 + 2 + 48 * 3 / 6, 1))
        busy = ["mid"] * 1 + [f"j{n}" for n in range(40)]
        tab["minutes"].update({f"j{n}": 30 for n in range(40)})
        r = ex(["long"] + busy, max_parallel=1)
        off = ex(["long"] + busy, max_parallel=1, leg_shards="off")
        check("auto over the watchdog share: smallest safe k even when makespan grows",
              r["shards"] == {"long": 2}
              and r["estimate"]["makespan_min"] > off["estimate"]["makespan_min"])
        tab["minutes"]["long"] = 40
        r = ex(["long"] + busy, max_parallel=1)
        check("auto under the watchdog share: throughput-bound matrix keeps the old makespan rule",
              not any(e["legs"] for e in r["include"]))
        r = ex(["long", "mid"], max_parallel=10)
        check("auto under the watchdog share: free slots still favor a shorter makespan",
              r["shards"] == {"long": 2})
        tab["minutes"]["long"] = 75
        tab["leg_shards"]["long"]["weights"] = {"ga": 2, "gb": 2, "gc": 1, "gd": 1}
        r = ex(["long"] + busy, max_parallel=1)
        check("auto: two unsafe shards grow to the smallest safe count, three",
              r["shards"] == {"long": 3})
        tab["minutes"]["long"] = 150
        try:
            ex(["long"], max_parallel=10)
            no_safe_partition = False
        except ValueError as err:
            no_safe_partition = "no partition fits the watchdog share" in str(err)
        check("auto: no safe partition reports the table problem", no_safe_partition)
        tab["leg_shards"]["long"]["weights"] = {"ga": 3, "gb": 1, "gc": 1, "gd": 1}
        tab["minutes"]["long"] = 60
        r = ex(["long"] + busy, max_parallel=4, leg_shards="force")
        check("force: the largest valid k regardless", r["shards"] == {"long": 3})
        r = ex(["long", "mid"], max_parallel=10, leg_shards="force", tier="smoke")
        check("smoke force cannot leg-shard another job even if it has partitions",
              r["shards"] == {} and r["include"][0]["label"] == "long")
        r = ex(["g7-x", "pure"], run_groups={"g7-x": ["g7-0", "g7-8"]}, pure_shards=2, max_parallel=10)
        check("gate 7 groups and pure shards expand as before; unknown g7 group falls back to g7- minutes",
              [e["label"] for e in r["include"]] == ["g7-x@g7-8", "g7-x@g7-0", "pure-1of2", "pure-2of2"]
              and r["shards"] == {"g7-x": 2, "pure": 2}
              and r["include"][1]["group"] == "g7-0" and r["include"][2]["shard"] == "1/2")
        r = ex(["long", "pure"], determinism=[3, 1], pure_shards=2, max_parallel=10)
        check("determinism: one job per repeat count, never leg-sharded, pure not split",
              sorted(e["label"] for e in r["include"]) == ["long-det1x3", "long-det2x1", "pure-det1x3", "pure-det2x1"]
              and all(e["legs"] == "" for e in r["include"]) and r["shards"] == {"long": 2, "pure": 2})
        open(os.path.join(d, "s", "run-x.sh"), "w").write("nothing here\n")
        r = ex(["long", "mid"], max_parallel=10)
        check("an unreadable group list degrades to an unsharded job with a warning",
              [e["label"] for e in r["include"]] == ["long", "mid"] and any("cannot read" in x for x in warns))
        check("resolve_partition: '*' takes the rest in runner order",
              resolve_partition([["gc"], ["*"]], ["ga", "gb", "gc"], []) == [["gc"], ["ga", "gb"]])
        check("resolve_partition: an unknown or duplicated group is refused",
              resolve_partition([["gz"], ["*"]], ["ga"], []) is None
              and resolve_partition([["ga"], ["ga", "*"]], ["ga", "gb"], []) is None)
        check("resolve_partition: an empty part is refused", resolve_partition([["ga", "gb"], ["*"]], ["ga", "gb"], []) is None)
        check("makespan: list scheduling", makespan([5, 4, 3, 3], 2) == 8 and makespan([], 3) == 0)

        table_path = os.path.join(d, "timings.json")
        with open(table_path, "w") as f:
            json.dump({"minutes": {"native-rust-gate1": 42, "native-rust-gate8": 57.3, "rtc": 8},
                       "setup_minutes": [["", 0.5], ["native-", 8], ["g7-", 11]], "provenance": {}}, f)
        # Jobs API fixture with only fields used by refresh and timestamps chosen for known medians.
        jobs_fixture = """[
          {"jobs": [
            {"name": "native-rust-gate1", "conclusion": "success", "started_at": "2026-01-01T00:00:00Z",
             "completed_at": "2026-01-01T00:08:00Z", "steps": [
              {"name": "Run ./.github/actions/rs-setup", "conclusion": "success",
               "started_at": "2026-01-01T00:01:00Z", "completed_at": "2026-01-01T00:03:00Z"}]},
            {"name": "native-rust-gate8-1of2", "conclusion": "success", "started_at": "2026-01-01T00:00:00Z",
             "completed_at": "2026-01-01T00:19:00Z", "steps": [
              {"name": "Run ./.github/actions/rs-setup", "conclusion": "success",
               "started_at": "2026-01-01T00:01:00Z", "completed_at": "2026-01-01T00:05:00Z"}]}
          ]}, {"jobs": [
            {"name": "native-rust-gate1", "conclusion": "failure", "started_at": "2026-01-01T00:00:00Z",
             "completed_at": "2026-01-01T00:22:00Z", "steps": [
              {"name": "rs-setup", "conclusion": "success",
               "started_at": "2026-01-01T00:01:00Z", "completed_at": "2026-01-01T00:13:00Z"}]},
            {"name": "capture-build", "conclusion": "success", "started_at": "2026-01-01T00:00:00Z",
             "completed_at": "2026-01-01T00:08:00Z", "steps": [
              {"name": "Run ./.github/actions/rs-setup", "conclusion": "success",
               "started_at": "2026-01-01T00:03:00Z", "completed_at": "2026-01-01T00:04:30Z"}]},
            {"name": "g7-native@g7-8", "conclusion": "failure", "started_at": "2026-01-01T00:00:00Z",
             "completed_at": "2026-01-01T00:01:00Z", "steps": [
              {"name": "Run ./.github/actions/rs-setup", "conclusion": "failure",
               "started_at": "2026-01-01T00:00:30Z", "completed_at": "2026-01-01T00:01:00Z"}]}
          ]}
        ]"""
        with patch("subprocess.check_output", side_effect=[jobs_fixture, '[{"jobs": []}]']) as api:
            rc = main(["--table", table_path, "--refresh", "123", "124"])
        check("refresh: the CLI requests all pages of both runs",
              rc == 0 and [call.args[0][2:] for call in api.call_args_list]
              == [["--paginate", "--slurp", f"repos/{{owner}}/{{repo}}/actions/runs/{rid}/jobs"] for rid in (123, 124)])
        with open(table_path) as f:
            refreshed = json.load(f)
        check("refresh: replace observed medians, keep unobserved labels with their kind's new setup (gate 8: 57.3 - 8 + 4)",
              refreshed["minutes"] == {"native-rust-gate1": 15, "native-rust-gate8": 53.3, "rtc": 8,
                                       "capture-build": 8, "g7-native@g7-8": 1})
        check("refresh: median setup per kind includes leg shards and excludes failed setup",
              dict(refreshed["setup_minutes"]) == {"": 0.5, "native-": 4, "g7-": 11, "capture-build": 1.5})
        check("refresh: an exact setup kind does not become a prefix for other runs",
              setup_minutes(refreshed, "capture-build-other") == 0.5)
        check("refresh: provenance records queried runs, contributing setup runs and job sample counts",
              refreshed["provenance"]["runs"] == [123, 124]
              and refreshed["provenance"]["setup_runs"] == [123]
              and refreshed["provenance"]["jobs_seen"]["native-rust-gate1"] == 2)
    print(f"remote-matrix self-test: {'FAIL' if fails else 'PASS'} ({len(fails)} failing)")
    return 1 if fails else 0


def main(argv):
    a = {"--runs": "[]", "--run-groups": "{}", "--determinism": "", "--pure-shards": "6", "--max-parallel": "16",
         "--leg-shards": "auto", "--tier": "full", "--table": DEFAULT_TABLE, "--repo": DEFAULT_REPO, "--github-output": ""}
    flags, refresh_ids, it = set(), [], iter(argv)
    for x in it:
        if x in ("--self-test", "--explain", "--macos-runners", "--suspended"):
            flags.add(x)
        elif x == "--refresh":
            refresh_ids = [y for y in it]
        elif x in a:
            a[x] = next(it)
        else:
            sys.exit(f"remote-matrix: unknown argument {x}")
    if "--self-test" in flags:
        return self_test()
    if "--macos-runners" in flags:
        if not a["--github-output"]:
            sys.exit("remote-matrix: --macos-runners needs --github-output")
        with open(a["--github-output"], "a") as f:
            f.write("macos_matrix=" + json.dumps(macos_matrix()) + "\n")
        return 0
    if refresh_ids:
        refresh(a["--table"], refresh_ids)
        return 0
    if a["--leg-shards"] not in ("auto", "off", "force"):
        sys.exit(f"remote-matrix: --leg-shards wants auto, off or force, got {a['--leg-shards']}")
    runs = json.loads(a["--runs"])
    if "--suspended" in flags:
        for checks in suspended_checks(runs).values():
            for check in checks:
                print(f"NOT RUN (suspended): {check['check']}: {check['reason']}")
        return 0
    r = expand(runs, json.loads(a["--run-groups"] or "{}"),
               [int(x) for x in a["--determinism"].split(",") if x.strip()], int(a["--pure-shards"]),
               int(a["--max-parallel"]), a["--leg-shards"], json.load(open(a["--table"])), a["--repo"], tier=a["--tier"])
    if a["--github-output"]:
        with open(a["--github-output"], "a") as f:
            f.write("macos_arm64=" + json.dumps(MACOS_ARM64) + "\n")
            f.write("macos_matrix=" + json.dumps(macos_matrix()) + "\n")
            f.write("suspended=" + json.dumps(r["suspended"]) + "\n")
            f.write("matrix=" + json.dumps(r["include"]) + "\n")
            f.write("shards=" + json.dumps(r["shards"]) + "\n")
            f.write("max_parallel=" + str(r["max_parallel"]) + "\n")
            f.write("capture_needed=" + json.dumps(any(i == "macos" or uses_capture_tree(i) for i in runs)) + "\n")
            f.write("windows_watchdog=" + r["estimate"].get("windows", {}).get("watchdog", "") + "\n")
    if "--explain" in flags:
        e = r["estimate"]
        count = len(r["include"])
        jobs_label = "matrix job" if "macos" in r["shards"] or "windows" in e else "job"
        print(f"remote-matrix: {count} {jobs_label}{'' if count == 1 else 's'}, {e['job_minutes']} job-min, est. makespan {e['makespan_min']} min "
              f"on {e['max_parallel']} slots, longest job {e['longest_min']} min"
              + (", leg shards " + ", ".join(f"{k} x{v}" for k, v in e["leg_shards"].items()) if e["leg_shards"] else ""))
        if "macos" in r["shards"]:
            runners = ", ".join(f"{row['runner']}/{row['arch']}" for row in macos_matrix())
            print(f"  macos: Ubuntu macos-bundle prepares imports and Linux references; native m-1/m-file, "
                  f"macos-off, macos-live and macos-swap jobs on each of {runners}, and Ubuntu macos-equiv "
                  f"(comparison for {runners}); durations not yet measured")
        if "rtc" in r["shards"]:
            print("  rtc: Linux Chromium and WebKit job" +
                  (" plus macOS desktop Safari, iPhone Simulator Safari and Apple library sizes job" if MACOS_ARM64 else ""))
        if "windows" in e:
            win = e["windows"]
            print(f"  windows: 8 jobs outside the validate matrix (including 3 swap shards and one swap judge), "
                  f"{win['job_minutes']} job-min, "
                  f"est. makespan {win['makespan_min']} min from bundle through the dependent jobs")
        for x in r["include"]:
            print(f"  {x['est_min']:5.1f}  {x['label']}" + (f"  (--legs {x['legs']})" if x["legs"] else ""))
    elif not a["--github-output"]:
        json.dump(r, sys.stdout)
        print()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

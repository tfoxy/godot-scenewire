#!/usr/bin/env python3
"""validate-summary.py -- the one writer of validate-summary.json (render-stream-validate-summary/2).

  write  validate-summary.py OUT T0 T1
         what validate-increment.sh ran inline until R0a: reads OUT/plan.json and each run
         directory's rc / wall_s / tier-verdict.json / quiet-lock-summary.json, writes
         OUT/validate-summary.json, prints one line per run and exits 1 when any run failed.
  merge  validate-summary.py --merge --out DIR [--expect id,id] [--remote-json FILE] JOBDIR...
         remote runs (scripts/remote-validate.sh, .github/workflows/remote-validate.yml): every
         matrix job ran `validate-increment.sh --only <id>` and left a JOBDIR with its own
         validate-summary.json (and optionally `setup_s`, a number). Combines their rows into one
         summary of the same schema plus an additive `remote` block {run_url, sha, run_key,
         setup_s[], refused[]} taken from --remote-json. An id in --expect with no job summary
         becomes a rc="missing" (failed) row, so a job that died before writing one still fails.
"""
import json
import os
import sys

PHASE_ORDER = {"setup": 0, "native": 1, "g7": 2, "timing": 3}


def lock_totals(d):
    """Quiet-lock wait and hold per mode, summed over the run's own quiet-lock-summary.json files
    (each runner, nested source runs included, writes one from its own log). Symlinked
    directories are not followed: a gate 7 view links its source run, often a source-cache entry
    made by ANOTHER run, and following it counted those holds again (G7q's g7-gsw: 18.6 ks of
    summed wait, of which 6.2 ks were its own)."""
    t = {m: {"holds": 0, "wait_s": 0.0, "hold_s": 0.0} for m in ("shared", "exclusive")}
    files = 0
    for root, dirs, fs in os.walk(d, followlinks=False):
        if "quiet-lock-summary.json" not in fs:
            continue
        try:
            s = json.load(open(os.path.join(root, "quiet-lock-summary.json")))
            for m in t:
                t[m]["holds"] += s["modes"][m]["holds"]
                t[m]["wait_s"] += s["modes"][m]["wait_s_total"]
                t[m]["hold_s"] += s["modes"][m]["hold_s_total"]
            files += 1
        except (OSError, ValueError, KeyError):
            pass
    for m in t:
        t[m]["wait_s"], t[m]["hold_s"] = round(t[m]["wait_s"], 1), round(t[m]["hold_s"], 1)
    return t, files


def bench_instr_block(d):
    """The bench-instr run's counts (R4) for its summary row: {cpu_model, baseline_cpu_model, cases:
    [{case, ir, baseline_ir, delta_pct, threshold_pct, status}]} from <run dir>/run/result.json (the
    checks) and run/bench-instr.json (cpu_model). Present for passing and failing runs alike; None
    (the key is then omitted) when result.json is absent or unreadable, e.g. valgrind missing (rc 3)
    or the build failed, because there are no counts to report."""
    try:
        res = json.load(open(os.path.join(d, "run", "result.json")))
    except (OSError, ValueError):
        return None
    cases = []
    for c in res.get("checks", []):
        cases.append({"case": c["id"].removeprefix("bench-instr-"), "ir": c.get("ir"), "baseline_ir": c.get("baseline_ir"),
                      "delta_pct": c.get("delta_pct"), "threshold_pct": c.get("threshold_pct"), "status": c.get("status")})
    cpu = res.get("cpu_model")
    if cpu is None:
        try:
            cpu = json.load(open(os.path.join(d, "run", "bench-instr.json"))).get("cpu_model")
        except (OSError, ValueError):
            pass
    return {"cpu_model": cpu, "baseline_cpu_model": res.get("baseline_cpu_model"), "cases": cases}


def libcxx_block(d):
    """Include control findings even when the driver failed."""
    try:
        return json.load(open(os.path.join(d, "run", "libcxx-control.json")))
    except (OSError, ValueError):
        return None


def judge_timeouts(d):
    """Only this run's timeout markers; never walk symlinked source evidence."""
    found = []
    for root, dirs, files in os.walk(d, followlinks=False):
        if "judge-timeout.json" not in files:
            continue
        try:
            marker = json.load(open(os.path.join(root, "judge-timeout.json")))
            if marker.get("status") == "judge-timeout":
                found.append(marker)
        except (OSError, ValueError):
            pass
    return found


def collect_rows(out, plan):
    rows, failed = [], 0
    for r in plan["runs"]:
        d = os.path.join(out, r["id"])
        if not os.path.isdir(d):
            continue
        rc = open(os.path.join(d, "rc")).read().strip() if os.path.exists(os.path.join(d, "rc")) else "missing"
        timeouts = judge_timeouts(d)
        if timeouts:
            rc = "judge-timeout"
        tier = {}
        if os.path.exists(os.path.join(d, "tier-verdict.json")):
            try:
                tier = json.load(open(os.path.join(d, "tier-verdict.json")))
            except ValueError:
                pass
        lock, files = lock_totals(d)
        wall = float(open(os.path.join(d, "wall_s")).read()) if os.path.exists(os.path.join(d, "wall_s")) else None
        rows.append({"id": r["id"], "phase": r.get("phase"), "rc": rc, "wall_s": wall,
                     "lock_wait_s": round(lock["shared"]["wait_s"] + lock["exclusive"]["wait_s"], 1),
                     "lock_hold_s": round(lock["shared"]["hold_s"] + lock["exclusive"]["hold_s"], 1),
                     "lock": lock, "lock_summaries": files,
                     "skipped_by_tier": len(tier.get("skipped_by_tier", [])),
                     "skipped_remote": tier.get("skipped_remote", []),
                     "skipped_remote_groups": tier.get("skipped_remote_groups", []),
                     "quiet_not_run": tier.get("quiet_not_run", []),
                     "unavailable": tier.get("unavailable", []),
                     "known_flakes": tier.get("known_flakes", []), "failing": tier.get("failing", [])})
        if timeouts:
            rows[-1]["judge_timeouts"] = timeouts
        # HC4a: the shadow oracle's account (lib/hc-shadow-scan.py), where the run had it on.
        if os.path.exists(os.path.join(d, "hc-shadow.json")):
            try:
                hs = json.load(open(os.path.join(d, "hc-shadow.json")))
                rows[-1]["hc_shadow"] = {k: hs.get(k) for k in
                                         ("hosts", "hosts_shadow_on", "snapshots_checked", "hosts_mismatched")}
            except ValueError:
                rows[-1]["hc_shadow"] = {"unreadable": True}
        if r["id"] == "bench-instr":
            bi = bench_instr_block(d)
            if bi is not None:
                rows[-1]["bench_instr"] = bi
        if r["id"] == "libcxx-control":
            lc = libcxx_block(d)
            if lc is not None:
                rows[-1]["libcxx"] = lc
        failed += rc != "0"
    return rows, failed


def phase_totals(rows):
    phases = {}
    for x in rows:
        ph = phases.setdefault(x["phase"], {"runs": 0, "wall_s_sum": 0.0, "lock_wait_s": 0.0, "lock_hold_s": 0.0})
        ph["runs"] += 1
        ph["wall_s_sum"] = round(ph["wall_s_sum"] + (x["wall_s"] or 0), 1)
        ph["lock_wait_s"] = round(ph["lock_wait_s"] + x["lock_wait_s"], 1)
        ph["lock_hold_s"] = round(ph["lock_hold_s"] + x["lock_hold_s"], 1)
    return phases


def rc_rank(rc):
    """Worse is larger: 0 passes, a number is the exit status, anything else (missing) is worst."""
    try:
        return int(rc)
    except (TypeError, ValueError):
        return 1 << 30


def fold_shards(rows, expected):
    """Sharded runs (the workflow splits `pure` into RS_PURE_SHARD jobs) arrive as several rows with
    one id. Fold each id into ONE row so readers and run ids are unchanged: rc = the worst, wall_s =
    the max (shards run in parallel), lock times and skipped_by_tier summed, failing/unavailable
    unioned, bench_instr from the first row plus `repeats`. `expected` maps id -> shard count: fewer rows than that (a shard job died before writing
    its summary) makes the folded rc "missing". The row gains `shards`: [{rc, wall_s}] for audit."""
    by_id, order = {}, []
    for r in rows:
        if r["id"] not in by_id:
            order.append(r["id"])
        by_id.setdefault(r["id"], []).append(r)
    out = []
    for i in order:
        g = by_id[i]
        want = expected.get(i, 1)
        if len(g) == 1 and want <= 1:
            out.append(g[0])
            continue
        f = dict(g[0])
        worst = max(g, key=lambda r: rc_rank(r["rc"]))
        f["rc"] = "missing" if len(g) < want else worst["rc"]
        if any(r.get("judge_timeouts") or r["rc"] == "judge-timeout" for r in g):
            f["rc"] = "judge-timeout"
            f["missing_shards"] = max(0, want - len(g))
        walls = [r["wall_s"] for r in g if r["wall_s"] is not None]
        f["wall_s"] = max(walls) if walls else None
        f["lock_wait_s"] = round(sum(r["lock_wait_s"] for r in g), 1)
        f["lock_hold_s"] = round(sum(r["lock_hold_s"] for r in g), 1)
        f["lock_summaries"] = sum(r["lock_summaries"] for r in g)
        f["lock"] = {m: {k: round(sum(r["lock"].get(m, {}).get(k, 0) for r in g), 1) for k in ("holds", "wait_s", "hold_s")}
                     for m in ("shared", "exclusive")} if any(r["lock"] for r in g) else {}
        f["skipped_by_tier"] = sum(r["skipped_by_tier"] for r in g)
        for k in ("unavailable", "known_flakes", "failing", "skipped_remote", "skipped_remote_groups", "quiet_not_run", "judge_timeouts"):
            seen = []
            for r in g:
                seen += [x for x in r.get(k, []) if x not in seen]
            f[k] = seen
        hss = [r["hc_shadow"] for r in g if isinstance(r.get("hc_shadow"), dict) and "hosts" in r["hc_shadow"]]
        if hss:  # HC4a: the shards' shadow-oracle accounts, summed
            f["hc_shadow"] = {k: sum(h.get(k) or 0 for h in hss)
                              for k in ("hosts", "hosts_shadow_on", "snapshots_checked", "hosts_mismatched")}
        bis = [r["bench_instr"] for r in g if r.get("bench_instr")]
        if len(bis) > 1:
            # --determinism repeats of one job: the first repeat's block stays on top, every repeat's
            # {cpu_model, cases} is kept in `repeats` (in repeat order; repeats may run on different
            # runners) so a run-to-run or cross-CPU drift is visible
            f["bench_instr"] = dict(bis[0], repeats=[{"cpu_model": b["cpu_model"], "cases": b["cases"]} for b in bis])
        f["shards"] = [{"rc": r["rc"], "wall_s": r["wall_s"]} for r in g]
        out.append(f)
    return out


def emit(out, summary, rows, failed, t0, t1, n_skipped, local=False):
    json.dump(summary, open(os.path.join(out, "validate-summary.json"), "w"), indent=2)
    for x in rows:
        print(f"  {x['id']:<28} [{str(x['phase']):<6}] rc={x['rc']:<3} {x['wall_s'] or 0:>8.1f} s  lock wait {x['lock_wait_s']:>7.1f} s"
              f"  hold {x['lock_hold_s']:>7.1f} s"
              + (f"  skipped-by-tier {x['skipped_by_tier']}" if x["skipped_by_tier"] else "")
              + (f"  unavailable {len(x['unavailable'])}" if x["unavailable"] else "")
              + (f"  judge-timeout {json.dumps(x['judge_timeouts'])}" if x.get("judge_timeouts") else "")
              + (f"  known-flake {','.join(x['known_flakes'])}" if x.get("known_flakes") else "")
              + (f"  INCOMPLETE without approved quiet time: {','.join(x['quiet_not_run'])}" if x.get("quiet_not_run") else "")
              + ("  NOT RUN: needs approved quiet time" if str(x["rc"]) == "77" else "")
              + (f"  NOT RUN (suspended): {', '.join(check['check'] for check in x['suspended'])}" if x.get("suspended") else "")
              + (f"  skipped-remote {','.join(x['skipped_remote_groups']) or len(x['skipped_remote'])}"
                 if x.get("skipped_remote") else ""))
    if local:  # a merged remote summary has no quiet-lock wait of ours to total
        print(f"local: {sum(x['wall_s'] or 0 for x in rows):.0f} s wall, "
              f"{sum(x['lock_wait_s'] for x in rows):.0f} s quiet-lock wait (summed over {len(rows)} runs)")
    print(f"validate-increment: {len(rows) - failed}/{len(rows)} runs pass in {t1 - t0:.0f} s; "
          f"{n_skipped} targets out of reach; summary {out}/validate-summary.json")
    return 1 if failed else 0


def write_mode(out, t0, t1):
    plan = json.load(open(os.path.join(out, "plan.json")))
    rows, failed = collect_rows(out, plan)
    summary = {"schema": "render-stream-validate-summary/2", "wall_s": round(t1 - t0, 1), "runs": rows,
               "phases": phase_totals(rows), "milestone": plan.get("milestone"), "base": plan.get("base"),
               "sabotage": plan["sabotage"], "skipped_targets": len(plan["skipped_targets"]), "failed": failed}
    return emit(out, summary, rows, failed, t0, t1, len(plan["skipped_targets"]), local=True)


def merge_mode(argv):
    out, expect, remote_json, jobs, wall = None, [], None, [], None
    it = iter(argv)
    for a in it:
        if a == "--out":
            out = next(it)
        elif a == "--expect":
            expect = [x for x in next(it).split(",") if x]
        elif a == "--remote-json":
            remote_json = next(it)
        elif a == "--wall-s":
            wall = float(next(it))
        else:
            jobs.append(a)
    if not out:
        sys.exit("validate-summary: --merge needs --out")
    os.makedirs(out, exist_ok=True)
    rows, first, setup_s = [], None, []
    for j in jobs:
        p = os.path.join(j, "validate-summary.json")
        try:
            s = json.load(open(p))
        except (OSError, ValueError):
            continue
        if s.get("partial") is not True:
            first = first or s
        rows.extend(s.get("runs", []))
        try:
            setup_s.append(float(open(os.path.join(j, "setup_s")).read().strip()))
        except (OSError, ValueError):
            pass
    expected_shards = {}
    if remote_json:
        try:
            expected_shards = json.load(open(remote_json)).get("shards") or {}
        except (OSError, ValueError):
            pass
    rows = fold_shards(rows, expected_shards)
    have = {r["id"] for r in rows}
    for i in expect:
        if i not in have:
            rows.append({"id": i, "phase": None, "rc": "missing", "wall_s": None, "lock_wait_s": 0.0,
                         "lock_hold_s": 0.0, "lock": {}, "lock_summaries": 0, "skipped_by_tier": 0,
                         "skipped_remote": [], "skipped_remote_groups": [], "unavailable": [], "known_flakes": [],
                         "failing": []})
    if expect:
        order = {i: n for n, i in enumerate(expect)}
        rows.sort(key=lambda r: (PHASE_ORDER.get(r["phase"], 9), order.get(r["id"], 1 << 30)))
    else:
        rows.sort(key=lambda r: PHASE_ORDER.get(r["phase"], 9))
    failed = sum(1 for r in rows if r["rc"] != "0")
    first = first or {}
    if wall is None:
        wall = round(max([r["wall_s"] or 0 for r in rows] + [0]), 1)
    remote = {"run_url": None, "sha": None, "run_key": None, "refused": []}
    if remote_json:
        remote.update(json.load(open(remote_json)))
    remote["setup_s"] = setup_s
    for row in rows:
        suspended = remote.get("suspended", {}).get(row["id"], [])
        if suspended:
            row["suspended"] = suspended
    summary = {"schema": "render-stream-validate-summary/2", "wall_s": wall, "runs": rows,
               "phases": phase_totals(rows), "milestone": first.get("milestone"), "base": first.get("base"),
               "sabotage": first.get("sabotage"), "skipped_targets": first.get("skipped_targets", 0),
               "failed": failed, "remote": remote}
    return emit(out, summary, rows, failed, 0.0, wall, summary["skipped_targets"])


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--merge":
        sys.exit(merge_mode(sys.argv[2:]))
    out = sys.argv[1]
    sys.exit(write_mode(out, float(sys.argv[2].replace(",", ".")), float(sys.argv[3].replace(",", "."))))

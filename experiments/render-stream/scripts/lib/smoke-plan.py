#!/usr/bin/env python3
"""GRT smoke tier planner (scripts/validate-increment.sh): changed paths in, the
validation targets they can reach out, from scripts/smoke-map.json.

  smoke-plan.py --map smoke-map.json --repo ROOT [--milestone] [--tier smoke|full]
                [--base REF] [--paths-from FILE | PATH...]
  smoke-plan.py --repo ROOT --base REF --print-paths
  (--diff-base REF with --paths-from: sabotage_content reads only the lines the diff adds/removes)
  smoke-plan.py --self-test --map smoke-map.json

Prints a plan (JSON): every changed path with the rules it matched (or `unmatched`, which reaches
everything), the expanded target set, whether sabotage legs run and why, and the runner
invocations (`runs`) validate-increment.sh executes in order, each with its `phase`.

The changed paths are `git diff --name-only REF...HEAD` plus uncommitted and untracked files
(`--base`, default main; GRT4a), or the explicit list. `--milestone` alone is the complete sweep
(every target); `--milestone` with an explicit `--base` is the delta sweep: the full tier over the
targets the diff since REF reaches, with every sabotage leg of those targets (a capture, wire or
unmatched path still reaches everything, which is the escalation to a complete sweep).

Phases (GRT4a): `setup` (pure, lock tests, builds, crates), `native` (native correctness gates),
`g7` (gate 7 file groups and the live groups whose legs are correctness legs), then `timing` (the
map's "timing" targets: native gate 6, whose g6l/g6s/g6c/g6p exclusive legs starved every browser
group sharing a tier with them, the timing live groups and the desktop extras), after everything
else. A receiver's live groups split into `g7live-<r>` (correctness) and `g7live-<r>-timing`.
"""
import json
import os
import re
import subprocess
import sys


def glob_re(glob):
    out, i = "", 0
    while i < len(glob):
        c = glob[i]
        if glob.startswith("**/", i):
            out += "(?:.*/)?"
            i += 3
        elif glob.startswith("**", i):
            out += ".*"
            i += 2
        elif c == "*":
            out += "[^/]*"
            i += 1
        elif c == "?":
            out += "[^/]"
            i += 1
        elif c == "[":
            j = glob.index("]", i)
            out += glob[i:j + 1]
            i = j + 1
        else:
            out += re.escape(c)
            i += 1
    return re.compile("^" + out + "$")


def universe(m):
    u = m["universe"]
    t = set(u["other"])
    for g in u["native"]:
        if g == "gate-minus1":
            t.add("native:gate-minus1@rust")  # gate -1 has no receiver core: one target
        else:
            for c in u["cores"]:
                t.add(f"native:{g}@{c}")
    for g in u["g7"]:
        for r in u["g7_receivers"]:
            t.add(f"g7:{g}@{r}")
    for g in u["g7live"]:
        for r in u["g7live_receivers"]:
            # run-gate7.sh --live: the native receiver runs g7-r only (exit 2 on any other live group);
            # g7-r also runs per browser kind (run-gate6.sh --legs g6c), and g7-k is browser-only.
            if r == "native" and g != "g7-r":
                continue
            # VS4: g7-vp (gate 8's g8vl, render-stream/16 live) is a GSW group: only GSW draws viewport surfaces.
            if g == "g7-vp" and r != "gsw":
                continue
            t.add(f"g7live:{g}@{r}")
    for g in u["g7x"]:
        t.add(f"g7x:{g}")
    for c in u["cargo"]:
        t.add(f"cargo:{c}")
    return t


def expand(pattern, uni):
    if pattern == "*":
        return set(uni)
    if pattern == "none":
        return set()
    if pattern == "native:gate-minus1@*":
        pattern = "native:gate-minus1@rust"
    rx = glob_re(pattern.replace("/", "\x00")) if "*" in pattern else None
    if rx is None:
        return {pattern} & uni if pattern in uni else {pattern}
    return {t for t in uni if rx.match(t.replace("/", "\x00"))}


def changed_paths(repo, base):
    """`git diff --name-only BASE...HEAD`, plus uncommitted and untracked files, sorted."""
    out = set()
    for cmd in (["diff", "--name-only", f"{base}...HEAD"], ["diff", "--name-only", "HEAD"],
                ["ls-files", "--others", "--exclude-standard"]):
        r = subprocess.run(["git", "-C", repo, *cmd], capture_output=True, text=True)
        if r.returncode != 0:
            raise SystemExit(f"smoke-plan: git {' '.join(cmd)} failed: {r.stderr.strip()}")
        out |= {l.strip() for l in r.stdout.splitlines() if l.strip()}
    return sorted(out)


def diff_lines(repo, base, path):
    """The lines `path` adds or removes: `git diff -U0 BASE...HEAD` plus the uncommitted diff.
    None when git cannot say (no repo, a bad base)."""
    out = []
    for rng in ([f"{base}...HEAD"], ["HEAD"]):
        r = subprocess.run(["git", "-C", repo, "diff", "-U0", *rng, "--", path], capture_output=True, text=True)
        if r.returncode != 0:
            return None
        out += [l[1:] for l in r.stdout.splitlines()
                if l[:1] in "+-" and not l.startswith(("+++", "---"))]
    return "\n".join(out)


def content_names_sabotage(repo, path, diff_base, rx, untracked):
    """Why `path` turns the sabotage legs on by content, or "" when it does not. With a base, only
    the lines the diff adds or removes count (an untracked new file counts whole): a comment that
    already named a sabotage in capture/CMakeLists.txt must not switch every sabotage leg on for a
    one-line source addition. Without a base (or when git fails), the whole file counts."""
    f = os.path.join(repo, path)
    text, mode = None, "its content names a sabotage/mutation"
    if diff_base is not None and path not in untracked:
        text = diff_lines(repo, diff_base, path)
        mode = "the diff adds or removes a line naming a sabotage/mutation"
    if text is None:
        if diff_base is None:
            mode = "its whole content names a sabotage/mutation (no diff base available)"
        try:
            if not (os.path.isfile(f) and os.path.getsize(f) < 32 * 1024 * 1024):
                return ""
            with open(f, "rb") as fh:
                text = fh.read().decode("utf8", "replace")
        except OSError:
            return ""
        if diff_base is not None and path not in untracked:
            mode = "its whole content names a sabotage/mutation (git diff failed)"
        elif diff_base is not None:
            mode = "new untracked file names a sabotage/mutation"
    # Session metadata records the absence of a sabotage as JSON null. Ignore only that field;
    # another sabotage name (or tamper) on the same line still selects the legs.
    text = re.sub(r'"sabotage"\s*:\s*null\b', "", text)
    return mode if rx.search(text) else ""


def untracked_files(repo):
    r = subprocess.run(["git", "-C", repo, "ls-files", "--others", "--exclude-standard"],
                       capture_output=True, text=True)
    return {l.strip() for l in r.stdout.splitlines() if l.strip()} if r.returncode == 0 else set()


def plan(m, paths, repo, milestone=False, tier="smoke", base=None, diff_base=None, only=""):
    """`milestone` True with `base` None: the complete sweep; with `base`: the delta sweep.
    `diff_base`: the ref the diff is taken against; sabotage_content then reads only the changed lines."""
    untracked = untracked_files(repo) if diff_base is not None else set()
    uni = universe(m)
    rules = [(r, [glob_re(p) for p in r["paths"]]) for r in m["rules"]]
    sab_paths = [glob_re(p) for p in m["sabotage_paths"]]
    sab_content = re.compile(m["sabotage_content"])
    targets = {"pure"}
    per_path = []
    sabotage_why = []
    for p in paths:
        matched = []
        reach = set()
        for r, rxs in rules:
            if any(rx.match(p) for rx in rxs):
                matched.append(r["why"])
                for pat in r["reach"]:
                    reach |= expand(pat, uni)
                if r.get("exclusive"):
                    break
        if not matched:
            reach = set(uni)
        targets |= reach
        per_path.append({"path": p, "rules": matched or ["unmatched: reaches every target"],
                         "targets": len(reach)})
        if any(rx.match(p) for rx in sab_paths):
            sabotage_why.append(f"{p}: a checker/runner/sabotage path")
        elif not (matched and all(r.startswith("docs") for r in matched)):
            why = content_names_sabotage(repo, p, diff_base, sab_content, untracked)
            if why:
                sabotage_why.append(f"{p}: {why}")
    if milestone and base is None:
        targets = set(uni)
        sabotage_why = ["--milestone: a sweep runs every leg"]
    elif milestone:
        sabotage_why = [f"--milestone --base {base}: a delta sweep runs every leg of the targets it reaches"]
    targets |= set(only.split(",")) & set(m["universe"].get("opt_in", []))
    return {
        "schema": "render-stream-smoke-plan/1",
        "milestone": ("delta" if base is not None else "complete") if milestone else False,
        "base": base,
        "tier": "full" if milestone else tier,
        "paths": per_path,
        "unmatched": [x["path"] for x in per_path if x["rules"][0].startswith("unmatched")],
        "targets": sorted(targets),
        "sabotage": {"run": bool(sabotage_why), "why": sabotage_why},
        "runs": runs(targets, m, bool(sabotage_why), "full" if milestone else tier),
        "skipped_targets": sorted(uni - targets),
        "smoke_deferred": list(DEFERRED),
    }


DEFERRED = []


def timing_targets(m, uni):
    """The map's "timing" patterns, expanded: targets whose runs go in the last phase."""
    out = set()
    for pat in m.get("timing", []):
        out |= expand(pat, uni)
    return out


def runs(targets, m, sabotage, tier="smoke"):
    """The runner invocations, in order: lock/pure/builds, then native gates (whose full runs feed
    the source cache), then gate 7's file groups, live groups and desktop extras."""
    u = m["universe"]
    timing = timing_targets(m, universe(m))
    out = []
    order = ["gate-minus1"] + [g for g in u["native"] if g != "gate-minus1"]
    if "lock-tests" in targets:
        out.append({"id": "lock-tests", "kind": "lock-tests"})
    out.append({"id": "pure", "kind": "pure"})
    if "capture-build" in targets:
        out.append({"id": "capture-build", "kind": "capture-build"})
    if "windows" in targets:
        out.append({"id": "windows", "kind": "windows"})
    if "macos" in targets:
        out.append({"id": "macos", "kind": "macos"})
    if "rtc" in targets:
        out.append({"id": "rtc", "kind": "rtc"})
    if "libcxx-control" in targets:
        out.append({"id": "libcxx-control", "kind": "libcxx", "phase": "native"})
    for c in u["cargo"]:
        if f"cargo:{c}" in targets:
            out.append({"id": f"cargo-{os.path.basename(c)}", "kind": "cargo", "crate": c})
    if "pnpm-test" in targets:
        out.append({"id": "pnpm-test", "kind": "pnpm-test"})
    if "canvas-pixel" in targets:
        out.append({"id": "canvas-pixel", "kind": "canvas-pixel"})
    if "bench-instr" in targets:  # R4: instruction counts (load-insensitive, so a setup-phase run)
        out.append({"id": "bench-instr", "kind": "bench-instr"})
    for core in u["cores"]:
        gates = [g for g in order if f"native:{g}@{core}" in targets]
        for g in gates:
            if g == "gate-minus1" and core != "rust":
                continue
            out.append({"id": f"native-{core}-{g}", "kind": "native", "gate": g, "core": core,
                        "sabotage": sabotage,
                        "phase": "timing" if f"native:{g}@{core}" in timing else "native"})
    sm = m.get("smoke", {})
    collapse = sm.get("collapse_at", 3)
    deferred = []
    collapsed = False
    for r in u["g7_receivers"]:
        groups = [g for g in u["g7"] if f"g7:{g}@{r}" in targets]
        if not groups:
            continue
        if tier == "smoke" and sm.get("g7") and len(groups) >= collapse:
            # a change reaching most groups is shared code: the first group stands for the rest
            deferred += [f"g7:{g}@{r}" for g in groups[1:]]
            groups = groups[:1]
            collapsed = True
        run = {"id": f"g7-{r.replace('/', '-')}", "kind": "g7", "receiver": r, "groups": groups, "phase": "g7"}
        if tier == "smoke" and sm.get("g7"):
            run["gate7_smoke_legs"] = ",".join(sm["g7"]["legs"])
            run["smoke_legs"] = {g: 1 for g in groups}
        out.append(run)
    for r in u["g7live_receivers"]:
        groups = [g for g in u["g7live"] if f"g7live:{g}@{r}" in targets]
        if tier == "smoke":  # smoke.defer: groups too expensive for smoke (g7-k's 300 s soak legs)
            dg = [g for g in groups if g in sm.get("defer", [])]
            deferred += [f"g7live:{g}@{r}" for g in dg]
            groups = [g for g in groups if g not in dg]
        if not groups:
            continue
        rid = f"g7live-{r.replace('/', '-')}"
        table = sm.get("g7live", {})
        if tier == "smoke" and sum(1 for g in groups if g in table) >= collapse:
            first = next(g for g in groups if g in table)
            deferred += [f"g7live:{g}@{r}" for g in groups if g != first]
            groups = [first]
            collapsed = True
        elif tier == "smoke" and collapsed and not any(g in table for g in groups):
            deferred += [f"g7live:{g}@{r}" for g in groups]  # no smoke leg of its own
            continue
        keep = [g for g in groups if tier == "smoke" and g in table]
        rest = [g for g in groups if g not in keep]
        is_timing = lambda g: f"g7live:{g}@{r}" in timing
        # GRT4a: correctness groups and timing groups never share a run (so the correctness run gets
        # fast frames and the timing run waits for the timing phase).
        rest_c = [g for g in rest if not is_timing(g)]  # (g7-r and g7-k are timing groups)
        rest_t = [g for g in rest if is_timing(g)]
        if rest_c:
            out.append({"id": rid, "kind": "g7live", "receiver": r, "groups": rest_c, "phase": "g7"})
        if rest_t:
            out.append({"id": f"{rid}-timing", "kind": "g7live", "receiver": r, "groups": rest_t,
                        "phase": "timing"})
        for g in keep:  # one run per group: the filter is per native runner
            e = table[g]
            out.append({"id": f"{rid}-{g}", "kind": "g7live", "receiver": r, "groups": [g],
                        "rs_smoke_legs": ",".join(e["legs"]), "smoke_legs": {g: len(e["legs"])},
                        "full_legs": e.get("full_legs"), "phase": "timing" if is_timing(g) else "g7"})
    x = [g for g in u["g7x"] if f"g7x:{g}" in targets]
    if x and tier == "smoke" and collapsed:
        deferred += [f"g7x:{g}" for g in x]
        x = []
    DEFERRED[:] = deferred
    if x:
        out.append({"id": "g7x", "kind": "g7x", "groups": x,
                    "phase": "timing" if any(f"g7x:{g}" in timing for g in x) else "g7"})
    for r in out:
        r.setdefault("phase", "setup")
        # run-gate7.sh refuses every live group but g7-r on the native receiver (exit 2): never plan one
        assert not (r["kind"] == "g7live" and r.get("receiver") == "native"
                    and set(r["groups"]) - {"g7-r"}), r
    order_ = {"setup": 0, "native": 1, "g7": 2, "timing": 3}
    out.sort(key=lambda r: order_[r["phase"]])  # stable: keeps the order above within a phase
    return out


def base_self_test():
    """changed_paths in a throwaway git repo: --base moves the diff set."""
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        g = lambda *a: subprocess.run(["git", "-C", d, *a], capture_output=True, text=True, check=True).stdout.strip()
        g("init", "-q", "-b", "main")
        g("config", "user.email", "t@example.invalid")
        g("config", "user.name", "t")
        w = lambda f: (os.makedirs(os.path.dirname(os.path.join(d, f)) or d, exist_ok=True),
                       open(os.path.join(d, f), "w").write(f))
        w("a.txt"); g("add", "-A"); g("commit", "-qm", "a")
        first = g("rev-parse", "HEAD")
        w("b/b.txt"); g("add", "-A"); g("commit", "-qm", "b")
        second = g("rev-parse", "HEAD")
        g("checkout", "-qb", "work")
        w("c.txt"); g("add", "-A"); g("commit", "-qm", "c")
        w("untracked.txt")
        with open(os.path.join(d, "a.txt"), "a") as fh:
            fh.write("dirty")
        on_main = changed_paths(d, "main")
        on_first = changed_paths(d, first)
        on_second = changed_paths(d, second)
    return (on_main == ["a.txt", "c.txt", "untracked.txt"] and on_first == ["a.txt", "b/b.txt", "c.txt", "untracked.txt"]
            and on_second == on_main)


def sabotage_diff_self_test(m):
    """plan() in a throwaway git repo: sabotage_content reads the diff's lines, not whole files."""
    import tempfile
    cm = "experiments/render-stream/capture/CMakeLists.txt"
    src = "experiments/render-stream/capture/src/hooks.cpp"
    new = "experiments/render-stream/capture/src/new_thing.cpp"
    golden = "experiments/render-stream/protocol/golden-99/session.json"
    res = {}
    with tempfile.TemporaryDirectory() as d:
        g = lambda *a: subprocess.run(["git", "-C", d, *a], capture_output=True, text=True, check=True).stdout.strip()
        w = lambda f, t, mode="w": (os.makedirs(os.path.dirname(os.path.join(d, f)), exist_ok=True),
                                    open(os.path.join(d, f), mode).write(t))
        g("init", "-q", "-b", "main")
        g("config", "user.email", "t@example.invalid")
        g("config", "user.name", "t")
        w(cm, "# the sabotage legs link this\nadd_library(a a.cpp)\n")
        w(src, "int a;\n")
        g("add", "-A"); g("commit", "-qm", "base")
        g("checkout", "-qb", "work")
        P = lambda paths, db="main": plan(m, paths, d, False, "smoke", None, db)["sabotage"]
        w(cm, "# the sabotage legs link this\nadd_library(a a.cpp)\nadd_library(b b.cpp)\n")
        g("commit", "-qam", "plain edit")
        res["plain"] = P([cm])
        res["nobase"] = P([cm], None)
        w(src, "int a;\n// sabotage: flip it\n", "w")
        g("commit", "-qam", "names one")
        res["named"] = P([src])
        w(src, "int a;\n// sabotage: flip it\nint b;\n", "w")  # uncommitted edit, line does not name one
        res["dirty"] = P([cm, src])
        w(new, "// tamper with it\n")
        res["untracked"] = P([new])
        res["badbase"] = P([cm], "no-such-ref")
        w(golden, '{"sabotage":null}\n')
        res["golden_untracked_null"] = P([golden])
        g("add", golden); g("commit", "-qm", "golden session")
        res["golden_null"] = P([golden])
        res["golden_null_nobase"] = P([golden], None)
        w(golden, '{"sabotage" : \n null}\n')
        res["golden_null_space"] = P([golden])
        w(golden, '{"sabotage":"hint-unknown-hash"}\n')
        res["golden_kind"] = P([golden])
        g("commit", "-qam", "real sabotage")
        w(golden, '{"sabotage":null}\n')
        res["golden_removed_kind"] = P([golden], "HEAD")
        w(golden, '{"sabotage":null,"kind":"sabotage-hint-unknown-hash"}\n')
        res["golden_null_and_kind"] = P([golden])
        w(golden, '{"sabotage":"null"}\n')
        res["golden_null_string"] = P([golden])
        w(golden, '{"sabotage":null,"note":"tamper"}\n')
        res["golden_null_and_tamper"] = P([golden])
    return res


def self_test(m):
    fails = 0

    def check(name, ok):
        nonlocal fails
        print(("PASS " if ok else "FAIL ") + name)
        fails += 0 if ok else 1

    repo = "/nonexistent"
    uni = universe(m)
    P = lambda *ps, ms=False: plan(m, list(ps), repo, ms)
    pixel_paths = [
        "packages/canvas/rust-prototype/src/canvas_items/gl.rs",
        "packages/canvas/rust-draw-list/src/lib.rs",
        "packages/canvas/rust-prototype/scripts/build-canvas-items-test.sh",
        "packages/render-stream-client/src/godot/shaders/item-shader.ts",
        "experiments/render-stream/web/canvas-pixel/src/canvas-items-program-entry.ts",
        "experiments/render-stream/web/canvas-pixel/src/canvas-items-program-cases.ts",
        "experiments/render-stream/web/canvas-pixel/src/canvas-items-cases.ts",
        "packages/browser-harness/src/sharp.ts",
        "packages/browser-harness/package.json",
        "experiments/render-stream/web/canvas-pixel/test/canvasItemsProgramPixel.test.ts",
        "vitest.config.ts",
        "experiments/render-stream/scripts/run-canvas-pixel.sh",
    ]
    for path in pixel_paths:
        for tier in ("smoke", "full"):
            pixel = plan(m, [path], repo, tier=tier)
            check(f"{path} gates canvas pixels in {tier}", not pixel["unmatched"]
                  and {"id": "canvas-pixel", "kind": "canvas-pixel", "phase": "setup"} in pixel["runs"])
    for name in ("LICENSE-OpenSans", "OpenSans_SemiBold.woff2"):
        for tier in ("smoke", "full"):
            fonts = plan(m, ["experiments/render-stream/fixtures/fonts/" + name], repo, tier=tier)
            check(f"copied {name} reaches only the gate 4 consumers in {tier}",
                  not fonts["unmatched"] and set(fonts["targets"]) == {
                      "pure", "native:gate4@rust", "g7:g7-4@gsw", "g7:g7-4@web/rust"})
    for name in ("check-scenewire-boundary.ts", "check-scenewire-boundary.test.ts"):
        boundary = P("scripts/" + name)
        check(f"{name} reaches its workspace checks only",
              not boundary["unmatched"] and set(boundary["targets"]) == {"pure", "pnpm-test"})
    scene_web_paths = [
        "packages/html/src/index.ts",
        "packages/canvas/src/executor-webgl.ts",
        "packages/canvas/msdf-generator/src/index.ts",
        "packages/test-harness/src/canvas-pixel/canvas-items-entry.ts",
        "packages/test-harness/src/image-diff.ts",
        "packages/test-harness/src/image-diff-types.ts",
        "packages/test-harness/package.json",
        "packages/test-harness/test/canvasItemsRustPixel.test.ts",
        "packages/effects/src/index.ts",
        "packages/hb-gpu/src/index.ts",
        "scripts/test-canvas-items-parity.sh",
    ]
    for path in scene_web_paths:
        for tier in ("smoke", "full"):
            scene_web = plan(m, [path], repo, tier=tier)
            check(f"{path} leaves Scenewire canvas pixels out of {tier}",
                  not scene_web["unmatched"]
                  and "canvas-pixel" not in {r["id"] for r in scene_web["runs"]}
                  and "pnpm-test" in {r["id"] for r in scene_web["runs"]})
    check("canvas-pixel is explicitly refused on software-only hosted runners",
          "llvmpipe" in m["remote"]["refuse"]["ids"].get("canvas-pixel", ""))
    a = P("experiments/render-stream/results/grt.md")
    check("a doc reaches nothing but the pure self-tests", a["targets"] == ["pure"])
    check("opt-in target stays out of wildcard and complete milestone",
          "libcxx-control" not in expand("*", uni) and "libcxx-control" not in P(ms=True)["targets"])
    explicit = plan(m, [], repo, only="libcxx-control")
    check("explicit --only reaches the opt-in target without a matching diff",
          set(explicit["targets"]) == {"pure", "libcxx-control"})
    control = P("experiments/render-stream/scripts/libcxx-control.sh")
    check("libcxx driver reaches its opt-in native run",
          set(control["targets"]) == {"pure", "libcxx-control"}
          and {"id": "libcxx-control", "kind": "libcxx", "phase": "native"} in control["runs"])
    pin = P("experiments/render-stream/scripts/lib/llvm-mingw.sh")
    check("the Windows pin reaches only pure and windows", set(pin["targets"]) == {"pure", "windows"})
    for path in ["rs-net/src/lib.rs", "rs-net/tests/wt.rs", "rs-net/Cargo.toml",
                 "rs-net/Cargo.lock", "rs-net/.cargo/config.toml", "rs-net/vendor/wtransport/src/lib.rs",
                 "scripts/build-rs-net.sh"]:
        net = P("experiments/render-stream/" + path)
        check(f"{path} reaches the Linux, Windows and macOS net checks only",
              not net["unmatched"] and set(net["targets"]) == {
                  "pure", "capture-build", "cargo:experiments/render-stream/rs-net", "windows", "macos", "rtc"}
              and {"id": "windows", "kind": "windows", "phase": "setup"} in net["runs"]
              and {"id": "macos", "kind": "macos", "phase": "setup"} in net["runs"])
    for path in ("rs-net/src/rtc/mod.rs", "rs-net/src/bin/rs-net-rtc-probe.rs",
                 "rs-net/vendor/str0m-rust-crypto/src/lib.rs", "rtc/page/index.html",
                 "rtc/run-browsers.ts", "scripts/rtc-g0.sh", "scripts/rtc-sizes.py", "scripts/lib/rtc-run.py",
                 "scripts/lib/remote-merge-rtc.py", "scripts/test/self-test-rtc.py"):
        rtc = P("experiments/render-stream/" + path)
        check(f"{path} reaches rtc without rendered capture/platform gates",
              not rtc["unmatched"] and "rtc" in rtc["targets"]
              and set(rtc["targets"]) <= {"pure", "rtc", "cargo:experiments/render-stream/rs-net"}
              and {"id": "rtc", "kind": "rtc", "phase": "setup"} in rtc["runs"])
    for name in ("lib/m1-driver.py", "lib/m1-bundle.py", "m-runtime-test.py", "lib/mfile-driver.py",
                 "lib/mfile-bundle.py", "lib/m-equiv.py", "mfile-linux-ref.sh", "m-file-test.py", "lib/mlive-driver.py", "lib/mlive-bundle.py",
                 "fetch-cft-macos.py", "test/self-test-mlive-driver.ts"):
        runtime = P("experiments/render-stream/scripts/" + name)
        check(f"{name} reaches the macOS runtime and pure checks only",
              not runtime["unmatched"] and set(runtime["targets"]) == {"pure", "macos"})
    launcher = P("experiments/render-stream/scripts/lib/w1-driver.py")
    check("the shared stock-template launcher reaches Windows and macOS",
          not launcher["unmatched"] and set(launcher["targets"]) == {"pure", "windows", "macos"})
    for name in ("wfile-driver.py", "wfile-legs.json", "w-equiv.py"):
        shared = P("experiments/render-stream/scripts/lib/" + name)
        check(f"shared {name} reaches Windows and macOS",
              not shared["unmatched"] and set(shared["targets"]) == {"pure", "windows", "macos"})
    spike = P("experiments/render-stream/fixtures/spike/main.gd")
    check("the shared gate -1 fixture also reaches macOS", "macos" in spike["targets"])
    platform = P("experiments/render-stream/capture/src/rs_platform.h")
    check("shared capture source reaches windows in setup", "windows" in platform["targets"]
          and {"id": "windows", "kind": "windows", "phase": "setup"} in platform["runs"])
    check("shared capture source reaches macos in setup", "macos" in platform["targets"]
          and {"id": "macos", "kind": "macos", "phase": "setup"} in platform["runs"])
    b = P("experiments/render-stream/some/new/thing.xyz")
    check("an unknown path reaches every target", set(b["targets"]) == uni and b["unmatched"])
    c = P("experiments/render-stream/scripts/lib/quiet.sh")
    check("the lock reaches its own tests only", set(c["targets"]) == {"pure", "lock-tests"})
    d = P("experiments/render-stream/rs-core/src/decode.rs")
    nat = {t for t in d["targets"] if t.startswith("native:")}
    check("rs-core reaches native gates on the rust core only",
          nat and all(t.endswith("@rust") for t in nat) and "native:gate0@rust" in nat)
    check("rs-core reaches gsw and the web rust core",
          "g7:g7-3@gsw" in d["targets"] and "g7:g7-3@web/rust" in d["targets"])
    check("rs-core and the goldens reach bench-instr, a setup-phase run that is not timing (R4)",
          "bench-instr" in d["targets"] and "bench-instr" in P("experiments/render-stream/protocol/golden-6/inline.rs6")["targets"]
          and "bench-instr" not in P("experiments/render-stream/scripts/lib/quiet.sh")["targets"]
          and "bench-instr" not in timing_targets(m, uni)
          and {"id": "bench-instr", "kind": "bench-instr", "phase": "setup"} in d["runs"])
    check("no target names the GDScript core (G7gd removed it)",
          not any("gdscript" in t for t in uni))
    e = P("experiments/render-stream/scripts/lib/gate3-checks.ts")
    check("a gate 3 checker reaches gate 3 only (every g7-3 receiver)",
          {t for t in e["targets"] if t.startswith("native:")} == {"native:gate3@rust"}
          and "g7:g7-3@gsw" in e["targets"] and "g7:g7-2@gsw" not in e["targets"])
    check("a checker in the diff runs the sabotage legs", e["sabotage"]["run"])
    check("rs-core without sabotage content skips the sabotage legs", not d["sabotage"]["run"])
    f = P("experiments/render-stream/capture/src/hooks.cpp")
    check("the capture library reaches everything", set(f["targets"]) == uni)
    for path in ("experiments/render-stream/fixtures/texture-dimensionality/probe.gd",
                 "experiments/render-stream/scripts/probe-texture-dimensionality.sh",
                 "experiments/render-stream/scripts/lib/check-texture-dimensionality.py",
                 "experiments/render-stream/scripts/probe-texture-adoption.sh",
                 "experiments/render-stream/scripts/lib/check-texture-adoption.py"):
        dimensionality = P(path)
        check(path + " reaches adoption validation without a map gap",
              not dimensionality["unmatched"] and set(dimensionality["targets"])
              == {"capture-build", "pure", "native:gate8@rust"})
    seam = P("experiments/render-stream/capture/src/rs_adopt.cpp", "experiments/render-stream/capture/src/rs_texture_decode.h")
    check("the gate 8 seams reach the build, the pure tests, gate 0 and gate 8 only (G8w, G8a)",
          set(seam["targets"]) == {"capture-build", "pure", "macos", "native:gate0@rust", "native:gate8@rust"})
    delivery = P("experiments/render-stream/capture/src/rs_texture_delivery.cpp", "experiments/render-stream/capture/test/rs9_codec_test.cpp")
    check("the texture delivery seam reaches the build, the pure tests, gate 0 and gate 8 only (G8k9)",
          set(delivery["targets"]) == {"capture-build", "pure", "macos", "native:gate0@rust", "native:gate8@rust"})
    cache = P("experiments/render-stream/capture/src/rs_texture_cache.cpp",
              "experiments/render-stream/scripts/prepare-textures.sh", "experiments/render-stream/scripts/prepare_textures.gd")
    check("the texture cache and the prepare step reach the build, the pure tests, gate 0 and gate 8 only (G8kc)",
          set(cache["targets"]) == {"capture-build", "pure", "macos", "native:gate0@rust", "native:gate8@rust"})
    for name in ("test_paths.h", "rs_texture_cache_test.cpp", "rs_publish_test.cpp", "rs_net_module_test.cpp"):
        check(f"the file-test helper or consumer {name} reaches the Linux, Windows and macOS tests only",
              set(P("experiments/render-stream/capture/test/" + name)["targets"]) == {"capture-build", "pure", "windows", "macos"})
    check("a cache source and its unit test keep both production and Windows coverage",
          set(P("experiments/render-stream/capture/src/rs_texture_cache.cpp",
                "experiments/render-stream/capture/test/rs_texture_cache_test.cpp")["targets"])
          == {"capture-build", "pure", "windows", "macos", "native:gate0@rust", "native:gate8@rust"})
    check("the cache's call sites (hooks.cpp, entry.cpp) next to it still reach everything",
          set(P("experiments/render-stream/capture/src/rs_texture_cache.cpp", "experiments/render-stream/capture/src/entry.cpp")["targets"]) == uni)
    check("a shared capture file next to the delivery seam still reaches everything",
          set(P("experiments/render-stream/capture/src/rs_texture_delivery.h", "experiments/render-stream/capture/src/rs_mirror.cpp")["targets"]) == uni)
    check("a shared capture file next to a seam still reaches everything",
          set(P("experiments/render-stream/capture/src/rs_adopt.cpp", "experiments/render-stream/capture/src/entry.cpp")["targets"]) == uni)
    g = P("experiments/render-stream/scripts/lib/gate5-checks.ts")
    check("gate5-* does not reach gate 5.5", "native:gate55@rust" not in g["targets"])
    h = P("experiments/render-stream/scripts/lib/gate55d-checks.ts")
    check("gate55* does not reach gate 5", "native:gate5@rust" not in h["targets"] and "native:gate55@rust" in h["targets"])
    i = P("experiments/render-stream/receiver/README.md")
    check("a .md under the receiver is still a doc (exclusive rule)", i["targets"] == ["pure"])
    j = P("experiments/render-stream/web/gsw-receiver/main.ts")
    # G8kp: gate 8's g8kp group replays its /9 recording in the GSW page, so native gate 8 too.
    check("the GSW page reaches gsw (and gate 8's GSW legs) only", j["targets"] and all(
        t in ("pure", "cargo:experiments/render-stream/web/gsw-rs", "g7x:g7-dev", "g7x:g7-bench") or t.endswith("@gsw")
        or t.startswith("native:gate8@")
        for t in j["targets"]) and any(t.startswith("native:gate8@") for t in j["targets"]))
    canvas = P("packages/canvas/rust-prototype/src/lib.rs")
    check("rust-prototype changes select cargo-gsw-rs and its crate run",
          "cargo:experiments/render-stream/web/gsw-rs" in canvas["targets"] and
          {"id": "cargo-gsw-rs", "kind": "cargo", "crate": "experiments/render-stream/web/gsw-rs",
           "phase": "setup"} in canvas["runs"])
    k = P("experiments/render-stream/results/grt.md", ms=True)
    check("--milestone runs everything with sabotage", set(k["targets"]) == uni and k["sabotage"]["run"])
    kinds = [r["kind"] for r in f["runs"]]
    check("runs: native before g7 (sources first)", kinds.index("native") < kinds.index("g7"))
    check("every universe target is reachable by '*'", expand("*", uni) == uni)
    live = P("experiments/render-stream/scripts/lib/gate1-live.ts")
    sl = [r for r in live["runs"] if r["kind"] == "g7live" and r.get("rs_smoke_legs")]
    check("smoke: a gate 1 change plans one g7-1 live run per browser with its smoke legs",
          {r["id"] for r in sl} == {"g7live-gsw-g7-1", "g7live-web-rust-g7-1"}
          and all(r["rs_smoke_legs"] == "import,capture,reference,live" for r in sl))
    shared = P("experiments/render-stream/scripts/lib/gate7-live-legs.ts")
    check("smoke: shared live code runs g7-1 per browser and defers the other groups",
          {r["id"] for r in shared["runs"] if r["kind"] == "g7live"} >= {"g7live-gsw-g7-1", "g7live-web-rust-g7-1"}
          and "g7live:g7-6@gsw" in shared["smoke_deferred"]
          and not any(r["id"].endswith("g7-6") for r in shared["runs"]))
    full = plan(m, ["experiments/render-stream/scripts/lib/gate7-live-legs.ts"], repo, False, "full")
    check("full: the same diff plans each receiver's live groups whole, no leg filter",
          not any(r.get("rs_smoke_legs") for r in full["runs"]) and not full["smoke_deferred"]
          and any(r["id"] == "g7live-gsw" and "g7-1" in r["groups"] for r in full["runs"])
          and any(r["id"] == "g7live-gsw-timing" and "g7-6" in r["groups"] for r in full["runs"]))
    # GRT4a item 1: run-gate7.sh refuses every live group but g7-r on the native receiver.
    every = [P("experiments/render-stream/capture/src/hooks.cpp", ms=True), full,
             P("experiments/render-stream/scripts/lib/gate6l-checks.ts"),
             plan(m, ["experiments/render-stream/scripts/lib/gate6l-checks.ts"], repo, False, "full")]
    check("the planner never pairs the native receiver with g7-lc (or any live group but g7-r)",
          not any(t.startswith("g7live:") and t.endswith("@native") and t != "g7live:g7-r@native" for t in uni)
          and all(set(r["groups"]) <= {"g7-r"} for p_ in every for r in p_["runs"]
                  if r["kind"] == "g7live" and r.get("receiver") == "native")
          and any(r.get("receiver") == "native" and r["groups"] == ["g7-r"] for r in every[0]["runs"]))
    # Browser g7-r and g7-k: the complete sweep plans them, in the timing live runs; native stays g7-r.
    want = {"g7live:g7-r@native", "g7live:g7-r@gsw", "g7live:g7-r@web/rust", "g7live:g7-k@gsw", "g7live:g7-k@web/rust"}
    got = {t for t in uni if t.startswith("g7live:") and (t.endswith("@native") or t.split(":")[1].split("@")[0] in ("g7-r", "g7-k"))}
    check("the universe has g7-r on native, gsw and web/rust and g7-k on both browsers, nothing else on native",
          got == want)
    mr = {r["id"]: r for r in every[0]["runs"]}
    check("milestone: g7-r and g7-k ride the browsers' -timing live runs, g7-r alone the native one",
          all({"g7-r", "g7-k"} <= set(mr[f"g7live-{k}-timing"]["groups"]) and mr[f"g7live-{k}-timing"]["phase"] == "timing"
              for k in ("gsw", "web-rust"))
          and mr["g7live-native-timing"]["groups"] == ["g7-r"] and want <= set(every[0]["targets"]))
    wr = P("experiments/render-stream/scripts/lib/gate7-web-legs.ts")
    check("a web-export file reaches g7-r and g7-k on web/rust only",
          {"g7live:g7-r@web/rust", "g7live:g7-k@web/rust"} <= set(wr["targets"])
          and not any(t in wr["targets"] for t in ("g7live:g7-r@gsw", "g7live:g7-k@gsw", "g7live:g7-r@native")))
    kk = P("experiments/render-stream/scripts/lib/gate7k-checks.ts")
    kf = plan(m, ["experiments/render-stream/scripts/lib/gate7k-checks.ts"], repo, False, "full")
    check("smoke defers g7-k (listed in smoke_deferred), the full tier plans it whole",
          "g7live:g7-k@gsw" in kk["smoke_deferred"] and not any("g7-k" in r.get("groups", []) for r in kk["runs"])
          and any("g7-k" in r.get("groups", []) for r in kf["runs"]))
    # GRT4a item 4: timing runs (native gate 6, the timing live groups, g7x) go last, in their own phase.
    ph = {"setup": 0, "native": 1, "g7": 2, "timing": 3}
    def phases_ok(p_):
        seq = [ph[r["phase"]] for r in p_["runs"]]
        return seq == sorted(seq)
    tim = {r["id"] for r in every[0]["runs"] if r["phase"] == "timing"}
    check("milestone: timing runs are the last phase (native gate 6, -timing live runs, g7x)",
          phases_ok(every[0]) and {"native-rust-gate6", "g7live-gsw-timing", "g7live-native-timing", "g7x"} <= tim
          and not any(r["id"] in ("native-rust-gate1", "g7-gsw", "g7live-gsw") for r in every[0]["runs"]
                      if r["phase"] == "timing"))
    check("no run mixes correctness and timing live groups",
          all(not (set(r["groups"]) & {"g7-1", "g7-2", "g7-5", "g7-55"} and set(r["groups"]) & {"g7-6", "g7-lc", "g7-r", "g7-k"})
              for p_ in every for r in p_["runs"] if r["kind"] == "g7live"))
    sm6 = every[2]
    check("smoke: a gate 6 checker's g7-6 smoke run is a timing-phase run, after the file groups",
          phases_ok(sm6) and any(r["id"] == "g7live-gsw-g7-6" and r["phase"] == "timing" for r in sm6["runs"]))
    # GRT4a item 8: --milestone --base is the delta sweep over the diff's targets.
    delta = plan(m, ["experiments/render-stream/scripts/lib/gate3-checks.ts"], repo, True, "smoke", "abc123")
    check("--milestone --base: the delta sweep plans the diff's targets, full tier, every sabotage leg",
          delta["milestone"] == "delta" and delta["tier"] == "full" and delta["sabotage"]["run"]
          and set(delta["targets"]) == set(e["targets"]) and not any(r.get("rs_smoke_legs") for r in delta["runs"]))
    esc = plan(m, ["experiments/render-stream/capture/src/hooks.cpp"], repo, True, "smoke", "abc123")
    check("--milestone --base escalates to every target when capture changed",
          set(esc["targets"]) == uni and esc["milestone"] == "delta")
    check("--milestone alone stays the complete sweep", every[0]["milestone"] == "complete")
    check("--base: the diff is base...HEAD plus uncommitted and untracked files", base_self_test())
    sd = sabotage_diff_self_test(m)
    check("diff-scoped sabotage: a CMakeLists edit whose changed lines name no sabotage leaves them off",
          not sd["plain"]["run"])
    check("diff-scoped sabotage: no diff base keeps the whole-file rule, and the why says so",
          sd["nobase"]["run"] and "no diff base" in sd["nobase"]["why"][0])
    check("diff-scoped sabotage: an added line naming a sabotage turns the legs on",
          sd["named"]["run"] and "diff adds or removes" in sd["named"]["why"][0])
    check("diff-scoped sabotage: an uncommitted edit counts by its changed lines too (the committed line stays in the base diff)",
          sd["dirty"]["run"] and len(sd["dirty"]["why"]) == 1 and "hooks.cpp" in sd["dirty"]["why"][0])
    check("diff-scoped sabotage: an untracked new file naming one counts whole",
          sd["untracked"]["run"] and "untracked" in sd["untracked"]["why"][0])
    check("diff-scoped sabotage: an unusable base falls back to the whole file, and the why says so",
          sd["badbase"]["run"] and "git diff failed" in sd["badbase"]["why"][0])
    for case in ("golden_untracked_null", "golden_null", "golden_null_nobase", "golden_null_space"):
        check(f"golden session: {case} leaves sabotage legs off", not sd[case]["run"])
    for case in ("golden_kind", "golden_removed_kind", "golden_null_and_kind", "golden_null_string", "golden_null_and_tamper"):
        check(f"golden session: {case} keeps sabotage legs on", sd[case]["run"])
    dd = P("experiments/render-stream/protocol/gate7-design.md")
    check("a doc naming sabotage does not run the sabotage legs", not dd["sabotage"]["run"])
    print(f"smoke-plan self-test: {'all pass' if not fails else f'{fails} FAIL'}")
    return fails == 0


def main():
    args = sys.argv[1:]
    mp, repo, milestone, paths_from, st, tier = None, ".", False, None, False, "smoke"
    base, print_paths, diff_base, only = None, False, None, ""
    paths = []
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--map":
            mp = args[i + 1]; i += 2
        elif a == "--repo":
            repo = args[i + 1]; i += 2
        elif a == "--milestone":
            milestone = True; i += 1
        elif a == "--paths-from":
            paths_from = args[i + 1]; i += 2
        elif a == "--tier":
            tier = args[i + 1]; i += 2
        elif a == "--self-test":
            st = True; i += 1
        elif a == "--base":
            base = args[i + 1]; i += 2
        elif a == "--diff-base":
            diff_base = args[i + 1]; i += 2
        elif a == "--only":
            only = args[i + 1]; i += 2
        elif a == "--print-paths":
            print_paths = True; i += 1
        else:
            paths.append(a); i += 1
    if print_paths:  # the diff validate-increment.sh plans against (default base: main)
        print("\n".join(changed_paths(repo, base or "main")))
        return
    if st and mp is None:
        mp = os.path.join(os.path.dirname(__file__), "..", "smoke-map.json")
    m = json.load(open(mp))
    if st:
        sys.exit(0 if self_test(m) else 1)
    if paths_from:
        paths += [l.strip() for l in open(paths_from) if l.strip()]
    elif not paths and base is not None:
        paths = changed_paths(repo, base)
        diff_base = diff_base or base
    # --base only changes the meaning of --milestone (a delta sweep); without --milestone it only
    # chose the paths above.
    print(json.dumps(plan(m, sorted(set(paths)), repo, milestone, tier,
                          base if milestone else None, diff_base, only), indent=2))


if __name__ == "__main__":
    main()

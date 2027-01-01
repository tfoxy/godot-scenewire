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
    if "capture-build" in targets or "rigid3d-live" in targets:  # the live test loads the built capture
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
    if "receiver-wt" in targets:  # after the setup phase: it runs build-capture.sh again, ahead of the gates
        out.append({"id": "receiver-wt", "kind": "receiver-wt", "phase": "native"})
    for rigid in ("rigid3d-replay", "rigid3d-live"):
        if rigid in targets:
            out.append({"id": rigid, "kind": rigid, "phase": "native"})
    if "input-godot" in targets:
        out.append({"id": "input-godot", "kind": "input-godot"})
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
        if tier == "smoke" and len(groups) >= collapse:
            # a change reaching most groups is shared code: the first group stands for the rest
            deferred += [f"g7:{g}@{r}" for g in groups[1:]]
            groups = groups[:1]
            collapsed = True
        run = {"id": f"g7-{r.replace('/', '-')}", "kind": "g7", "receiver": r, "groups": groups, "phase": "g7"}
        out.append(run)
    for r in u["g7live_receivers"]:
        groups = [g for g in u["g7live"] if f"g7live:{g}@{r}" in targets]
        if groups:
            out.append({"id": f"g7live-{r}-timing", "kind": "g7live",
                        "receiver": r, "groups": groups, "phase": "timing"})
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
    cm = "render-stream/capture/CMakeLists.txt"
    src = "render-stream/capture/src/hooks.cpp"
    new = "render-stream/capture/src/new_thing.cpp"
    golden = "render-stream/protocol/golden-24/session.json"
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
        "packages/canvas-rs/rust-prototype/src/canvas_items/gl.rs",
        "packages/canvas-rs/rust-draw-list/src/lib.rs",
        "packages/canvas-rs/rust-prototype/scripts/build-canvas-items-test.sh",
        "packages/render-stream-client/src/godot/shaders/item-shader.ts",
        "render-stream/web/canvas-pixel/src/canvas-items-program-entry.ts",
        "render-stream/web/canvas-pixel/src/canvas-items-program-cases.ts",
        "render-stream/web/canvas-pixel/src/canvas-items-cases.ts",
        "packages/browser-harness/src/sharp.ts",
        "packages/browser-harness/package.json",
        "render-stream/web/canvas-pixel/test/canvasItemsProgramPixel.test.ts",
        "vitest.config.ts",
        "render-stream/scripts/run-canvas-pixel.sh",
    ]
    for path in pixel_paths:
        for tier in ("smoke", "full"):
            pixel = plan(m, [path], repo, tier=tier)
            check(f"{path} gates canvas pixels in {tier}", not pixel["unmatched"]
                  and {"id": "canvas-pixel", "kind": "canvas-pixel", "phase": "setup"} in pixel["runs"])
    for name in ("LICENSE-OpenSans", "OpenSans_SemiBold.woff2"):
        for tier in ("smoke", "full"):
            fonts = plan(m, ["render-stream/fixtures/fonts/" + name], repo, tier=tier)
            check(f"copied {name} reaches only the gate 4 consumers in {tier}",
                  not fonts["unmatched"] and set(fonts["targets"]) == {
                      "pure", "native:gate4@rust", "g7:g7-4@native"})
    for name in ("check-scenewire-boundary.ts", "check-scenewire-boundary.test.ts"):
        boundary = P("scripts/" + name)
        check(f"{name} reaches its workspace checks only",
              not boundary["unmatched"] and set(boundary["targets"]) == {"pure", "pnpm-test"})
    check("canvas-pixel is explicitly refused on software-only hosted runners",
          "llvmpipe" in m["remote"]["refuse"]["ids"].get("canvas-pixel", ""))
    a = P("render-stream/results/grt.md")
    check("a doc reaches nothing but the pure self-tests", a["targets"] == ["pure"])
    check("opt-in target stays out of wildcard and complete milestone",
          "libcxx-control" not in expand("*", uni) and "libcxx-control" not in P(ms=True)["targets"])
    explicit = plan(m, [], repo, only="libcxx-control")
    check("explicit --only reaches the opt-in target without a matching diff",
          set(explicit["targets"]) == {"pure", "libcxx-control"})
    control = P("render-stream/scripts/libcxx-control.sh")
    check("libcxx driver reaches its opt-in native run",
          set(control["targets"]) == {"pure", "libcxx-control"}
          and {"id": "libcxx-control", "kind": "libcxx", "phase": "native"} in control["runs"])
    pin = P("render-stream/scripts/lib/llvm-mingw.sh")
    check("the Windows pin reaches only pure and windows", set(pin["targets"]) == {"pure", "windows"})
    net_targets = {"pure", "capture-build", "cargo:render-stream/rs-net", "windows", "macos", "rtc",
                   "receiver-wt", "cargo:render-stream/rs-core-capi"}
    for path in ["rs-net/src/lib.rs", "rs-net/tests/wt.rs", "rs-net/Cargo.toml",
                 "rs-net/Cargo.lock", "rs-net/.cargo/config.toml", "scripts/build-rs-net.sh"]:
        net = P("render-stream/" + path)
        check(f"{path} reaches the net checks and the WebTransport receiver run only",
              not net["unmatched"] and set(net["targets"]) == net_targets
              and {"id": "windows", "kind": "windows", "phase": "setup"} in net["runs"]
              and {"id": "macos", "kind": "macos", "phase": "setup"} in net["runs"])
    # the adapter's receiver legs: what a change to the Rust it links can reach
    receivers = expand("native:*@rust", uni) | expand("g7:*@*", uni) | expand("g7live:*@native", uni)
    receivers |= expand("g7x:*", uni) | {"receiver-wt", "rigid3d-replay", "rigid3d-live",
                                         "cargo:render-stream/rs-wt-client", "cargo:render-stream/rs-core-capi"}
    vendored = P("render-stream/rs-net/vendor/wtransport/src/lib.rs")
    check("vendored wtransport reaches the net, client and receiver checks",
          not vendored["unmatched"] and set(vendored["targets"]) == net_targets | receivers)
    client = P("render-stream/rs-wt-client/src/lib.rs")
    check("rs-wt-client reaches its crate, its dependants and the receiver checks",
          not client["unmatched"]
          and set(client["targets"]) == receivers | {"pure", "cargo:render-stream/rs-net", "windows", "macos"}
          and {"id": "windows", "kind": "windows", "phase": "setup"} in client["runs"]
          and {"id": "cargo-rs-wt-client", "kind": "cargo",
               "crate": "render-stream/rs-wt-client", "phase": "setup"} in client["runs"])
    ids = [r["id"] for r in client["runs"]]
    check("the WebTransport receiver run follows the setup phase and precedes the native gates",
          {"id": "receiver-wt", "kind": "receiver-wt", "phase": "native"} in client["runs"]
          and ids.index("cargo-rs-wt-client") < ids.index("receiver-wt")
          < ids.index("native-rust-gate-minus1"))
    for path in ("scripts/test/receiver-audio.ts", "scripts/test/receiver-wt.ts", "scripts/test/run-receiver-wt.sh"):
        runner = P("render-stream/" + path)
        check(f"{path} reaches the WebTransport receiver run and pure checks only",
              set(runner["targets"]) == {"pure", "receiver-wt"})
    for path in ("rs-core-capi/src/wt.rs", "receiver/rs_live_client.gd", "capture/test/rs_live_host.cpp",
                 "capture/src/rs_audio_hub.cpp"):
        check(f"{path} reaches the WebTransport receiver run",
              "receiver-wt" in P("render-stream/" + path)["targets"])
    for path in ("receiver/receiver.gd", "receiver/tests/rigid3d/replay-materials-peer.py",
                 "rs-core/src/rigid3d.rs", "rs-core/test/rigid3d/replay.rs24", "rs-core-capi/src/lib.rs",
                 "capture/src/rs_rigid3d.h", "fixtures/rigid3d/rigid3d.gd", "fixtures/rigid3d-adapter/adapter.gd",
                 "scripts/lib/rigid3d-stall-probe.py", "scripts/lib/gamescope.sh"):
        replayed = P("render-stream/" + path)
        check(f"{path} reaches the rigid 3D replays",
              {"id": "rigid3d-replay", "kind": "rigid3d-replay", "phase": "native"} in replayed["runs"])
        check(f"{path} also reaches the live rigid 3D test", "rigid3d-live" in replayed["targets"])
    for path in ("render-stream/rs-audio/src/lib.rs", "packages/canvas-rs/rust-draw-list/src/lib.rs"):
        check(f"{path}, linked into the receiver's adapter, reaches both rigid 3D runs",
              {"rigid3d-replay", "rigid3d-live"} <= set(P(path)["targets"]))
    for path in ("render-stream/capture/src/rs_tracks_gd.cpp", "render-stream/fixtures/rigid3d-materials/materials.gd",
                 "packages/input/godot/addons/gsw_input/gsw_input_injector.gd",
                 "render-stream/scripts/lib/raw-track-client.ts", "render-stream/scripts/lib/gate-minus1-checks.ts",
                 "render-stream/scripts/rigid3d-live.ts", "render-stream/scripts/run-rigid3d-live.sh",
                 "render-stream/web/gsw-rs/src/world3d.rs", "packages/render-stream-client/src/world3d.ts",
                 "packages/canvas-rs/rust-prototype/src/canvas_items/world3d_gl.rs"):
        live = P(path)
        check(f"{path} reaches the live rigid 3D test",
              not live["unmatched"] and {"id": "rigid3d-live", "kind": "rigid3d-live", "phase": "native"} in live["runs"])
        check(f"{path} builds the capture before the live rigid 3D test",
              {"id": "capture-build", "kind": "capture-build", "phase": "setup"} in live["runs"])
    for path in ("packages/render-stream-client/src/client.ts", "packages/input/src/pointer-capture.ts"):
        check(f"{path}, shared with 2D clients, does not start the live rigid 3D test",
              "rigid3d-live" not in P(path)["targets"])
    check("the rigid 3D vectors reach the capture's headless Godot test",
          "capture-build" in P("render-stream/rs-core/test/rigid3d/hello.txt")["targets"])
    for path in ("packages/input/godot/addons/gsw_input/gsw_input_injector.gd",
                 "packages/input/godot/tests/pointer_selftest.gd", "scripts/test-godot.sh"):
        check(f"{path} reaches the input addon's Godot self-tests",
              {"id": "input-godot", "kind": "input-godot", "phase": "setup"} in P(path)["runs"])
    for path in ("rs-net/src/rtc/mod.rs", "rs-net/src/bin/rs-net-rtc-probe.rs",
                 "rs-net/vendor/str0m-rust-crypto/src/lib.rs", "rtc/page/index.html",
                 "rtc/run-browsers.ts", "scripts/rtc-g0.sh", "scripts/rtc-sizes.py", "scripts/lib/rtc-run.py",
                 "scripts/lib/remote-merge-rtc.py", "scripts/test/self-test-rtc.py"):
        rtc = P("render-stream/" + path)
        check(f"{path} reaches rtc without rendered capture/platform gates",
              not rtc["unmatched"] and "rtc" in rtc["targets"]
              and set(rtc["targets"]) <= {"pure", "rtc", "cargo:render-stream/rs-net"}
              and {"id": "rtc", "kind": "rtc", "phase": "setup"} in rtc["runs"])
    for name in ("lib/m1-driver.py", "lib/m1-bundle.py", "m-runtime-test.py", "lib/mfile-driver.py",
                 "lib/mfile-bundle.py", "lib/m-equiv.py", "mfile-linux-ref.sh", "m-file-test.py", "lib/mlive-driver.py", "lib/mlive-bundle.py",
                 "fetch-cft-macos.py", "test/self-test-mlive-driver.ts"):
        runtime = P("render-stream/scripts/" + name)
        check(f"{name} reaches the macOS runtime and pure checks only",
              not runtime["unmatched"] and set(runtime["targets"]) == {"pure", "macos"})
    launcher = P("render-stream/scripts/lib/w1-driver.py")
    check("the shared stock-template launcher reaches Windows and macOS",
          not launcher["unmatched"] and set(launcher["targets"]) == {"pure", "windows", "macos"})
    for name in ("wfile-driver.py", "wfile-legs.json", "w-equiv.py"):
        shared = P("render-stream/scripts/lib/" + name)
        check(f"shared {name} reaches Windows and macOS",
              not shared["unmatched"] and set(shared["targets"]) == {"pure", "windows", "macos"})
    spike = P("render-stream/fixtures/spike/main.gd")
    check("the shared gate -1 fixture also reaches macOS", "macos" in spike["targets"])
    platform = P("render-stream/capture/src/rs_platform.h")
    check("shared capture source reaches windows in setup", "windows" in platform["targets"]
          and {"id": "windows", "kind": "windows", "phase": "setup"} in platform["runs"])
    check("shared capture source reaches macos in setup", "macos" in platform["targets"]
          and {"id": "macos", "kind": "macos", "phase": "setup"} in platform["runs"])
    b = P("render-stream/some/new/thing.xyz")
    check("an unknown path reaches every target", set(b["targets"]) == uni and b["unmatched"])
    c = P("render-stream/scripts/lib/quiet.sh")
    check("the lock reaches its own tests only", set(c["targets"]) == {"pure", "lock-tests"})
    d = P("render-stream/rs-core/src/decode.rs")
    nat = {t for t in d["targets"] if t.startswith("native:")}
    check("rs-core reaches native gates on the rust core only",
          nat and all(t.endswith("@rust") for t in nat) and "native:gate0@rust" in nat)
    check("rs-core reaches the shared Gate 7 checks and the native Rust core",
          "g7:g7-3@native" in d["targets"] and "native:gate3@rust" in d["targets"])
    check("rs-core and the goldens reach bench-instr, a setup-phase run that is not timing (R4)",
          "bench-instr" in d["targets"] and "bench-instr" in P("render-stream/protocol/golden-24/draw-patch.rs24")["targets"]
          and "bench-instr" not in P("render-stream/scripts/lib/quiet.sh")["targets"]
          and "bench-instr" not in timing_targets(m, uni)
          and {"id": "bench-instr", "kind": "bench-instr", "phase": "setup"} in d["runs"])
    check("no target names the GDScript core (G7gd removed it)",
          not any("gdscript" in t for t in uni))
    e = P("render-stream/scripts/lib/gate3-checks.ts")
    check("a gate 3 checker reaches gate 3 only (every g7-3 receiver)",
          {t for t in e["targets"] if t.startswith("native:")} == {"native:gate3@rust"}
          and "g7:g7-3@native" in e["targets"] and "g7:g7-2@native" not in e["targets"])
    check("a checker in the diff runs the sabotage legs", e["sabotage"]["run"])
    check("rs-core without sabotage content skips the sabotage legs", not d["sabotage"]["run"])
    f = P("render-stream/capture/src/hooks.cpp")
    check("the capture library reaches everything", set(f["targets"]) == uni)
    for path in ("render-stream/fixtures/texture-dimensionality/probe.gd",
                 "render-stream/scripts/probe-texture-dimensionality.sh",
                 "render-stream/scripts/lib/check-texture-dimensionality.py",
                 "render-stream/scripts/probe-texture-adoption.sh",
                 "render-stream/scripts/lib/check-texture-adoption.py"):
        dimensionality = P(path)
        check(path + " reaches adoption validation without a map gap",
              not dimensionality["unmatched"] and set(dimensionality["targets"])
              == {"capture-build", "pure", "native:gate8@rust"})
    seam = P("render-stream/capture/src/rs_adopt.cpp", "render-stream/capture/src/rs_texture_decode.h")
    texture_targets = {"capture-build", "pure", "macos", "native:gate0@rust", "native:gate8@rust", "rigid3d-live"}
    check("the gate 8 seams reach the texture checks and live rigid 3D (G8w, G8a)",
          set(seam["targets"]) == texture_targets)
    delivery = P("render-stream/capture/src/rs_texture_delivery.cpp")
    check("the delivery seam reaches the texture checks and live rigid 3D (G8k9)",
          set(delivery["targets"]) == texture_targets)
    for name in ("rs24_codec_test.cpp", "rs24_equivalence_test.cpp", "rs2_golden_states.h"):
        check(f"{name} reaches the Linux and macOS capture tests and pure tests",
              set(P("render-stream/capture/test/" + name)["targets"]) == {"capture-build", "pure", "macos"})
    cache = P("render-stream/capture/src/rs_texture_cache.cpp",
              "render-stream/scripts/prepare-textures.sh", "render-stream/scripts/prepare_textures.gd")
    check("the cache and prepare step reach the texture checks and live rigid 3D (G8kc)",
          set(cache["targets"]) == texture_targets)
    for name in ("test_paths.h", "rs_texture_cache_test.cpp", "rs_publish_test.cpp", "rs_net_module_test.cpp"):
        check(f"the file-test helper or consumer {name} reaches the Linux, Windows and macOS tests only",
              set(P("render-stream/capture/test/" + name)["targets"]) == {"capture-build", "pure", "windows", "macos"})
    check("a cache source and its unit test keep both production and Windows coverage",
          set(P("render-stream/capture/src/rs_texture_cache.cpp",
                "render-stream/capture/test/rs_texture_cache_test.cpp")["targets"])
          == texture_targets | {"windows"})
    check("the cache's call sites (hooks.cpp, entry.cpp) next to it still reach everything",
          set(P("render-stream/capture/src/rs_texture_cache.cpp", "render-stream/capture/src/entry.cpp")["targets"]) == uni)
    check("the mirror texture source next to the delivery seam still reaches everything",
          set(P("render-stream/capture/src/rs_texture_delivery.h",
                "render-stream/capture/src/rs_mirror_textures.cpp")["targets"]) == uni)
    check("a shared capture file next to a seam still reaches everything",
          set(P("render-stream/capture/src/rs_adopt.cpp", "render-stream/capture/src/entry.cpp")["targets"]) == uni)
    g = P("render-stream/scripts/lib/gate5-checks.ts")
    check("gate5-* does not reach gate 5.5", "native:gate55@rust" not in g["targets"])
    h = P("render-stream/scripts/lib/gate55d-checks.ts")
    check("gate55* does not reach gate 5", "native:gate5@rust" not in h["targets"] and "native:gate55@rust" in h["targets"])
    i = P("render-stream/receiver/README.md")
    check("a .md under the receiver is still a doc (exclusive rule)", i["targets"] == ["pure"])
    j = P("packages/render-stream-client/src/loop.ts")
    check("client changes reach the browser client checks and WASM core",
          {"native:gate8@rust", "cargo:render-stream/web/gsw-rs", "g7:g7-0@native"} <= set(j["targets"]))
    for name in ("loop", "client", "fetcher"):
        lifecycle = plan(m, [f"packages/render-stream-client/src/{name}.ts"], repo, False, "full")
        check(f"client {name} changes reach Gate 8's default groups, including lifecycle and soak",
              any(r["id"] == "native-rust-gate8" and not r.get("legs") for r in lifecycle["runs"]))
    lifecycle_driver = P("render-stream/scripts/lib/client-lifecycle.ts")
    check("the client lifecycle driver reaches the pure checks and Gate 8",
          not lifecycle_driver["unmatched"] and set(lifecycle_driver["targets"]) == {"pure", "native:gate8@rust"})
    size_control = P("render-stream/scripts/gate8-size-override-control.ts")
    check("the Gate 8 size override control reaches its gate and the native replay",
          not size_control["unmatched"] and set(size_control["targets"]) == {"pure", "native:gate8@rust", "g7:g7-8@native"})
    canvas = P("packages/canvas-rs/rust-prototype/src/lib.rs")
    check("rust-prototype changes select cargo-gsw-rs and its crate run",
          "cargo:render-stream/web/gsw-rs" in canvas["targets"] and
          {"id": "cargo-gsw-rs", "kind": "cargo", "crate": "render-stream/web/gsw-rs",
           "phase": "setup"} in canvas["runs"])
    k = P("render-stream/results/grt.md", ms=True)
    check("--milestone runs everything with sabotage", set(k["targets"]) == uni and k["sabotage"]["run"])
    kinds = [r["kind"] for r in f["runs"]]
    check("runs: native before g7 (sources first)", kinds.index("native") < kinds.index("g7"))
    check("every universe target is reachable by '*'", expand("*", uni) == uni)
    core_path = "render-stream/rs-core/src/decode.rs"
    core_smoke = P(core_path)
    core_full = plan(m, [core_path], repo, False, "full")
    check("smoke runs a representative Gate 7 core source group",
          any(r["id"] == "g7-native" and r["groups"] == ["g7-0"] for r in core_smoke["runs"])
          and "g7:g7-5@native" in core_smoke["smoke_deferred"])
    check("full runs all reached Gate 7 core source groups",
          any(r["id"] == "g7-native" and r["groups"] == m["universe"]["g7"] for r in core_full["runs"])
          and not core_full["smoke_deferred"])
    every = [P("render-stream/capture/src/hooks.cpp", ms=True), core_full]
    mr = {r["id"]: r for r in every[0]["runs"]}
    check("milestone runs the native rate and pacing groups in the timing phase",
          mr["g7live-native-timing"]["groups"] == ["g7-r", "g7-p"]
          and mr["g7live-native-timing"]["phase"] == "timing")
    check("every Gate 7 receiver target is native",
          all(t.endswith("@native") for t in uni if t.startswith(("g7:", "g7live:"))))
    phases = {"setup": 0, "native": 1, "g7": 2, "timing": 3}
    seq = [phases[r["phase"]] for r in every[0]["runs"]]
    check("milestone runs timing after correctness", seq == sorted(seq)
          and all(mr[id]["phase"] == "timing" for id in ("native-rust-gate6", "g7live-native-timing", "g7x")))
    # GRT4a item 8: --milestone --base is the delta sweep over the diff's targets.
    delta = plan(m, ["render-stream/scripts/lib/gate3-checks.ts"], repo, True, "smoke", "abc123")
    check("--milestone --base: the delta sweep plans the diff's targets, full tier, every sabotage leg",
          delta["milestone"] == "delta" and delta["tier"] == "full" and delta["sabotage"]["run"]
          and set(delta["targets"]) == set(e["targets"]) and not any(r.get("rs_smoke_legs") for r in delta["runs"]))
    esc = plan(m, ["render-stream/capture/src/hooks.cpp"], repo, True, "smoke", "abc123")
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
    dd = P("render-stream/protocol/gate7-design.md")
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

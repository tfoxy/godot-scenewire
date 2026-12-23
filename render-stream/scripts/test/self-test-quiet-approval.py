#!/usr/bin/env python3
"""Self-test of quiet.sh with rig: no idle gap between two exclusive legs, and no exclusive hold
of the machine's lock without an approved quiet run (`rig quiet`).

  python3 render-stream/scripts/test/self-test-quiet-approval.py [--out DIR] [gap|approval|review]...

Every case has its own private rig state and private default lock (XDG_RUNTIME_DIR), so nothing here
takes or waits for a machine-wide resource. The cases run at the same time.
"""
import fcntl
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent.parent
Q = SCRIPTS / "lib/quiet.sh"
ADAPTER = SCRIPTS / "lib/rig-quiet-adapter.sh"
REPO = SCRIPTS.parent.parent
DROP = ("GSW_QUIET_DIR", "GSW_QUIET_LOCK", "RS_QUIET_LOCK_DIR", "GSW_QUIET_WAIT_BUDGET_S", "GSW_QUIET_WAIT_LEDGER",
        "GSW_QUIET_VIA_RIG", "GSW_QUIET_SCHED", "RIG_HOLD_ID", "RIG_HOLD_PID", "RIG_OWNER", "RIG_EXEC_HELD", "RIG_CHAIN",
        "RIG_QUIET_RUN", "GSW_QUIET_RIG_BRIDGE", "QUIET_LOG")
results = []


class Case:
    def __init__(self, out, name, required=True, **extra):
        self.dir = out / name
        for sub in ("runtime", "state", "config", "xdg", "bin"):
            (self.dir / sub).mkdir(parents=True, mode=0o700)
        (self.dir / "config/adapters.toml").write_text(f'[adapters.gsw-quiet]\nkind="command"\ncommand="{ADAPTER}"\n')
        (self.dir / "config/pools.toml").write_text("[pools.cpu]\ncapacity=2\n[pools.mem]\ncapacity=8192\n")
        if required:
            (self.dir / "config/quiet.toml").write_text('[quiet]\napproval="required"\n')
        # Tiny probes: keep rig's admission path without a systemd scope.
        shim = self.dir / "bin/systemd-run"
        shim.write_text('#!/usr/bin/env bash\nwhile [ "$1" != -- ]; do shift; done\nshift\nexec "$@"\n')
        shim.chmod(0o755)
        self.env = {k: v for k, v in os.environ.items() if k not in DROP}
        self.env.update(XDG_RUNTIME_DIR=str(self.dir / "runtime"), XDG_STATE_HOME=str(self.dir / "xdg"),
                        RIG_STATE_DIR=str(self.dir / "state"), RIG_CONFIG_DIR=str(self.dir / "config"),
                        RIG_LEDGER=str(self.dir / "ledger.jsonl"), RIG_SYSTEMD_RUN=str(shim), **extra)
        self.lock = self.dir / "runtime/godot-scene-web/quiet.lock"
        self.procs = []

    def start(self, *cmd, **env):
        p = subprocess.Popen([str(c) for c in cmd], env={**self.env, **env}, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             text=True, start_new_session=True, cwd=REPO)
        self.procs.append(p)
        return p

    def run(self, *cmd, timeout=20, **env):
        p = self.start(*cmd, **env)
        try:
            p.out, p.err = p.communicate(timeout=timeout)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, 9)
            p.out, p.err = p.communicate()
            p.err += "\n(timed out)"
        return p

    def status(self):
        return json.loads(self.run("rig", "status", "--json").out)

    def approve(self, holds="1", minutes="1"):
        asked = self.run("rig", "quiet", "request", "--label", "t", "--measures", "m", "--why-not-shared", "w", "--minutes", minutes,
                         "--holds", holds, "--alternatives", "a", "--json")
        ident = json.loads(asked.out)["id"]
        assert self.run("rig", "quiet", "approve", ident, "--answer", "yes").returncode == 0
        return ident

    def close(self):
        for p in self.procs:
            if p.poll() is None:
                os.killpg(p.pid, 9)
                p.wait()


def until(cond, what, timeout=10):
    end = time.monotonic() + timeout
    while not cond():
        assert time.monotonic() < end, f"timed out waiting for {what}"
        time.sleep(0.05)


def check(name, ok, detail=""):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + ("" if ok else f": {detail}"), flush=True)


# Two exclusive legs of one run, 2 s each; the share window after the first is twice its length.
RUN = """source "$Q"
quiet_acquire exclusive leg-1; touch "$D/leg-1"
while [ ! -f "$D/go" ]; do sleep .05; done
sleep 2; quiet_release; echo "$EPOCHREALTIME" | tr , . >"$D/released"
quiet_acquire exclusive leg-2; echo "$EPOCHREALTIME" | tr , . >"$D/second"
quiet_release"""
WINDOW = dict(GSW_QUIET_SHARE_PCT="200", GSW_QUIET_SHARE_MAX_S="30", GSW_QUIET_SHARE_LINGER_S="1")


def read(path):
    return float(path.read_text())


def gap_rig_queue(out):
    """The waiting shared job is in rig's queue, which lets it pass no earlier exclusive leg."""
    c = Case(out, "gap-rig", required=False, **WINDOW)
    try:
        run = c.start("bash", "-c", RUN, Q=str(Q), D=str(c.dir), RIG_CHAIN="run")
        until((c.dir / "leg-1").exists, "the first leg")
        job = c.start("bash", Q, "shared", "--label", "job", "--", "touch", c.dir / "job-ran")
        until(lambda: any(r["owner"] == "gsw:job" for r in c.status()["requests"]), "the shared job to queue")
        (c.dir / "go").touch()
        out_, err = run.communicate(timeout=30)
        gap = read(c.dir / "second") - read(c.dir / "released")
        check(f"gap: the next leg starts at once when only rig's queue has shared work ({gap:.2f} s, window 4 s)",
              run.returncode == 0 and gap < 2, f"gap {gap:.2f} s; {err}")
        job.communicate(timeout=20)
        check("gap: the shared job runs after the run", job.returncode == 0 and (c.dir / "job-ran").exists())
    finally:
        c.close()


def gap_direct_shared(out):
    """A shared leg that waits on the lock itself (it holds rig's pool already) can use the window: it gets it."""
    c = Case(out, "gap-direct", required=False, **WINDOW)
    try:
        run = c.start("bash", "-c", RUN, Q=str(Q), D=str(c.dir), RIG_CHAIN="run")
        until((c.dir / "leg-1").exists, "the first leg")
        job = c.start("bash", "-c", 'source "$Q"; quiet_acquire shared job; echo "$EPOCHREALTIME" | tr , . >"$D/shared"; sleep .5; quiet_release',
                      Q=str(Q), D=str(c.dir))
        until(lambda: any(Path(f"{c.lock}.swaiters").glob("*")), "the shared leg to wait")
        (c.dir / "go").touch()
        _, err = run.communicate(timeout=30)
        job.communicate(timeout=20)
        released, shared, second = (read(c.dir / n) for n in ("released", "shared", "second"))
        check(f"gap: a shared leg waiting on the lock goes first ({shared - released:.2f} s), then the run ({second - released:.2f} s)",
              run.returncode == 0 and shared < second and abs(shared - released) < 2 and second - released < 3.8,
              f"released {released} shared {shared} second {second}; {err}")
    finally:
        c.close()


def held(c):
    return [p for p in Path(f"{c.lock}.holders").glob("*")] if Path(f"{c.lock}.holders").exists() else []


TS = """import {{ quietAcquire }} from "{twin}";
const hold = await quietAcquire("exclusive", "ts");
console.log("RAN " + hold.state);
await hold.release();"""


def approval_refused(out):
    c = Case(out, "refused")
    twin = c.dir / "twin.mts"
    twin.write_text(TS.format(twin=SCRIPTS / "lib/quiet-lock.ts"))
    ran = c.dir / "ran"
    entries = {
        "quiet.sh exclusive": (["bash", Q, "exclusive", "--", "touch", ran], {}),
        "quiet_run exclusive": (["bash", "-c", 'source "$Q"; quiet_run exclusive x -- touch "$R"'], {}),
        "quiet_acquire exclusive": (["bash", "-c", 'source "$Q"; quiet_acquire exclusive x; touch "$R"'], {}),
        "a shared hold's upgrade": (["bash", "-c", 'source "$Q"; quiet_acquire shared x; quiet_acquire exclusive x; touch "$R"'], {}),
        "quiet.sh around rig": (["bash", Q, "exclusive", "--", "touch", ran], dict(GSW_QUIET_VIA_RIG="0")),
        "the shared lock named as a private one": (["bash", Q, "exclusive", "--", "touch", ran], dict(RS_QUIET_LOCK_DIR=str(c.lock.parent))),
        "the TypeScript twin": (["node_modules/.bin/tsx", twin], {}),
        "the rig adapter called by hand": (["bash", "-c", f'"{ADAPTER}" try exclusive --owner $$ --label x && touch "$R"'], {}),
        "the holder called by hand": (["bash", "-c", 'bash "$Q" hold exclusive --try --owner $$ --label x && touch "$R"'], {}),
        "an exclusive leg inside a shared one": (["bash", Q, "shared", "--", "bash", Q, "exclusive", "--", "touch", ran], {}),
    }
    try:
        # Something shared is running: without the check each of these would wait for it.
        busy = c.start("bash", Q, "shared", "--label", "busy", "--", "sleep", "60")
        until(lambda: held(c), "the shared holder")

        def one(name, cmd, env):
            try:
                refused(name, cmd, env)
            except Exception as e:
                check(f"refused at once without approval: {name}", False, repr(e))

        def refused(name, cmd, env):
            t = time.monotonic()
            p = c.run(*cmd, Q=str(Q), R=str(ran), **env)
            took = time.monotonic() - t
            check(f"refused at once without approval: {name}", p.returncode == 77 and took < 10 and "RAN" not in p.out
                  and "quiet time refused" in p.err, f"rc {p.returncode} after {took:.1f} s: {p.out} {p.err}")
        threads = [threading.Thread(target=one, args=(n, cmd, env)) for n, (cmd, env) in entries.items()]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        check("refused requests ran nothing, hold nothing and wait for nothing", not ran.exists() and len(held(c)) == 1
              and not any(Path(f"{c.lock}.waiters").glob("*")) and not c.status()["requests"])
        shared = c.run("bash", Q, "shared", "--label", "job", "--", "true")
        check("shared work runs without approval", shared.returncode == 0, shared.err)
        private = c.run("bash", Q, "exclusive", "--", "true", RS_QUIET_LOCK_DIR=str(c.dir / "private"))
        check("a private lock needs no approval", private.returncode == 0, private.err)
        busy.terminate()
    finally:
        c.close()


def approval_works(out):
    c = Case(out, "approved")
    twin = c.dir / "twin.mts"
    twin.write_text(TS.format(twin=SCRIPTS / "lib/quiet-lock.ts") + "")
    try:
        ident = c.approve(holds="3")
        legs = f'bash "{Q}" exclusive --label a -- rig status --json >"$D/a.json" && node_modules/.bin/tsx "{twin}" && ' \
               f'bash "{Q}" exclusive --label b -- bash "{Q}" exclusive --label nested -- true; echo "legs $?"; ' \
               f'bash "{Q}" exclusive --label over -- true; echo "over $?"'
        p = c.run("rig", "quiet", "run", "--approval", ident, "--", "bash", "-c", legs, timeout=40, D=str(c.dir))
        check("an approved run takes its holds, the TypeScript twin included, and no more",
              "RAN acquired" in p.out and "legs 0" in p.out and "over 77" in p.out, p.out + p.err)
        hold, = json.loads((c.dir / "a.json").read_text())["holders"]
        check("an approved exclusive hold takes the cpu pool and the quiet lock",
              {r["name"] for r in hold["resources"]} == {"pool:cpu", "ext:gsw-quiet"}, str(hold))
        listed, = json.loads(c.run("rig", "quiet", "list", "--json").out)
        check("each hold is counted once", listed["holds_used"] == 3 and listed["status"] == "ended", str(listed))
        hand = c.approve()
        p = c.run("rig", "quiet", "run", "--approval", hand, "--", "bash", "-c", f'"{ADAPTER}" try exclusive --owner $$ --label x')
        check("an approved run cannot take the lock around rig's count", p.returncode == 77 and not held(c), p.out + p.err)
        again = c.run("rig", "quiet", "run", "--approval", ident, "--", "bash", Q, "exclusive", "--", "true")
        check("the approval cannot be used again", again.returncode == 77, again.err)
        check("nothing is left held", not held(c) and not c.status()["holders"])
    finally:
        c.close()


def canonical_lock_decisions(out):
    c = Case(out, "canonical-lock")
    # Only the decision functions may see these paths. Never start a holder on them.
    machine = Path(f"/run/user/{os.getuid()}/godot-scene-web/quiet.lock")
    absent_uid = "4294967294"
    absent = Path(f"/run/user/{absent_uid}/godot-scene-web/quiet.lock")
    assert not absent.exists()
    alias = c.dir / "alias"
    alias.symlink_to(machine)
    absent_alias = c.dir / "absent-alias"
    absent_alias.symlink_to(absent)
    probe = '''source "$Q"
quiet__hold() { echo "unexpected holder" >&2; exit 99; }
if [ -n "$TEST_UID" ]; then id() { echo "$TEST_UID"; }; fi
rig() { echo "$*"; return 77; }
quiet__machine_lock; echo "machine=$?"
quiet__via_rig; echo "via=$?"
quiet__may_exclusive "$$" run; echo "check=$?"
quiet_approved; echo "approved=$?"'''
    failures = []
    for lock, uid, canonical, default in (
        (machine, "", True, False),
        (alias, "", True, False),
        (absent, absent_uid, True, False),
        (absent_alias, absent_uid, True, False),
        (c.lock, "", False, True),
        (c.dir / "runtime/private/quiet.lock", "", False, False),
    ):
        p = c.run("bash", "-c", probe, Q=str(Q), GSW_QUIET_LOCK=str(lock), TEST_UID=uid)
        queued = canonical or default
        if not (p.returncode == 0 and f"machine={0 if queued else 1}" in p.out
                and f"via={0 if queued else 1}" in p.out and "check=77" in p.out
                and f"approved={77 if queued else 0}" in p.out
                and ("--machine" in p.out) == canonical):
            failures.append(f"{lock}: {p.out.strip()} {p.err.strip()}")
    check("machine lock decisions recognize canonical paths and aliases, even absent, from a private runtime",
          not failures, " | ".join(failures))


def nested_reentry(out):
    c = Case(out, "nested-reentry")
    inner = 'source "$Q"; quiet_acquire shared first; quiet_run exclusive second -- echo RAN; quiet_release'
    try:
        refused = c.run("bash", Q, "shared", "--", "bash", "-c", inner, Q=str(Q), GSW_QUIET_VIA_RIG="0")
        private = dict(GSW_QUIET_VIA_RIG="0", RS_QUIET_LOCK_DIR=str(c.dir / "private"), Q=str(Q))
        warned = c.run("bash", Q, "shared", "--", "bash", "-c", inner, **private)
        exclusive = c.run("bash", Q, "exclusive", "--", "bash", "-c", inner, **private)
        check("nested reentry applies the ancestor's mode on an exclusive request",
              refused.returncode == 77 and "quiet time refused" in refused.err and "RAN" not in refused.out
              and warned.returncode == 0 and "UNISOLATED" in warned.err and "RAN" in warned.out
              and exclusive.returncode == 0 and "UNISOLATED" not in exclusive.err and "RAN" in exclusive.out,
              f"refused: {refused.returncode} {refused.out} {refused.err}; "
              f"private shared: {warned.returncode} {warned.out} {warned.err}; "
              f"private exclusive: {exclusive.returncode} {exclusive.out} {exclusive.err}")
    finally:
        c.close()


def adapter_try_diagnostics(out):
    c = Case(out, "try-diagnostics", required=False)
    # A private, deterministic approval probe. Only this test's lock can reach the holder.
    rig = c.dir / "bin/rig"
    rig.write_text('#!/usr/bin/env bash\n[ "$1 $2" = "quiet check" ] || exit 99\n'
                   'if [ "${REFUSE:-0}" = 1 ]; then echo "quiet time refused: test" >&2; exit 77; fi\n')
    rig.chmod(0o755)
    env = dict(PATH=f"{rig.parent}:{c.env['PATH']}")
    try:
        watch = c.run(ADAPTER, "watch", **env)
        assert watch.returncode == 0, watch.err
        watched = [Path(path) for path in watch.out.splitlines()]
        events = c.lock.with_suffix(".lock.events.log")

        def snapshot():
            state = {path: (sorted(p.name for p in path.iterdir()), path.stat().st_mtime_ns) for path in watched}
            state.update({path: path.read_bytes() if path.exists() else None for path in (c.lock, events)})
            return state

        def refused_try(label):
            for path in watched:
                os.utime(path, (1, 1))
            before = snapshot()
            refused = c.run(ADAPTER, "try", "exclusive", "--owner", os.getpid(), "--label", label, REFUSE="1", **env)
            after = snapshot()
            changed = [str(path) for path in before if before[path] != after[path]]
            check(f"refused adapter try ({label}) leaves watched directories and files untouched",
                  refused.returncode == 77 and not refused.out and "quiet time refused: test" in refused.err and not changed,
                  f"refused {refused.returncode} {refused.out} {refused.err}; changed {changed}")

        assert not c.lock.exists() and not events.exists()
        refused_try("missing lock")
        c.lock.write_bytes(b"existing lock\n")
        events.write_bytes(b'{"event":"existing"}\n')
        refused_try("existing lock and events")
        # A create/unlink changes the parent directory's mtime, even when its contents end up
        # identical. Set a known timestamp so the test does not depend on filesystem resolution.
        with c.lock.open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_SH | fcntl.LOCK_NB)
            for path in watched:
                os.utime(path, (1, 1))
            before = {path: path.stat().st_mtime_ns for path in watched}
            busy = c.run(ADAPTER, "try", "exclusive", "--owner", os.getpid(), "--label", "busy", **env)
            changed = [str(path) for path in watched if path.stat().st_mtime_ns != before[path]]
        check("busy adapter try leaves watched directories untouched",
              busy.returncode == 75 and not busy.out and not changed,
              f"busy {busy.returncode} {busy.out} {busy.err}; changed {changed}")
    finally:
        c.close()


def gate8_preflight(out):
    c = Case(out, "gate8-preflight")
    runner = (SCRIPTS / "run-gate8.sh").read_text()
    defaults = next(line for line in runner.splitlines() if line.startswith("DEFAULT_GROUPS=("))
    # Exercise the actual preflight with a stub approval check, before any gate setup or legs.
    preflight = runner.split("# A run of cost groups alone", 1)[1].split('echo "run-gate8: evidence directory:', 1)[0]
    script = f'''set -euo pipefail
{defaults}
GROUPS_RUN=("$@")
if [ "$#" = 0 ]; then GROUPS_RUN=("${{DEFAULT_GROUPS[@]}}"); fi
# A run of cost groups alone{preflight}
echo reached-dispatch'''
    lib = c.dir / "lib"
    lib.mkdir()
    (lib / "quiet.sh").write_text('quiet_approved() { echo "quiet time refused: test" >&2; return 77; }\n')
    flags = ("G8A_ONLY_COST", "G8A_ONLY_VLC", "G8A_ONLY_REGCOST", "G8ID14_ONLY_COST", "G8ID14_ONLY_BURST",
             "G8ID14_ONLY_PURE", "G8HTR_ONLY_COST")
    cases = (
        ((), {"G8A_ONLY_COST": "1"}, 0),
        (("g8h", "g8a"), {"G8A_ONLY_COST": "1"}, 0),
        (("g8id14",), {"G8ID14_ONLY_BURST": "1", "G8ID14_ONLY_COST": "1"}, 0),
        (("g8a",), {"G8A_ONLY_COST": "10"}, 0),
        (("g8a", "g8htr"), {"G8A_ONLY_COST": "1"}, 0),
        (("g8a",), {"G8A_ONLY_COST": "1"}, 77),
        (("g8a",), {"G8A_ONLY_VLC": "1"}, 77),
        (("g8a",), {"G8A_ONLY_REGCOST": "1"}, 77),
        (("g8id14",), {"G8ID14_ONLY_COST": "1", "G8ID14_ONLY_PURE": "1"}, 77),
        (("g8htr",), {"G8HTR_ONLY_COST": "1"}, 77),
        (("g8a", "g8id14", "g8htr"), {"G8A_ONLY_COST": "1", "G8ID14_ONLY_COST": "1", "G8HTR_ONLY_COST": "1"}, 77),
    )
    failures = []
    for groups, selected, expected in cases:
        env = {**dict.fromkeys(flags, "0"), **selected, "SCRIPT_DIR": str(c.dir)}
        p = c.run("bash", "-c", script, "_", *groups, **env)
        if p.returncode != expected or ("reached-dispatch" in p.out) != (expected == 0):
            failures.append(f"{groups} {selected}: expected {expected}, got {p.returncode}: {p.out} {p.err}")
    check("gate8 preflight refuses only all-cost selections with dispatch flag precedence", not failures, " | ".join(failures))


CASES = {"gap": (gap_rig_queue, gap_direct_shared), "approval": (approval_refused, approval_works),
         "review": (canonical_lock_decisions, nested_reentry, adapter_try_diagnostics, gate8_preflight)}


def main():
    args = sys.argv[1:]
    out = None
    if args[:1] == ["--out"]:
        out, args = Path(args[1]).resolve(), args[2:]
        out.mkdir(parents=True, exist_ok=True)
    if not shutil.which("rig"):
        print("SKIP self-test-quiet-approval: rig not installed")
        return 0
    if subprocess.run(["rig", "quiet", "list"], capture_output=True).returncode and "approval" in (args or CASES):
        print("FAIL this rig has no `rig quiet`: update rig-lease")
        return 1
    scratch = out or Path(tempfile.mkdtemp(prefix="self-test-quiet-approval."))

    def guarded(fn):
        try:
            fn(scratch)
        except Exception as e:  # a broken case is a failure, and must not hide the others
            check(fn.__name__, False, repr(e))
    threads = [threading.Thread(target=guarded, args=(fn,)) for name in args or CASES for fn in CASES[name]]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    if not out:
        shutil.rmtree(scratch, ignore_errors=True)
    expected = sum({"gap": 3, "approval": 19, "review": 6}[name] for name in args or CASES)
    print(f"self-test-quiet-approval: {sum(results)}/{expected} pass")
    return 0 if all(results) and len(results) == expected else 1


if __name__ == "__main__":
    sys.exit(main())

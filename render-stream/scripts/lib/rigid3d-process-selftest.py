#!/usr/bin/env python3
"""Exercise the real waiter and leg loop without a game or display."""

import concurrent.futures
import ctypes
import errno
import importlib.util
import json
import os
from pathlib import Path
import platform
import re
import runpy
import select
import shutil
import signal
import subprocess
import sys
import threading
import time
import types


HERE = Path(__file__).parent
TIMEOUT = 3
PR_SET_CHILD_SUBREAPER = 36
PTRACE_SYSCALL, PTRACE_DETACH, PTRACE_SEIZE, PTRACE_INTERRUPT = 24, 17, 0x4206, 0x4207
PTRACE_GET_SYSCALL_INFO, PTRACE_O_TRACESYSGOOD, PTRACE_EVENT_STOP = 0x420E, 1, 128
WAIT4 = {"x86_64": 61, "aarch64": 260}
ALL_CHILDREN = 0x40000000  # __WALL


class SyscallInfo(ctypes.Structure):
    # entry: data is the number and six arguments; exit: data[0] is the return value.
    _fields_ = [("op", ctypes.c_uint8), ("pad", ctypes.c_uint8 * 3), ("arch", ctypes.c_uint32),
                ("instruction", ctypes.c_uint64), ("stack", ctypes.c_uint64), ("data", ctypes.c_int64 * 7)]


def waiter(directory, pid):
    observations = directory / "observations.jsonl"
    observations.write_text('{"event":"ready","seq":1}\n')
    started = time.monotonic()
    try:
        result = subprocess.run(
            [sys.executable, "-B", str(HERE / "rigid3d-wait.py"), str(observations),
             "--end-after-ready", "--pid", str(pid), "--timeout", "1"],
            capture_output=True, text=True, timeout=2,
        )
    except subprocess.TimeoutExpired:
        raise AssertionError("receiver-stop waiter exceeded its one-second deadline") from None
    print(f"waiter exit {result.returncode} in {time.monotonic() - started:.3f} s: "
          f"{result.stdout}{result.stderr}", end="")
    return result


def wait_cases(directory):
    directory.mkdir()
    # WNOWAIT observes exit without reaping the child, leaving a genuine zombie.
    child = subprocess.Popen([sys.executable, "-c", "pass"])
    try:
        os.waitid(os.P_PID, child.pid, os.WEXITED | os.WNOWAIT)
        assert Path(f"/proc/{child.pid}/stat").read_text().rpartition(")")[2].split()[0] == "Z"
        result = waiter(directory, child.pid)
        assert result.returncode == 2 and "process exited before observation" in result.stderr, (
            "receiver-stop waiter did not report the exited child"
        )
    finally:
        child.wait()
    print("pass receiver-stop waiter reports exited unreaped child")

    child = subprocess.Popen([sys.executable, "-c", "import signal; signal.pause()"])
    try:
        result = waiter(directory, child.pid)
        assert result.returncode == 0 and json.loads(result.stdout)["event"] == "ready", (
            "receiver-stop waiter did not return the complete picture"
        )
        assert child.wait(timeout=TIMEOUT) == -signal.SIGTERM, "waiter did not terminate the stopped child"
    finally:
        if child.returncode is None:
            child.kill()
            child.wait()
    print("pass receiver-stop waiter ends a live child after ready")


def deadline_cases(directory):
    """A ready descriptor does not extend a wait, with the clock under the test's control."""
    spec = importlib.util.spec_from_file_location("rigid3d_wait_clock", HERE / "rigid3d-wait.py")
    helper = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(helper)
    failures = []
    # name, limit, clock after each look, the look that first matches, process exited, matches
    for name, limit, looks, matching, exited, accepted in (
        ("first-look", 0, (5,), 1, False, True),
        ("events-late", 60, (0, 20, 40, 60, 61), 5, False, False),
        ("events-in-time", 60, (0, 20, 40, 59), 4, False, True),
        ("slow-look", 60, (0, 59, 61), 3, False, False),
        ("exit-late", 60, (0, 61), 2, True, False),
        ("exit-in-time", 60, (0, 59), 2, True, True),
    ):
        watched = directory / name
        watched.mkdir(parents=True)
        now = [0]
        calls = [0]
        helper.time = types.SimpleNamespace(monotonic=lambda: now[0])
        child = subprocess.Popen(["true"]) if exited else None

        def predicate():
            calls[0] += 1
            now[0] = looks[min(calls[0], len(looks)) - 1]
            if not exited:
                # Every look leaves the watch descriptor ready.
                (watched / "event").write_text(str(calls[0]))
            return "match" if calls[0] >= matching else None

        try:
            if child:
                os.waitid(os.P_PID, child.pid, os.WEXITED | os.WNOWAIT)
            result = helper.wait_for(watched, predicate, limit, child.pid if child else None)
        except TimeoutError as error:
            result = str(error)
        finally:
            if child:
                child.wait()
        expected = "match" if accepted else "observation deadline"
        if result == expected:
            print(f"pass wait deadline {name}")
        else:
            failures.append(f"{name}: {result!r} after {calls[0]} looks at {now[0]} of {limit}")
            print(f"fail wait deadline {failures[-1]}")
    assert not failures, "\n".join(failures)


def interrupt_case(directory):
    # Adopt any orphan from a failing run so the test can reap it.
    libc = ctypes.CDLL(None, use_errno=True)
    assert libc.prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) == 0, "cannot become a child subreaper"
    directory.mkdir()
    # A file, so the runner's log cannot fill a pipe nor satisfy the wait for the stub leg's line.
    errors = directory / "stderr.log"
    with errors.open("w") as stderr:
        runner = subprocess.Popen(
            ["bash", str(HERE / "rigid3d-legs-selftest.sh"), "interrupt", str(directory)],
            stdout=subprocess.PIPE, stderr=stderr, text=True,
        )
    children = []
    passed = False
    try:
        assert select.select([runner.stdout], [], [], TIMEOUT)[0], "stub leg did not start"
        line = runner.stdout.readline()
        print(line, end="")
        started, body, child = line.split()
        assert started == "running"
        children = [(int(pid), os.pidfd_open(int(pid))) for pid in (body, child)]
        runner.terminate()
        status = runner.wait(timeout=TIMEOUT)
        cleaned = (directory / "cleaned").is_file()
        remaining = [pid for pid, _ in children if Path(f"/proc/{pid}").exists()]
        print(f"runner exit {status}; cleanup complete={cleaned}; remaining children={remaining}")
        assert status == 130, "runner did not report interruption"
        assert cleaned and not remaining, "runner exited before leg cleanup and child exit"
        passed = True
    finally:
        if runner.poll() is None:
            runner.kill()
            runner.wait()
        for pid, fd in children:
            # Clean up only processes created by this test, including the old orphaned body.
            try:
                if not select.select([fd], [], [], 0)[0]:
                    signal.pidfd_send_signal(fd, signal.SIGTERM)
                    if not select.select([fd], [], [], TIMEOUT)[0]:
                        signal.pidfd_send_signal(fd, signal.SIGKILL)
                try:
                    os.waitpid(pid, 0)
                except ChildProcessError:
                    pass
            finally:
                os.close(fd)
        runner.stdout.close()
        if not passed:
            print(errors.read_text(), end="")
    print("pass runner waits for interrupted leg cleanup")


def retry_cases(directory):
    for mode, status, retries in (("hard", 1, False), ("retry", 0, True),
                                  ("invalid", 1, False), ("success", 0, False)):
        out = directory / mode
        result = subprocess.run(
            ["bash", str(HERE / "rigid3d-legs-selftest.sh"), mode, str(out)],
            capture_output=True, text=True, timeout=TIMEOUT,
        )
        print(f"{mode}: {result.stdout}{result.stderr}final result={result.returncode}")
        retried = (out / "attempts/late-ack-end-1").is_dir()
        assert retried == retries, f"{mode}: runner retried despite an ineligible exit or retry file"
        assert result.returncode == status, f"{mode}: runner hid the leg's exit status"
        if retries:
            assert "attempt 2: 16392 bytes" in result.stdout, "retry did not use the measured size"
        print(f"pass runner retry {mode}")


def start_cases(directory):
    # A first filler is six frames of 16,392 bytes below the stall, and both stay in 134..8388608.
    for name, measured, start in (("low", "98486", 134), ("usual-low", "2367504", 2269152),
                                  ("usual-high", "3776528", 3678176), ("high", "8388608", 8290256),
                                  ("start-below", "98485", None), ("stall-above", "8388609", None),
                                  ("no-figure", "unreadable", None)):
        out = directory / name
        result = subprocess.run(
            ["bash", str(HERE / "rigid3d-legs-selftest.sh"), "success", str(out), measured],
            capture_output=True, text=True, timeout=TIMEOUT,
        )
        print(f"{name}: {result.stdout}{result.stderr}final result={result.returncode}")
        if start is None:
            assert result.returncode == 1, f"{name}: runner did not fail the leg"
            assert "attempt 1:" not in result.stdout, f"{name}: leg ran without a measured start"
            assert "late-ack-end: inconclusive:" in result.stderr, f"{name}: no inconclusive message"
            assert "late-ack-end: runner exit 2" in result.stdout, f"{name}: leg was not inconclusive"
        else:
            assert result.returncode == 0, f"{name}: runner failed an accepted figure"
            assert f"attempt 1: {start} bytes" in result.stdout, f"{name}: wrong first filler"
            assert f"stall at {measured} bytes" in result.stderr, f"{name}: figure not logged"
        print(f"pass runner start {name}")


def adopt_children():
    libc = ctypes.CDLL(None, use_errno=True)
    assert libc.prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) == 0, "cannot become a child subreaper"


def start_runner(mode, out, *args, env=None):
    return subprocess.Popen(
        ["bash", str(HERE / "rigid3d-runner-selftest.sh"), mode, str(out), *args],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, start_new_session=True, env=env,
    )


def cleanup_runner(runner):
    # The process group contains only this test's runner and synthetic children.
    try:
        os.killpg(runner.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    runner.wait()
    while True:
        try:
            os.waitpid(-runner.pid, 0)
        except ChildProcessError:
            break


def await_line(runner, prefix):
    assert select.select([runner.stdout], [], [], TIMEOUT)[0], f"runner did not reach {prefix}"
    line = runner.stdout.readline().strip()
    assert line.startswith(prefix), f"expected {prefix}, got {line}"
    print(line)


def assert_cleanup(out, leg_name, runner, displays, require_record=True, require_children=True):
    leg = out / leg_name
    record = leg / "leg.json"
    children = out / "children"
    assert children.exists() or not require_children, "missing launched child evidence"
    remaining = sorted({int(pid) for pid in children.read_text().split()
                        if Path(f"/proc/{pid}").exists()}) if children.exists() else []
    staging = out / "staging/.local"
    private = list(staging.iterdir()) if require_children else list(staging.glob("*"))
    cleaned = all((leg / f"{display}-display/cleaned").is_file()
                  and not (leg / f"{display}-display/started").exists() for display in displays)
    try:
        os.killpg(runner.pid, 0)
        group_remaining = True
    except ProcessLookupError:
        group_remaining = False
    quiet = (out / "quiet-held").exists()
    print(f"{out.name}: leg.json={record.is_file()}, display cleanup={cleaned}, "
          f"quiet held={quiet}, private dirs={len(private)}, remaining children={remaining}, "
          f"process group remains={group_remaining}")
    if group_remaining:
        print(subprocess.run(["ps", "-s", str(runner.pid), "-o", "pid,ppid,pgid,stat,comm"],
                             capture_output=True, text=True).stdout, end="")
    assert not (leg / "host-display/started").exists() and not (leg / "receiver-display/started").exists(), (
        "display marker remains after runner exit"
    )
    assert record.is_file() or not require_record, "cleanup omitted leg.json"
    assert cleaned and not quiet, "display or quiet cleanup missing"
    assert not private, "private credential directory remains"
    assert not remaining and not group_remaining, "leg child remains after runner exit"
    return json.loads(record.read_text()) if record.is_file() else None


def real_runner_case(out, mode, expected_status, expected_leg_status, displays,
                     first_signal=None, group=False, teardown_signal=None):
    runner = start_runner(mode, out)
    try:
        if first_signal:
            await_line(runner, "ready for TERM")
            if group:
                os.killpg(runner.pid, first_signal)
            else:
                runner.send_signal(first_signal)
        if teardown_signal:
            await_line(runner, "first teardown ")
            if mode == "double":
                os.killpg(runner.pid, teardown_signal)
            else:
                runner.send_signal(teardown_signal)
        output, _ = runner.communicate(timeout=5)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        record = assert_cleanup(out, "pose", runner, displays)
        assert runner.returncode == expected_status, "unexpected runner exit"
        leg_status = record["exit_codes"]["runner"]
        allowed_statuses = (expected_leg_status,) if isinstance(expected_leg_status, int) else expected_leg_status
        assert leg_status in allowed_statuses, f"wrong leg status: {leg_status}, expected {allowed_statuses}"
        print(f"{out.name}: recorded leg exit {leg_status}")
        print(f"pass real runner cleanup after {out.name}")
    finally:
        cleanup_runner(runner)


def real_runner_cases(directory):
    adopt_children()
    failures = []
    for mode, expected_status, expected_leg_status, displays in (
        ("direct", 1, 2, ("host", "receiver")),
        ("nested", 1, 1, ("host", "receiver")),
        ("substitution", 1, 1, ("host",)),
        ("term", 130, 143, ("host", "receiver")),
    ):
        try:
            real_runner_case(directory / mode, mode, expected_status, expected_leg_status,
                             displays, first_signal=signal.SIGTERM if mode == "term" else None)
        except AssertionError as error:
            failures.append(f"{mode}: {error}")
    assert not failures, "\n".join(failures)


def staged_cases(directory):
    """The host project holds the tracked fixture files and no other file of the source folder."""
    adopt_children()
    directory.mkdir()
    out = directory / "pose"
    runner = start_runner("commands", out, "pose", env={**os.environ, "RIGID3D_TEST_SOURCE": "1"})
    try:
        output, _ = runner.communicate(timeout=10)
        print(f"staged: {output}runner exit {runner.returncode}")
        assert_cleanup(out, "pose", runner, ("host", "receiver"))
        assert runner.returncode == 0, "the leg failed"
        fixture = out / "staging/render-stream/fixtures/rigid3d"
        assert (fixture / ".godot/uid_cache.bin").is_file() and (fixture / "untracked.gd").is_file(), (
            "the source folder has no file that git does not track"
        )
        copied = (out / "host-project").read_text().splitlines()
        tracked = ["./adapter.gd", "./loader.gd", "./project.godot", "./rigid3d.gd", "./rigid3d.tscn"]
        assert copied == tracked, f"the host project holds {copied}"
        print("pass real runner stages the tracked fixture files only")
    finally:
        cleanup_runner(runner)


def repeated_cases(directory):
    """The real prepare_run, which the other cases replace, refuses a leg that is named twice."""
    out = HERE.parents[2] / "artifacts" / f"rigid3d-selftest-repeated-{os.getpid()}"
    missing = str(directory / "no-binary")
    # Missing binaries end with status 2 as well, so only the message tells the two refusals apart.
    for legs, message in ((("pose", "direct", "pose"), "repeated rigid3d leg: pose"),
                          (("pose", "direct"), f"missing executable: {missing}")):
        result = subprocess.run(
            ["bash", "-c", 'source "$1"; shift; prepare_run "$@"', "bash", str(HERE.parent / "run-rigid3d.sh"),
             missing, missing, str(out), *legs],
            capture_output=True, text=True, timeout=TIMEOUT,
        )
        print(f"legs {' '.join(legs)}: {result.stderr}final result={result.returncode}")
        assert result.returncode == 2 and result.stderr == message + "\n", f"expected status 2 and {message!r}"
        assert not out.exists(), "a refused run wrote its output folder"
    print("pass real runner refuses a repeated leg before it checks or writes anything")


def signal_cases(directory):
    adopt_children()
    failures = []
    displays = ("host", "receiver")
    for sig in (signal.SIGTERM, signal.SIGINT):
        for group in (False, True):
            for repeat in range(1, 11):
                name = f"{sig.name}-{'group' if group else 'main'}-{repeat}"
                try:
                    # A group INT and the parent's forwarded TERM can reach the leg together.
                    status = (130, 143) if sig == signal.SIGINT and group else 143
                    real_runner_case(directory / name, "term", 130, status, displays, sig, group)
                except AssertionError as error:
                    failures.append(f"{name}: {error}")
        for mode, original_status, first_signal in (("teardown", 1, None), ("double", 143, signal.SIGTERM)):
            name = f"{mode}-{sig.name}"
            try:
                real_runner_case(directory / name, mode, 130, original_status, displays,
                                 first_signal=first_signal, teardown_signal=sig)
            except AssertionError as error:
                failures.append(f"{name}: {error}")
    assert not failures, "\n".join(failures)


def process_state(pid, ticks):
    """The state letter of the process with this identity, or None when it is gone."""
    try:
        fields = Path(f"/proc/{pid}/stat").read_text().rpartition(")")[2].split()
    except (FileNotFoundError, ProcessLookupError):
        return None
    return fields[0] if fields[19] == ticks else None


def shell_survivors(out):
    """(pid, start ticks) of each process the leg's shell was told it cannot end."""
    path = out / "survivor"
    return [tuple(line.split()) for line in path.read_text().splitlines()] if path.exists() else []


def end_survivor(pid, ticks):
    if process_state(pid, ticks) is None:
        return
    fd = os.pidfd_open(int(pid))
    try:
        signal.pidfd_send_signal(fd, signal.SIGKILL)
        assert select.select([fd], [], [], TIMEOUT)[0], f"survivor {pid} did not end"
    finally:
        os.close(fd)
    try:
        # This test is the subreaper that adopted it.
        os.waitpid(int(pid), 0)
    except ChildProcessError:
        pass
    assert process_state(pid, ticks) is None, f"survivor {pid} is still there"


def cleanup_failure_case(directory, fault, attempt, helper="", child="", stuck_marker=False):
    """One fault in one cleanup step; returns what contradicts the expected result.

    helper names how the helper of cleanup's waits fails (none when empty), or "unwritable" for
    a deadline after KILL whose message cannot be written. child "threaded" makes the receiver a
    process whose main thread has ended while another thread lives, "lingering" one that KILL does
    not end and that ends by itself 2 s after that deadline. stuck_marker leaves the host's display
    marker in the first attempt.
    """
    steps = {"private": "private directory removal", "record": "leg.json",
             "manifest": "manifest", "scrub": "evidence scrubbing", "search": "evidence scrubbing",
             "teardown-receiver": "receiver display teardown",
             "teardown-host": "host display teardown", "release": "quiet release",
             "survivor-receiver": "receiver display teardown",
             "survivor-host": "host display teardown",
             "late-receiver": "receiver display teardown"}
    # The leg's shell runs these as its own jobs: a compositor, or for "child" the receiver.
    shell_job = fault.startswith(("survivor-", "late-", "stubborn-"))
    name = "-".join(filter(None, (fault or "clean", attempt, helper and f"helper-{helper}", child,
                                  "stuck-marker" if stuck_marker else "")))
    out = directory / name
    leg_name = "late-ack-end" if attempt == "inconclusive" else "pose"
    env = dict(os.environ, RIGID3D_TEST_FAULT=fault)
    env.pop("RIGID3D_TEST_INCONCLUSIVE", None)
    env.update(RIGID3D_TEST_HELPER=helper, RIGID3D_TEST_CHILD=child,
               RIGID3D_TEST_STUCK_MARKER="1" if stuck_marker else "")
    if attempt == "inconclusive":
        env["RIGID3D_TEST_INCONCLUSIVE"] = "1"
    survivor = None
    if fault.startswith("teardown-"):
        survivor = subprocess.Popen(["sleep", "60"])
        env["RIGID3D_TEST_SURVIVOR_PID"] = str(survivor.pid)
    runner = (start_runner("term", out, env=env) if attempt == "signal"
              else start_runner("earlier", out, env=env) if attempt == "earlier"
              else start_runner("commands", out, leg_name, env=env))
    output = ""
    try:
        if attempt == "signal":
            await_line(runner, "ready for TERM")
            runner.send_signal(signal.SIGTERM)
        # A surviving compositor is waited for through the whole of gs_teardown's deadline,
        # and a job the shell cannot end through both of stop_child's waits. No other case waits.
        limit = 40 if shell_job or helper else 30 if fault.startswith("teardown-") else TIMEOUT
        output, _ = runner.communicate(timeout=limit)
        expected_runner, expected_leg = {"signal": (130, 143), "earlier": (1, 3)}.get(
            attempt, (1, 1) if fault else (0, 0))
        retried = (out / "attempts").exists()
        print(f"{name}: runner exit={runner.returncode}, retried={retried}")
        assert runner.returncode == expected_runner, (
            f"runner exit {runner.returncode}, expected {expected_runner}")
        assert retried == (attempt == "inconclusive" and not fault), f"retried={retried}"
        if attempt != "signal":
            assert f"{leg_name}: runner exit {expected_leg}" in output, "leg status was not kept"
        named = [step for step in dict.fromkeys(steps.values())
                 if f"rigid3d: cleanup failed: {step}" in output]
        assert named == ([steps[fault]] if fault and not fault.endswith("-child") else []), (
            f"named failures: {named}")
        assert "test-credential" not in output and "test-input-credential" not in output
        if fault == "search":
            for token in ("live-token", "live-track-input-token"):
                assert f"rigid3d: credential search failed with status 2: {token}" in output, (
                    f"failed search of {token} was not reported")
            searched = (out / "searched").read_text().split()
            assert searched == ["live-token", "live-track-input-token"], f"searched: {searched}"
        leaked = (out / leg_name / "host/leaked.log").exists()
        # A search that lists nothing leaves nothing to remove.
        assert leaked == (fault == "search"), f"leaked log left: {leaked}"
        record = out / leg_name / "leg.json"
        if fault == "record":
            assert record.is_dir(), "leg.json obstacle is gone"
        else:
            recorded = json.loads(record.read_text())["exit_codes"]["runner"]
            assert recorded == expected_leg, f"leg.json records {recorded}, expected {expected_leg}"
        if fault != "manifest":
            assert (out / leg_name / "manifest.sha256").is_file(), "manifest is missing"
        private = list((out / "staging/.local").iterdir())
        assert len(private) == (fault == "private"), f"private directories: {len(private)}"
        side = fault.partition("-")[2]
        survived = (f"{side}-display"
                    if fault.startswith(("teardown-", "survivor-", "late-")) and side != "child"
                    else None)
        for display in ("host-display", "receiver-display"):
            cleaned = (out / leg_name / display / "cleaned").is_file()
            assert cleaned == (display != survived), f"{display}: torn down={cleaned}"
        # No display marker remains, of this attempt or of a retried one, except on a display whose
        # compositor survived.
        kept = out / leg_name / survived / "started" if survived else None
        left = [str(marker.relative_to(out))
                for pattern in ("*/*-display/started", "attempts/*/*-display/started")
                for marker in out.glob(pattern) if marker != kept]
        assert not left, f"display markers remain: {left}"
        if survivor:
            message = f"gamescope.sh: gamescope pid {survivor.pid} survived teardown"
            assert message in output, "the surviving compositor was not reported"
            code = survivor.wait(timeout=TIMEOUT)
            assert code == -signal.SIGTERM, f"synthetic compositor exit {code}"
        reports = re.findall(r"rigid3d: cleanup failed: (\S+) child (\d+) survived SIGKILL", output)
        unverified = re.findall(
            r"rigid3d: cleanup failed: (\S+) child (\d+) exit could not be verified", output)
        lost = out / "lost-helpers"
        lost = lost.read_text().split() if lost.exists() else []
        # Both waits of the host and the receiver, unless only one helper is made to fail.
        assert len(lost) == {"": 0, "after-exit": 1, "unwritable": 1}.get(helper, 4), (
            f"failed helpers: {lost}")
        jobs = shell_survivors(out)
        assert len(jobs) == shell_job, f"processes the shell could not end: {jobs}"
        if shell_job:
            (pid, ticks), = jobs
            if side != "child":
                message = f"gamescope.sh: gamescope pid {pid} survived teardown"
                assert message in output, "the surviving compositor was not reported"
        if fault.startswith("survivor-"):
            # Once only: a second report would be a second wait for the same process.
            role = "receiver" if side == "child" else "job"
            # Without a helper the exit cannot be told from survival, only not be confirmed.
            # A deadline whose message cannot be written is still a deadline.
            expected = (([(role, pid)], []) if helper in ("", "unwritable")
                        else ([], [(role, pid)]))
            assert (reports, unverified) == expected, (
                f"survivor reports: {reports}, unverified exits: {unverified}")
            if child == "threaded":
                state = process_state(pid, ticks)
                assert state == "Z", f"main thread state: {state}"
                threads = os.listdir(f"/proc/{pid}/task")
                assert len(threads) > 1, f"threads: {threads}"
                fd = os.pidfd_open(int(pid))
                try:
                    assert not select.select([fd], [], [], 0)[0], "the threaded child has ended"
                finally:
                    os.close(fd)
            # A lingering child may have ended by now: the report above shows it outlived both waits.
            elif child != "lingering":
                assert process_state(pid, ticks) not in (None, "Z"), "the survivor did not survive"
        else:
            assert not reports and not unverified, (
                f"reported as still running: {reports}, unverified: {unverified}")
            if helper:
                assert "rigid3d: cleanup failed" not in output, "a lost helper was reported"
                codes = json.loads(record.read_text())["exit_codes"]
                # TERM, or KILL where TERM did not end it: the status that wait collected.
                for role in ("host", "receiver"):
                    assert codes[role] in (128 + signal.SIGTERM, 128 + signal.SIGKILL), (
                        f"{role} exit {codes[role]}")
            if shell_job:
                assert process_state(pid, ticks) is None, "the late process was not collected"
        if side == "child":
            status = json.loads(record.read_text())["exit_codes"]["receiver"]
            expected = None if fault == "survivor-child" else 128 + signal.SIGKILL
            assert status == expected, f"receiver exit {status}, expected {expected}"
        held = (out / "quiet-held").exists()
        assert held == (fault == "release"), f"quiet held={held}"
        print(f"pass runner cleanup {name}")
    except subprocess.TimeoutExpired as error:
        leg = out / leg_name
        state = (f"leg.json={(leg / 'leg.json').is_file()}, "
                 f"private dirs={len(list((out / 'staging/.local').iterdir()))}, "
                 f"quiet held={(out / 'quiet-held').exists()}")
        print(f"fail runner cleanup {name}: cleanup still running after {error.timeout} s; {state}")
        return f"{name}: cleanup still running after {error.timeout} s"
    except (AssertionError, FileNotFoundError) as error:
        print(f"fail runner cleanup {name}: {error}\n{output}")
        return f"{name}: {error}"
    finally:
        cleanup_runner(runner)
        if survivor:
            survivor.kill()
            survivor.wait()
        # After the runner's group, so that the test has adopted them.
        for pid, ticks in shell_survivors(out):
            end_survivor(pid, ticks)
        for locked in out.glob("staging/.local/*/locked"):
            locked.chmod(0o700)
        shutil.rmtree(out, ignore_errors=True)


def helper_status_cases():
    """A deadline has the requested status whether or not its message can be written."""
    script = 'source "$1"; wait_python=/usr/bin/python3; pidfd_wait "$2" 0.2 "${@:3}"'
    failures = []
    child = subprocess.Popen(["sleep", "60"])
    try:
        for requested, expected in ((["75"], 75), ([], 1)):
            for stderr, redirect in (("writable", ""), ("/dev/full", " 2>/dev/full"),
                                     ("closed", " 2>&-")):
                result = subprocess.run(
                    ["bash", "-c", script + redirect, "bash", str(HERE.parent / "run-rigid3d.sh"),
                     str(child.pid), *requested],
                    capture_output=True, text=True, timeout=TIMEOUT)
                name = f"helper deadline, requested {expected}, stderr {stderr}"
                wrong = []
                if result.returncode != expected:
                    wrong.append(f"status {result.returncode}, expected {expected}")
                if stderr == "writable" and result.stderr != "inconclusive: process exit deadline\n":
                    wrong.append(f"message {result.stderr!r}")
                if child.poll() is not None:
                    wrong.append("the child ended")
                if wrong:
                    failures.append(f"{name}: {', '.join(wrong)}")
                    print(f"fail {failures[-1]}")
                else:
                    print(f"pass {name}: status {result.returncode}")
    finally:
        child.kill()
        child.wait()
    return failures


def cleanup_failure_cases(directory):
    """A failed cleanup step fails the leg, and no retry can replace that result."""
    adopt_children()
    faults = ("private", "record", "manifest", "scrub", "search",
              "teardown-receiver", "teardown-host", "release")
    # The longest first: each waits for a job of the leg's shell through every limit.
    cases = [("survivor-child", "inconclusive", "unwritable", "lingering"),
             ("survivor-child", "earlier", "", "threaded"),
             ("survivor-child", "earlier", "killed", "threaded"),
             ("survivor-child", "earlier", "error"), ("stubborn-child", "earlier", "after-exit")]
    cases += [("survivor-receiver", "pass"), ("survivor-host", "pass"),
             ("survivor-receiver", "inconclusive"), ("late-receiver", "pass"),
             ("survivor-child", "earlier"), ("stubborn-child", "earlier")]
    cases += [(fault, attempt) for attempt in ("pass", "inconclusive") for fault in ("", *faults)]
    cases += [("private", "signal"), ("", "earlier", "absent")]
    # A signal status and an earlier failure's status survive a failed cleanup step.
    cases += [(fault, attempt) for attempt in ("signal", "earlier")
              for fault in ("search", "teardown-receiver", "release")]
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        # Control of the marker check: a marker that a retried attempt leaves behind fails the case.
        control = pool.submit(cleanup_failure_case, directory, "", "inconclusive", stuck_marker=True)
        statuses = pool.submit(helper_status_cases)
        failures = [failure for failure in
                    pool.map(lambda case: cleanup_failure_case(directory, *case), cases) if failure]
        failures += statuses.result()
    expected = ("clean-inconclusive-stuck-marker: display markers remain: "
                "['attempts/late-ack-end-1/host-display/started']")
    if control.result() != expected:
        failures.append(f"stuck marker control: {control.result()!r}, expected {expected!r}")
    else:
        print("pass runner cleanup stuck marker control: the case above failed as it must")
    assert not failures, "\n".join(failures)


def stub_wait(marker):
    wait_for = runpy.run_path(str(HERE / "rigid3d-wait.py"))["wait_for"]
    wait_for(marker.parent, marker.exists, 10)


def stub_record(name, argv):
    out = Path(os.environ["RIGID3D_TEST_OUT"])
    (out / f"actual-{name}").write_bytes(b"\0".join(os.fsencode(arg) for arg in argv) + b"\0")
    with (out / "children").open("a") as children:
        children.write(f"{os.getpid()}\n")


def stub_relay(args):
    stub_record("relay", ["python3", "-B", __file__, *args])
    start = Path(args[args.index("--start-file") + 1])
    print(2, flush=True)
    stub_wait(start)
    if "--late-ack" in args:
        out = Path(os.environ["RIGID3D_TEST_OUT"])
        if os.environ.get("RIGID3D_TEST_INCONCLUSIVE") and not (out / "attempts").exists():
            observations = Path(args[args.index("--observations") + 1])
            (observations / "retry-fill-wire-bytes.txt").write_text("16392\n")
        Path(args[args.index("--finish-file") + 1]).touch()
    else:
        stub_wait(start.parent / "finish")


def stub_driver(args):
    observations = Path(args[args.index("--observations") + 1])
    second = observations.name == "receiver-2"
    name = "driver2" if second else "driver"
    stub_record(name, ["python3", "-B", __file__, "--stub-driver", *args])
    out = Path(args[args.index("--out") + 1])
    if os.environ.get("RIGID3D_TEST_INTERRUPT_DRIVER") == name:
        os.write(9, f"active {name}\n".encode())
        stub_wait(out.parent / "unused-release")
    if os.environ.get("RIGID3D_TEST_WINDOW") == name:
        stub_wait(out.parent / "unused-release")
    out.write_text('{"event":"paused"}\n{"event":"stopped"}\n{"event":"complete"}\n')
    if args[args.index("--plan") + 1] != "clicks":
        stub_wait(Path(args[args.index("--resume-file") + 1]))
    return 7 if second and os.environ.get("RIGID3D_TEST_OBSERVER_FAILURE") else 0


def command_cases(directory):
    adopt_children()
    failures = []
    for leg in ("direct", "live", "local-reference", "no-send", "delay", "fault-none",
                "fault-submit", "fault-draw", "fault-malformed", "fault-disconnect", "invalid-camera",
                "invalid-geometry", "late-ack-close", "late-ack-end", "center-stuck", "pose", "unarmed-peer",
                "direct-observer-failure"):
        leg_name = "direct" if leg == "direct-observer-failure" else leg
        out = directory / leg
        if leg != leg_name:
            os.environ["RIGID3D_TEST_OBSERVER_FAILURE"] = "1"
        runner = start_runner("commands", out, leg_name)
        os.environ.pop("RIGID3D_TEST_OBSERVER_FAILURE", None)
        try:
            output, _ = runner.communicate(timeout=10)
            print(f"{leg}: {output}runner exit {runner.returncode}")
            record = assert_cleanup(out, leg_name, runner, ("host", "receiver"))
            actual = {path.name.removeprefix("actual-"): os.fsdecode(path.read_bytes()).rstrip("\0").split("\0")
                      for path in sorted(out.glob("actual-*"))}
            expected_names = {"host", "receiver"}
            if leg_name not in ("direct", "pose"):
                expected_names.add("relay")
            if leg_name != "unarmed-peer":
                expected_names.add("driver")
            if leg_name == "direct":
                expected_names.update(("receiver2", "driver2"))
            assert actual.keys() == expected_names, f"synthetic launches differ from planned processes: {actual.keys()}"
            secret = str(Path(actual["host"][2]).parent)

            def redact(arg):
                return (arg.replace(secret + "/evidence/live-track-input-token", "<input-credential-file>")
                        .replace(secret + "/evidence/live-token", "<receiver-credential-file>")
                        .replace(secret, "<private>"))

            expected = {name: [redact(arg) for arg in args] for name, args in actual.items()}
            host_args = expected["host"]
            assert ("--local-input" in host_args) == (leg_name == "local-reference"), "host local-input option differs"
            assert ("--camera-pose=0,0,0,0,0,0" in host_args) == (leg_name == "pose"), "host pose option differs"
            prelude = leg_name == "delay" or leg_name.startswith(("fault-", "late-ack-"))
            assert ("--prelude" in host_args) == prelude, "host prelude option differs"
            if "driver" in expected:
                driver = expected["driver"]
                mode = {"pose": "observe", "local-reference": "observe", "no-send": "no-send"}.get(leg_name, "clicks")
                assert driver[driver.index("--plan") + 1] == mode, "driver plan differs"
                first_seq = "3" if leg_name.startswith("late-ack-") else "2" if prelude else "1"
                assert driver[driver.index("--first-seq") + 1] == first_seq, "driver first-seq differs"
                assert ("--sabotage" in driver) == (leg_name == "center-stuck"), "driver sabotage option differs"
                if leg_name == "center-stuck":
                    assert driver[driver.index("--sabotage") + 1] == "center-stuck", "driver sabotage value differs"
                assert ("--pause-after" in driver) == leg_name.startswith("invalid-"), "driver pause option differs"
            if "relay" in expected:
                relay = expected["relay"]
                assert ("--cut-file" in relay) == (leg_name == "live"), "relay cut option differs"
                fault = {"fault-malformed": "malformed:2", "fault-disconnect": "drop:1"}.get(leg_name)
                assert (relay[relay.index("--fault") + 1] if "--fault" in relay else None) == fault, "relay fault option differs"
                late_ack = leg_name.removeprefix("late-ack-") if leg_name.startswith("late-ack-") else None
                assert (relay[relay.index("--late-ack") + 1] if "--late-ack" in relay else None) == late_ack, "relay late-ack option differs"
            if "driver2" in expected:
                observer = expected["driver2"]
                assert observer[observer.index("--plan") + 1] == "observe", "second driver is not an observer"
            codes = {name: 0 for name in actual}
            codes["receiver"] = 3 if leg_name in ("fault-submit", "fault-draw", "fault-malformed",
                                                    "fault-disconnect", "late-ack-close", "late-ack-end",
                                                    "unarmed-peer") else 143
            if leg_name == "direct":
                codes["receiver2"] = 143
                codes["driver2"] = 7 if leg != leg_name else 0
            codes["runner"] = int(leg != leg_name)
            assert runner.returncode == codes["runner"], "unexpected synthetic command-case exit"
            # Compare every process's actual argv, including the distinguishing options and the redacted paths.
            commands = record["commands"]
            previous_failures = len(failures)
            for name in sorted(expected.keys() | commands.keys()):
                if name not in expected:
                    failures.append(f"{leg}: recorded unlaunched {name}")
                elif name not in commands:
                    failures.append(f"{leg}: omitted launched {name}")
                elif commands[name] != expected[name]:
                    missing = [arg for arg in expected[name] if arg not in commands[name]]
                    failures.append(f"{leg}: {name} argv differs; missing {missing}")
            for name, status in codes.items():
                if record["exit_codes"].get(name) != status:
                    failures.append(f"{leg}: {name} exit {record['exit_codes'].get(name)}, expected {status}")
            for name in record["exit_codes"].keys() - codes.keys():
                failures.append(f"{leg}: exit code for unlaunched {name}")
            assert not any(text in json.dumps(record) for text in
                           (secret, "live-token", "live-track-input-token", "test-credential", "test-input-credential")), (
                "private path or credential leaked into leg.json"
            )
            print(f"{leg}: compared {len(expected)} launched commands and {len(codes)} exit codes; no private path or credential")
            if len(failures) == previous_failures:
                print(f"pass real runner commands for {leg}")
        except AssertionError as error:
            failures.append(f"{leg}: {error}")
        finally:
            cleanup_runner(runner)
    assert not failures, "\n".join(failures)


def interrupted_exit_ok(name, code, group, output):
    """A group signal can kill a child as its leg is signalled, so only then may its status be lost."""
    note = rf"(?m)^rigid3d: exit status of {name} child \d+ was lost to an interrupted wait$"
    return code == 143 or (code is None and group and re.search(note, output) is not None)


def interrupted_exit_cases():
    note = "rigid3d: exit status of receiver child 7 was lost to an interrupted wait\n"
    other = note.replace("receiver child", "receiver2 child")
    assert interrupted_exit_ok("receiver", 143, False, ""), "status 143 rejected"
    assert interrupted_exit_ok("receiver", None, True, "cleanup\n" + note), "noted lost status rejected"
    for why, code, group, output in (
        ("null without the note", None, True, ""),
        ("null with a note for another child", None, True, other),
        ("null when only the runner was signalled", None, False, note),
        ("code 0", 0, True, note),
    ):
        assert not interrupted_exit_ok("receiver", code, group, output), f"accepted {why}"
        print(f"pass interrupted exit status rejects {why}")


def active_cleanup_cases(directory):
    interrupted_exit_cases()
    adopt_children()
    failures = []
    for leg, driver, group in (("live", "driver", True), ("direct", "driver2", False)):
        out = directory / leg
        os.environ["RIGID3D_TEST_INTERRUPT_DRIVER"] = driver
        runner = start_runner("commands", out, leg)
        os.environ.pop("RIGID3D_TEST_INTERRUPT_DRIVER", None)
        try:
            await_line(runner, f"active {driver}")
            if group:
                os.killpg(runner.pid, signal.SIGTERM)
            else:
                runner.terminate()
            output, _ = runner.communicate(timeout=5)
            print(f"{leg}: {output}runner exit {runner.returncode}")
            record = assert_cleanup(out, leg, runner, ("host", "receiver"))
            assert runner.returncode == 130 and record["exit_codes"]["runner"] == 143, "wrong interrupted status"
            codes = record["exit_codes"]
            expected = {"host": 143, "driver": 143, "receiver": 143, "relay": 143} if group else {
                "host": 143, "driver": 0, "receiver": 143, "receiver2": 143, "driver2": 143}
            for name, status in expected.items():
                assert name in record["commands"], f"interrupted leg omitted launched {name}"
                assert name in codes, f"interrupted leg omitted the {name} exit"
                accepted = (interrupted_exit_ok(name, codes[name], group, output) if status == 143
                            else codes[name] == status)
                assert accepted, f"interrupted {name} exit {codes[name]}, expected {status}"
                if codes[name] is None:
                    print(f"{leg}: {name} status lost to the group signal; accepted null with its note")
            print(f"pass real runner cleanup with active {driver} and {'relay' if group else 'second receiver'}")
        except AssertionError as error:
            failures.append(f"{leg}: {error}")
        finally:
            cleanup_runner(runner)
    assert not failures, "\n".join(failures)


def held_wait_cases(directory):
    """A signal to the runner alone ends a wait whose own deadline is far longer."""
    adopt_children()
    failures = []
    for hold, leg, displays in (
        ("exit", "unarmed-peer", ("host", "receiver")), ("row", "live", ("host", "receiver")),
        ("value", "live", ("host",)), ("end", "no-send", ("host", "receiver")),
        ("stopped", "live", ("host", "receiver")), ("import", "live", ()), ("judge", "live", ()),
    ):
        out = directory / hold
        os.environ.update(RIGID3D_TEST_HOLD=hold)
        runner = start_runner("commands", out, leg)
        del os.environ["RIGID3D_TEST_HOLD"]
        try:
            assert select.select([runner.stdout], [], [], TIMEOUT)[0], "runner did not reach the wait"
            # The leg loop can report a finished leg before the judge announces itself.
            for line in runner.stdout:
                print(line, end="")
                if line.startswith(f"holding {hold}"):
                    break
            else:
                raise AssertionError("runner ended without reaching the wait")
            started = time.monotonic()
            runner.terminate()
            output, _ = runner.communicate(timeout=5)
            print(f"{hold}: {output}runner exit {runner.returncode} in {time.monotonic() - started:.3f} s")
            record = assert_cleanup(out, leg, runner, displays, require_record=hold != "judge")
            assert runner.returncode == 130, "wrong interrupted parent status"
            if record:
                codes = record["exit_codes"]
                assert codes["runner"] == 143, f"wrong interrupted leg status: {codes['runner']}"
                if "receiver" in codes:
                    assert codes["receiver"] == 143, f"interrupted receiver exit {codes['receiver']}, expected 143"
            print(f"pass real runner cleanup inside the held {hold} wait")
        except subprocess.TimeoutExpired:
            failures.append(f"{hold}: TERM was deferred past 5 s by the held wait")
            print(f"fail {failures[-1]}")
        except AssertionError as error:
            failures.append(f"{hold}: {error}")
            print(f"fail {failures[-1]}")
        finally:
            cleanup_runner(runner)
            # A failing case can leave a child in its own process group.
            children = out / "children"
            for pid in children.read_text().split() if children.exists() else ():
                try:
                    os.kill(int(pid), signal.SIGKILL)
                except ProcessLookupError:
                    pass
            runner.stdout.close()
    assert not failures, "\n".join(failures)


def signal_as_wait_returns(pid, child, release, send, follow=False):
    """Signal a Bash process exactly as its blocking wait4 returns child.

    Bash has then reaped the child and not yet recorded it. With follow, stay attached and
    report whether Bash later waits in the kernel again, which it only does for a child it
    still believes is running.
    """
    libc = ctypes.CDLL(None, use_errno=True)
    libc.ptrace.restype = ctypes.c_long
    libc.ptrace.argtypes = [ctypes.c_long, ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p]

    def ptrace(request, address=0, data=0):
        result = libc.ptrace(request, pid, address, data)
        assert result != -1, f"ptrace {request:#x} failed: {os.strerror(ctypes.get_errno())}"

    def stop():
        status = os.waitpid(pid, ALL_CHILDREN)[1]
        assert os.WIFSTOPPED(status), "traced shell ended before the wait returned"
        return status

    # The deadline ends the tracee, which ends the blocking waitpid above.
    deadline = threading.Timer(2 * TIMEOUT, os.kill, (pid, signal.SIGKILL))
    deadline.start()
    try:
        ptrace(PTRACE_SEIZE, data=PTRACE_O_TRACESYSGOOD)
        ptrace(PTRACE_INTERRUPT)
        stop()
        info = SyscallInfo()
        deliver, blocking, released, sent = 0, False, False, False
        while True:
            ptrace(PTRACE_SYSCALL, data=deliver)
            status = os.waitpid(pid, ALL_CHILDREN)[1]
            if not os.WIFSTOPPED(status):
                assert sent, "traced shell ended before the wait returned"
                return False
            deliver = 0
            if os.WSTOPSIG(status) != signal.SIGTRAP | 0x80:
                if status >> 16 != PTRACE_EVENT_STOP:
                    deliver = os.WSTOPSIG(status)
                continue
            ptrace(PTRACE_GET_SYSCALL_INFO, ctypes.sizeof(info), ctypes.addressof(info))
            if info.op == 1:
                blocking = info.data[0] == WAIT4[platform.machine()] and not info.data[3] & os.WNOHANG
                if blocking and not released:
                    released = True
                    release()
            elif info.op == 2 and blocking:
                if not sent and info.data[0] == child:
                    send()
                    sent = True
                    if not follow:
                        break
                elif sent and info.data[0] == -errno.ECHILD:
                    break
        ptrace(PTRACE_DETACH)
        return True
    finally:
        deadline.cancel()


def session_processes(session):
    """Return pid -> (parent, command line) for one test runner's session."""
    found = {}
    for path in Path("/proc").glob("[0-9]*"):
        try:
            fields = (path / "stat").read_text().rpartition(")")[2].split()
            if int(fields[3]) == session:
                found[int(path.name)] = (int(fields[1]), (path / "cmdline").read_bytes().replace(b"\0", b" ").decode())
        except OSError:
            pass
    return found


def find_child(session, parent, marker):
    found = [pid for pid, (ppid, command) in session_processes(session).items()
             if ppid == parent and marker in command]
    assert len(found) == 1, f"expected one child matching {marker!r}, found {found}"
    return found[0]


def pending_term(pid):
    fields = dict(line.split(":\t") for line in Path(f"/proc/{pid}/status").read_text().splitlines()
                  if ":\t" in line)
    return (int(fields["SigPnd"], 16) | int(fields["ShdPnd"], 16)) & 1 << (signal.SIGTERM - 1)


def terminate_runner_for_leg(runner, leg_pid):
    runner.terminate()
    # The leg is stopped, so the signal the parent forwards stays pending until it is let go.
    deadline = time.monotonic() + TIMEOUT
    while not pending_term(leg_pid):
        assert time.monotonic() < deadline, "parent did not forward TERM to the leg"
        time.sleep(0.005)


def lost_wait_cases(directory):
    """A child reaped by a wait that TERM interrupts is never waited for again."""
    adopt_children()
    failures = []
    # (case, held wait, child, its command line, leg.json name)
    for case, hold, marker, name in (
        ("lost-helper", "row", '"event":"closed"', None),
        ("lost-receiver", "row", "sleep 60", "receiver"),
        ("lost-relay", "row", "--port", "relay"),
        ("lost-host", "row", "--stub-wait", "host"),
        ("lost-leg", "row", "rigid3d-runner-selftest.sh", None),
        ("lost-judge", "judge", "sleep 60", None),
    ):
        out = directory / case
        os.environ["RIGID3D_TEST_HOLD"] = hold
        runner = start_runner("commands", out, "live")
        del os.environ["RIGID3D_TEST_HOLD"]
        parent_case = case in ("lost-leg", "lost-judge")
        try:
            assert select.select([runner.stdout], [], [], TIMEOUT)[0], "runner did not reach the wait"
            for line in runner.stdout:
                print(line, end="")
                if line.startswith(f"holding {hold}"):
                    break
            else:
                raise AssertionError("runner ended without reaching the wait")
            if parent_case:
                shell = runner.pid
                child = find_child(runner.pid, shell, marker)
            else:
                shell = find_child(runner.pid, runner.pid, "rigid3d-runner-selftest.sh")
                child = find_child(runner.pid, shell, marker)

            def release():
                if case in ("lost-helper", "lost-leg"):
                    # The awaited rows arrive, so the helper, then the leg, end by themselves.
                    with (out / "live/host/host.jsonl").open("a") as rows:
                        rows.write('{"event":"closed","ok":true}\n' * 3 + '{"event":"drained","ok":true}\n')
                    if case == "lost-leg":
                        (out / "release-host").touch()
                else:
                    os.kill(child, signal.SIGKILL)

            send = runner.terminate if parent_case else lambda: terminate_runner_for_leg(runner, shell)
            waited_again = signal_as_wait_returns(shell, child, release, send, follow=parent_case)
            started = time.monotonic()
            output, _ = runner.communicate(timeout=5)
            print(f"{case}: {output}runner exit {runner.returncode} in {time.monotonic() - started:.3f} s "
                  f"after TERM as wait returned child {child}")
            displays = () if case == "lost-judge" else ("host", "receiver")
            record = assert_cleanup(out, "live", runner, displays, require_record=case != "lost-judge")
            assert runner.returncode == 130, "wrong interrupted parent status"
            if parent_case:
                assert waited_again, "state not reached: the parent had recorded the child's exit"
                print(f"{case}: the parent waited again for the reaped child, and the kernel had none")
            else:
                codes = record["exit_codes"]
                if name:
                    assert codes[name] is None, f"lost {name} status recorded as {codes[name]}"
                noted = f"exit status of {name or 'helper'} child {child} was lost"
                assert noted in output, "state not reached or not reported"
                for other, status in codes.items():
                    expected = {name: None, "runner": 143, "driver": 0}.get(other, 143)
                    assert status == expected, f"{other} exit {status}, expected {expected}"
                print(f"{case}: exit_codes {json.dumps(codes)}")
            print(f"pass real runner cleanup after {case}")
        except subprocess.TimeoutExpired:
            failures.append(f"{case}: cleanup still blocked 5 s after TERM")
            print(f"fail {failures[-1]}")
            for pid, (ppid, command) in sorted(session_processes(runner.pid).items()):
                wchan = Path(f"/proc/{pid}/wchan")
                print(f"  pid {pid} ppid {ppid} wchan {wchan.read_text() if wchan.exists() else '-'} :: {command[-120:]}")
            print(f"  reaped child {child} still in /proc: {Path(f'/proc/{child}').exists()}")
        except AssertionError as error:
            failures.append(f"{case}: {error}")
            print(f"fail {failures[-1]}")
        finally:
            cleanup_runner(runner)
            runner.stdout.close()
    assert not failures, "\n".join(failures)


def window_cases(directory):
    adopt_children()
    failures = []
    for window, leg, displays in (
        ("host", "live", ("host",)), ("receiver", "live", ("host", "receiver")),
        ("receiver2", "direct", ("host", "receiver")), ("relay", "live", ("host", "receiver")),
        ("driver", "live", ("host", "receiver")), ("driver2", "direct", ("host", "receiver")),
        ("parent", "live", ("host",)), ("exit", "live", ("host", "receiver")),
        ("empty-secret", "live", ()), ("private", "live", ()),
    ):
        for sig in (signal.SIGTERM, signal.SIGINT):
            for group in (False, True):
                name = f"{window}-{sig.name}-{'group' if group else 'main'}"
                out = directory / name
                os.environ["RIGID3D_TEST_WINDOW"] = window
                runner = start_runner("commands", out, leg)
                os.environ.pop("RIGID3D_TEST_WINDOW", None)
                try:
                    await_line(runner, f"window {window} ")
                    if group:
                        os.killpg(runner.pid, sig)
                    else:
                        runner.send_signal(sig)
                    runner.wait(timeout=5)
                    record = assert_cleanup(out, leg, runner, displays, require_children=bool(displays))
                    assert runner.returncode == 130, "wrong interrupted parent status"
                    allowed = (130, 143) if group and sig == signal.SIGINT else (143,)
                    assert record["exit_codes"]["runner"] in allowed, "wrong interrupted leg status"
                    print(f"pass {name}: recorded leg exit {record['exit_codes']['runner']}")
                except (AssertionError, subprocess.TimeoutExpired) as error:
                    failures.append(f"{name}: {error}")
                    print(f"fail {name}: {error}")
                finally:
                    cleanup_runner(runner)
                    output, _ = runner.communicate()
                    print(output, end="")
    assert not failures, "\n".join(failures)


def offset_cases(directory):
    adopt_children()
    failures = []
    for leg_name in ("live", "direct"):
        os.environ["RIGID3D_TEST_WINDOW"] = "offset"
        baseline = directory / f"{leg_name}-baseline"
        started = time.monotonic()
        runner = start_runner("commands", baseline, leg_name)
        try:
            runner.communicate(timeout=10)
            duration = time.monotonic() - started
            assert runner.returncode == 0, "normal stub run failed"
            assert_cleanup(baseline, leg_name, runner, ("host", "receiver"))
        finally:
            cleanup_runner(runner)
        print(f"{leg_name}: normal end at {duration:.6f} s")
        for index in range(40):
            # One signal per run, evenly spaced across the reference run's duration.
            offset = duration * index / 40
            name = f"{leg_name}-{index:02d}"
            out = directory / name
            started = time.monotonic()
            runner = start_runner("commands", out, leg_name)
            try:
                time.sleep(max(0, started + offset - time.monotonic()))
                if runner.poll() is None:
                    try:
                        os.killpg(runner.pid, signal.SIGTERM)
                        print(f"{name}: TERM at {time.monotonic() - started:.6f} s (target {offset:.6f} s)")
                    except ProcessLookupError:
                        print(f"{name}: process exited at signal delivery")
                else:
                    print(f"{name}: normal end before target {offset:.6f} s")
                runner.wait(timeout=5)
                leg = out / leg_name
                if not leg.exists():
                    print(f"{name}: no leg directory; " + ("traps installed before interruption"
                          if (out / "traps-installed").exists() else "interrupted before recorded trap installation"))
                    # The subreaper can adopt an exited setup command if TERM arrives
                    # before the runner has installed its traps. Reap only zombies,
                    # never live processes or any child of a started leg.
                    assert not (out / "children").exists(), "child launched before evidence directory"
                    while True:
                        try:
                            pid, _ = os.waitpid(-runner.pid, os.WNOHANG)
                        except ChildProcessError:
                            break
                        if pid == 0:
                            break
                        print(f"{name}: reaped exited setup child {pid}")
                displays = tuple(display for display in ("host", "receiver")
                                 if (leg / f"{display}-display").is_dir())
                assert_cleanup(out, leg_name, runner, displays,
                               require_record=leg.exists(), require_children=False)
                print(f"pass {name}: runner exit {runner.returncode}")
            except (AssertionError, subprocess.TimeoutExpired) as error:
                failures.append(f"{name}: {error}")
                print(f"fail {name}: {error}")
            finally:
                cleanup_runner(runner)
                output, _ = runner.communicate()
                print(output, end="")
        os.environ.pop("RIGID3D_TEST_WINDOW", None)
    assert not failures, "\n".join(failures)


if __name__ == "__main__":
    if sys.argv[1] == "--stub-wait":
        stub_wait(Path(sys.argv[2]))
        sys.exit(0)
    if sys.argv[1] == "--port":
        stub_relay(sys.argv[1:])
        sys.exit(0)
    if sys.argv[1] == "--stub-driver":
        sys.exit(stub_driver(sys.argv[2:]))
    directory = Path(sys.argv[1])
    cases = {"wait": wait_cases, "interrupt": interrupt_case, "retry": retry_cases, "start": start_cases, "real": real_runner_cases,
             "signals": signal_cases, "commands": command_cases, "active": active_cleanup_cases,
             "held": held_wait_cases, "lost": lost_wait_cases, "windows": window_cases,
             "offsets": offset_cases, "cleanup": cleanup_failure_cases,
             "deadline": deadline_cases, "staged": staged_cases, "repeated": repeated_cases}
    for name in sys.argv[2:] or (name for name in cases if name != "offsets"):
        cases[name](directory / name)

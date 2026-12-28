#!/usr/bin/env python3
"""Exercise the real waiter and leg loop without a game or display."""

import builtins
import concurrent.futures
import ctypes
import errno
import fcntl
import hashlib
import http.server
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
import socket
import subprocess
import sys
import termios
import threading
import time
import types


HERE = Path(__file__).parent
# Only ends a hung case: right ones take many times longer when a loaded machine runs them together.
# A limit that a case is about, and one that a case expects to expire, is a number at its place.
TIMEOUT = 60
# How long a process stands in for one that never ends: as long as a suite may last, so that none
# ends by itself while a case looks.
STAND_IN = 300
os.environ["RIGID3D_TEST_TIMEOUT"], os.environ["RIGID3D_TEST_STAND_IN"] = str(TIMEOUT), str(STAND_IN)
# The case of each thread that runs one, for the report of a suite that is stopped.
RUNNING = {}
PR_SET_CHILD_SUBREAPER = 36
PTRACE_SYSCALL, PTRACE_DETACH, PTRACE_SEIZE, PTRACE_INTERRUPT = 24, 17, 0x4206, 0x4207
PTRACE_GET_SYSCALL_INFO, PTRACE_O_TRACESYSGOOD, PTRACE_EVENT_STOP = 0x420E, 1, 128
WAIT4 = {"x86_64": 61, "aarch64": 260}
ALL_CHILDREN = 0x40000000  # __WALL


class SyscallInfo(ctypes.Structure):
    # entry: data is the number and six arguments; exit: data[0] is the return value.
    _fields_ = [("op", ctypes.c_uint8), ("pad", ctypes.c_uint8 * 3), ("arch", ctypes.c_uint32),
                ("instruction", ctypes.c_uint64), ("stack", ctypes.c_uint64), ("data", ctypes.c_int64 * 7)]


def begin(name):
    """Name a case as it starts: a stopped suite has no other word of it."""
    RUNNING[threading.get_ident()] = name
    print(f"case {name} started", flush=True)


def pooled(name, case, *arguments, **settings):
    """A case in a pool's thread, which runs nothing once it has ended."""
    begin(name)
    try:
        return case(*arguments, **settings)
    finally:
        RUNNING.pop(threading.get_ident(), None)


def descendants():
    parents = {}
    for path in Path("/proc").glob("[0-9]*"):
        try:
            # As bytes: a process name need not be text.
            parents[int(path.name)] = int((path / "stat").read_bytes().rpartition(b")")[2].split()[1])
        except OSError:
            pass
    found, added = set(), {os.getpid()}
    while added:
        added = {pid for pid, parent in parents.items() if parent in added} - found
        found |= added
    return found


def stop_suite(*_):
    """The run stops a suite at its limit: name what runs, leave no process behind and exit.

    This process is a subreaper, so what a launcher left behind is still below it.
    """
    subprocess.Popen = None  # No case thread starts another process.
    try:
        sys.stdout.flush()
    except (OSError, RuntimeError):  # The reader is gone, or the signal interrupted a print.
        pass
    os.write(1, f"\nstopped while running: {', '.join(list(RUNNING.values()))}\n".encode())
    deadline = time.monotonic() + 10
    while (found := descendants()) and time.monotonic() < deadline:
        for pid in found:
            try:
                os.kill(pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        try:
            while os.waitpid(-1, os.WNOHANG)[0]:
                pass
        except ChildProcessError:
            pass
    os._exit(124)


def waiter(directory, pid):
    observations = directory / "observations.jsonl"
    observations.write_text('{"event":"ready","seq":1}\n')
    started = time.monotonic()
    try:
        result = subprocess.run(
            [sys.executable, "-B", str(HERE / "rigid3d-wait.py"), str(observations),
             "--end-after-ready", "--pid", str(pid), "--timeout", "10"],
            capture_output=True, text=True, timeout=30,
        )
    except subprocess.TimeoutExpired:
        # The limit covers the start of the interpreter and the waiter's own deadline of 10 s.
        raise AssertionError("receiver-stop waiter did not end within 30 s") from None
    print(f"waiter exit {result.returncode} in {time.monotonic() - started:.3f} s: "
          f"{result.stdout}{result.stderr}", end="")
    return result


def pidfd_cases(directory):
    """A reaped group leader and a live thread can both give EINVAL."""
    runner = HERE.parent / "run-rigid3d.sh"
    record = directory / "final.jsonl"
    ready = {"event": "ready", "seq": 1}
    record.write_text(json.dumps(ready) + "\n")
    wait = [sys.executable, "-B", HERE / "rigid3d-wait.py", record, "--timeout", "1", "--pid"]
    # Give marked() the listing and owner from just before the leader exited.
    # The pidfd open and any later lookup see the real process table.
    listing = """
import os, sys
pid = sys.argv[1]
stat = os.stat
def owner(path):
    assert path == f"/proc/{pid}"
    os.stat = stat
    return stat("/proc/self")
os.listdir = lambda path: [pid]
os.stat = owner
exec(sys.stdin.read())
"""
    commands = [
        ("pidfd_wait", ["bash", "-c", 'source "$1"; wait_python=/usr/bin/python3; pidfd_wait "$2" 1',
                        "bash", runner]),
        ("wait-exit", [sys.executable, "-B", HERE / "wait-exit.py", "1"]),
        ("rigid3d-wait", wait),
        ("marked", ["bash", "-c", 'source "$1"; rigid3d_sweep=("$2" -B -c "$3"); sweep_marked "$4"',
                    "bash", HERE / "rigid3d-legs.sh", sys.executable, listing]),
    ]
    failures = []

    def check(name, command, status, message="", expect_ready=False):
        begin(name)
        result = subprocess.run(command, text=True, capture_output=True, timeout=TIMEOUT)
        output_ok = not result.stdout
        if expect_ready:
            output_ok = result.stdout and json.loads(result.stdout) == ready
        error_ok = message in result.stderr if message else not result.stderr
        if result.returncode != status or not output_ok or not error_ok:
            failures.append(f"{name}: exit {result.returncode}, stdout {result.stdout!r}\n{result.stderr}")
            print(f"fail {failures[-1]}")
        else:
            print(f"pass {name}")

    sleeper = ["sleep", str(STAND_IN)]
    leader = subprocess.Popen(sleeper, process_group=0)
    try:
        member = subprocess.Popen(sleeper, process_group=leader.pid)
    finally:
        leader.kill()
        leader.wait()
    try:
        for name, command in commands:
            check(f"{name}-reaped-leader", [*command, str(leader.pid)], 0,
                  expect_ready=name == "rigid3d-wait")
        check("rigid3d-wait-reaped-before-record", [*wait, str(leader.pid), "--count", "2"],
              2, "process exited before observation")
        assert os.getpgid(member.pid) == leader.pid
    finally:
        member.kill()
        member.wait()

    done = threading.Event()
    thread = threading.Thread(target=done.wait)
    thread.start()
    try:
        for name, command in commands:
            check(f"{name}-live-thread", [*command, str(thread.native_id)], 1,
                  f"OSError: [Errno {errno.EINVAL}]")
    finally:
        done.set()
        thread.join()
    assert not failures, "\n".join(failures)


def wait_cases(directory):
    directory.mkdir()
    begin("waiter-exited-child")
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

    begin("waiter-live-child")
    child = subprocess.Popen([sys.executable, "-c", "import signal; signal.pause()"])
    try:
        result = waiter(directory, child.pid)
        assert result.returncode == 0 and json.loads(result.stdout)["event"] == "ready", (
            "receiver-stop waiter did not return the complete picture"
        )
        # 30 s: the TERM that the waiter sent ends the child in time.
        assert child.wait(timeout=30) == -signal.SIGTERM, "waiter did not terminate the stopped child"
    finally:
        if child.returncode is None:
            child.kill()
            child.wait()
    print("pass receiver-stop waiter ends a live child after ready")
    pidfd_cases(directory)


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
        begin(f"deadline-{name}")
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
    begin("interrupt")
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
        status = runner.wait(timeout=30)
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
        begin(f"retry-{mode}")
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
        begin(f"start-{name}")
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


def default_signals():
    """An ignored signal is inherited, and a shell that starts with one ignored cannot trap it."""
    for number in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM):
        if signal.getsignal(number) == signal.SIG_IGN:
            signal.signal(number, signal.SIG_DFL)


def adopt_children():
    libc = ctypes.CDLL(None, use_errno=True)
    assert libc.prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) == 0, "cannot become a child subreaper"


def start_runner(mode, out, *args, env=None, stderr=subprocess.STDOUT):
    return subprocess.Popen(
        ["bash", str(HERE / "rigid3d-runner-selftest.sh"), mode, str(out), *args],
        stdout=subprocess.PIPE, stderr=stderr, text=True, start_new_session=True, env=env,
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


def await_line(runner, prefix, limit=TIMEOUT):
    assert select.select([runner.stdout], [], [], limit)[0], f"runner did not reach {prefix}"
    line = runner.stdout.readline().strip()
    assert line.startswith(prefix), f"expected {prefix}, got {line}"
    print(line)
    return line


def release_teardown(out):
    """Let a held first teardown go on. A case that signals there does so after the signal is sent."""
    (out / "teardown-release").touch()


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
    begin(out.name)
    runner = start_runner(mode, out)
    try:
        if first_signal:
            await_line(runner, "ready for TERM")
            if group:
                os.killpg(runner.pid, first_signal)
            else:
                runner.send_signal(first_signal)
        if teardown_signal:
            # After a first signal, 30 s: the runner reaches its teardown in time.
            await_line(runner, "first teardown ", 30 if first_signal else TIMEOUT)
            if mode == "double":
                os.killpg(runner.pid, teardown_signal)
            else:
                runner.send_signal(teardown_signal)
            release_teardown(out)
        # After a signal the limit is the case's: the runner ends in time.
        output, _ = runner.communicate(timeout=5 if first_signal or teardown_signal else TIMEOUT)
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
    begin("staged")
    runner = start_runner("commands", out, "pose", env={**os.environ, "RIGID3D_TEST_SOURCE": "1"})
    try:
        output, _ = runner.communicate(timeout=TIMEOUT)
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
        begin(f"repeated-{'-'.join(legs)}")
        result = subprocess.run(
            ["bash", "-c", 'source "$1"; shift; prepare_run "$@"', "bash", str(HERE.parent / "run-rigid3d.sh"),
             missing, missing, str(out), *legs],
            capture_output=True, text=True, timeout=TIMEOUT,
            env={**os.environ, "RIGID3D_CAMERA_POSE": "1,0,0,0,0,0"},
        )
        print(f"legs {' '.join(legs)}: {result.stderr}final result={result.returncode}")
        assert result.returncode == 2 and result.stderr == message + "\n", f"expected status 2 and {message!r}"
        assert not out.exists(), "a refused run wrote its output folder"
    print("pass real runner refuses a repeated leg before it checks or writes anything")


def camera_cases(directory):
    """The real prepare_run refuses the pose leg without a moved camera that the host accepts."""
    out = HERE.parents[2] / "artifacts" / f"rigid3d-selftest-camera-{os.getpid()}"
    missing = str(directory / "no-binary")
    refusal = ("rigid3d: the pose leg needs RIGID3D_CAMERA_POSE: six comma-separated numbers, "
               "at most 8,8,8,180,89,180 either way, not all zero\n")
    # A run that passes the camera check stops at the next one, which has the same status 2.
    passed = f"missing executable: {missing}\n"
    refused = (
        None, "", "0,0,0,0,0,0", "-0,0.0,0e0,+0,.0,0.", "1,0,0,0,0", "1,0,0,0,0,0,0", "1,,0,0,0,0",
        "a,0,0,0,0,0", " 1,0,0,0,0,0", "1,0,0,0,0,0\n", "0x1,0,0,0,0,0", "1_0,0,0,0,0,0", "e1,0,0,0,0,0",
        "nan,0,0,0,0,0", "inf,0,0,0,0,0", "1e999,0,0,0,0,0", "8.5,0,0,0,0,0", "0,-8.5,0,0,0,0",
        "0,0,9,0,0,0", "0,0,0,181,0,0", "0,0,0,0,90,0", "0,0,0,0,0,-181",
        # Numbers the host reads differently: 12 and 9, then the ordinary camera, then not a number.
        "1.2e,0,0,0,0,0", "0.9e,0,0,0,0,0", "0000000000000000001,0,0,0,0,0", "0.000000000000000001,0,0,0,0,0",
        "0.00000000000000000001,0,0,0,0,0", "1,0e400,0,0,0,0",
    )
    # The host reads 5 from each of the last two.
    accepted = ("1,0,0,0,0,0", "0,0,0,0,0,-0.001", "-8,8,-8,180,-89,-180", ".5,1.,+2e0,1e,3E+,0",
                ".5e+,0,0,0,0,0", "0.5e-,0,0,0,0,0")
    cases = [(value, legs, refusal) for value in refused for legs in (("direct", "pose"), ())]
    cases += [(value, ("pose",), passed) for value in accepted]
    cases += [(value, ("direct", "live"), passed) for value in (None, "", "0,0,0,0,0,0", "not a camera")]
    failures = []
    for value, legs, message in cases:
        begin(f"camera {value!r} {' '.join(legs) or 'default'}")
        env = {key: text for key, text in os.environ.items() if key != "RIGID3D_CAMERA_POSE"}
        if value is not None:
            env["RIGID3D_CAMERA_POSE"] = value
        result = subprocess.run(
            ["bash", "-c", 'source "$1"; shift; prepare_run "$@"', "bash", str(HERE.parent / "run-rigid3d.sh"),
             missing, missing, str(out), *legs],
            capture_output=True, text=True, timeout=TIMEOUT, env=env,
        )
        if result.returncode != 2 or result.stderr != message or out.exists():
            failures.append(f"camera {value!r}, legs {' '.join(legs) or 'default'}: status {result.returncode}, "
                            f"output {out.exists()}, {result.stderr!r}")
    assert not failures, "\n".join(failures)
    print(f"pass real runner checks the pose leg's camera before it writes anything ({len(cases)} runs)")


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


def hangup_case(out, mode, target, at, runner_status, leg_status):
    """One HUP to the group, the runner or the leg, at the leg's wait or inside its cleanup."""
    runner = start_runner(mode, out)
    try:
        leg_pid = int(await_line(runner, "ready for TERM").split()[-1]) if mode in ("term", "double") else None
        if mode == "double":
            runner.terminate()
        if at == "cleanup":
            # In "double" after a TERM, 30 s: the runner reaches its teardown in time.
            leg_pid = int(await_line(runner, "first teardown ", 30 if mode == "double" else TIMEOUT).split()[-1])
        if target == "group":
            os.killpg(runner.pid, signal.SIGHUP)
        else:
            os.kill(runner.pid if target == "runner" else leg_pid, signal.SIGHUP)
        if at == "cleanup":
            release_teardown(out)
        output, _ = runner.communicate(timeout=5)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        record = assert_cleanup(out, "pose", runner, ("host", "receiver"))
        assert runner.returncode == runner_status, f"runner exit {runner.returncode}, expected {runner_status}"
        recorded = record["exit_codes"]["runner"]
        assert recorded == leg_status, f"recorded leg exit {recorded}, expected {leg_status}"
        if target == "leg":
            assert f"pose: runner exit {leg_status}" in output, "the loop did not report the leg"
        assert (out / "pose/manifest.sha256").is_file(), "no manifest"
        print(f"pass real runner cleanup after {out.name}")
    finally:
        cleanup_runner(runner)


def hangup_judge_case(out, target):
    """A HUP during the judge stage ends the run nonzero and leaves no judge behind."""
    runner = start_runner("commands", out, "live", env={**os.environ, "RIGID3D_TEST_HOLD": "judge"})
    try:
        for line in runner.stdout:
            print(line, end="")
            if line.startswith("holding judge"):
                break
        else:
            raise AssertionError("runner ended without reaching the judge")
        judge = int((out / "children").read_text().split()[-1])
        if target == "group":
            os.killpg(runner.pid, signal.SIGHUP)
        else:
            os.kill(runner.pid if target == "runner" else judge, signal.SIGHUP)
        output, _ = runner.communicate(timeout=5)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        assert_cleanup(out, "live", runner, (), require_record=False)
        expected = 1 if target == "judge" else 129
        assert runner.returncode == expected, f"runner exit {runner.returncode}, expected {expected}"
        if target == "judge":
            assert "live: checker exit 129" in output, "the judge's status was not reported"
        print(f"pass real runner cleanup after {out.name}")
    finally:
        cleanup_runner(runner)


def hangup_terminal_case(out, kind):
    """The output is gone when the HUP arrives, and cleanup still writes to it."""
    out.mkdir(parents=True)
    release_teardown(out)  # No signal is sent inside the teardown.
    if kind == "pipe":
        runner = start_runner("double", out)
        try:
            await_line(runner, "ready for TERM")
            runner.stdout.close()
            os.killpg(runner.pid, signal.SIGHUP)
            runner.wait(timeout=5)
            record = assert_cleanup(out, "pose", runner, ("host", "receiver"))
        finally:
            cleanup_runner(runner)
    else:
        # The runner leads a session whose controlling terminal closes, so the kernel sends the HUP.
        master, slave = os.openpty()
        runner = subprocess.Popen(
            ["bash", str(HERE / "rigid3d-runner-selftest.sh"), "double", str(out)],
            stdin=slave, stdout=slave, stderr=slave, start_new_session=True,
            preexec_fn=lambda: fcntl.ioctl(0, termios.TIOCSCTTY, 0),
        )
        try:
            os.close(slave)
            seen = b""
            while b"ready for TERM" not in seen:
                assert select.select([master], [], [], TIMEOUT)[0], f"runner did not reach its wait: {seen!r}"
                seen += os.read(master, 4096)
            os.close(master)
            master = None
            runner.wait(timeout=5)
            record = assert_cleanup(out, "pose", runner, ("host", "receiver"))
        finally:
            if master is not None:
                os.close(master)
            cleanup_runner(runner)
    assert runner.returncode == 129, f"runner exit {runner.returncode}, expected 129"
    recorded = record["exit_codes"]["runner"]
    assert recorded == 129, f"recorded leg exit {recorded}, expected 129"
    print(f"pass real runner cleanup after {out.name}")


def hangup_gone_judge_case(out):
    """A HUP during the judge stage with the output gone still ends the run with 129."""
    runner = start_runner("commands", out, "live", env={**os.environ, "RIGID3D_TEST_HOLD": "judge"})
    try:
        for line in runner.stdout:
            print(line, end="")
            if line.startswith("holding judge"):
                break
        else:
            raise AssertionError("runner ended without reaching the judge")
        runner.stdout.close()
        os.killpg(runner.pid, signal.SIGHUP)
        runner.wait(timeout=5)
        assert_cleanup(out, "live", runner, (), require_record=False)
        assert runner.returncode == 129, f"runner exit {runner.returncode}, expected 129"
        print(f"pass real runner cleanup after {out.name}")
    finally:
        cleanup_runner(runner)


def lost_stderr_case(out, fault):
    """The reader of stderr is gone before cleanup, which tears the displays down.

    The teardown's closing message is then no failed teardown, and a compositor that survives
    still fails the leg.
    """
    env = {**os.environ, "RIGID3D_TEST_FAULT": fault}
    survivor = None
    if fault:
        survivor = subprocess.Popen(["sleep", str(STAND_IN)])
        env["RIGID3D_TEST_SURVIVOR_PID"] = str(survivor.pid)
    reader, writer = os.pipe()
    os.close(reader)
    runner = start_runner("commands", out, "pose", env=env, stderr=writer)
    os.close(writer)
    try:
        # A surviving compositor is waited for through the whole of gs_teardown's deadline.
        output, _ = runner.communicate(timeout=TIMEOUT)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        status = 1 if fault else 0
        assert runner.returncode == status, f"runner exit {runner.returncode}, expected {status}"
        record = json.loads((out / "pose/leg.json").read_text())
        assert record["exit_codes"]["runner"] == status, f"recorded {record['exit_codes']['runner']}"
        if fault:
            assert (out / "pose/receiver-display/gamescope.pid").is_file(), "the teardown did not fail"
        else:
            assert_cleanup(out, "pose", runner, ("host", "receiver"))
        print(f"pass real runner cleanup after {out.name}")
    finally:
        cleanup_runner(runner)
        if survivor:
            survivor.kill()
            survivor.wait()


def hangup_cases(directory):
    adopt_children()
    cases = []
    for target, status in (("group", 129), ("runner", 129), ("leg", 1)):
        cases += [(f"wait-{target}-{repeat}", hangup_case, ("term", target, "wait", status, 129))
                  for repeat in range(1, 6 if target != "leg" else 3)]
    # A HUP inside cleanup is ignored by the leg, which keeps the status it was ending with.
    cases += [(f"teardown-{target}", hangup_case, ("teardown", target, "cleanup", status, 1))
              for target, status in (("group", 129), ("runner", 129), ("leg", 1))]
    # After TERM the loop is ending already, and a HUP does not change that.
    cases.append(("double-group", hangup_case, ("double", "group", "cleanup", 130, 143)))
    cases += [(f"judge-{target}", hangup_judge_case, (target,)) for target in ("group", "runner", "judge")]
    cases += [(f"gone-{kind}", hangup_terminal_case, (kind,)) for kind in ("pipe", "pty")]
    cases.append(("gone-judge", hangup_gone_judge_case, ()))
    cases += [("lost-stderr", lost_stderr_case, ("",)),
              ("lost-stderr-survivor", lost_stderr_case, ("teardown-receiver",))]
    failures = []
    for name, case, arguments in cases:
        begin(name)
        try:
            case(directory / name, *arguments)
        except (AssertionError, subprocess.TimeoutExpired) as error:
            failures.append(f"{name}: {error}")
            print(f"fail {failures[-1]}")
    assert not failures, "\n".join(failures)


def identity_record_case(directory):
    """The real prepare_run records the identity, and each part of it is then compared."""
    tree = directory / "tree"
    scripts = tree / "render-stream/scripts"
    shutil.copytree(HERE.parent, scripts, ignore=shutil.ignore_patterns("__pycache__"))
    libraries = {"extension": tree / "render-stream/capture/build/render_stream_capture.gdextension",
                 "capture": tree / "render-stream/capture/build/librender_stream_capture.so",
                 "receiver": tree / "render-stream/receiver/ext/build/librs_core_ext.so"}
    for name, path in libraries.items():
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(name + "\n")
    (tree / ".gitignore").write_text("build/\nartifacts/\n.local/\n")
    for command in (["init", "-q"], ["add", "-A"]):
        subprocess.run(["git", "-C", str(tree), *command], check=True)
    for name in ("release", "editor"):
        (directory / name).write_text("")
        (directory / name).chmod(0o755)
    # The fake engines answer with the pinned hashes.
    text = (scripts / "run-rigid3d.sh").read_text()
    pinned = {name: re.search(rf"{name}_hash=([0-9a-f]{{64}})", text)[1] for name in ("release", "editor")}
    probe = r'''
set -euo pipefail
source "$1/render-stream/scripts/run-rigid3d.sh"
sha256sum() {
	case "${*: -1}" in
		"$TEST_DIR/release") echo "$TEST_RELEASE -" ;;
		"$TEST_DIR/editor") echo "$TEST_EDITOR -" ;;
		*) command sha256sum "$@" ;;
	esac
}
if [[ "$2" == lost ]]; then mv -- "$1/render-stream/scripts/README.md" "$TEST_DIR/kept"; fi
prepare_run "$TEST_DIR/release" "$TEST_DIR/editor" "$1/artifacts/$2" live
echo "recorded $source_hash $capture_hash $receiver_hash ${start_identity[3]}"
report() { echo "$1=$(identity_changes 2>/dev/null)"; }
report unchanged
for file in "$capture_library" "$receiver_library" "$extension" "$1/render-stream/scripts/README.md"; do
	cp -- "$file" "$TEST_DIR/kept"
	echo x >>"$file"
	report "edit-${file##*/}"
	rm -- "$file"
	report "lose-${file##*/}"
	cp -- "$TEST_DIR/kept" "$file"
done
chmod +x "$1/render-stream/scripts/README.md"
report mode
'''
    env = {**os.environ, "TEST_DIR": str(directory), "TEST_RELEASE": pinned["release"],
           "TEST_EDITOR": pinned["editor"]}
    env.pop("RS_DISPLAY_MODE", None)

    def run(name):
        return subprocess.run(["bash", "-c", probe, "bash", str(tree), name], capture_output=True, text=True,
                              timeout=TIMEOUT, env=env)

    result = run("run")
    print(f"identity record: {result.stdout}{result.stderr}final result={result.returncode}")
    assert result.returncode == 0, "prepare_run failed in the staged tree"
    lines = result.stdout.splitlines()
    recorded = lines[0].split()[1:]
    assert all(re.fullmatch("[0-9a-f]{64}", value) for value in recorded), f"not four hashes: {recorded}"
    assert recorded[1:] == [hashlib.sha256(f"{name}\n".encode()).hexdigest()
                            for name in ("capture", "receiver", "extension")], "a hash is not its file's"
    expected = ["unchanged="]
    for file, part in (("librender_stream_capture.so", "capture"), ("librs_core_ext.so", "receiver"),
                       ("render_stream_capture.gdextension", "extension"), ("README.md", "source")):
        expected += [f"edit-{file}={part}", f"lose-{file}={part}"]
    expected.append("mode=source")
    assert lines[1:] == expected, f"wrong changes: {lines[1:]}, expected {expected}"
    result = run("lost")
    # What could not be hashed is named first.
    assert result.returncode == 2 and result.stderr.endswith("\nrigid3d: cannot hash the source or the built libraries\n"), (
        f"a run started without a source hash: {result.returncode} {result.stderr!r}")
    print("pass real runner records and compares the source and library hashes")


def identity_leg_case(out, change, legs, mode="commands", env=None, runner_status=1, expected=()):
    """expected: (leg, status, changed parts, refused) for each leg that ran or was refused."""
    env = {**os.environ, "RIGID3D_TEST_CHANGE": change, **(env or {})}
    runner = start_runner(mode, out, *([legs] if mode == "commands" else []), env=env)
    try:
        if mode == "term":
            await_line(runner, "ready for TERM")
            runner.terminate()
        # After the TERM of mode "term", 10 s: the runner ends in time.
        output, _ = runner.communicate(timeout=10 if mode == "term" else TIMEOUT)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        start = (out / "start-identity").read_text().split()
        assert runner.returncode == runner_status, f"runner exit {runner.returncode}, expected {runner_status}"
        for leg, status, changed, refused in expected:
            record = assert_cleanup(out, leg, runner, () if refused else ("host", "receiver"))
            assert record["exit_codes"]["runner"] == status, (
                f"{leg} status {record['exit_codes']['runner']}, expected {status}")
            assert record.get("changed_during_run", []) == changed, (
                f"{leg} changes {record.get('changed_during_run')}, expected {changed}")
            assert ("changed_during_run" in record) == bool(changed), f"{leg} has the key without a change"
            assert [record[key] for key in ("source_sha256", "capture_sha256", "receiver_sha256")] == start[:3], (
                f"{leg} does not keep the hashes of the start")
            assert (f"rigid3d: {leg}: changed during the run: {' '.join(changed)}" in output) == bool(changed), (
                f"{leg}: wrong message")
            if refused:
                assert record["commands"] == {} and not (out / leg / "host-display").exists(), f"{leg} ran"
                assert f"rigid3d: {leg} not run: " in output, f"{leg}: no refusal message"
        assert not (out / "attempts").exists(), "a changed leg was retried"
        print(f"pass real runner identity {out.name}")
    finally:
        cleanup_runner(runner)


def identity_judge_case(out, legs, judged, kept, runner_status=1, messages=(), env=None):
    env = {**os.environ, "RIGID3D_TEST_JUDGE": legs, **(env or {})}
    runner = start_runner("commands", out, "pose", env=env)
    try:
        interrupted, seen = "RIGID3D_TEST_INTERRUPT" in env, b""
        if interrupted:
            # Read the descriptor itself, so that communicate() misses nothing of what follows.
            limit = time.monotonic() + TIMEOUT
            while b"judge sends TERM\n" not in seen:
                assert select.select([runner.stdout], [], [], max(0, limit - time.monotonic()))[0], (
                    "the judge did not send TERM")
                chunk = os.read(runner.stdout.fileno(), 65536)
                assert chunk, f"runner ended before the judge sent TERM: {seen.decode()}"
                seen += chunk
        # A judge that sends the runner TERM: 10 s from then, the runner stops it and ends in time.
        output, _ = runner.communicate(timeout=10 if interrupted else TIMEOUT)
        output = seen.decode() + output
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        assert runner.returncode == runner_status, f"runner exit {runner.returncode}, expected {runner_status}"
        path = out / "judged"
        ran = path.read_text().split() if path.exists() else []
        assert ran == judged, f"judged {ran}, expected {judged}"
        verdicts = sorted(path.parent.name for path in out.glob("*/check.json"))
        assert verdicts == sorted(kept), f"verdicts {verdicts}, expected {sorted(kept)}"
        passing = sorted(path.parent.name for path in out.glob("*/check.log") if "pass" in path.read_text())
        assert passing == sorted(kept), f"passing logs {passing}, expected {sorted(kept)}"
        for message in messages:
            assert message in output, f"no message {message!r}"
        print(f"pass real runner identity {out.name}")
    finally:
        cleanup_runner(runner)


def identity_gone_case(out, judged, kept, runner_status, env=None):
    """The reader of the output goes away, without a HUP, while a judge works."""
    env = {**os.environ, "RIGID3D_TEST_JUDGE": "live pose", "RIGID3D_TEST_AWAIT": "live", **(env or {})}
    runner = start_runner("commands", out, "pose", env=env)
    try:
        for line in runner.stdout:
            print(line, end="")
            if line.startswith("holding judge"):
                break
        else:
            raise AssertionError("runner ended without reaching the judge")
        runner.stdout.close()
        (out / "resume").touch()
        status = runner.wait(timeout=TIMEOUT)
        print(f"{out.name}: runner exit {status}")
        assert status == runner_status, f"runner exit {status}, expected {runner_status}"
        ran = (out / "judged").read_text().split()
        assert ran == judged, f"judged {ran}, expected {judged}"
        for name in ("check.json", "check.log"):
            found = sorted(path.parent.name for path in out.glob(f"*/{name}"))
            assert found == kept, f"{name} of {found}, expected {kept}"
        print(f"pass real runner identity {out.name}")
    finally:
        cleanup_runner(runner)


def identity_waited_case(out):
    """No process that takes the hashes is left when the runner ends."""
    runner = start_runner("commands", out, "pose", env={**os.environ, "RIGID3D_TEST_SLOW_IDENTITY": "1"})
    try:
        output, _ = runner.communicate(timeout=TIMEOUT)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        assert_cleanup(out, "pose", runner, ("host", "receiver"))
        assert runner.returncode == 0, "the leg failed"
        print(f"pass real runner identity {out.name}")
    finally:
        cleanup_runner(runner)


def identity_cases(directory):
    adopt_children()
    directory.mkdir()
    cases = [("record", identity_record_case, {}), ("waited", identity_waited_case, {})]
    cases.append(("unchanged", identity_leg_case, dict(
        change="none:launch", legs="pose", runner_status=0, expected=[("pose", 0, [], False)])))
    # During the leg, and after all of its processes have ended.
    for when in ("launch", "release"):
        cases += [(f"{part}-{when}", identity_leg_case, dict(
            change=f"{part}:{when}", legs="pose", expected=[("pose", 1, [part], False)]))
            for part in ("source", "capture", "receiver", "extension")]
    cases += [(f"lost-{part}", identity_leg_case, dict(
        change=f"lost-{part}:release", legs="pose", expected=[("pose", 1, [part], False)]))
        for part in ("capture", "source")]
    cases.append(("later-leg", identity_leg_case, dict(
        change="source:release", legs="pose no-send",
        expected=[("pose", 1, ["source"], False), ("no-send", 1, ["source"], True)])))
    cases.append(("retry", identity_leg_case, dict(
        change="source:launch", legs="late-ack-end", env={"RIGID3D_TEST_INCONCLUSIVE": "1"},
        expected=[("late-ack-end", 1, ["source"], False)])))
    cases.append(("term", identity_leg_case, dict(
        change="source:launch", legs="pose", mode="term", runner_status=130,
        expected=[("pose", 143, ["source"], False)])))
    legs = "live direct pose"
    changed = "its record says that the build or source changed"
    moved = "changed since the run started: source"
    cases += [(f"judge-{name}", identity_judge_case, arguments) for name, arguments in (
        ("unchanged", dict(legs=legs, judged=legs.split(), kept=legs.split(), runner_status=0)),
        ("between", dict(legs=legs, judged=["live"], kept=["live"], env={"RIGID3D_TEST_BETWEEN": "live"},
                         messages=[f"direct: not judged: {moved}", f"pose: not judged: {moved}"])),
        ("undone", dict(legs=legs, judged=["live"], kept=["live"],
                        env={"RIGID3D_TEST_BETWEEN": "live", "RIGID3D_TEST_UNDO": "direct"},
                        messages=[f"pose: not judged: {moved}"])),
        ("during", dict(legs=legs, judged=["live", "direct"], kept=["live"], env={"RIGID3D_TEST_DURING": "direct"},
                        messages=["direct: verdict removed: changed while the judge ran: source",
                                  f"pose: not judged: {moved}"])),
        ("during-last", dict(legs=legs, judged=legs.split(), kept=["live", "direct"],
                             env={"RIGID3D_TEST_DURING": "pose"})),
        ("changed-live", dict(legs=legs, judged=["pose"], kept=["pose"], env={"RIGID3D_TEST_CHANGED": "live"},
                              messages=[f"live: not judged: {changed}",
                                        "direct: not judged: the record of live, its reference, says"])),
        ("changed-direct", dict(legs=legs, judged=["live", "pose"], kept=["live", "pose"],
                                env={"RIGID3D_TEST_CHANGED": "direct"}, messages=[f"direct: not judged: {changed}"])),
        ("interrupted", dict(legs=legs, judged=["live"], kept=[], runner_status=130,
                             env={"RIGID3D_TEST_INTERRUPT": "live"})),
    )]
    cases.append(("gone-during", identity_gone_case, dict(
        judged=["live"], kept=[], runner_status=1, env={"RIGID3D_TEST_DURING": "live"})))
    cases.append(("gone-unchanged", identity_gone_case, dict(
        judged=["live", "pose"], kept=["live", "pose"], runner_status=0)))
    failures = []
    for name, case, arguments in cases:
        begin(name)
        try:
            if case is identity_record_case:
                (directory / name).mkdir()
            case(directory / name, **arguments)
        except (AssertionError, subprocess.TimeoutExpired, FileNotFoundError) as error:
            failures.append(f"{name}: {error}")
            print(f"fail {failures[-1]}")
    assert not failures, "\n".join(failures)


def process_state(pid, ticks):
    """The state letter of the process with this identity, or None when it is gone."""
    try:
        fields = Path(f"/proc/{pid}/stat").read_text().rpartition(")")[2].split()
    except (FileNotFoundError, ProcessLookupError):
        return None
    return fields[0] if fields[19] == ticks else None


def process_ticks(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rpartition(")")[2].split()[19]
    except FileNotFoundError:
        return None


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
    begin(name)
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
        survivor = subprocess.Popen(["sleep", str(STAND_IN)])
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
        # After the signal the base is 30 s: the runner ends in time.
        base = 30 if attempt == "signal" else TIMEOUT
        limit = base + (40 if shell_job or helper else 30 if fault.startswith("teardown-") else 0)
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
            # 30 s: the TERM that the runner's teardown sent ends it in time.
            code = survivor.wait(timeout=30)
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
        RUNNING.pop(threading.get_ident(), None)


def helper_status_cases():
    """A deadline has the requested status whether or not its message can be written."""
    script = 'source "$1"; wait_python=/usr/bin/python3; pidfd_wait "$2" 0.2 "${@:3}"'
    failures = []
    child = subprocess.Popen(["sleep", str(STAND_IN)])
    try:
        for requested, expected in ((["75"], 75), ([], 1)):
            for stderr, redirect in (("writable", ""), ("/dev/full", " 2>/dev/full"),
                                     ("closed", " 2>&-")):
                # 30 s: the helper's own deadline of 0.2 s ends the wait in time.
                result = subprocess.run(
                    ["bash", "-c", script + redirect, "bash", str(HERE.parent / "run-rigid3d.sh"),
                     str(child.pid), *requested],
                    capture_output=True, text=True, timeout=30)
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
        statuses = pool.submit(pooled, "helper-status", helper_status_cases)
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


def import_leftover_case(out, kind, runner_status, says, sweep="", survives=True):
    """What the host's import leaves running: ended by the leg's mark, named, or left alone."""
    env = {**os.environ, "RIGID3D_TEST_IMPORT": kind, "RIGID3D_TEST_SWEEP": sweep}
    runner = start_runner("commands", out, "pose", env=env)
    try:
        output, _ = runner.communicate(timeout=TIMEOUT)
        reap_ended(runner.pid)
        stays = int((out / "stays").read_text())
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        assert runner.returncode == runner_status, f"runner exit {runner.returncode}, expected {runner_status}"
        recorded = json.loads((out / "pose/leg.json").read_text())["exit_codes"]["runner"]
        assert recorded == runner_status, f"leg exit {recorded}, expected {runner_status}"
        # An ended one can be a zombie that this test has yet to collect.
        running = process_state(stays, process_ticks(stays)) not in (None, "Z")
        assert running == survives, f"left running: {running}"
        if not says:
            assert "cleanup failed" not in output and "ended process" not in output, "unexpected report"
        for text in says:
            assert text.format(stays) in output, f"missing message: {text.format(stays)}"
        if sweep == "watched":
            note = (out / "search-args").read_text().split()[2:]
            assert note and (str(stays) in note) == (kind == "before"), f"the leg's note: {len(note)} processes"
        print(f"pass {out.name}")
    finally:
        if (out / "stays").exists():
            try:
                os.kill(int((out / "stays").read_text()), signal.SIGKILL)
            except ProcessLookupError:
                pass
        cleanup_runner(runner)


def gone_stderr_runner(out, legs, env):
    """A whole synthetic run whose stderr has no reader: its status, output and records."""
    reader, writer = os.pipe()
    os.close(reader)
    runner = start_runner("commands", out, legs, env={**env, "RIGID3D_TEST_MESSAGES": "1"}, stderr=writer)
    os.close(writer)
    try:
        output, _ = runner.communicate(timeout=TIMEOUT)
        reap_ended(runner.pid)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        records = {}
        for leg in legs.split():
            record = out / leg / "leg.json"
            records[leg] = json.loads(record.read_text())["exit_codes"]["runner"] if record.is_file() else None
        private = list((out / "staging/.local").iterdir())
        # A run that ended before its first launch has none.
        launched = out / "launched-ignores"
        lines = launched.read_text().splitlines() if launched.is_file() else []
        ignored = [int(line.split()[1], 16) >> (signal.SIGPIPE - 1) & 1 for line in lines]
        return runner.returncode, output, records, private, ignored
    finally:
        cleanup_runner(runner)


def gone_stderr_legs_case(out):
    """Every leg runs and reports as with a reader, and what it starts does not ignore PIPE."""
    env = {**os.environ, "RIGID3D_TEST_INCONCLUSIVE": "1"}
    status, output, records, private, ignored = gone_stderr_runner(out, "late-ack-end pose", env)
    assert status == 0, f"runner exit {status}, expected 0"
    assert records == {"late-ack-end": 0, "pose": 0}, f"leg exits {records}"
    assert "late-ack-end: runner exit 0" in output and "pose: runner exit 0" in output, "a leg was not reported"
    assert (out / "attempts/late-ack-end-1").is_dir(), "the measured retry did not happen"
    assert not private and not (out / "quiet-held").exists(), "cleanup missing"
    assert ignored and not any(ignored), f"started programs ignore PIPE: {ignored}"
    print(f"pass {out.name}")


def gone_stderr_late_child_case(out):
    """A child that outlives the last deadline and then ends does not stop cleanup."""
    env = {**os.environ, "RIGID3D_TEST_FAULT": "survivor-child", "RIGID3D_TEST_CHILD": "lingering",
           "RIGID3D_TEST_INCONCLUSIVE": "1"}
    try:
        status, output, records, private, _ = gone_stderr_runner(out, "late-ack-end", env)
        assert status == 1 and records == {"late-ack-end": 1}, f"runner exit {status}, leg exits {records}"
        assert "late-ack-end: runner exit 1" in output, "the leg was not reported"
        assert not private and not (out / "quiet-held").exists(), "cleanup missing"
        assert (out / "late-ack-end/manifest.sha256").is_file(), "no manifest"
        for display in ("host-display", "receiver-display"):
            assert (out / "late-ack-end" / display / "cleaned").is_file(), f"{display} not torn down"
        print(f"pass {out.name}")
    finally:
        for pid, ticks in shell_survivors(out):
            end_survivor(pid, ticks)


def gone_stderr_loop_case(out, settings, status, lines):
    """The leg loop's own messages decide no status, here with legs that do nothing."""
    out.mkdir(parents=True)
    script = ('set -euo pipefail; source "$1"; out="$2"; legs=(late-ack-end pose); '
              'run_leg() { :; }; manifest() { :; }; ' + settings + '; run_rigid3d_legs; exit "$result"')
    reader, writer = os.pipe()
    os.close(reader)
    try:
        result = subprocess.run(["bash", "-c", script, "bash", str(HERE / "rigid3d-legs.sh"), str(out)],
                                stdout=subprocess.PIPE, stderr=writer, text=True, timeout=TIMEOUT)
    finally:
        os.close(writer)
    assert result.returncode == status, f"status {result.returncode}, expected {status}"
    assert result.stdout.splitlines() == lines, f"reported {result.stdout!r}"
    print(f"pass {out.name}")


def tie_case(out, order):
    """An unreadable process of the leg shell's own start tick is the leg's unless it was there before."""
    out.mkdir(parents=True)
    ready = out / "ready"
    unreadable = [sys.executable, "-B", "-c", "import ctypes, pathlib, sys, time\n"
                  "assert ctypes.CDLL(None).prctl(4, 0, 0, 0, 0) == 0  # PR_SET_DUMPABLE\n"
                  "pathlib.Path(sys.argv[1]).touch()\ntime.sleep(int(sys.argv[2]))", str(ready), str(STAND_IN)]
    roles = ("unreadable", "leg") if order == "before" else ("leg", "unreadable")
    started = {}

    def end_started():
        for process in started.values():
            process.kill()
            process.wait()
        started.clear()

    try:
        # A tick is 10 ms, so a few attempts give two processes the same one.
        for _ in range(200):
            end_started()
            ready.unlink(missing_ok=True)
            for role in roles:
                started[role] = subprocess.Popen(unreadable if role == "unreadable" else ["sleep", str(STAND_IN)])
                if role == "leg":
                    # What run_leg notes at its entry: the processes there once the leg's shell is.
                    note = [name for name in os.listdir("/proc") if name.isdigit()]
            if process_ticks(started["leg"].pid) == process_ticks(started["unreadable"].pid):
                break
        else:
            raise AssertionError("no two processes started in the same tick")
        stub_wait(ready)
        pid = started["unreadable"].pid
        assert (str(pid) in note) == (order == "before"), "the note does not show the order"
        result = subprocess.run(
            ["bash", "-c", 'source "$1"; shift; status=0; end_marked "$@"; exit "$status"', "bash",
             str(HERE.parent / "run-rigid3d.sh"), f"tie-{os.getpid()}-{order}", str(started["leg"].pid), *note],
            capture_output=True, text=True, timeout=TIMEOUT)
        print(f"{out.name}: {result.stderr}status {result.returncode}")
        named = f"cleanup failed: process {pid} of the leg's session cannot be read" in result.stderr
        expected = order == "after"
        assert named == expected and result.returncode == expected, f"named: {named}, status {result.returncode}"
        assert started["unreadable"].poll() is None, "an unreadable process was ended"
        print(f"pass {out.name}")
    finally:
        end_started()


def tie_cases(out):
    """One after the other: both use this session, so each search would find the other's process."""
    for order in ("before", "after"):
        tie_case(out.with_name(f"tie-{order}"), order)


def gone_stderr_reap_case(out):
    """reap has a killed child's status when the message about it is still to be written."""
    out.mkdir(parents=True)
    # A command substitution writes no message, so the child's is left for the wait in reap. All of
    # it is in one function, as in a leg: between top-level commands Bash would write it first.
    script = """source "$1"; trap ':' PIPE
    killed() {
        sleep "$RIGID3D_TEST_STAND_IN" & killed_pid=$!
        ignored="$(kill -KILL "$killed_pid"; sleep 0.3)"
        reap killed_pid killed_status
        echo "$killed_status"
    }
    killed"""
    reader, writer = os.pipe()
    os.close(reader)
    try:
        result = subprocess.run(["bash", "-c", script, "bash", str(HERE.parent / "run-rigid3d.sh")],
                                stdout=subprocess.PIPE, stderr=writer, text=True, timeout=TIMEOUT)
    finally:
        os.close(writer)
    assert result.returncode == 0 and result.stdout == "137\n", f"status {result.returncode}: {result.stdout!r}"
    print(f"pass {out.name}")


def relay_end_case(out, leg, relay, relay_status, retried=False, inconclusive=True, gone=False):
    """A relay ended by a signal fails the leg, also after it asked for a retry.

    With gone, stderr is a pipe without a reader.
    """
    env = {**os.environ, "RIGID3D_TEST_RELAY": relay}
    env.pop("RIGID3D_TEST_INCONCLUSIVE", None)
    if inconclusive:
        env["RIGID3D_TEST_INCONCLUSIVE"] = "1"
    if gone:
        reader, writer = os.pipe()
        os.close(reader)
        runner = start_runner("commands", out, leg, env=env, stderr=writer)
        os.close(writer)
    else:
        runner = start_runner("commands", out, leg, env=env)
    try:
        output, _ = runner.communicate(timeout=TIMEOUT)
        reap_ended(runner.pid)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        status = 0 if retried else 1
        assert runner.returncode == status, f"runner exit {runner.returncode}, expected {status}"
        assert (out / "attempts").exists() == retried, f"retried: {not retried}"
        first = out / "attempts" / f"{leg}-1" if retried else out / leg
        codes = json.loads((first / "leg.json").read_text())["exit_codes"]
        assert codes["relay"] == relay_status, f"relay exit {codes['relay']}, expected {relay_status}"
        assert codes["runner"] == (2 if retried else 1), f"leg exit {codes['runner']}"
        print(f"pass {out.name}")
    finally:
        cleanup_runner(runner)


def exponent_camera_case(out):
    """An exponent above 511 is refused: from 2^31 the host's integer reads another number."""
    missing = str(out / "no-binary")
    target = HERE.parents[2] / "artifacts" / f"rigid3d-selftest-exponent-{os.getpid()}"
    for value, accepted in (("1,1e-511,0,0,0,0", True), ("1,1e-512,0,0,0,0", False),
                            # The host reads 10 from the second number.
                            ("1,1e-4294967295,0,0,0,0", False), ("1,0e-4294967296,0,0,0,0", False)):
        result = subprocess.run(
            ["bash", "-c", 'source "$1"; shift; prepare_run "$@"', "bash", str(HERE.parent / "run-rigid3d.sh"),
             missing, missing, str(target), "pose"],
            capture_output=True, text=True, timeout=TIMEOUT, env={**os.environ, "RIGID3D_CAMERA_POSE": value})
        passed = f"missing executable: {missing}\n" == result.stderr
        assert result.returncode == 2 and passed == accepted and not target.exists(), (
            f"camera {value}: status {result.returncode}, {result.stderr!r}")
    print("pass camera exponent above 511 is refused")


def end_stand_in(record):
    """End the stand-in compositor of the recorded PID, which has a session of its own, if it is left."""
    if not record.exists():
        return
    pid = int(record.read_text())
    try:
        # Its whole command line, so that a PID that was taken again is left alone.
        if Path(f"/proc/{pid}/cmdline").read_bytes() != f"gamescope\0{STAND_IN}\0".encode():
            return
        os.kill(pid, signal.SIGKILL)
        os.waitpid(pid, 0)
    except (FileNotFoundError, ProcessLookupError, ChildProcessError):
        pass


def teardown_message_case(out):
    """The real gs_teardown's status is that of the teardown, whether its message can be written.

    "gone" calls it in the caller's own shell, with the default PIPE and a stderr without a reader.
    """
    script = """
    set -uo pipefail
    source "$1"
    [ "$3" != survivor ] || kill() { :; }
    setsid bash -c 'exec -a gamescope sleep "$RIGID3D_TEST_STAND_IN"' </dev/null >/dev/null 2>&1 &
    echo "$!" >"$2/gamescope.pid"
    echo "$!" >"$2/stand-in"
    until gs_proc_cmdline "$!" | grep -q '^gamescope'; do sleep 0.02; done
    gs_proc_start_ticks "$!" >"$2/gamescope.start-ticks"
    echo "$!"
    if [ "$4" = - ]; then
        gs_teardown "$2"
    else
        (gs_teardown "$2") 2>"$4"
    fi
    echo "$?"
    builtin kill -KILL "$!" 2>/dev/null || true
    """
    cases = [("unwritten", "success", "/dev/full", 0), ("written", "success", None, 0),
             ("survivor-unwritten", "survivor", "/dev/full", 1), ("survivor-written", "survivor", None, 1),
             ("gone", "success", "-", 0)]
    for name, kind, sink, expected in cases:
        folder = out / name
        folder.mkdir(parents=True)
        message = folder / "stderr"
        reader, writer = os.pipe()
        os.close(reader)
        try:
            result = subprocess.run(
                ["bash", "-c", script, "bash", str(HERE / "gamescope.sh"), str(folder), kind, sink or str(message)],
                stdout=subprocess.PIPE, stderr=writer, text=True, timeout=TIMEOUT)
        finally:
            os.close(writer)
            end_stand_in(folder / "stand-in")
        words = result.stdout.split()
        assert len(words) == 2, f"{name}: the caller ended with {result.returncode}"
        pid, status = words
        assert int(status) == expected, f"{name}: gs_teardown status {status}, expected {expected}"
        assert (folder / "gamescope.pid").exists() == (kind == "survivor"), f"{name}: record"
        if not sink:
            wanted = "torn down compositor" if kind == "success" else "survived teardown"
            assert wanted in message.read_text(), f"{name}: {message.read_text()!r}"
    print("pass teardown status does not depend on its message")


def leftover_cases(directory):
    """Old faults of the runner: the camera's exponent, a gone stderr, what an import leaves and a
    relay that a signal ends."""
    adopt_children()
    ended = "ended process {}, which outlived its launcher"
    unreadable = "cleanup failed: process {} of the leg's session cannot be read"
    cases = [(f"import-{name}", import_leftover_case, settings) for name, settings in (
        ("left", ("left", 0, (ended,), "", False)),
        ("survivor", ("left", 1, ("cleanup failed: process {} of a launch survived SIGKILL",), "stuck")),
        ("unreadable", ("unreadable", 1, (unreadable,))),
        ("other-session", ("other-session", 0, ())),
        ("before-leg", ("before", 0, ())),
        ("zombie", ("zombie", 0, (ended,), "", False)),
    )]
    cases += [(f"relay-{name}", relay_end_case, arguments) for name, arguments in (
        ("killed-after-retry", ("late-ack-end", "SIGKILL:after-retry", 137)),
        ("termed-after-retry", ("late-ack-end", "SIGTERM:after-retry", 143)),
        ("own-retry", ("late-ack-end", "error:after-retry", 1, True)),
        ("killed-late-at-end", ("late-ack-end", "SIGKILL:at-end", 137, False, False)),
        ("killed-at-end", ("delay", "SIGKILL:at-end", 137, False, False)),
        ("gone-reader-in-wait", ("late-ack-end", "SIGKILL:in-wait", 137, False, True, True)),
    )]
    cases += [(f"note-{name}", import_leftover_case, (kind, status, says, "watched")) for name, kind, status, says in (
        ("before-leg", "before", 0, ()),
        ("of-leg", "unreadable", 1, (unreadable,)),
    )]
    cases += [("tie", tie_cases, ())]
    loop = ["late-ack-end: runner exit 2", "pose: runner exit 0"]
    # The first leg is killed while the loop waits for it, which the wait channel shows.
    killed = ("legs=(delay pose); RIGID3D_MIN_FREE_GB=0; run_leg() { [[ \"$1\" == delay ]] || return 0; "
              f"local limit=$((SECONDS + {TIMEOUT})); "
              "until [[ \"$(</proc/$$/wchan)\" == do_wait ]]; do ((SECONDS < limit)) || exit 3; "
              "sleep 0.01; done; kill -KILL \"$BASHPID\"; }")
    cases += [
        ("gone-stderr-legs", gone_stderr_legs_case, ()),
        ("gone-stderr-late-child", gone_stderr_late_child_case, ()),
        ("gone-stderr-no-probe", gone_stderr_loop_case, ("rigid3d_stall_probe=(false)", 1, loop)),
        ("gone-stderr-no-space", gone_stderr_loop_case, ("RIGID3D_MIN_FREE_GB=999999999", 2, [])),
        ("gone-stderr-killed-leg", gone_stderr_loop_case,
         (killed, 1, ["delay: runner exit 137", "pose: runner exit 0"])),
        ("gone-stderr-reap", gone_stderr_reap_case, ()),
        ("exponent", exponent_camera_case, ()),
        ("teardown-message", teardown_message_case, ()),
    ]
    directory.mkdir(parents=True, exist_ok=True)
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        running = {pool.submit(pooled, name, case, directory / name, *arguments): name
                   for name, case, arguments in cases}
        for future in concurrent.futures.as_completed(running):
            try:
                future.result()
            except (AssertionError, OSError, ValueError, subprocess.TimeoutExpired) as error:
                failures.append(f"{running[future]}: {error}")
                print(f"fail {failures[-1]}")
    assert not failures, "\n".join(failures)


def hang_case(directory):
    """The control of a stopped suite, outside its groups: a case that never ends, with a child in a
    session of its own and with a process whose launcher has ended."""
    begin("never-ends")
    quiet = dict(stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    child = subprocess.Popen(["sleep", str(STAND_IN)], start_new_session=True, **quiet)
    left = subprocess.run(["bash", "-c", 'setsid sleep "$1" >/dev/null 2>&1 & echo "$!"', "bash", str(STAND_IN)],
                          capture_output=True, text=True, timeout=TIMEOUT, check=True).stdout.strip()
    print(f"hang processes {child.pid} {left}", flush=True)
    signal.pause()


def stub_wait(marker):
    wait_for = runpy.run_path(str(HERE / "rigid3d-wait.py"))["wait_for"]
    wait_for(marker.parent, marker.exists, TIMEOUT)


def stub_record(name, argv):
    out = Path(os.environ["RIGID3D_TEST_OUT"])
    (out / f"actual-{name}").write_bytes(b"\0".join(os.fsencode(arg) for arg in argv) + b"\0")
    (out / f"pid-{name}").write_text(f"{os.getpid()}\n")
    (out / f"mark-{name}").write_text(os.environ.get("RIGID3D_PROCESS_MARK", ""))
    with (out / "children").open("a") as children:
        children.write(f"{os.getpid()}\n")


def stub_relay(args):
    stub_record("relay", ["python3", "-B", __file__, *args])
    start = Path(args[args.index("--start-file") + 1])
    if os.environ.get("RIGID3D_TEST_RELAY") == "withheld-port":
        def end(*_):
            # Cleanup must outlast what is left of the port wait's ten seconds.
            time.sleep(2)
            sys.exit(143)

        signal.signal(signal.SIGTERM, end)
        print(2, end="", flush=True)
        os.write(9, b"relay port withheld\n")
        signal.pause()
        return
    print(2, flush=True)
    stub_wait(start)
    if "--hold" in args:
        Path(args[args.index("--out") + 1]).write_text('{"ordinal":1,"t_us":1,"event":"hold"}\n')
    if "--late-ack" in args:
        out = Path(os.environ["RIGID3D_TEST_OUT"])
        if os.environ.get("RIGID3D_TEST_INCONCLUSIVE") and not (out / "attempts").exists():
            observations = Path(args[args.index("--observations") + 1])
            (observations / "retry-fill-wire-bytes.txt").write_text("16392\n")
        if os.environ.get("RIGID3D_TEST_RELAY", "").endswith(":in-wait"):
            await_leg_wait()
            end_relay("in-wait")
        end_relay("after-retry")
        Path(args[args.index("--finish-file") + 1]).touch()
    else:
        stub_wait(start.parent / "finish")
    end_relay("at-end")


def await_leg_wait():
    """Until the leg's shell, the relay's parent, is in the wait for the helper that waits for the relay."""
    leg = os.getppid()
    wanted = [b"-", str(os.getpid()).encode(), b"60", b"1", b""]
    deadline = time.monotonic() + TIMEOUT
    while time.monotonic() < deadline:
        for child in Path(f"/proc/{leg}/task/{leg}/children").read_text().split():
            try:
                arguments = Path(f"/proc/{child}/cmdline").read_bytes().split(b"\0")
            except (FileNotFoundError, ProcessLookupError):
                continue
            if arguments[-5:] == wanted and Path(f"/proc/{leg}/wchan").read_text() == "do_wait":
                return
        time.sleep(0.01)
    raise AssertionError("the leg never waited for its relay")


def end_relay(at):
    """RIGID3D_TEST_RELAY, <how>:<at>: a signal or an error of its own ends the first relay there."""
    how, _, when = os.environ.get("RIGID3D_TEST_RELAY", "").partition(":")
    if when != at or (Path(os.environ["RIGID3D_TEST_OUT"]) / "attempts").exists():
        return
    if how == "error":
        sys.exit(1)
    os.kill(os.getpid(), getattr(signal, how))


def stub_left_child(folder, kind, credential):
    """What a launcher started, which stays until something ends it."""
    folder = Path(folder)
    if kind == "deaf":
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
    elif kind == "late":
        def write_and_end(*_):
            (folder / "late.txt").write_text("written while it was ended\n")
            (folder / "leaked.txt").write_text(Path(credential).read_text())
            os._exit(0)

        signal.signal(signal.SIGTERM, write_and_end)
    (folder / f"left-{os.getpid()}").touch()
    time.sleep(STAND_IN)


def stub_launcher(kind, folder, credential):
    """Start a child, then stay ("deaf" also ignores TERM) or go on as a driver ("leaves")."""
    if kind == "deaf":
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
    child = subprocess.Popen(
        [sys.executable, "-B", __file__, "--stub-left-child", str(folder),
         os.environ.get("RIGID3D_TEST_LEFT", "plain"), credential],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    test_out = Path(os.environ["RIGID3D_TEST_OUT"])
    with (test_out / "children").open("a") as children:
        children.write(f"{child.pid}\n")
    stub_wait(folder / f"left-{child.pid}")
    (test_out / "launched").write_text(f"{os.getpid()} {child.pid}\n")
    os.write(9, b"launched\n")
    if kind != "leaves":
        time.sleep(STAND_IN)


def stub_search(*arguments):
    """The real search over a /proc where processes vanish, noting each listing."""
    listdir, opened, pidfd_open = os.listdir, builtins.open, os.pidfd_open
    shell, held = f"/proc/{os.getppid()}/environ", set()

    def listing(path):
        if path != "/proc":
            return listdir(path)
        with opened(Path(os.environ["RIGID3D_TEST_OUT"]) / "searches", "a") as searches:
            searches.write("search\n")
        return listdir(path) + ["999999999"]

    def hold(pid):
        held.add(f"/proc/{pid}/environ")
        return pidfd_open(pid)

    def environ(file, *args, **kwargs):
        if str(file).endswith("/environ"):
            assert str(file) in held, "a process was checked before its pidfd was held"
        if str(file) == shell:
            raise ProcessLookupError(errno.ESRCH, "gone")
        return opened(file, *args, **kwargs)

    program = sys.stdin.read()
    (Path(os.environ["RIGID3D_TEST_OUT"]) / "search-args").write_text(" ".join(arguments))
    os.listdir, os.pidfd_open, builtins.open = listing, hold, environ
    sys.argv = ["-", *arguments]
    exec(compile(program, "<search>", "exec"), {"__name__": "__main__"})


def stub_leave(kind):
    """The process of this kind leaves a child behind, which only the leg's mark can find."""
    if os.environ.get("RIGID3D_TEST_LEAVE") == kind:
        child = subprocess.Popen(["sleep", str(STAND_IN)], stdin=subprocess.DEVNULL,
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        (Path(os.environ["RIGID3D_TEST_OUT"]) / "leftover").write_text(f"{child.pid}\n")


def stub_reduce(args):
    """The real reduction, with the leftover of its kind."""
    stub_leave("reducer")
    sys.argv = [str(HERE / "rigid3d-probe.py"), "reduce", *args]
    runpy.run_path(sys.argv[0], run_name="__main__")


def stub_upstream(secret, leg_dir):
    """A host behind the real relay: the WebSocket upgrade and any resource."""
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(8)
    json_lines(Path(leg_dir) / "host/host.jsonl", [dict(event="selected", version=1, seq=11, stream_id="s")])
    live = Path(secret) / "evidence/live.json"
    live.with_suffix(".part").write_text(
        json.dumps(dict(status="listening", port=listener.getsockname()[1])) + "\n")
    live.with_suffix(".part").replace(live)

    def serve(client):
        with client:
            request = b""
            while not request.endswith(b"\r\n\r\n"):
                part = client.recv(1)
                if not part:
                    return
                request += part
            if b"upgrade: websocket" in request.lower():
                client.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n")
                while client.recv(4096):
                    pass
            else:
                client.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\nbody")

    while True:
        client, _ = listener.accept()
        threading.Thread(target=serve, args=(client,), daemon=True).start()


def stub_holder(port, credential, observations):
    """A receiver that opens the WebSocket through the relay and asks for the texture."""
    json_lines(Path(observations) / "observations.jsonl", [dict(event="policies")])
    token = Path(credential)
    live = socket.create_connection(("127.0.0.1", int(port)), TIMEOUT)
    live.sendall(b"GET /render-stream HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n\r\n")
    deadline = time.monotonic() + TIMEOUT
    while not token.exists():
        assert time.monotonic() < deadline, "no credential file"
        time.sleep(0.01)
    asking = socket.create_connection(("127.0.0.1", int(port)), TIMEOUT)
    asking.sendall(f"GET /resources/sha256/{TEXTURE} HTTP/1.1\r\nHost: localhost\r\n"
                   f"Authorization: Bearer {token.read_text().strip()}\r\n\r\n".encode())
    signal.pause()


def reap_ended(group):
    """Collect what has ended among a runner's orphans, so that only live ones remain."""
    try:
        while os.waitpid(-group, os.WNOHANG)[0]:
            pass
    except ChildProcessError:
        pass


def sweep_case(out, leg="pose", launcher=None, left="plain", sweep=None, act=None,
               runner_status=0, leg_status=0, driver=0, says=(), survives=False):
    env = {**os.environ, "RIGID3D_TEST_LAUNCHER": launcher or "", "RIGID3D_TEST_LEFT": left,
           "RIGID3D_TEST_SWEEP": sweep or ""}
    runner = start_runner("commands", out, leg, env=env)
    try:
        early = ""
        if launcher:
            for line in runner.stdout:
                early += line
                if line.startswith("launched"):
                    break
            else:
                raise AssertionError(f"runner ended without the launcher's child: {early}")
            launched, child = map(int, (out / "launched").read_text().split())
            if act == "terminate":
                runner.terminate()
            elif act == "kill-launcher":
                os.kill(launched, signal.SIGKILL)
        # After a signal (act), 20 s: the runner ends in time.
        output, _ = runner.communicate(timeout=20 if act else TIMEOUT)
        output = early + output
        reap_ended(runner.pid)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        if survives:
            assert Path(f"/proc/{child}").exists(), "the child did not survive the stubbed kill"
            record = json.loads((out / leg / "leg.json").read_text())
        else:
            record = assert_cleanup(out, leg, runner, ("host", "receiver"))
        assert runner.returncode == runner_status, f"runner exit {runner.returncode}, expected {runner_status}"
        codes = record["exit_codes"]
        assert codes["runner"] == leg_status, f"leg exit {codes['runner']}, expected {leg_status}"
        assert codes.get("driver") == driver, f"driver exit {codes.get('driver')}, expected {driver}"
        for text in says:
            text = text.format(child=child if launcher else None)
            assert text in output, f"missing message: {text}"
        if not says:
            assert "cleanup failed" not in output and "ended process" not in output, "unexpected report"
        if left == "late":
            entries = dict(reversed(line.split(maxsplit=1)) for line in
                           (out / leg / "manifest.sha256").read_text().splitlines())
            late = out / leg / "late.txt"
            assert entries.get("./late.txt") == hashlib.sha256(late.read_bytes()).hexdigest(), (
                "the manifest was written before the process was ended")
            assert not (out / leg / "leaked.txt").exists() and "./leaked.txt" not in entries, (
                "evidence was scrubbed before the process was ended")
        if sweep == "watched":
            searches = (out / "searches").read_text().split()
            assert searches == ["search"], f"a driver that ended by itself cost {len(searches)} searches"
        print(f"pass sweep {out.name}")
    finally:
        cleanup_runner(runner)


def sweep_judge_case(out, number, runner_status):
    """A judge and its child are gone, and no verdict stays; without number, the judge is killed."""
    env = {**os.environ, "RIGID3D_TEST_JUDGE": "live", "RIGID3D_TEST_HANG": "live",
           "RIGID3D_TEST_DEAF": "1" if number else ""}
    runner = start_runner("commands", out, "live", env=env)
    try:
        early = ""
        for line in runner.stdout:
            early += line
            if line.startswith("holding judge"):
                break
        else:
            raise AssertionError(f"runner ended without reaching the judge: {early}")
        judge, child = map(int, (out / "children").read_text().split())
        if number:
            runner.send_signal(number)
        else:
            os.kill(judge, signal.SIGKILL)
        # 20 s after the signal: the runner ends in time, also a judge that ignores signals.
        output, _ = runner.communicate(timeout=20)
        output = early + output
        reap_ended(runner.pid)
        print(f"{out.name}: {output}runner exit {runner.returncode}")
        assert runner.returncode == runner_status, f"runner exit {runner.returncode}, expected {runner_status}"
        remaining = [pid for pid in (judge, child) if Path(f"/proc/{pid}").exists()]
        assert not remaining, f"judge processes remain: {remaining}"
        assert not (out / "live/check.json").exists(), "a verdict remains"
        assert not (out / "live/check.log").exists(), "a log that reads as a verdict remains"
        assert f"ended process {child}," in output, "the judge's child was not found by its mark"
        print(f"pass sweep {out.name}")
    finally:
        cleanup_runner(runner)


def sweep_judge_gone_case(out, killed=False):
    """With the output gone, a message about the search must not stop the verdict's removal.

    The runner gets a HUP, or the judge is killed and the runner goes on without one.
    """
    env = {**os.environ, "RIGID3D_TEST_JUDGE": "live", "RIGID3D_TEST_HANG": "live",
           "RIGID3D_TEST_SWEEP": "broken"}
    runner = start_runner("commands", out, "live", env=env)
    try:
        for line in runner.stdout:
            if line.startswith("holding judge"):
                break
        else:
            raise AssertionError("runner ended without reaching the judge")
        runner.stdout.close()
        if killed:
            os.kill(int((out / "children").read_text().split()[0]), signal.SIGKILL)
        else:
            runner.send_signal(signal.SIGHUP)
        # 20 s after the signal: the runner ends in time.
        status = runner.wait(timeout=20)
        print(f"{out.name}: runner exit {status}")
        expected = 1 if killed else 129
        assert status == expected, f"runner exit {status}, expected {expected}"
        assert not (out / "live/check.json").exists(), "a verdict remains"
        assert not (out / "live/check.log").exists(), "a log that reads as a verdict remains"
        print(f"pass sweep {out.name}")
    finally:
        cleanup_runner(runner)


def sweep_cases(directory):
    adopt_children()
    ended = "ended process {child}, which outlived its launcher"
    cases = [(name, sweep_case, settings) for name, settings in (
        ("deaf-launcher", dict(launcher="deaf", act="terminate", runner_status=130, leg_status=143,
                               driver=137, says=(ended,))),
        ("killed-launcher", dict(launcher="stays", left="late", act="kill-launcher", runner_status=1,
                                 leg_status=1, driver=137,
                                 says=(ended, "credential found in evidence file: leaked.txt"))),
        ("deaf-child", dict(launcher="stays", left="deaf", act="terminate", runner_status=130,
                            leg_status=143, driver=143, says=(ended,))),
        ("left-behind", dict(launcher="leaves", says=(ended,))),
        ("survivor", dict(launcher="leaves", sweep="stuck", runner_status=1, leg_status=1, survives=True,
                          says=("cleanup failed: process {child} of a launch survived SIGKILL",))),
        ("no-search", dict(sweep="broken", runner_status=1, leg_status=1,
                           says=("cleanup failed: search for processes that outlived their launcher",))),
        ("one-search", dict(sweep="watched")),
        ("no-driver", dict(leg="unarmed-peer", sweep="broken", driver=None, runner_status=1, leg_status=1,
                           says=("cleanup failed: search for processes that outlived their launcher",))),
    )]
    cases += [(f"judge-{name}", sweep_judge_case, dict(number=number, runner_status=status))
              for name, number, status in (("int", signal.SIGINT, 130), ("term", signal.SIGTERM, 130),
                                           ("hup", signal.SIGHUP, 129), ("killed", None, 1))]
    cases.append(("judge-gone", sweep_judge_gone_case, {}))
    cases.append(("judge-gone-killed", sweep_judge_gone_case, dict(killed=True)))
    directory.mkdir(parents=True, exist_ok=True)
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
        running = {pool.submit(pooled, name, case, directory / name, **settings): name
                   for name, case, settings in cases}
        for future in concurrent.futures.as_completed(running):
            try:
                future.result()
            except (AssertionError, OSError, subprocess.TimeoutExpired) as error:
                failures.append(f"{running[future]}: {error}")
                print(f"fail {running[future]}: {error}")
    assert not failures, "\n".join(failures)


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
    refused = '{"event":"refused"}\n' if args[-1] == "delay" else ""
    out.write_text('{"event":"paused"}\n{"event":"stopped"}\n' + refused + '{"event":"complete"}\n')
    stub_leave(name)
    if os.environ.get("RIGID3D_TEST_LAUNCHER"):
        stub_launcher(os.environ["RIGID3D_TEST_LAUNCHER"], out.parent, args[args.index("--credential-file") + 1])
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
        begin(f"commands-{leg}")
        out = directory / leg
        if leg != leg_name:
            os.environ["RIGID3D_TEST_OBSERVER_FAILURE"] = "1"
        runner = start_runner("commands", out, leg_name)
        os.environ.pop("RIGID3D_TEST_OBSERVER_FAILURE", None)
        try:
            output, _ = runner.communicate(timeout=TIMEOUT)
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


MESH = "f3487c725a07bd4e117f55141140a15b08ffcbb7356365065d59f14cbf685417"
TEXTURE = "c5dc70c785c3bdadff313964190fb9fcdc00d47c51542b98e9fa90e8af86c6d3"
OTHER = "0" * 64


def log_row(frame, op, digest=None, http_status=None, **extra):
    """A row of the host's resource log, with fields the reduction must not copy."""
    return dict(frame=frame, t_us=frame * 1000, thread="main", op=op, id=7, rid="4294967296",
                reason="current", hash=digest, conn=1, http_status=http_status, **extra)


def json_lines(path, rows, mode="w"):
    with path.open(mode) as out:
        out.writelines(json.dumps(row) + "\n" for row in rows)


def read_lines(path):
    return [json.loads(line) for line in path.read_text().splitlines()]


def resource(ordinal, op, digest, frame, status=None):
    return dict(ordinal=ordinal, event="resource", op=op, hash=digest, frame=frame, status=status)


# The stub host's log, and what of it a leg may copy.
STUB_LOG = [
    log_row(68, "pin", MESH), log_row(69, "http-get", MESH, 200),
    log_row(70, "texture_2d_create", OTHER), log_row(71, "canvas_item_add_rect"),
    log_row(72, "texture_2d_create", TEXTURE, status="applied", source="test-credential"),
    log_row(72, "pin", TEXTURE), log_row(75, "http-get", TEXTURE, 200),
    log_row(90, "http-get", None, 204, method="OPTIONS"), log_row(100, "retire", TEXTURE),
]
STUB_REDUCED = [
    resource(1, "pin", MESH, 68), resource(2, "http-get", MESH, 69, 200),
    resource(3, "texture_2d_create", TEXTURE, 72), resource(4, "pin", TEXTURE, 72),
    resource(5, "http-get", TEXTURE, 75, 200), resource(6, "http-get", "", 90, 204),
    resource(7, "retire", TEXTURE, 100),
]


def stub_records(side, directory, secret=None):
    """Everything the material legs wait for, in the formats the real writers use."""
    if side == "receiver":
        ready = [dict(event="ready", seq=seq) for seq in range(1, 21)]
        waiting = [dict(event="waiting_frame", same=same) for same in [None] * 2 + [True] * 30]
        json_lines(directory / "observations.jsonl", [dict(event="policies"), *waiting, *ready])
        return
    retired = dict(event="state", cause="retire")
    # The sequence number differs from the version, so a wait has to read it.
    selected = [dict(event="selected", version=version, seq=version + 10, stream_id="s")
                for version in range(1, 6)]
    json_lines(directory / "host/host.jsonl",
               [*selected, *[dict(event="closed", ok=True)] * 4, dict(event="drained", ok=True),
                retired, *[dict(event="sample")] * 35])
    ack = dict(frame=141, t_us=1, event="ack", stream_id="s", receiver_t_us=1, ignored=None)
    json_lines(directory / "tap/live-1.jsonl",
               [dict(ack, seq=version + 10, stage=stage, credited=stage == "submitted")
                for version in range(1, 5) for stage in ("received", "submitted")])
    json_lines(Path(secret) / "evidence/resources.jsonl", STUB_LOG)


def stub_probe(args):
    stub_record("probe", ["python3", "-B", __file__, "probe", *args])
    stub_leave("probe")
    out = Path(os.environ["RIGID3D_TEST_OUT"])
    with (out / "trace").open("a") as trace:
        trace.write("probe\n")
    evidence = Path(args[args.index("--credential-file") + 1]).parent
    answers = [(TEXTURE, 404), (MESH, 200)]
    json_lines(Path(args[args.index("--out") + 1]),
               [dict(ordinal=i, event="probe", hash=digest, status=status)
                for i, (digest, status) in enumerate(answers, 1)])
    json_lines(evidence / "resources.jsonl",
               [log_row(120, "http-get", digest, status) for digest, status in answers], "a")


def material_trace(out, private, leg_dir):
    """The leg's recorded waits, control files and probe, with processes by name."""
    owners = {(out / f"pid-{name}").read_text().strip(): name
              for name in ("host", "receiver", "receiver2", "relay", "driver", "driver2")
              if (out / f"pid-{name}").exists()}

    def short(path):
        return path.replace(private, "<private>").replace(leg_dir, "<leg>")

    steps = []
    for line in (out / "trace").read_text().splitlines():
        kind, *fields = line.split("\x1f")
        if kind != "wait":
            steps.append((kind, *fields))
            continue
        path, *rest = fields
        options = {}
        args = iter(rest)
        for name in args:
            key = name.removeprefix("--").replace("-", "_")
            if name in ("--object", "--file", "--end-after-ready"):
                options[key] = True
                continue
            value = next(args)
            if name in ("--match", "--after"):
                options[key] = json.loads(value)
            else:
                options[key] = owners.get(value, value) if name == "--pid" else int(value)
        steps.append(("wait", short(path), options))
    return steps


def expected_trace(leg):
    """The plan's order of each material leg."""
    host, receiver = "<leg>/host/host.jsonl", "<leg>/receiver/observations.jsonl"
    second, log = "<leg>/receiver-2/observations.jsonl", "<private>/evidence/resources.jsonl"

    def wait(path, pid, match=None, **options):
        if match is not None:
            options["match"] = match
        return ("wait", path, dict(options, pid=pid))

    def touch(name):
        return ("touch", name)

    complete = wait("<leg>/driver.jsonl", "driver", {"event": "complete"})
    barrier = [touch("barrier"), wait(host, "host", {"event": "drained", "ok": True})]
    retired = {"op": "retire", "hash": TEXTURE}
    probes = [wait(log, "host", retired), ("probe",)] + [
        wait(log, "host", {"op": "http-get", "hash": digest, "http_status": status}, after=retired)
        for digest, status in ((TEXTURE, 404), (MESH, 200))]
    end = wait(receiver, "receiver", end_after_ready=True)
    hold = wait("<leg>/relay.jsonl", "relay", {"event": "hold"})

    def closed(count):
        return wait(host, "host", {"event": "closed", "ok": True}, count=count)

    def picture(version):
        return [wait(host, "host", {"event": "selected", "version": version}),
                wait(receiver, "receiver", {"event": "ready", "seq": version + 10})]

    def played(count):
        return [complete, closed(count), *barrier, *probes, end, touch("finish")]

    observed = [*picture(5), *barrier, touch("observed"), *probes, end, touch("finish")]

    state = {"event": "state", "cause": "retire"}
    steps = {
        "direct": lambda: played(4),
        "local-reference": lambda: [closed(4), *observed],
        "no-send": lambda: [complete, *barrier, touch("observed"), end, touch("finish")],
        "delay": lambda: [
            hold, wait(receiver, "receiver", {"event": "waiting_frame", "same": True}, count=30),
            wait("<leg>/driver.jsonl", "driver", {"event": "refused"}), touch("release"), *played(4)],
        "retire": lambda: [
            hold, touch("retire"), wait(host, "host", state),
            wait(host, "host", {"event": "sample"}, after=state, count=35), touch("release"), *played(1)],
        "late-join": lambda: [
            complete, closed(2), *barrier, end, wait(second, "receiver2", {"event": "policies"}),
            wait(second, "receiver2", {"event": "ready"}, count=10), touch("observed"),
            wait(second, "receiver2", end_after_ready=True), touch("finish")],
        # One advance per state, each after the credited acknowledgement of the state before.
        "pose": lambda: [
            step for version in range(1, 5) for step in (
                wait(host, "host", {"event": "selected", "version": version}),
                wait("<leg>/tap/live-1.jsonl", "host",
                     {"event": "ack", "stage": "submitted", "seq": version + 10, "credited": True}),
                touch("advance"))
        ] + observed,
    }[leg]()
    prologue = [
        wait("<private>/evidence/live.json", "host", {"status": "listening"}, object=True),
        wait("<private>/evidence/live-token", "host", file=True),
        wait("<private>/evidence/live-track-input-token", "host", file=True),
        wait(receiver, "receiver", {"event": "policies"}),
        touch("relay-start"),
    ]
    return prologue + steps


def material_leg_case(out, leg):
    relayed = leg in ("local-reference", "no-send", "delay", "retire")
    held = leg in ("delay", "retire")
    joins = leg == "late-join"
    probed = leg in ("direct", "local-reference", "delay", "retire", "pose")
    out.mkdir(parents=True)
    runner = start_runner("materials", out, leg)
    try:
        output, _ = runner.communicate(timeout=20)
        assert runner.returncode == 0, f"runner exit {runner.returncode}:\n{output}"
        record = assert_cleanup(out, leg, runner, ("host", "receiver"))
        leg_dir = out / leg
        actual = {path.name.removeprefix("actual-"): os.fsdecode(path.read_bytes()).rstrip("\0").split("\0")
                  for path in out.glob("actual-*")}
        names = {"host", "receiver", "driver"}
        names |= {"relay"} if relayed else set()
        names |= {"receiver2", "driver2"} if joins else set()
        names |= {"probe"} if probed else set()
        assert actual.keys() == names, f"launched {sorted(actual)}"
        private = str(Path(actual["host"][2]).parent)
        # Every process the leg started carried the leg's mark.
        marks = {path.name.removeprefix("mark-"): path.read_text() for path in out.glob("mark-*")}
        assert marks == dict.fromkeys(names, Path(private).name), f"marks {marks}"

        def redact(arg):
            return (arg.replace(private + "/evidence/live-track-input-token", "<input-credential-file>")
                    .replace(private + "/evidence/live-token", "<receiver-credential-file>")
                    .replace(private, "<private>"))

        assert record["commands"] == {name: [redact(a) for a in argv] for name, argv in actual.items()}, (
            "recorded commands differ from the launched ones")

        def short(name):
            return [redact(a).replace(str(leg_dir), "<leg>") for a in actual[name]]

        steps = material_trace(out, private, str(leg_dir))
        expected = expected_trace(leg)
        for index, pair in enumerate(zip(steps, expected)):
            assert pair[0] == pair[1], f"step {index}: {pair[0]}, expected {pair[1]}"
        assert len(steps) == len(expected), f"{len(steps)} steps, expected {len(expected)}"

        host = actual["host"]
        options = {"local-reference": ["--local-input"], "pose": ["--camera-pose=0,0,0,0,0,0"]}
        assert host[host.index("--") + 1:] == options.get(leg, []), f"host options {host}"
        for name in ("receiver", "receiver2") if joins else ("receiver",):
            assert actual[name][-1] == "--rigid3d=2", f"{name} options {actual[name]}"

        def environment(name):
            rows = (out / f"env-{name}").read_bytes().decode().rstrip("\0").split("\0")
            keys = [row.partition("=")[0] for row in rows]
            assert len(keys) == len(set(keys)), f"{name} environment repeats a name"
            return dict(row.partition("=")[::2] for row in rows)

        env = environment("host")
        for key, value in (("GRC_RIGID3D", "2"), ("GRC_RESOURCE_HINTS", "off"), ("GRC_HOOK_LOG", "on"),
                           ("GRC_STREAM_VERSION", "24"), ("GRC_LIVE_TRACKS", "input")):
            assert env.get(key) == value, f"host {key}={env.get(key)}"
        caches = []
        for name in ("receiver", "receiver2") if joins else ("receiver",):
            env = environment(name)
            assert env.get("RS_RECEIVER_FETCH_TIMEOUT_MS") == ("60000" if held else None), f"{name} deadline"
            assert env["RS_RECEIVER_URL"] == f"ws://127.0.0.1:{2 if relayed else 1}/render-stream"
            caches.append(env["RS_RECEIVER_CACHE_DIR"])
        assert len(set(caches)) == len(caches), "receivers share a cache folder"

        if relayed:
            relay = ["--port", "1", "--out", "<leg>/relay.jsonl", "--start-file",
                     "<private>/control/relay-start"]
            release = ["--release-file", "<private>/control/release"]
            if leg == "delay":
                relay += ["--hold", f"response:{TEXTURE}", *release, "--observations", "<leg>/receiver",
                          "--driver-log", "<leg>/driver.jsonl"]
            if leg == "retire":
                relay += ["--hold", f"request:{TEXTURE}", *release, "--host-log", "<leg>/host/host.jsonl"]
            assert short("relay")[3:] == [*relay, "--resources"], f"relay options {short('relay')}"

        plan = {"local-reference": "observe", "pose": "observe", "no-send": "no-send"}.get(leg, "clicks")
        drivers = [("driver", "<leg>/receiver", "<leg>/driver.jsonl", plan)]
        if joins:
            drivers.append(("driver2", "<leg>/receiver-2", "<leg>/receiver-2/observer-driver.jsonl", "observe"))
        for name, observations, log, mode in drivers:
            resume = [] if mode == "clicks" else ["--resume-file", "<private>/control/observed"]
            assert short(name)[5:] == [
                "--observations", observations, "--port", "1", "--credential-file",
                "<input-credential-file>", "--out", log, "--plan", mode, "--first-seq", "1", *resume,
                "--scene", "materials", "--leg", leg], f"{name} options {short(name)}"

        if probed:
            assert short("probe")[3:] == [
                "probe", "--port", "1", "--credential-file", "<receiver-credential-file>", "--out",
                "<leg>/probe.jsonl", TEXTURE, MESH], f"probe options {short('probe')}"
        assert (leg_dir / "probe.jsonl").exists() == probed, "probe record"
        reduced = list(STUB_REDUCED)
        if probed:
            reduced += [resource(8, "http-get", TEXTURE, 120, 404), resource(9, "http-get", MESH, 120, 200)]
        assert read_lines(leg_dir / "host-resources.jsonl") == reduced, "reduced host log differs"

        expected_options = dict(receiver_control="", filler_wire_bytes=None, scene="materials",
                                resource_hints="off")
        if held:
            expected_options["fetch_timeout_ms"] = 60000
        if leg == "pose":
            expected_options["camera_pose"] = "0,0,0,0,0,0"
        assert record["options"] == expected_options, f"leg.json options {record['options']}"
        codes = dict(host=0, receiver=143, driver=0, runner=0)
        codes.update(dict(relay=0) if relayed else {})
        codes.update(dict(receiver2=143, driver2=0) if joins else {})
        assert record["exit_codes"] == codes, f"exit codes {record['exit_codes']}"
        for path in leg_dir.rglob("*"):
            if path.is_file():
                data = path.read_bytes()
                assert not any(text in data for text in (b"test-credential", b"test-input-credential")), (
                    f"credential in {path.name}")

        root = HERE.parents[2]
        project = out / "staged-host"
        sources = {"project.godot": "rigid3d-materials", "materials.gd": "rigid3d-materials",
                   "materials.tscn": "rigid3d-materials", "rigid3d.gd": "rigid3d", "loader.gd": "rigid3d",
                   "adapter.gd": "rigid3d-adapter", "adapter_v2.gd": "rigid3d-adapter"}
        for name, fixture in sources.items():
            source = root / "render-stream/fixtures" / fixture / name
            assert (project / name).read_bytes() == source.read_bytes(), f"staged {name} is not {fixture}'s"
        assert not (project / "rigid3d.tscn").exists(), "version 1's scene staged"
        print(f"pass material leg {leg}: {len(steps)} ordered steps")
    finally:
        cleanup_runner(runner)


def material_bad_receiver_case(out, leg, receiver, key):
    out.mkdir(parents=True)
    runner = start_runner("materials", out, leg, env=dict(os.environ, RIGID3D_TEST_BAD_RECEIVER=receiver))
    try:
        output, _ = runner.communicate(timeout=20)
        record = assert_cleanup(out, leg, runner, ("host", "receiver"))
        assert record["exit_codes"][key] == 3, f"{key} exit {record['exit_codes'][key]}"
        assert runner.returncode != 0, f"leg passed with {key} exit 3:\n{output}"
        print(f"pass material leg {leg} fails when {key} ends with 3")
    finally:
        cleanup_runner(runner)


def material_argument_cases(directory):
    runner = HERE.parent / "run-rigid3d.sh"
    root = HERE.parents[2]
    out = root / "artifacts/rigid3d-selftest-never-created"
    materials = ["--scene", "materials"]
    paths = ["/bin/true", "/bin/true", str(out)]
    pose = "the pose leg, which is among the default legs, needs RIGID3D_CAMERA_POSE"
    takes = "rigid3d: --scene takes materials, before the binaries"
    env = {key: value for key, value in os.environ.items() if key != "RIGID3D_CAMERA_POSE"}

    def refusal(*args, camera=None):
        result = subprocess.run(["bash", str(runner), *args], capture_output=True, text=True, timeout=TIMEOUT,
                                env=env if camera is None else {**env, "RIGID3D_CAMERA_POSE": camera})
        assert result.returncode == 2, f"{args}: exit {result.returncode}: {result.stderr}"
        return result.stderr.splitlines()

    def usage(lines):
        return len(lines) == 2 and lines[0].startswith("usage: ") and lines[1] == pose and "--scene" not in lines[0]

    # Version 1 refuses as it did, with its own usage and no word of another scene.
    assert usage(refusal()), refusal()
    for leg in ("retire", "late-join"):
        assert refusal(*paths, leg) == [f"unknown rigid3d leg: {leg}"]
    # The option without a value, with an unknown one, and after or between the paths.
    for args in (["--scene"], ["--scene", "other", *paths, "direct"]):
        lines = refusal(*args)
        assert lines[0] == takes and usage(lines[1:]), f"{args}: {lines}"
    assert refusal(*paths, "--scene", "materials") == ["unknown rigid3d leg: --scene"]
    assert usage(refusal("/bin/true", "--scene", "materials", "/bin/true", str(out)))
    assert usage(refusal(*materials, *materials, *paths))
    for leg in ("fault-none", "live"):
        assert refusal(*materials, *paths, leg) == [f"unknown rigid3d leg: {leg}"]
    # A known leg gets as far as the binaries' digests.
    for leg in ("direct", "local-reference", "no-send", "delay", "retire", "late-join", "pose"):
        lines = refusal(*materials, *paths, leg, camera="1,0,0,0,0,0")
        assert lines[0].startswith("wrong binary hash"), f"{leg}: {lines}"
    # The pose leg is among materials' default legs too.
    for args in ([*paths, "pose"], paths):
        lines = refusal(*materials, *args)
        assert len(lines) == 1 and "the pose leg needs RIGID3D_CAMERA_POSE" in lines[0], f"{args}: {lines}"
    assert not out.exists(), "argument case created an output folder"
    print("pass material arguments: the scene option, leg names and version 1's usage")
    for name, scene in (("version1", []), ("materials", materials)):
        out = directory / f"judge-{name}"
        out.mkdir(parents=True)
        result = subprocess.run(
            ["bash", str(HERE / "rigid3d-runner-selftest.sh"), "judge", str(out), *scene],
            capture_output=True, text=True, timeout=TIMEOUT)
        assert result.returncode == 0, f"{name} judge: {result.stdout}{result.stderr}"
        for leg in ("direct", "delay"):
            command = (out / leg / "check.log").read_text().split("\n")[:-1]
            assert command == ["checks", "check", *scene, leg, str(out / leg)], f"{name} judge: {command}"
    print("pass material judge command, and version 1's unchanged")


def material_probe_cases(directory):
    directory.mkdir(parents=True)
    script = HERE / "rigid3d-probe.py"
    requests = []

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def do_GET(self):
            requests.append((self.path, self.headers["Authorization"], self.client_address))
            status = 401 if self.headers["Authorization"] != "Bearer test-credential" else (
                404 if self.path.endswith(TEXTURE) else 200)
            self.send_response(status)
            self.send_header("Content-Length", "15")
            self.end_headers()
            self.wfile.write(b"test-body-bytes")

        def log_message(self, *args):
            pass

    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    server.daemon_threads = True
    thread = threading.Thread(target=server.serve_forever)
    thread.start()

    def probe(credential, out, port=None):
        token = directory / "token"
        token.write_text(credential)
        return subprocess.run(
            [sys.executable, "-B", str(script), "probe", "--port", str(port or server.server_port),
             "--credential-file", str(token), "--out", str(out), TEXTURE, MESH],
            capture_output=True, text=True, timeout=TIMEOUT)

    try:
        out = directory / "probe.jsonl"
        result = probe("test-credential\n", out)
        assert result.returncode == 0 and not result.stdout and not result.stderr, result.stderr
        assert read_lines(out) == [dict(ordinal=1, event="probe", hash=TEXTURE, status=404),
                                   dict(ordinal=2, event="probe", hash=MESH, status=200)]
        assert [(path, auth) for path, auth, _ in requests] == [
            (f"/resources/sha256/{digest}", "Bearer test-credential") for digest in (TEXTURE, MESH)]
        assert requests[0][2] != requests[1][2], "the probes shared a connection"
        print("pass probe: 404 and 200 on two connections, nothing printed")
        # The HTTP library quotes a header it refuses.
        result = probe("test-\ncredential", directory / "refused.jsonl")
        assert result.returncode == 1 and result.stderr == "rigid3d-probe: ValueError\n", result.stderr
        assert "test-" not in result.stdout + result.stderr and len(requests) == 2
    finally:
        server.shutdown()
        server.server_close()
        thread.join(TIMEOUT)
    result = probe("test-credential", directory / "closed.jsonl", port=server.server_port)
    assert result.returncode == 1 and result.stderr == "rigid3d-probe: ConnectionRefusedError\n", result.stderr
    print("pass probe failures name only the error's type")


def material_reduction_cases(directory):
    directory.mkdir(parents=True)
    script = HERE / "rigid3d-probe.py"
    log = directory / "resources.jsonl"
    json_lines(log, STUB_LOG)

    def reduce(out):
        return subprocess.run([sys.executable, "-B", str(script), "reduce", str(log), str(out),
                               "--texture", TEXTURE], capture_output=True, text=True, timeout=TIMEOUT)

    out = directory / "host-resources.jsonl"
    result = reduce(out)
    assert result.returncode == 0 and not result.stdout and not result.stderr, result.stderr
    assert read_lines(out) == STUB_REDUCED, read_lines(out)
    assert "test-credential" not in out.read_text()
    print("pass reduction: served set and texture rows, named fields only")
    with log.open("a") as rows:
        rows.write('{"frame":130,"op":"retire"')
    result = reduce(directory / "truncated.jsonl")
    assert result.returncode == 1 and not (directory / "truncated.jsonl").exists(), result.stderr
    print("pass reduction refuses a log with an incomplete row")


def material_reference_case(out):
    """Direct's verdict reads local-reference, so a record of that one which says changed refuses both."""
    runner = start_runner("materials", out, "direct", env={
        **os.environ, "RIGID3D_TEST_JUDGE": "local-reference direct", "RIGID3D_TEST_CHANGED": "local-reference"})
    try:
        output, _ = runner.communicate(timeout=TIMEOUT)
        assert runner.returncode == 1, f"runner exit {runner.returncode}:\n{output}"
        assert ("direct: not judged: the record of local-reference, its reference, says that "
                "the build or source changed") in output, output
        assert not (out / "judged").exists(), "a refused leg was judged"
        print("pass material judge refuses direct when local-reference's record says changed")
    finally:
        cleanup_runner(runner)


def material_record_case(out):
    """Version 1's leg.json says nothing of another scene, and only its drivers carry a mark."""
    runner = start_runner("commands", out, "live")
    try:
        output, _ = runner.communicate(timeout=TIMEOUT)
        record = assert_cleanup(out, "live", runner, ("host", "receiver"))
        assert runner.returncode == 0, f"runner exit {runner.returncode}:\n{output}"
        assert list(record) == ["leg", "binaries", "capture_sha256", "receiver_sha256", "source_sha256",
                                "source_tree", "commands", "options", "exit_codes"], list(record)
        assert record["options"] == dict(receiver_control="", filler_wire_bytes=None), record["options"]
        relay, driver = ((out / f"mark-{name}").read_text() for name in ("relay", "driver"))
        assert not relay and driver.startswith("rigid3d-run."), f"marks: relay {relay!r}, driver {driver!r}"
        print("pass material option leaves version 1's record and marks as they were")
    finally:
        cleanup_runner(runner)


def material_staged_case(out):
    """The host project holds the tracked fixture files of both scenes and no other."""
    runner = start_runner("materials", out, "no-send", env={**os.environ, "RIGID3D_TEST_SOURCE": "1"})
    try:
        output, _ = runner.communicate(timeout=TIMEOUT)
        assert_cleanup(out, "no-send", runner, ("host", "receiver"))
        assert runner.returncode == 0, f"the leg failed:\n{output}"
        fixture = out / "staging/render-stream/fixtures/rigid3d-materials"
        assert (fixture / ".godot/uid_cache.bin").is_file() and (fixture / "untracked.gd").is_file()
        copied = (out / "host-project").read_text().splitlines()
        tracked = ["./adapter.gd", "./adapter_v2.gd", "./loader.gd", "./materials.gd", "./materials.tscn",
                   "./project.godot", "./rigid3d.gd"]
        assert copied == tracked, f"the host project holds {copied}"
        print("pass material leg stages the tracked fixture files only")
    finally:
        cleanup_runner(runner)


def material_leftover_case(out, kind, leg):
    """A process of one kind leaves a child behind, which only the leg's mark can find."""
    out.mkdir(parents=True)
    runner = start_runner("materials", out, leg, env={**os.environ, "RIGID3D_TEST_LEAVE": kind})
    try:
        output, _ = runner.communicate(timeout=TIMEOUT)
        left = int((out / "leftover").read_text())
        reap_ended(runner.pid)
        assert f"ended process {left}, which outlived its launcher" in output, (
            f"the {kind}'s child was not ended:\n{output}")
        assert not Path(f"/proc/{left}").exists(), "the child is still there"
        assert runner.returncode == 0, f"runner exit {runner.returncode}:\n{output}"
        assert_cleanup(out, leg, runner, ("host", "receiver"))
        print(f"pass material leftover of the {kind} is ended")
    finally:
        cleanup_runner(runner)


def material_gone_reader_case(out, leg, extra, status):
    """A leg whose output has no reader ends with the status it has with one."""
    results = []
    for gone in (False, True):
        folder = out / ("gone" if gone else "read")
        folder.mkdir(parents=True)
        env = {**os.environ, **extra}
        if gone:
            reader, writer = os.pipe()
            os.close(reader)
            runner = subprocess.Popen(
                ["bash", str(HERE / "rigid3d-runner-selftest.sh"), "materials", str(folder), leg],
                stdout=writer, stderr=writer, start_new_session=True, env=env)
            os.close(writer)
        else:
            runner = start_runner("materials", folder, leg, env=env)
        try:
            output = runner.communicate(timeout=TIMEOUT)[0]
            reap_ended(runner.pid)
            record = assert_cleanup(folder, leg, runner, ("host", "receiver"))
            results.append((runner.returncode, record["exit_codes"]))
        finally:
            cleanup_runner(runner)
    assert results[0] == results[1], f"with a reader {results[0]}, without {results[1]}"
    assert results[0][0] == status, f"runner exit {results[0][0]}, expected {status}: {output}"
    print(f"pass material {leg} exit {status} with and without a reader")


def whole_rows(path):
    data = path.read_bytes()
    assert not data or data.endswith(b"\n"), f"{path.name} ends in a part of a row"
    return [json.loads(line) for line in data.splitlines()]


def material_held_case(out, leg, target, number, status, leg_statuses):
    """A signal while the real relay holds a request for the texture."""
    out.mkdir(parents=True)
    runner = start_runner("materials", out, leg, env={**os.environ, "RIGID3D_TEST_HELD": "1"})
    try:
        relay = out / leg / "relay.jsonl"
        deadline = time.monotonic() + TIMEOUT
        while not (relay.exists() and b'"event": "hold"' in relay.read_bytes()):
            assert runner.poll() is None and time.monotonic() < deadline, "the relay never held the request"
            time.sleep(0.02)
        # The relay can hold before the driver has written its journal, which is read below. The
        # runner owns the driver's launch, and the driver its journal.
        wait_for = runpy.run_path(str(HERE / "rigid3d-wait.py"))["wait_for"]
        launched = out / "pid-driver"
        wait_for(out, lambda: launched.exists() and launched.read_text().endswith("\n"), TIMEOUT, runner.pid)
        journal = out / leg / "driver.jsonl"
        wait_for(journal.parent, lambda: journal.exists() and b'"complete"}\n' in journal.read_bytes(),
                 TIMEOUT, int(launched.read_text()))
        if target == "group":
            os.killpg(runner.pid, number)
        else:
            runner.send_signal(number)
        output, _ = runner.communicate(timeout=30)
        reap_ended(runner.pid)
        record = assert_cleanup(out, leg, runner, ("host", "receiver"))
        assert runner.returncode == status, f"runner exit {runner.returncode}, expected {status}:\n{output}"
        assert record["exit_codes"]["runner"] in leg_statuses, record["exit_codes"]
        rows = whole_rows(relay)
        assert [row["ordinal"] for row in rows] == list(range(1, len(rows) + 1)), "relay ordinals"
        events = [row["event"] for row in rows]
        assert events.count("hold") == 1 and "release" not in events, events
        point = "response" if leg == "delay" else "request"
        assert next(row for row in rows if row["event"] == "hold")["point"] == point
        for journal in ("host/host.jsonl", "driver.jsonl"):
            whole_rows(out / leg / journal)
        for path in (out / leg).rglob("*"):
            if path.is_file():
                data = path.read_bytes()
                assert not any(text in data for text in (b"test-credential", b"test-input-credential")), (
                    f"credential in {path.name}")
        print(f"pass material {leg}: signal {number} to the {target} while the request is held")
    finally:
        cleanup_runner(runner)


def material_cases(directory):
    adopt_children()
    directory.mkdir(parents=True, exist_ok=True)
    cases = [("probe", material_probe_cases, ()), ("reduction", material_reduction_cases, ()),
             ("arguments", material_argument_cases, ()), ("reference", material_reference_case, ()),
             ("record", material_record_case, ()), ("staged", material_staged_case, ())]
    cases += [(leg, material_leg_case, (leg,))
              for leg in ("direct", "local-reference", "no-send", "delay", "retire", "late-join", "pose")]
    cases += [(f"bad-{key}", material_bad_receiver_case, (leg, receiver, key))
              for leg, receiver, key in (("direct", "receiver", "receiver"),
                                         ("late-join", "receiver-2", "receiver2"))]
    cases += [(f"left-{kind}", material_leftover_case, (kind, leg))
              for kind, leg in (("probe", "direct"), ("reducer", "direct"), ("wait", "direct"),
                                ("receiver2", "late-join"), ("driver2", "late-join"))]
    cases += [("gone-delay", material_gone_reader_case, ("delay", {}, 0)),
              ("gone-bad-receiver2", material_gone_reader_case,
               ("late-join", {"RIGID3D_TEST_BAD_RECEIVER": "receiver-2"}, 1))]
    # A HUP to the group also ends the relay without its own handling.
    cases += [(f"held-{leg}-{target}-{number.name}", material_held_case, (leg, target, number, status, legs))
              for leg, target, number, status, legs in (
                  ("delay", "runner", signal.SIGTERM, 130, (143,)),
                  ("delay", "group", signal.SIGHUP, 129, (129, 143)),
                  ("retire", "group", signal.SIGTERM, 130, (143,)),
                  ("retire", "group", signal.SIGINT, 130, (130, 143)))]
    failures = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        running = {pool.submit(pooled, name, case, directory / name, *arguments): name
                   for name, case, arguments in cases}
        for future in concurrent.futures.as_completed(running):
            try:
                future.result()
            except (AssertionError, OSError, ValueError, KeyError, subprocess.TimeoutExpired) as error:
                failures.append(f"{running[future]}: {error}")
                print(f"fail {failures[-1]}")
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
        begin(f"active-{leg}")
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
        begin(f"held-{hold}")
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
            # As bytes: a process name or argument need not be text.
            fields = (path / "stat").read_bytes().rpartition(b")")[2].split()
            if int(fields[3]) == session:
                command = (path / "cmdline").read_bytes().replace(b"\0", b" ")
                found[int(path.name)] = (int(fields[1]), command.decode(errors="replace"))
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
    # 30 s after the TERM: the parent forwards it in time.
    deadline = time.monotonic() + 30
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
        ("lost-receiver", "row", f"sleep {STAND_IN}", "receiver"),
        ("lost-relay", "row", "--port", "relay"),
        ("lost-host", "row", "--stub-wait", "host"),
        ("lost-leg", "row", "rigid3d-runner-selftest.sh", None),
        ("lost-judge", "judge", f"sleep {STAND_IN}", None),
    ):
        begin(case)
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
            waited_again = signal_as_wait_returns(shell, child, release, send, follow=case == "lost-leg")
            started = time.monotonic()
            output, _ = runner.communicate(timeout=5)
            print(f"{case}: {output}runner exit {runner.returncode} in {time.monotonic() - started:.3f} s "
                  f"after TERM as wait returned child {child}")
            displays = () if case == "lost-judge" else ("host", "receiver")
            record = assert_cleanup(out, "live", runner, displays, require_record=case != "lost-judge")
            assert runner.returncode == 130, "wrong interrupted parent status"
            if case == "lost-judge":
                # The runner does not wait again for a job that has no process.
                assert f"exit status of judge job {child} was lost" in output, "state not reached or not reported"
            elif parent_case:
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


def relay_port_signal_case(out):
    begin(out.name)
    runner = start_runner("commands", out, "live", env={**os.environ, "RIGID3D_TEST_RELAY": "withheld-port"})
    try:
        await_line(runner, "relay port withheld")
        # The incomplete line must not release the wait. Signal near its deadline,
        # while the relay still has two seconds of cleanup to do.
        time.sleep(9)
        assert runner.poll() is None, "runner ended before the signal"
        assert not (out / "actual-receiver").exists(), "partial port released the wait"
        started = time.monotonic()
        runner.terminate()
        runner.wait(timeout=5)
        elapsed = time.monotonic() - started
        assert {path.name for path in out.glob("actual-*")} == {"actual-host", "actual-relay"}, (
            "a child was launched after the relay port was withheld"
        )
        record = assert_cleanup(out, "live", runner, ("host", "receiver"))
        assert runner.returncode == 130, "wrong interrupted parent status"
        assert record["exit_codes"]["runner"] == 143, "wrong interrupted leg status"
        print(f"pass {out.name}: relay port wait interrupted and cleaned up in {elapsed:.3f} s")
    finally:
        cleanup_runner(runner)
        output, _ = runner.communicate()
        print(output, end="")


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
                begin(name)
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
                    # A window that closed at its own limit let the leg go on before the signal.
                    assert not (out / "window-expired").exists(), "the window did not wait for the signal"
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
    relay_port_signal_case(directory / "relay-port-SIGTERM-main")


def offset_cases(directory):
    adopt_children()
    failures = []
    for leg_name in ("live", "direct"):
        os.environ["RIGID3D_TEST_WINDOW"] = "offset"
        baseline = directory / f"{leg_name}-baseline"
        started = time.monotonic()
        runner = start_runner("commands", baseline, leg_name)
        try:
            runner.communicate(timeout=TIMEOUT)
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
            begin(name)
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
    default_signals()
    if sys.argv[1] == "--stub-wait":
        stub_wait(Path(sys.argv[2]))
        sys.exit(0)
    if sys.argv[1] == "--port":
        stub_relay(sys.argv[1:])
        sys.exit(0)
    if sys.argv[1] == "--stub-driver":
        sys.exit(stub_driver(sys.argv[2:]))
    if sys.argv[1] == "--stub-left-child":
        stub_left_child(*sys.argv[2:])
        sys.exit(0)
    if sys.argv[1] == "--stub-records":
        stub_records(sys.argv[2], Path(sys.argv[3]), *sys.argv[4:])
        sys.exit(0)
    if sys.argv[1] == "--stub-upstream":
        stub_upstream(*sys.argv[2:])
    if sys.argv[1] == "--stub-holder":
        stub_holder(*sys.argv[2:])
    if sys.argv[1] == "probe":
        stub_probe(sys.argv[2:])
        sys.exit(0)
    if sys.argv[1] == "reduce":
        stub_reduce(sys.argv[2:])
        sys.exit(0)
    if sys.argv[1] == "--stub-search":
        stub_search(*sys.argv[2:])
        sys.exit(0)
    directory = Path(sys.argv[1])
    cases = {"wait": wait_cases, "interrupt": interrupt_case, "retry": retry_cases, "start": start_cases, "real": real_runner_cases,
             "signals": signal_cases, "commands": command_cases, "active": active_cleanup_cases,
             "held": held_wait_cases, "lost": lost_wait_cases, "windows": window_cases,
             "offsets": offset_cases, "cleanup": cleanup_failure_cases,
             "deadline": deadline_cases, "staged": staged_cases, "repeated": repeated_cases,
             "camera": camera_cases, "hangup": hangup_cases,
             "identity": identity_cases, "sweep": sweep_cases, "leftover": leftover_cases, "materials": material_cases,
             "hang": hang_case}
    groups = [name for name in cases if name not in ("offsets", "hang")]
    if sys.argv[1] == "--groups":
        print("\n".join(groups))
        sys.exit(0)
    adopt_children()
    signal.signal(signal.SIGTERM, stop_suite)
    for name in sys.argv[2:] or groups:
        cases[name](directory / name)
        print(f"group {name} ended", flush=True)

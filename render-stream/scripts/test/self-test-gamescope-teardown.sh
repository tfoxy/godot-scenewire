#!/usr/bin/env bash
# A TERM-resistant child forces teardown through SIGKILL, with and without a reader on stderr.
# Also check a compositor whose main thread ends while another thread is still alive.
# The cases use stand-ins and run in parallel; no compositor or GPU is needed.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

python3 -B - "$SCRIPT_DIR/lib/gamescope.sh" <<'PY'
import os
import signal
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

script = """
set -euo pipefail
RS_DISPLAY_MODE=gamescope
source "$1"
mkfifo "$2/ready"
(
    exec -a gamescope python3 -c '
import signal, sys, time
signal.signal(signal.SIGTERM, signal.SIG_IGN)
if sys.argv[1] == "threaded":
    import ctypes, platform, threading
    # A raw thread exit leaves the worker alive and the process leader a zombie.
    syscall = ctypes.CDLL(None).syscall
    exit_nr = {"x86_64": 60, "aarch64": 93}[platform.machine()]
    signal.signal(signal.SIGUSR1, lambda signum, frame: syscall(exit_nr, 0))
    threading.Thread(target=time.sleep, args=(60,)).start()
print("ready", flush=True)
time.sleep(60)
' "$3"
) >"$2/ready" 2>/dev/null &
pid=$!
echo "$pid" >"$2/stand-in"
read -r ready <"$2/ready"
[ "$ready" = ready ]
echo "$pid" >"$2/gamescope.pid"
gs_proc_start_ticks "$pid" >"$2/gamescope.start-ticks"
gs_is_ours "$pid" "$(cat "$2/gamescope.start-ticks")"
if [ "$3" = threaded ]; then
    # Simulate SIGKILL ending only the leader; cleanup of the surviving worker is the test's job.
    kill() {
        if [ "$1" = -9 ]; then builtin kill -USR1 "$2"; else builtin kill "$@"; fi
    }
fi
gs_teardown "$2"
echo continued
"""


def run_case(name):
    has_reader = name != "without reader"
    threaded = name == "live worker thread"
    limit = 30 if threaded else 45
    with tempfile.TemporaryDirectory(prefix="gs-teardown-test.") as folder:
        path = Path(folder)
        stderr = subprocess.PIPE
        if not has_reader:
            reader, stderr = os.pipe()
            os.close(reader)
        try:
            caller = subprocess.Popen(
                ["bash", "-c", script, "gs-teardown-test", sys.argv[1], folder,
                 "threaded" if threaded else "normal"],
                stdout=subprocess.PIPE, stderr=stderr, text=True, start_new_session=True,
            )
        finally:
            if not has_reader:
                os.close(stderr)
        try:
            output, message = caller.communicate(timeout=limit)
            pid = int((path / "stand-in").read_text())
            if threaded:
                assert caller.returncode == 1 and "continued" not in output, (
                    f"caller exit {caller.returncode}, stdout {output!r}")
                assert f"gamescope.sh: gamescope pid {pid} survived teardown (SIGKILL included)" in message, (
                    f"missing survivor message: {message!r}")
                assert (path / "gamescope.pid").is_file(), "pid file removed"
                assert (path / "gamescope.start-ticks").is_file(), "start-ticks file removed"
            else:
                assert caller.returncode == 0 and output.strip() == "continued", (
                    f"caller exit {caller.returncode}, stdout {output!r}")
                assert not Path(f"/proc/{pid}").exists(), f"stand-in {pid} survived teardown"
                assert not (path / "gamescope.pid").exists(), "pid file remains"
                assert not (path / "gamescope.start-ticks").exists(), "start-ticks file remains"
                if has_reader:
                    assert f"gamescope.sh: torn down compositor (was pid {pid})" in message, (
                        f"missing teardown message: {message!r}")
        except subprocess.TimeoutExpired:
            print(f"self-test-gamescope-teardown: FAIL: {name}: caller did not exit within {limit} s", flush=True)
            return False
        except AssertionError as error:
            print(f"self-test-gamescope-teardown: FAIL: {name}: {error}", flush=True)
            return False
        finally:
            # End only the test's own session, even if the caller already exited with a survivor.
            try:
                if caller.poll() is None or (
                    (path / "stand-in").exists()
                    and os.getpgid(int((path / "stand-in").read_text())) == caller.pid
                ):
                    os.killpg(caller.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            caller.wait()
    print(f"self-test-gamescope-teardown: PASS: {name}", flush=True)
    return True


with ThreadPoolExecutor(max_workers=3) as pool:
    results = list(pool.map(run_case, ("with reader", "without reader", "live worker thread")))
print(f"self-test-gamescope-teardown: {sum(results)} passed, {len(results) - sum(results)} failed")
sys.exit(0 if all(results) else 1)
PY

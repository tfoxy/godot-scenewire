#!/usr/bin/env python3
"""Supervise one checker subtree, including descendants that change process groups.

The supervisor lives outside the caller's process group. Linux parent-death notification lets it
clean up after a caller killed by a watchdog, and subreaping keeps orphaned grandchildren owned
until they are killed and reaped. Stdout/stderr remain the caller's original pipes.
"""
import ctypes
import json
import os
import shlex
import shutil
import signal
import subprocess
import sys
import time


# Only launched at a deadline, without NODE_OPTIONS. Each client has an independent hard
# timer; the supervisor also kills it at the shared deadline. Inspector activation cannot
# interrupt native spawnSync in a parent: its forest, heartbeats and descendant stacks
# remain the evidence in that case. tsx frame positions may refer to generated source.
INSPECT_STACK = r"""
const fs = require('node:fs');
const [pid, destination, budget] = process.argv.slice(1);
const deadline = Date.now() + Number(budget);
const timer = setTimeout(() => process.exit(0), Number(budget));
const delay = () => new Promise(resolve => setTimeout(resolve, Math.min(50, Math.max(0, deadline - Date.now()))));
(async () => {
  while (Date.now() < deadline) {
    const sockets = new Set();
    for (const fd of fs.readdirSync(`/proc/${pid}/fd`)) {
      try {
        const match = fs.readlinkSync(`/proc/${pid}/fd/${fd}`).match(/^socket:\[(\d+)\]$/);
        if (match) sockets.add(match[1]);
      } catch {}
    }
    const ports = fs.readFileSync(`/proc/${pid}/net/tcp`, 'utf8').trim().split('\n').slice(1)
      .map(line => line.trim().split(/\s+/))
      .filter(row => row[3] === '0A' && sockets.has(row[9]))
      .map(row => parseInt(row[1].split(':')[1], 16));
    for (const port of ports) {
      try {
        const response = await fetch(`http://127.0.0.1:${port}/json/list`, {
          signal: AbortSignal.timeout(Math.max(1, Math.min(200, deadline - Date.now())))
        });
        const targets = await response.json();
        const url = targets.find(target => target.webSocketDebuggerUrl)?.webSocketDebuggerUrl;
        if (!url) continue;
        const ws = new WebSocket(url);
        ws.addEventListener('error', () => process.exit(0));
        ws.addEventListener('open', () => ws.send(JSON.stringify({id: 1, method: 'Debugger.enable'})));
        ws.addEventListener('message', event => {
          try {
            const message = JSON.parse(event.data);
            if (message.id === 1) ws.send(JSON.stringify({id: 2, method: 'Debugger.pause'}));
            if (message.method !== 'Debugger.paused') return;
            const callFrames = message.params.callFrames.map(frame => ({
              functionName: frame.functionName, url: frame.url,
              lineNumber: frame.location.lineNumber, columnNumber: frame.location.columnNumber
            }));
            fs.writeFileSync(destination + '.tmp', JSON.stringify({pid: Number(pid), callFrames}) + '\n');
            fs.renameSync(destination + '.tmp', destination);
            clearTimeout(timer);
            process.exit(0);
          } catch { process.exit(0); }
        });
        return;
      } catch {}
    }
    await delay();
  }
})().catch(() => process.exit(0));
"""


def supervise(timeout_ms, status_path, command):
    stopped_by = 0

    def stop(signum, _frame):
        nonlocal stopped_by
        stopped_by = signum

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGHUP, stop)
    parent = os.getppid()
    libc = ctypes.CDLL(None, use_errno=True)
    # PR_SET_CHILD_SUBREAPER, PR_SET_PDEATHSIG. Install before launching any child.
    for option, value in ((36, 1), (1, signal.SIGTERM)):
        if libc.prctl(option, value, 0, 0, 0) != 0:
            raise OSError(ctypes.get_errno(), "prctl")
    if os.getsid(0) != os.getpid():
        os.setsid()
    if os.getppid() != parent or parent == 1:
        return 143
    try:
        child = subprocess.Popen(command)
    except OSError as error:
        if error.errno is None:
            raise
        # A failed exec is an ordinary spawn result, not a supervisor failure or deadline.
        with open(status_path, "w") as stream:
            json.dump({"timed_out": False, "launch_error": {"errno": -error.errno}}, stream)
        return 1
    deadline = time.monotonic() + timeout_ms / 1000
    timed_out = False
    evidence = {}
    try:
        while child.poll() is None and not stopped_by:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                timed_out = True
                break
            time.sleep(min(0.01, remaining))
    finally:
        try:
            if timed_out:
                evidence = capture_hang(status_path)
        except Exception as error:
            evidence = {"hang_error": str(error)}
        finally:
            # Diagnostic failures must never bypass subtree cleanup.
            reap_subtree()
    rc = child.returncode
    if rc is None:
        # reap_subtree may already have waited for the immediate child.
        rc = 128 + signal.SIGKILL
    if os.getppid() != parent:
        # The caller cannot run its finally block after a watchdog kills it.
        shutil.rmtree(os.path.dirname(status_path), ignore_errors=True)
    else:
        with open(status_path, "w") as stream:
            json.dump({"timed_out": timed_out, **evidence}, stream)
    if stopped_by:
        return 128 + stopped_by
    if timed_out:
        return 124
    return rc if rc >= 0 else 128 - rc


def children(pid):
    found = set()
    try:
        with os.scandir(f"/proc/{pid}/task") as tasks:
            for task in tasks:
                try:
                    with open(f"{task.path}/children") as stream:
                        found.update(int(word) for word in stream.read().split())
                except FileNotFoundError:
                    pass
    except FileNotFoundError:
        pass
    return list(found)


def send(pid, signum):
    try:
        os.kill(pid, signum)
    except ProcessLookupError:
        pass


def capture_hang(status_path):
    """Snapshot before signalling; let Node finish its reports before freezing the tree."""
    status_dir = os.path.dirname(status_path)
    forest = os.path.join(status_dir, "hang-forest.txt")
    pending = children(os.getpid())
    seen = set()
    nodes = {}
    ticks = os.sysconf("SC_CLK_TCK")
    with open("/proc/uptime") as stream:
        uptime = float(stream.read().split()[0])
    with open(forest, "w") as output:
        output.write("pid ppid state wchan elapsed_s threads cmdline\n")
        while pending:
            pid = pending.pop()
            if pid in seen:
                continue
            seen.add(pid)
            pending.extend(children(pid))
            try:
                def read(name):
                    with open(f"/proc/{pid}/{name}", errors="replace") as stream:
                        return stream.read()

                stat = read("stat").rsplit(") ", 1)[1].split()
                threads = next(line.split()[1] for line in read("status").splitlines()
                               if line.startswith("Threads:"))
                command = read("cmdline").replace("\0", " ").strip()
                output.write(f"{pid} {stat[1]} {stat[0]} {read('wchan').strip()} "
                             f"{max(0, uptime - int(stat[19]) / ticks):.3f} {threads} {command}\n")
                output.write("  threads:\n")
                try:
                    tids = sorted(os.listdir(f"/proc/{pid}/task"), key=int)
                except OSError:
                    tids = []
                for tid in tids:
                    try:
                        task = f"/proc/{pid}/task/{tid}"
                        with open(f"{task}/comm", errors="replace") as stream:
                            comm = stream.read().strip()
                        with open(f"{task}/stat", errors="replace") as stream:
                            state = stream.read().rsplit(") ", 1)[1].split()[0]
                        with open(f"{task}/wchan", errors="replace") as stream:
                            wchan = stream.read().strip()
                        output.write(f"    tid={tid} comm={json.dumps(comm)} "
                                     f"state={state} wchan={wchan}\n")
                    except (OSError, ValueError, IndexError):
                        # Threads may disappear independently while the process stays alive.
                        continue
                if (read("comm").strip() == "node" or
                        os.path.basename(os.readlink(f"/proc/{pid}/exe")) == "node"):
                    env = dict(item.split("=", 1) for item in read("environ").split("\0") if "=" in item)
                    options = shlex.split(env.get("NODE_OPTIONS", ""))
                    directory = next((word.split("=", 1)[1] for word in reversed(options)
                                      if word.startswith("--report-directory=")), None)
                    nodes[pid] = directory
            except (OSError, ValueError, IndexError, StopIteration):
                # A process may exit between enumeration and any /proc read.
                continue
    directories = {path for path in nodes.values() if path}

    def reports():
        found = set()
        for directory in directories:
            try:
                found.update(os.path.join(directory, name) for name in os.listdir(directory)
                             if name.endswith(".json") and name.startswith("report."))
            except OSError:
                pass
        return found

    before = reports()
    deadline = time.monotonic() + 5
    for pid in nodes:
        send(pid, signal.SIGUSR2)
    fresh = set()
    clients = {}
    stacks = {}
    # Give signal reports one polling interval before activating the external fallback.
    fallback_at = time.monotonic() + 0.1
    try:
        while nodes:
            fresh = reports() - before
            complete = set()
            for path in fresh:
                try:
                    with open(path) as stream:
                        report = json.load(stream)
                    if report.get("javascriptStack", {}).get("stack"):
                        complete.add(report["header"]["processId"])
                except (OSError, ValueError, KeyError):
                    pass
            complete.update(pid for pid, path in stacks.items() if os.path.isfile(path))
            remaining = deadline - time.monotonic()
            if complete >= nodes.keys() or remaining <= 0:
                break
            if time.monotonic() >= fallback_at:
                for pid in nodes.keys() - complete - clients.keys():
                    send(pid, signal.SIGUSR1)
                    path = os.path.join(status_dir, f"stack.{pid}.json")
                    try:
                        executable = os.readlink(f"/proc/{pid}/exe")
                        client_env = {key: value for key, value in os.environ.items()
                                      if key != "NODE_OPTIONS"}
                        clients[pid] = subprocess.Popen(
                            [executable, "-e", INSPECT_STACK, str(pid), path,
                             str(max(1, int((deadline - time.monotonic()) * 1000)))],
                            env=client_env, stdin=subprocess.DEVNULL,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                        stacks[pid] = path
                    except OSError:
                        clients[pid] = None
            # Python's stdlib has no inotify API. Poll only in this bounded deadline handler.
            time.sleep(min(0.1, max(0, deadline - time.monotonic())))
    finally:
        for client in clients.values():
            if client is not None and client.poll() is None:
                client.kill()
        # reap_subtree owns and reaps these clients together with the checker descendants.
    fresh = (reports() - before) | {path for path in stacks.values() if os.path.isfile(path)}
    return {"hang_forest": os.path.relpath(forest, status_dir),
            "reports": sorted(os.path.relpath(path, status_dir) for path in fresh)}


def reap_subtree():
    while True:
        # Stop ancestors before discovering descendants: no live parent can keep forking while
        # its children are enumerated. Subreaping catches children whose parents exit meanwhile.
        pending = children(os.getpid())
        owned = set()
        while pending:
            pid = pending.pop()
            if pid in owned:
                continue
            owned.add(pid)
            send(pid, signal.SIGSTOP)
            pending.extend(children(pid))
        for pid in owned:
            send(pid, signal.SIGKILL)
        try:
            while os.waitpid(-1, os.WNOHANG)[0]:
                pass
        except ChildProcessError:
            return
        # Re-scan after reparenting, including children born immediately before SIGSTOP landed.
        time.sleep(0.001)


if __name__ == "__main__":
    sys.exit(supervise(int(sys.argv[1]), sys.argv[2], sys.argv[3:]))

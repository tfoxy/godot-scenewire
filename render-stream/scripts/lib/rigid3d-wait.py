#!/usr/bin/env python3
"""Bounded, event-driven waits for fixture records and owned child processes."""
import argparse
import ctypes
import errno
import json
import os
from pathlib import Path
import select
import signal
import time

LIBC = ctypes.CDLL(None, use_errno=True)
WATCH = 0x002 | 0x008 | 0x080 | 0x100  # modify, close-write, moved-to, create


def records(path):
    if not path.exists():
        return []
    return [json.loads(line) for line in path.read_bytes().splitlines(keepends=True)
            if line.strip() and line.endswith(b"\n")]


def wait_for(directory, predicate, timeout, pid=None):
    fd = LIBC.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
    if fd < 0:
        raise OSError(ctypes.get_errno(), "inotify_init1")
    proc = None
    try:
        if LIBC.inotify_add_watch(fd, os.fsencode(directory), WATCH) < 0:
            raise OSError(ctypes.get_errno(), "inotify_add_watch")
        if pid is not None:
            try:
                proc = os.pidfd_open(pid)
            except OSError as error:
                # Same reaped-leader check as pidfd_wait.
                if error.errno == errno.EINVAL:
                    try:
                        os.stat(f"/proc/{pid}")
                    except FileNotFoundError:
                        pass
                    else:
                        raise
                elif not isinstance(error, ProcessLookupError):
                    raise
                # A final record may already have been flushed.
                result = predicate()
                if result:
                    return result
                raise TimeoutError("process exited before observation") from None
        deadline = time.monotonic() + timeout

        def remaining():
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("observation deadline")
            return left

        # A result already there on the first look counts. Later ones must beat the
        # deadline, which a descriptor that stays ready would otherwise never reach.
        result = predicate()
        while not result:
            ready, _, _ = select.select([fd] + ([] if proc is None else [proc]),
                                        [], [], remaining())
            if not ready:
                raise TimeoutError("observation deadline")
            if fd in ready:
                os.read(fd, 65536)
            result = predicate()
            remaining()
            if proc in ready and not result:
                raise TimeoutError("process exited before observation")
        return result
    finally:
        os.close(fd)
        if proc is not None:
            os.close(proc)


def end_after_ready(path, pid, timeout):
    """Stop the owned receiver between pictures, so its journal ends with a complete one."""
    deadline = time.monotonic() + timeout

    def complete():
        if time.monotonic() >= deadline:
            raise TimeoutError("observation deadline")
        rows = records(path)
        if not rows or rows[-1]["event"] != "ready":
            return None
        try:
            os.kill(pid, signal.SIGSTOP)
            while True:
                state = Path(f"/proc/{pid}/stat").read_text().rpartition(")")[2].split()[0]
                if state in ("Z", "X", "x"):
                    raise TimeoutError("process exited before observation")
                if time.monotonic() >= deadline:
                    raise TimeoutError("observation deadline")
                if state in ("T", "t"):
                    break
                os.sched_yield()
            rows = records(path)
            if rows and rows[-1]["event"] == "ready":
                os.kill(pid, signal.SIGTERM)
                return rows[-1]
            return None
        except (FileNotFoundError, ProcessLookupError):
            raise TimeoutError("process exited before observation") from None
        finally:
            try:
                os.kill(pid, signal.SIGCONT)
            except ProcessLookupError:
                pass

    return wait_for(path.parent, complete, max(0, deadline - time.monotonic()), pid)


def matches(row, filters):
    return all(row.get(key) == value for key, value in filters.items())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", type=Path)
    parser.add_argument("--match", type=json.loads, default={})
    parser.add_argument("--after", type=json.loads)
    parser.add_argument("--count", type=int, default=1)
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--pid", type=int)
    parser.add_argument("--object", action="store_true")
    parser.add_argument("--file", action="store_true")
    parser.add_argument("--end-after-ready", action="store_true")
    args = parser.parse_args()

    def predicate():
        if args.file:
            return args.path.is_file() and args.path.stat().st_size > 0
        if args.object:
            try:
                row = json.loads(args.path.read_bytes())
                return row if matches(row, args.match) else None
            except (FileNotFoundError, json.JSONDecodeError):
                return None
        rows = records(args.path)
        if args.after is not None:
            boundary = next((i for i, row in enumerate(rows) if matches(row, args.after)), None)
            if boundary is None:
                return None
            rows = rows[boundary + 1:]
        selected = [row for row in rows if matches(row, args.match)]
        return selected[args.count - 1] if len(selected) >= args.count else None

    try:
        if args.end_after_ready:
            result = end_after_ready(args.path, args.pid, args.timeout)
        else:
            result = wait_for(args.path.parent, predicate, args.timeout, args.pid)
    except TimeoutError as error:
        parser.exit(2, f"inconclusive: {args.path.name}: {error}\n")
    print(json.dumps(result))


if __name__ == "__main__":
    main()

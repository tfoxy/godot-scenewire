#!/usr/bin/env python3
"""wait-exit.py <timeout s> <pid>...: blocks until every process has exited or the time is up.

An exit is an event here (the process's pidfd turns readable), so nothing looks again on a clock.
A pid that names no process counts as exited. Prints the pids still running and exits 1 at the
timeout. Linux only.
"""

import errno
import os
import select
import sys
import time


def main(argv: list[str]) -> int:
    deadline = time.monotonic() + float(argv[0])
    poller = select.poll()
    running: dict[int, int] = {}
    for pid in map(int, argv[1:]):
        try:
            fd = os.pidfd_open(pid)
        except ProcessLookupError:
            continue
        except OSError as error:
            # Same reaped-leader check as pidfd_wait.
            if error.errno == errno.EINVAL:
                try:
                    os.stat(f"/proc/{pid}")
                except FileNotFoundError:
                    continue
            raise
        running[fd] = pid
        poller.register(fd, select.POLLIN)
    while running and (left := deadline - time.monotonic()) > 0:
        for fd, _events in poller.poll(left * 1000):
            poller.unregister(fd)
            os.close(fd)
            del running[fd]
    if running:
        print(*running.values())
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

#!/usr/bin/env python3
"""Choose the first filler size of the rigid 3D partial-write legs.

Those legs must stop a loopback socket partway through one frame. Linux sizes a new socket's
send buffer from what it remembers about the address, so the stall offset is measured on a
throwaway connection with the legs' settings. Prints "<stall bytes> <first filler bytes>".
"""

import argparse
import select
import socket
import sys
import time

# The receiver's filler frame: an eight-byte masked WebSocket header and its payload.
HEADER_BYTES = 8
PAYLOAD_BYTES = 16_384
FRAME_BYTES = HEADER_BYTES + PAYLOAD_BYTES
# The legs search upward in steps of three frames, so this is two steps under the stall.
FRAMES_BELOW_STALL = 6
# The bounds receiver.gd accepts for a filler size.
MIN_BYTES = 134
MAX_BYTES = 8 * 1024 * 1024


def measure_stall():
    """Return the bytes a new loopback connection takes while its peer reads nothing."""
    deadline = time.monotonic() + 10
    with socket.socket() as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16_384)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(5)
        with socket.create_connection(listener.getsockname(), timeout=5) as sender:
            peer, _ = listener.accept()
            with peer:
                sender.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                sender.setblocking(False)
                total = 0
                while total <= MAX_BYTES:
                    for size in (HEADER_BYTES, PAYLOAD_BYTES):
                        left = memoryview(bytes(size))
                        while left:
                            if time.monotonic() > deadline:
                                raise TimeoutError("the socket did not stall within 10 s")
                            try:
                                sent = sender.send(left)
                            except BlockingIOError:
                                if not select.select([], [sender], [], 0.05)[1]:
                                    return total
                                continue
                            total += sent
                            left = left[sent:]
                return total


def first_filler_bytes(stall):
    start = stall - FRAMES_BELOW_STALL * FRAME_BYTES
    for name, value in (("stall", stall), ("first filler", start)):
        if not MIN_BYTES <= value <= MAX_BYTES:
            raise ValueError(f"{name} of {value} bytes is outside {MIN_BYTES} to {MAX_BYTES}")
    return start


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--measured", type=int, metavar="BYTES",
                        help="use this stall figure and open no socket (runner self-tests)")
    args = parser.parse_args()
    try:
        stall = measure_stall() if args.measured is None else args.measured
        start = first_filler_bytes(stall)
    except (OSError, ValueError) as error:
        sys.exit(f"stall probe: {error}")
    print(stall, start)


if __name__ == "__main__":
    main()

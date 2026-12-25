#!/usr/bin/env python3
"""Observe TCP accepts during receiver startup, including before any WebSocket handshake."""
import argparse
import json
import select
import socket
import sys
from pathlib import Path

CASES = ("userinfo", "query", "port-zero", "port-range", "port-sign",
         "loopback-v4", "loopback-v6", "loopback-whitespace", "loopback-v4-lan", "lan", "lan-allowed",
         "wt", "wt-with-url", "wt-cert-with-url")


def listener_address(case):
    if case == "loopback-v6":
        return socket.AF_INET6, "::1"
    if case in ("lan", "lan-allowed"):
        # A loopback alias takes the LAN opt-in branch without opening a listener on a LAN interface.
        return socket.AF_INET, "127.0.0.2"
    return socket.AF_INET, "127.0.0.1"


def destination(case, host, port):
    authority = f"[{host}]:{port}" if ":" in host else f"{host}:{port}"
    if case == "userinfo":
        authority = f"127.0.0.1:80@{authority}"
    elif case == "query":
        authority += "?query"
    elif case == "port-zero":
        authority = f"{host}:0"
    elif case == "port-range":
        authority = f"{host}:65536"
    elif case == "port-sign":
        authority = f"{host}:+{port}"
    url = f"ws://{authority}/replay"
    if case == "loopback-whitespace":
        return f" \t{url} \t"
    return url


def listen(case, directory, hold_first=False):
    family, host = listener_address(case)
    with socket.socket(family, socket.SOCK_STREAM) as listener:
        if family == socket.AF_INET6:
            listener.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
        listener.bind((host, 0))
        listener.listen()
        listener.setblocking(False)
        port = listener.getsockname()[1]
        url = destination(case, host, port)
        print(url, flush=True)
        connections = []
        # The runner signals after the receiver exits. Drain the accept queue
        # on that event too, so exit and connect in the same wakeup are counted.
        while True:
            ready, _, _ = select.select([listener, sys.stdin], [], [], 30)
            if not ready:
                raise RuntimeError("receiver startup did not finish within 30 seconds")
            finished = sys.stdin in ready
            while True:
                try:
                    conn, address = listener.accept()
                except BlockingIOError:
                    break
                with conn:
                    connections.append(list(address))
                    if hold_first and len(connections) == 1:
                        print("connected", flush=True)
                        if not select.select([sys.stdin], [], [], 60)[0]:
                            raise RuntimeError("inconclusive: rendered startup connection was not released")
                        if sys.stdin.readline().strip() != "go":
                            raise RuntimeError("inconclusive: display ownership was not confirmed")
            if finished:
                if sys.stdin.readline().strip() != "done":
                    raise RuntimeError("startup runner did not confirm receiver exit")
                break
        (directory / "listener.json").write_text(json.dumps(
            dict(url=url, host=host, port=port, connections=connections), indent=2) + "\n")


def check(case, profile, directory):
    evidence = json.loads((directory / "listener.json").read_text())
    exit_code = int((directory / "exit-code.txt").read_text())
    log = (directory / "godot.log").read_text()
    connections = len(evidence["connections"])
    web_transport = case.startswith("wt")
    if web_transport and profile != "rigid3d":
        raise RuntimeError("the WebTransport startup cases are rigid3d controls")
    accepted = profile == "ordinary" and case in ("loopback-v4", "loopback-v6", "loopback-whitespace", "loopback-v4-lan", "lan-allowed")
    display_rejected = profile == "rigid3d" and case == "loopback-v4-lan"
    if accepted:
        expected_code, expected_connections = 3, 1
        diagnostic = "live-connect-failed"
    elif web_transport:
        # The listener is TCP, so the diagnostic is what shows why the receiver refused.
        expected_code, expected_connections = 2, 0
        diagnostic = "error: rigid3d requires a standalone loopback WebSocket URL"
    elif display_rejected:
        expected_code, expected_connections = 2, 0
        diagnostic = "error: rigid3d requires a standalone 640x360 rendered loopback"
    else:
        expected_code, expected_connections = 2, 0
        diagnostic = ("error: RS_RECEIVER_URL must be" if profile == "ordinary"
                      else "error: rigid3d requires a standalone loopback RS_RECEIVER_URL")
    print(f"{case} {profile}: exit {exit_code}, {connections} TCP connections; "
          f"expected exit {expected_code}, {expected_connections} connections", flush=True)
    if (exit_code, connections) != (expected_code, expected_connections) or diagnostic not in log:
        raise RuntimeError(f"startup control did not see its expected result or diagnostic {diagnostic!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("listen", "check"))
    parser.add_argument("case", choices=CASES)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--profile", choices=("ordinary", "rigid3d"), default="ordinary")
    parser.add_argument("--hold-first", action="store_true", help="hold the first TCP connection for display verification")
    args = parser.parse_args()
    if args.action == "listen":
        listen(args.case, args.directory, args.hold_first)
    else:
        check(args.case, args.profile, args.directory)


if __name__ == "__main__":
    main()

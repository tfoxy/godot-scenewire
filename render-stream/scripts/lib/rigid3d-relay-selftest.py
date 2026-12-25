#!/usr/bin/env python3
"""Exercise the fixture relay with two loopback peers and bounded socket waits."""

from contextlib import contextmanager
import hashlib
import importlib.util
import json
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import threading
import time
from types import SimpleNamespace


TIMEOUT = 3
RELAY = Path(__file__).with_name("rigid3d-relay.py")
REQUEST = b"GET /live HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n\r\n"
RESPONSE = b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n"


def exact(sock, length):
    chunks = bytearray()
    while len(chunks) < length:
        chunk = sock.recv(length - len(chunks))
        assert chunk, "unexpected end of relay stream"
        chunks.extend(chunk)
    return bytes(chunks)


def frame(opcode, payload, masked=False):
    mask_bit = 128 if masked else 0
    size = len(payload)
    if size < 126:
        head = bytes([128 | opcode, mask_bit | size])
    elif size <= 65535:
        head = bytes([128 | opcode, mask_bit | 126]) + struct.pack("!H", size)
    else:
        head = bytes([128 | opcode, mask_bit | 127]) + struct.pack("!Q", size)
    if masked:
        mask = b"\x01\x02\x03\x04"
        payload = bytes(value ^ mask[i % 4] for i, value in enumerate(payload))
        return head + mask + payload
    return head + payload


def transfer(source, destination, wire, expected=None):
    source.sendall(wire)
    expected = wire if expected is None else expected
    assert exact(destination, len(expected)) == expected, "relay changed frame bytes"


def transaction(seq):
    meta = json.dumps({"type": "transaction", "seq": seq}).encode()
    body = b"mesh-data\x01"
    payload = struct.pack("<II", 4 + len(meta) + len(body), len(meta)) + meta + body
    if seq == 1:
        payload = b"GRSO\r\n\x1a\n" + payload
    return frame(2, payload)


def ack(seq):
    return frame(1, json.dumps({"type": "ack", "stage": "submitted",
                                "stream_id": "test", "seq": seq}).encode(), True)


def ended(sock):
    assert sock.recv(1) == b"", "relay did not cut the connection"


class Peers:
    def __init__(self, listener, port):
        self.listener = listener
        self.port = port

    @contextmanager
    def connect(self):
        with socket.create_connection(("127.0.0.1", self.port), TIMEOUT) as client:
            host, _ = self.listener.accept()
            with host:
                host.settimeout(TIMEOUT)
                transfer(client, host, REQUEST)
                transfer(host, client, RESPONSE)
                yield client, host


def run_case(directory, name, test, *args, failure=None):
    log = directory / f"relay-{name}.jsonl"
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(2)
        listener.settimeout(TIMEOUT)
        process = subprocess.Popen(
            [sys.executable, "-B", str(RELAY), "--port", str(listener.getsockname()[1]),
             "--out", str(log), *args],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            assert select.select([process.stdout], [], [], TIMEOUT)[0], "relay port timeout"
            port = int(process.stdout.readline())
            test(Peers(listener, port))
            _, stderr = process.communicate(timeout=TIMEOUT)
            if failure is None:
                assert process.returncode == 0, stderr
            else:
                assert process.returncode != 0 and failure in stderr, stderr
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=TIMEOUT)
    rows = [json.loads(line) for line in log.read_text().splitlines()]
    assert [row["ordinal"] for row in rows] == list(range(1, len(rows) + 1))
    return rows


def cut_race(directory, mode="cut", target=1):
    spec = importlib.util.spec_from_file_location("rigid3d_relay", RELAY)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    armed = threading.Event()
    received_second = threading.Event()
    forwarded_second = threading.Event()

    class HeldRelay(module.Relay):
        def note(self, event, **fields):
            super().note(event, **fields)
            if event == "cut-armed":
                armed.set()
            if (event == "frame" and fields.get("record") == "transaction"
                    and fields.get("seq") == target + 1 and fields.get("side") == "received"):
                received_second.set()

        def forward(self, sock, frame, direction, **extra):
            super().forward(sock, frame, direction, **extra)
            fields = module.metadata(frame)
            if fields.get("record") == "transaction" and fields.get("seq") == target + 1:
                forwarded_second.set()
            if fields.get("stage") == "submitted" and fields.get("seq") == target:
                # Hold the real acknowledgement forward until the host's reply
                # reaches the downstream worker. Give an unguarded forward time to finish.
                assert received_second.wait(TIMEOUT), "next transaction did not reach relay"
                forwarded_second.wait(0.5)

    label = f"{mode}-{target}"
    log_path = directory / f"relay-{label}-race.jsonl"
    cut_file = directory / f"{label}-race" if mode == "cut" else None
    client, bridge_client = socket.socketpair()
    host, bridge_host = socket.socketpair()
    with client, bridge_client, host, bridge_host, log_path.open("x") as log:
        for sock in (client, bridge_client, host, bridge_host):
            sock.settimeout(TIMEOUT)
        relay = HeldRelay(SimpleNamespace(cut_file=cut_file, cut_wait=TIMEOUT,
                                          late_ack=None, fault=f"drop:{target}" if mode == "drop" else None), log)
        worker = threading.Thread(target=relay.bridge, args=(bridge_client, bridge_host), daemon=True)
        worker.start()
        try:
            client.sendall(REQUEST)
            assert exact(host, len(REQUEST)) == REQUEST
            host.sendall(RESPONSE)
            assert exact(client, len(RESPONSE)) == RESPONSE
            for seq in range(1, target):
                transfer(host, client, transaction(seq))
                transfer(client, host, ack(seq))
            transfer(host, client, transaction(target))
            if cut_file:
                cut_file.touch()
                assert armed.wait(TIMEOUT), "relay did not arm the cut"
            transfer(client, host, ack(target))
            # The host spends the returned credit immediately.
            host.sendall(transaction(target + 1))
            delivered = client.recv(65536)
            worker.join(TIMEOUT)
            assert not worker.is_alive(), "relay did not finish the cut"
            assert not relay.errors, relay.errors
        finally:
            for sock in (client, host):
                sock.shutdown(socket.SHUT_RDWR)
            worker.join(TIMEOUT)

    rows = [json.loads(line) for line in log_path.read_text().splitlines()]
    cuts = [row for row in rows if row["event"] in ("cut", "fault")]
    acknowledgement = next(row for row in rows if row.get("stage") == "submitted"
                           and row.get("side") == "forwarded" and row.get("seq") == target)
    after_ack = [row for row in rows if row["ordinal"] > acknowledgement["ordinal"]]
    print(f"{label} race:", json.dumps(after_ack), f"delivered={delivered.hex()}")
    assert len(cuts) == 1 and cuts[0].get("seq" if mode == "cut" else "submitted") == target, (
        f"relay did not {mode} exactly once after submitted {target}"
    )
    assert cuts[0]["ordinal"] > acknowledgement["ordinal"], (
        f"relay logged {mode} before the triggering acknowledgement"
    )
    assert not delivered and not any(row.get("record") == "transaction"
                                     and row.get("side") == "forwarded" for row in after_ack), (
        f"relay forwarded a new transaction after the acknowledgement triggering the {mode}"
    )
    print(f"pass relay {label} excludes the next transaction")


def early_end(directory, second_watched):
    """A first connection that ends before its cut request leaves the second one alone."""
    spec = importlib.util.spec_from_file_location("rigid3d_relay", RELAY)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    armed = threading.Event()

    class NotedRelay(module.Relay):
        def note(self, event, **fields):
            super().note(event, **fields)
            if event == "cut-armed":
                armed.set()

    label = "watched" if second_watched else "unwatched"
    log_path = directory / f"relay-early-end-{label}.jsonl"
    cut_file = directory / f"early-end-{label}"
    earlier = set(threading.enumerate())

    @contextmanager
    def bridged(relay):
        client, bridge_client = socket.socketpair()
        host, bridge_host = socket.socketpair()
        with client, bridge_client, host, bridge_host:
            for sock in (client, bridge_client, host, bridge_host):
                sock.settimeout(TIMEOUT)
            worker = threading.Thread(target=relay.bridge, args=(bridge_client, bridge_host), daemon=True)
            worker.start()
            try:
                client.sendall(REQUEST)
                assert exact(host, len(REQUEST)) == REQUEST
                host.sendall(RESPONSE)
                assert exact(client, len(RESPONSE)) == RESPONSE
                yield client, host
                worker.join(TIMEOUT)
                assert not worker.is_alive(), "relay did not finish the connection"
            finally:
                for sock in (client, host):
                    try:
                        sock.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                worker.join(TIMEOUT)

    def watchers():
        # Besides bridge and pump workers, only a cut watcher outlives its connection.
        return [thread for thread in threading.enumerate() if thread not in earlier]

    with log_path.open("x") as log:
        relay = NotedRelay(SimpleNamespace(cut_file=cut_file, cut_wait=0.5, late_ack=None, fault=None), log)
        with bridged(relay) as (client, host):
            transfer(host, client, transaction(1))
            client.shutdown(socket.SHUT_WR)
            ended(host)
            host.shutdown(socket.SHUT_WR)
            ended(client)
        first = watchers()
        assert len(first) == 1, "the first connection's watcher is not waiting"
        # Without a watcher of its own, the second connection only meets the first one's.
        relay.cut_done = not second_watched
        with bridged(relay) as (client, host):
            transfer(host, client, transaction(1))
            cut_file.touch()
            if second_watched:
                assert armed.wait(TIMEOUT), "relay did not arm the cut"
                transfer(client, host, ack(1))
                ended(host)
                ended(client)
            else:
                first[0].join(TIMEOUT)
                assert not first[0].is_alive(), "the first connection's watcher did not finish"
                for seq in (2, 3):
                    wire = transaction(seq)
                    host.sendall(wire)
                    received = client.recv(len(wire), socket.MSG_WAITALL)
                    assert received == wire, f"the first connection's watcher closed the second before {seq}"
                client.shutdown(socket.SHUT_WR)
                ended(host)
                host.shutdown(socket.SHUT_WR)
                ended(client)
        for thread in watchers():
            thread.join(TIMEOUT)
        assert not watchers(), "a cut watcher did not finish"

    events = [json.loads(line)["event"] for line in log_path.read_text().splitlines()]
    expected = int(second_watched)
    found = (events.count("cut-armed"), events.count("cut"), relay.errors)
    assert found == (expected, expected, []), (
        f"the first connection's watcher marked the second: cut-armed, cut, errors = {found}"
    )
    print(f"pass relay early first end leaves the {label} second connection alone")


def main(directory):
    secret = b"fixture-test-credential"
    hello_payload = b'{"type":"hello","credential":"' + secret + b'"}'
    hello = frame(1, hello_payload, True)
    private_payload = b'{"type":"other","nested":{"credential":"' + secret + b'"}}'
    private = frame(1, private_payload, True)
    ordinary = frame(1, b'{"type":"control"}')
    large = frame(2, b"x" * 65536)

    def passthrough(peers):
        with peers.connect() as (client, host):
            transfer(client, host, hello)
            transfer(client, host, private)
            transfer(host, client, transaction(1))
            transfer(client, host, ack(1))
            transfer(host, client, ordinary)
            transfer(host, client, large)
            transfer(host, client, frame(9, b"ping"))
            transfer(client, host, frame(10, b"ping", True))
            client.shutdown(socket.SHUT_WR)
            ended(host)
            host.shutdown(socket.SHUT_WR)
            ended(client)

    rows = run_case(directory, "unchanged bytes and credential privacy", passthrough)
    serialized = json.dumps(rows)
    assert secret.decode() not in serialized
    for value in (hello, hello_payload, private, private_payload):
        assert hashlib.sha256(value).hexdigest() not in serialized
    for wire in (transaction(1), ack(1), ordinary, large, frame(9, b"ping"), frame(10, b"ping", True)):
        records = [row for row in rows if row.get("sha256") == hashlib.sha256(wire).hexdigest()]
        assert [row["side"] for row in records] == ["received", "forwarded"]
    assert len(rows) == 12, "credential-bearing text was recorded"
    assert not any(row["event"] == "fault" for row in rows)
    print("pass relay unchanged bytes and credential privacy")

    def malformed(peers):
        with peers.connect() as (client, host):
            for seq in (1, 2, 3):
                wire = transaction(seq)
                transfer(host, client, wire, wire[:-1] + b"\x09" if seq == 2 else wire)
                transfer(client, host, ack(seq))

    rows = run_case(directory, "malformed once", malformed, "--fault", "malformed:2")
    faults = [row for row in rows if row["event"] == "fault"]
    assert len(faults) == 1 and faults[0]["transaction"] == 2
    changed = [row for row in rows if row.get("record") == "transaction" and row.get("seq") == 2]
    assert [row["sha256"] for row in changed] == [hashlib.sha256(wire).hexdigest() for wire in
        (transaction(2), transaction(2)[:-1] + b"\x09")]
    print("pass relay malformed once")

    def drop(peers):
        with peers.connect() as (client, host):
            for seq in (1, 2):
                transfer(host, client, transaction(seq))
                transfer(client, host, ack(seq))
            ended(host)
            ended(client)

    rows = run_case(directory, "drop once after second submitted", drop, "--fault", "drop:2")
    faults = [row for row in rows if row["event"] == "fault"]
    assert len(faults) == 1 and faults[0]["submitted"] == 2
    assert sum(row.get("stage") == "submitted" and row.get("side") == "forwarded" for row in rows) == 2
    print("pass relay drop once after second submitted")

    cut_file = directory / "cut-relay"
    cut_name = "cut file waits for submitted, once, and reconnects"

    def request_cut(name, path, *sockets):
        # The connection must stay open while the relay takes note of the request.
        log = directory / f"relay-{name}.jsonl"
        deadline = time.monotonic() + TIMEOUT
        path.touch()
        while '"cut-armed"' not in log.read_text():
            assert not select.select(sockets, [], [], 0.02)[0], "relay cut mid-picture"
            assert time.monotonic() < deadline, "relay did not take the cut request"
        assert not select.select(sockets, [], [], 0.1)[0], "relay cut mid-picture"

    def cut(peers):
        with peers.connect() as (client, host):
            transfer(host, client, transaction(1))
            request_cut(cut_name, cut_file, client, host)
            transfer(client, host, ack(1))
            ended(host)
            ended(client)
        with peers.connect() as (client, host):
            transfer(host, client, transaction(1))
            transfer(client, host, ack(1))

    rows = run_case(directory, cut_name, cut, "--cut-file", str(cut_file))
    cuts = [i for i, row in enumerate(rows) if row["event"] == "cut"]
    assert len(cuts) == 1
    before = rows[cuts[0] - 1]
    assert (before.get("stage"), before.get("side"), before.get("seq")) == ("submitted", "forwarded", 1)
    print(f"pass relay {cut_name}")

    idle_file = directory / "cut-relay-idle"
    idle_name = "cut without a submitted fails"

    def idle(peers):
        with peers.connect() as (client, host):
            transfer(host, client, transaction(1))
            request_cut(idle_name, idle_file, client, host)
            ended(host)
            ended(client)

    rows = run_case(directory, idle_name, idle, "--cut-file", str(idle_file), "--cut-wait", "0.5",
                    failure="no submitted acknowledgement arrived to cut after")
    assert not any(row["event"] == "cut" for row in rows)
    print(f"pass relay {idle_name}")
    cut_race(directory)
    cut_race(directory, "drop", 1)
    cut_race(directory, "drop", 2)
    early_end(directory, True)
    early_end(directory, False)
    print("10 relay cases passed")


if __name__ == "__main__":
    if len(sys.argv) == 2:
        main(Path(sys.argv[1]))
    else:
        failures = []
        for mode, target in (("cut", 1), ("drop", 1), ("drop", 2)):
            try:
                cut_race(Path(sys.argv[1]), mode, target)
            except AssertionError as error:
                failures.append(f"{mode}-{target}: {error}")
        for failure in failures:
            print(f"FAIL: {failure}")
        assert not failures, failures

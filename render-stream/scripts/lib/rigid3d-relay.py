#!/usr/bin/env python3
"""Loopback WebSocket relay for the rigid3d fixture, including one-shot controls."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import socket
import struct
import threading
import time

# The fixture scripts have hyphenated names for their CLI entry points.
WAIT_SPEC = importlib.util.spec_from_file_location("rigid3d_wait", Path(__file__).with_name("rigid3d-wait.py"))
wait_helpers = importlib.util.module_from_spec(WAIT_SPEC)
WAIT_SPEC.loader.exec_module(wait_helpers)

UP = "receiver-to-host"
DOWN = "host-to-receiver"
MAGIC = b"GRSO\r\n\x1a\n"


def exact(sock, count):
    data = bytearray()
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            raise EOFError()
        data.extend(chunk)
    return bytes(data)


def http_header(sock):
    data = bytearray()
    while not data.endswith(b"\r\n\r\n"):
        data.extend(exact(sock, 1))
        if len(data) > 65536:
            raise RuntimeError("oversized upgrade")
    return bytes(data)


class Frame:
    def __init__(self, head, mask, body):
        self.head = head
        self.mask = mask
        self.body = body

    @property
    def opcode(self):
        return self.head[0] & 15

    @property
    def payload(self):
        if not self.mask:
            return self.body
        return bytes(value ^ self.mask[i % 4] for i, value in enumerate(self.body))

    @property
    def wire(self):
        return self.head + self.mask + self.body

    def changed_last_byte(self):
        payload = self.payload
        if not payload or self.mask:
            raise RuntimeError("expected a nonempty unmasked transaction")
        return Frame(self.head, self.mask, payload[:-1] + b"\x09")


def read_frame(sock, prefix=b""):
    # A measured late-submit prefix is already read from TCP; consume it first.
    def take(n):
        nonlocal prefix
        data, prefix = prefix[:n], prefix[n:]
        return data + exact(sock, n - len(data))

    head = take(2)
    size = head[1] & 127
    if size == 126:
        head += take(2)
        size = int.from_bytes(head[2:], "big")
    elif size == 127:
        head += take(8)
        size = int.from_bytes(head[2:], "big")
    mask = take(4) if head[1] & 128 else b""
    frame = Frame(head, mask, take(size))
    if prefix:
        raise RuntimeError("unexpected extra held bytes")
    return frame


def metadata(frame):
    payload = frame.payload
    if frame.opcode == 1:
        try:
            row = json.loads(payload)
            if isinstance(row, dict) and row.get("type") == "ack":
                return {k: row[k] for k in ("stream_id", "seq", "stage")}
        except (ValueError, KeyError):
            pass
    if frame.opcode == 2:
        if payload.startswith(MAGIC):
            payload = payload[len(MAGIC):]
        if len(payload) >= 8:
            length, meta_size = struct.unpack_from("<II", payload)
            if length + 4 == len(payload) and meta_size <= length - 4:
                try:
                    row = json.loads(payload[8:8 + meta_size])
                    if row.get("type") in ("transaction", "end"):
                        return {"record": row["type"], **({"seq": row["seq"]} if "seq" in row else {})}
                except (ValueError, AttributeError):
                    pass
    return {}


def is_filler(frame):
    return frame.opcode == 1 and bool(frame.body) and frame.payload == b"R" * len(frame.body)


def private_text(frame):
    if frame.opcode != 1:
        return False
    try:
        row = json.loads(frame.payload)
    except ValueError:
        return False
    # Hello records can contain authentication data, including in the view.
    # Also suppress any other JSON record carrying credential fields.
    def private(value):
        if isinstance(value, dict):
            kind = value.get("type")
            return (isinstance(kind, str) and kind.endswith("hello") or
                    any(key.lower() in ("credential", "token", "authorization", "password") or
                        private(child) for key, child in value.items()))
        if isinstance(value, list):
            return any(private(child) for child in value)
        return False
    return private(row)


def tcp_queues(sock):
    # Match both ends of this exact loopback socket.
    def endpoint(address):
        return f"{socket.inet_aton(address[0])[::-1].hex().upper()}:{address[1]:04X}"

    local, remote = endpoint(sock.getsockname()), endpoint(sock.getpeername())
    queues = {}
    for line in Path("/proc/net/tcp").read_text().splitlines()[1:]:
        columns = line.split()
        pair = tuple(columns[1:3])
        if pair in ((local, remote), (remote, local)):
            queues[pair] = tuple(int(value, 16) for value in columns[4].split(":"))
    return queues[(remote, local)][0], queues[(local, remote)][1]


def delivered_queues(sock):
    """Bytes this side has not had acknowledged, and bytes the peer has not read."""
    def endpoint(address):
        return f"{socket.inet_aton(address[0])[::-1].hex().upper()}:{address[1]:04X}"

    local, remote = endpoint(sock.getsockname()), endpoint(sock.getpeername())
    queues = {}
    for line in Path("/proc/net/tcp").read_text().splitlines()[1:]:
        columns = line.split()
        queues[tuple(columns[1:3])] = [int(value, 16) for value in columns[4].split(":")]
    return queues[(local, remote)][0], queues[(remote, local)][1]


def kernel_prefix(sock):
    data = bytearray()
    deadline = time.monotonic() + 4
    while True:
        sock.settimeout(max(0.001, deadline - time.monotonic()))
        part = sock.recv(65536)
        if not part:
            raise EOFError("transport closed during pause")
        data.extend(part)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_QUICKACK, 1)
        if tcp_queues(sock) == (0, 0):
            sock.settimeout(60)
            return bytes(data)


def filler_prefix(data, count):
    """Measure complete masked filler frames and the unfinished submitted suffix."""
    offset = 0
    complete = 0
    while complete < count and offset + 8 <= len(data):
        head = data[offset:offset + 4]
        if head[:2] != b"\x81\xfe":
            break
        size = int.from_bytes(head[2:], "big")
        end = offset + 8 + size
        if end > len(data):
            break
        frame = Frame(head, data[offset + 4:offset + 8], data[offset + 8:end])
        if not is_filler(frame):
            break
        complete += 1
        offset = end
    return complete, offset, data[offset:]


class Relay:
    def __init__(self, args, log):
        self.args = args
        self.log = log
        self.lock = threading.Lock()
        self.ordinal = 0
        self.transactions = 0
        self.submitted = 0
        self.fault_done = False
        self.cut_done = False
        self.errors = []

    def note(self, event, **fields):
        with self.lock:
            self.ordinal += 1
            print(json.dumps(dict(ordinal=self.ordinal, t_us=time.monotonic_ns() // 1000,
                                  event=event, **fields)), file=self.log, flush=True)

    def record(self, frame, direction, side, **extra):
        # Never retain a digest or contents of the credential-bearing hello.
        if private_text(frame):
            return
        fields = metadata(frame)
        if frame.opcode == 8 and len(frame.body) >= 2:
            fields["close_code"] = int.from_bytes(frame.payload[:2], "big")
        self.note("frame", direction=direction, side=side, opcode=frame.opcode,
                  length=len(frame.body), sha256=hashlib.sha256(frame.wire).hexdigest(),
                  **fields, **extra)

    def forward(self, sock, frame, direction, **extra):
        self.record(frame, direction, "forwarded", **extra)
        sock.sendall(frame.wire)

    def late_prefix(self, client):
        directory = self.args.observations
        def waiting():
            return next((row for row in wait_helpers.records(directory / "observations.jsonl")
                         if row["event"] in ("submit_waiting", "submit_probe") and row.get("seq") == 2), None)
        row = wait_helpers.wait_for(directory, waiting, 10)
        if row["event"] == "submit_probe":
            # Below the stall offset. Three frames still fit the receiver's 64 KiB send buffer.
            self.retry(row["filler_wire_bytes"] + 3 * 16392)
        prefix = kernel_prefix(client)
        count, consumed, ack = filler_prefix(prefix, row["filler_frames"])
        size = row["buffered"] + 6
        partial = (count == row["filler_frames"] and consumed == row["filler_wire_bytes"]
                   and 0 < len(ack) < size <= 131 and ack[0] == 0x81
                   and (len(ack) == 1 or ack[1] == 0x80 | (size - 6)))
        self.note("submit_prefix", bytes_read=len(prefix), filler_wire_bytes=row["filler_wire_bytes"],
                  ack_prefix_bytes=len(ack), ack_frame_bytes=size, complete_filler_frames=count)
        if not partial:
            self.retry(max(134, len(prefix) - 24))
        self.args.finish_file.touch(exist_ok=False)
        # The host-to-receiver worker releases the receiver after forwarding end.
        if not self.resumed.wait(4):
            raise TimeoutError("end record did not arrive within the submit hold")
        return ack

    def retry(self, size):
        (self.args.observations / "retry-fill-wire-bytes.txt").write_text(f"{size}\n")
        raise RuntimeError("inconclusive: partial submit measurement requires retry")

    def bridge(self, client, host):
        self.resumed = threading.Event()
        # One per connection: a cut watcher can outlive its own.
        closing = threading.Event()
        cut_enabled = bool(self.args.cut_file and not self.cut_done)
        drop_enabled = bool(self.args.fault and self.args.fault.startswith("drop:") and not self.fault_done)
        cut_armed = False
        cut_applied = threading.Event()
        cut_state = threading.Lock()
        forwarding = threading.Lock()
        def stop():
            closing.set()
            for sock in (client, host):
                try:
                    sock.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
        def cut_when_requested():
            nonlocal cut_armed
            try:
                wait_helpers.wait_for(self.args.cut_file.parent, lambda: self.args.cut_file.exists(), 300)
            except TimeoutError:
                return
            # The receiver treats a loss during a send as terminal, so cut between pictures.
            with cut_state:
                if closing.is_set():
                    return
                self.note("cut-armed")
                cut_armed = True
            if not cut_applied.wait(self.args.cut_wait) and not closing.is_set():
                self.errors.append("no submitted acknowledgement arrived to cut after")
                stop()

        def pump(source, destination, direction):
            prefix = b""
            try:
                while not closing.is_set():
                    frame = read_frame(source, prefix)
                    prefix = b""
                    fields = metadata(frame)
                    if self.args.late_ack and direction == UP and is_filler(frame):
                        raise RuntimeError("filler arrived outside measured submit hold")
                    self.record(frame, direction, "received")
                    if direction == DOWN and fields.get("record") == "transaction":
                        self.transactions += 1
                        if self.args.fault == f"malformed:{self.transactions}" and not self.fault_done:
                            frame = frame.changed_last_byte()
                            self.fault_done = True
                            self.note("fault", kind="malformed", transaction=self.transactions)
                    if (cut_enabled or drop_enabled) and direction == DOWN:
                        with forwarding:
                            if closing.is_set():
                                return
                            self.forward(destination, frame, direction)
                    elif ((cut_enabled or drop_enabled) and direction == UP
                          and fields.get("stage") == "submitted"):
                        # Decide before returning credit; hold downstream delivery until cut.
                        with forwarding:
                            if closing.is_set():
                                return
                            self.submitted += 1
                            with cut_state:
                                cut = cut_enabled and cut_armed
                            drop = drop_enabled and self.args.fault == f"drop:{self.submitted}"
                            self.forward(destination, frame, direction)
                            if cut or drop:
                                if cut:
                                    self.cut_done = True
                                    self.note("cut", reason="cut-file", seq=fields.get("seq"))
                                else:
                                    self.fault_done = True
                                    self.note("fault", kind="drop", submitted=self.submitted)
                                stop()
                                cut_applied.set()
                                return
                    else:
                        self.forward(destination, frame, direction)
                        if direction == UP and fields.get("stage") == "submitted":
                            self.submitted += 1
                    if (self.args.late_ack and direction == UP and fields.get("stage") == "applied"
                            and fields.get("seq") == 2):
                        prefix = self.late_prefix(client)
                    if self.args.late_ack and direction == DOWN and fields.get("record") == "end":
                        # The capture tap records the host end after enqueuing it.
                        def host_end():
                            return any(row.get("event") == "end"
                                       for path in self.args.tap.glob("live-*.jsonl")
                                       for row in wait_helpers.records(path))
                        wait_helpers.wait_for(self.args.tap, host_end, 2)
                        if self.args.late_ack == "close":
                            self.forward(destination, Frame(b"\x88\x02", b"", b"\x03\xe8"),
                                         DOWN, relay_made=True)
                        unsent, unread = delivered_queues(destination)
                        self.note("resume", unacknowledged_bytes=unsent, receiver_unread_bytes=unread)
                        (self.args.observations / "resume-submit-poll").touch(exist_ok=False)
                        self.resumed.set()
            except (EOFError, ConnectionResetError, BrokenPipeError):
                # Let the other direction drain normally after a half-close.
                try:
                    destination.shutdown(socket.SHUT_WR)
                except OSError:
                    pass
            except Exception as error:
                if not closing.is_set():
                    self.errors.append(str(error))
                stop()
        host.sendall(http_header(client))
        client.sendall(http_header(host))
        if cut_enabled:
            threading.Thread(target=cut_when_requested, daemon=True).start()
        threads = [threading.Thread(target=pump, args=(client, host, UP)),
                   threading.Thread(target=pump, args=(host, client, DOWN))]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        stop()

    def serve(self):
        with socket.socket() as listener:
            if self.args.late_ack:
                listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            listener.settimeout(60)
            print(listener.getsockname()[1], flush=True)
            if self.args.start_file:
                # The connection waits in the backlog until the runner has checked the display.
                wait_helpers.wait_for(self.args.start_file.parent, self.args.start_file.exists, 60)
            for _ in range(2 if self.args.cut_file else 1):
                client, _ = listener.accept()
                with client, socket.create_connection(("127.0.0.1", self.args.port), timeout=60) as host:
                    client.settimeout(60)
                    # A small frame must not wait for the peer to acknowledge the one before it.
                    for sock in (client, host):
                        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    self.bridge(client, host)
                if self.errors:
                    raise RuntimeError(self.errors[0])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--fault")
    parser.add_argument("--start-file", type=Path)
    parser.add_argument("--cut-file", type=Path,
                        help="once this file exists, cut after the next forwarded submitted")
    parser.add_argument("--cut-wait", type=float, default=10)
    parser.add_argument("--late-ack", choices=["close", "end"])
    parser.add_argument("--observations", type=Path)
    parser.add_argument("--finish-file", type=Path)
    parser.add_argument("--tap", type=Path)
    args = parser.parse_args()
    if args.late_ack and not (args.observations and args.finish_file and args.tap):
        parser.error("late acknowledgement requires observation, finish and tap paths")
    if args.fault:
        name, _, index = args.fault.partition(":")
        if name not in ("malformed", "drop") or not index.isdecimal() or int(index) < 1:
            parser.error("invalid fault")
    if sum(bool(v) for v in (args.fault, args.cut_file, args.late_ack)) > 1:
        parser.error("select at most one control")
    with args.out.open("x") as log:
        Relay(args, log).serve()


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Loopback WebSocket relay for the rigid3d fixture, including one-shot controls."""
import argparse
import collections
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import signal
import socket
import struct
import threading
import time
from types import SimpleNamespace

# The fixture scripts have hyphenated names for their CLI entry points.
WAIT_SPEC = importlib.util.spec_from_file_location("rigid3d_wait", Path(__file__).with_name("rigid3d-wait.py"))
wait_helpers = importlib.util.module_from_spec(WAIT_SPEC)
WAIT_SPEC.loader.exec_module(wait_helpers)

UP = "receiver-to-host"
DOWN = "host-to-receiver"
MAGIC = b"GRSO\r\n\x1a\n"


def now_us():
    return time.monotonic_ns() // 1000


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
    """Read one frame. A failure carries the bytes of it read so far as bytes_read."""
    # A measured late-submit prefix is already read from TCP; consume it first.
    data = bytearray(prefix)
    offset = 0

    def take(n):
        nonlocal offset
        end = offset + n
        while len(data) < end:
            chunk = sock.recv(end - len(data))
            if not chunk:
                raise EOFError()
            data.extend(chunk)
        part, offset = bytes(data[offset:end]), end
        return part

    try:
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
    except Exception as error:
        error.bytes_read = len(data)
        raise
    if len(data) > offset:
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


def kernel_prefix(sock, data):
    """Read until both TCP queues are empty, into data so that a failure keeps it."""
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
    """Relay the connections and journal every frame it reads.

    Each received frame gets one later row: forwarded once sendall returned, or
    undelivered. A frame cut off part way gets a truncated row. Rows are written
    in ordinal order; a delivery holds its ordinal and start time while it sends.
    Credential-bearing frames get no row.
    """

    def __init__(self, args, log):
        self.args = args
        self.log = log
        self.lock = threading.Lock()
        self.ordinal = 0
        self.connection = 0
        self.pending = collections.deque()
        self.transactions = 0
        self.submitted = 0
        self.fault_done = False
        self.cut_done = False
        self.errors = []

    def reserve(self, event, **fields):
        """Take the next ordinal and time for a row that is written once resolved."""
        with self.lock:
            self.ordinal += 1
            slot = SimpleNamespace(resolved=False, row=dict(ordinal=self.ordinal, t_us=now_us(),
                                                            event=event, **fields))
            self.pending.append(slot)
        return slot

    def resolve(self, slot):
        """Write every row whose turn has come. No send happens under this lock."""
        with self.lock:
            slot.resolved = True
            while self.pending and self.pending[0].resolved:
                print(json.dumps(self.pending.popleft().row), file=self.log, flush=True)

    def terminate(self, number, _frame):
        """End on a signal with every resolved row written, also those behind an unresolved one.

        That one is left out, so a row behind it shows its ordinal as missing.
        """
        signal.signal(number, signal.SIG_IGN)
        self.lock.acquire()  # held to the end, so no row can follow these
        for slot in self.pending:
            if slot.resolved:
                print(json.dumps(slot.row), file=self.log, flush=True)
        signal.signal(number, signal.SIG_DFL)
        os.kill(os.getpid(), number)

    def note(self, event, **fields):
        self.resolve(self.reserve(event, **fields))

    def frame_fields(self, frame, **extra):
        # Never retain a digest or contents of the credential-bearing hello.
        if private_text(frame):
            return None
        fields = metadata(frame)
        if frame.opcode == 8 and len(frame.body) >= 2:
            fields["close_code"] = int.from_bytes(frame.payload[:2], "big")
        return dict(opcode=frame.opcode, length=len(frame.body),
                    sha256=hashlib.sha256(frame.wire).hexdigest(), **fields, **extra,
                    connection=self.connection)

    def received(self, frame, direction):
        fields = self.frame_fields(frame)
        if fields is not None:
            self.note("frame", direction=direction, side="received", **fields)

    def discard(self, frame, direction):
        """Close the account of a complete frame that will not be delivered."""
        fields = self.frame_fields(frame)
        if fields is not None:
            # No delivery begins, so the row has one time.
            slot = self.reserve("undelivered", direction=direction, **fields, error="discarded")
            slot.row["failed_us"] = slot.row["t_us"]
            self.resolve(slot)

    def truncated(self, direction, bytes_read):
        # The frame can be a hello, so only its size so far is kept.
        if bytes_read:
            self.note("truncated", direction=direction, bytes_read=bytes_read,
                      connection=self.connection)

    def forward(self, sock, frame, direction, **extra):
        fields = self.frame_fields(frame, **extra)
        if fields is None:
            sock.sendall(frame.wire)
            return
        slot = self.reserve("frame", direction=direction, side="forwarded", **fields)
        try:
            sock.sendall(frame.wire)
        except BaseException as error:
            del slot.row["side"]
            slot.row.update(event="undelivered", error=type(error).__name__, failed_us=now_us())
            self.resolve(slot)
            raise
        slot.row["sent_us"] = now_us()
        self.resolve(slot)

    def abandon(self, data):
        """Journal what a submit hold read past its filler and will not deliver."""
        rest = filler_prefix(bytes(data), len(data))[2]
        source = SimpleNamespace(recv=io.BytesIO(rest).read)
        while True:
            try:
                frame = read_frame(source)
            except EOFError as error:
                return self.truncated(UP, error.bytes_read)
            self.received(frame, UP)
            self.discard(frame, UP)

    def late_prefix(self, client):
        directory = self.args.observations
        def waiting():
            return next((row for row in wait_helpers.records(directory / "observations.jsonl")
                         if row["event"] in ("submit_waiting", "submit_probe") and row.get("seq") == 2), None)
        row = wait_helpers.wait_for(directory, waiting, 10)
        if row["event"] == "submit_probe":
            # Below the stall offset. Three frames still fit the receiver's 64 KiB send buffer.
            self.retry(row["filler_wire_bytes"] + 3 * 16392)
        read = bytearray()
        try:
            prefix = kernel_prefix(client, read)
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
        except Exception:
            self.abandon(read)
            raise

    def retry(self, size):
        (self.args.observations / "retry-fill-wire-bytes.txt").write_text(f"{size}\n")
        raise RuntimeError("inconclusive: partial submit measurement requires retry")

    def bridge(self, client, host):
        self.connection += 1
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
            held = None  # a complete frame that no delivery has taken yet

            def deliver():
                nonlocal held
                taken, held = held, None
                self.forward(destination, taken, direction)

            try:
                while not closing.is_set():
                    try:
                        frame = read_frame(source, prefix)
                    except Exception as error:
                        self.truncated(direction, getattr(error, "bytes_read", 0))
                        raise
                    prefix = b""
                    fields = metadata(frame)
                    self.received(frame, direction)
                    held = frame
                    if self.args.late_ack and direction == UP and is_filler(frame):
                        raise RuntimeError("filler arrived outside measured submit hold")
                    if direction == DOWN and fields.get("record") == "transaction":
                        self.transactions += 1
                        if self.args.fault == f"malformed:{self.transactions}" and not self.fault_done:
                            frame = held = frame.changed_last_byte()
                            self.fault_done = True
                            self.note("fault", kind="malformed", transaction=self.transactions)
                    if (cut_enabled or drop_enabled) and direction == DOWN:
                        with forwarding:
                            if closing.is_set():
                                return
                            deliver()
                    elif ((cut_enabled or drop_enabled) and direction == UP
                          and fields.get("stage") == "submitted"):
                        # Decide before returning credit. Only this pump counts submitted here.
                        # An acknowledgement that triggers nothing is delivered without
                        # forwarding, so a blocked send in either direction leaves the other
                        # running. The one that triggers holds it until the connection is
                        # stopped: the cut falls between deliveries, so this one can wait for
                        # a downstream delivery already under way, and no later one begins.
                        if closing.is_set():
                            return
                        self.submitted += 1
                        with cut_state:
                            cut = cut_enabled and cut_armed
                        drop = drop_enabled and self.args.fault == f"drop:{self.submitted}"
                        if not (cut or drop):
                            deliver()
                        else:
                            with forwarding:
                                if closing.is_set():
                                    return
                                deliver()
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
                        deliver()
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
                # Closing between reads can leave a measured prefix that no read finishes.
                self.truncated(direction, len(prefix))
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
            finally:
                if held is not None:
                    self.discard(held, direction)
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
        relay = Relay(args, log)
        signal.signal(signal.SIGTERM, relay.terminate)
        relay.serve()


if __name__ == "__main__":
    main()

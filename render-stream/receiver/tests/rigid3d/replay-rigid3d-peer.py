#!/usr/bin/env python3
"""Serve the native wire vectors and verify the exact WebSocket ACK prefixes."""
import argparse
import base64
import ctypes
import hashlib
import json
import os
import re
import select
import socket
import struct
import sys
import time
import zlib
from pathlib import Path

VECTORS = Path(__file__).resolve().parents[3] / "rs-core/test/rigid3d"
STAGES = ("received", "applied", "submitted")
FILLER = b"R" * 16_384
MAX_FILLER_FRAMES = 512
PARTIAL_STEP_FRAMES = 3
SUBMIT_TIMEOUT_US = 5_000_000
PARTIAL = ("submit-partial-timeout", "submit-partial-peer-close")
PEER_CLOSE_CODES = {"submit-peer-close": 1000, "submit-partial-peer-close": 1000,
                    "submit-peer-close-policy": 1008}
PEER_CLOSE = tuple(PEER_CLOSE_CODES)
END_DRAIN = ("submit-end-same-poll", "submit-end-before-drain")
# RS_RECEIVER_QUIT_AFTER_S ends the session while the submitted ACK is still queued.
QUIT_UNSENT = ("submit-quit", "submit-end-quit")
QUIT_AFTER_US = 3_000_000
QUIT_UNSENT_DETAIL = "submitted ACK was not sent when the quit timer ended the session"
END_LOSS = ("submit-end-disconnect", "submit-end-timeout", "submit-end-quit", "submit-end-peer-close")
# The receiver sees the peer's CLOSE before it closes itself.
END_PEER_DRAW = ("end-before-draw", "end-peer-close")
END_DRAW = (*END_PEER_DRAW, "end-with-picture")
END_FETCH = "end-fetch-close"
# Ends by the peer or the transport after the end record, with loss reconnect on: the close code
# the report keeps and, for a failure, what the text names as unfinished.
END_CLOSES = {
    "end-peer-close": (1000, None),
    "submit-end-disconnect": (-1, "an acknowledgement not known to be sent"),
    "submit-end-peer-close": (1000, "an acknowledgement not known to be sent"),
    END_FETCH: (1000, "a picture still being fetched or retried"),
}
# A texture that only HTTP can deliver; the peer reads its GET and never answers.
FETCH_PATH = "/replay-resources/sha256/"
FETCH_HASH = hashlib.sha256(b"never delivered").hexdigest()
END_SUCCESS = (*END_DRAIN, *END_DRAW)
END_CONTROLS = (*END_SUCCESS, *END_LOSS)
BACKPRESSURE = ("submit-drain", "submit-disconnect", "submit-timeout", "submit-quit", "submit-overrun",
                "submit-cross-deadline", "submit-partial-timeout", *PEER_CLOSE, *END_DRAIN, *END_LOSS)
DRAIN_SUCCESS = ("submit-drain", "submit-cross-deadline")
MIN_BUFFERED = dict.fromkeys(("submit-timeout", "submit-end-timeout", *QUIT_UNSENT), 2 * 1024 * 1024)
BACKPRESSURE_CLOSE_CODES = {**PEER_CLOSE_CODES, "submit-end-peer-close": END_CLOSES["submit-end-peer-close"][0]}
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
PNG_END = bytes.fromhex("0000000049454e44ae426082")
HELLO_FAILURES = {
    "hello-failure": "native encoder rejected the rigid3d offer",
    "early-grant": "binary record queued before the rigid3d offer",
}
FAILURES = {
    "item-meta": "item-meta-unexpected",
    "overrun": "rigid3d-credit-overrun",
    "malformed": "rigid3d-world",
    "apply-failure": "rigid3d-apply",
    "draw-failure": "rigid3d-draw",
    "png-short-write-failure": "rigid3d-draw",
    "send-failure": "rigid3d-send",
    "observer-failure": "rigid3d-observer",
    "disconnect": "live-disconnected",
    "recovery-malformed": "rigid3d-world",
    "ready-short-write-failure": "rigid3d-observer",
    "invalidate-short-write-failure": "rigid3d-observer",
    "submit-disconnect": "live-disconnected",
    "submit-timeout": "rigid3d-send-timeout",
    "submit-end-disconnect": "live-disconnected",
    "submit-end-timeout": "rigid3d-send-timeout",
    **dict.fromkeys(QUIT_UNSENT, "rigid3d-send"),
    "submit-end-peer-close": "live-disconnected",
    END_FETCH: "live-disconnected",
    "submit-overrun": "rigid3d-credit-overrun",
    "submit-partial-timeout": "rigid3d-send-timeout",
    **dict.fromkeys(PEER_CLOSE, "live-disconnected"),
    "submit-peer-close-policy": "host-error",
    **dict.fromkeys(HELLO_FAILURES, "rigid3d-hello"),
}
RECOVERY = ("prediction-recovery", "recovery-malformed")
RECONNECT = ("reset", "disconnect-before-draw")
# Ends by RS_RECEIVER_QUIT_AFTER_S with a picture up; quit_frames.gd saves the frames around it.
QUIT = "quit-after"
LEGS = ("normal", "reverse", "no-depth", "yaw", *RECONNECT, RECOVERY[0], *DRAIN_SUCCESS, *END_SUCCESS, QUIT, *FAILURES)


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def read_exact(sock, count):
    out = bytearray()
    while len(out) < count:
        data = sock.recv(count - len(out))
        if not data:
            raise EOFError("WebSocket transport closed")
        out.extend(data)
    return bytes(out)


def packet(opcode, data):
    size = len(data)
    require(size <= 65535, "oversized replay frame")
    length = bytes([size]) if size < 126 else b"\x7e" + struct.pack(">H", size)
    return bytes([0x80 | opcode]) + length + data


def read_packet(sock):
    first, second = read_exact(sock, 2)
    require(first in (0x81, 0x88) and second >= 128, "unexpected client WebSocket frame")
    size = second & 127
    require(size != 127, "oversized client WebSocket frame")
    if size == 126:
        size, = struct.unpack(">H", read_exact(sock, 2))
    mask = read_exact(sock, 4)
    data = read_exact(sock, size)
    return first & 15, bytes(value ^ mask[i % 4] for i, value in enumerate(data))


def upgrade_transport(sock, queued=b""):
    request = bytearray()
    while not request.endswith(b"\r\n\r\n"):
        require(len(request) < 8192, "oversized upgrade request")
        request.extend(read_exact(sock, 1))
    start, *lines = request.decode("ascii").strip().split("\r\n")
    headers = dict((key.lower(), value.strip()) for key, value in (line.split(":", 1) for line in lines))
    require(start == "GET /replay HTTP/1.1", f"unexpected request line {start!r}")
    require(headers.get("sec-websocket-protocol") == "render-stream.24", "wrong WebSocket subprotocol")
    key = headers["sec-websocket-key"] + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
    accept = base64.b64encode(hashlib.sha1(key.encode("ascii")).digest()).decode("ascii")
    sock.sendall(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                  f"Sec-WebSocket-Accept: {accept}\r\nSec-WebSocket-Protocol: render-stream.24\r\n\r\n").encode("ascii") + queued)


def upgrade(sock):
    upgrade_transport(sock)
    opcode, hello = read_packet(sock)
    require(opcode == 1 and hello == (VECTORS / "hello.txt").read_bytes().rstrip(b"\n"),
            f"native hello differs from the golden: {hello!r}")
    return json.loads(hello)


def replay_records(leg, generation):
    if generation == 2:
        vector = "reconnect.rs24"
    else:
        vector = "yaw.rs24" if leg == "yaw" else "replay.rs24"
    data = (VECTORS / vector).read_bytes()
    require(data[:8] == b"GRSO\r\n\x1a\n", "wrong replay magic")
    offset = 8
    records = []
    while offset < len(data):
        length, = struct.unpack_from("<I", data, offset)
        end = offset + 4 + length
        require(offset < end <= len(data), "truncated replay record")
        records.append(data[offset:end])
        offset = end
    require(records and len(records[0]) >= 12, f"{vector}: missing or truncated session")
    session, *pictures = records
    meta_len, = struct.unpack_from("<I", session, 4)
    meta_end = 8 + meta_len
    require(meta_end <= len(session) - 4, f"{vector}: truncated session metadata")
    meta = json.loads(session[8:meta_end])
    require(isinstance(meta, dict) and meta.get("type") == "session"
            and meta.get("protocol") == "render-stream/24", f"{vector}: wrong replay session")
    stream = meta.get("stream")
    stream_id = stream.get("stream_id") if isinstance(stream, dict) else None
    require(isinstance(stream_id, str) and re.fullmatch("[0-9a-f]{32}", stream_id),
            f"{vector}: invalid session stream_id {stream_id!r}")
    return data[:8] + session, pictures, stream_id


def frameless_blocks(text):
    body = struct.pack("<I", len(text)) + text + struct.pack("<I", 0)
    return struct.pack("<I", len(body)) + body


def end_record(session, pictures, fulls=1):
    sizes = [len(session) - 8, *map(len, pictures)]
    meta = dict(type="end", transactions=len(pictures), reason="shutdown", stats=dict(
        bytes_total=sum(sizes) + 8, encode_ns_total=0, snapshot_ns_total=0, diff_ns_total=0,
        max_record_bytes=max(sizes), full_transactions=fulls, patch_transactions=len(pictures) - fulls,
        resource_records=0, resource_bytes=0,
    ), blocks=[])
    return frameless_blocks(json.dumps(meta, separators=(",", ":")).encode("ascii"))


# The same valid unsolicited record that the ordinary constructor accepts in the wire tests.
ITEM_META = frameless_blocks(
    b'{"type":"item_meta","form":"full","grant":{"fields":["mouse_filter"],"groups":[],"meta_keys":[]},'
    b'"strings_from":0,"strings":[],"items":[[1,2]],"blocks":[]}'
)


class Peer:
    def __init__(self, sock, generation, log):
        self.sock = sock
        self.generation = generation
        self.stream_id = None
        self.log = log
        self.acks = []
        self.last_us = -1
        self.filler_limit = 0
        self.filler_read = 0
        self.note("hello", hello=upgrade(sock))

    def note(self, event, **fields):
        print(json.dumps(dict(event=event, generation=self.generation, **fields)), file=self.log, flush=True)

    def send(self, *records, label):
        self.sock.sendall(b"".join(packet(2, record) for record in records))
        self.note("sent", label=label, records=len(records))

    def read(self):
        opcode, data = read_packet(self.sock)
        while opcode == 1 and self.filler_limit and data == FILLER:
            self.count_filler()
            opcode, data = read_packet(self.sock)
        if opcode == 8:
            self.note("close", code=int.from_bytes(data[:2], "big"))
            try:
                self.sock.sendall(packet(8, data))
            except (BrokenPipeError, ConnectionResetError):
                pass
            return None
        return self.record_ack(data)

    def record_ack(self, data):
        message = json.loads(data)
        require(set(message) == {"type", "stream_id", "seq", "stage", "t_us"}
                and message["type"] == "ack"
                and self.stream_id is not None and message["stream_id"] == self.stream_id
                and type(message["seq"]) is int
                and type(message["t_us"]) is int
                and message["t_us"] >= self.last_us, f"unexpected ACK: {message}")
        self.last_us = message["t_us"]
        result = message["seq"], message["stage"]
        self.acks.append(result)
        self.note("ack", message=message)
        return result

    def count_filler(self):
        self.filler_read += 1
        require(self.filler_read <= self.filler_limit, "receiver exceeded the replay filler limit")

    def drain_filler(self, count):
        for _ in range(count):
            require(read_packet(self.sock) == (1, FILLER), "expected queued transport filler before the race poll")
            self.count_filler()

    def picture(self, record, seq):
        self.send(record, label=f"seq-{seq}")
        self.expect_acks(seq, STAGES)

    def expect_acks(self, seq, stages):
        for stage in stages:
            observed = self.read()
            require(observed == (seq, stage), f"expected ACK {(seq, stage)}, got {observed}")

    def expect_resync(self, seq):
        opcode, data = read_packet(self.sock)
        expected = dict(type="resync", stream_id=self.stream_id, seq=seq, reason="coding")
        require(opcode == 1 and json.loads(data) == expected,
                f"expected coding resync for seq {seq}, received opcode {opcode}: {data!r}")
        self.note("resync", message=expected)

    def close_first(self):
        """Send CLOSE 1000 and record the reply: an echo, unless the receiver had closed already."""
        self.sock.sendall(packet(8, struct.pack(">H", 1000)))
        self.note("sent_close", code=1000)
        try:
            opcode, data = read_packet(self.sock)
        except (EOFError, ConnectionResetError):
            self.note("eof")
            return
        require(opcode == 8, f"expected the reply to CLOSE, received opcode {opcode}: {data!r}")
        self.note("close", code=int.from_bytes(data[:2], "big"), reason=data[2:].decode("utf-8"))

    def finish(self, expected):
        try:
            while self.read() is not None:
                pass
        except EOFError:
            self.note("eof")
        except ConnectionResetError:
            self.note("reset")
        require(self.acks == expected, f"expected ACK prefix {expected}, got {self.acks}")


def replace_meta_bytes(record, old, new):
    meta_len, = struct.unpack_from("<I", record, 4)
    meta_end = 8 + meta_len
    meta = record[8:meta_end]
    require(len(old) == len(new) and meta.count(old) == 1, f"cannot replace {old!r}")
    return record[:8] + meta.replace(old, new) + record[meta_end:]


def split_record(record):
    """The metadata and block payloads of one length-prefixed record."""
    meta_len, = struct.unpack_from("<I", record, 4)
    meta = json.loads(record[8:8 + meta_len])
    offset = 12 + meta_len
    blocks = []
    for _ in meta["blocks"]:
        length, = struct.unpack_from("<I", record, offset)
        blocks.append(record[offset + 4:offset + 4 + length])
        offset += 4 + length
    require(offset == len(record), "record blocks do not fill the record")
    return meta, blocks


def join_record(meta, blocks):
    encoded = json.dumps(meta, separators=(",", ":")).encode("ascii")
    body = struct.pack("<I", len(encoded)) + encoded + struct.pack("<I", len(blocks))
    body += b"".join(struct.pack("<I", len(data)) + data for data in blocks)
    return struct.pack("<I", len(body)) + body


def fetch_session(session):
    """The vector session with its payloads served over HTTP."""
    meta, blocks = split_record(session[8:])
    meta["resources"].update(delivery="out-of-band", inline_max_bytes=0, fetch="http", http_path=FETCH_PATH)
    meta["features"]["ops"] = ["add_rect", "add_texture_rect"]
    meta["features"]["resources"] = ["texture_2d"]
    return session[:8] + join_record(meta, blocks)


def fetch_picture(record):
    """The vector's second picture with its HUD item also drawing the HTTP texture."""
    meta, blocks = split_record(record)
    item, = meta["items"]
    names = [block["name"] for block in meta["blocks"]]
    floats = names.index("cmd_f32")
    item["commands"].append(dict(op="add_texture_rect", tex=1, tile=False, transpose=False,
                                 f=len(blocks[floats]) // 4))
    blocks[floats] += struct.pack("<8f", 8, 8, 16, 16, 1, 1, 1, 1)
    meta["blocks"][floats]["count"] = len(blocks[floats]) // 16 * 4
    meta["textures"] = [dict(
        id=1, origin="created", adopted_content=None, kind="image", status="ok", reason=None,
        version=1, hash=FETCH_HASH, format="RGBA8", source_format=None, width=16, height=16,
        mipmaps=False, payload_bytes=1135, variants=[], canvas=None,
    )]
    return join_record(meta, blocks)


def play_end_fetch(peer, listener, session, pictures, directory):
    second = fetch_picture(pictures[1])
    peer.send(second, label="seq-2")
    peer.expect_acks(2, STAGES[:1])
    listener.settimeout(10)
    resource, _ = listener.accept()
    with resource:
        resource.settimeout(10)
        request = bytearray()
        while not request.endswith(b"\r\n\r\n"):
            require(len(request) < 8192, "oversized resource request")
            request.extend(read_exact(resource, 1))
        start = request.decode("ascii").split("\r\n")[0]
        require(start == f"GET {FETCH_PATH}{FETCH_HASH} HTTP/1.1", f"unexpected request line {start!r}")
        peer.note("fetch", request=start)
        peer.send(end_record(session, [pictures[0], second]), label="end")
        ended = wait_for_observation(directory, "end_read", 2)
        peer.note("end_read", observer_ordinal=ended["ordinal"])
        peer.close_first()


def play_recovery(peer, leg, session, pictures):
    first, rejected, held, _ = pictures
    bad_check = replace_meta_bytes(rejected, b'"predict_check":"ef46db3751d8e999"',
                                   b'"predict_check":"0f46db3751d8e999"')
    peer.send(bad_check, label="bad-predict-check")
    peer.expect_resync(2)
    if leg == "recovery-malformed":
        peer.send(held[:-1] + b"\x03", label="malformed-during-recovery")
        peer.finish([(1, stage) for stage in STAGES])
        return
    recovery = replace_meta_bytes(replay_records(leg, 2)[1][0], b'"seq":1,', b'"seq":4,')
    peer.send(held, label="patch-during-recovery")
    peer.picture(recovery, 4)
    peer.send(end_record(session, [first, bad_check, held, recovery], fulls=2), label="end")
    peer.finish([(seq, stage) for seq in (1, 4) for stage in STAGES])


def wait_for_observation(directory, event, seq):
    # Register before reading the journal so a flush cannot be missed. The
    # rendered runner already requires Linux for its child-process wait.
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
    if fd < 0:
        raise OSError(ctypes.get_errno(), "inotify_init1")
    try:
        modify_or_create = 0x002 | 0x100
        if libc.inotify_add_watch(fd, os.fsencode(directory), modify_or_create) < 0:
            raise OSError(ctypes.get_errno(), "inotify_add_watch")
        journal = directory / "observations.jsonl"
        deadline = time.monotonic() + 10
        while True:
            if journal.exists():
                for line in journal.read_bytes().splitlines(keepends=True):
                    if not line.endswith(b"\n"):
                        continue
                    row = json.loads(line)
                    events = (event,) if isinstance(event, str) else event
                    if row["event"] in events and row.get("seq") == seq:
                        return row
            remaining = max(0, deadline - time.monotonic())
            require(select.select([fd], [], [], remaining)[0], f"inconclusive: missing {event} for replay seq {seq}")
            os.read(fd, 65536)
    finally:
        os.close(fd)


def tcp_queues(sock):
    """Read both endpoint queues for this local IPv4 socket."""
    def endpoint(address):
        host, port = address
        return f"{socket.inet_aton(host)[::-1].hex().upper()}:{port:04X}"

    local = endpoint(sock.getsockname())
    remote = endpoint(sock.getpeername())
    queues = {}
    for line in Path("/proc/net/tcp").read_text().splitlines()[1:]:
        columns = line.split()
        pair = tuple(columns[1:3])
        if pair in ((local, remote), (remote, local)):
            queues[pair] = tuple(int(value, 16) for value in columns[4].split(":"))
    require((local, remote) in queues and (remote, local) in queues,
            "inconclusive: paused TCP connection disappeared")
    return queues[(remote, local)][0], queues[(local, remote)][1]


def take_kernel_prefix(sock):
    """Read only the bytes already handed to TCP, while the receiver cannot poll."""
    data = bytearray()
    deadline = time.monotonic() + 4
    while True:
        remaining = deadline - time.monotonic()
        require(remaining > 0, "inconclusive: kernel prefix did not drain")
        sock.settimeout(remaining)
        try:
            chunk = sock.recv(65536)
        except TimeoutError as error:
            raise RuntimeError("inconclusive: kernel prefix did not drain") from error
        require(chunk, "inconclusive: transport closed during the replay pause")
        data.extend(chunk)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_QUICKACK, 1)
        tx, rx = tcp_queues(sock)
        if tx == rx == 0:
            return bytes(data)


def read_to_transport_end(sock):
    data = bytearray()
    deadline = time.monotonic() + 10
    while True:
        remaining = deadline - time.monotonic()
        require(remaining > 0, "receiver did not terminate the replay transport")
        sock.settimeout(remaining)
        try:
            chunk = sock.recv(65536)
        except ConnectionResetError:
            return bytes(data), "reset"
        if not chunk:
            return bytes(data), "eof"
        data.extend(chunk)


def decode_transport_prefix(data):
    """Decode every complete client frame, retaining the exact unfinished suffix."""
    frames = []
    offset = 0
    while offset + 2 <= len(data):
        first, second = data[offset:offset + 2]
        require(first in (0x81, 0x88) and second >= 128, "invalid raw client frame")
        size = second & 127
        require(size != 127, "oversized raw client frame")
        start = offset + 2
        if size == 126:
            if start + 2 > len(data):
                break
            size, = struct.unpack_from(">H", data, start)
            start += 2
        end = start + 4 + size
        if end > len(data):
            break
        mask = data[start:start + 4]
        payload = bytes(value ^ mask[i % 4] for i, value in enumerate(data[start + 4:end]))
        frames.append((first & 15, payload))
        offset = end
    return frames, data[offset:]


def record_raw_transport(peer, before, after, termination):
    frames, tail = decode_transport_prefix(before + after)
    for opcode, payload in frames:
        if opcode == 1 and payload and payload == b"R" * len(payload):
            peer.count_filler()
        elif opcode == 1:
            peer.record_ack(payload)
        else:
            peer.note("close", code=int.from_bytes(payload[:2], "big"))
    peer.note(termination, trailing_hex=tail.hex())
    return tail


def inspect_paused_submit(peer, leg, directory, waiting):
    partial = leg in PARTIAL
    timeout = leg == "submit-partial-timeout"
    if timeout:
        held = wait_for_observation(directory, "submit_deadline_held", 2)
        peer.note("submit_deadline_held", observer_ordinal=held["ordinal"])
    else:
        code = PEER_CLOSE_CODES[leg]
        peer.sock.sendall(packet(8, struct.pack(">H", code)))
        peer.note("sent_close", code=code)
    before = take_kernel_prefix(peer.sock)
    filler_bytes = waiting["filler_wire_bytes"] if partial else waiting["filler_frames"] * (len(FILLER) + 8)
    ack_prefix = before[filler_bytes:]
    # With all filler handed to TCP, buffered is just the complete ACK's
    # payload length. The masked ACK uses a six-byte header.
    frames, unfinished = decode_transport_prefix(before)
    filled = sum(opcode == 1 and bool(payload) and payload == b"R" * len(payload) for opcode, payload in frames)
    ack_size = waiting["buffered"] + 6 if filled == waiting["filler_frames"] else None
    is_partial = (ack_size is not None and 0 < len(ack_prefix) < ack_size
                  and ack_size <= 131 and unfinished == ack_prefix and ack_prefix[0] == 0x81
                  and (len(ack_prefix) == 1 or ack_prefix[1] == (0x80 | (ack_size - 6))))
    peer.note("submit_prefix", bytes_read=len(before), filler_wire_bytes=filler_bytes,
              ack_prefix_hex=ack_prefix.hex(), ack_frame_bytes=ack_size,
              complete_filler_frames=filled, tx_queue=0, rx_queue=0)
    if partial and not is_partial:
        # The exact kernel stall offset from this attempt sizes the next final
        # filler. Preserve the whole failed attempt for the reviewer.
        (directory / "retry-fill-wire-bytes.txt").write_text(f"{max(134, len(before) - 24)}\n")
    peer.note("resume_submit_poll")
    (directory / "resume-submit-poll").touch(exist_ok=False)
    after, termination = read_to_transport_end(peer.sock)
    peer.note("after_resume", bytes_read=len(after), raw_hex=after.hex())
    record_raw_transport(peer, before, after, termination)
    require(is_partial if partial else not ack_prefix,
            f"inconclusive: expected {'partly written' if partial else 'fully queued'} ACK, "
            f"observed {len(ack_prefix)} prefix bytes at stall offset {len(before)}")


def play_backpressure(peer, leg, session, pictures, clean, directory, receiver_pid):
    peer.send(pictures[1], label="seq-2")
    peer.expect_acks(2, STAGES[:2])
    # Leave the TCP receive window full until the receiver records that a real
    # poll left the submitted ACK queued behind the replay filler.
    waiting = wait_for_observation(directory, ("submit_waiting", "submit_probe"), 2)
    if waiting["event"] == "submit_probe":
        # This attempt was entirely below the stall offset, which moves with
        # the kernel's TCP buffer sizing. Step by as many frames as fit in the
        # default WebSocket send buffer, so that passing the offset measures it.
        (directory / "retry-fill-wire-bytes.txt").write_text(
            f"{waiting['filler_wire_bytes'] + PARTIAL_STEP_FRAMES * (len(FILLER) + 8)}\n")
        peer.note("submit_probe", buffered=waiting["buffered"], filler_wire_bytes=waiting["filler_wire_bytes"])
        raise RuntimeError("inconclusive: partial submit drained before the pause")
    frames = waiting["filler_frames"]
    require(1 < frames <= MAX_FILLER_FRAMES and waiting["buffered"] >= MIN_BUFFERED.get(leg, 1),
            "inconclusive: missing real submit backpressure")
    peer.filler_limit = frames
    peer.note("submit_backpressure", observer_ordinal=waiting["ordinal"], filler_frames=frames)
    expected = clean + [(2, stage) for stage in STAGES[:2]]
    if leg in (*END_DRAIN, *END_LOSS):
        peer.send(end_record(session, pictures[:2]), label="end")
        if leg == "submit-end-same-poll":
            peer.drain_filler(frames - 1)
            peer.note("resume_submit_poll", filler_read=peer.filler_read)
            (directory / "resume-submit-poll").touch(exist_ok=False)
        else:
            ended = wait_for_observation(directory, "end_read", 2)
            peer.note("end_read", observer_ordinal=ended["ordinal"])
        if leg == "submit-end-peer-close":
            peer.sock.sendall(packet(8, struct.pack(">H", 1000)))
            peer.note("sent_close", code=1000)
            # Read nothing until the receiver has given up the queued ACK, or it could drain.
            revoked = wait_for_observation(directory, "invalidated", 2)
            peer.note("close_seen", observer_ordinal=revoked["ordinal"])
            after, termination = read_to_transport_end(peer.sock)
            peer.note("after_close", bytes_read=len(after))
            record_raw_transport(peer, b"", after, termination)
            return
        if leg == "submit-end-disconnect":
            peer.note("disconnect")
            peer.sock.shutdown(socket.SHUT_RDWR)
            return
        if leg in ("submit-end-timeout", "submit-end-quit"):
            revoked = wait_for_observation(directory, "invalidated", 2)
            peer.note("submit_quit" if leg in QUIT_UNSENT else "submit_timeout", observer_ordinal=revoked["ordinal"])
            wait_for_receiver_exit(receiver_pid)
            peer.finish(expected)
            return
        peer.expect_acks(2, STAGES[2:])
        peer.finish(expected + [(2, "submitted")])
        require(peer.filler_read == frames, "submitted ACK bypassed replay filler")
        return
    if leg == "submit-disconnect":
        peer.note("disconnect")
        peer.sock.shutdown(socket.SHUT_RDWR)
        return
    if leg in ("submit-timeout", "submit-quit"):
        expired = wait_for_observation(directory, "invalidated", 2)
        # The check, not the peer, judges how a quit revoked the picture.
        require(leg in QUIT_UNSENT or expired["reason"] == "rigid3d-send-timeout",
                "queued submit failed before its timeout")
        peer.note("submit_quit" if leg in QUIT_UNSENT else "submit_timeout", observer_ordinal=expired["ordinal"])
        # No reads emptied the TCP backlog before the receiver revoked. Wait
        # for its socket to close before inspecting the remaining ACK prefix.
        wait_for_receiver_exit(receiver_pid)
        peer.finish(expected)
        return
    if leg in PARTIAL or leg in PEER_CLOSE:
        inspect_paused_submit(peer, leg, directory, waiting)
        return
    if leg in ("submit-overrun", "submit-cross-deadline"):
        if leg == "submit-overrun":
            peer.send(pictures[2], label="seq-3-before-submit-drain")
        # All but the last filler frame had already been given to the kernel
        # when the receiver found backpressure. Drain that known prefix before
        # letting one poll receive seq 3 and finish writing the remaining bytes.
        peer.drain_filler(frames - 1)
        peer.note("resume_submit_poll", filler_read=peer.filler_read)
        (directory / "resume-submit-poll").touch(exist_ok=False)
        if leg == "submit-overrun":
            peer.finish(expected + [(2, "submitted")])
            return
    peer.expect_acks(2, STAGES[2:])
    peer.send(end_record(session, pictures[:2]), label="end")
    peer.finish(expected + [(2, "submitted")])
    require(peer.filler_read == frames, "submitted ACK bypassed replay filler")


def wait_for_receiver_exit(pid):
    # TCP FIN can itself wait behind the full window. Wait for the owned
    # process instead so the peer cannot help Godot send while it times out.
    try:
        fd = os.pidfd_open(pid)
    except ProcessLookupError:
        return
    try:
        require(select.select([fd], [], [], 10)[0], "receiver did not exit after the submit timeout")
    finally:
        os.close(fd)


def play(peer, leg, directory=None, receiver_pid=None, listener=None):
    session, pictures, peer.stream_id = replay_records(leg, peer.generation)
    if leg == END_FETCH:
        session = fetch_session(session)
    peer.send(session, label="session")
    if leg == "item-meta":
        peer.send(ITEM_META, label="unsolicited-item-meta")
        peer.finish([])
        return
    if leg == "overrun":
        peer.send(*pictures[:2], label="two-pictures-before-credit")
        peer.finish([(1, "received")])
        return

    completed = pictures if leg in ("normal", "reverse", "reset", "yaw", QUIT) else pictures[:1]
    for seq, record in enumerate(completed, 1):
        peer.picture(record, seq)
    clean = [(seq, stage) for seq in range(1, len(completed) + 1) for stage in STAGES]

    if leg == QUIT:
        # No end record: the receiver ends by itself.
        peer.finish(clean)
        return
    if leg == END_FETCH:
        play_end_fetch(peer, listener, session, pictures, directory)
        return
    if leg in BACKPRESSURE:
        play_backpressure(peer, leg, session, pictures, clean, directory, receiver_pid)
        return
    if leg in END_DRAW:
        end = end_record(session, pictures[:2])
        if leg == "end-with-picture":
            peer.send(pictures[1], end, label="picture-and-end")
        else:
            peer.send(pictures[1], label="seq-2")
            peer.expect_acks(2, STAGES[:2])
            paused = wait_for_observation(directory, "draw_paused", 2)
            peer.note("draw_paused", observer_ordinal=paused["ordinal"])
            peer.send(end, label="end")
            peer.expect_acks(2, STAGES[2:])
        if leg == "end-peer-close":
            peer.close_first()
            require(peer.acks == clean + [(2, stage) for stage in STAGES], f"wrong ACKs: {peer.acks}")
            return
        peer.finish(clean + [(2, stage) for stage in STAGES])
        return
    if leg in RECOVERY:
        play_recovery(peer, leg, session, pictures)
        return
    if leg == "disconnect-before-draw" and peer.generation == 1:
        peer.send(pictures[1], label="disconnect-after-applied")
        peer.expect_acks(2, STAGES[:2])
        peer.note("disconnect")
        peer.sock.shutdown(socket.SHUT_RDWR)
        return
    if leg == "disconnect" or (leg == "reset" and peer.generation == 1):
        peer.note("disconnect")
        peer.sock.shutdown(socket.SHUT_RDWR)
        return
    if leg == "malformed":
        peer.send(pictures[1][:-1] + b"\x03", label="malformed-replacement")
        peer.finish(clean)
        return
    if leg.endswith("-failure"):
        peer.send(pictures[1], label="seq-2")
        lengths = {"apply-failure": 1, "draw-failure": 2, "png-short-write-failure": 2,
                   "send-failure": 2, "observer-failure": 3,
                   "ready-short-write-failure": 3, "invalidate-short-write-failure": 0}
        peer.finish(clean + [(2, stage) for stage in STAGES[:lengths[leg]]])
        return
    peer.send(end_record(session, completed), label="end")
    peer.finish(clean)


def play_unsolicited_grant(sock, log, leg):
    session, _, _ = replay_records(leg, 1)
    upgrade_transport(sock, packet(2, session))
    print(json.dumps(dict(event="sent", generation=1, label="unsolicited-grant", records=1)), file=log, flush=True)
    try:
        opcode, data = read_packet(sock)
    except (EOFError, ConnectionResetError):
        print(json.dumps(dict(event="eof", generation=1)), file=log, flush=True)
        return
    require(opcode == 8, f"receiver sent data after an unsolicited grant: {data!r}")
    print(json.dumps(dict(event="close", generation=1, code=int.from_bytes(data[:2], "big"))), file=log, flush=True)


def serve(leg, directory):
    with socket.socket() as listener, (directory / "peer.jsonl").open("x") as log:
        if leg in BACKPRESSURE:
            receive_bytes = 4096 if leg in ("submit-timeout", "submit-end-timeout", *QUIT_UNSENT) else 16_384
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, receive_bytes)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(60)
        print(listener.getsockname()[1], flush=True)
        receiver_pid = None
        for generation in range(1, 3 if leg in RECONNECT else 2):
            if generation == 2 and leg == "disconnect-before-draw":
                listener.settimeout(10)
            sock, _ = listener.accept()
            with sock:
                if generation == 1:
                    print("connected", flush=True)
                    gate = sys.stdin.readline().strip()
                    if leg in BACKPRESSURE:
                        match = re.fullmatch(r"go ([1-9][0-9]*)", gate)
                        require(match, "display ownership or receiver PID missing")
                        receiver_pid = int(match[1])
                    else:
                        require(gate == "go", "display ownership not verified")
                sock.settimeout(10 if leg in HELLO_FAILURES else 60)
                if leg in HELLO_FAILURES:
                    play_unsolicited_grant(sock, log, leg)
                else:
                    play(Peer(sock, generation, log), leg, directory, receiver_pid, listener)


def check_short_write(failed, expected_event, fragment):
    require((failed["event"], failed["seq"]) == expected_event and failed["stored"] is True
            and 0 < len(fragment) == failed["flushed_bytes"] == failed["expected_bytes"] - 2
            and failed["readiness_cleared"] is True, f"missing simulated short-write evidence: {failed}")
    row = json.loads(fragment + b"}\n")
    require((row["event"], row["seq"]) == expected_event, "short write contains the wrong row")


def check_png(png, label):
    require(png.startswith(PNG_SIGNATURE), f"{label}: wrong PNG signature")
    offset = len(PNG_SIGNATURE)
    idat = bytearray()
    after_idat = False
    stride = None
    while offset + 12 <= len(png):
        size, kind = struct.unpack_from(">I4s", png, offset)
        end = offset + 8 + size
        require(end + 4 <= len(png), f"{label}: truncated PNG chunk {kind!r}")
        require(zlib.crc32(png[offset + 4:end]) == struct.unpack_from(">I", png, end)[0],
                f"{label}: bad PNG CRC for {kind!r}")
        data = png[offset + 8:end]
        if stride is None:
            require(kind == b"IHDR" and size == 13, f"{label}: missing PNG IHDR")
            width, height, depth, color, compression, filters, interlace = struct.unpack(">IIBBBBB", data)
            channels = {0: 1, 2: 3, 4: 2, 6: 4}
            require((width, height, depth, compression, filters, interlace) == (640, 360, 8, 0, 0, 0)
                    and color in channels, f"{label}: unsupported PNG header")
            stride = 1 + width * channels[color]
        elif kind == b"IDAT":
            require(not after_idat, f"{label}: nonconsecutive PNG image data")
            idat.extend(data)
        elif kind == b"IEND":
            require(size == 0 and end + 4 == len(png) and idat, f"{label}: invalid final PNG chunk")
            inflater = zlib.decompressobj()
            try:
                pixels = inflater.decompress(idat, stride * height + 1)
            except zlib.error as error:
                raise RuntimeError(f"{label}: invalid PNG image data") from error
            require(inflater.eof and not inflater.unused_data and len(pixels) == stride * height
                    and all(value <= 4 for value in pixels[::stride]), f"{label}: incomplete or invalid PNG pixels")
            return
        else:
            # The saver emits direct-color PNGs. Any other chunk must be ancillary.
            require(kind[0] & 0x20, f"{label}: unexpected critical PNG chunk {kind!r}")
            after_idat = bool(idat)
        offset = end + 4
    raise RuntimeError(f"{label}: missing PNG IEND")


def paeth(left, up, corner):
    estimate = left + up - corner
    distances = (abs(estimate - left), abs(estimate - up), abs(estimate - corner))
    return (left, up, corner)[distances.index(min(distances))]


def png_pixels(png, label):
    """Rows of RGB tuples of an RGB or RGBA picture that passes version 1's PNG check."""
    check_png(png, label)
    color = png[25]
    require(color in (2, 6), f"{label}: not an RGB or RGBA picture")
    channels = 3 if color == 2 else 4
    idat = bytearray()
    offset = 8
    while offset < len(png):
        size, kind = struct.unpack_from(">I4s", png, offset)
        if kind == b"IDAT":
            idat.extend(png[offset + 8:offset + 8 + size])
        offset += 12 + size
    data = zlib.decompress(bytes(idat))
    width, height = 640, 360
    stride = width * channels
    previous = bytearray(stride)
    rows = []
    for y in range(height):
        start = y * (stride + 1)
        kind, line = data[start], bytearray(data[start + 1:start + 1 + stride])
        if kind == 1:
            for i in range(channels, stride):
                line[i] = (line[i] + line[i - channels]) & 255
        elif kind == 2:
            line = bytearray((a + b) & 255 for a, b in zip(line, previous))
        elif kind == 3:
            for i in range(stride):
                left = line[i - channels] if i >= channels else 0
                line[i] = (line[i] + (left + previous[i]) // 2) & 255
        elif kind == 4:
            for i in range(stride):
                left = line[i - channels] if i >= channels else 0
                corner = previous[i - channels] if i >= channels else 0
                line[i] = (line[i] + paeth(left, previous[i], corner)) & 255
        previous = line
        rows.append(list(zip(line[0::channels], line[1::channels], line[2::channels])))
    return rows


def check_quit_frames(directory, complete):
    """The pictures quit_frames.gd saved. The last one drawn before the quit request must equal
    the picture `complete`, and every one drawn after it must be one color: no 3D and no HUD.
    Returns the pixels before the request."""
    after = sorted(directory.glob("quit-after-*.png"))
    require(after, "no frame drawn after the quit request was observed")
    before = directory / "quit-before.png"
    require(before.is_file(), "no frame drawn before the quit request was observed")
    pixels = png_pixels(before.read_bytes(), before)
    require(pixels == png_pixels(complete.read_bytes(), complete),
            f"the last picture before the quit request is not {complete.name}")
    for path in after:
        colors = {color for row in png_pixels(path.read_bytes(), path) for color in row}
        require(len(colors) == 1, f"{path.name}: drawn after the quit request, yet not empty: {len(colors)} colors")
    return pixels


def check_quit_complete(pixels):
    """Picture 4 of replay.rs24: the white HUD over the blue square, which the moved camera shows
    from x 208 to 387 and y 90 to 270."""
    for name, (left, top, right, bottom), wanted in (("HUD", (310, 150, 330, 158), (255, 255, 255)),
                                                     ("world", (220, 100, 290, 260), (0, 0, 255))):
        wrong = sum(max(abs(a - b) for a, b in zip(pixels[y][x], wanted)) > 8
                    for y in range(top, bottom) for x in range(left, right))
        require(not wrong, f"the picture before the quit request lacks its {name}: {wrong} pixels differ")


def check_ack_histories(leg, rows, peer_rows, report):
    journal = {}
    peer = {}
    unresolved = {}
    counts = dict.fromkeys(STAGES, 0)
    for row in rows:
        if row["event"] == "ack_sent":
            key = row["generation"]
            stage = row["stage"]
            counts[stage] += 1
            journal.setdefault(key, []).append((row["stream_id"], row["seq"], stage))
        elif row["event"] == "submit_unresolved":
            key = row["generation"]
            require(key not in unresolved, f"duplicate unresolved submit for connection {key}")
            unresolved[key] = (row["stream_id"], row["seq"], "submitted")
    for row in peer_rows:
        if row["event"] == "ack":
            message = row["message"]
            peer.setdefault(row["generation"], []).append((message["stream_id"], message["seq"], message["stage"]))
    require(counts == report["live"]["acks_sent"],
            f"ACK counts differ from journal: {report['live']['acks_sent']} != {counts}")
    for generation in journal.keys() | peer.keys() | unresolved.keys():
        sent = journal.get(generation, [])
        observed = peer.get(generation, [])
        if observed == sent:
            continue
        if leg not in END_SUCCESS and generation in unresolved and observed == sent + [unresolved[generation]]:
            continue
        destroys_connection = generation == 1 and (
            leg in RECONNECT or leg in ("disconnect", "submit-disconnect", "submit-timeout", "submit-quit", *PARTIAL,
                                        *PEER_CLOSE, *END_LOSS))
        require(destroys_connection and sent[:len(observed)] == observed,
                f"ACK histories differ on connection {generation}: journal {sent}, peer {observed}")


def check_backpressure(leg, rows, peer_rows, terminal, report):
    waiting, = (row for row in rows if row["event"] == "submit_waiting")
    draw, = (row for row in rows if row["event"] == "draw" and row["seq"] == 2)
    armed, = (row for row in peer_rows if row["event"] == "submit_backpressure")
    require(waiting["generation"] == 1 and waiting["seq"] == 2 and waiting["buffered"] >= MIN_BUFFERED.get(leg, 1)
            and 1 < waiting["filler_frames"] <= MAX_FILLER_FRAMES
            and armed["observer_ordinal"] == waiting["ordinal"] and armed["filler_frames"] == waiting["filler_frames"]
            and draw["ordinal"] < waiting["ordinal"] < terminal["ordinal"],
            "replay did not observe the drawn picture waiting for a real socket drain")
    raced = [row for row in rows if row["event"] == "submit_race_poll"]
    expected = [(1, 1, stage) for stage in STAGES] + [(1, 2, stage) for stage in STAGES[:2]]
    completed = leg in (*DRAIN_SUCCESS, "submit-overrun", *END_DRAIN)
    acks = [(row["generation"], row["message"]["seq"], row["message"]["stage"])
            for row in peer_rows if row["event"] == "ack"]
    actual_submit = acks == expected + [(1, 2, "submitted")]
    if leg in (*PEER_CLOSE, *END_LOSS):
        require(acks == expected or actual_submit, f"wrong lost-connection ACK prefix: {acks}")
    else:
        require(acks == expected + ([(1, 2, "submitted")] if completed else []),
                f"wrong peer-observed queued-submit ACK prefix: {acks}")
    outcomes = [row for row in rows if row.get("seq") == 2 and
                (row["event"] in ("submit_aborted", "submit_unresolved") or
                 row["event"] == "ack_sent" and row["stage"] == "submitted")]
    require(len(outcomes) == 1, f"queued submit needs exactly one journal outcome: {outcomes}")
    outcome = outcomes[0]
    expected_outcome = ("ack_sent" if completed else
                        "submit_aborted" if leg in ("submit-timeout", "submit-quit", "submit-partial-timeout") else
                        "submit_unresolved")
    require(outcome["event"] == expected_outcome and waiting["ordinal"] < outcome["ordinal"] < terminal["ordinal"],
            f"wrong queued-submit outcome: {outcome}")
    if expected_outcome == "submit_aborted":
        require(outcome["buffered"] > 0, "aborted submit was not observed with queued bytes")
    elif expected_outcome == "submit_unresolved":
        if leg in ("submit-end-timeout", "submit-end-quit"):
            require(outcome["socket_state"] == 1 and outcome["buffered"] > 0,
                    "end timeout or quit must observe queued bytes while OPEN")
        else:
            require(outcome["socket_state"] != 1, "unresolved submit was recorded while OPEN")
            if leg == "submit-end-disconnect":
                require("buffered" in outcome, "missing buffered amount at end disconnect")
    if expected_outcome == "submit_aborted" or leg in ("submit-end-timeout", "submit-end-quit"):
        stream = report["streams"][0]
        require(stream["closed_by"] == "receiver" and stream["close_code"] is None,
                "receiver-initiated abort must have no close code")
    elif expected_outcome == "submit_unresolved":
        stream = report["streams"][0]
        require(stream["closed_by"] == "host" and stream["close_code"] == BACKPRESSURE_CLOSE_CODES.get(leg, -1),
                f"host close lost its observed close code: {stream}")
        if leg == "submit-peer-close-policy":
            require(report["live"]["loss_reconnects"] == [] and len(report["streams"]) == 1,
                    "policy close unexpectedly started a loss reconnect")

    if completed:
        peer_submit, = (row for row in peer_rows if row["event"] == "ack" and row["message"]["seq"] == 2
                        and row["message"]["stage"] == "submitted")
        require(peer_rows.index(armed) < peer_rows.index(peer_submit),
                "peer saw submitted before releasing backpressure")
    if leg in DRAIN_SUCCESS:
        ready, = (row for row in rows if row["event"] == "ready" and row["seq"] == 2)
        require(outcome["ordinal"] < ready["ordinal"] < terminal["ordinal"],
                "queued submit released readiness at the wrong time")
        if leg == "submit-drain":
            require(outcome["sent_us"] - waiting["queued_us"] < SUBMIT_TIMEOUT_US,
                    "ordinary queued send did not drain before its deadline")
    elif leg in ("submit-timeout", "submit-partial-timeout", "submit-end-timeout"):
        require(terminal["seq"] == terminal["failed_seq"] == report["failure"]["seq"] == 2
                and outcome["observer_us"] - waiting["queued_us"] >= SUBMIT_TIMEOUT_US,
                "queued submit was revoked before its timeout or for the wrong picture")
        if leg in ("submit-timeout", "submit-end-timeout"):
            expired, = (row for row in peer_rows if row["event"] == "submit_timeout")
            require(expired["observer_ordinal"] == terminal["ordinal"], "timeout was not observed by peer")
    elif leg in QUIT_UNSENT:
        failure = report["failure"]
        require(report["status"] == "replay-failure" and failure["reason"] == FAILURES[leg]
                and failure["detail"] == QUIT_UNSENT_DETAIL,
                f"quit with a queued submit did not fail for the unsent ACK: {report['status']} {failure}")
        require(terminal["seq"] == terminal["failed_seq"] == failure["seq"] == 2,
                "quit failed for the wrong picture")
        revoked = [row for row in rows if row["event"] == "invalidated" and row.get("seq") == 2]
        require(revoked == [terminal], f"wanted one invalidation of the unsent picture: {revoked}")
        first, = (row for row in report["transactions"] if row["seq"] == 1)
        require(outcome["observer_us"] - waiting["queued_us"] < SUBMIT_TIMEOUT_US,
                "queued submit reached its send deadline before the quit")
        require(outcome["observer_us"] - first["applied_us"] >= QUIT_AFTER_US,
                "queued submit was given up before the quit timer")
        ended, = (row for row in peer_rows if row["event"] == "submit_quit")
        require(ended["observer_ordinal"] == terminal["ordinal"], "quit was not observed by peer")
    elif leg in ("submit-disconnect", "submit-end-disconnect"):
        loss, = (row for row in peer_rows if row["event"] == "disconnect")
        require(terminal["seq"] == 2 and peer_rows.index(armed) < peer_rows.index(loss),
                "disconnect did not revoke the queued picture")
    if leg == "submit-end-peer-close":
        close, = (row for row in peer_rows if row["event"] == "sent_close")
        require(terminal["seq"] == 2 and close["code"] == 1000 and peer_rows.index(armed) < peer_rows.index(close),
                "the peer's CLOSE did not revoke the queued picture")
    if leg == "submit-overrun":
        poll, = raced
        early, = (row for row in peer_rows if row.get("label") == "seq-3-before-submit-drain")
        released, = (row for row in peer_rows if row["event"] == "resume_submit_poll")
        require(peer_rows.index(armed) < peer_rows.index(early) < peer_rows.index(released) < peer_rows.index(peer_submit)
                and released["filler_read"] == waiting["filler_frames"] - 1
                and waiting["ordinal"] < outcome["ordinal"] < poll["ordinal"] < terminal["ordinal"]
                and poll["generation"] == 1 and poll["seq"] == 2 and poll["open"] is True
                and poll["buffered_before"] > 0 and poll["buffered_after"] == 0 and poll["packets"] == 1
                and terminal["seq"] == 2 and terminal["failed_seq"] == report["failure"]["seq"] == 3,
                "the same open-socket poll must drain the ACK and expose the rejected next picture")
    elif leg == "submit-end-same-poll":
        # The end-specific checker verifies the poll and the end_read order.
        require(len(raced) == 1, "inconclusive: missing end race poll")
    elif leg == "submit-cross-deadline":
        poll, = raced
        require(poll["entered_us"] < poll["deadline_us"] <= poll["returned_us"] <= outcome["sent_us"]
                and poll["deadline_us"] == waiting["queued_us"] + SUBMIT_TIMEOUT_US
                and poll["open"] is True and poll["buffered_before"] > 0 and poll["buffered_after"] == 0,
                "the same open-socket poll must drain across the deadline")
    elif leg in PEER_CLOSE:
        poll, = raced
        require(poll["open"] is False and poll["buffered_before"] > 0
                and waiting["ordinal"] < poll["ordinal"] < outcome["ordinal"],
                "peer close did not leave OPEN with a queued ACK")
    else:
        require(not raced, "unexpected replay race poll")

    if leg in (*PARTIAL, *PEER_CLOSE):
        prefix, = (row for row in peer_rows if row["event"] == "submit_prefix")
        resumed, = (row for row in peer_rows if row["event"] == "resume_submit_poll")
        after, = (row for row in peer_rows if row["event"] == "after_resume")
        transport_end, = (row for row in peer_rows if row["event"] in ("eof", "reset"))
        raw_prefix = bytes.fromhex(prefix["ack_prefix_hex"])
        raw_after = bytes.fromhex(after["raw_hex"])
        require(prefix["tx_queue"] == prefix["rx_queue"] == 0 and after["bytes_read"] == len(raw_after)
                and peer_rows.index(armed) < peer_rows.index(prefix) < peer_rows.index(resumed)
                < peer_rows.index(after) < peer_rows.index(transport_end),
                "missing paused TCP prefix or transport end evidence")
        if leg in PARTIAL:
            require(prefix["complete_filler_frames"] == waiting["filler_frames"]
                    and prefix["filler_wire_bytes"] == waiting["filler_wire_bytes"]
                    and prefix["bytes_read"] == prefix["filler_wire_bytes"] + len(raw_prefix)
                    and 0 < len(raw_prefix) < prefix["ack_frame_bytes"] == waiting["buffered"] + 6
                    and raw_prefix[0] == 0x81,
                    "inconclusive: ACK was not partly written during the pause")
        else:
            require(not raw_prefix and prefix["bytes_read"] <= prefix["filler_wire_bytes"],
                    "inconclusive: ACK was not fully queued during the pause")
        if leg == "submit-partial-timeout":
            held, = (row for row in rows if row["event"] == "submit_deadline_held")
            peer_held, = (row for row in peer_rows if row["event"] == "submit_deadline_held")
            require(waiting["ordinal"] < held["ordinal"] < outcome["ordinal"]
                    and held["observer_us"] >= held["deadline_us"] == waiting["queued_us"] + SUBMIT_TIMEOUT_US
                    and peer_held["observer_ordinal"] == held["ordinal"]
                    and peer_rows.index(armed) < peer_rows.index(peer_held) < peer_rows.index(prefix)
                    and len(raw_prefix + raw_after) < prefix["ack_frame_bytes"]
                    and bytes.fromhex(transport_end["trailing_hex"]) == raw_prefix + raw_after,
                    "partly written submitted ACK completed during timeout teardown")
            print(f"{leg}: kept {len(raw_prefix)} of {prefix['ack_frame_bytes']} ACK frame bytes "
                  f"incomplete through {transport_end['event']}")
        else:
            close, = (row for row in peer_rows if row["event"] == "sent_close")
            require(close["code"] == PEER_CLOSE_CODES[leg]
                    and peer_rows.index(armed) < peer_rows.index(close) < peer_rows.index(prefix),
                    "peer did not send CLOSE while the receiver was paused")
            print(f"{leg}: peer {'decoded submitted' if actual_submit else 'did not decode submitted'} "
                  f"for picture 2, transport ended by {transport_end['event']}")


def check_end_history(rows, report):
    expected = [generation for generation, stream in enumerate(report["streams"], 1) if stream["end_seen"]]
    ended = [row["generation"] for row in rows if row["event"] == "end_read"]
    require(ended == expected, f"wrong end_read generations: observed {ended}, expected {expected}")
    for generation in ended:
        connection = [row for row in rows if row.get("generation") == generation]
        index, = (i for i, row in enumerate(connection) if row["event"] == "end_read")
        end = connection[index]
        before, after = connection[:index], connection[index + 1:]
        session = next(row for row in before if row["event"] == "session")
        picture = session
        # A picture accepted but without a send outcome still has to settle.
        pending = False
        for row in before:
            if row["event"] == "accepted":
                picture = row
                pending = True
            elif row["event"] == "ack_sent" and row["stage"] == "submitted":
                pending = False
            elif row["event"] == "invalidated":
                picture = session
                pending = False
        fields = set(picture) - {"event", "run", "ordinal", "process_frame", "observer_us"}
        require(("seq" in end) == ("seq" in picture) and all(key in end and end[key] == picture[key] for key in fields),
                "end_read does not carry the current picture or session key")
        require(not any(row["event"] == "ready" for row in after),
                f"ready after end_read on generation {generation}")
        revoked = [row for row in after if row["event"] == "invalidated"]
        require(len(revoked) <= 1, f"multiple invalidations after end_read on generation {generation}")
        require(all(row["reason"] == "end" for row in revoked), "wrong invalidation reason after end_read")
        require(all(row.get("seq") == end.get("seq") for row in revoked), "wrong picture invalidated after end_read")
        if "rigid3d_observation_failure" not in report:
            require(len(revoked) == 1, "missing invalidation after end_read")
        settled = [row for row in after if row["event"] == "submit_unresolved"
                   or row["event"] == "ack_sent" and row["stage"] == "submitted"]
        if settled and revoked:
            require(after.index(revoked[0]) == after.index(settled[-1]) + 1
                    and revoked[0].get("process_frame") == settled[-1].get("process_frame"),
                    "picture was not revoked when its send outcome settled")
        if not pending and revoked:
            require(after[0] == revoked[0] and revoked[0].get("process_frame") == end.get("process_frame"),
                    "settled picture was not revoked immediately at end_read")


def check_end_control(leg, rows, peer_rows):
    def picture_rows(event, stage=None):
        return [row for row in rows if row.get("generation") == 1 and row.get("seq") == 2
                and row["event"] == event and (stage is None or row.get("stage") == stage)]

    def one(matches, event):
        require(len(matches) == 1, f"inconclusive: expected one {event} for {leg}, found {len(matches)}")
        return matches[0]

    end = one(picture_rows("end_read"), "end_read")
    draw = one(picture_rows("draw"), "draw")
    applied = one(picture_rows("ack_sent", "applied"), "applied")
    outcomes = (picture_rows("ack_sent", "submitted") + picture_rows("submit_unresolved")
                + picture_rows("submit_aborted"))
    outcome = one(outcomes, "submit outcome")
    revocations = picture_rows("invalidated")
    require(revocations, f"missing picture 2 invalidation for {leg}")
    terminal = revocations[0]
    require(draw["ordinal"] < outcome["ordinal"] < terminal["ordinal"] and end["ordinal"] < terminal["ordinal"],
            f"inconclusive: no end and submit outcome before revocation for {leg}")

    if leg == "submit-end-same-poll":
        waiting = one(picture_rows("submit_waiting"), "submit_waiting")
        poll = one(picture_rows("submit_race_poll"), "submit_race_poll")
        armed = one([row for row in peer_rows if row["event"] == "submit_backpressure"], "peer backpressure")
        released = one([row for row in peer_rows if row["event"] == "resume_submit_poll"], "peer release")
        sent = one([row for row in peer_rows if row.get("label") == "end"], "peer end send")
        peer_submit = one([row for row in peer_rows if row["event"] == "ack"
                           and row["message"]["seq"] == 2 and row["message"]["stage"] == "submitted"], "peer submitted")
        require(waiting["ordinal"] < outcome["ordinal"] and outcome["ordinal"] + 1 == poll["ordinal"]
                and poll["ordinal"] + 1 == end["ordinal"]
                and poll["open"] is True and poll["buffered_before"] > 0 and poll["buffered_after"] == 0
                and poll["packets"] == 1 and released["filler_read"] == waiting["filler_frames"] - 1
                and outcome["process_frame"] == poll["process_frame"] == end["process_frame"]
                and peer_rows.index(armed) < peer_rows.index(sent) < peer_rows.index(released) < peer_rows.index(peer_submit),
                "inconclusive: the same open-socket poll did not drain the ACK and expose the end record")
    elif leg in ("submit-end-before-drain", *END_LOSS):
        waiting = one(picture_rows("submit_waiting"), "submit_waiting")
        armed = one([row for row in peer_rows if row["event"] == "submit_backpressure"], "peer backpressure")
        observed = one([row for row in peer_rows if row["event"] == "end_read"], "peer end observation")
        sent = one([row for row in peer_rows if row.get("label") == "end"], "peer end send")
        require(waiting["ordinal"] < end["ordinal"] < outcome["ordinal"] < terminal["ordinal"]
                and observed["observer_ordinal"] == end["ordinal"]
                and peer_rows.index(armed) < peer_rows.index(sent) < peer_rows.index(observed),
                "inconclusive: the peer did not observe end_read while the ACK was queued")
        following = {"submit-end-before-drain": "ack", "submit-end-disconnect": "disconnect",
                     "submit-end-timeout": "submit_timeout", "submit-end-quit": "submit_quit",
                     "submit-end-peer-close": "sent_close"}[leg]
        peer_action = one([row for row in peer_rows if row["event"] == following and (following != "ack"
                           or row["message"]["seq"] == 2 and row["message"]["stage"] == "submitted")], following)
        require(peer_rows.index(observed) < peer_rows.index(peer_action),
                "inconclusive: peer acted before observing end_read")
        require(leg != "submit-end-before-drain" or end["process_frame"] < outcome["process_frame"],
                "inconclusive: the ACK did not drain in a later poll than end_read")
    elif leg in END_PEER_DRAW:
        paused = one(picture_rows("draw_paused"), "draw_paused")
        observed = one([row for row in peer_rows if row["event"] == "draw_paused"], "peer draw pause")
        sent = one([row for row in peer_rows if row.get("label") == "end"], "peer end send")
        require(applied["ordinal"] < paused["ordinal"] < end["ordinal"] < draw["ordinal"]
                and observed["observer_ordinal"] == paused["ordinal"]
                and peer_rows.index(observed) < peer_rows.index(sent),
                "inconclusive: end_read did not precede resuming the paused draw")
    elif leg == "end-with-picture":
        received = one(picture_rows("ack_sent", "received"), "received")
        sent = one([row for row in peer_rows if row.get("label") == "picture-and-end"], "combined write")
        require(received["ordinal"] < end["ordinal"] < applied["ordinal"] < draw["ordinal"]
                and received["process_frame"] == end["process_frame"] and sent["records"] == 2,
                "inconclusive: picture and end record were not both read before apply")

    expected_outcome = "ack_sent" if leg in END_SUCCESS else "submit_unresolved"
    require(outcome["event"] == expected_outcome, f"wrong send outcome after end_read: {outcome}")
    if leg in END_DRAW:
        # A queued ACK would settle in a later poll, which is another control's path.
        require(draw["process_frame"] == outcome["process_frame"],
                "inconclusive: the submitted ACK did not settle in the post-draw callback")


def check_end_close(leg, peer_rows, report):
    code, unfinished = END_CLOSES[leg]
    require(len(report["streams"]) == 1 and report["live"].get("loss_reconnects") == [],
            f"{leg}: wanted one connection with loss reconnect on and unused: {report['live'].get('loss_reconnects')}")
    stream = report["streams"][0]
    require(stream["end_seen"] is True and stream["closed_by"] == "host" and stream["close_code"] == code,
            f"{leg}: wrong end of the stream, wanted the peer's close {code}: {stream}")
    if unfinished is None:
        require(report["status"] == "ok" and report["failure"] is None, f"{leg}: settled stream did not finish")
    else:
        detail = f'the connection closed (code {code} "") after the end record, leaving {unfinished}'
        require(report["failure"]["detail"] == detail, f"{leg}: wrong failure text {report['failure']['detail']!r}")

    def only(event, **match):
        matches = [i for i, row in enumerate(peer_rows)
                   if row["event"] == event and all(row.get(key) == value for key, value in match.items())]
        require(len(matches) == 1, f"inconclusive: expected one peer {event} for {leg}, found {len(matches)}")
        return matches[0]

    if leg == "end-peer-close":
        submitted = only("ack", message=next((row["message"] for row in peer_rows if row["event"] == "ack"
                                              and row["message"]["seq"] == 2
                                              and row["message"]["stage"] == "submitted"), None))
        sent, reply = only("sent_close", code=1000), only("close", code=1000)
        # The receiver's own close carries the reason "end seen"; an echo carries none.
        require(submitted < sent < reply and peer_rows[reply]["reason"] == "",
                "inconclusive: the receiver closed before it saw the peer's CLOSE")
    elif leg == END_FETCH:
        require(only("fetch") < only("sent", label="end") < only("end_read") < only("sent_close", code=1000),
                "inconclusive: the peer did not close with the fetch outstanding after end_read")


def check(leg, directory):
    rows = [json.loads(line) for line in (directory / "observations.jsonl").read_text().splitlines()]
    require([row["ordinal"] for row in rows] == list(range(1, len(rows) + 1)), "invalid observer order")
    require(rows[0]["event"] == "policies" and rows[0]["parameters_only"] is True
            and rows[0]["reject_resource_redirects"] is True, "receiver policies missing")
    report = json.loads((directory / "applied.json").read_text())
    failure = FAILURES.get(leg)
    if failure:
        require(report["failure"]["reason"] == failure, f"unexpected failure {report['failure']}")
    else:
        require(report["status"] == "ok", f"unexpected result {report}")

    peer_rows = [json.loads(line) for line in (directory / "peer.jsonl").read_text().splitlines()]
    if leg in END_CONTROLS:
        check_end_control(leg, rows, peer_rows)
    check_end_history(rows, report)
    if leg in END_CLOSES:
        check_end_close(leg, peer_rows, report)
    check_ack_histories(leg, rows, peer_rows, report)
    if leg in HELLO_FAILURES:
        require([row["event"] for row in rows] == ["policies", "invalidated"]
                and rows[1]["reason"] == "rigid3d-hello" and not rows[1]["stream_id"]
                and report["failure"]["seq"] is None
                and report["failure"]["detail"] == HELLO_FAILURES[leg],
                "receiver did not reject the pre-hello control during negotiation")
        require(len(peer_rows) == 2 and peer_rows[0]["label"] == "unsolicited-grant"
                and peer_rows[1]["event"] in ("close", "eof"), "receiver talked before sending a valid offer")
        require(not list(directory.glob("draw-*.png")), "pre-hello control drew a picture")
        print(f"{leg}: no hello, session, ACK or readiness")
        return

    expected_streams = {
        generation: replay_records(leg, generation)[2]
        for generation in range(1, 3 if leg in RECONNECT else 2)
    }
    ready = None
    by_picture = {}
    readiness = []
    drawn = []
    for row in rows[1:]:
        kind = row["event"]
        generation = row["generation"]
        stream_id = row.get("stream_id")
        require(generation in expected_streams and stream_id == expected_streams[generation],
                f"wrong observer stream_id for generation {generation}: {stream_id!r}")
        key = generation, row.get("seq")
        if kind == "invalidated":
            if ready is not None:
                require(key == ready, f"invalidation {key} does not match ready {ready}")
            ready = None
            continue
        if kind == "session":
            require(ready is None, "previous readiness survived session replacement")
            continue
        if kind == "resync_sent":
            require(leg in RECOVERY and ready is None and row["failed_seq"] == 2 and row["reason"] == "coding",
                    "coding resync sent with outstanding readiness or for the wrong sequence")
            continue
        if kind == "end_read":
            continue
        if kind in ("submit_waiting", "submit_race_poll", "submit_deadline_held"):
            require(leg in BACKPRESSURE and ready is None, "queued submit already has readiness")
            continue
        history = by_picture.setdefault(key, [])
        if kind == "ack_sent":
            kind = row["stage"]
        history.append(kind)
        if kind == "ready":
            require(ready is None, "two ready pictures without invalidation")
            require(history == ["accepted", "received", "applied", "draw", "submitted", "ready"],
                    f"wrong ready order for {key}: {history}")
            readiness.append(key)
            ready = key
        if kind == "draw":
            path = directory / ("draw-%d-%d.png" % key)
            drawn.append(path)
            require(Path(row["png"]) == path, f"wrong PNG path for {key}")
            check_png(path.read_bytes(), path)
    expected = {
        "normal": [(1, n) for n in range(1, 5)],
        "reverse": [(1, n) for n in range(1, 5)],
        QUIT: [(1, n) for n in range(1, 5)],
        "reset": [(1, n) for n in range(1, 5)] + [(2, 1)],
        "disconnect-before-draw": [(1, 1), (2, 1)],
        "prediction-recovery": [(1, 1), (1, 4)],
        **dict.fromkeys(DRAIN_SUCCESS, [(1, 1), (1, 2)]),
        "item-meta": [], "overrun": [],
    }.get(leg, [(1, 1)])
    require(readiness == expected and set(directory.glob("draw-*.png")) == set(drawn),
            f"wrong ready pictures or untracked readbacks: {readiness}")
    expected_pending = {
        "overrun": {(1, 1): ["accepted", "received"]},
        "apply-failure": {(1, 2): ["accepted", "received"]},
        "draw-failure": {(1, 2): ["accepted", "received", "applied"]},
        "png-short-write-failure": {(1, 2): ["accepted", "received", "applied"]},
        "send-failure": {(1, 2): ["accepted", "received", "applied", "draw"]},
        "observer-failure": {(1, 2): ["accepted", "received", "applied", "draw", "submitted"]},
        "ready-short-write-failure": {(1, 2): ["accepted", "received", "applied", "draw", "submitted"]},
        "disconnect-before-draw": {(1, 2): ["accepted", "received", "applied", "draw_paused"]},
        "submit-overrun": {(1, 2): ["accepted", "received", "applied", "draw", "submitted"]},
        **dict.fromkeys(("submit-timeout", "submit-quit", "submit-partial-timeout"),
                        {(1, 2): ["accepted", "received", "applied", "draw", "submit_aborted"]}),
        **dict.fromkeys(("submit-disconnect", *PEER_CLOSE),
                        {(1, 2): ["accepted", "received", "applied", "draw", "submit_unresolved"]}),
        **dict.fromkeys((*END_DRAIN, "end-with-picture"),
                        {(1, 2): ["accepted", "received", "applied", "draw", "submitted"]}),
        **dict.fromkeys(END_PEER_DRAW,
                        {(1, 2): ["accepted", "received", "applied", "draw_paused", "draw", "submitted"]}),
        END_FETCH: {(1, 2): ["accepted", "received"]},
        **dict.fromkeys(END_LOSS,
                        {(1, 2): ["accepted", "received", "applied", "draw", "submit_unresolved"]}),
    }.get(leg, {})
    pending = {key: history for key, history in by_picture.items() if key not in readiness}
    require(pending == expected_pending, f"wrong pending pictures: {pending}")
    invalidations = [row for row in rows if row["event"] == "invalidated"]
    terminal = "disconnect" if failure == "live-disconnected" else failure or "end"
    if leg in (*END_CONTROLS, END_FETCH):
        terminal = "end"
    if leg == QUIT:
        terminal = QUIT
    if leg in ("ready-short-write-failure", "invalidate-short-write-failure"):
        publishing = leg == "ready-short-write-failure"
        expected_event = ("ready", 2) if publishing else ("invalidated", 1)
        check_short_write(report["rigid3d_observation_failure"], expected_event,
                          (directory / "short-write.jsonl.partial").read_bytes())
        last_committed = (None, "ack_sent") if publishing else ((1, 1), "ready")
        require((ready, rows[-1]["event"]) == last_committed,
                "journal advanced past the simulated short write")
        terminal = f"{expected_event[0]} simulated short write"
    else:
        require(ready is None and invalidations[-1]["reason"] == terminal, f"missing {terminal} invalidation")
    if leg in BACKPRESSURE:
        check_backpressure(leg, rows, peer_rows, invalidations[-1], report)
    if leg == "png-short-write-failure":
        fragment = (directory / "short-write.png.partial").read_bytes()
        require(not fragment.endswith(PNG_END), "short PNG already has an IEND")
        check_png(fragment + PNG_END, "reconstructed short PNG")
        terminal_row = invalidations[-1]
        require(terminal_row["seq"] == terminal_row["failed_seq"] == report["failure"]["seq"] == 2
                and report["failure"]["detail"] == "post-draw readback failed",
                "short PNG did not invalidate the failed draw")
        prefix = [(row["generation"], row["message"]["seq"], row["message"]["stage"])
                  for row in peer_rows if row["event"] == "ack"]
        require(prefix == [(1, 1, stage) for stage in STAGES] + [(1, 2, stage) for stage in STAGES[:2]],
                f"wrong short-PNG ACK prefix: {prefix}")
    if leg in RECONNECT:
        previous = 4 if leg == "reset" else 2
        revoked, = (row["ordinal"] for row in invalidations
                    if row["reason"] == "disconnect" and row["generation"] == 1 and row["seq"] == previous)
        session, = (row["ordinal"] for row in rows if row["event"] == "session" and row["generation"] == 2)
        require(revoked < session, "old connection was not revoked before reconnect")
        if leg == "disconnect-before-draw":
            paused, = (row["ordinal"] for row in rows if row["event"] == "draw_paused")
            ack_prefix = [(row["generation"], row["message"]["seq"], row["message"]["stage"])
                          for row in peer_rows if row["event"] == "ack"]
            require(paused < revoked and ack_prefix == [(1, 1, stage) for stage in STAGES]
                    + [(1, 2, stage) for stage in STAGES[:2]] + [(2, 1, stage) for stage in STAGES],
                    "disconnect did not cancel the pending draw before reconnect")
    if leg in RECOVERY:
        revoked, = (row for row in invalidations if row["reason"] == "prediction")
        requested, = (row for row in rows if row["event"] == "resync_sent")
        require(revoked["seq"] == 1 and revoked["failed_seq"] == 2 and revoked["ordinal"] < requested["ordinal"],
                "prediction resync did not revoke the first picture")
        observed, = (row["message"] for row in peer_rows if row["event"] == "resync")
        require(observed == dict(type="resync", stream_id=expected_streams[1], seq=2, reason="coding"),
                "wrong peer-observed coding resync")
        if leg == "prediction-recovery":
            recovered, = (row for row in rows if row["event"] == "ready" and row["seq"] == 4)
            require(requested["ordinal"] < recovered["ordinal"] and recovered["encoding"] == "full",
                    "readiness returned before a recovery full drew and submitted")
    if leg == QUIT:
        check_quit_complete(check_quit_frames(directory, directory / "draw-1-4.png"))
    print(f"{leg}: {len(readiness)} ready pictures, terminal invalidation {terminal}")


def self_test():
    from io import StringIO
    from unittest.mock import Mock, patch

    def replay_yaw(stream_id):
        replies = [
            (1, json.dumps(dict(type="ack", stream_id=stream_id, seq=1, stage=stage, t_us=t_us)).encode("ascii"))
            for t_us, stage in enumerate(STAGES)
        ]
        with patch(f"{__name__}.upgrade", return_value={}), patch(
            f"{__name__}.read_packet", side_effect=[*replies, (8, b"")]
        ):
            play(Peer(Mock(), 1, StringIO()), "yaw")

    replay_yaw(f"{3:032x}")
    print("PASS: yaw accepts its framed stream ID on generation 1")
    try:
        replay_yaw(f"{1:032x}")
    except RuntimeError as error:
        require(str(error).startswith("unexpected ACK:"), f"wrong rejection: {error}")
    else:
        raise RuntimeError("yaw accepted an ACK using the generation as the stream ID")
    print("PASS: yaw rejects an ACK using the generation as the stream ID")

    def text_packet(**message):
        return 1, json.dumps(message).encode("ascii")

    stream = replay_records("prediction-recovery", 1)[2]

    def ack(seq, stage, t_us):
        return text_packet(type="ack", stream_id=stream, seq=seq, stage=stage, t_us=t_us)

    initial = [ack(1, stage, i) for i, stage in enumerate(STAGES)]
    resync = text_packet(type="resync", stream_id=stream, seq=2, reason="coding")
    recovered = [ack(4, stage, i) for i, stage in enumerate(STAGES, 3)]

    def mocked_play(leg, replies):
        with patch(f"{__name__}.upgrade", return_value={}), patch(
            f"{__name__}.read_packet", side_effect=replies
        ):
            play(Peer(Mock(), 1, StringIO()), leg)

    mocked_play("prediction-recovery", [*initial, resync, *recovered, (8, b"")])
    mocked_play("recovery-malformed", [*initial, resync, (8, b"")])
    print("PASS: prediction controls accept only their scripted recovery replies")
    try:
        mocked_play("prediction-recovery", [*initial, ack(2, "received", 3)])
    except RuntimeError as error:
        require(str(error).startswith("expected coding resync"), f"wrong rejection: {error}")
    else:
        raise RuntimeError("prediction recovery accepted an ACK for a rejected patch")
    print("PASS: prediction recovery rejects an ACK for the bad checksum")

    for event, seq in (("ready", 2), ("invalidated", 1)):
        row = (json.dumps(dict(event=event, seq=seq, run="réplay"), ensure_ascii=False) + "\n").encode("utf-8")
        evidence = dict(event=event, seq=seq, stored=True, expected_bytes=len(row),
                        flushed_bytes=len(row) - 2, readiness_cleared=True)
        check_short_write(evidence, (event, seq), row[:-2])
        try:
            check_short_write(evidence, (event, seq), row)
        except RuntimeError as error:
            require(str(error).startswith("missing simulated short-write evidence"), f"wrong rejection: {error}")
        else:
            raise RuntimeError("checker accepted a complete row as a simulated short write")
    print("PASS: both short-write checks require a proper UTF-8 prefix of the reported row")

    def png_chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    header = PNG_SIGNATURE + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 640, 360, 8, 2, 0, 0, 0))
    compressed = zlib.compress(bytes((1 + 640 * 3) * 360))
    png = header + png_chunk(b"IDAT", compressed) + PNG_END
    check_png(png, "complete PNG")
    print("PASS: complete PNG passes the replay checker")
    invalid = (
        (png[:-12], "missing PNG IEND"),
        (png[:512], "truncated PNG chunk"),
        (png[:-1] + bytes([png[-1] ^ 1]), "bad PNG CRC"),
        (header + png_chunk(b"IDAT", compressed[:-1]) + PNG_END, "incomplete or invalid PNG pixels"),
        (png + b"extra", "invalid final PNG chunk"),
    )
    for malformed, reason in invalid:
        try:
            check_png(malformed, "malformed PNG")
        except RuntimeError as error:
            require(reason in str(error), f"wrong PNG failure: {error}")
        else:
            raise RuntimeError(f"checker accepted malformed PNG: {reason}")
    print("PASS: checker rejects five incomplete or corrupt PNG variants")

    session, _, _ = replay_records("early-grant", 1)
    hello = (VECTORS / "hello.txt").read_bytes().rstrip(b"\n")
    sock = Mock()
    with patch(f"{__name__}.upgrade_transport") as transport, patch(
        f"{__name__}.read_packet", return_value=(8, b"")
    ):
        play_unsolicited_grant(sock, StringIO(), "early-grant")
        transport.assert_called_once_with(sock, packet(2, session))
    with patch(f"{__name__}.upgrade_transport"), patch(f"{__name__}.read_packet", return_value=(1, hello)):
        try:
            play_unsolicited_grant(sock, StringIO(), "early-grant")
        except RuntimeError as error:
            require(str(error).startswith("receiver sent data after an unsolicited grant"), str(error))
        else:
            raise RuntimeError("peer accepted a hello after sending the unsolicited grant")
    print("PASS: early-grant peer queues the W session with the upgrade and rejects a client hello")

    with patch(f"{__name__}.upgrade", return_value={}), patch(
        f"{__name__}.read_packet", side_effect=[(1, FILLER), (1, FILLER), ack(2, "submitted", 3)]
    ):
        peer = Peer(Mock(), 1, StringIO())
        peer.stream_id = stream
        peer.filler_limit = 2
        peer.drain_filler(1)
        peer.expect_acks(2, STAGES[2:])
        require(peer.filler_read == 2, "backpressure peer did not count all transport filler")
    print("PASS: backpressure peer counts exact filler bytes separately from ACKs")

    draw = dict(event="draw", seq=2, ordinal=8)
    waiting = dict(event="submit_waiting", generation=1, seq=2, ordinal=9, buffered=100,
                   filler_frames=3, queued_us=500)
    poll = dict(event="submit_race_poll", generation=1, seq=2, ordinal=10, open=True,
                buffered_before=100, buffered_after=0, packets=1)
    submitted = dict(event="ack_sent", generation=1, seq=2, stage="submitted", ordinal=10)
    poll["ordinal"] = 11
    terminal = dict(event="invalidated", seq=2, ordinal=12, failed_seq=3)
    peer_rows = [
        dict(event="ack", generation=1, message=dict(seq=seq, stage=stage))
        for seq in (1, 2) for stage in STAGES
    ]
    peer_rows[-1:-1] = [
        dict(event="submit_backpressure", observer_ordinal=9, filler_frames=3),
        dict(event="sent", label="seq-3-before-submit-drain"),
        dict(event="resume_submit_poll", filler_read=2),
    ]
    report = dict(failure=dict(seq=3))
    check_backpressure("submit-overrun", [draw, waiting, submitted, poll], peer_rows, terminal, report)
    for wrong in (dict(buffered_before=0), dict(buffered_after=1), dict(open=False), dict(packets=0)):
        try:
            check_backpressure("submit-overrun", [draw, waiting, submitted, poll | wrong], peer_rows, terminal, report)
        except RuntimeError as error:
            require(str(error).startswith("the same open-socket poll"), str(error))
        else:
            raise RuntimeError(f"checker accepted an unproven poll race: {wrong}")
    print("PASS: the race checker requires one poll to expose the early picture and drain an open socket")

    timeout_peer = peer_rows[:5] + [
        dict(event="submit_backpressure", observer_ordinal=9, filler_frames=400),
        dict(event="submit_timeout", observer_ordinal=12),
    ]
    timeout_waiting = dict(waiting, filler_frames=400, buffered=MIN_BUFFERED["submit-timeout"])
    timeout_terminal = dict(terminal, failed_seq=2, observer_us=waiting["queued_us"] + SUBMIT_TIMEOUT_US)
    timeout_report = dict(failure=dict(seq=2), streams=[dict(closed_by="receiver", close_code=None)])
    aborted = dict(event="submit_aborted", seq=2, ordinal=11, buffered=MIN_BUFFERED["submit-timeout"],
                   observer_us=timeout_terminal["observer_us"])
    check_backpressure("submit-timeout", [draw, timeout_waiting, aborted], timeout_peer, timeout_terminal, timeout_report)
    try:
        check_backpressure("submit-timeout", [draw, dict(timeout_waiting, buffered=16_488), aborted],
                           timeout_peer, timeout_terminal, timeout_report)
    except RuntimeError as error:
        require(str(error).startswith("replay did not observe"), str(error))
    else:
        raise RuntimeError("timeout checker accepted a single buffered filler frame")
    print("PASS: the timeout checker requires sustained-pressure setup beyond one buffered frame")

    # Corrupt independent copies in each direction while preserving the other
    # history and, when modifying the journal, its reported counts.
    from copy import deepcopy

    journal = [dict(event="ack_sent", generation=1, stream_id=stream, seq=1, stage=stage)
               for stage in STAGES]
    observed = [dict(event="ack", generation=1, message=dict(stream_id=stream, seq=1, stage=stage))
                for stage in STAGES]
    counts = dict(live=dict(acks_sent=dict.fromkeys(STAGES, 1)))
    check_ack_histories("normal", journal, observed, counts)
    for corrupt_journal in (True, False):
        journal_copy, peer_copy, report_copy = deepcopy((journal, observed, counts))
        if corrupt_journal:
            journal_copy.pop()
            report_copy["live"]["acks_sent"]["submitted"] = 0
        else:
            peer_copy.pop()
        try:
            check_ack_histories("normal", journal_copy, peer_copy, report_copy)
        except RuntimeError as error:
            require(str(error).startswith("ACK histories differ"), str(error))
        else:
            raise RuntimeError("checker accepted mismatched ACK histories")
    print("PASS: checker rejects copied ACK histories corrupted in either direction")
    try:
        check_ack_histories("normal", journal, observed, dict(live=dict(acks_sent=dict.fromkeys(STAGES, 0))))
    except RuntimeError as error:
        require(str(error).startswith("ACK counts differ"), str(error))
    else:
        raise RuntimeError("checker accepted incorrect report ACK counts")
    unresolved_journal = journal[:-1] + [dict(event="submit_unresolved", generation=1, stream_id=stream, seq=1)]
    unresolved_counts = dict(live=dict(acks_sent=dict(received=1, applied=1, submitted=0)))
    for result in (observed, observed[:-1]):
        check_ack_histories("submit-peer-close", unresolved_journal, result, unresolved_counts)
    check_ack_histories("disconnect", journal, observed[:-1], counts)
    print("PASS: checker requires ACK counts and permits only the specified connection loss outcomes")

    # A pair of otherwise valid end histories: a completed send after reading
    # the combined picture/end write, and a queued send which times out.
    key = dict(generation=1, stream_id=stream, session_id="session")
    first = dict(key, seq=1)
    second = dict(key, seq=2)

    def event(kind, picture, **extra):
        return dict(picture, event=kind, **extra)

    def ordered(history):
        return [dict(row, ordinal=i) for i, row in enumerate(history, 1)]

    prefix = [event("session", key), event("accepted", first),
              event("ack_sent", first, stage="received"), event("ack_sent", first, stage="applied"),
              event("draw", first), event("ack_sent", first, stage="submitted"), event("ready", first),
              event("invalidated", first, reason="replacement"), event("accepted", second),
              event("ack_sent", second, stage="received", process_frame=20)]
    applied = event("ack_sent", second, stage="applied")
    drawn = event("draw", second, process_frame=20)
    end_read = event("end_read", second, process_frame=20)
    submitted = event("ack_sent", second, stage="submitted", process_frame=20)
    revoked = event("invalidated", second, reason="end", process_frame=20)
    valid = ordered([*prefix, end_read, applied, drawn, submitted, revoked])
    peer_second = [dict(event="ack", generation=1, message=dict(stream_id=stream, seq=2, stage=stage))
                   for stage in STAGES]
    valid_peer = [*observed, dict(event="sent", label="picture-and-end", records=2), *peer_second]
    valid_report = dict(streams=[dict(end_seen=True)], live=dict(acks_sent=dict.fromkeys(STAGES, 2)))
    check_end_control("end-with-picture", valid, valid_peer)
    check_end_history(valid, valid_report)
    check_ack_histories("end-with-picture", valid, valid_peer, valid_report)

    def rejected(checker, message):
        try:
            checker()
        except RuntimeError as error:
            require(message in str(error), f"wrong rejection: {error}")
        else:
            raise RuntimeError(f"checker accepted corrupt end history: {message}")

    for corrupted, message in (
        ([*valid[:-1], event("ready", second), valid[-1]], "ready after end_read"),
        ([*valid, revoked], "multiple invalidations after end_read"),
        ([*valid[:-1], dict(revoked, reason="disconnect")], "wrong invalidation reason after end_read"),
        ([row for row in valid if row["event"] != "end_read"], "wrong end_read generations"),
        ([*valid, end_read], "wrong end_read generations"),
    ):
        copied = ordered(deepcopy(corrupted))
        rejected(lambda: check_end_history(copied, deepcopy(valid_report)), message)
    print("PASS: end checker rejects late readiness, duplicate or wrong invalidation, and missing or duplicate end_read")

    late = [dict(row, process_frame=21) if row in valid[-2:] else row for row in valid]
    check_end_history(late, valid_report)
    rejected(lambda: check_end_history([*valid[:-1], late[-1]], valid_report),
             "not revoked when its send outcome settled")
    rejected(lambda: check_end_control("end-with-picture", late, valid_peer),
             "did not settle in the post-draw callback")
    print("PASS: draw controls reject a submitted ACK that settles in a later frame")

    ready_end = ordered([*prefix[:7], event("end_read", first, process_frame=26),
                         event("invalidated", first, reason="end", process_frame=26)])
    session_end = ordered([event("session", key), event("end_read", key, process_frame=26),
                           event("invalidated", key, reason="end", process_frame=26)])
    same_poll = ordered([*prefix, applied, drawn, submitted, event("submit_race_poll", second, process_frame=20),
                         end_read, revoked])
    for history in (ready_end, session_end, same_poll):
        check_end_history(history, valid_report)
        delayed = [*history[:-1], dict(history[-1], process_frame=history[-1]["process_frame"] + 1)]
        rejected(lambda: check_end_history(delayed, valid_report), "not revoked immediately at end_read")
    print("PASS: end checker rejects a settled or absent picture that is revoked in a later frame")
    print("PASS: end checker accepts prior readiness revoked at end_read and a session-key invalidation")

    copied, copied_peer, copied_report = deepcopy((valid, valid_peer, valid_report))
    copied[-2] = dict(copied[-2], event="submit_unresolved", socket_state=3, buffered=100)
    copied_report["live"]["acks_sent"]["submitted"] -= 1
    rejected(lambda: check_end_control("end-with-picture", copied, copied_peer), "wrong send outcome after end_read")
    rejected(lambda: check_ack_histories("end-with-picture", copied, copied_peer, copied_report), "ACK histories differ")

    queued_us = 500
    queued = event("submit_waiting", second, buffered=MIN_BUFFERED["submit-end-timeout"], filler_frames=400,
                   queued_us=queued_us)
    unresolved = event("submit_unresolved", second, socket_state=1, buffered=100,
                       observer_us=queued_us + SUBMIT_TIMEOUT_US, process_frame=20)
    timeout = ordered([*prefix, applied, drawn, queued, end_read, unresolved,
                       dict(revoked, failed_seq=2, observer_us=unresolved["observer_us"])])
    timeout_peer = [*observed, *peer_second[:2],
                    dict(event="submit_backpressure", observer_ordinal=timeout[-4]["ordinal"], filler_frames=400),
                    dict(event="sent", label="end"), dict(event="end_read", observer_ordinal=timeout[-3]["ordinal"]),
                    dict(event="submit_timeout", observer_ordinal=timeout[-1]["ordinal"])]
    timeout_report = dict(streams=[dict(end_seen=True, closed_by="receiver", close_code=None)],
                          live=dict(acks_sent=dict(received=2, applied=2, submitted=1)), failure=dict(seq=2))
    check_end_control("submit-end-timeout", timeout, timeout_peer)
    check_end_history(timeout, timeout_report)
    check_ack_histories("submit-end-timeout", timeout, timeout_peer, timeout_report)
    check_backpressure("submit-end-timeout", timeout, timeout_peer, timeout[-1], timeout_report)
    copied, copied_peer, copied_report = deepcopy((timeout, timeout_peer, timeout_report))
    copied[-2] = dict(copied[-2], event="ack_sent", stage="submitted")
    copied_report["live"]["acks_sent"]["submitted"] += 1
    # The destroyed-connection allowance alone cannot prove the ACK drained.
    check_ack_histories("submit-end-timeout", copied, copied_peer, copied_report)
    rejected(lambda: check_end_control("submit-end-timeout", copied, copied_peer), "wrong send outcome after end_read")
    print("PASS: end checker rejects swapped drained and unresolved send outcomes")

    drain_end = dict(end_read, process_frame=19)
    drained = ordered([*prefix, applied, drawn, queued, drain_end, submitted, revoked])
    drain_peer = [*timeout_peer[:-2], dict(event="end_read", observer_ordinal=len(drained) - 2), peer_second[2]]
    check_end_control("submit-end-before-drain", drained, drain_peer)
    drained[-3] = dict(drained[-3], process_frame=20)
    rejected(lambda: check_end_control("submit-end-before-drain", drained, drain_peer), "did not drain in a later poll")
    print("PASS: end checker rejects a queued ACK that drains in the end_read frame")

    def close_report(leg):
        code, unfinished = END_CLOSES[leg]
        made = dict(status="ok", failure=None, streams=[dict(end_seen=True, closed_by="host", close_code=code)],
                    live=dict(loss_reconnects=[]))
        if unfinished:
            made.update(status="replay-failure", failure=dict(
                detail=f'the connection closed (code {code} "") after the end record, leaving {unfinished}'))
        return made

    echo = [peer_second[2], dict(event="sent_close", code=1000), dict(event="close", code=1000, reason="")]
    fetched = [dict(event="fetch"), dict(event="sent", label="end"), dict(event="end_read"),
               dict(event="sent_close", code=1000)]
    close_peers = {"end-peer-close": echo, END_FETCH: fetched}
    for leg in END_CLOSES:
        good = close_report(leg)
        rows_for_leg = close_peers.get(leg, [])
        check_end_close(leg, rows_for_leg, good)
        stream = good["streams"][0]
        for altered, message in (
            (dict(good, live=dict(loss_reconnects=[dict()])), "one connection"),
            (dict(good, live=dict()), "one connection"),
            (dict(good, streams=[stream, stream]), "one connection"),
            (dict(good, streams=[dict(stream, closed_by="receiver")]), "wrong end of the stream"),
            (dict(good, streams=[dict(stream, close_code=1001)]), "wrong end of the stream"),
            (dict(good, streams=[dict(stream, end_seen=False)]), "wrong end of the stream"),
        ):
            rejected(lambda: check_end_close(leg, rows_for_leg, altered), message)
        if END_CLOSES[leg][1] is None:
            rejected(lambda: check_end_close(leg, rows_for_leg, dict(good, status="replay-failure")), "did not finish")
        else:
            for detail in ('the connection closed (code 1000 "") without an end record',
                           good["failure"]["detail"].rsplit(", ", 1)[0] + ", leaving a picture not drawn"):
                rejected(lambda: check_end_close(leg, rows_for_leg, dict(good, failure=dict(detail=detail))),
                         "wrong failure text")
    rejected(lambda: check_end_close("end-peer-close", [*echo[:2], dict(echo[2], reason="end seen")],
                                     close_report("end-peer-close")), "closed before it saw")
    rejected(lambda: check_end_close("end-peer-close", [echo[1], echo[0], echo[2]],
                                     close_report("end-peer-close")), "closed before it saw")
    rejected(lambda: check_end_close(END_FETCH, fetched[1:], close_report(END_FETCH)), "expected one peer fetch")
    rejected(lambda: check_end_close(END_FETCH, [fetched[1], fetched[2], fetched[0], fetched[3]],
                                     close_report(END_FETCH)), "fetch outstanding")
    print("PASS: end-close checker rejects a second connection, the wrong closer, code or text, and a wrong order")

    for leg in QUIT_UNSENT:
        applied_us = queued_us - 100
        quit_us = applied_us + QUIT_AFTER_US
        waited = dict(queued, buffered=MIN_BUFFERED[leg])
        if leg == "submit-quit":
            settled = event("submit_aborted", second, buffered=100, observer_us=quit_us)
            ended = [waited, settled]
            reason = "rigid3d-send"
        else:
            settled = dict(unresolved, observer_us=quit_us)
            ended = [waited, end_read, settled]
            reason = "end"
        history = ordered([*prefix, applied, drawn, *ended, dict(revoked, reason=reason, failed_seq=2)])
        quit_peer = [*observed, *peer_second[:2],
                     dict(event="submit_backpressure", observer_ordinal=history[len(prefix) + 2]["ordinal"],
                          filler_frames=400),
                     *([dict(event="sent", label="end"),
                        dict(event="end_read", observer_ordinal=history[-3]["ordinal"])] if reason == "end" else []),
                     dict(event="submit_quit", observer_ordinal=history[-1]["ordinal"])]
        quit_report = dict(status="replay-failure",
                           failure=dict(seq=2, reason="rigid3d-send", detail=QUIT_UNSENT_DETAIL),
                           streams=[dict(end_seen=reason == "end", closed_by="receiver", close_code=None)],
                           live=dict(acks_sent=dict(received=2, applied=2, submitted=1)),
                           transactions=[dict(seq=1, applied_us=applied_us), dict(seq=2, applied_us=applied_us + 50)])

        def judge(rows, report):
            check_ack_histories(leg, rows, quit_peer, report)
            check_backpressure(leg, rows, quit_peer, rows[-1], report)

        judge(history, quit_report)
        if reason == "end":
            check_end_control(leg, history, quit_peer)
            check_end_history(history, quit_report)
        rejected(lambda: judge([*history[:-1], dict(history[-1], reason="quit-after")],
                               dict(quit_report, status="ok", failure=None)), "did not fail for the unsent ACK")
        rejected(lambda: judge(history, dict(quit_report, failure=dict(quit_report["failure"], detail="other"))),
                 "did not fail for the unsent ACK")
        rejected(lambda: judge(ordered([*history[:-1], history[-1], history[-1]]), quit_report),
                 "wanted one invalidation")
        for observer_us, message in (
            (queued_us + SUBMIT_TIMEOUT_US, "reached its send deadline"),
            (quit_us - 1, "before the quit timer"),
        ):
            moved = [dict(row, observer_us=observer_us) if row["event"] == settled["event"] else row for row in history]
            rejected(lambda: judge(moved, quit_report), message)
    print("PASS: quit checker requires a failure after the quit timer and before the send deadline")

    closing = ordered([*prefix, applied, drawn, queued, end_read, dict(unresolved, socket_state=2), revoked])
    closing_peer = [*observed, *peer_second[:2],
                    dict(event="submit_backpressure", observer_ordinal=closing[-4]["ordinal"], filler_frames=400),
                    dict(event="sent", label="end"), dict(event="end_read", observer_ordinal=closing[-3]["ordinal"]),
                    dict(event="sent_close", code=1000)]
    check_end_control("submit-end-peer-close", closing, closing_peer)
    rejected(lambda: check_end_control("submit-end-peer-close", closing, closing_peer[:-1]), "expected one sent_close")
    drained_closing = [*closing[:-2], dict(closing[-2], event="ack_sent", stage="submitted"), closing[-1]]
    rejected(lambda: check_end_control("submit-end-peer-close", drained_closing, closing_peer),
             "wrong send outcome after end_read")
    print("PASS: end checker requires the peer's CLOSE and an unresolved ACK for a queued send")

    picture = replay_records("normal", 1)[1][1]
    meta, blocks = split_record(picture)
    require(join_record(meta, blocks) == picture, "record split and join changed the vector")
    edited, edited_blocks = split_record(fetch_picture(picture))
    require(edited["textures"][0]["hash"] == FETCH_HASH and len(edited_blocks[2]) == len(blocks[2]) + 32
            and edited["items"][0]["commands"][-1]["f"] == len(blocks[2]) // 4,
            "fetch picture does not draw the HTTP texture")
    resources = split_record(fetch_session(replay_records("normal", 1)[0])[8:])[0]["resources"]
    require((resources["delivery"], resources["fetch"], resources["http_path"]) == ("out-of-band", "http", FETCH_PATH),
            "fetch session does not serve payloads over HTTP")
    print("PASS: the fetch session and picture edit the vectors without changing their files")


def main():
    if sys.argv[1:] == ["--self-test"]:
        self_test()
        return
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("serve", "check"))
    parser.add_argument("leg", choices=LEGS)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    (serve if args.action == "serve" else check)(args.leg, args.directory)


if __name__ == "__main__":
    main()

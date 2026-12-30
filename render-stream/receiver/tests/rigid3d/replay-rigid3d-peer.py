#!/usr/bin/env python3
"""Serve the native wire vectors and verify the exact WebSocket ACK prefixes."""
import argparse
import base64
import contextlib
import ctypes
import hashlib
import io
import json
import os
import re
import select
import signal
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
# RS_RECEIVER_QUIT_AFTER_S is over while the submitted ACK is still queued. The session waits for
# the send until its deadline, and then fails.
QUIT_UNSENT = ("submit-quit", "submit-end-quit")
QUIT_AFTER_US = 3_000_000
# How long after that deadline the receiver may take to give the ACK up.
QUIT_UNSENT_LATE_US = 1_000_000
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
# The host refuses the hello, before any session.
HOST_REFUSAL = "hello-refused"
FAILURES = {
    HOST_REFUSAL: "host-error",
    "item-meta": "item-meta-unexpected",
    "overrun": "rigid3d-credit-overrun",
    "lost-end-empty": "live-disconnected",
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
# A picture lost undrawn with its connection: the replacement draws one, or ends with none.
LOST_END = ("disconnect-before-draw", "lost-end-empty")
LOST_END_DETAIL = "the stream ended after a lost connection had left a picture not drawn"
RECONNECT = ("reset", *LOST_END)
# Ends by RS_RECEIVER_QUIT_AFTER_S with a picture up; quit_frames.gd saves the frames around it.
QUIT = "quit-after"
# The 3D quit timer is over with something unsettled: the session waits for it and ends "ok", or
# fails at the limit of what it waits for.
TIMER_FETCH = ("timer-fetch-late", "timer-fetch-never", "timer-stream-fetch", "timer-backlog-drain",
               "timer-backlog-stuck", "timer-lost-replaced")
TIMER_SUCCESS = ("timer-fetch-late", "timer-draw-resume", "timer-submit-drain", "timer-stream-fetch", "timer-stream",
                 "timer-backlog-drain")
# The failure's reason, what its detail names as unsettled, and the limit after the timer.
TIMER_FETCH_TIMEOUT_US = 2_000_000
TIMER_FAILURES = {
    "timer-fetch-never": ("resource-unavailable", "a picture still being fetched or retried", TIMER_FETCH_TIMEOUT_US),
    "timer-draw-never": ("rigid3d-draw", "a picture not drawn", SUBMIT_TIMEOUT_US),
}
TIMER = (*TIMER_SUCCESS, *TIMER_FAILURES)
TIMER_DETAIL = "the quit timer had ended the session; left "
# How long after its limit, or after the last picture settled, the session may take to end.
TIMER_LATE_US = 1_000_000
# Seconds after the first picture was acknowledged: past the 3 s timer.
TIMER_PAST_S = 3.5
MIN_BUFFERED.update(dict.fromkeys(("timer-submit-drain", "timer-backlog-drain", "timer-backlog-stuck",
                                   "timer-stuck-close"), 2 * 1024 * 1024))
# The runner's limits for timer-lost-refused and timer-stuck-close.
TIMER_CONNECT_TIMEOUT_US = 6_000_000
TIMER_STUCK_FETCH_TIMEOUT_US = 1_000_000
# What the quit timer's absolute limit adds to the fetch timeout.
TIMER_MARGIN_US = 10_000_000
# The fetch timeout each leg runs with: the runner's where it sets one, else the receiver's own.
TIMER_FETCH_TIMEOUTS_US = {"timer-fetch-never": TIMER_FETCH_TIMEOUT_US,
                           "timer-stuck-close": TIMER_STUCK_FETCH_TIMEOUT_US}
FETCH_TIMEOUT_US = 10_000_000
# What the peer's deadline allows past the absolute limit, for the receiver to close and exit.
TIMER_PEER_SLACK_S = 5
# Legs with a lost or stuck connection, or a queue that never drains: status, reason, failure
# detail (None: judged by its start, or no failure) and each (connection, seq)'s history.
SETTLED = ["accepted", "received", "applied", "draw", "submitted", "ready"]
UNDRAWN = ["accepted", "received", "applied", "draw_paused"]
# The connect clock's detail goes on with the destination and socket state.
TIMER_REFUSED_DETAIL = TIMER_DETAIL.removesuffix("left ") + "no open connection to "
LOST_UNDRAWN = ("replay-failure", "live-disconnected",
                TIMER_DETAIL.removesuffix("left ") + "a lost connection had left a picture not drawn",
                {(1, 1): SETTLED, (1, 2): UNDRAWN})
TIMER_CLOSED = {
    "timer-backlog-stuck": ("replay-failure", "rigid3d-send",
                            "submitted ACK was not sent when the quit timer ended the session",
                            {(1, 1): SETTLED, (1, 2): SETTLED[:4]}),
    "timer-lost-refused": ("replay-failure", "live-connect-failed", None, {(1, 1): SETTLED}),
    "timer-lost-accept": ("ok", "quit-after", None, {(1, 1): SETTLED}),
    "timer-lost-undrawn": LOST_UNDRAWN,
    "timer-lost-idle": LOST_UNDRAWN,
    "timer-lost-replaced": ("ok", "quit-after", None, {(1, 1): SETTLED, (1, 2): UNDRAWN, (2, 1): SETTLED}),
    "timer-stuck-close": ("replay-failure", "live-disconnected",
                          TIMER_DETAIL.removesuffix("left ") + "the connection had not finished closing",
                          {(1, 1): SETTLED}),
}
LEGS = ("normal", "reverse", "no-depth", "yaw", *RECONNECT, RECOVERY[0], *DRAIN_SUCCESS, *END_SUCCESS, QUIT, *TIMER, *TIMER_CLOSED,
        *FAILURES)


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def journal_reason(reason):
    """The receiver journals a failure under its own reason, but a lost connection as "disconnect"."""
    return "disconnect" if reason == "live-disconnected" else reason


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

    def close_first(self, code=1000, reason=b""):
        """Send CLOSE and record the reply: an echo, unless the receiver had closed already."""
        self.sock.sendall(packet(8, struct.pack(">H", code) + reason))
        self.note("sent_close", code=code)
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


def texture_payload(value):
    """A 16x16 RGBA8 texture payload, distinct for each value."""
    data = struct.pack("<I", value) * 256
    meta = json.dumps(dict(type="texture-2d", format="RGBA8", width=16, height=16, mipmaps=False,
                           data_bytes=len(data)), separators=(",", ":")).encode("ascii")
    return b"GRT1\r\n\x1a\n" + struct.pack("<I", len(meta)) + meta + struct.pack("<I", len(data)) + data


def stream_picture(record, seq, payload=None):
    """The vector's second picture as the patch `seq`, drawing `payload` over HTTP if given."""
    if payload is not None:
        record = fetch_picture(record, hashlib.sha256(payload).hexdigest())
    meta, blocks = split_record(record)
    meta.update(seq=seq, base_seq=seq - 1, frame=10 * seq)
    # The item's commands do not change from picture to picture, so neither does its content version.
    for texture in meta["textures"]:
        texture["version"] = seq - 1
    return join_record(meta, blocks)


def fetch_picture(record, texture_hash=FETCH_HASH):
    """The vector's second picture with its HUD item also drawing an HTTP texture."""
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
        version=1, hash=texture_hash, format="RGBA8", source_format=None, width=16, height=16,
        mipmaps=False, payload_bytes=1135, variants=[], canvas=None,
    )]
    return join_record(meta, blocks)


def play_end_fetch(peer, listener, session, pictures, directory):
    second = fetch_picture(pictures[1])
    peer.send(second, label="seq-2")
    peer.expect_acks(2, STAGES[:1])
    listener.settimeout(10)
    resource, start = accept_resource(listener, FETCH_HASH)
    with resource:
        peer.note("fetch", request=start)
        peer.send(end_record(session, [pictures[0], second]), label="end")
        ended = wait_for_observation(directory, "end_read", 2)
        peer.note("end_read", observer_ordinal=ended["ordinal"])
        peer.close_first()


def accept_resource(listener, texture_hash):
    """One GET for the texture: its open socket and request line."""
    resource, _ = listener.accept()
    resource.settimeout(10)
    request = bytearray()
    while not request.endswith(b"\r\n\r\n"):
        require(len(request) < 8192, "oversized resource request")
        request.extend(read_exact(resource, 1))
    start = request.decode("ascii").split("\r\n")[0]
    require(start == f"GET {FETCH_PATH}{texture_hash} HTTP/1.1", f"unexpected request line {start!r}")
    return resource, start


def answer_resource(resource, status, body=b""):
    head = f"HTTP/1.1 {status}\r\nContent-Length: {len(body)}\r\nConnection: close\r\n\r\n"
    resource.sendall(head.encode("ascii") + body)


def timer_acks(peer, seq, stages):
    """The ACKs in order. A receiver that closed instead ends the leg's script, not the check."""
    for stage in stages:
        observed = peer.read()
        if observed is None:
            raise EOFError("receiver closed")
        require(observed == (seq, stage), f"expected ACK {(seq, stage)}, got {observed}")


def receiver_spoke(peer, listener):
    """Waits for a resource request (False) or for anything from the receiver (True)."""
    ready, _, _ = select.select([peer.sock, listener], [], [], 20)
    require(ready, "neither a resource request nor a word from the receiver")
    return listener not in ready


def timer_fetch_timeout_us(leg):
    return TIMER_FETCH_TIMEOUTS_US.get(leg, FETCH_TIMEOUT_US)


def require_within_absolute_limit(leg, ended_after_us):
    """No quit-timer session outlives the timer by more than the fetch timeout plus the margin."""
    require(ended_after_us <= timer_fetch_timeout_us(leg) + TIMER_MARGIN_US + TIMER_LATE_US,
            "ended past the absolute limit")


@contextlib.contextmanager
def peer_deadline(seconds):
    """One monotonic limit over every wait inside: a receiver that never ends fails the peer."""
    def expired(_signal, _frame):
        raise RuntimeError(f"the receiver did not end within {seconds:g} s of the quit timer's start")

    previous = signal.signal(signal.SIGALRM, expired)
    signal.setitimer(signal.ITIMER_REAL, seconds)
    try:
        yield
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, previous)


def play_timer(peer, leg, pictures, directory, listener, seconds=None):
    """The first picture has been acknowledged, so the receiver's quit timer runs."""
    if seconds is None:
        absolute_us = QUIT_AFTER_US + timer_fetch_timeout_us(leg) + TIMER_MARGIN_US
        seconds = absolute_us / 1_000_000 + TIMER_PEER_SLACK_S
    with peer_deadline(seconds):
        play_timer_script(peer, leg, pictures, directory, listener)


def play_timer_script(peer, leg, pictures, directory, listener):
    started = time.monotonic()

    def hold_until(seconds):
        time.sleep(max(0.0, started + seconds - time.monotonic()))

    try:
        if leg in ("timer-stream", "timer-stream-fetch"):
            # The next picture for every submitted ACK, until the receiver closes.
            seq = 1
            while True:
                seq += 1
                payload = texture_payload(seq) if leg in TIMER_FETCH else None
                peer.send(stream_picture(pictures[1], seq, payload), label=f"seq-{seq}")
                timer_acks(peer, seq, STAGES[:1])
                if payload is not None:
                    if receiver_spoke(peer, listener):
                        break
                    resource, start = accept_resource(listener, hashlib.sha256(payload).hexdigest())
                    with resource:
                        peer.note("fetch", request=start)
                        # Slow enough that one fetch is certainly pending when the timer is over.
                        hold_until(TIMER_PAST_S if time.monotonic() - started > 2.2 else
                                   time.monotonic() - started + 0.3)
                        answer_resource(resource, "200 OK", payload)
                timer_acks(peer, seq, STAGES[1:])
        elif leg == "timer-fetch-late":
            payload = texture_payload(2)
            texture_hash = hashlib.sha256(payload).hexdigest()
            peer.send(fetch_picture(pictures[1], texture_hash), label="seq-2")
            timer_acks(peer, 2, STAGES[:1])
            listener.settimeout(10)
            resource, start = accept_resource(listener, texture_hash)
            with resource:
                peer.note("fetch", request=start)
                hold_until(TIMER_PAST_S)
                answer_resource(resource, "200 OK", payload)
                peer.note("fetch_answered")
                timer_acks(peer, 2, STAGES[1:])
        elif leg == "timer-fetch-never":
            payload = texture_payload(2)
            texture_hash = hashlib.sha256(payload).hexdigest()
            peer.send(fetch_picture(pictures[1], texture_hash), label="seq-2")
            timer_acks(peer, 2, STAGES[:1])
            listener.settimeout(10)
            # Every attempt is told to retry, until the receiver gives the session up.
            while not receiver_spoke(peer, listener):
                resource, _ = accept_resource(listener, texture_hash)
                with resource:
                    answer_resource(resource, "503 Service Unavailable")
                    peer.note("fetch_refused")
        elif leg == "timer-draw-never":
            peer.send(pictures[1], label="seq-2")
            timer_acks(peer, 2, STAGES[:2])
        elif leg == "timer-draw-resume":
            peer.send(pictures[1], label="seq-2")
            timer_acks(peer, 2, STAGES[:2])
            paused = wait_for_observation(directory, "draw_paused", 2)
            peer.note("draw_paused", observer_ordinal=paused["ordinal"])
            hold_until(TIMER_PAST_S)
            (directory / "resume-draw").touch(exist_ok=False)
            peer.note("resume_draw")
            timer_acks(peer, 2, STAGES[2:])
        elif leg in ("timer-backlog-drain", "timer-backlog-stuck"):
            payload = texture_payload(2)
            texture_hash = hashlib.sha256(payload).hexdigest()
            peer.send(fetch_picture(pictures[1], texture_hash), label="seq-2")
            waiting = wait_for_observation(directory, "backlog", 2)
            frames = waiting["filler_frames"]
            require(1 < frames <= MAX_FILLER_FRAMES and waiting["buffered"] >= MIN_BUFFERED[leg],
                    "inconclusive: missing real backlog")
            peer.filler_limit = frames
            listener.settimeout(10)
            resource, start = accept_resource(listener, texture_hash)
            with resource:
                peer.note("fetch", request=start)
                hold_until(TIMER_PAST_S)
                answer_resource(resource, "200 OK", payload)
                peer.note("fetch_answered")
            if leg == "timer-backlog-drain":
                timer_acks(peer, 2, STAGES)
            else:
                # Nothing is read until the receiver has given up.
                wait_for_end(directory, 15)
        elif leg == "timer-stuck-close":
            wait_for_observation(directory, "backlog", 1)
            # A CLOSE whose reply cannot pass the queued filler, because nothing more is read.
            peer.sock.sendall(packet(8, struct.pack(">H", 1000)))
            peer.note("sent_close", code=1000)
            wait_for_end(directory, 25)
            return
        elif leg in TIMER_CLOSED:
            play_timer_loss(peer, leg, pictures, directory, listener, hold_until)
            return
        else:
            require(leg == "timer-submit-drain", f"no script for {leg}")
            # Queued late enough that its send deadline is well past the timer.
            hold_until(1.5)
            peer.send(pictures[1], label="seq-2")
            timer_acks(peer, 2, STAGES[:2])
            waiting = wait_for_observation(directory, "submit_waiting", 2)
            frames = waiting["filler_frames"]
            require(1 < frames <= MAX_FILLER_FRAMES and waiting["buffered"] >= MIN_BUFFERED[leg],
                    "inconclusive: missing real submit backpressure")
            peer.filler_limit = frames
            peer.note("submit_backpressure", observer_ordinal=waiting["ordinal"], filler_frames=frames)
            hold_until(3.3)
            peer.note("drain")
            timer_acks(peer, 2, STAGES[2:])
        while peer.read() is not None:
            pass
    except (BrokenPipeError, ConnectionResetError, EOFError):
        peer.note("eof")


def play_timer_loss(peer, leg, pictures, directory, listener, hold_until):
    """Drop the connection while the quit timer runs, then withhold or grant a replacement."""
    if leg in ("timer-lost-undrawn", "timer-lost-idle", "timer-lost-replaced"):
        # The receiver leaves this one undrawn: it is lost with its connection.
        peer.send(pictures[1], label="seq-2")
        timer_acks(peer, 2, STAGES[:2])
    if leg == "timer-lost-refused":
        listener.close()
    peer.note("disconnect")
    peer.sock.shutdown(socket.SHUT_RDWR)
    if leg in ("timer-lost-refused", "timer-lost-undrawn"):
        # The receiver ends by itself; meanwhile its attempts are refused, or wait in the backlog.
        wait_for_end(directory, 20)
        return
    if leg == "timer-lost-accept":
        hold_until(TIMER_PAST_S)
    listener.settimeout(10)
    sock, _ = listener.accept()
    with sock:
        sock.settimeout(20)
        replacement = Peer(sock, 2, peer.log)
        session, replacements, replacement.stream_id = replay_records(leg, 2)
        if leg == "timer-lost-replaced":
            payload = texture_payload(7)
            texture_hash = hashlib.sha256(payload).hexdigest()
            replacement.send(fetch_session(session), fetch_picture(replacements[0], texture_hash), label="seq-1")
            timer_acks(replacement, 1, STAGES[:1])
            resource, start = accept_resource(listener, texture_hash)
            with resource:
                replacement.note("fetch", request=start)
                hold_until(TIMER_PAST_S)
                answer_resource(resource, "200 OK", payload)
            timer_acks(replacement, 1, STAGES[1:])
        elif leg == "timer-lost-accept":
            replacement.send(session, replacements[0], label="offered")
        else:
            replacement.send(session, label="session")
        while replacement.read() is not None:
            pass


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


def watch_directory(directory, mask, found, timeout, missing):
    """Waits for `found` to return something other than None, rechecked on each event in `directory`."""
    # Register before the first look so a change cannot be missed. The
    # rendered runner already requires Linux for its child-process wait.
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
    if fd < 0:
        raise OSError(ctypes.get_errno(), "inotify_init1")
    try:
        if libc.inotify_add_watch(fd, os.fsencode(directory), mask) < 0:
            raise OSError(ctypes.get_errno(), "inotify_add_watch")
        deadline = time.monotonic() + timeout
        while True:
            result = found()
            if result is not None:
                return result
            remaining = max(0, deadline - time.monotonic())
            require(select.select([fd], [], [], remaining)[0], f"inconclusive: missing {missing}")
            os.read(fd, 65536)
    finally:
        os.close(fd)


def wait_for_observation(directory, event, seq):
    journal = directory / "observations.jsonl"
    events = (event,) if isinstance(event, str) else event

    def found():
        if journal.exists():
            for line in journal.read_bytes().splitlines(keepends=True):
                if not line.endswith(b"\n"):
                    continue
                row = json.loads(line)
                if row["event"] in events and row.get("seq") == seq:
                    return row
        return None

    modify_or_create = 0x002 | 0x100
    return watch_directory(directory, modify_or_create, found, 10, f"{event} for replay seq {seq}")


def wait_for_end(directory, timeout):
    """Until the receiver has written its report: it has ended, whatever its verdict."""
    report = directory / "applied.json"
    close_write_or_move = 0x008 | 0x080
    watch_directory(directory, close_write_or_move, lambda: True if report.exists() and report.stat().st_size else None,
                    timeout, "the receiver's report")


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


def check_submit_probe(row):
    buffered = row["buffered"]
    require(buffered == 0,
            f"the receiver counted the submitted ACK as sent while {buffered} bytes were still queued")


def play_backpressure(peer, leg, session, pictures, clean, directory, receiver_pid):
    peer.send(pictures[1], label="seq-2")
    peer.expect_acks(2, STAGES[:2])
    # Leave the TCP receive window full until the receiver records that a real
    # poll left the submitted ACK queued behind the replay filler.
    waiting = wait_for_observation(directory, ("submit_waiting", "submit_probe"), 2)
    if waiting["event"] == "submit_probe":
        check_submit_probe(waiting)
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
    if leg == END_FETCH or leg in TIMER_FETCH:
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

    if leg == "lost-end-empty" and peer.generation == 2:
        peer.send(end_record(session, [], fulls=0), label="end")
        peer.finish([])
        return
    completed = pictures if leg in ("normal", "reverse", "reset", "yaw", QUIT) else pictures[:1]
    for seq, record in enumerate(completed, 1):
        peer.picture(record, seq)
    clean = [(seq, stage) for seq in range(1, len(completed) + 1) for stage in STAGES]

    if leg in TIMER or leg in TIMER_CLOSED:
        play_timer(peer, leg, pictures, directory, listener)
        return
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
    if leg in LOST_END and peer.generation == 1:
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
        if leg in (*BACKPRESSURE, *MIN_BUFFERED):
            receive_bytes = 4096 if leg in MIN_BUFFERED else 16_384
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, receive_bytes)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(60)
        print(listener.getsockname()[1], flush=True)
        receiver_pid = None
        for generation in range(1, 3 if leg in RECONNECT else 2):
            if generation == 2 and leg in LOST_END:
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
                elif leg == HOST_REFUSAL:
                    Peer(sock, generation, log).close_first(1002, b"protocol")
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
    # A peer that sends CLOSE reads on, so it may or may not get the ACK, and only after that CLOSE.
    # A peer that disconnects reads nothing more. After a send timeout or a quit with the ACK queued
    # while OPEN, the receiver drops the transport: a whole ACK means no queue.
    if leg in (*PEER_CLOSE, "submit-end-peer-close"):
        require(acks == expected or actual_submit, f"wrong lost-connection ACK prefix: {acks}")
        if actual_submit:
            read_at, = (i for i, row in enumerate(peer_rows) if row["event"] == "ack"
                        and row["message"]["seq"] == 2 and row["message"]["stage"] == "submitted")
            require(any(row["event"] == "sent_close" for row in peer_rows[:read_at]),
                    "peer recorded submitted before it sent CLOSE")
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
        deadline_us = waiting["queued_us"] + SUBMIT_TIMEOUT_US
        require(first["applied_us"] + QUIT_AFTER_US < deadline_us,
                "quit timer was not over before the send deadline")
        require(outcome["observer_us"] >= deadline_us, "queued submit was given up before its send deadline")
        require(outcome["observer_us"] - deadline_us <= QUIT_UNSENT_LATE_US,
                "queued submit was given up too late after its send deadline")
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


def check_timer(leg, rows, peer_rows, report):
    first, = (row for row in report["transactions"] if row["seq"] == 1)
    quit_us = first["applied_us"] + QUIT_AFTER_US
    pictures = {}
    for row in rows:
        kind = row["stage"] if row["event"] == "ack_sent" else row["event"]
        if kind in ("accepted", *STAGES, "draw_paused", "draw", "ready"):
            pictures.setdefault(row["seq"], {})[kind] = row
    require(list(pictures) == list(range(1, len(pictures) + 1)) and len(pictures) >= 2,
            f"wrong accepted pictures: {list(pictures)}")
    journal = [(row["seq"], row["stage"]) for row in rows if row["event"] == "ack_sent"]
    peer = [(row["message"]["seq"], row["message"]["stage"]) for row in peer_rows if row["event"] == "ack"]
    require(peer == journal, f"ACK histories differ: journal {journal}, peer {peer}")
    require(report["live"]["acks_sent"] == {stage: sum(sent == stage for _, sent in journal) for stage in STAGES},
            f"ACK counts differ from journal: {report['live']['acks_sent']}")
    terminal = rows[-1]
    require(terminal["event"] == "invalidated", f"session did not end with an invalidation: {terminal['event']}")
    complete = ["accepted", "received", "applied", "draw", "submitted", "ready"]
    require_within_absolute_limit(leg, terminal["observer_us"] - quit_us)
    if leg in TIMER_FAILURES:
        reason, unsettled, limit_us = TIMER_FAILURES[leg]
        failure = report.get("failure") or {}
        require(report["status"] == "replay-failure" and failure.get("reason") == reason
                and failure.get("detail") == TIMER_DETAIL + unsettled and failure.get("seq") == 2,
                f"quit did not fail for {unsettled}: {report['status']} {failure}")
        require(terminal["reason"] == reason, f"wrong terminal invalidation: {terminal['reason']}")
        require(terminal["observer_us"] - quit_us >= limit_us, "failed before the limit after the timer")
        require(terminal["observer_us"] - quit_us <= limit_us + TIMER_LATE_US, "failed too late after the limit")
        stopped = ["accepted", "received"] + (["applied", "draw_paused"] if leg == "timer-draw-never" else [])
        require(len(pictures) == 2 and list(pictures[1]) == complete and list(pictures[2]) == stopped,
                f"wrong picture histories: {[list(history) for history in pictures.values()]}")
        if leg == "timer-fetch-never":
            require(sum(row["event"] == "fetch_refused" for row in peer_rows) >= 2, "fetch was not retried")
        return
    require(report["status"] == "ok" and terminal["reason"] == "quit-after",
            f"session did not end ok by the timer: {report['status']} {terminal['reason']}")
    for seq, history in pictures.items():
        require([kind for kind in history if kind != "draw_paused"] == complete,
                f"accepted picture {seq} was not settled: {list(history)}")
    require(terminal["observer_us"] >= quit_us, "ended before the timer")
    last = pictures[len(pictures)]
    require(terminal["observer_us"] - max(quit_us, last["ready"]["observer_us"]) <= TIMER_LATE_US,
            "ended too late after the last picture settled")
    # A picture read by the poll of the frame in which the timer became due is still accepted.
    require(last["accepted"]["observer_us"] <= quit_us + 100_000, "accepted a picture after the timer")
    # Once a picture has settled past the timer, the next frame ends the session before it polls.
    require(all(pictures[seq]["ready"]["observer_us"] < quit_us for seq in range(1, len(pictures))),
            "accepted a picture after one had settled past the timer")
    if leg == "timer-stream":
        require(len(pictures) >= 10, f"no steady stream: {len(pictures)} pictures")
        return
    unsettled = {"timer-fetch-late": "applied", "timer-stream-fetch": "applied", "timer-draw-resume": "draw",
                 "timer-submit-drain": "submitted", "timer-backlog-drain": "applied"}[leg]
    require(last["accepted"]["observer_us"] < quit_us < last[unsettled]["observer_us"],
            f"the last picture was not waiting to be {unsettled} when the timer was over")
    if leg == "timer-fetch-late":
        require(len(pictures) == 2 and sum(row["event"] == "fetch_answered" for row in peer_rows) == 1,
                "the late fetch was not answered")
    if leg == "timer-stream-fetch":
        require(len(pictures) >= 3, f"no steady stream: {len(pictures)} pictures")
    if leg == "timer-draw-resume":
        require("draw_paused" in last, "draw was not suspended")
    if leg == "timer-backlog-drain":
        backlog, = (row for row in rows if row["event"] == "backlog")
        require(backlog["buffered"] >= MIN_BUFFERED[leg] and backlog["observer_us"] < quit_us,
                "received ACK was not queued when the timer was over")
    if leg == "timer-submit-drain":
        waiting, = (row for row in rows if row["event"] == "submit_waiting")
        require(waiting["buffered"] >= MIN_BUFFERED[leg] and waiting["queued_us"] < quit_us,
                "submitted ACK was not queued when the timer was over")
        require(quit_us < last["submitted"]["sent_us"] < waiting["queued_us"] + SUBMIT_TIMEOUT_US,
                "queued ACK did not drain after the timer and before its deadline")


def check_timer_closed(leg, rows, peer_rows, report):
    status, reason, detail, histories = TIMER_CLOSED[leg]
    first, = (row for row in report["transactions"] if (row["stream"], row["seq"]) == (1, 1))
    quit_us = first["applied_us"] + QUIT_AFTER_US
    pictures = {}
    for row in rows:
        kind = row["stage"] if row["event"] == "ack_sent" else row["event"]
        if kind in (*SETTLED, "draw_paused"):
            pictures.setdefault((row["generation"], row["seq"]), {})[kind] = row
    require({key: list(history) for key, history in pictures.items()} == histories,
            f"wrong picture histories: {[(key, list(history)) for key, history in pictures.items()]}")
    journal = [(row["generation"], row["seq"], row["stage"]) for row in rows if row["event"] == "ack_sent"]
    peer = [(row["generation"], row["message"]["seq"], row["message"]["stage"])
            for row in peer_rows if row["event"] == "ack"]
    # A queue that never drains keeps everything of the second picture from the peer.
    received = journal[:len(STAGES)] if leg == "timer-backlog-stuck" else journal
    require(peer == received, f"ACK histories differ: journal {journal}, peer {peer}")
    require(report["live"]["acks_sent"] == {stage: sum(sent[2] == stage for sent in journal) for stage in STAGES},
            f"ACK counts differ from journal: {report['live']['acks_sent']}")
    terminal = rows[-1]
    require(terminal["event"] == "invalidated", f"session did not end with an invalidation: {terminal['event']}")
    failure = report.get("failure") or {}
    require(report["status"] == status and failure.get("reason") == (None if status == "ok" else reason),
            f"wrong outcome: {report['status']} {failure}")
    require(detail is None or failure.get("detail") == detail, f"wrong failure detail: {failure}")
    if leg == "timer-lost-refused":
        require(str(failure.get("detail")).startswith(TIMER_REFUSED_DETAIL), f"wrong failure detail: {failure}")
    require(terminal["reason"] == journal_reason(reason), f"wrong terminal invalidation: {terminal['reason']}")
    ended_us = terminal["observer_us"]
    losses = report["live"].get("loss_reconnects", [])
    require(len(losses) == (1 if leg.startswith("timer-lost-") else 0), f"wrong losses: {len(losses)}")

    def ended(from_us, what):
        require(ended_us >= from_us, f"ended before {what}")
        require(ended_us - from_us <= TIMER_LATE_US, f"ended too late after {what}")

    if leg in ("timer-backlog-stuck", "timer-stuck-close"):
        backlog, = (row for row in rows if row["event"] == "backlog")
        require(backlog["buffered"] >= MIN_BUFFERED[leg], "no real backlog")
    if leg == "timer-backlog-stuck":
        second = pictures[1, 2]
        require(second["accepted"]["observer_us"] < quit_us < second["applied"]["observer_us"],
                "the picture was not waiting for its fetch when the timer was over")
        ended(second["draw"]["observer_us"] + SUBMIT_TIMEOUT_US, "the send deadline")
    elif leg == "timer-stuck-close":
        require(any(row["event"] == "invalidated" and row["reason"] == "disconnect"
                    and row["observer_us"] < quit_us for row in rows), "not closing when the timer was over")
        ended(quit_us + TIMER_STUCK_FETCH_TIMEOUT_US + TIMER_MARGIN_US, "the absolute limit")
    elif leg == "timer-lost-refused":
        require(losses[0]["opened_us"] is None, "a replacement connection opened")
        # The timeout belongs to the replacement, which was never answered and so has no session
        # (receiver.gd: _start_next_connection, _rigid3d_session_key).
        ends = [(row["generation"], row["reason"]) for row in rows if row["event"] == "invalidated"]
        require(ends == [(1, "disconnect"), (2, "live-connect-failed")], f"wrong invalidations: {ends}")
        require([row["generation"] for row in rows if row["event"] == "session"] == [1],
                "not one session, of the lost connection")
        ended(losses[0]["lost_us"] + TIMER_CONNECT_TIMEOUT_US, "the connect timeout")
    elif leg == "timer-lost-accept":
        require(any(row["event"] == "sent" and row["label"] == "offered" for row in peer_rows),
                "no picture was offered on the replacement")
        require(losses[0]["opened_us"] is not None and losses[0]["opened_us"] > quit_us,
                "the replacement did not open after the timer")
        ended(losses[0]["opened_us"], "the replacement opened")
    elif leg == "timer-lost-undrawn":
        require(losses[0]["opened_us"] is None, "a replacement connection opened")
        ended(quit_us, "the timer")
    elif leg == "timer-lost-idle":
        require(losses[0]["opened_us"] is not None and losses[0]["opened_us"] < quit_us,
                "the replacement was not open when the timer was over")
        ended(quit_us, "the timer")
    else:
        replaced = pictures[2, 1]
        require(replaced["accepted"]["observer_us"] < quit_us < replaced["applied"]["observer_us"],
                "the replacement's picture was not in flight when the timer was over")
        ended(replaced["ready"]["observer_us"], "the replacement's picture settled")
    require_within_absolute_limit(leg, ended_us - quit_us)


def check_lost_end(leg, rows, peer_rows, report):
    empty = leg == "lost-end-empty"
    failure = report.get("failure") or {}
    if empty:
        require(report["status"] == "replay-failure" and failure.get("reason") == "live-disconnected"
                and failure.get("detail") == LOST_END_DETAIL,
                f"the lost picture did not fail the stream: {report['status']} {failure}")
    else:
        require(report["status"] == "ok" and not failure,
                f"the replaced picture failed the stream: {report['status']} {failure}")
    require(len(report["live"].get("loss_reconnects", [])) == 1, "wanted one lost connection")
    replacement = [row["stage"] if row["event"] == "ack_sent" else row["event"] for row in rows
                   if row.get("generation") == 2 and row.get("seq") == 1
                   and row["event"] in ("accepted", "ack_sent", "draw", "ready")]
    require(replacement == ([] if empty else SETTLED), f"wrong replacement picture: {replacement}")
    require(any(row["event"] == "invalidated" and row["generation"] == 2 and row["reason"] == "end" for row in rows),
            "the end was not revoked")
    require(any(row["event"] == "sent" and row["label"] == "end" and row["generation"] == 2 for row in peer_rows),
            "no end record on the replacement")


def check_row_pictures(rows, version=1):
    """A consumer holds one picture, from its `accepted` row to its `invalidated` row. The receiver
    revokes it before it accepts the next one or writes a session, no row names a picture it does
    not hold, and it is ready at most once, after its sent `submitted`.

    Version 2 also reads back one frame after a connection's picture ends (`ended_frame`), while it
    holds a complete picture. The receiver can write that frame for a replacement that closes before
    its session, over the lost connection's picture and with no revocation of the replacement's own
    generation. No leg does that, so that row is refused here rather than followed."""
    held, may_ready, read, ended, opened = None, False, set(), set(), 0
    complete, framed = False, False
    for at, row in enumerate(rows):
        kind, picture = row["event"], (row.get("generation"), row.get("seq"))
        if kind == "session":
            require(picture[0] > opened, f"a second or late session row of generation {picture[0]}")
            opened = picture[0]
            complete, framed = False, False  # receiver.gd: _begin_session forgets the picture.
        elif picture[0] is not None:
            # Connections only count up, and only a revocation of nothing precedes its session.
            # The frame after a failure that ends a connection still without its session
            # (receiver.gd: _fail, _rigid3d_session_key) is the last row.
            drawn = (kind == "ended_frame" and at == len(rows) - 1
                     and "detail" in rows[at - 1] and "seq" not in rows[at - 1])
            require(picture[0] == opened
                    or picture[0] > opened and (kind == "invalidated" and "seq" not in row or drawn),
                    f"{kind} row of generation {picture[0]} without its session")
        if kind == "ended_frame":
            # receiver.gd: _watch_rigid3d_end, called at CLOSING and by _fail, once until the next
            # session. Its frame follows the revocation, or the resync request that a prediction
            # revocation writes. A row can follow only a frame read back while the receiver runs on:
            # at CLOSING, whose `disconnect` has no `detail`, or after a resync request. It is a new
            # session or a revocation of nothing. A failure and the end record are the last of their
            # session: _fail quits, and nothing reconnects past the end (_end_rigid3d_stream).
            before = rows[at - 1]
            after = rows[at + 1] if at + 1 < len(rows) else None
            require(version == 2 and complete and not framed
                    and before.get("generation") == picture[0]
                    and (before["event"] == "resync_sent" or before["event"] == "invalidated"
                         and before["reason"] not in ("replacement", "quit-after", "prediction"))
                    and (after is None or (before["event"] == "resync_sent" or before["reason"] == "disconnect")
                         and "detail" not in before
                         and (after["event"] == "session"
                              or after["event"] == "invalidated" and "seq" not in after)),
                    "no right run writes this ended_frame row")
            framed = True
        if kind == "accepted":
            require(held is None, f"picture {picture} was accepted before {held} was revoked")
            held, may_ready = picture, False
        elif kind == "invalidated":
            # With no picture, the receiver revokes by the session key, which has no seq.
            require(picture == held or held is None and "seq" not in row,
                    f"revocation of {picture} while {held} was held")
            reason = row["reason"]
            if held is None:
                # The end record revokes once a connection: every later reason is `end`, and no
                # second one is written. A failure and the quit timer write last. A failed
                # `predict_check` asks for its resync at once, or fails.
                after = rows[at + 1] if at + 1 < len(rows) else {}
                if "detail" in row or reason == "quit-after":
                    # The end read with nothing held revokes at once, so no `end` has a `detail`.
                    # Version 2 reads back the frame drawn after a failure (receiver.gd: _fail),
                    # so that one row, which version 1 never writes, may follow a failure.
                    drawn = (version == 2 and "detail" in row and at == len(rows) - 2
                             and rows[-1]["event"] == "ended_frame"
                             and rows[-1]["generation"] == row.get("generation"))
                    written = (at == len(rows) - 1 or drawn) and reason != "end"
                elif reason == "prediction":
                    written = "detail" in after or (after.get("event") == "resync_sent"
                                                    and after["failed_seq"] == row["failed_seq"])
                else:
                    written = reason == "end"
                require(written and (reason == "end") == (picture[0] in read) and picture[0] not in ended,
                        f"no right run writes this {reason} revocation with nothing held")
            if reason == "end":
                ended.add(picture[0])
            held, may_ready = None, False
        elif kind == "session":
            require(held is None, f"a session row while {held} was held")
        elif kind == "resync_sent":
            before = rows[at - 1]
            require(before.get("reason") == "prediction"
                    and (before["generation"], before["failed_seq"]) == (picture[0], row["failed_seq"]),
                    "resync_sent row not directly after its prediction revocation")
        elif "seq" in row:
            require(picture == held, f"{kind} row of {picture} while {held} was held")
            if kind == "ready":
                require(may_ready, f"ready row of {picture} without one unused submitted ACK")
                may_ready = False
            elif kind == "ack_sent" and row["stage"] == "submitted":
                may_ready = complete = True
            elif kind == "backlog":
                # A replay control queues it at once: on receipt, or else once the picture is ready.
                follows = "accepted" if rows[0].get("replay_control") == "received-backlog" else "ready"
                require(rows[at - 1]["event"] == follows, f"backlog row of {picture} not directly after {follows}")
        elif kind == "end_read":
            read.add(picture[0])


def check_required_sessions(leg, rows):
    # The item-meta refusal follows a session. The idle replacement may still be
    # waiting for its session when the timer ends, but a stream ID proves receipt.
    expected = [1, 2] if leg == "timer-lost-idle" and rows[-1]["stream_id"] else [1]
    sessions = [row["generation"] for row in rows if row["event"] == "session"]
    require(sessions == expected, f"{leg}: expected session rows for generations {expected}, got {sessions}")


def check(leg, directory):
    rows = [json.loads(line) for line in (directory / "observations.jsonl").read_text().splitlines()]
    for row in rows:
        if row["event"] == "submit_probe":
            check_submit_probe(row)
            raise RuntimeError("inconclusive: partial submit drained before the pause")
    require([row["ordinal"] for row in rows] == list(range(1, len(rows) + 1)), "invalid observer order")
    require(rows[0]["event"] == "policies" and rows[0]["parameters_only"] is True
            and rows[0]["reject_resource_redirects"] is True, "receiver policies missing")
    report = json.loads((directory / "applied.json").read_text())
    check_row_pictures(rows)
    if leg in ("item-meta", "timer-lost-idle"):
        check_required_sessions(leg, rows)
    if leg in LOST_END:
        peer_rows = [json.loads(line) for line in (directory / "peer.jsonl").read_text().splitlines()]
        check_lost_end(leg, rows, peer_rows, report)
    if leg in TIMER or leg in TIMER_CLOSED:
        drawn = [Path(row["png"]) for row in rows if row["event"] == "draw"]
        require(set(directory.glob("draw-*.png")) == set(drawn), "untracked readbacks")
        for path in drawn:
            check_png(path.read_bytes(), path)
        peer_rows = [json.loads(line) for line in (directory / "peer.jsonl").read_text().splitlines()]
        (check_timer_closed if leg in TIMER_CLOSED else check_timer)(leg, rows, peer_rows, report)
        print(f"{leg}: {len(drawn)} pictures drawn, {report['status']}")
        return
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

    if leg == HOST_REFUSAL:
        stream, = report["streams"]
        detail = "protocol: the host closed with 1002"
        fields = ("event", "reason", "detail", "generation", "session_id", "stream_id")
        require([tuple(row[field] for field in fields) for row in rows[1:]]
                == [("invalidated", "host-error", detail, 1, None, "")]
                and report["session_id"] is None
                and report["failure"] == dict(seq=None, reason="host-error", detail=detail)
                and (stream["closed_by"], stream["close_code"]) == ("host", 1002)
                and report["live"]["loss_reconnects"] == [],
                f"refused hello was reported wrongly: {rows[1:]}, {report['failure']}, {stream}")
        require([row["event"] for row in peer_rows][:2] == ["hello", "sent_close"] and len(peer_rows) == 3
                and peer_rows[2]["event"] in ("close", "eof"), "receiver went on after its hello was refused")
        require(not list(directory.glob("draw-*.png")), "refused hello drew a picture")
        print(f"{leg}: ended without a session, a picture or another attempt")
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
        "lost-end-empty": [(1, 1)],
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
        **dict.fromkeys(LOST_END, {(1, 2): ["accepted", "received", "applied", "draw_paused"]}),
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
    terminal = journal_reason(failure) or "end"
    if leg in (*END_CONTROLS, END_FETCH, "lost-end-empty"):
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
    from tempfile import TemporaryDirectory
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

    for buffered, message in (
        (39232, "the receiver counted the submitted ACK as sent while 39232 bytes were still queued"),
        (0, "inconclusive: partial submit drained before the pause"),
    ):
        with TemporaryDirectory() as temporary:
            directory = Path(temporary)
            probe = dict(event="submit_probe", buffered=buffered, filler_wire_bytes=1000)
            with patch(f"{__name__}.wait_for_observation", return_value=probe):
                rejected(lambda: play_backpressure(Mock(), "submit-partial-timeout", None,
                                                   [None, b"picture"], [], directory, None), message)
            retry = directory / "retry-fill-wire-bytes.txt"
            if buffered:
                require(not retry.exists(), "early submitted ACK must not request a filler retry")
            else:
                require(retry.read_text() == f"{1000 + PARTIAL_STEP_FRAMES * (len(FILLER) + 8)}\n",
                        "drained submit must request the larger filler")
            (directory / "observations.jsonl").write_text(
                json.dumps(dict(event="policies", ordinal=1, parameters_only=True,
                                reject_resource_redirects=True)) + "\n"
                + json.dumps(dict(probe, ordinal=2)) + "\n")
            rejected(lambda: check("submit-partial-timeout", directory), message)
    print("PASS: submit probes distinguish premature ACK accounting from a drained filler retry")

    item_refusal = event("invalidated", key, reason="item-meta-unexpected")
    check_required_sessions("item-meta", ordered([prefix[0], item_refusal]))
    rejected(lambda: check_required_sessions("item-meta", ordered([item_refusal])),
             "item-meta: expected session rows for generations [1], got []")

    replacement = dict(key, generation=2, stream_id=replay_records("timer-lost-idle", 2)[2])
    replacement_end = event("invalidated", replacement, reason="disconnect")
    check_required_sessions("timer-lost-idle", ordered([prefix[0], event("session", replacement), replacement_end]))
    rejected(lambda: check_required_sessions("timer-lost-idle", ordered([prefix[0], replacement_end])),
             "timer-lost-idle: expected session rows for generations [1, 2], got [1]")
    check_required_sessions("timer-lost-idle", ordered([prefix[0], dict(replacement_end, stream_id="")]))
    print("PASS: item-meta and idle replacement require the session rows proved by their terminal invalidations")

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
    rejected(lambda: check_backpressure("submit-end-timeout", timeout, [*timeout_peer, peer_second[2]], timeout[-1],
                                        timeout_report), "wrong peer-observed queued-submit ACK prefix")
    print("PASS: a send timeout after the end record rejects a submitted ACK that reached the peer")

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
        deadline_us = queued_us + SUBMIT_TIMEOUT_US
        waited = dict(queued, buffered=MIN_BUFFERED[leg])
        if leg == "submit-quit":
            settled = event("submit_aborted", second, buffered=100, observer_us=deadline_us)
            ended = [waited, settled]
            reason = "rigid3d-send"
        else:
            settled = dict(unresolved, observer_us=deadline_us)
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
        arrived = [*quit_peer, peer_second[2]]
        rejected(lambda: check_backpressure(leg, history, arrived, history[-1], quit_report),
                 "wrong peer-observed queued-submit ACK prefix")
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
            (deadline_us - 1, "before its send deadline"),
            (deadline_us + QUIT_UNSENT_LATE_US + 1, "too late after its send deadline"),
        ):
            moved = [dict(row, observer_us=observer_us) if row["event"] == settled["event"] else row for row in history]
            rejected(lambda: judge(moved, quit_report), message)
        late = [dict(row, applied_us=deadline_us - QUIT_AFTER_US) if row["seq"] == 1 else row
                for row in quit_report["transactions"]]
        rejected(lambda: judge(history, dict(quit_report, transactions=late)), "was not over before the send deadline")
    print("PASS: quit checker requires a failure at the send deadline, after the quit timer")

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


    timer_self_test(rejected)
    closed_self_test(rejected)
    lost_end_self_test(rejected)
    deadline_self_test(rejected)
    order_self_test(rejected, png)
    row_self_test(rejected)


def timer_history(leg):
    """A synthetic good run of one quit-timer leg: rows, peer rows and report."""
    applied_us = 1_000_000
    quit_us = applied_us + QUIT_AFTER_US
    rows, peer_rows = [], []

    def add(seq, kind, at, **extra):
        if kind in STAGES:
            rows.append(dict(extra, event="ack_sent", seq=seq, stage=kind, observer_us=at))
            peer_rows.append(dict(event="ack", message=dict(seq=seq, stage=kind)))
        else:
            rows.append(dict(extra, event=kind, seq=seq, observer_us=at))

    def picture(seq, accepted_us, waits=None, held_us=0, last="ready", paused=False):
        """One picture's rows; from the row `waits` on they happen at `held_us`."""
        at = accepted_us
        for kind in ("accepted", "received", "applied", *(("draw_paused",) if paused else ()), "draw",
                     "submitted", "ready"):
            at = held_us if kind == waits else at + 1000
            add(seq, kind, at, **(dict(sent_us=at) if kind == "submitted" else {}))
            if kind == last:
                break
        return at

    picture(1, applied_us - 2000)
    report = dict(status="ok", transactions=[dict(seq=1, applied_us=applied_us)])
    if leg in TIMER_FAILURES:
        reason, unsettled, limit_us = TIMER_FAILURES[leg]
        if leg == "timer-draw-never":
            picture(2, applied_us + 100_000, last="draw_paused", paused=True)
        else:
            picture(2, applied_us + 100_000, last="received")
            peer_rows.extend(dict(event="fetch_refused") for _ in range(3))
        ended_us, terminal = quit_us + limit_us + 10_000, reason
        report.update(status="replay-failure", failure=dict(seq=2, reason=reason, detail=TIMER_DETAIL + unsettled))
    else:
        terminal = "quit-after"
        if leg == "timer-stream":
            for seq in range(2, 13):
                ended_us = picture(seq, applied_us + seq * 30_000)
            ended_us = quit_us + 10_000
        else:
            if leg == "timer-stream-fetch":
                picture(2, applied_us + 100_000)
            seq = 3 if leg == "timer-stream-fetch" else 2
            waits = {"timer-draw-resume": "draw", "timer-submit-drain": "submitted"}.get(leg, "applied")
            if leg == "timer-backlog-drain":
                add(2, "backlog", quit_us - 500_000, buffered=MIN_BUFFERED[leg])
            if leg == "timer-submit-drain":
                add(2, "submit_waiting", quit_us - 200_000, queued_us=quit_us - 500_000,
                    buffered=MIN_BUFFERED[leg])
            ended_us = picture(seq, quit_us - 600_000, waits, quit_us + 300_000,
                               paused=leg == "timer-draw-resume") + 10_000
            if leg == "timer-fetch-late":
                peer_rows.append(dict(event="fetch_answered"))
    add(rows[-1]["seq"], "invalidated", ended_us, reason=terminal)
    report["live"] = dict(acks_sent={stage: sum(row.get("stage") == stage for row in rows) for stage in STAGES})
    return rows, peer_rows, report


def closed_history(leg):
    """A synthetic good run of one TIMER_CLOSED leg: rows, peer rows and report."""
    applied_us = 1_000_000
    quit_us = applied_us + QUIT_AFTER_US
    status, reason, detail, histories = TIMER_CLOSED[leg]
    rows, peer_rows, losses = [], [], []

    def add(kind, key, at, **extra):
        row = dict(extra, generation=key[0], seq=key[1], observer_us=at)
        if kind in STAGES:
            rows.append(dict(row, event="ack_sent", stage=kind))
            peer_rows.append(dict(event="ack", generation=key[0], message=dict(seq=key[1], stage=kind)))
        else:
            rows.append(dict(row, event=kind))

    # When each picture's rows start, and from which row on they happen later.
    starts = {(1, 1): (applied_us - 2000, None, 0), (1, 2): (applied_us + 100_000, None, 0)}
    if leg == "timer-backlog-stuck":
        starts[1, 2] = (applied_us + 100_000, "applied", quit_us + 300_000)
    if leg == "timer-lost-replaced":
        starts[2, 1] = (quit_us - 600_000, "applied", quit_us + 300_000)
    drawn_us = {}
    for key, history in histories.items():
        at, waits, held_us = starts[key]
        for kind in history:
            at = held_us if kind == waits else at + 1000
            add(kind, key, at)
            drawn_us[key, kind] = at
    lost_us = applied_us + 110_000
    if leg.startswith("timer-lost-"):
        opened_us = {"timer-lost-accept": quit_us + 500_000, "timer-lost-idle": lost_us + 50_000,
                     "timer-lost-replaced": lost_us + 50_000}.get(leg)
        losses.append(dict(lost_us=lost_us, opened_us=opened_us))
    if leg == "timer-lost-accept":
        peer_rows.append(dict(event="sent", generation=2, label="offered"))
    if "backlog" in leg or leg == "timer-stuck-close":
        add("backlog", (1, 1), applied_us + 50_000, buffered=MIN_BUFFERED[leg])
    if leg == "timer-backlog-stuck":
        peer_rows = [row for row in peer_rows if row["message"]["seq"] == 1]
        ended_us = drawn_us[(1, 2), "draw"] + SUBMIT_TIMEOUT_US
    elif leg == "timer-stuck-close":
        add("invalidated", (1, 1), applied_us + 200_000, reason="disconnect")
        ended_us = quit_us + TIMER_STUCK_FETCH_TIMEOUT_US + TIMER_MARGIN_US
    elif leg == "timer-lost-refused":
        rows.insert(0, dict(event="session", generation=1, observer_us=applied_us - 3000))
        add("invalidated", (1, 1), lost_us, reason="disconnect")
        ended_us = lost_us + TIMER_CONNECT_TIMEOUT_US
    elif leg == "timer-lost-accept":
        ended_us = losses[0]["opened_us"]
    elif leg == "timer-lost-replaced":
        ended_us = drawn_us[(2, 1), "ready"]
    else:
        ended_us = quit_us
    rows.append(dict(event="invalidated", reason=journal_reason(reason), observer_us=ended_us + 10_000,
                     **(dict(generation=2) if leg == "timer-lost-refused" else {})))
    report = dict(status=status, transactions=[dict(stream=1, seq=1, applied_us=applied_us)], live=dict(
        acks_sent={stage: sum(row.get("stage") == stage for row in rows) for stage in STAGES}))
    if losses:
        report["live"]["loss_reconnects"] = losses
    if status != "ok":
        refused = TIMER_REFUSED_DETAIL + "ws://127.0.0.1:1/replay (state 3, close code -1)"
        report["failure"] = dict(seq=None, reason=reason, detail=detail or refused)
    return rows, peer_rows, report


def shifted(rows, after_us, by_us):
    """The rows with everything later than `after_us` moved `by_us` later still."""
    return [dict(row, observer_us=row["observer_us"] + by_us,
                 **(dict(sent_us=row["sent_us"] + by_us) if "sent_us" in row else {}))
            if row["observer_us"] > after_us else row for row in rows]


class EndlessReceiver:
    """A stand-in for the peer's side of a receiver that takes every picture and never closes."""

    def __init__(self, sock=None, silent_s=0):
        self.sock = sock
        self.silent_s = silent_s
        self.acks = []

    def note(self, event, **fields):
        pass

    def send(self, *records, label):
        self.acks = [(int(label.removeprefix("seq-")), stage) for stage in STAGES]

    def read(self):
        time.sleep(self.silent_s)
        return self.acks.pop(0)


class EndlessRequests:
    """A listener on which the same GET arrives for ever; `ready` is a descriptor that stays readable."""

    def __init__(self, ready, request):
        self.ready = ready
        self.request = request

    def fileno(self):
        return self.ready

    def settimeout(self, _seconds):
        pass

    def accept(self):
        resource = io.BytesIO(self.request)
        resource.settimeout, resource.recv, resource.sendall = self.settimeout, resource.read, lambda _reply: None
        return resource, None


def deadline_self_test(rejected):
    pictures = replay_records("timer-stream", 1)[1]
    digest = hashlib.sha256(texture_payload(2)).hexdigest()
    request = f"GET {FETCH_PATH}{digest} HTTP/1.1\r\n\r\n".encode("ascii")
    quiet, other = socket.socketpair()
    ready, written = os.pipe()
    os.write(written, b"x")
    try:
        for leg, receiver, listener in (
            ("timer-stream", EndlessReceiver(), None),
            ("timer-fetch-never", EndlessReceiver(quiet), EndlessRequests(ready, request)),
            # One wait that would outlast the deadline by itself.
            ("timer-stream", EndlessReceiver(silent_s=60), None),
        ):
            started = time.monotonic()
            rejected(lambda: play_timer(receiver, leg, pictures, None, listener, seconds=0.2),
                     "the receiver did not end")
            require(time.monotonic() - started < 10, f"{leg}: the peer's deadline was late")
    finally:
        quiet.close()
        other.close()
        os.close(ready)
        os.close(written)
    print("PASS: the quit-timer peer gives up on a receiver that never ends")


def closed_self_test(rejected):
    applied_us = 1_000_000
    quit_us = applied_us + QUIT_AFTER_US
    for leg, (status, reason, detail, histories) in TIMER_CLOSED.items():
        rows, peer_rows, report = closed_history(leg)
        check_timer_closed(leg, rows, peer_rows, report)

        def judge(rows=rows, peer_rows=peer_rows, report=report):
            check_timer_closed(leg, rows, peer_rows, report)

        def moved(at):
            return [*rows[:-1], dict(rows[-1], observer_us=at)]

        def changed(match, **values):
            return [dict(row, **values) if match(row) else row for row in rows]

        def lost(**values):
            losses = [dict(report["live"]["loss_reconnects"][0], **values)]
            return dict(report, live=dict(report["live"], loss_reconnects=losses))

        ended_us = rows[-1]["observer_us"] - 10_000
        rejected(lambda: judge([*rows[:-1], dict(rows[-2], event="draw", generation=9, seq=9), rows[-1]]),
                 "wrong picture histories")
        acks = [row for row in peer_rows if row["event"] == "ack"]
        rejected(lambda: judge(peer_rows=[row for row in peer_rows if row is not acks[-1]]), "ACK histories differ")
        if leg == "timer-backlog-stuck":
            # The queued ACK arrived after all, so nothing was queued.
            arrived = [*peer_rows, dict(event="ack", generation=1, message=dict(seq=2, stage="received"))]
            rejected(lambda: judge(peer_rows=arrived), "ACK histories differ")
        counts = report["live"]["acks_sent"]
        miscounted = dict(report, live=dict(report["live"], acks_sent=dict(counts, received=counts["received"] + 1)))
        rejected(lambda: judge(report=miscounted), "ACK counts differ")
        rejected(lambda: judge([*rows[:-1], dict(rows[-1], event="stopped")]), "did not end with an invalidation")
        if status == "ok":
            failed = dict(report, status="replay-failure", failure=dict(reason="live-disconnected"))
            rejected(lambda: judge(report=failed), "wrong outcome")
        else:
            rejected(lambda: judge(report=dict(report, status="ok", failure=None)), "wrong outcome")
        if detail is not None:
            other = dict(report, failure=dict(report["failure"], detail="other"))
            rejected(lambda: judge(report=other), "wrong failure detail")
        if leg == "timer-lost-refused":
            # The connect clock's text with no word of the quit timer, and no text at all.
            for text in ("no open connection to ws://127.0.0.1:1/replay (state 3, close code -1)", ""):
                plain = dict(report, failure=dict(report["failure"], detail=text))
                rejected(lambda: judge(report=plain), "wrong failure detail")
            rejected(lambda: judge([*rows[:-1], dict(rows[-1], generation=1)]), "wrong invalidations")
            session = dict(event="session", generation=2, observer_us=rows[-2]["observer_us"])
            rejected(lambda: judge([*rows[:-1], session, rows[-1]]), "not one session")
        if status == "ok":
            # Settled and ended together, 24 s later than the good run.
            later = report
            if losses := report["live"].get("loss_reconnects"):
                opened_us = losses[0]["opened_us"]
                later = lost(opened_us=opened_us + 24_000_000 if opened_us > quit_us else opened_us)
            rejected(lambda: judge(shifted(rows, quit_us, 24_000_000), report=later),
                     "ended past the absolute limit")
        rejected(lambda: judge([*rows[:-1], dict(rows[-1], reason="quit-before")]), "wrong terminal invalidation")
        if leg.startswith("timer-lost-"):
            twice = dict(report, live=dict(report["live"], loss_reconnects=report["live"]["loss_reconnects"] * 2))
            rejected(lambda: judge(report=twice), "wrong losses")
        else:
            once = dict(report, live=dict(report["live"], loss_reconnects=[dict(lost_us=0, opened_us=None)]))
            rejected(lambda: judge(report=once), "wrong losses")
        rejected(lambda: judge(moved(ended_us - 20_000)), "ended before")
        rejected(lambda: judge(moved(ended_us + TIMER_LATE_US + 20_000)), "ended too late")
        if leg in ("timer-backlog-stuck", "timer-stuck-close"):
            rejected(lambda: judge(changed(lambda row: row["event"] == "backlog", buffered=0)), "no real backlog")
        if leg == "timer-backlog-stuck":
            early = changed(lambda row: row.get("stage") == "applied" and row["seq"] == 2,
                            observer_us=quit_us - 1)
            rejected(lambda: judge(early), "was not waiting for its fetch")
        elif leg == "timer-stuck-close":
            open_us = changed(lambda row: row.get("reason") == "disconnect", observer_us=quit_us + 1)
            rejected(lambda: judge(open_us), "not closing when the timer")
        elif leg in ("timer-lost-refused", "timer-lost-undrawn"):
            rejected(lambda: judge(report=lost(opened_us=quit_us - 1)), "a replacement connection opened")
        elif leg == "timer-lost-accept":
            unoffered = [row for row in peer_rows if row["event"] != "sent"]
            rejected(lambda: judge(peer_rows=unoffered), "no picture was offered")
            rejected(lambda: judge(report=lost(opened_us=quit_us - 1)), "did not open after the timer")
        elif leg == "timer-lost-idle":
            rejected(lambda: judge(report=lost(opened_us=quit_us + 1)), "was not open when the timer")
        else:
            early = changed(lambda row: row.get("stage") == "applied" and row["generation"] == 2,
                            observer_us=quit_us - 1)
            rejected(lambda: judge(early), "was not in flight")
    print("PASS: lost-connection and stuck-queue checker accepts each leg and rejects a wrong history or time")


def lost_end_self_test(rejected):
    for leg in LOST_END:
        empty = leg == "lost-end-empty"
        rows = [dict(event="ack_sent" if kind in STAGES else kind, generation=2, seq=1,
                     **(dict(stage=kind) if kind in STAGES else {})) for kind in ([] if empty else SETTLED)]
        rows.append(dict(event="invalidated", generation=2, reason="end"))
        peer_rows = [dict(event="sent", generation=2, label="end")]
        report = dict(status="ok", failure=None, live=dict(loss_reconnects=[dict()]))
        if empty:
            report.update(status="replay-failure",
                          failure=dict(reason="live-disconnected", detail=LOST_END_DETAIL))
        check_lost_end(leg, rows, peer_rows, report)

        def judge(rows=rows, peer_rows=peer_rows, report=report):
            check_lost_end(leg, rows, peer_rows, report)

        if empty:
            # What ending the stream without regard to the loss leaves.
            rejected(lambda: judge(report=dict(report, status="ok", failure=None)), "did not fail the stream")
            other = dict(report, failure=dict(report["failure"], detail="other"))
            rejected(lambda: judge(report=other), "did not fail the stream")
            drawn = [dict(event="draw", generation=2, seq=1), *rows]
            rejected(lambda: judge(drawn), "wrong replacement picture")
        else:
            failed = dict(report, status="replay-failure", failure=dict(reason="live-disconnected"))
            rejected(lambda: judge(report=failed), "replaced picture failed the stream")
            rejected(lambda: judge([row for row in rows if row["event"] != "draw"]), "wrong replacement picture")
        rejected(lambda: judge(report=dict(report, live=dict(loss_reconnects=[]))), "one lost connection")
        rejected(lambda: judge(rows[:-1]), "not revoked")
        rejected(lambda: judge(peer_rows=[]), "no end record")
    print("PASS: lost-picture checker wants a drawn replacement for \"ok\" and a failure for an empty one")


def timer_self_test(rejected):
    applied_us = 1_000_000
    quit_us = applied_us + QUIT_AFTER_US

    def moved(rows, at):
        return [*rows[:-1], dict(rows[-1], observer_us=at)]

    for leg in TIMER:
        rows, peer_rows, report = timer_history(leg)
        check_timer(leg, rows, peer_rows, report)

        def judge(rows=rows, peer_rows=peer_rows, report=report):
            check_timer(leg, rows, peer_rows, report)

        lost = [row for row in peer_rows if row.get("event") != "ack"] + [
            row for row in peer_rows if row.get("event") == "ack"][:-1]
        rejected(lambda: judge(peer_rows=lost), "ACK histories differ")
        acks = report["live"]["acks_sent"]
        miscounted = dict(report, live=dict(acks_sent=dict(acks, received=acks["received"] + 1)))
        rejected(lambda: judge(report=miscounted), "ACK counts differ")
        rejected(lambda: judge([*rows[:-1], dict(rows[-1], event="stopped")]), "did not end with an invalidation")
        passed = dict(report, status="ok", failure=None)
        # The whole run after the timer 24 s later: each step follows the last as before.
        rejected(lambda: judge(shifted(rows, quit_us, 24_000_000)), "ended past the absolute limit")
        if leg in TIMER_FAILURES:
            limit_us = TIMER_FAILURES[leg][2]
            ended = [*rows[:-1], dict(rows[-1], reason="quit-after")]
            rejected(lambda: judge(ended, report=passed), "quit did not fail")
            rejected(lambda: judge(report=passed), "quit did not fail")
            rejected(lambda: judge(ended), "wrong terminal invalidation")
            drawn = [*rows[:-1], dict(event="draw", seq=2, observer_us=quit_us), rows[-1]]
            rejected(lambda: judge(drawn), "wrong picture histories")
            rejected(lambda: judge(report=dict(report, failure=dict(report["failure"], detail="other"))),
                     "quit did not fail")
            rejected(lambda: judge(moved(rows, quit_us + limit_us - 1)), "failed before the limit")
            rejected(lambda: judge(moved(rows, quit_us + limit_us + TIMER_LATE_US + 1)), "failed too late")
            if leg == "timer-fetch-never":
                once = [row for row in peer_rows if row.get("event") == "ack"] + [dict(event="fetch_refused")]
                rejected(lambda: judge(peer_rows=once), "fetch was not retried")
            continue
        failed = dict(report, status="replay-failure")
        rejected(lambda: judge(report=failed), "did not end ok")
        rejected(lambda: judge(moved(rows, quit_us - 1)), "ended before the timer")
        rejected(lambda: judge(moved(rows, rows[-1]["observer_us"] + TIMER_LATE_US + 1)), "ended too late")
        # What a receiver ending at the timer would leave: the last picture unsettled, yet "ok".
        cut = [row for row in rows[:-1]
               if not (row["seq"] == rows[-1]["seq"] and (row.get("stage") == "submitted" or row["event"] == "ready"))]
        cut.append(dict(rows[-1], observer_us=quit_us + 1))
        cut_peer = [row for row in peer_rows if row.get("event") != "ack"] + [
            row for row in peer_rows if row.get("event") == "ack"
            and row["message"] != dict(seq=rows[-1]["seq"], stage="submitted")]
        counts = dict(report["live"]["acks_sent"], submitted=report["live"]["acks_sent"]["submitted"] - 1)
        rejected(lambda: judge(cut, cut_peer, dict(report, live=dict(acks_sent=counts))), "was not settled")
        last = rows[-1]["seq"]
        further = [dict(row, observer_us=quit_us + 200_000) if row["seq"] == last and row["event"] == "accepted"
                   else row for row in rows]
        rejected(lambda: judge(further), "accepted a picture after the timer")
        if leg == "timer-stream":
            # Pictures 2 and 3 in the other order, at both ends.
            order = {2: 3, 3: 2}
            swapped = sorted(rows[:-1], key=lambda row: order.get(row["seq"], row["seq"])) + [rows[-1]]
            swapped_peer = sorted(peer_rows, key=lambda row: order.get(row["message"]["seq"], row["message"]["seq"]))
            rejected(lambda: judge(swapped, swapped_peer), "wrong accepted pictures")
            short = [row for row in rows if row["seq"] < 9 or row is rows[-1]]
            short_peer = [row for row in peer_rows if row["message"]["seq"] < 9]
            counts = dict.fromkeys(STAGES, 8)
            short[-1] = dict(short[-1], seq=8)
            rejected(lambda: judge(short, short_peer, dict(report, live=dict(acks_sent=counts))),
                     "no steady stream")

            def timed(times):
                return [dict(row, observer_us=times[key])
                        if (key := (row["seq"], row.get("stage", row["event"]))) in times else row for row in rows]

            # The poll of the frame in which the timer became due may still accept the last picture.
            judge(timed({(12, "accepted"): quit_us + 3000, (12, "ready"): quit_us + 8000}))
            further = timed({(11, "accepted"): quit_us - 3000, (11, "ready"): quit_us + 2000,
                             (12, "accepted"): quit_us + 21_000, (12, "ready"): quit_us + 26_000,
                             (12, "invalidated"): quit_us + 50_000})
            rejected(lambda: judge(further), "after one had settled past the timer")
            continue
        early = [dict(row, observer_us=quit_us - 100, **(dict(sent_us=quit_us - 100) if "sent_us" in row else {}))
                 if row["seq"] == last and row["observer_us"] > quit_us and row is not rows[-1] else row
                 for row in rows]
        rejected(lambda: judge(early), "was not waiting")
        if leg == "timer-fetch-late":
            # The same late fetch with no stream of pictures before it.
            rejected(lambda: check_timer("timer-stream-fetch", rows, peer_rows, report), "no steady stream")
            unanswered = [row for row in peer_rows if row.get("event") != "fetch_answered"]
            rejected(lambda: judge(peer_rows=unanswered), "was not answered")
        if leg == "timer-draw-resume":
            rejected(lambda: judge([row for row in rows if row["event"] != "draw_paused"]), "was not suspended")
        if leg == "timer-backlog-drain":
            drained = [dict(row, buffered=0) if row["event"] == "backlog" else row for row in rows]
            rejected(lambda: judge(drained), "was not queued")
        if leg == "timer-submit-drain":
            for change, message in (
                (dict(queued_us=quit_us + 1), "was not queued"),
                (dict(buffered=1), "was not queued"),
                (dict(queued_us=quit_us + 300_000 - SUBMIT_TIMEOUT_US), "did not drain"),
            ):
                altered = [dict(row, **change) if row["event"] == "submit_waiting" else row for row in rows]
                rejected(lambda: judge(altered), message)
    print("PASS: quit-timer checker accepts each leg and rejects an early \"ok\", a late end and a lost ACK")


def row_self_test(rejected):
    """The rows a journal may hold around one picture, and what may be revoked with none held."""
    def row(event, seq=None, generation=1, **extra):
        return dict(event=event, generation=generation, **({} if seq is None else dict(seq=seq)), **extra)

    def lost(reason, seq=None, generation=1, **extra):
        return row("invalidated", seq, generation, reason=reason, **extra)

    def failed(reason):
        return lost(reason, failed_seq=2, detail="")

    def asked(seq):
        return row("resync_sent", failed_seq=seq, reason="coding")

    session, taken = row("session"), row("accepted", 1)
    sent, ready = row("ack_sent", 1, stage="submitted"), row("ready", 1)
    predicted, ended = lost("prediction", failed_seq=2), [row("end_read"), lost("end")]
    backlog = row("backlog", 1)
    received = row("policies", generation=None, replay_control="received-backlog")
    for right in (
        [session, taken, sent, ready, lost("replacement", 1), row("accepted", 2),
         row("ack_sent", 2, stage="submitted"), row("ready", 2)],
        [session, taken, lost("disconnect", 1), row("session", generation=2)],
        [session, *ended, row("session", generation=2), row("end_read", generation=2), lost("end", generation=2)],
        # A failure after the end read is written as `end`, and names the held picture.
        [session, taken, row("end_read", 1), lost("end", 1, failed_seq=1, detail="")],
        # A later connection may fail, or meet the quit timer, before its session.
        [session, lost("quit-after", generation=2)],
        [session, taken, lost("disconnect", 1),
         lost("disconnect", generation=2, failed_seq=None, detail="")],
        [session, taken, sent, ready, lost("prediction", 1, failed_seq=2), asked(2)],
        [session, failed("rigid3d-world")],
        [session, lost("quit-after")],
        [session, predicted, asked(2), lost("prediction", failed_seq=3), asked(3)],
        [session, predicted, failed("rigid3d-send")],
        [received, session, taken, backlog, sent, ready],
        [session, taken, sent, ready, backlog],
    ):
        check_row_pictures(right)

    for message, wrong in (
        ("ready row of", [session, taken, ready, sent]),
        ("ready row of", [session, taken, row("ack_sent", 1, stage="applied"), ready]),
        ("ready row of", [session, taken, sent, ready, ready]),
        ("backlog row of", [session, taken, sent, backlog, ready]),
        ("backlog row of", [received, session, taken, row("ack_sent", 1, stage="received"), backlog]),
        ("backlog row of", [received, session, taken, backlog, backlog]),
        ("backlog row of", [received, session, taken, sent, ready, backlog]),
        ("backlog row of", [session, taken, backlog]),
        # One session a connection, before every row but a revocation of nothing.
        ("a second or late session", [session, session]),
        ("a second or late session", [row("session", generation=2), session]),
        ("without its session", [taken]),
        ("without its session", [row("end_read"), session, lost("end")]),
        ("without its session", [session, row("accepted", 1, generation=2)]),
        ("without its session", [session, row("session", generation=2), row("end_read"), lost("end")]),
        # A resync follows its own prediction revocation.
        ("resync_sent row", [session, asked(2)]),
        ("resync_sent row", [session, predicted, asked(2), asked(2)]),
        ("resync_sent row", [session, taken, lost("replacement", 1), asked(2)]),
        ("resync_sent row", [session, taken, lost("prediction", 1, failed_seq=2), row("accepted", 2), asked(2)]),
        # With nothing held, the end read has revoked before any failure can.
        ("no right run", [session, row("end_read"), failed("end")]),
        ("a session row", [session, taken, row("session", generation=2)]),
        # No end record, a second end revocation, one after a named one, and another reason after it.
        ("no right run", [session, lost("end")]),
        ("no right run", [session, *ended, lost("end")]),
        ("no right run", [session, taken, row("end_read", 1), lost("end", 1), lost("end")]),
        ("no right run", [session, row("end_read"), failed("disconnect")]),
        # A failure and the quit timer write last.
        ("no right run", [session, failed("rigid3d-world"), row("session", generation=2)]),
        ("no right run", [session, lost("quit-after"), taken]),
        # A lost connection revokes only a held picture, unless it fails the session.
        ("no right run", [session, lost("disconnect")]),
        ("no right run", [session, predicted]),
        ("no right run", [session, predicted, predicted, asked(2)]),
        ("no right run", [session, predicted, asked(3)]),
    ):
        rejected(lambda: check_row_pictures(wrong), message)
    print("PASS: replay checker limits ready, session, resync, backlog and revocations of nothing"
          " to what the receiver writes")


def order_self_test(rejected, png):
    """What the peer can have read after a CLOSE or a disconnect, and which picture a journal row may name."""
    import tempfile

    def ack(seq, stage):
        return dict(event="ack", generation=1, message=dict(seq=seq, stage=stage))

    def queued_submit(leg):
        rows = [dict(event="draw", seq=2),
                dict(event="submit_waiting", generation=1, seq=2, buffered=100, filler_frames=3,
                     filler_wire_bytes=30, queued_us=500),
                *([dict(event="submit_race_poll", seq=2, open=False, buffered_before=100)]
                  if leg in PEER_CLOSE else []),
                dict(event="submit_unresolved", seq=2, socket_state=2, buffered=100),
                dict(event="invalidated", seq=2)]
        rows = [dict(row, ordinal=i) for i, row in enumerate(rows, 1)]
        peer_rows = [*[ack(1, stage) for stage in STAGES], *[ack(2, stage) for stage in STAGES[:2]],
                     dict(event="submit_backpressure", observer_ordinal=2, filler_frames=3)]
        if leg.endswith("disconnect"):
            peer_rows.append(dict(event="disconnect"))
        else:
            peer_rows.append(dict(event="sent_close", code=PEER_CLOSE_CODES.get(leg, 1000)))
        if leg in PEER_CLOSE:
            prefix = b"\x81" if leg in PARTIAL else b""
            peer_rows += [dict(event="submit_prefix", bytes_read=30 + len(prefix), filler_wire_bytes=30,
                               ack_prefix_hex=prefix.hex(), ack_frame_bytes=106 if prefix else None,
                               complete_filler_frames=3, tx_queue=0, rx_queue=0),
                          dict(event="resume_submit_poll"), dict(event="after_resume", bytes_read=0, raw_hex=""),
                          dict(event="eof", trailing_hex="")]
        report = dict(streams=[dict(closed_by="host", close_code=BACKPRESSURE_CLOSE_CODES.get(leg, -1))],
                      live=dict(loss_reconnects=[]))

        def judge(peer_rows):
            with contextlib.redirect_stdout(io.StringIO()):
                check_backpressure(leg, rows, peer_rows, rows[-1], report)

        return judge, peer_rows

    for leg in ("submit-disconnect", "submit-end-disconnect"):
        judge, peer_rows = queued_submit(leg)
        judge(peer_rows)
        for at in reversed(range(len(peer_rows) + 1)):
            rejected(lambda: judge([*peer_rows[:at], ack(2, "submitted"), *peer_rows[at:]]),
                     "wrong peer-observed queued-submit ACK prefix")
    print("PASS: backpressure checker rejects a submitted ACK anywhere in a peer log that disconnects")

    for leg in (*PEER_CLOSE, "submit-end-peer-close"):
        judge, peer_rows = queued_submit(leg)
        judge(peer_rows)
        closed, = (i for i, row in enumerate(peer_rows) if row["event"] == "sent_close")
        judge([*peer_rows, ack(2, "submitted")])
        rejected(lambda: judge([*peer_rows[:closed], ack(2, "submitted"), *peer_rows[closed:]]),
                 "submitted before it sent CLOSE")
    print("PASS: backpressure checker accepts a submitted ACK only after the peer's CLOSE")

    leg = "apply-failure"
    key = dict(generation=1, stream_id=replay_records(leg, 1)[2], session_id="session")
    first, second = dict(key, seq=1), dict(key, seq=2)

    def event(kind, picture, **extra):
        return dict(picture, event=kind, **extra)

    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        (directory / "draw-1-1.png").write_bytes(png)
        shown = [event("session", key), event("accepted", first), event("ack_sent", first, stage="received"),
                 event("ack_sent", first, stage="applied"),
                 event("draw", first, png=str(directory / "draw-1-1.png")),
                 event("ack_sent", first, stage="submitted")]
        ready, replaced = event("ready", first), event("invalidated", first, reason="replacement")
        accepted, received = event("accepted", second), event("ack_sent", second, stage="received")
        failed = event("invalidated", second, reason=journal_reason(FAILURES[leg]))
        sent = [row for row in (*shown, received) if row["event"] == "ack_sent"]
        (directory / "peer.jsonl").write_text("".join(
            json.dumps(dict(event="ack", generation=1,
                            message={name: row[name] for name in ("stream_id", "seq", "stage")})) + "\n"
            for row in sent))
        (directory / "applied.json").write_text(json.dumps(dict(
            status="replay-failure", failure=dict(reason=FAILURES[leg]), streams=[dict(end_seen=False)],
            live=dict(acks_sent=dict(received=2, applied=1, submitted=1)))))

        def judge(*tail, last=failed):
            history = [dict(event="policies", parameters_only=True, reject_resource_redirects=True),
                       *shown, *tail, last]
            (directory / "observations.jsonl").write_text(
                "".join(json.dumps(dict(row, ordinal=i)) + "\n" for i, row in enumerate(history, 1)))
            with contextlib.redirect_stdout(io.StringIO()):
                check(leg, directory)

        judge(ready, replaced, accepted, received)
        for tail in (
            # Still ready when the next picture is accepted.
            (ready, accepted, replaced, received),
            # Ready only after the next picture is accepted.
            (accepted, received, ready, replaced),
        ):
            rejected(lambda: judge(*tail), "was revoked")

        nameless = event("invalidated", key, reason=failed["reason"])
        for message, tail, last in (
            # Revoked, then ready, and revoked again once the next one is accepted.
            ("ready row of", (replaced, ready, accepted, replaced, received), failed),
            # A second revocation, after the next picture is accepted and before it.
            ("revocation of", (ready, replaced, accepted, replaced, received), failed),
            ("revocation of", (ready, replaced, replaced, accepted, received), failed),
            # A held picture is revoked by name, not by the session key.
            ("revocation of", (ready, replaced, accepted, received), nameless),
        ):
            rejected(lambda: judge(*tail, last=last), message)
    print("PASS: replay checker requires every revocation and ready row to name the held picture")

    # A picture that never becomes ready, revoked ahead of one of its stages. A failed send stops
    # one after its draw.
    leg = "send-failure"
    key = dict(generation=1, stream_id=replay_records(leg, 1)[2], session_id="session")
    first, second = dict(key, seq=1), dict(key, seq=2)
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        for seq in (1, 2):
            (directory / f"draw-1-{seq}.png").write_bytes(png)

        def stages(picture):
            return [event("accepted", picture), event("ack_sent", picture, stage="received"),
                    event("ack_sent", picture, stage="applied"),
                    event("draw", picture, png=str(directory / f"draw-1-{picture['seq']}.png"))]

        shown = [event("session", key), *stages(first), event("ack_sent", first, stage="submitted"),
                 event("ready", first), event("invalidated", first, reason="replacement")]
        unready = stages(second)
        failed = event("invalidated", second, reason=journal_reason(FAILURES[leg]))
        sent = [row for row in (*shown, *unready) if row["event"] == "ack_sent"]
        (directory / "peer.jsonl").write_text("".join(
            json.dumps(dict(event="ack", generation=1,
                            message={name: row[name] for name in ("stream_id", "seq", "stage")})) + "\n"
            for row in sent))
        (directory / "applied.json").write_text(json.dumps(dict(
            status="replay-failure", failure=dict(reason=FAILURES[leg]), streams=[dict(end_seen=False)],
            live=dict(acks_sent=dict(received=2, applied=2, submitted=1)))))

        def judge_unready(at):
            history = [dict(event="policies", parameters_only=True, reject_resource_redirects=True),
                       *shown, *unready[:at], failed, *unready[at:]]
            (directory / "observations.jsonl").write_text(
                "".join(json.dumps(dict(row, ordinal=i)) + "\n" for i, row in enumerate(history, 1)))
            with contextlib.redirect_stdout(io.StringIO()):
                check(leg, directory)

        judge_unready(len(unready))
        for at, kind in ((1, "ack_sent"), (2, "ack_sent"), (3, "draw")):
            rejected(lambda: judge_unready(at), f"{kind} row of")

    # Only a lost connection leaves a picture at a paused draw.
    leg = "lost-end-empty"
    key = dict(generation=1, stream_id=replay_records(leg, 1)[2], session_id="session")
    again = dict(key, generation=2, stream_id=replay_records(leg, 2)[2])
    first, second = dict(key, seq=1), dict(key, seq=2)
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        (directory / "draw-1-1.png").write_bytes(png)
        shown = [event("session", key), *stages(first), event("ack_sent", first, stage="submitted"),
                 event("ready", first), event("invalidated", first, reason="replacement")]
        unready = [*stages(second)[:3], event("draw_paused", second)]
        lost = event("invalidated", second, reason="disconnect")
        ended = [event("session", again), event("end_read", again, process_frame=9),
                 event("invalidated", again, reason="end", process_frame=9)]
        sent = [row for row in (*shown, *unready) if row["event"] == "ack_sent"]
        (directory / "peer.jsonl").write_text("".join(
            json.dumps(row) + "\n" for row in (
                *(dict(event="ack", generation=1,
                       message={name: row[name] for name in ("stream_id", "seq", "stage")})
                  for row in sent),
                dict(event="sent", label="end", generation=2))))
        (directory / "applied.json").write_text(json.dumps(dict(
            status="replay-failure", failure=dict(reason="live-disconnected", detail=LOST_END_DETAIL),
            streams=[dict(end_seen=False), dict(end_seen=True)],
            live=dict(loss_reconnects=[{}], acks_sent=dict(received=2, applied=2, submitted=1)))))

        def judge_paused(at):
            history = [dict(event="policies", parameters_only=True, reject_resource_redirects=True),
                       *shown, *unready[:at], lost, *unready[at:], *ended]
            (directory / "observations.jsonl").write_text(
                "".join(json.dumps(dict(row, ordinal=i)) + "\n" for i, row in enumerate(history, 1)))
            with contextlib.redirect_stdout(io.StringIO()):
                check(leg, directory)

        judge_paused(len(unready))
        rejected(lambda: judge_paused(3), "draw_paused row of")
    print("PASS: replay checker rejects a stage of a picture already revoked")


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

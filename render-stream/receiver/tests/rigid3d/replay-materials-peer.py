#!/usr/bin/env python3
"""Replay the rigid3d 2 vectors: the WebSocket and the resource GETs on one loopback port.

serve LEG DIR   serve one receiver; DIR/token holds the bearer token it must present
check LEG DIR   judge DIR: the receiver's rows, the peer's journals and the drawn pictures
self-test       run the checks on synthetic rows and pictures, without an engine
"""
import argparse
import collections
import ctypes
import errno
import importlib.util
import json
import math
import os
import queue
import select
import socket
import struct
import sys
import tempfile
import threading
import time
import zlib
from copy import deepcopy
from functools import partial
from pathlib import Path


def load_version_1():
    """Version 1's peer, for its framing, upgrade, PNG and observer row helpers."""
    path = Path(__file__).with_name("replay-rigid3d-peer.py")
    spec = importlib.util.spec_from_file_location("replay_rigid3d_peer", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


v1 = load_version_1()
require = v1.require
STAGES = v1.STAGES
paeth = v1.paeth
png_pixels = v1.png_pixels

VECTORS = v1.VECTORS / "v2"
PREFIX = "/resources/sha256/"
SIZE = (640, 360)
FOCAL = 180
HUD_RECT = (308, 148, 332, 160)
# The hold and mixed legs stop at state 1, the picture that first names the texture.
GOOD_LEGS = ("replay", "retire", "late", "yaw")
HELD_LEGS = ("hold", "mixed")
# The replay stream with no end record: RS_RECEIVER_QUIT_AFTER_S ends the receiver.
QUIT = v1.QUIT
# A receiver started with one version against a session that grants the other.
# `window`: a version 2 grant with another credit window.
GRANT_LEGS = ("grant-quads-for-materials", "grant-materials-for-quads", "window")
MIN_WAITING_FRAMES = 30
# What the observer adds to every row. A fetched row has these, its picture's fields and its own.
ROW_FIELDS = ("event", "ordinal", "run", "process_frame", "observer_us")
# The replay stream with both cache budgets (memory and disk) at this many bytes. State 1 needs P
# and T, 224 + 16496 bytes: more than 16384, and at 1 byte no payload fits at all. Every picture
# must still be shown, with exactly one GET per hash: what a picture names is never evicted.
CACHE_LEGS = {"small-cache": 16384, "one-byte-cache": 1}

# Each failure happens at picture 2, after a complete state 0: the vector stream, the payload of
# picture 2 that fails or is held, the status its GET gets (None: no byte is sent), and the
# receiver's code and a part of its detail.
Failure = collections.namedtuple("Failure", "stream payload status code detail")
FAILURES = {
    "missing": Failure("replay", "texture.grt1", 404, "resource-unavailable", "answered HTTP 404"),
    "wrong-bytes": Failure("replay", "texture.grt1", 200, "resource-hash-mismatch",
                           "({bytes} bytes) does not hash to its name"),
    "wrong-length": Failure("replay", "texture.grt1", 200, "resource-hash-mismatch",
                            "({longer} bytes) does not hash to its name"),
    "bad-index": Failure("bad-index", "bad-index.grg1", 200, "resource-invalid", ": payload-index: "),
    "texture-size": Failure("size", "small.grt1", 200, "resource-invalid", ": payload-shape: "),
    "timeout": Failure("replay", "texture.grt1", None, "resource-unavailable",
                       "no complete response within {timeout} ms"),
    "disconnect": Failure("replay", "texture.grt1", 200, "live-disconnected", "without an end record"),
    "second-picture": Failure("replay", "texture.grt1", 200, "rigid3d-credit-overrun",
                              "arrived before submitted credit returned"),
}
# The quit timer's legs (RS_RECEIVER_QUIT_AFTER_S, v1.QUIT_AFTER_US) show state 0, then a picture
# that is not settled when the timer is over.
TIMER_OK_LEGS = ("timer-fetch-mesh", "timer-fetch-texture", "timer-draw-resume")
# Their RS_RECEIVER_FETCH_TIMEOUT_MS, which the runner sets: a fetch deadline past the timer and
# before the timer's own limit, which is the timer plus this.
TIMER_FETCH_MS = 8000
# The receiver's code and detail; of the fetch deadline's detail this is a part.
TIMER_FAILURES = {
    "timer-fetch-never": ("resource-unavailable", f"no complete response within {TIMER_FETCH_MS} ms"),
    "timer-draw-never": ("rigid3d-draw", v1.TIMER_DETAIL + "a picture not drawn"),
    "timer-lost": ("live-disconnected", v1.TIMER_DETAIL.removesuffix("left ")
                   + "a lost connection had left a picture still being fetched or retried"),
}
TIMER_LEGS = (*TIMER_OK_LEGS, *TIMER_FAILURES)
# What the receiver logs when it could not record the frame drawn after a picture ended.
END_FRAME_LOST = "could not record the frame drawn after the picture ended"
# The connection is lost and the replacement is never answered: its connect times out after the
# quit timer is over (the runner sets v1.TIMER_CONNECT_TIMEOUT_US).
LOST_TIMEOUT = "timer-lost-timeout"
# The end record and the close while the second picture's payload is fetched.
END_FETCH = "end-fetch"
END_FETCH_DETAIL = ('the connection closed (code 1000 "") after the end record, '
                    "leaving a picture still being fetched or retried")
# RS_RECEIVER_RIGID3D_REPLAY of the legs that have one.
CONTROLS = {"mixed": "mixed-wait", "timer-draw-resume": "draw-resume", "timer-draw-never": "end-before-draw"}
LEGS = (*GOOD_LEGS, *CACHE_LEGS, *HELD_LEGS, *GRANT_LEGS, QUIT, *FAILURES, *TIMER_LEGS, LOST_TIMEOUT, END_FETCH)
MIN_FAILURE_FRAMES = 5
# The timeout leg's RS_RECEIVER_FETCH_TIMEOUT_MS: the runner sets the same value.
TIMEOUT_LEG_MS = 1500
# The HUD color of state 1: what the receiver's mixed-wait control draws over the old picture.
MIXED_HUD = (1, 1, 0, 1)
MIXED_CONTROL = "mixed-wait"


# The Scene of the materials plan: one plate of two panels, and a 64x64 texture of 16 blocks.
# (x from, x to, z) of each panel, both y -1.5 to 1.5, UV over the whole plate.
PANELS = ((-1.5, 0.0, 0.0), (0.0, 1.5, 0.5))
# The panels of the second mesh: the plate with its right panel behind the left one.
MESH_PANELS = ((-1.5, 0.0, 0.0), (0.0, 1.5, -0.5))
HOLE = None
BLOCKS = (  # rows from the top
    ((255, 128, 0), (0, 255, 0), (128, 0, 255), (255, 255, 0)),
    ((0, 128, 255), (255, 0, 128), HOLE, (255, 255, 255)),
    ((128, 255, 0), (255, 0, 255), (0, 255, 128), (192, 192, 192)),
    (HOLE, (0, 0, 255), (255, 64, 64), (64, 64, 255)),
)


def scene_states(name):
    return json.loads((VECTORS / "expected.json").read_text())[name]


def second_mesh():
    """The plate with its right panel moved in depth: the same length and descriptor, another hash.
    Every vector uses one mesh, which is held once the first picture is applied."""
    data = bytearray((VECTORS / "plate.grg1").read_bytes())
    for vertex in range(8):
        at = 16 + 12 * vertex + 8  # The vertex's z, after the 16 byte header.
        if data[at:at + 4] == struct.pack("<f", PANELS[1][2]):
            data[at:at + 4] = struct.pack("<f", MESH_PANELS[1][2])
    return bytes(data)


def mesh_picture(pictures):
    """The second picture of timer-fetch-mesh: the second picture's 2D part, and the first
    picture's 3D part naming the second mesh."""
    _, first = v1.split_record(pictures[0])
    meta, blocks = v1.split_record(pictures[1])
    old = bytes.fromhex(payload_name("plate.grg1"))
    require(meta["blocks"][-1]["name"] == "rigid3d" and first[-1].count(old) == 1, "unexpected 3D block")
    blocks[-1] = first[-1].replace(old, v1.hashlib.sha256(second_mesh()).digest())
    meta["blocks"][-1]["count"] = len(blocks[-1])
    return v1.join_record(meta, blocks)


def leg_states(leg):
    if leg == "timer-fetch-mesh":
        first, second = scene_states("replay")[:2]
        mesh = v1.hashlib.sha256(second_mesh()).hexdigest()
        return [first, dict(first, state="0-mesh", hud=second["hud"], meshes=[mesh], panels=MESH_PANELS)]
    if leg in HELD_LEGS or leg in FAILURES or leg in TIMER_LEGS or leg in (LOST_TIMEOUT, END_FETCH):
        return scene_states("replay")[:2]
    return scene_states(stream_of(leg))


def stream_of(leg):
    """The vector stream of a leg that serves every picture of one."""
    return "replay" if leg in CACHE_LEGS or leg == QUIT else leg


def state_hashes(state):
    return {*state["meshes"], *state["textures"]}


def new_hashes(states):
    """What each picture must wait for: the payloads the drawn one before it does not name."""
    held = set()
    result = []
    for state in states:
        result.append(sorted(state_hashes(state) - held))
        held = state_hashes(state)
    return result


# The picture model.

def render(state, ignore_alpha=False, flip_v=False):
    """Rows of RGB tuples: the camera at the origin, the nearest opaque surface of each pixel,
    the HUD over it. The two options make the wrong pictures of the self-test."""
    yaw = math.radians(state["camera_yaw"])
    c, s = math.cos(yaw), math.sin(yaw)
    objects = [(thing["origin"], tuple(thing["color"]), thing["texture"] is not None)
               for thing in state["objects"]]
    hud = tuple(round(value * 255) for value in state["hud"][:3])
    rows = []
    for py in range(SIZE[1]):
        dy = -(py + 0.5 - SIZE[1] / 2) / FOCAL
        row = []
        for px in range(SIZE[0]):
            if HUD_RECT[0] <= px < HUD_RECT[2] and HUD_RECT[1] <= py < HUD_RECT[3]:
                row.append(hud)
                continue
            dx = (px + 0.5 - SIZE[0] / 2) / FOCAL
            # The camera's basis rows are (c, 0, s), (0, 1, 0), (-s, 0, c); it looks along -Z.
            wx, wz = c * dx - s, -s * dx - c
            nearest, color = math.inf, (0, 0, 0)
            for (ox, oy, oz), tint, textured in objects:
                for x0, x1, dz in state.get("panels", PANELS):
                    t = (oz + dz) / wz
                    if not 0 < t < nearest:
                        continue
                    x, y = t * wx - ox, t * dy - oy
                    if not (x0 <= x < x1 and -1.5 <= y <= 1.5):
                        continue
                    if textured:
                        u, v = (x + 1.5) / 3, (1.5 - y) / 3
                        if flip_v:
                            v = 1 - v
                        block = BLOCKS[min(3, int(v * 4))][min(3, int(u * 4))]
                        if block is HOLE:
                            if not ignore_alpha:
                                continue
                            block = (255, 0, 255)
                        value = tuple(int(a * b) for a, b in zip(block, tint))
                    else:
                        value = tuple(int(255 * b) for b in tint)
                    nearest, color = t, value
            row.append(color)
        rows.append(row)
    return rows


def counted_pixels(model, reach=2):
    """(x, y, color) of each pixel whose color the model also gives every pixel up to `reach` away."""
    height, width = len(model), len(model[0])
    across = []
    for row in model:
        uniform = [None] * width
        start = 0
        for x in range(1, width + 1):
            if x < width and row[x] == row[start]:
                continue
            first = start + reach if start else 0
            last = x - reach if x < width else width
            if last > first:
                uniform[first:last] = [row[start]] * (last - first)
            start = x
        across.append(uniform)
    out = []
    for y in range(height):
        window = across[max(0, y - reach):y + reach + 1]
        for x, color in enumerate(across[y]):
            if color is not None and all(line[x] == color for line in window):
                out.append((x, y, color))
    return out


MODELS = {}


def model_of(state):
    key = json.dumps(state, sort_keys=True)
    if key not in MODELS:
        MODELS[key] = counted_pixels(render(state))
    return MODELS[key]


def check_picture(pixels, state, label):
    counted = model_of(state)
    require(counted, f"{label}: the model counts no pixel")
    wrong = [(x, y, color) for x, y, color in counted
             if max(abs(a - b) for a, b in zip(pixels[y][x], color)) > 8]
    if wrong:
        x, y, color = wrong[0]
        raise RuntimeError(f"{label}: {len(wrong)} of {len(counted)} counted pixels differ from the model "
                           f"of state {state['state']}, first at ({x}, {y}): {pixels[y][x]} instead of {color}")


# The peer.

class Journal:
    """One JSON row per resource request. It never holds the token."""

    def __init__(self, file):
        self.file = file
        self.lock = threading.Lock()

    def add(self, **row):
        with self.lock:
            print(json.dumps(row), file=self.file, flush=True)


class Hold:
    """One named response the peer keeps back until the WebSocket side lets it go, or for good."""

    def __init__(self, hash_name, answers=True):
        self.hash = hash_name
        self.answers = answers
        self.requested = threading.Event()
        self.release = threading.Event()


def read_request(sock):
    """The request line and headers of the next GET, or None when the connection ends."""
    request = bytearray()
    while not request.endswith(b"\r\n\r\n"):
        require(len(request) < 8192, "oversized resource request")
        try:
            data = sock.recv(1)
        except ConnectionResetError:
            data = b""
        if not data:
            require(not request, "resource connection closed inside a request")
            return None
        request.extend(data)
    start, *lines = request.decode("ascii").strip().split("\r\n")
    return start, {key.lower(): value.strip() for key, value in (line.split(":", 1) for line in lines)}


def serve_resources(sock, connection, store, token, journal, hold=None, refuse=()):
    """HTTP/1.1 keep-alive GETs of /resources/sha256/<hash> on one connection."""
    reasons = {200: "OK", 401: "Unauthorized", 404: "Not Found", 503: "Service Unavailable"}
    while (request := read_request(sock)) is not None:
        start, headers = request
        method, path, version = start.split(" ")
        require(version == "HTTP/1.1", f"unexpected resource request {start!r}")
        hash_name = path.removeprefix(PREFIX)
        if headers.get("authorization") != f"Bearer {token}":
            status = 401
        elif method != "GET" or not path.startswith(PREFIX) or hash_name not in store:
            status = 404
        else:
            status = 503 if hash_name in refuse else 200
        held = hold is not None and status != 401 and hash_name == hold.hash
        journal.add(method=method, hash=hash_name, status=None if held and not hold.answers else status,
                    connection=connection, t_us=time.monotonic_ns() // 1000, held=held)
        if held:
            hold.requested.set()
            if not hold.answers:
                continue  # Not one byte. Whatever else arrives on this connection is journaled.
            require(hold.release.wait(60), "the held response was never released")
        body = store[hash_name] if status == 200 else b""
        head = f"HTTP/1.1 {status} {reasons[status]}\r\nContent-Length: {len(body)}\r\n"
        if status == 200:
            head += ("Content-Type: application/octet-stream\r\n"
                     "Cache-Control: private, max-age=31536000, immutable\r\n"
                     f"ETag: \"{hash_name}\"\r\n")
        try:
            sock.sendall(head.encode("ascii") + b"\r\n" + body)
        except (BrokenPipeError, ConnectionResetError):
            require(held, "the receiver closed a resource connection before its response")
            return  # A held response of a picture that has ended has no reader.


def payload_name(file):
    return v1.hashlib.sha256((VECTORS / file).read_bytes()).hexdigest()


def payloads():
    files = ("plate.grg1", "texture.grt1", "small.grt1", "bad-index.grg1")
    return {payload_name(file): (VECTORS / file).read_bytes() for file in files}


def spoil(leg, store):
    """The leg's faults in what the peer serves; the failing payload keeps its name."""
    name = payload_name(FAILURES[leg].payload)
    if leg == "missing":
        del store[name]
    elif leg == "wrong-bytes":
        body = bytearray(store[name])
        body[-4] ^= 1
        store[name] = bytes(body)
    elif leg == "wrong-length":
        store[name] += b"\0"


def failure_detail(leg):
    size = len((VECTORS / FAILURES[leg].payload).read_bytes())
    return FAILURES[leg].detail.format(bytes=size, longer=size + 1, timeout=TIMEOUT_LEG_MS)


def vector_records(name):
    """The magic with the session record, the picture records and the stream id of a vector."""
    data = (VECTORS / f"{name}.rs24").read_bytes()
    require(data[:8] == b"GRSO\r\n\x1a\n", "wrong replay magic")
    offset = 8
    records = []
    while offset < len(data):
        length, = struct.unpack_from("<I", data, offset)
        end = offset + 4 + length
        require(offset < end <= len(data), "truncated replay record")
        records.append(data[offset:end])
        offset = end
    session, *pictures = records
    meta_len, = struct.unpack_from("<I", session, 4)
    meta = json.loads(session[8:8 + meta_len])
    return data[:8] + session, pictures, meta["stream"]["stream_id"]


def expected_hello(version, token):
    golden = (VECTORS if version == 2 else v1.VECTORS) / "hello.txt"
    text = golden.read_bytes().rstrip(b"\n")
    require(text.count(b'"token":null') == 1, "golden hello has no empty token")
    return text.replace(b'"token":null', b'"token":"' + token.encode("ascii") + b'"')


def make_peer(sock, log, version, token):
    """Version 1's Peer, with the hello of `version` carrying this leg's token."""
    def upgrade(transport):
        v1.upgrade_transport(transport)
        opcode, hello = v1.read_packet(transport)
        require(opcode == 1 and hello == expected_hello(version, token),
                "native hello differs from the golden with this leg's token")
        facts = json.loads(hello)
        facts["token"] = "redacted"
        return facts

    v1.upgrade = upgrade
    return v1.Peer(sock, 1, log)


def wait_for_rows(directory, done, what):
    """The receiver's rows once `done` accepts them, woken by inotify."""
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
    if fd < 0:
        raise OSError(ctypes.get_errno(), "inotify_init1")
    try:
        modify_or_create = 0x002 | 0x100
        if libc.inotify_add_watch(fd, os.fsencode(directory), modify_or_create) < 0:
            raise OSError(ctypes.get_errno(), "inotify_add_watch")
        journal = directory / "observations.jsonl"
        deadline = time.monotonic() + 30
        while True:
            if journal.exists():
                rows = [json.loads(line) for line in journal.read_bytes().splitlines(keepends=True)
                        if line.endswith(b"\n")]
                if done(rows):
                    return rows
            remaining = max(0, deadline - time.monotonic())
            require(select.select([fd], [], [], remaining)[0], f"inconclusive: missing {what}")
            os.read(fd, 65536)
    finally:
        os.close(fd)


def waiting_frames(rows, seq):
    return [row for row in rows if row["event"] == "waiting_frame" and row.get("seq") == seq]


def play_good(peer, leg):
    session, pictures, peer.stream_id = vector_records(stream_of(leg))
    require(len(pictures) == len(leg_states(leg)), f"{leg}: vector and expected states differ in number")
    peer.send(session, label="session")
    for seq, record in enumerate(pictures, 1):
        peer.picture(record, seq)
    if leg != QUIT:
        peer.send(v1.end_record(session, pictures), label="end")
    peer.finish([(seq, stage) for seq in range(1, len(pictures) + 1) for stage in STAGES])


def play_held(peer, directory, hold):
    """State 0, then state 1 with the texture's response held over at least 30 drawn frames."""
    session, pictures, peer.stream_id = vector_records("replay")
    pictures = pictures[:2]
    peer.send(session, label="session")
    peer.picture(pictures[0], 1)
    peer.send(pictures[1], label="seq-2")
    peer.expect_acks(2, STAGES[:1])
    require(hold.requested.wait(10), "inconclusive: the receiver did not request the held payload")
    rows = wait_for_rows(directory, lambda found: len(waiting_frames(found, 2)) >= MIN_WAITING_FRAMES,
                         f"{MIN_WAITING_FRAMES} waiting frames")
    # Anything the receiver sent before this point is already readable on loopback.
    early = bool(select.select([peer.sock], [], [], 0)[0])
    peer.note("release", seen_ordinal=rows[-1]["ordinal"], waiting_frames=len(waiting_frames(rows, 2)),
              early_ack=early)
    hold.release.set()
    peer.expect_acks(2, STAGES[1:])
    peer.send(v1.end_record(session, pictures), label="end")
    peer.finish([(seq, stage) for seq in (1, 2) for stage in STAGES])


def play_failure(peer, directory, hold, leg):
    """State 0, then a picture whose payload is held over a few drawn frames and then fails."""
    session, pictures, peer.stream_id = vector_records(FAILURES[leg].stream)
    peer.send(session, label="session")
    peer.picture(pictures[0], 1)
    peer.send(pictures[1], label="seq-2")
    peer.expect_acks(2, STAGES[:1])
    require(hold.requested.wait(10), "inconclusive: the receiver did not request the failing payload")
    wait_for_rows(directory, lambda found: len(waiting_frames(found, 2)) >= MIN_FAILURE_FRAMES,
                  f"{MIN_FAILURE_FRAMES} waiting frames")
    if leg == "disconnect":
        peer.sock.sendall(v1.packet(8, (1000).to_bytes(2, "big")))
        peer.note("sent", label="close", records=0)
    elif leg == "second-picture":
        peer.send(pictures[2], label="seq-3")
    elif leg != "timeout":
        hold.release.set()
    peer.finish([(1, stage) for stage in STAGES] + [(2, "received")])
    if leg == "timeout":
        # The listener stays open a further timeout period, so that a second try is journaled.
        start = time.monotonic()
        time.sleep(TIMEOUT_LEG_MS / 1000)
        peer.note("listened", ms=int((time.monotonic() - start) * 1000))
    elif leg in ("disconnect", "second-picture"):
        hold.release.set()  # The late response, after the receiver ended the picture.


def replacement_session():
    """The session of the connection that replaces a lost one."""
    session = vector_records("replay")[0]
    record = session[8:]
    stream = f'"stream_id":"{1:032x}"'.encode("ascii"), f'"stream_id":"{2:032x}"'.encode("ascii")
    for old, new in (stream, (b'"connection":1,', b'"connection":2,')):
        record = v1.replace_meta_bytes(record, old, new)
    return session[:8] + record


def play_timer(peer, leg, directory, hold, lost, replacements):
    """State 0, then a picture that is not settled when the quit timer is over. No end record."""
    session, pictures, peer.stream_id = vector_records("replay")
    second = mesh_picture(pictures) if leg == "timer-fetch-mesh" else pictures[1]
    peer.send(session, label="session")
    peer.picture(pictures[0], 1)
    # Seconds after the first picture was acknowledged: past the timer.
    past = time.monotonic() + v1.TIMER_PAST_S
    peer.send(second, label="seq-2")
    peer.expect_acks(2, STAGES[:1])
    first = [(1, stage) for stage in STAGES]
    if leg.startswith("timer-draw-"):
        peer.expect_acks(2, STAGES[1:2])
        paused = v1.wait_for_observation(directory, "draw_paused", 2)
        peer.note("draw_paused", observer_ordinal=paused["ordinal"])
        if leg == "timer-draw-never":
            peer.finish(first + [(2, stage) for stage in STAGES[:2]])
            return
        time.sleep(max(0, past - time.monotonic()))
        (directory / "resume-draw").touch(exist_ok=False)
        peer.note("resume_draw")
        peer.expect_acks(2, STAGES[2:])
    elif leg == "timer-fetch-never":
        peer.finish(first + [(2, "received")])
        return
    else:
        require(hold.requested.wait(10), "inconclusive: the receiver did not request the held payload")
        wait_for_rows(directory, lambda found: len(waiting_frames(found, 2)) >= MIN_FAILURE_FRAMES,
                      f"{MIN_FAILURE_FRAMES} waiting frames")
        if leg == "timer-lost":
            # A close without an end record, then the replacement's session and no picture.
            lost.set()
            peer.sock.sendall(v1.packet(8, (1001).to_bytes(2, "big")))
            peer.note("disconnect")
            peer.finish(first + [(2, "received")])
            try:
                peer.sock.shutdown(socket.SHUT_RDWR)
            except OSError as error:  # The receiver answers the close and may be gone already.
                if error.errno != errno.ENOTCONN:
                    raise
            with replacements.get(timeout=10) as sock:
                sock.settimeout(30)
                replacement = v1.Peer(sock, 2, peer.log)
                replacement.send(replacement_session(), label="session")
                replacement.finish([])
            return
        time.sleep(max(0, past - time.monotonic()))
        peer.note("answered")
        hold.release.set()
        peer.expect_acks(2, STAGES[1:])
    peer.finish(first + [(2, stage) for stage in STAGES])


def play_lost_timeout(peer, directory, lost, replacements):
    """State 0, then the connection is dropped and the upgrade of the replacement is left unanswered."""
    session, pictures, peer.stream_id = vector_records("replay")
    peer.send(session, label="session")
    peer.picture(pictures[0], 1)
    v1.wait_for_observation(directory, "ready", 1)
    lost.set()
    peer.note("disconnect")
    peer.sock.shutdown(socket.SHUT_RDWR)
    v1.wait_for_end(directory, 20)
    # Every attempt is still in the queue: whether each had asked for the upgrade.
    upgrades = []
    while not replacements.empty():
        with replacements.get() as sock:
            sock.settimeout(5)
            upgrades.append(sock.recv(4096).startswith(b"GET /replay "))
    peer.note("unanswered", upgrades=upgrades)


def play_end_fetch(peer, directory, hold):
    """State 0, then state 1, and the end record and the close while its texture is fetched."""
    session, pictures, peer.stream_id = vector_records("replay")
    pictures = pictures[:2]
    peer.send(session, label="session")
    peer.picture(pictures[0], 1)
    peer.send(pictures[1], label="seq-2")
    peer.expect_acks(2, STAGES[:1])
    require(hold.requested.wait(10), "inconclusive: the receiver did not request the held payload")
    wait_for_rows(directory, lambda found: len(waiting_frames(found, 2)) >= MIN_FAILURE_FRAMES,
                  f"{MIN_FAILURE_FRAMES} waiting frames")
    peer.send(v1.end_record(session, pictures), label="end")
    ended = v1.wait_for_observation(directory, "end_read", 2)
    peer.note("end_read", observer_ordinal=ended["ordinal"])
    peer.close_first()
    wanted = [(1, stage) for stage in STAGES] + [(2, "received")]
    require(peer.acks == wanted, f"expected ACKs {wanted}, got {peer.acks}")


def play_grant(peer, leg):
    """A session this receiver must refuse, with its first picture: the other version's, or for
    `window` one with another credit window."""
    if leg == "grant-quads-for-materials":
        session, pictures, _ = v1.replay_records("normal", 1)
    else:
        session, pictures, _ = vector_records("replay")
    if leg == "window":
        session = session[:8] + v1.replace_meta_bytes(session[8:], b'"credit_window":1', b'"credit_window":2')
    peer.sock.sendall(v1.packet(2, session) + v1.packet(2, pictures[0]))
    peer.note("sent", label="other-grant", records=2)
    try:
        require(peer.read() is None, "receiver answered a grant of the other version")
    except (EOFError, ConnectionResetError):
        peer.note("eof")


def serve(leg, directory):
    token = (directory / "token").read_text().strip()
    store = payloads()
    version = 1 if leg == "grant-materials-for-quads" else 2
    hold = None
    refuse = ()
    lost = threading.Event()
    replacements = queue.Queue()
    if leg == "timer-fetch-mesh":
        store[v1.hashlib.sha256(second_mesh()).hexdigest()] = second_mesh()
    if leg in HELD_LEGS:
        texture, = leg_states(leg)[1]["textures"]
        hold = Hold(texture)
    elif leg in FAILURES:
        spoil(leg, store)
        hold = Hold(payload_name(FAILURES[leg].payload), answers=leg != "timeout")
    elif leg in ("timer-fetch-mesh", "timer-fetch-texture", "timer-lost", END_FETCH):
        name, = new_hashes(leg_states(leg))[1]
        hold = Hold(name, answers=leg.startswith("timer-fetch-"))
    elif leg == "timer-fetch-never":
        refuse = new_hashes(leg_states(leg))[1]
    failures = []
    handlers = []
    with socket.socket() as listener, (directory / "peer.jsonl").open("x") as log, \
            (directory / "requests.jsonl").open("x") as requests:
        journal = Journal(requests)
        listener.bind(("127.0.0.1", 0))
        listener.listen(4)
        listener.settimeout(60)
        print(listener.getsockname()[1], flush=True)
        websocket, _ = listener.accept()

        def handle(sock, connection):
            try:
                with sock:
                    sock.settimeout(90)
                    serve_resources(sock, connection, store, token, journal, hold, refuse)
            except Exception as error:  # A failed connection fails the leg below.
                failures.append(f"resource connection {connection}: {error!r}")

        def accept():
            connection = 1
            while True:
                try:
                    sock, _ = listener.accept()
                except OSError:
                    return
                if lost.is_set():
                    replacements.put(sock)  # No GET is open: this is the receiver's reconnect.
                    continue
                connection += 1
                thread = threading.Thread(target=handle, args=(sock, connection), daemon=True)
                handlers.append(thread)
                thread.start()

        with websocket:
            print("connected", flush=True)
            require(sys.stdin.readline().strip() == "go", "display ownership not verified")
            listener.settimeout(None)
            threading.Thread(target=accept, daemon=True).start()
            websocket.settimeout(60)
            peer = make_peer(websocket, log, version, token)
            if leg in GRANT_LEGS:
                play_grant(peer, leg)
            elif leg in HELD_LEGS:
                play_held(peer, directory, hold)
            elif leg in FAILURES:
                play_failure(peer, directory, hold, leg)
            elif leg in TIMER_LEGS:
                play_timer(peer, leg, directory, hold, lost, replacements)
            elif leg == LOST_TIMEOUT:
                play_lost_timeout(peer, directory, lost, replacements)
            elif leg == END_FETCH:
                play_end_fetch(peer, directory, hold)
            else:
                play_good(peer, leg)
        for thread in handlers:
            thread.join(10)
            require(not thread.is_alive(), "a resource connection stayed open")
    require(not failures, "; ".join(failures))


# The checks.

def read_rows(path):
    return [json.loads(line) for line in path.read_text().splitlines()]


def check_requests(requests, states):
    """Every payload any state names is fetched exactly once, with the token."""
    for row in requests:
        require(row["method"] == "GET" and row["status"] == 200, f"refused or unexpected resource request: {row}")
    wanted = sorted(set().union(*map(state_hashes, states)))
    fetched = sorted(row["hash"] for row in requests)
    require(fetched == wanted, f"expected one GET for each of {wanted}, got {fetched}")


def check_budgets(leg, report):
    """Only the last picture's payloads should survive under these budgets."""
    cache = report.get("cache") or {}
    found = [cache.get("memory_budget_bytes"), cache.get("cache_budget_bytes")]
    require(found == [CACHE_LEGS[leg]] * 2, f"{leg}: the receiver's cache budgets were {found}")
    states = leg_states(leg)
    last = state_hashes(states[-1])
    store = payloads()
    fetched = set().union(*map(state_hashes, states))
    for block, field, expected in (
        ("cache", "entries_after", len(last)),
        ("cache", "bytes_after", sum(len(store[h]) for h in last)),
        ("resources_summary", "evictions_disk", len(fetched - last)),
    ):
        actual = report.get(block, {}).get(field)
        require(actual == expected, f"{leg}: expected {field} {expected}, got {actual}")


def require_unchanged(frames):
    differing = [row["ordinal"] for row in frames if row["same"] is not True]
    require(not differing, f"waiting frames differ from the last complete picture: ordinals {differing}")


def check_fetched(rows, wait, wanted):
    """The rows of one picture's finished GETs, as (hash, status, verified): after its waiting
    row, with that row's picture fields and nothing else."""
    seq = wait["seq"]
    found = [row for row in rows if row["event"] == "fetched" and row.get("seq") == seq]
    got = [(row.get("hash"), row.get("status"), row.get("verified")) for row in found]
    require(got == wanted, f"picture {seq}: fetched rows {got}, expected {wanted}")
    picture = {key: value for key, value in wait.items() if key not in (*ROW_FIELDS, "hashes")}
    for row, (hash_name, status, verified) in zip(found, wanted):
        fields = {key: value for key, value in row.items() if key not in ROW_FIELDS}
        require(fields == {**picture, "hash": hash_name, "status": status, "verified": verified},
                f"picture {seq}: a fetched row has other fields than its waiting row: {sorted(fields)}")
        require(row["ordinal"] > wait["ordinal"], f"picture {seq}: a fetched row before its waiting row")


def check_history(rows, states, ending="end", paused=None):
    """One credit per picture in order, a wait exactly where a payload is missing, one fetched row
    for each waited payload and none for another, and no frame of a wait that differs from the
    last complete picture."""
    new = new_hashes(states)
    compared = []
    for seq, missing in enumerate(new, 1):
        picture = [row for row in rows if row.get("seq") == seq
                   and row["event"] not in ("waiting_frame", "invalidated", "end_read")]
        history = [row["stage"] if row["event"] == "ack_sent" else row["event"] for row in picture]
        expected = ["accepted", "received", *(["waiting", *["fetched"] * len(missing)] if missing else []),
                    "live", "applied", *(["draw_paused"] if seq == paused else []), "draw", "submitted", "ready"]
        require(history == expected, f"picture {seq}: wrong rows {history}, expected {expected}")
        frames = waiting_frames(rows, seq)
        if not missing:
            require(not frames, f"picture {seq} waited although its payloads are held")
            continue
        wait, live = picture[2], picture[3 + len(missing)]
        require(sorted(wait["hashes"]) == missing, f"picture {seq} waits for {wait['hashes']}, not {missing}")
        check_fetched(rows, wait, [(hash_name, 200, True) for hash_name in wait["hashes"]])
        require(all(wait["ordinal"] < row["ordinal"] < live["ordinal"] for row in frames),
                f"picture {seq}: a waiting frame outside its wait")
        if seq == 1:
            require(all(row["same"] is None for row in frames), "a frame before the first picture was compared")
        else:
            compared += frames
    require({row["seq"] for row in rows if "seq" in row} == set(range(1, len(states) + 1)),
            "rows name an unexpected picture")
    require_unchanged(compared)
    reasons = [row["reason"] for row in rows if row["event"] == "invalidated"]
    require(reasons == ["replacement"] * (len(states) - 1) + [ending], f"wrong invalidations: {reasons}")


def check_live(rows, states):
    """One mesh and one texture while in use, shared by the objects; one material per object."""
    live = [row for row in rows if row["event"] == "live"]
    require([row["seq"] for row in live] == list(range(1, len(states) + 1)), "one live row per picture")
    mesh_ids, texture_ids = {}, {}
    for row, state in zip(live, states):
        label = f"picture {row['seq']} (state {state['state']})"
        require(row["live_meshes"] == sorted(state["meshes"]) and row["live_textures"] == sorted(state["textures"]),
                f"{label}: live meshes {row['live_meshes']} and textures {row['live_textures']}")
        objects = row["live_objects"]
        require(len(objects) == len(state["objects"]), f"{label}: wrong number of objects")
        for held, thing in zip(objects, state["objects"]):
            require(held["mesh"] == state["meshes"][0] and held["texture"] == (thing["texture"] or ""),
                    f"{label}: object {thing['object']} holds other payloads")
            require(held["mesh_id"] and (held["texture_id"] is not None) == (thing["texture"] is not None),
                    f"{label}: object {thing['object']} lacks a mesh, or has the wrong texture")
            mesh_ids.setdefault(held["mesh"], set()).add(held["mesh_id"])
            if held["texture"]:
                texture_ids.setdefault(held["texture"], set()).add(held["texture_id"])
        materials = [held["material_id"] for held in objects]
        require(len(set(materials)) == len(materials), f"{label}: objects share a material")
    require(all(len(ids) == 1 for ids in mesh_ids.values()), f"a mesh was built again: {mesh_ids}")
    require(all(len(ids) == 1 for ids in texture_ids.values()), f"a texture was not shared or kept: {texture_ids}")


def check_release(rows, peer_rows):
    """Nothing of the held picture happened before the peer released its payload."""
    release, = (row for row in peer_rows if row["event"] == "release")
    require(release["waiting_frames"] >= MIN_WAITING_FRAMES, f"released after {release['waiting_frames']} frames")
    require(release["early_ack"] is False, "the receiver sent an ACK while the payload was held")
    early = [row for row in rows if row.get("seq") == 2 and row["ordinal"] <= release["seen_ordinal"]
             and (row["event"] in ("live", "draw", "ready")
                  or row["event"] == "ack_sent" and row["stage"] != "received")]
    require(not early, f"the held picture advanced before the release: {early}")
    held = [row for row in waiting_frames(rows, 2) if row["ordinal"] <= release["seen_ordinal"]]
    require(len(held) >= MIN_WAITING_FRAMES, f"only {len(held)} waiting frames before the release")


def check_hold(rows, peer_rows, requests, states):
    check_history(rows, states)
    check_release(rows, peer_rows)
    held = [row["hash"] for row in requests if row["held"]]
    require(held == states[1]["textures"], f"wrong held response: {held}")


def check_mixed(directory, rows, peer_rows, requests, states):
    """The hold leg's check must fail on exactly the one frame with the new HUD and the old 3D."""
    frames = [row for row in waiting_frames(rows, 2) if row["same"] is not True]
    require(len(frames) == 1 and frames[0]["same"] is False,
            f"expected one differing waiting frame, found {[row['ordinal'] for row in frames]}")
    caught = frames[0]
    wanted = f"waiting frames differ from the last complete picture: ordinals [{caught['ordinal']}]"
    try:
        check_hold(rows, peer_rows, requests, states)
    except RuntimeError as error:
        require(str(error) == wanted, f"the hold check failed for another reason: {error}")
    else:
        raise RuntimeError("the hold check did not catch the mixed frame")
    # With that one frame taken out, the leg is a good hold leg.
    check_hold([dict(row, same=True) if row is caught else row for row in rows], peer_rows, requests, states)
    differs = directory / "waiting-differs-1-2.png"
    complete = directory / "waiting-complete-1-2.png"
    require(Path(caught["png"]) == differs and Path(caught["complete_png"]) == complete,
            "the differing frame names other pictures")
    mixed = dict(states[0], state="0 with the HUD of state 1", hud=list(MIXED_HUD))
    check_picture(png_pixels(differs.read_bytes(), differs), mixed, differs.name)
    check_picture(png_pixels(complete.read_bytes(), complete), states[0], complete.name)
    print(f"mixed: caught waiting frame at ordinal {caught['ordinal']}: {differs.name} against {complete.name}")


def check_grant(leg, directory, rows, peer_rows, requests, report):
    detail = report["failure"]["detail"]
    wanted = ("a live stream with credit window 1" in detail if leg == "window"
              else detail == "rigid3d grant has another version than the offer")
    require(report["failure"]["reason"] == "rigid3d-grant" and wanted, f"unexpected failure {report['failure']}")
    events = [row["event"] for row in rows]
    require(events == ["policies", "invalidated"] and rows[1]["reason"] == "rigid3d-grant",
            f"a refused grant left other rows: {events}")
    require(not [row for row in peer_rows if row["event"] == "ack"] and not requests,
            "a refused grant was acknowledged or fetched from")
    require(not list(directory.glob("draw-*.png")), "a refused grant drew a picture")


def check_failure_requests(leg, requests):
    """One GET for the plate and one for the failing payload, and no other."""
    plan = FAILURES[leg]
    plate, failing = payload_name("plate.grg1"), payload_name(plan.payload)
    require(all(row["method"] == "GET" for row in requests), "a resource request that is no GET")
    fetched = sorted((row["hash"], row["status"] or 0) for row in requests)
    wanted = sorted([(plate, 200), (failing, plan.status or 0)])
    require(fetched == wanted, f"expected one GET each as {wanted}, got {fetched}")
    require(leg != "timeout" or len({row["connection"] for row in requests}) == 1,
            "the unanswered GET did not use the plate's connection")


def check_acks(rows, peer_rows, wanted):
    sent = [(row["seq"], row["stage"]) for row in rows if row["event"] == "ack_sent"]
    seen = [(row["message"]["seq"], row["message"]["stage"]) for row in peer_rows if row["event"] == "ack"]
    require(sent == wanted and seen == wanted, f"wrong ACKs: sent {sent}, the peer read {seen}")


def check_ended_frames(directory, rows, end, complete, may_lack=False):
    """A frame drawn after the picture ended (the row with ordinal `end`) shows all of the last
    complete one, or nothing. The receiver records one while it holds a complete picture. A lost
    connection seen only as closed records none, and a new session drops the picture (`may_lack`).
    Every saved frame has its row: the picture is saved first, and a row that then fails is only
    logged."""
    log = directory / "godot.log"
    require(not log.exists() or END_FRAME_LOST not in log.read_text(errors="replace"),
            "the receiver logged that it could not record the frame after the end")
    after = [row for row in rows if row["event"] == "ended_frame"]
    require(all(row["ordinal"] > end and Path(row["png"]) == directory / f"ended-{row['generation']}.png"
                for row in after)
            and len(after) <= 1, f"unexpected frames after the end: {after}")
    saved = sorted(directory.glob("ended-*.png"))
    require(saved == sorted(Path(row["png"]) for row in after),
            f"saved frames differ from the rows': {[path.name for path in saved]}")
    require(after or may_lack, "no row for the frame after the end")
    shown = "no row"
    for row in after:
        pixels = png_pixels(Path(row["png"]).read_bytes(), row["png"])
        blank = all(pixel == (0, 0, 0) for line in pixels for pixel in line)
        require(pixels == complete if row["same"] else blank,
                "the frame after the end shows part of a picture")
        shown = "the last complete picture" if row["same"] else "blank"
    return shown


def check_failure(leg, directory, rows, peer_rows, requests, report):
    plan = FAILURES[leg]
    state = scene_states("replay")[0]
    failure = report["failure"]
    require(report["status"] == "replay-failure" and failure["reason"] == plan.code
            and failure_detail(leg) in failure["detail"],
            f"expected {plan.code} with {failure_detail(leg)!r}, got {failure}")
    check_failure_requests(leg, requests)

    check_acks(rows, peer_rows, [(1, stage) for stage in STAGES] + [(2, "received")])

    terminal = "disconnect" if leg == "disconnect" else plan.code
    ends = [row for row in rows if row["event"] == "invalidated"]
    require(len(ends) >= 2 and ends[0]["reason"] == "replacement" and {row["reason"] for row in ends[1:]} == {terminal},
            f"wrong invalidations: {[row['reason'] for row in ends]}")
    end = ends[1]["ordinal"]
    failed = [row["event"] for row in rows if row.get("seq") not in (None, 1)
              and row["event"] not in ("waiting_frame", "invalidated")]
    # These two end the picture while its GET is still open, so it never finishes.
    finished = leg not in ("disconnect", "second-picture")
    require(failed == ["accepted", "ack_sent", "waiting", *(["fetched"] if finished else [])],
            f"the failed picture advanced, or lacks its fetched row: {failed}")
    first, wait = (next(row for row in rows if row["event"] == "waiting" and row["seq"] == seq) for seq in (1, 2))
    require(wait["hashes"] == [payload_name(plan.payload)], f"picture 2 waits for {wait['hashes']}")
    check_fetched(rows, first, [(payload_name("plate.grg1"), 200, True)])
    # A payload that only fails to decode still matches its name.
    check_fetched(rows, wait, [(wait["hashes"][0], plan.status, plan.code == "resource-invalid")] if finished else [])
    require(all(row["ordinal"] < end for row in rows if row["event"] == "fetched"),
            "a fetched row after the picture ended")
    require([row["seq"] for row in rows if row["event"] == "ready"] == [1]
            and ends[0]["ordinal"] > next(row["ordinal"] for row in rows if row["event"] == "ready"),
            "readiness after the replaced picture")

    frames = waiting_frames(rows, 2)
    require(len(frames) >= MIN_FAILURE_FRAMES, f"only {len(frames)} waiting frames")
    require(all(row["ordinal"] < end for row in frames), "a waiting frame after the picture ended")
    require_unchanged(frames)
    if leg == "timeout":
        listened, = (row for row in peer_rows if row["event"] == "listened")
        require(listened["ms"] >= TIMEOUT_LEG_MS, f"the peer listened for {listened['ms']} ms only")

    pictures = [directory / "draw-1-1.png"]
    require(list(directory.glob("draw-*.png")) == pictures, "the failed picture was drawn as complete")
    complete = png_pixels(pictures[0].read_bytes(), pictures[0])
    check_picture(complete, state, f"{leg}/draw-1-1.png")
    shown = check_ended_frames(directory, rows, end, complete)
    print(f"{leg}: {failure['reason']}, {len(frames)} waiting frames unchanged, "
          f"the frame after the failure: {shown}")


def timer_due_us(report):
    """When the quit timer was over, on the clock of the observer rows."""
    first, = (row for row in report["transactions"] if row["seq"] == 1)
    return first["applied_us"] + v1.QUIT_AFTER_US


def row_us(rows, event, seq):
    row, = (row for row in rows if row["event"] == event and row.get("seq") == seq)
    return row["observer_us"]


def check_get(leg, rows, report):
    """The one GET of picture 2's payload: issued before the timer is over and complete after it,
    by the fetcher's own times. The `waiting` row is written before the GET is issued."""
    wanted, = new_hashes(leg_states(leg))[1]
    got = [row for row in report["fetches"] if (row["source"], row["seq"], row["hash"]) == ("http", 2, wanted)]
    require(len(got) == 1, f"{leg}: not one fetch row for picture 2's GET: {got}")
    start_us, end_us = got[0]["start_us"], got[0]["end_us"]
    require(row_us(rows, "waiting", 2) <= start_us < timer_due_us(report) < end_us <= row_us(rows, "fetched", 2),
            f"{leg}: the GET was not issued before the timer was over and completed after it")
    return start_us, end_us


def check_timer_order(leg, rows, report):
    """The GET, or the pause, starts before the timer is over and ends after it; the picture is
    then drawn and submitted, and the session ends right after."""
    due_us = timer_due_us(report)
    start, end = ("draw_paused", "draw") if leg == "timer-draw-resume" else ("waiting", "fetched")
    require(row_us(rows, "ready", 1) < due_us, f"{leg}: the first picture was not settled before the timer")
    require(row_us(rows, start, 2) < due_us < row_us(rows, end, 2),
            f"{leg}: the {start} row did not come before the timer was over and the {end} row after it")
    if start == "waiting":
        check_get(leg, rows, report)
    require(0 <= rows[-1]["observer_us"] - row_us(rows, "ready", 2) <= v1.TIMER_LATE_US,
            f"{leg}: the session did not end right after the last picture settled")


def check_incomplete(leg, directory, rows, peer_rows, stages, history, ends, min_frames):
    """A leg whose second picture is never drawn: its ACKs and rows, the revocations, and no frame
    with a part of it."""
    check_acks(rows, peer_rows, [(1, stage) for stage in STAGES] + [(2, stage) for stage in stages])
    second = [row["event"] for row in rows
              if row.get("seq") == 2 and row["event"] not in ("waiting_frame", "invalidated")]
    require(second == history, f"the second picture has rows {second}, expected {history}")
    invalidated = [row for row in rows if row["event"] == "invalidated"]
    require([row["reason"] for row in invalidated] == ["replacement", *ends],
            f"wrong invalidations: {[row['reason'] for row in invalidated]}")
    require([row["seq"] for row in rows if row["event"] == "ready"] == [1], "only the first picture may be ready")
    end = invalidated[1]["ordinal"]
    frames = waiting_frames(rows, 2)
    require(len(frames) >= min_frames and all(row["ordinal"] < end for row in frames),
            f"wrong waiting frames: {len(frames)}")
    require_unchanged(frames)
    first = directory / "draw-1-1.png"
    require(list(directory.glob("draw-*.png")) == [first], "the second picture was drawn as complete")
    complete = png_pixels(first.read_bytes(), first)
    check_picture(complete, leg_states(leg)[0], f"{leg}/draw-1-1.png")
    return check_ended_frames(directory, rows, end, complete, may_lack=leg == "timer-lost")


def check_held_requests(leg, requests):
    """One GET for the plate and one, never answered, for the texture."""
    texture, = new_hashes(leg_states(leg))[1]
    got = sorted((row["method"], row["hash"], row["status"] or 0) for row in requests)
    wanted = sorted([("GET", payload_name("plate.grg1"), 200), ("GET", texture, 0)])
    require(got == wanted, f"expected one GET each as {wanted}, got {got}")


def check_timer_failure(leg, directory, rows, peer_rows, requests, report):
    reason, detail = TIMER_FAILURES[leg]
    failure = report.get("failure") or {}
    got = str(failure.get("detail"))
    # The fetch's own deadline ends timer-fetch-never, so the detail does not name the timer.
    matches = detail in got and "quit timer" not in got if leg == "timer-fetch-never" else got == detail
    require(report["status"] == "replay-failure" and failure.get("reason") == reason and matches,
            f"expected {reason} with {detail!r}, got {report['status']} {failure}")
    if leg == "timer-fetch-never":
        stages, history, ends = ["received"], ["accepted", "ack_sent", "waiting", "fetched"], [reason]
    elif leg == "timer-draw-never":
        stages, ends = ["received", "applied"], [reason]
        history = ["accepted", "ack_sent", "waiting", "fetched", "live", "ack_sent", "draw_paused"]
    else:
        stages, history, ends = ["received"], ["accepted", "ack_sent", "waiting"], ["disconnect", "disconnect"]
    shown = check_incomplete(leg, directory, rows, peer_rows, stages, history, ends,
                             0 if leg == "timer-draw-never" else MIN_FAILURE_FRAMES)
    due_us = timer_due_us(report)
    require(row_us(rows, "ready", 1) < due_us, f"{leg}: the first picture was not settled before the timer")
    ended_us = [row for row in rows if row["event"] == "invalidated"][-1]["observer_us"]
    if leg == "timer-fetch-never":
        states = leg_states(leg)
        texture, = new_hashes(states)[1]
        refused = [row for row in requests if row["hash"] == texture]
        plate = [(row["hash"], row["status"]) for row in requests if row["hash"] != texture]
        require(plate == [(payload_name("plate.grg1"), 200)] and len(refused) >= 2
                and all(row["method"] == "GET" and row["status"] == 503 for row in refused),
                f"the texture was not refused and retried: {requests}")
        wait, = (row for row in rows if row["event"] == "waiting" and row["seq"] == 2)
        check_fetched(rows, wait, [(texture, None, False)])
        require(wait["observer_us"] < due_us < row_us(rows, "fetched", 2) <= ended_us,
                f"{leg}: the fetch did not start before the timer was over and fail after it")
        # The GET itself lasted the fetch timeout: the deadline of its first try ended it, not a
        # later try's. The session ended with it and before the timer's own limit, so the fetch
        # ended the session, not the timer.
        start_us, end_us = check_get(leg, rows, report)
        require((TIMER_FETCH_MS - 1) * 1000 <= end_us - start_us <= TIMER_FETCH_MS * 1000 + v1.TIMER_LATE_US,
                f"{leg}: the GET lasted {end_us - start_us} us, not up to its first deadline")
        require(ended_us < due_us + TIMER_FETCH_MS * 1000,
                f"{leg}: ended {ended_us - due_us} us after the timer, not before the timer's own limit")
        require(ended_us - end_us <= v1.TIMER_LATE_US,
                f"{leg}: ended {ended_us - end_us} us after the GET failed, not right after it")
    elif leg == "timer-draw-never":
        check_requests(requests, leg_states(leg))
        require(row_us(rows, "draw_paused", 2) < due_us, f"{leg}: the draw was not paused before the timer")
        require(v1.SUBMIT_TIMEOUT_US <= ended_us - due_us <= v1.SUBMIT_TIMEOUT_US + v1.TIMER_LATE_US,
                f"{leg}: ended {ended_us - due_us} us after the timer, not at the draw limit")
    else:
        check_held_requests(leg, requests)
        # The replacement opens one session, which drops the picture to compare with: the frame of
        # the lost connection, if there is one, comes before it.
        opened = [row["ordinal"] for row in rows if row["event"] == "session" and row["generation"] == 2]
        require(len(opened) == 1, f"{leg}: not one session of the replacement: rows {opened}")
        require(all(row["ordinal"] < opened[0] for row in rows if row["event"] == "ended_frame"),
                f"{leg}: a frame was read back after the replacement's session")
        losses = report["live"].get("loss_reconnects", [])
        require(len(losses) == 1 and losses[0]["opened_us"] is not None
                and row_us(rows, "waiting", 2) < losses[0]["lost_us"] < losses[0]["opened_us"] < due_us,
                f"{leg}: the connection was not lost and replaced before the timer: {losses}")
        require(0 <= ended_us - due_us <= v1.TIMER_LATE_US, f"{leg}: did not end when the timer was over")
    print(f"{leg}: {reason}, the frame after the failure: {shown}")


def check_lost_timeout(directory, rows, peer_rows, requests, report):
    """The connect timeout ends the session, after the timer, with the timer named."""
    failure = report.get("failure") or {}
    detail = str(failure.get("detail"))
    # State 0 is CONNECTING: the attempt was still waiting for its answer, not refused.
    require(report["status"] == "replay-failure" and failure.get("reason") == "live-connect-failed"
            and detail.startswith(v1.TIMER_REFUSED_DETAIL) and "(state 0, " in detail,
            f"expected live-connect-failed of an unanswered connect, got {report['status']} {failure}")
    losses = report["live"].get("loss_reconnects", [])
    upgrades = [row["upgrades"] for row in peer_rows if row["event"] == "unanswered"]
    require(len(losses) == 1 and losses[0]["opened_us"] is None and losses[0]["connect_attempts"] == 1
            and upgrades == [[True]], f"not one unanswered replacement: {losses} {upgrades}")
    check_acks(rows, peer_rows, [(1, stage) for stage in STAGES])
    require({row["seq"] for row in rows if "seq" in row} == {1}, "a second picture has rows")
    invalidated = [row for row in rows if row["event"] == "invalidated"]
    ends = [(row["generation"], row["reason"]) for row in invalidated]
    require(ends == [(1, "disconnect"), (2, "live-connect-failed")], f"wrong invalidations: {ends}")
    require([row["generation"] for row in rows if row["event"] == "session"] == [1],
            "a session on the unanswered replacement")
    states = leg_states(LOST_TIMEOUT)[:1]
    check_requests(requests, states)
    due_us, lost_us = timer_due_us(report), losses[0]["lost_us"]
    require(row_us(rows, "ready", 1) < lost_us < due_us,
            f"{LOST_TIMEOUT}: not lost between the settled picture and the timer")
    waited = invalidated[-1]["observer_us"] - lost_us
    require(v1.TIMER_CONNECT_TIMEOUT_US <= waited <= v1.TIMER_CONNECT_TIMEOUT_US + v1.TIMER_LATE_US,
            f"{LOST_TIMEOUT}: ended {waited} us after the loss, not at the connect timeout")
    first = directory / "draw-1-1.png"
    require(list(directory.glob("draw-*.png")) == [first], "another picture was drawn")
    complete = png_pixels(first.read_bytes(), first)
    check_picture(complete, states[0], f"{LOST_TIMEOUT}/draw-1-1.png")
    shown = check_ended_frames(directory, rows, invalidated[0]["ordinal"], complete)
    print(f"{LOST_TIMEOUT}: live-connect-failed at the connect timeout, the frame after: {shown}")


def check_end_fetch(directory, rows, peer_rows, requests, report):
    failure = report.get("failure") or {}
    require(report["status"] == "replay-failure" and failure.get("reason") == "live-disconnected"
            and failure.get("detail") == END_FETCH_DETAIL, f"unexpected result {report['status']} {failure}")
    stream, = report["streams"]
    require(stream["end_seen"] is True and stream["closed_by"] == "host" and stream["close_code"] == 1000
            and report["live"].get("loss_reconnects") == [], f"wrong end of the stream: {stream}")
    order = [row.get("label") or row["event"] for row in peer_rows
             if row["event"] in ("sent", "end_read", "sent_close")]
    require(order[-4:] == ["seq-2", "end", "end_read", "sent_close"],
            f"inconclusive: the peer did not close with the fetch outstanding: {order}")
    v1.check_end_history(rows, report)
    check_held_requests(END_FETCH, requests)
    shown = check_incomplete(END_FETCH, directory, rows, peer_rows, ["received"],
                             ["accepted", "ack_sent", "waiting", "end_read"], ["end"], MIN_FAILURE_FRAMES)
    print(f"{END_FETCH}: live-disconnected after the end record, the frame after: {shown}")


def check(leg, directory):
    rows = read_rows(directory / "observations.jsonl")
    require([row["ordinal"] for row in rows] == list(range(1, len(rows) + 1)), "invalid observer order")
    control = CONTROLS.get(leg, "")
    require(rows[0]["event"] == "policies" and rows[0]["parameters_only"] is True
            and rows[0]["reject_resource_redirects"] is True and rows[0]["replay_control"] == control,
            "receiver policies or replay control differ from the leg's")
    report = json.loads((directory / "applied.json").read_text())
    peer_rows = read_rows(directory / "peer.jsonl")
    requests = read_rows(directory / "requests.jsonl")
    # The one leg whose receiver runs version 1.
    v1.check_row_pictures(rows, version=1 if leg == "grant-materials-for-quads" else 2)
    if leg in GRANT_LEGS:
        check_grant(leg, directory, rows, peer_rows, requests, report)
        print(f"{leg}: refused, no picture")
        return
    if leg in FAILURES:
        check_failure(leg, directory, rows, peer_rows, requests, report)
        return
    if leg in TIMER_FAILURES:
        check_timer_failure(leg, directory, rows, peer_rows, requests, report)
        return
    if leg == LOST_TIMEOUT:
        check_lost_timeout(directory, rows, peer_rows, requests, report)
        return
    if leg == END_FETCH:
        check_end_fetch(directory, rows, peer_rows, requests, report)
        return
    require(report["status"] == "ok", f"unexpected result {report.get('failure')}")
    states = leg_states(leg)
    v1.check_end_history(rows, report)
    v1.check_ack_histories("normal", rows, peer_rows, report)
    acks = [(row["message"]["seq"], row["message"]["stage"]) for row in peer_rows if row["event"] == "ack"]
    require(acks == [(seq, stage) for seq in range(1, len(states) + 1) for stage in STAGES],
            f"wrong ACK history: {acks}")
    check_requests(requests, states)
    if leg in CACHE_LEGS:
        check_budgets(leg, report)
    if leg == "mixed":
        check_mixed(directory, rows, peer_rows, requests, states)
    elif leg == "hold":
        check_hold(rows, peer_rows, requests, states)
    else:
        # The timer's legs have no end record either: the quit timer ends them.
        check_history(rows, states, QUIT if leg == QUIT or leg in TIMER_OK_LEGS else "end",
                      paused=2 if leg == "timer-draw-resume" else None)
    if leg in TIMER_OK_LEGS:
        check_timer_order(leg, rows, report)
    check_live(rows, states)
    drawn = [row for row in rows if row["event"] == "draw"]
    pictures = [directory / f"draw-1-{seq}.png" for seq in range(1, len(states) + 1)]
    require([Path(row["png"]) for row in drawn] == pictures and set(directory.glob("draw-*.png")) == set(pictures),
            "drawn pictures differ from the accepted ones")
    for path, state in zip(pictures, states):
        check_picture(png_pixels(path.read_bytes(), path), state, f"{leg}/{path.name}")
    if leg == QUIT:
        # The model holds the last state's 3D and HUD.
        check_picture(v1.check_quit_frames(directory, pictures[-1]), states[-1], f"{leg}/quit-before.png")
    waited = sum(row["event"] == "waiting_frame" for row in rows)
    budgets = ""
    if leg in CACHE_LEGS:
        budgets = f", one GET per hash with both cache budgets at {CACHE_LEGS[leg]} bytes"
    print(f"{leg}: {len(states)} pictures match, {len(requests)} GETs, {waited} waiting frames{budgets}")


# The self-test: rows and pictures as a correct receiver would write them, then one altered copy
# per check.

def encode_png(pixels):
    """An RGB picture whose rows use every PNG filter in turn."""
    data = bytearray()
    previous = bytes(SIZE[0] * 3)
    for y, row in enumerate(pixels):
        line = bytes(value for pixel in row for value in pixel)
        kind = y % 5
        data.append(kind)
        for i, value in enumerate(line):
            left = line[i - 3] if i >= 3 else 0
            corner = previous[i - 3] if i >= 3 else 0
            guess = (0, left, previous[i], (left + previous[i]) // 2, paeth(left, previous[i], corner))[kind]
            data.append((value - guess) & 255)
        previous = line

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    return (v1.PNG_SIGNATURE + chunk(b"IHDR", struct.pack(">IIBBBBB", *SIZE, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(data), 1)) + v1.PNG_END)


def synthetic(leg, directory):
    """The files of one passing replay, hold, mixed or timeout leg, written into `directory`."""
    states = leg_states(leg)
    stream = vector_records("replay")[2]
    key = dict(generation=1, session_id="2" * 32, stream_id=stream)
    control = MIXED_CONTROL if leg == "mixed" else ""
    rows = [dict(event="policies", parameters_only=True, reject_resource_redirects=True, replay_control=control),
            dict(key, event="session")]
    peer_rows = []
    requests = []
    textured = 0
    mixed_row = None

    def add(event, picture, **extra):
        rows.append(dict(picture, event=event, **extra))
        return rows[-1]

    def ack(picture, stage):
        add("ack_sent", picture, stage=stage)
        peer_rows.append(dict(event="ack", generation=1,
                              message=dict(stream_id=stream, seq=picture["seq"], stage=stage)))

    for seq, (state, missing) in enumerate(zip(states, new_hashes(states)), 1):
        picture = dict(key, seq=seq)
        add("accepted", picture)
        ack(picture, "received")
        if missing:
            add("waiting", picture, hashes=missing)
            held = leg in HELD_LEGS and seq == 2
            for index in range(MIN_WAITING_FRAMES + 1 if held else 1):
                frame = add("waiting_frame", picture, same=None if seq == 1 else True)
                if leg == "mixed" and held and index == 2:
                    mixed_row = frame
            if leg in FAILURES and seq == 2:
                for _ in range(MIN_FAILURE_FRAMES):
                    add("waiting_frame", picture, same=True)
                add("fetched", picture, hash=missing[0], status=None, verified=False)
                add("invalidated", picture, reason=FAILURES[leg].code, failed_seq=seq)
                ended = directory / "ended-1.png"
                ended.write_bytes(encode_png([[(0, 0, 0)] * SIZE[0]] * SIZE[1]))
                add("ended_frame", key, same=False, png=str(ended))
                peer_rows.append(dict(event="listened", ms=TIMEOUT_LEG_MS))
                requests.append(dict(method="GET", hash=missing[0], status=None, connection=2, held=True))
                break
            if held:
                peer_rows.append(dict(event="release", seen_ordinal=len(rows), waiting_frames=MIN_WAITING_FRAMES + 1,
                                      early_ack=False))
            for hash_name in missing:
                add("fetched", picture, hash=hash_name, status=200, verified=True)
                requests.append(dict(method="GET", hash=hash_name, status=200, connection=2,
                                     held=held and hash_name in state["textures"]))
        objects = []
        for index, thing in enumerate(state["objects"]):
            textured = textured or bool(thing["texture"])
            objects.append(dict(mesh=state["meshes"][0], mesh_id="100", texture=thing["texture"] or "",
                                texture_id="200" if thing["texture"] else None, material_id=f"{seq}00{index}"))
        add("live", picture, live_meshes=state["meshes"], live_textures=state["textures"], live_objects=objects)
        ack(picture, "applied")
        path = directory / f"draw-1-{seq}.png"
        path.write_bytes(encode_png(render(state)))
        add("draw", picture, png=str(path))
        ack(picture, "submitted")
        add("ready", picture, png=str(path))
        if seq < len(states):
            add("invalidated", picture, reason="replacement", next_seq=seq + 1)
    if leg not in FAILURES:
        last = dict(key, seq=len(states))
        add("end_read", last, process_frame=9)
        add("invalidated", last, reason="end", process_frame=9)
    for ordinal, row in enumerate(rows, 1):
        row["ordinal"] = ordinal
    if mixed_row is not None:
        differs = directory / "waiting-differs-1-2.png"
        complete = directory / "waiting-complete-1-2.png"
        mixed_row.update(same=False, png=str(differs), complete_png=str(complete))
        differs.write_bytes(encode_png(render(dict(states[0], hud=list(MIXED_HUD)))))
        complete.write_bytes(encode_png(render(states[0])))
    count = len(states)
    report = dict(status="ok", streams=[dict(end_seen=True)], live=dict(acks_sent=dict.fromkeys(STAGES, count)))
    if leg in CACHE_LEGS:
        last = state_hashes(states[-1])
        store = payloads()
        report["cache"] = dict(memory_budget_bytes=CACHE_LEGS[leg], cache_budget_bytes=CACHE_LEGS[leg],
                               entries_after=len(last), bytes_after=sum(len(store[h]) for h in last))
        report["resources_summary"] = dict(evictions_disk=len(requests) - len(last))
    if leg in FAILURES:
        report = dict(status="replay-failure", failure=dict(
            seq=2, reason=FAILURES[leg].code, detail="GET " + failure_detail(leg)))
    (directory / "applied.json").write_text(json.dumps(report))
    for name, found in (("observations", rows), ("peer", peer_rows), ("requests", requests)):
        (directory / f"{name}.jsonl").write_text("".join(json.dumps(row) + "\n" for row in found))
    return rows, peer_rows, requests


# The first apply of a synthetic timer leg, in microseconds; its timer is over 3 s later.
APPLIED_US = 1_000_000


def synthetic_timer(leg, directory):
    """The files of one passing timer, lost-timeout, end-fetch or window leg, written into `directory`."""
    stream = vector_records("replay")[2]
    key = dict(generation=1, session_id="2" * 32, stream_id=stream)
    rows = [dict(event="policies", parameters_only=True, reject_resource_redirects=True,
                 replay_control=CONTROLS.get(leg, ""), observer_us=0)]
    peer_rows, requests = [], []

    def add(event, picture, us, **extra):
        rows.append(dict(picture, event=event, observer_us=us, **extra))

    def ack(picture, stage, us):
        add("ack_sent", picture, us, stage=stage)
        peer_rows.append(dict(event="ack", generation=1,
                              message=dict(stream_id=stream, seq=picture["seq"], stage=stage)))

    def fetch(picture, hash_name, us, status=200):
        add("fetched", picture, us, hash=hash_name, status=status, verified=status == 200)

    def fetch_row(hash_name, start_us, end_us):
        return dict(seq=2, hash=hash_name, source="http", start_us=start_us, end_us=end_us)

    def get(hash_name, status):
        requests.append(dict(method="GET", hash=hash_name, status=status, connection=2, held=False))

    def write(report):
        for ordinal, row in enumerate(rows, 1):
            row["ordinal"] = ordinal
        (directory / "applied.json").write_text(json.dumps(report))
        for name, found in (("observations", rows), ("peer", peer_rows), ("requests", requests)):
            (directory / f"{name}.jsonl").write_text("".join(json.dumps(row) + "\n" for row in found))
        return rows, peer_rows, requests, report

    if leg == "window":
        add("invalidated", {}, 1, reason="rigid3d-grant", detail="rigid3d", failed_seq=None)
        return write(dict(status="replay-failure", failure=dict(
            reason="rigid3d-grant", detail="rigid3d requires a live stream with credit window 1")))
    states = leg_states(leg)
    add("session", key, 1)

    def complete(seq, us):
        """From the live row to the ready row."""
        picture, state = dict(key, seq=seq), states[seq - 1]
        objects = [dict(mesh=state["meshes"][0], mesh_id=state["meshes"][0], texture=thing["texture"] or "",
                        texture_id="200" if thing["texture"] else None, material_id=f"{seq}00{index}")
                   for index, thing in enumerate(state["objects"])]
        add("live", picture, us, live_meshes=state["meshes"], live_textures=state["textures"], live_objects=objects)
        ack(picture, "applied", us)
        if seq == 2 and leg == "timer-draw-resume":
            add("draw_paused", picture, us)
            us = APPLIED_US + v1.QUIT_AFTER_US + 600_000
        path = directory / f"draw-1-{seq}.png"
        path.write_bytes(encode_png(render(state)))
        add("draw", picture, us, png=str(path))
        ack(picture, "submitted", us)
        add("ready", picture, us, png=str(path))

    def ended(generation_key, us):
        path = directory / f"ended-{generation_key['generation']}.png"
        path.write_bytes(encode_png([[(0, 0, 0)] * SIZE[0]] * SIZE[1]))
        add("ended_frame", generation_key, us, same=False, png=str(path))

    first, second = (dict(key, seq=seq) for seq in (1, 2))
    plate, = new_hashes(states)[0]
    wanted, = new_hashes(states)[1]
    add("accepted", first, 900_000)
    ack(first, "received", 900_000)
    add("waiting", first, 900_000, hashes=[plate])
    add("waiting_frame", first, 950_000, same=None)
    fetch(first, plate, APPLIED_US)
    get(plate, 200)
    complete(1, APPLIED_US)
    if leg == LOST_TIMEOUT:
        lost_us = APPLIED_US + 200_000
        ended_us = lost_us + v1.TIMER_CONNECT_TIMEOUT_US
        detail = v1.TIMER_REFUSED_DETAIL + "ws://127.0.0.1:1/replay (state 0, close code -1)"
        replaced = dict(key, generation=2, stream_id=f"{2:032x}")
        add("invalidated", first, lost_us, reason="disconnect")
        add("invalidated", replaced, ended_us, reason="live-connect-failed", detail=detail, failed_seq=None)
        ended(replaced, ended_us + 16_000)
        peer_rows.append(dict(event="unanswered", upgrades=[True]))
        return write(dict(
            status="replay-failure", streams=[dict(end_seen=False)],
            failure=dict(seq=None, reason="live-connect-failed", detail=detail),
            live=dict(loss_reconnects=[dict(lost_us=lost_us, opened_us=None, connect_attempts=1)]),
            transactions=[dict(seq=1, applied_us=APPLIED_US)]))
    add("invalidated", first, 1_200_000, reason="replacement", next_seq=2)
    add("accepted", second, 1_200_000)
    ack(second, "received", 1_200_000)
    add("waiting", second, 1_200_000, hashes=[wanted])
    for _ in range(MIN_WAITING_FRAMES):
        add("waiting_frame", second, 1_300_000, same=True)
    due = APPLIED_US + v1.QUIT_AFTER_US
    report = dict(status="ok", failure=None, streams=[dict(end_seen=False)], live={},
                  transactions=[dict(seq=1, applied_us=APPLIED_US)])

    def fail(reason, detail, us, picture, **extra):
        report.update(status="replay-failure", failure=dict(seq=2, reason=reason, detail=detail))
        add("invalidated", picture, us, reason="disconnect" if reason == "live-disconnected" else reason,
            detail=detail, failed_seq=2, **extra)

    if leg in TIMER_OK_LEGS:
        us = 1_400_000 if leg == "timer-draw-resume" else due + 600_000
        fetch(second, wanted, us)
        get(wanted, 200)
        report["fetches"] = [fetch_row(wanted, 1_200_000, us)]
        complete(2, us)
        add("invalidated", second, rows[-1]["observer_us"] + 16_000, reason="quit-after")
    elif leg == "timer-fetch-never":
        us = 1_200_000 + TIMER_FETCH_MS * 1000
        for _ in range(3):
            get(wanted, 503)
        fetch(second, wanted, us, None)
        report["fetches"] = [fetch_row(wanted, 1_200_000, us)]
        fail("resource-unavailable",
             f"GET {PREFIX}{wanted}: no complete response within {TIMER_FETCH_MS} ms", us, second)
        ended(key, us + 16_000)
    elif leg == "timer-draw-never":
        fetch(second, wanted, 1_400_000)
        get(wanted, 200)
        state = states[1]
        add("live", second, 1_400_000, live_meshes=state["meshes"], live_textures=state["textures"], live_objects=[])
        ack(second, "applied", 1_400_000)
        add("draw_paused", second, 1_400_000)
        fail("rigid3d-draw", TIMER_FAILURES[leg][1], due + v1.SUBMIT_TIMEOUT_US, second)
        ended(key, due + v1.SUBMIT_TIMEOUT_US + 16_000)
    else:
        requests.append(dict(method="GET", hash=wanted, status=None, connection=2, held=True))
        if leg == END_FETCH:
            add("end_read", second, 1_400_000)
            peer_rows.extend([dict(event="sent", label="seq-2"), dict(event="sent", label="end"),
                              dict(event="end_read"), dict(event="sent_close", code=1000)])
            add("invalidated", second, 1_500_000, reason="end")
            ended(key, 1_516_000)
            report.update(status="replay-failure", streams=[dict(end_seen=True, closed_by="host", close_code=1000)],
                          live=dict(loss_reconnects=[]),
                          failure=dict(seq=2, reason="live-disconnected", detail=END_FETCH_DETAIL))
        else:
            add("invalidated", second, 1_500_000, reason="disconnect")
            ended(key, 1_516_000)
            replaced = dict(key, generation=2, stream_id=f"{2:032x}")
            add("session", replaced, 1_600_000)
            report["live"] = dict(loss_reconnects=[dict(lost_us=1_500_000, opened_us=1_590_000)])
            fail("live-disconnected", TIMER_FAILURES[leg][1], due + 16_000, replaced)
    acks = [row["stage"] for row in rows if row["event"] == "ack_sent"]
    report["live"]["acks_sent"] = {stage: acks.count(stage) for stage in STAGES}
    return write(report)


def self_test_timer(temporary):
    """The quit timer, end-fetch, window and WebTransport legs."""
    made = {}
    for leg in (*TIMER_LEGS, LOST_TIMEOUT, END_FETCH, "window"):
        directory = temporary / leg
        directory.mkdir()
        made[leg] = (directory, *synthetic_timer(leg, directory))
        check(leg, directory)
    print("PASS: the timer, end-fetch and window checks accept correct rows and pictures")

    def altered(leg, label, message, change):
        directory, *original = made[leg]
        rows, peer_rows, requests, report = deepcopy(original)
        change(rows, peer_rows, requests, report)
        files = dict(observations=rows, peer=peer_rows, requests=requests)
        written = {name: (directory / f"{name}.jsonl").read_text() for name in files}
        applied = (directory / "applied.json").read_text()
        for name, found in files.items():
            (directory / f"{name}.jsonl").write_text("".join(json.dumps(row) + "\n" for row in found))
        (directory / "applied.json").write_text(json.dumps(report))
        try:
            rejected(lambda: check(leg, directory), message, f"{leg} {label}")
        finally:
            for name, text in written.items():
                (directory / f"{name}.jsonl").write_text(text)
            (directory / "applied.json").write_text(applied)

    def find(rows, event, seq=2):
        return next(row for row in rows if row["event"] == event and row.get("seq") == seq)

    def move(event, us, seq=2):
        return lambda rows, *_: find(rows, event, seq).update(observer_us=us)

    def failed(rows):
        return [row for row in rows if row["event"] == "invalidated"][-1]

    def get_row(**changed):
        return lambda rows, peer_rows, requests, report: report["fetches"][0].update(changed)

    def drop_frame(rows, *_):
        rows[:] = [row for row in rows if row["event"] != "ended_frame"]
        for ordinal, row in enumerate(rows, 1):
            row["ordinal"] = ordinal

    def no_get_row(rows, peer_rows, requests, report):
        report["fetches"] = []

    due = APPLIED_US + v1.QUIT_AFTER_US
    for leg in ("timer-fetch-mesh", "timer-fetch-texture"):
        altered(leg, "whose GET starts after the timer", "did not come before the timer", move("waiting", due + 1))
        altered(leg, "whose body comes before the timer", "did not come before the timer", move("fetched", due - 1))
        altered(leg, "that runs on after the picture settled", "did not end right after",
                lambda rows, *_: rows[-1].update(observer_us=rows[-1]["observer_us"] + v1.TIMER_LATE_US))
        altered(leg, "that fails", "unexpected result",
                lambda rows, peer_rows, requests, report: report.update(status="replay-failure", failure={}))
        altered(leg, "whose GET is issued after the timer", "not issued before the timer", get_row(start_us=due + 1))
        altered(leg, "without its fetch row", "not one fetch row", no_get_row)
    altered("timer-fetch-mesh", "that keeps the first mesh", "live meshes",
            lambda rows, *_: find(rows, "live").update(live_meshes=find(rows, "live", 1)["live_meshes"]))
    altered("timer-draw-resume", "drawn before the timer is over", "did not come before the timer",
            move("draw", due - 1))
    leg = "timer-fetch-never"
    altered(leg, "that ends ok", "expected resource-unavailable",
            lambda rows, peer_rows, requests, report: report.update(status="ok", failure=None))
    altered(leg, "that the timer's limit ended", "expected resource-unavailable",
            lambda rows, peer_rows, requests, report: report["failure"].update(
                detail=v1.TIMER_DETAIL + report["failure"]["detail"]))
    altered(leg, "without a retry", "not refused and retried",
            lambda rows, peer_rows, requests, report: requests.__delitem__(slice(2, None)))
    altered(leg, "that ends at the timer's limit", "not before the timer's own limit",
            lambda rows, *_: failed(rows).update(observer_us=due + TIMER_FETCH_MS * 1000))
    altered(leg, "whose GET starts after the timer", "did not start before the timer", move("waiting", due + 1))
    altered(leg, "whose GET is issued after the timer", "not issued before the timer", get_row(start_us=due + 1))
    altered(leg, "without its fetch row", "not one fetch row", no_get_row)
    got = made[leg][4]["fetches"][0]

    def later_deadline(rows, peer_rows, requests, report):
        end_us = got["start_us"] + 10_000_000
        report["fetches"][0].update(end_us=end_us)
        for row in (find(rows, "fetched"), failed(rows)):
            row.update(observer_us=end_us)

    altered(leg, "that ends 10 s after its GET", "not up to its first deadline", later_deadline)
    altered(leg, "that runs on after its GET failed", "not right after it",
            lambda rows, *_: failed(rows).update(observer_us=got["end_us"] + v1.TIMER_LATE_US + 1))
    leg = "timer-draw-never"
    altered(leg, "that ends at once", "not at the draw limit",
            lambda rows, *_: failed(rows).update(observer_us=due + 16_000))
    altered(leg, "paused after the timer", "not paused before the timer", move("draw_paused", due + 1))
    # State 0's 3D with state 1's HUD, saved although its row was never written.
    frame_path = made[leg][0] / "ended-1.png"
    blank = frame_path.read_bytes()
    mixed, later = (render(state) for state in leg_states(leg)[:2])
    for y in range(HUD_RECT[1], HUD_RECT[3]):
        mixed[y][HUD_RECT[0]:HUD_RECT[2]] = later[y][HUD_RECT[0]:HUD_RECT[2]]
    frame_path.write_bytes(encode_png(mixed))
    altered(leg, "with a mixed frame saved and no row", "saved frames differ from the rows'", drop_frame)
    frame_path.unlink()
    altered(leg, "without its frame after the failure", "no row for the frame after the end", drop_frame)
    frame_path.write_bytes(blank)
    leg = "timer-lost"
    altered(leg, "that ends ok", "expected live-disconnected",
            lambda rows, peer_rows, requests, report: report.update(status="ok", failure=None))
    altered(leg, "replaced after the timer", "not lost and replaced before the timer",
            lambda rows, peer_rows, requests, report:
            report["live"]["loss_reconnects"][0].update(opened_us=due + 1))

    def swap(rows, *_):
        at = next(i for i, row in enumerate(rows) if row["event"] == "ended_frame")
        rows[at - 1], rows[at] = rows[at], rows[at - 1]
        for ordinal, row in enumerate(rows, 1):
            row["ordinal"] = ordinal

    altered(leg, "with the frame row before the revocation", "no right run writes this ended_frame row", swap)

    # The frame moved behind the replacement's failure, as that connection's, with the file it names.
    directory, rows, peer_rows, requests, report = made[leg]
    lost_path, moved_path = (directory / f"ended-{generation}.png" for generation in (1, 2))
    blank = lost_path.read_bytes()
    lost_path.unlink()
    for same, data in ((False, blank), (True, (directory / "draw-1-1.png").read_bytes())):
        moved_path.write_bytes(data)
        frame = next(row for row in rows if row["event"] == "ended_frame")
        moved = dict(frame, generation=2, stream_id=f"{2:032x}", same=same, png=str(moved_path))
        label = f"with a frame of the replacement, same {same}"

        def move_frame(found, *_, moved=moved, session=True):
            found[:] = [row for row in found if row["event"] != "ended_frame"
                        and (session or (row["event"], row.get("generation")) != ("session", 2))] + [dict(moved)]
            for ordinal, row in enumerate(found, 1):
                row["ordinal"] = ordinal

        altered(leg, f"{label}, behind its failure", "no right run writes this ended_frame row", move_frame)
        altered(leg, f"{label}, and no session", "not one session of the replacement",
                partial(move_frame, session=False))
        found = deepcopy(rows)
        move_frame(found)
        # Without the row order check, which refuses the same history first.
        rejected(lambda: check_timer_failure(leg, directory, found, peer_rows, requests, report),
                 "read back after the replacement's session", f"{leg} {label}, after its session")
    moved_path.unlink()

    def no_session(found, *_):
        found[:] = [row for row in found if row["event"] != "ended_frame"
                    and (row["event"], row.get("generation")) != ("session", 2)]
        for ordinal, row in enumerate(found, 1):
            row["ordinal"] = ordinal

    altered(leg, "with no session of the replacement and no frame", "not one session of the replacement",
            no_session)
    lost_path.write_bytes(blank)
    rows = made[leg][1]
    v1.check_row_pictures(rows, version=2)
    rejected(lambda: v1.check_row_pictures(rows, version=1), "no right run writes this ended_frame row",
             "a version 1 history with a frame row before a session")
    frame = next(row for row in rows if row["event"] == "ended_frame")
    at = rows.index(frame)
    rejected(lambda: v1.check_row_pictures(rows[:at + 1] + [dict(frame)] + rows[at + 1:], version=2),
             "no right run writes this ended_frame row", "a second frame row before a session")
    leg = LOST_TIMEOUT

    def loss(**changed):
        return lambda rows, peer_rows, requests, report: report["live"]["loss_reconnects"][0].update(changed)

    unanswered = "of an unanswered connect"
    altered(leg, "that ends ok", unanswered,
            lambda rows, peer_rows, requests, report: report.update(status="ok", failure=None))
    altered(leg, "that does not name the timer", unanswered,
            lambda rows, peer_rows, requests, report: report["failure"].update(
                detail=report["failure"]["detail"].removeprefix("the quit timer had ended the session; ")))
    altered(leg, "of a refused connect", unanswered,
            lambda rows, peer_rows, requests, report: report["failure"].update(
                detail=report["failure"]["detail"].replace("(state 0, ", "(state 3, ")))
    altered(leg, "that was retried", "not one unanswered replacement", loss(connect_attempts=2))
    altered(leg, "whose replacement opened", "not one unanswered replacement", loss(opened_us=due))
    altered(leg, "lost after the timer", "not lost between", loss(lost_us=due + 1))
    altered(leg, "that ends when the timer is over", "not at the connect timeout",
            lambda rows, *_: failed(rows).update(observer_us=due + 16_000))
    altered(leg, "that runs on past the connect timeout", "not at the connect timeout",
            lambda rows, *_: failed(rows).update(observer_us=failed(rows)["observer_us"] + v1.TIMER_LATE_US + 1))

    def other_generation(rows, *_):
        row = next(row for row in rows if row["event"] == "ended_frame")
        other = Path(row["png"]).with_name("ended-1.png")
        other.write_bytes(Path(row["png"]).read_bytes())  # A good picture under the wrong name.
        row["png"] = str(other)

    altered(leg, "whose frame file belongs to another generation", "unexpected frames after the end",
            other_generation)
    (made[leg][0] / "ended-1.png").unlink()

    # The timeout, or its frame, given to the lost connection. The rows end with the lost connection's
    # revocation, the replacement's timeout and the frame.
    lost_frame_path, timeout_frame_path = (made[leg][0] / f"ended-{generation}.png" for generation in (1, 2))
    timeout_frame_path.rename(lost_frame_path)

    def tail(build):
        def change(rows, *_):
            session = rows[1]
            rows[-3:] = build(session, *rows[-3:])
            for ordinal, row in enumerate(rows, 1):
                row["ordinal"] = ordinal

        return change

    def closing_frame(lost, frame):
        return dict(frame, generation=1, stream_id=lost["stream_id"], png=str(lost_frame_path),
                    observer_us=lost["observer_us"])

    for name, stream in (("kept", {}), ("empty", dict(stream_id=""))):
        altered(leg, f"that gives the timeout and its frame to the lost connection, stream ID {name}",
                "wrong invalidations", tail(lambda session, lost, timeout, frame, stream=stream: [
                    lost, dict(timeout, generation=1, **stream),
                    dict(frame, generation=1, png=str(lost_frame_path), **stream)]))
    altered(leg, "with the frame at closing and the lost connection's timeout", "wrong invalidations",
            tail(lambda session, lost, timeout, frame: [
                lost, closing_frame(lost, frame), dict(timeout, generation=1)]))
    altered(leg, "with a session of the unanswered replacement", "a session on the unanswered replacement",
            tail(lambda session, lost, timeout, frame: [
                lost, closing_frame(lost, frame),
                dict(session, generation=2, stream_id=timeout["stream_id"], observer_us=lost["observer_us"]),
                timeout]))
    lost_frame_path.rename(timeout_frame_path)
    rows = made[leg][1]
    frame = "ended_frame row of generation 2 without its session"
    rejected(lambda: v1.check_row_pictures(rows, version=1), "with nothing held",
             "a version 1 history with a frame row of a connection without a session")
    rejected(lambda: v1.check_row_pictures(rows[:-2] + [rows[-1], rows[-2]], version=2), frame,
             "a frame row of a connection without a session before its failure")
    rejected(lambda: v1.check_row_pictures(rows[:-1] + [dict(rows[-1], generation=3)], version=2),
             "with nothing held", "a frame row of another connection")
    directory = made[leg][0]
    lost_frame = dict(rows[-1], generation=1, stream_id=rows[1]["stream_id"], png=str(directory / "ended-1.png"))
    rejected(lambda: v1.check_row_pictures(rows[:-1] + [lost_frame], version=2), "with nothing held",
             "a frame of the lost connection after the replacement's failure")
    # The same frame while the lost connection was still closing: before the replacement fails.
    closing = [dict(row, ordinal=ordinal) for ordinal, row in enumerate([*rows[:-2], lost_frame, rows[-2]], 1)]
    (directory / "ended-2.png").rename(directory / "ended-1.png")
    (directory / "observations.jsonl").write_text("".join(json.dumps(row) + "\n" for row in closing))
    check(leg, directory)
    print("PASS: accepts the frame read back while the lost connection was still closing")
    # A new session drops the picture to compare with, so no row can follow it.
    directory, rows = made["timer-lost"][0], deepcopy(made["timer-lost"][1])
    drop_frame(rows)
    (directory / "ended-1.png").unlink()
    (directory / "observations.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
    check("timer-lost", directory)
    print("PASS: accepts a timer-lost without a frame after the failure")
    altered(END_FETCH, "with another failure text", "unexpected result",
            lambda rows, peer_rows, requests, report: report["failure"].update(detail="closed"))
    altered(END_FETCH, "that closed after the fetch", "did not close with the fetch outstanding",
            lambda rows, peer_rows, *_: peer_rows.append(dict(event="sent", label="late")))
    altered(END_FETCH, "that draws the second picture", "second picture has rows",
            lambda rows, *_: rows.insert(-2, dict(find(rows, "end_read"), event="draw")) or
            [row.update(ordinal=i) for i, row in enumerate(rows, 1)])
    def later_session(rows, *_):
        rows.append(dict(rows[1], generation=2, stream_id=f"{2:032x}", observer_us=rows[-1]["observer_us"],
                         ordinal=len(rows) + 1))

    for leg in (END_FETCH, "timer-fetch-never", "timer-draw-never"):
        altered(leg, "with a session after its frame", "no right run writes this ended_frame row", later_session)
    altered("window", "with a frame read back", "with nothing held",
            lambda rows, *_: rows.append(dict(event="ended_frame", generation=1, ordinal=len(rows) + 1)))
    altered("window", "that is acknowledged", "acknowledged or fetched",
            lambda rows, peer_rows, *_: peer_rows.append(dict(event="ack")))
    altered("window", "refused for another reason", "unexpected failure",
            lambda rows, peer_rows, requests, report: report["failure"].update(detail="other"))

    # The WebTransport leg is judged by version 1's destination check, with its rigid3d profile.
    path = Path(__file__).with_name("replay-destination-peer.py")
    spec = importlib.util.spec_from_file_location("replay_destination_peer", path)
    destination = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(destination)
    started = temporary / "startup-wt"
    started.mkdir()
    refusal = "[receiver] error: rigid3d requires a standalone loopback WebSocket URL; unset it\n"
    for label, code, connections, log in (
            ("", 2, [], refusal), ("that connects", 2, [{}], refusal),
            ("that starts", 3, [], refusal), ("refused for another reason", 2, [], "")):
        (started / "listener.json").write_text(json.dumps(dict(connections=connections)))
        (started / "exit-code.txt").write_text(f"{code}\n")
        (started / "godot.log").write_text(log)
        if not label:
            destination.check("wt", "rigid3d", started)
        else:
            rejected(lambda: destination.check("wt", "rigid3d", started), "did not see its expected result",
                     f"a WebTransport start {label}")


def rejected(checker, message, label):
    try:
        checker()
    except RuntimeError as error:
        require(message in str(error), f"{label}: wrong rejection: {error}")
    else:
        raise RuntimeError(f"self-test: the check accepted {label}")
    print(f"PASS: rejects {label}")


def self_test():
    states = scene_states("replay")
    with tempfile.TemporaryDirectory() as temporary:
        directories = {leg: Path(temporary) / leg for leg in ("replay", "hold", "mixed", *CACHE_LEGS)}
        data = {}
        for leg, directory in directories.items():
            directory.mkdir()
            data[leg] = synthetic(leg, directory)
            check(leg, directory)
        print("PASS: the replay, hold, mixed and cache budget checks accept correct rows and pictures")

        # A row only the row order check reads: the leg's check must run it.
        journal = directories["replay"] / "observations.jsonl"
        written = journal.read_text()
        rows = data["replay"][0]
        late = dict(next(row for row in rows if row["event"] == "session"), ordinal=len(rows) + 1)
        journal.write_text(written + json.dumps(late) + "\n")
        rejected(lambda: check("replay", directories["replay"]), "second or late session row",
                 "a second session row in a leg's journal")
        journal.write_text(written)

        for leg, budget in CACHE_LEGS.items():
            report = json.loads((directories[leg] / "applied.json").read_text())
            rejected(lambda: check_budgets(leg, dict(report, cache={})), "cache budgets were",
                     f"a {leg} run without its budgets")
            for block, field in (("cache", "entries_after"), ("cache", "bytes_after"),
                                 ("resources_summary", "evictions_disk")):
                altered = {**report, block: {**report[block], field: report[block][field] + 1}}
                rejected(lambda: check_budgets(leg, altered), f"expected {field}", f"a wrong {leg} {field}")
            rejected(lambda: check_requests([*data[leg][2], data[leg][2][-1]], states), "expected one GET",
                     f"a second GET under budgets of {budget} bytes")

        failed = Path(temporary) / "timeout"
        failed.mkdir()
        failed_rows, failed_peer, failed_requests = synthetic("timeout", failed)
        check("timeout", failed)
        report = json.loads((failed / "applied.json").read_text())

        def failure(label, message, rows=failed_rows, requests=failed_requests, report=report):
            rejected(lambda: check_failure("timeout", failed, rows, failed_peer, requests, report), message, label)

        late = next(row for row in failed_rows if row["event"] == "fetched" and row["seq"] == 2)
        failure("a failed GET without its row", "lacks its fetched row",
                rows=[row for row in failed_rows if row is not late])
        failure("a failed GET recorded with a status", "fetched rows",
                rows=[dict(row, status=200) if row is late else row for row in failed_rows])
        failure("a second GET for T after the timeout", "expected one GET",
                requests=[*failed_requests, dict(failed_requests[-1], connection=3)])
        applied = next(row for row in failed_rows if row.get("stage") == "applied")
        failure("an applied row for the failed picture", "wrong ACKs", rows=[*failed_rows, dict(applied, seq=2)])
        failure("another error code", "expected resource-unavailable",
                report=dict(report, failure=dict(report["failure"], reason="resource-invalid")))
        (failed / "godot.log").write_text(f"[receiver] error: {END_FRAME_LOST}\n")
        failure("a logged loss of the frame after the failure", "could not record the frame after the end")
        (failed / "godot.log").unlink()
        # The HUD of state 0 alone, on black: what clearing only the 3D world would leave.
        partial = [[(0, 0, 0)] * SIZE[0] for _ in range(SIZE[1])]
        for y in range(HUD_RECT[1], HUD_RECT[3]):
            partial[y][HUD_RECT[0]:HUD_RECT[2]] = [(0, 255, 0)] * (HUD_RECT[2] - HUD_RECT[0])
        (failed / "ended-1.png").write_bytes(encode_png(partial))
        failure("a differing frame after the failure", "shows part of a picture")
        (failed / "ended-1.png").unlink()
        failure("a failure without its frame row", "no row for the frame after the end",
                rows=[row for row in failed_rows if row["event"] != "ended_frame"])

        # A lost connection revokes the held picture, then fails with nothing held, and the frame
        # drawn after that is read back last.
        *before, ended = failed_rows
        named = before[-1]
        bare = {key: named[key] for key in ("generation", "session_id", "stream_id")}
        bare.update(event="invalidated", reason="disconnect", failed_seq=2, detail="connection lost")
        v1.check_row_pictures([*before, bare, ended], version=2)
        print("PASS: version 2's row order accepts the frame read back after a failure")

        def order(found, label, **version):
            rejected(lambda: v1.check_row_pictures(found, **version), "with nothing held", label)

        def frame_refused(found, label, message="no right run writes this ended_frame row", version=2):
            rejected(lambda: v1.check_row_pictures(found, version=version), message, label)

        # A held picture's revocation, as a lost connection or a prediction writes it.
        *earlier, revoked = before
        key = {name: bare[name] for name in ("generation", "session_id", "stream_id")}
        lost = dict(revoked, reason="disconnect")
        quit_after = dict(key, event="invalidated", reason="quit-after")
        predicted = dict(revoked, reason="prediction", failed_seq=2)
        resync = dict(key, event="resync_sent", failed_seq=2, reason="coding")
        for label, found in (("a failure of the connection", [*earlier, lost, ended, bare]),
                             ("the quit timer's revocation", [*earlier, lost, ended, quit_after]),
                             ("a resync request", [*earlier, predicted, resync, ended])):
            v1.check_row_pictures(found, version=2)
            print(f"PASS: version 2's row order accepts the frame beside {label}")

        frame_refused(failed_rows, "a held picture's failure and its frame in version 1", version=1)
        frame_refused([*failed_rows, ended], "the frame row twice")
        frame_refused([*earlier, lost, ended, bare, ended], "a second frame after the failure of the connection")
        frame_refused([*earlier, dict(lost, detail="connection lost"), ended, quit_after],
                      "a row after the frame of a connection that failed as lost")
        for reason in ("replacement", "quit-after", "prediction"):
            frame_refused([*earlier, dict(revoked, reason=reason), ended], f"a frame after a {reason} revocation")
        second = dict(key, generation=2, stream_id=f"{2:032x}")
        reopened = [*earlier, lost, dict(second, event="session"), dict(second, event="accepted", seq=1),
                    dict(second, event="invalidated", seq=1, reason="disconnect"), dict(second, event="ended_frame")]
        frame_refused(reopened, "a frame after a new session that settled no picture")
        # The receiver can write this one (check_row_pictures says when); no leg does.
        unrevoked = dict(ended, generation=2)
        frame_refused([*earlier, lost, unrevoked, dict(bare, generation=2)],
                      "a frame of a replacement before its session and its own revocation",
                      message="ended_frame row of generation 2 without its session")

        order([*before, bare, ended], "a row after a failure in version 1")
        order([*before, bare, ended, ended], "two frames after a failure", version=2)
        order([*before, bare, dict(bare)], "a second failure revocation", version=2)
        quit_row = {key: value for key, value in bare.items() if key != "detail"}
        order([*before, dict(quit_row, reason="quit-after"), ended], "a frame after the quit timer's revocation",
              version=2)

        rows, _, requests = data["replay"]
        texture = states[1]["textures"][0]
        twice = [*requests, next(row for row in requests if row["hash"] == texture)]
        rejected(lambda: check_requests(twice, states), "expected one GET", "a second GET for T")

        def history(found, message, label):
            rejected(lambda: check_history(found, states), message, label)

        # What a receiver that records no finished fetch leaves.
        history([row for row in rows if row["event"] != "fetched"], "wrong rows", "rows without any fetched row")
        first = next(row for row in rows if row["event"] == "fetched")
        history([*rows, dict(first, seq=3)], "wrong rows", "a fetched row for a cached payload")
        history([dict(row, headers={}) if row is first else row for row in rows],
                "other fields than its waiting row", "a fetched row with headers")
        history([dict(row, verified=False) if row is first else row for row in rows],
                "fetched rows", "an unverified payload in a shown picture")

        held_rows, held_peer, held_requests = data["hold"]
        copy = deepcopy(held_rows)
        waiting_frames(copy, 2)[5]["same"] = False
        rejected(lambda: check_hold(copy, held_peer, held_requests, states[:2]),
                 "waiting frames differ", "a differing waiting frame")

        copy = deepcopy(held_peer)
        release, = (row for row in copy if row["event"] == "release")
        release["seen_ordinal"] = next(row["ordinal"] for row in held_rows
                                       if row.get("seq") == 2 and row.get("stage") == "applied")
        rejected(lambda: check_release(held_rows, copy), "advanced before the release", "applied before the release")

        def altered(seq, change, message, label):
            copy = deepcopy(rows)
            change(next(row for row in copy if row["event"] == "live" and row["seq"] == seq))
            rejected(lambda: check_live(copy, states), message, label)

        def share(row):
            row["live_objects"][1]["material_id"] = row["live_objects"][0]["material_id"]

        def keep(row):
            row["live_textures"] = [texture]

        def rebuild(row):
            row["live_objects"][0]["texture_id"] = "201"

        altered(3, share, "share a material", "a shared material")
        altered(5, keep, "live meshes", "T still live at state 4")
        altered(4, rebuild, "not shared or kept", "a changed texture id for T")

        def picture(state, label, message, **wrong):
            pixels = png_pixels(encode_png(render(state, **wrong)), label)
            rejected(lambda: check_picture(pixels, states[1], label), message, label)

        picture(states[1], "a filled hole", "counted pixels differ", ignore_alpha=True)
        picture(states[1], "a flipped texture", "counted pixels differ", flip_v=True)
        picture(dict(states[1], hud=states[2]["hud"]), "the HUD of another state", "counted pixels differ")

        quitting = Path(temporary) / "quitting"
        quitting.mkdir()
        complete = render(states[-1])
        black = [[(0, 0, 0)] * SIZE[0] for _ in range(SIZE[1])]
        for name in ("complete.png", "quit-before.png"):
            (quitting / name).write_bytes(encode_png(complete))

        def quit_frames():
            v1.check_quit_frames(quitting, quitting / "complete.png")

        rejected(quit_frames, "no frame drawn after the quit request", "a quit with no frame after it")
        (quitting / "quit-after-1.png").write_bytes(encode_png(black))
        quit_frames()
        print("PASS: the quit check accepts the complete picture, then an empty one")
        # What disposing the HUD alone leaves: the 3D world.
        world = [list(row) for row in complete]
        for y in range(HUD_RECT[1], HUD_RECT[3]):
            world[y][HUD_RECT[0]:HUD_RECT[2]] = [(0, 0, 0)] * (HUD_RECT[2] - HUD_RECT[0])
        (quitting / "quit-after-1.png").write_bytes(encode_png(world))
        rejected(quit_frames, "yet not empty", "a world without its HUD after the quit request")
        (quitting / "quit-before.png").write_bytes(encode_png(world))
        rejected(quit_frames, "is not complete.png", "an incomplete picture before the quit request")

        # The wrong token goes through the real request handler.
        token = "a" * 64
        journal_path = Path(temporary) / "wrong-token.jsonl"
        client, server = socket.socketpair()
        with client, server, journal_path.open("x") as file:
            client.sendall(f"GET {PREFIX}{texture} HTTP/1.1\r\nAuthorization: Bearer {'b' * 64}\r\n\r\n"
                           .encode("ascii"))
            client.shutdown(socket.SHUT_WR)
            serve_resources(server, 2, payloads(), token, Journal(file))
            require(client.recv(4096).startswith(b"HTTP/1.1 401 "), "a wrong token did not get 401")
        journaled = journal_path.read_text()
        require(token not in journaled and "b" * 64 not in journaled, "the journal holds a token")
        rejected(lambda: check_requests(read_rows(journal_path), states), "refused or unexpected", "a wrong token")

        self_test_timer(Path(temporary))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("serve", "check", "self-test"))
    parser.add_argument("leg", nargs="?", choices=LEGS)
    parser.add_argument("directory", nargs="?", type=Path)
    args = parser.parse_args()
    if args.action == "self-test":
        self_test()
        return
    require(args.leg is not None and args.directory is not None, "serve and check need a leg and a directory")
    (serve if args.action == "serve" else check)(args.leg, args.directory.resolve())


if __name__ == "__main__":
    main()

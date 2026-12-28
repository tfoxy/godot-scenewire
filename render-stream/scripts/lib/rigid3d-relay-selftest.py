#!/usr/bin/env python3
"""Exercise the fixture relay with two loopback peers and bounded socket waits."""

from contextlib import contextmanager
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from types import SimpleNamespace


# Only ends a hung case, also on a loaded machine. A limit that a case is about, and one that a case
# expects to expire, is a number at its place.
TIMEOUT = 60
RELAY = Path(__file__).with_name("rigid3d-relay.py")
WAIT_SPEC = importlib.util.spec_from_file_location("rigid3d_wait", RELAY.with_name("rigid3d-wait.py"))
wait_helpers = importlib.util.module_from_spec(WAIT_SPEC)
WAIT_SPEC.loader.exec_module(wait_helpers)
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


def begin(name):
    """Name a case as it starts: a stopped suite has no other word of it."""
    print(f"case {name} started", flush=True)


def stop_suite(*_):
    """The run stops a suite at its limit: end and reap its relay, the only child it starts, and exit."""
    for pid in Path(f"/proc/self/task/{os.getpid()}/children").read_text().split():
        try:
            os.kill(int(pid), signal.SIGKILL)
            os.waitpid(int(pid), 0)
        except (ProcessLookupError, ChildProcessError):
            pass
    os._exit(124)


def run_case(directory, name, test, *args, failure=None, secret=None):
    begin(f"relay {name}")
    log = directory / f"relay-{name}.jsonl"
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(8)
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
            stdout, stderr = process.communicate(timeout=TIMEOUT)
            if secret is not None:
                assert secret not in stdout + stderr + log.read_text(), "relay wrote a secret"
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


TOKEN = "fixture-resource-token"
PLATE = "0a" * 32
TEXTURE = "1b" * 32


def get(digest, token=TOKEN):
    return (f"GET /resources/sha256/{digest} HTTP/1.1\r\nHost: localhost\r\n"
            f"Authorization: Bearer {token}\r\n\r\n").encode()


def reply(body, status="200 OK", *headers):
    lines = [f"HTTP/1.1 {status}", f"Content-Length: {len(body)}", *headers]
    return "\r\n".join(lines).encode() + b"\r\n\r\n" + body


def resource_rows(rows):
    """The rows beside the WebSocket's, without the two fields that vary."""
    return [{k: v for k, v in row.items() if k not in ("ordinal", "t_us")}
            for row in rows if row["event"] != "frame"]


def requested(digest):
    return {"event": "http-request", "method": "GET", "hash": digest}


def answered(digest, status=200):
    return {"event": "http-response", "hash": digest, "status": status}


@contextmanager
def websocket(peers):
    """The one WebSocket, its upgrade carrying a token the relay must not write."""
    request = REQUEST[:-2] + f"Authorization: Bearer {TOKEN}\r\n\r\n".encode()
    with socket.create_connection(("127.0.0.1", peers.port), TIMEOUT) as client:
        client.sendall(request)
        host, _ = peers.listener.accept()
        with host:
            host.settimeout(TIMEOUT)
            assert exact(host, len(request)) == request, "relay changed the upgrade"
            transfer(host, client, RESPONSE)
            yield client, host


def asking(peers):
    return socket.create_connection(("127.0.0.1", peers.port), TIMEOUT)


@contextmanager
def asked(peers, client, request):
    """Send a request and give the host's side of the connection the relay opens for it."""
    client.sendall(request)
    host, _ = peers.listener.accept()
    with host:
        host.settimeout(TIMEOUT)
        assert exact(host, len(request)) == request, "relay changed the request"
        yield host


def exchange(peers, client, request, answer):
    with asked(peers, client, request) as host:
        transfer(host, client, answer)
        ended(host)


def run_resources(directory, name, test, *args, failure=None):
    return run_case(directory, name, test, "--resources", *args, failure=failure, secret=TOKEN)


def pass_through(directory):
    plate = reply(b"plate-bytes\x00\xff")
    texture = reply(b"t" * 200000)

    def test(peers):
        with websocket(peers) as (client, host):
            # Connections are accepted in order, so an answer on the last one shows all three.
            with asking(peers) as first, asking(peers) as idle, asking(peers) as second:
                exchange(peers, first, get(PLATE), plate)
                transfer(host, client, transaction(1))
                exchange(peers, first, get(TEXTURE), texture)
                transfer(client, host, ack(1))
                exchange(peers, second, get(PLATE), plate)
                # One idle connection the receiver closes, the others the relay does.
                first.shutdown(socket.SHUT_WR)
                ended(first)
                transfer(host, client, transaction(2))
                client.close()
                host.close()
                ended(second)
                ended(idle)

    rows = run_resources(directory, "resources pass through", test)
    assert resource_rows(rows) == [
        requested(PLATE), answered(PLATE), requested(TEXTURE), answered(TEXTURE),
        requested(PLATE), answered(PLATE),
    ], resource_rows(rows)
    assert [row["side"] for row in rows if row.get("record") == "transaction"] == [
        "received", "forwarded"] * 2


def chunked_and_404(directory):
    chunked = (b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
               b"5;note=1\r\nfirst\r\n10\r\n" + b"x" * 16 + b"\r\n0\r\nX-Trailer: 1\r\n\r\n")
    missing = reply(b"not found", "404 Not Found", "Connection: close")

    def test(peers):
        with websocket(peers):
            with asking(peers) as client:
                with asked(peers, client, get(PLATE)) as host:
                    # The relay reads the answer whole before it passes any of it on.
                    host.sendall(chunked[:-2])
                    assert not select.select([client], [], [], 0.1)[0], "relay passed on a part"
                    host.sendall(chunked[-2:])
                    assert exact(client, len(chunked)) == chunked
                exchange(peers, client, get(TEXTURE), missing)
                ended(client)

    rows = run_resources(directory, "resources chunked and 404", test)
    assert resource_rows(rows) == [
        requested(PLATE), answered(PLATE), requested(TEXTURE), answered(TEXTURE, 404),
    ], resource_rows(rows)


def bad_answers(directory):
    whole = reply(b"texture-bytes")
    cases = (
        ("cut length", whole[:-1], "the host's answer was cut short"),
        ("cut chunks", b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nfirst\r\n",
         "the host's answer was cut short"),
        ("no length", b"HTTP/1.1 200 OK\r\n\r\nabc", "neither a length nor chunks"),
    )
    for name, answer, failure in cases:
        def test(peers, answer=answer):
            with websocket(peers):
                with asking(peers) as client:
                    with asked(peers, client, get(TEXTURE)) as host:
                        host.sendall(answer)
                        try:
                            host.shutdown(socket.SHUT_WR)
                        except OSError:
                            pass  # The relay may refuse an answer at its header and drop it.
                        assert client.recv(65536) == b"", "relay passed on a bad answer"

        rows = run_resources(directory, f"resources answer with {name}", test, failure=failure)
        assert resource_rows(rows) == [requested(TEXTURE)], resource_rows(rows)


def bad_requests(directory):
    path = f"GET /resources/sha256/{TEXTURE.upper()}?token={TOKEN} HTTP/1.1\r\n\r\n"
    cases = (
        ("path", path.encode(), "unexpected GET request"),
        ("method", f"POST /{TOKEN} HTTP/1.1\r\n\r\n".encode(), "unexpected POST request"),
        ("name", f"{TOKEN} / HTTP/1.1\r\n\r\n".encode(), "resource connection: unexpected request"),
        ("cut", get(TEXTURE)[:-2], "a request was cut short"),
        ("second", REQUEST, "a second WebSocket connection"),
    )
    for name, request, failure in cases:
        def test(peers, request=request, name=name):
            with websocket(peers):
                with asking(peers) as client:
                    client.sendall(request)
                    if name == "cut":
                        client.shutdown(socket.SHUT_WR)
                    ended(client)

        rows = run_resources(directory, f"resources bad request {name}", test, failure=failure)
        assert not resource_rows(rows), resource_rows(rows)


def logged(directory, name, event):
    """Wait for the relay to have written a row of this event."""
    log = directory / f"relay-{name}.jsonl"
    wait_helpers.wait_for(directory, lambda: any(
        row["event"] == event for row in wait_helpers.records(log)), TIMEOUT)


def quiet(sock, message):
    assert not select.select([sock], [], [], 0.2)[0], message


def held_row(event, point, **record):
    return {"event": event, "hash": TEXTURE, "point": point, **record}


def request_hold(directory):
    name = "resources hold of the request"
    release = directory / "release-request"
    host_log = directory / "host-request.jsonl"
    host_log.write_bytes(b'{"ordinal":1}\n{"ordinal":2}\n')
    texture = reply(b"texture-bytes")

    def test(peers):
        with websocket(peers) as (client, host):
            with asking(peers) as held, asking(peers) as other:
                held.sendall(get(TEXTURE))
                logged(directory, name, "hold")
                quiet(peers.listener, "the host was contacted before the release")
                exchange(peers, other, get(PLATE), reply(b"plate-bytes"))
                # Only the first request for the hash is held.
                exchange(peers, other, get(TEXTURE), texture)
                transfer(host, client, transaction(1))
                transfer(client, host, ack(1))
                quiet(held, "the held request was answered before the release")
                with host_log.open("ab") as rows:
                    rows.write(b'{"ordinal":3}\n{"ordinal":4')
                release.touch()
                server, _ = peers.listener.accept()
                with server:
                    server.settimeout(TIMEOUT)
                    assert exact(server, len(get(TEXTURE))) == get(TEXTURE)
                    transfer(server, held, texture)

    rows = run_resources(directory, name, test, "--hold", f"request:{TEXTURE}",
                         "--release-file", str(release), "--host-log", str(host_log))
    assert resource_rows(rows) == [
        requested(TEXTURE), held_row("hold", "request"), requested(PLATE), answered(PLATE),
        requested(TEXTURE), answered(TEXTURE),
        held_row("release", "request", host_ordinal=3), answered(TEXTURE),
    ], resource_rows(rows)


def response_hold(directory):
    name = "resources hold of the response"
    release = directory / "release-response"
    observations = directory / "observations-response"
    observations.mkdir()
    journal = observations / "observations.jsonl"
    journal.write_bytes(b'{"event":"waiting"}\n')
    driver_log = directory / "driver-response.jsonl"
    driver_log.write_bytes(b'{"ordinal":1}\n')
    complete = b'{"event":"waiting"}\n{"event":"waiting_frame"}\n'
    texture = reply(b"texture-bytes")

    def test(peers):
        with websocket(peers) as (client, host):
            with asking(peers) as held:
                with asked(peers, held, get(TEXTURE)) as server:
                    server.sendall(texture[:-1])
                    time.sleep(0.2)
                    assert '"hold"' not in (directory / f"relay-{name}.jsonl").read_text(), (
                        "the hold began before the host had answered")
                    server.sendall(texture[-1:])
                    logged(directory, name, "hold")
                    ended(server)
                quiet(held, "the answer reached the receiver before the release")
                transfer(host, client, transaction(1))
                transfer(client, host, ack(1))
                journal.write_bytes(complete + b'{"event":"waiting_frame"')
                with driver_log.open("ab") as rows:
                    rows.write(b'{"ordinal":2}\n{"ordinal":3')
                release.touch()
                assert exact(held, len(texture)) == texture

    rows = run_resources(directory, name, test, "--hold", f"response:{TEXTURE}",
                         "--release-file", str(release), "--observations", str(observations),
                         "--driver-log", str(driver_log))
    assert resource_rows(rows) == [
        requested(TEXTURE), held_row("hold", "response"),
        held_row("release", "response", journal_offset=len(complete), driver_ordinal=2),
        answered(TEXTURE),
    ], resource_rows(rows)


def hold_never_happened(directory):
    def test(peers):
        with websocket(peers):
            with asking(peers) as client:
                exchange(peers, client, get(PLATE), reply(b"plate-bytes"))

    rows = run_resources(directory, "resources hold never happened", test,
                         "--hold", f"request:{TEXTURE}", "--release-file",
                         str(directory / "release-never"), "--host-log", str(directory / "none"),
                         failure="the hold asked for never happened")
    assert resource_rows(rows) == [requested(PLATE), answered(PLATE)], resource_rows(rows)


def ends_during_hold(directory):
    name = "resources end during a hold"

    def test(peers):
        with asking(peers) as held:
            with websocket(peers):
                held.sendall(get(TEXTURE))
                logged(directory, name, "hold")

    rows = run_resources(directory, name, test, "--hold", f"request:{TEXTURE}",
                         "--release-file", str(directory / "release-ended"),
                         "--host-log", str(directory / "none"),
                         failure="the WebSocket ended during a hold")
    assert resource_rows(rows) == [requested(TEXTURE), held_row("hold", "request")], (
        resource_rows(rows))


def ends_after_a_release(directory):
    """The release's row is out and the request's thread is not yet past it when the
    WebSocket ends: that request is under way, not held."""
    module = load()
    # The peer is let go by the wait for it; this wait only ends a hang.
    module.END_SECONDS = TIMEOUT
    held, released, going, waited_for = (threading.Event() for _ in range(4))

    class Stopped(module.ResourceRelay):
        def note(self, event, **fields):
            super().note(event, **fields)
            if event == "hold":
                held.set()
            if event != "release":
                return
            peer = threading.current_thread()
            join = peer.join

            def waited(timeout=None):
                waited_for.set()
                going.set()
                join(timeout)

            peer.join = waited
            released.set()
            assert going.wait(TIMEOUT), "the peer was never let go"

    name = "end-after-release"
    release = directory / f"release-{name}"
    path = directory / f"relay-{name}.jsonl"
    answer = reply(b"texture-bytes")
    with socket.socket() as upstream, socket.socket() as listener, path.open("x") as log:
        for sock in (upstream, listener):
            sock.bind(("127.0.0.1", 0))
            sock.listen(4)
            sock.settimeout(TIMEOUT)
        relay = Stopped(SimpleNamespace(
            port=upstream.getsockname()[1], hold=("request", TEXTURE), release_file=release,
            host_log=directory / "none", cut_file=None, cut_wait=TIMEOUT, late_ack=None,
            fault=None, finish_file=None, start_file=None, tap=None), log)
        acceptor = threading.Thread(target=relay.accept, args=(listener,), daemon=True)
        acceptor.start()

        def serve():
            try:
                relay.serve_websocket()
                relay.stop_resources(listener, acceptor)
            finally:
                # A relay that did not wait for the peer has closed its journal by now.
                going.set()

        serving = threading.Thread(target=serve, daemon=True)
        serving.start()
        peers = SimpleNamespace(port=listener.getsockname()[1], listener=upstream)
        with asking(peers) as client:
            with websocket(peers):
                client.sendall(get(TEXTURE))
                assert held.wait(TIMEOUT), "no hold"
                release.touch()
                assert released.wait(TIMEOUT), "no release"
            with upstream.accept()[0] as host:
                host.settimeout(TIMEOUT)
                assert exact(host, len(get(TEXTURE))) == get(TEXTURE)
                host.sendall(answer)
                assert exact(client, len(answer)) == answer
            serving.join(TIMEOUT)
            assert not serving.is_alive(), "the relay did not end"
            assert relay.errors == [], relay.errors
            assert waited_for.is_set(), "the relay did not wait for the released request"
            ended(client)
    rows = rows_of(path)
    assert [row["event"] for row in rows] == [
        "http-request", "hold", "release", "http-response"], rows


def ends_unanswered(directory):
    def test(peers):
        with asking(peers) as client:
            with websocket(peers) as (receiver, upstream):
                client.sendall(get(TEXTURE))
                server, _ = peers.listener.accept()
                with server:
                    server.settimeout(TIMEOUT)
                    assert exact(server, len(get(TEXTURE))) == get(TEXTURE)
                    receiver.close()
                    upstream.close()
                    ended(client)

    rows = run_resources(directory, "resources end unanswered", test,
                         failure="a resource request was unanswered when the WebSocket ended")
    assert resource_rows(rows) == [requested(TEXTURE)], resource_rows(rows)


def refused_options(directory):
    request = ["--hold", f"request:{TEXTURE}", "--release-file", "release"]
    response = ["--hold", f"response:{TEXTURE}", "--release-file", "release"]
    host_log, driver_log = ["--host-log", "host"], ["--driver-log", "driver"]
    observations = ["--observations", "observations"]
    combined = "--resources cannot be combined with"
    cases = [
        (["--resources", "--fault", "drop:1"], combined),
        (["--resources", "--cut-file", "cut"], combined),
        (["--resources", "--late-ack", "end", *observations, "--finish-file", "finish",
          "--tap", "tap"], combined),
        ([*request, *host_log], "need --resources"),
        (["--release-file", "release"], "need --resources"),
        (driver_log, "need --resources"),
        (host_log, "need --resources"),
        (["--resources", "--hold", f"middle:{TEXTURE}", "--release-file", "release"],
         "invalid hold"),
        (["--resources", "--hold", "request:1b", "--release-file", "release", *host_log],
         "invalid hold"),
        (["--resources", "--hold", f"request:{TEXTURE}", *host_log],
         "a hold needs --release-file"),
        (["--resources", "--release-file", "release"], "--release-file needs --hold"),
        (["--resources", *request], "a request hold needs --host-log"),
        (["--resources", *response, *driver_log], "needs --observations and --driver-log"),
        (["--resources", *response, *observations], "needs --observations and --driver-log"),
        (["--resources", *driver_log], "--driver-log is only for a response hold"),
        (["--resources", *request, *host_log, *driver_log],
         "--driver-log is only for a response hold"),
        (["--resources", *response, *observations, *driver_log, *host_log],
         "--host-log is only for a request hold"),
    ]
    for index, (options, message) in enumerate(cases):
        log = directory / f"relay-refused-{index}.jsonl"
        result = subprocess.run(
            [sys.executable, "-B", str(RELAY), "--port", "1", "--out", str(log), *options],
            capture_output=True, text=True, timeout=TIMEOUT)
        assert result.returncode == 2 and message in result.stderr, (options, result.stderr)
        assert not log.exists() and not result.stdout, f"relay started with {options}"


def numbered_connections(directory):
    """The WebSocket is connection 1 with resource requests before and beside it."""
    def test(peers):
        with asking(peers) as early:
            exchange(peers, early, get(PLATE), reply(b"plate-bytes"))
            with websocket(peers) as (client, host):
                transfer(host, client, transaction(1))
                transfer(client, host, ack(1))
                exchange(peers, early, get(TEXTURE), reply(b"texture-bytes"))

    rows = run_resources(directory, "resources are not numbered connections", test)
    frames = [(row["side"], row["connection"]) for row in rows if row["event"] == "frame"]
    assert frames == [("received", 1), ("forwarded", 1)] * 2, frames
    # Whole rows are compared, so a connection number on a resource row would differ.
    assert resource_rows(rows) == [
        requested(PLATE), answered(PLATE), requested(TEXTURE), answered(TEXTURE),
    ], resource_rows(rows)


def reserved_before_the_close(directory):
    """A row still reserved when the journal closes is never written, and no later call raises."""
    module = load()
    path = directory / "relay-reserved-before-the-close.jsonl"
    wire = module.Frame(b"\x82\x04", b"", b"body")
    closed = []

    def close(relay):
        def send(data):
            relay.note("hold", hash=TEXTURE, point="request")  # behind the delivery under way
            relay.close_journal()
            closed.append(path.read_bytes())
        return send

    def fail(data):
        raise OSError("test send failure")

    near, far = socket.socketpair()
    with near, far, path.open("x") as log:
        relay = module.ResourceRelay(SimpleNamespace(), log)
        relay.connection = 1
        relay.forward(Tapped(near, send=close(relay)), wire, DOWN)
        assert exact(far, len(wire.wire)) == wire.wire
        rows = [json.loads(line) for line in closed[0].splitlines()]
        # Ordinal 1 is the delivery under way.
        assert [(row["event"], row["ordinal"]) for row in rows] == [("hold", 2)], rows
        try:
            relay.forward(Tapped(near, send=fail), wire, DOWN)
        except OSError as error:
            assert str(error) == "test send failure", error
        else:
            raise AssertionError("the send's failure was lost")
        relay.received(wire, UP)
        relay.discard(wire, UP)
        relay.truncated(UP, 1)
        relay.note("release", hash=TEXTURE, point="request")
        assert path.read_bytes() == closed[0], "a row was written after the close"
    # The relay closes the file when it ends, under a thread it gave up on too.
    relay.note("release", hash=TEXTURE, point="request")
    relay.discard(wire, UP)
    assert path.read_bytes() == closed[0]


@contextmanager
def started(directory, name, *args):
    """A relay that a case ends by itself: its process and its peers."""
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(8)
        listener.settimeout(TIMEOUT)
        process = subprocess.Popen(
            [sys.executable, "-B", str(RELAY), "--port", str(listener.getsockname()[1]),
             "--out", str(directory / f"relay-{name}.jsonl"), *args],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            assert select.select([process.stdout], [], [], TIMEOUT)[0], "relay port timeout"
            yield process, Peers(listener, int(process.stdout.readline()))
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=TIMEOUT)


def signalled(process):
    """SIGTERM, and the relay's own end by it."""
    process.send_signal(signal.SIGTERM)
    # 3 s: the relay writes its rows and ends in time. The runner sends KILL after 5 s.
    _, stderr = process.communicate(timeout=3)
    assert process.returncode == -signal.SIGTERM, (process.returncode, stderr)


def whole_rows(path):
    data = path.read_bytes()
    assert data.endswith(b"\n"), "the journal ends inside a row"
    return [json.loads(line) for line in data.splitlines()]


def terminated_during_hold(directory):
    name = "resources terminated during a hold"
    log = directory / f"relay-{name}.jsonl"
    with started(directory, name, "--resources", "--hold", f"request:{TEXTURE}", "--release-file",
                 str(directory / "release-terminated"), "--host-log", str(directory / "none")
                 ) as (process, peers):
        with websocket(peers) as (client, host):
            transfer(host, client, transaction(1))
            transfer(client, host, ack(1))
            with asking(peers) as held:
                held.sendall(get(TEXTURE))
                logged(directory, name, "hold")
                signalled(process)
    rows = whole_rows(log)
    assert [row["ordinal"] for row in rows] == list(range(1, len(rows) + 1)), rows
    assert resource_rows(rows) == [requested(TEXTURE), held_row("hold", "request")], (
        resource_rows(rows))


def terminated_behind_a_delivery(directory):
    """SIGTERM writes the resource rows behind a delivery under way."""
    name = "resources terminated behind a delivery"
    held = frame(2, b"x" * (16 << 20))  # more than the sockets buffer while nothing reads it
    with started(directory, name, "--resources") as (process, peers):
        with websocket(peers) as (client, host):
            host.sendall(held)
            assert select.select([client], [], [], TIMEOUT)[0], "relay did not begin the delivery"
            with asking(peers) as asker:
                # The answer arrives, so both of its rows are reserved.
                exchange(peers, asker, get(PLATE), reply(b"plate-bytes"))
                signalled(process)
    rows = whole_rows(directory / f"relay-{name}.jsonl")
    # Ordinal 2 is the delivery under way.
    assert [(row["event"], row["ordinal"]) for row in rows] == [
        ("frame", 1), ("http-request", 3), ("http-response", 4)], rows


RESOURCE_CASES = {
    "resources are not numbered connections": numbered_connections,
    "resources row reserved before the close": reserved_before_the_close,
    "resources terminated during a hold": terminated_during_hold,
    "resources terminated behind a delivery": terminated_behind_a_delivery,
    "resources hold never happened": hold_never_happened,
    "resources end during a hold": ends_during_hold,
    "resources end after a release": ends_after_a_release,
    "resources end with a request unanswered": ends_unanswered,
    "resources options refused": refused_options,
    "resources hold of the request": request_hold,
    "resources hold of the response": response_hold,
    "resources pass through": pass_through,
    "resources chunked answer and 404": chunked_and_404,
    "resources bad answers fail": bad_answers,
    "resources bad requests fail": bad_requests,
}


def load():
    spec = importlib.util.spec_from_file_location("rigid3d_relay", RELAY)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def cut_race(directory, mode="cut", target=1):
    module = load()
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
    # It was read before the marker was written, and dropped after it.
    read = next(row for row in after_ack if row.get("seq") == target + 1
                and row.get("side") == "received")
    dropped = [row for row in rows if row["event"] == "undelivered"]
    assert [(row["seq"], row["error"], row["connection"]) for row in dropped] == [
        (target + 1, "discarded", 1)], "the discarded transaction has no undelivered row"
    assert read["ordinal"] < cuts[0]["ordinal"] < dropped[0]["ordinal"]
    print(f"pass relay {label} excludes the next transaction")


def early_end(directory, second_watched):
    """A first connection that ends before its cut request leaves the second one alone."""
    module = load()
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
        relay = NotedRelay(SimpleNamespace(cut_file=cut_file, cut_wait=TIMEOUT, late_ack=None, fault=None), log)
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


class Tapped:
    """A relay-side socket whose reads and sends a case can watch, hold or fail."""

    def __init__(self, sock, send=None, read=None):
        self.sock = sock
        self.send = send
        self.read = read

    def sendall(self, data):
        if self.send:
            self.send(data)
        self.sock.sendall(data)

    def recv(self, count):
        chunk = self.sock.recv(count)
        if self.read:
            self.read(chunk)
        return chunk

    def __getattr__(self, name):
        return getattr(self.sock, name)


def failing(wire, error):
    def send(data):
        if data == wire:
            raise error()
    return send


def rows_of(log_path):
    rows = [json.loads(line) for line in log_path.read_text().splitlines()]
    assert all(row["failed_us"] >= row["t_us"] for row in rows if row["event"] == "undelivered"), rows
    assert [row["ordinal"] for row in rows] == list(range(1, len(rows) + 1)), rows
    return rows


@contextmanager
def journalled(directory, name, module, note=None, **args):
    """An in-process relay; note sees every event after the relay has taken it."""

    class NotedRelay(module.Relay):
        def note(self, event, **fields):
            super().note(event, **fields)
            if note:
                note(event, fields)

    log_path = directory / f"relay-{name}.jsonl"
    settings = dict(cut_file=None, cut_wait=TIMEOUT, late_ack=None, fault=None)
    with log_path.open("x") as log:
        yield NotedRelay(SimpleNamespace(**{**settings, **args}), log), log_path


@contextmanager
def bridged(relay, receiver=None, hosted=None):
    """One connection; receiver and hosted tap the relay's socket to that peer."""
    client, bridge_client = socket.socketpair()
    host, bridge_host = socket.socketpair()
    with client, bridge_client, host, bridge_host:
        for sock in (client, bridge_client, host, bridge_host):
            sock.settimeout(TIMEOUT)
        worker = threading.Thread(target=relay.bridge, daemon=True,
                                  args=(Tapped(bridge_client, **(receiver or {})),
                                        Tapped(bridge_host, **(hosted or {}))))
        worker.start()
        try:
            transfer(client, host, REQUEST)
            transfer(host, client, RESPONSE)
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


def close_both(client, host):
    """The receiver closes first, then the host; each sees the other's close."""
    client.shutdown(socket.SHUT_WR)
    ended(host)
    host.shutdown(socket.SHUT_WR)
    ended(client)


def outline(rows):
    return [(row["event"], row.get("direction"), row.get("side"), row.get("seq")) for row in rows]


UP = "receiver-to-host"
DOWN = "host-to-receiver"


def send_failure(directory):
    module = load()
    lost = transaction(2)
    for error in (ConnectionResetError, TimeoutError):
        reset = error is ConnectionResetError
        with journalled(directory, f"send-{error.__name__}", module) as (relay, log_path):
            with bridged(relay, receiver={"send": failing(lost, error)}) as (client, host):
                transfer(host, client, transaction(1))
                host.sendall(lost)
                ended(client)
                if reset:
                    # A reset half-closes; the other direction still drains.
                    transfer(client, host, ack(1))
                    client.shutdown(socket.SHUT_WR)
                ended(host)
        rows = rows_of(log_path)
        of_lost = [row for row in rows if row.get("seq") == 2]
        assert [row["event"] for row in of_lost] == ["frame", "undelivered"], of_lost
        row = of_lost[1]
        assert list(row) == ["ordinal", "t_us", "event", "direction", "opcode", "length", "sha256",
                             "record", "seq", "connection", "error", "failed_us"], list(row)
        assert (row["direction"], row["opcode"], row["length"], row["sha256"]) == (
            DOWN, 2, len(lost) - 2, hashlib.sha256(lost).hexdigest())
        assert row["error"] == error.__name__ and row["failed_us"] >= row["t_us"]
        assert bool(relay.errors) != reset, relay.errors
        assert sum(row.get("side") == "forwarded" for row in rows) == (2 if reset else 1)

    def refuse(_):
        raise BrokenPipeError()

    with journalled(directory, "send-relay-made", module) as (relay, log_path):
        try:
            relay.forward(SimpleNamespace(sendall=refuse), module.Frame(b"\x88\x02", b"", b"\x03\xe8"),
                          DOWN, relay_made=True)
        except BrokenPipeError:
            pass
    row, = rows_of(log_path)
    assert (row["event"], row["relay_made"], row["close_code"], "side" in row) == (
        "undelivered", True, 1000, False), row
    print("pass relay send failure is undelivered, not forwarded")


def stuck_send(directory, module, label, settings, direction):
    """One delivery stays in sendall while the other direction flows."""
    down = direction == DOWN
    held = transaction(2) if down else ack(1)
    entered, release = threading.Event(), threading.Event()

    def send(data):
        if data == held:
            entered.set()
            assert release.wait(TIMEOUT), "the case did not release the send"

    # With drop:2 the second acknowledgement cuts, and waits for a delivery under way.
    drop = settings.get("fault") == "drop:2"
    name = f"blocked-delivery-{label}-{'down' if down else 'up'}"
    tap = {"receiver" if down else "hosted": {"send": send}}
    with journalled(directory, name, module, **settings) as (relay, log_path):
        with bridged(relay, **tap) as (client, host):
            transfer(host, client, transaction(1))
            (host if down else client).sendall(held)
            assert entered.wait(TIMEOUT), "relay did not begin the delivery"
            # The other direction flows while this send is stuck.
            if down:
                transfer(client, host, ack(1))
                if not drop:
                    transfer(client, host, ack(2))
            else:
                transfer(host, client, transaction(2))
                transfer(host, client, transaction(3))
            waiting = outline(rows_of(log_path))
            assert len(waiting) == 3, f"rows were written past an unresolved delivery: {waiting}"
            release.set()
            assert exact(client if down else host, len(held)) == held
            if down and drop:
                transfer(client, host, ack(2))
                ended(host)
                ended(client)
            else:
                close_both(client, host)
    first, later = (DOWN, UP) if down else (UP, DOWN)
    expected = [("frame", DOWN, "received", 1), ("frame", DOWN, "forwarded", 1)]
    for direction_of, seq in ((first, 2 if down else 1), (later, 1 if down else 2), (later, 2 if down else 3)):
        expected += [("frame", direction_of, "received", seq), ("frame", direction_of, "forwarded", seq)]
    if down and drop:
        expected.append(("fault", None, None, None))
    rows = rows_of(log_path)
    assert outline(rows) == expected, outline(rows)
    slow = rows[3]
    # Its time is the delivery's start; sent_us is when sendall returned.
    assert slow["t_us"] <= rows[4]["t_us"] <= rows[5]["t_us"] <= slow["sent_us"], rows
    frames = [row for row in rows if row["event"] == "frame"]
    assert all(row["sent_us"] >= row["t_us"] for row in frames if row["side"] == "forwarded")
    assert all(("sent_us" in row) == (row["side"] == "forwarded") for row in frames)


def blocked_delivery(directory):
    module = load()
    modes = (("plain", {}), ("drop", {"fault": "drop:2"}),
             ("unrequested-cut", {"cut_file": directory / "blocked-delivery-never"}))
    for label, settings in modes:
        for direction in (DOWN, UP):
            stuck_send(directory, module, label, settings, direction)
    print("pass relay blocked delivery keeps order and does not block the other direction")


def cut_off(directory):
    module = load()
    short = frame(2, b"p" * 200, True)
    long = frame(2, b"p" * 70000, True)
    for part, wire, count in (("head", short, 1), ("length", short, 3), ("long-length", long, 7),
                              ("mask", short, 6), ("body", short, 20)):
        with journalled(directory, f"cut-off-{part}", module) as (relay, log_path):
            with bridged(relay) as (client, host):
                client.sendall(wire[:count])
                close_both(client, host)
        row, = rows_of(log_path)
        assert list(row) == ["ordinal", "t_us", "event", "direction", "bytes_read", "connection"], row
        assert (row["event"], row["direction"], row["bytes_read"], row["connection"]) == (
            "truncated", UP, count, 1), f"{part}: {row}"

    def reset(chunk):
        if not chunk:
            raise ConnectionResetError()

    with journalled(directory, "cut-off-reset", module) as (relay, log_path):
        with bridged(relay, receiver={"read": reset}) as (client, host):
            client.sendall(short[:20])
            close_both(client, host)
    row, = rows_of(log_path)
    assert (row["event"], row["bytes_read"]) == ("truncated", 20), row

    with journalled(directory, "closed-between-frames", module) as (relay, log_path):
        with bridged(relay) as (client, host):
            transfer(host, client, transaction(1))
            transfer(client, host, ack(1))
            close_both(client, host)
    assert [row["event"] for row in rows_of(log_path)] == ["frame"] * 4
    print("pass relay cut-off frames are truncated and a close between frames is not")


def private_frames(directory):
    module = load()
    secret = b"fixture-test-credential"
    hello = frame(1, b'{"type":"hello","credential":"' + secret + b'"}', True)
    for name, wire, tap in (("cut-off", hello[:-3], None),
                            ("undelivered", hello, failing(hello, ConnectionResetError))):
        with journalled(directory, f"private-{name}", module) as (relay, log_path):
            with bridged(relay, hosted={"send": tap}) as (client, host):
                client.sendall(wire)
                if tap:
                    ended(host)
                    host.shutdown(socket.SHUT_WR)
                    ended(client)
                else:
                    close_both(client, host)
            relay.discard(module.Frame(hello[:2], hello[2:6], hello[6:]), UP)
        text = log_path.read_text()
        assert secret.decode() not in text and "sha256" not in text, text
        assert [row["event"] for row in rows_of(log_path)] == ([] if tap else ["truncated"]), text
    print("pass relay cut-off and undelivered hellos write nothing private")


def cut_partial(directory):
    """The cut interrupts a transaction on its way down; the next connection is good."""
    module = load()
    cut_file = directory / "cut-partial"
    armed, read = threading.Event(), threading.Event()
    seen = bytearray()
    part = transaction(2)[:10]

    def watch(chunk):
        seen.extend(chunk)
        if len(seen) == len(RESPONSE) + len(transaction(1)) + len(part):
            read.set()

    def note(event, _):
        if event == "cut-armed":
            armed.set()

    with journalled(directory, "cut-partial", module, note=note, cut_file=cut_file) as (relay, log_path):
        with bridged(relay, hosted={"read": watch}) as (client, host):
            transfer(host, client, transaction(1))
            cut_file.touch()
            assert armed.wait(TIMEOUT), "relay did not arm the cut"
            host.sendall(part)
            assert read.wait(TIMEOUT), "relay did not read the partial frame"
            transfer(client, host, ack(1))
            ended(host)
            ended(client)
        with bridged(relay) as (client, host):
            transfer(host, client, transaction(1))
            transfer(client, host, ack(1))
            close_both(client, host)
    rows = rows_of(log_path)
    events = [row["event"] for row in rows]
    cut, = [row for row in rows if row["event"] == "cut"]
    row, = [row for row in rows if row["event"] == "truncated"]
    assert (row["direction"], row["bytes_read"], row["connection"]) == (DOWN, len(part), 1), row
    assert cut["ordinal"] < row["ordinal"], events
    assert [r["connection"] for r in rows if r["event"] == "frame"] == [1] * 4 + [2] * 4, rows
    print("pass relay partial transaction at the cut is truncated on the first connection")


def read_after_marker(directory):
    """A transaction read after the fault marker, before the sockets are shut."""
    module = load()
    read = threading.Event()
    late = transaction(2)
    peers = {}

    def note(event, fields):
        if event == "fault":
            peers["host"].sendall(late)
            assert read.wait(TIMEOUT), "relay did not read the late transaction"
        if fields.get("side") == "received" and fields.get("seq") == 2:
            read.set()

    with journalled(directory, "read-after-marker", module, note=note, fault="drop:1") as (relay, log_path):
        with bridged(relay) as (client, host):
            peers["host"] = host
            transfer(host, client, transaction(1))
            transfer(client, host, ack(1))
            ended(client)
            ended(host)
    rows = rows_of(log_path)
    fault, = [row for row in rows if row["event"] == "fault"]
    after = [row for row in rows if row["ordinal"] > fault["ordinal"]]
    assert outline(after) == [("frame", DOWN, "received", 2), ("undelivered", DOWN, None, 2)], rows
    assert (after[1]["error"], after[1]["connection"], relay.errors) == ("discarded", 1, []), after
    print("pass relay transaction read after the marker is undelivered")


def stopped_while_waiting(directory):
    """The relay stops while an acknowledgement waits for the transaction ahead of it."""
    module = load()
    cut_file = directory / "stopped-waiting"
    held = transaction(1)
    entered, release, read, armed = (threading.Event() for _ in range(4))

    def send(data):
        if data == held:
            entered.set()
            assert release.wait(TIMEOUT), "the case did not release the send"

    def note(event, fields):
        if event == "cut-armed":
            armed.set()
            # The cut wait starts when this returns: after the relay has read the acknowledgement,
            # however late the case sends it.
            assert read.wait(TIMEOUT), "relay did not read the acknowledgement"
        if fields.get("side") == "received" and fields.get("stage") == "submitted":
            read.set()

    with journalled(directory, "stopped-waiting", module, note=note, cut_file=cut_file,
                    cut_wait=1) as (relay, log_path):
        with bridged(relay, receiver={"send": send}) as (client, host):
            host.sendall(held)
            assert entered.wait(TIMEOUT), "relay did not begin the delivery"
            cut_file.touch()
            # Only an acknowledgement that cuts waits, so this one follows the arming.
            assert armed.wait(TIMEOUT), "relay did not arm the cut"
            client.sendall(ack(1))
            assert read.wait(TIMEOUT), "relay did not read the acknowledgement"
            host.settimeout(3)  # 3 s: the relay's cut wait of 1 s ends the connection in time.
            ended(host)
            release.set()
            ended(client)
    rows = rows_of(log_path)
    lost = [(row["direction"], row["error"]) for row in rows if row["event"] == "undelivered"]
    assert lost == [(DOWN, "BrokenPipeError"), (UP, "discarded")], rows
    assert relay.errors == ["no submitted acknowledgement arrived to cut after"], relay.errors
    print("pass relay acknowledgement waiting at the stop is undelivered")


def idle_wait(directory):
    """An idle cut is not made before the cut wait, both ends of it taken on the relay's own thread."""
    module = load()
    armed, stopped = [], []

    class Stops(list):
        def append(self, error):
            stopped.append(time.monotonic())
            super().append(error)

    def note(event, fields):
        if event == "cut-armed":
            armed.append(time.monotonic())  # the cut wait starts when this returns

    cut_file = directory / "idle-wait"
    with journalled(directory, "idle-wait", module, note=note, cut_file=cut_file, cut_wait=0.5) as (relay, _):
        relay.errors = Stops()
        with bridged(relay) as (client, host):
            transfer(host, client, transaction(1))
            cut_file.touch()
            ended(host)
            ended(client)
    assert relay.errors == ["no submitted acknowledgement arrived to cut after"], relay.errors
    waited = stopped[0] - armed[0]
    assert waited >= 0.5, f"relay cut mid-picture, {waited:.3f} s after arming"


def stray_filler(directory):
    module = load()
    filler = frame(1, b"R" * 8, True)
    with journalled(directory, "stray-filler", module, late_ack="end") as (relay, log_path):
        with bridged(relay) as (client, host):
            client.sendall(filler)
            ended(host)
            ended(client)
    rows = rows_of(log_path)
    assert outline(rows) == [("frame", UP, "received", None), ("undelivered", UP, None, None)], rows
    assert rows[1]["error"] == "discarded"
    assert relay.errors == ["filler arrived outside measured submit hold"]
    print("pass relay frame refused by the relay is undelivered")


def measured_prefix(directory):
    module = load()
    wire = ack(2)
    for more, ending in ((b"", EOFError), (wire[5:9], EOFError), (wire[5:9], ConnectionResetError)):
        chunks = [more] if more else []

        def recv(count):
            if chunks:
                return chunks.pop()
            if ending is ConnectionResetError:
                raise ConnectionResetError()
            return b""

        try:
            module.read_frame(SimpleNamespace(recv=recv), wire[:5])
        except ending as error:
            assert error.bytes_read == 5 + len(more), error.bytes_read
        else:
            raise AssertionError("a cut-off frame was returned")

    # The connection stops after the hold, so no read finishes the measured prefix.
    stopped = threading.Event()
    applied = frame(1, b'{"type":"ack","stage":"applied","stream_id":"test","seq":2}', True)
    with journalled(directory, "prefix-unfinished", module, late_ack="end") as (relay, log_path):
        def hold(client):
            assert stopped.wait(TIMEOUT), "relay did not stop"
            return wire[:3]

        relay.late_prefix = hold
        lost = transaction(1)
        with bridged(relay, receiver={"send": failing(lost, TimeoutError)}) as (client, host):
            transfer(client, host, applied)
            host.sendall(lost)
            ended(host)
            ended(client)
            stopped.set()
    row = rows_of(log_path)[-1]
    assert (row["event"], row.get("direction"), row.get("bytes_read")) == ("truncated", UP, 3), row
    print("pass relay cut-off measured prefix is counted")


def abandoned_hold(directory):
    """What a submit hold read past its filler is journalled when the relay gives up."""
    wire = ack(2)
    filler = frame(1, b"R" * 200, True)

    def closed(read, data):
        read.extend(data)
        raise EOFError("transport closed during pause")

    def whole(read, data):
        read.extend(data)
        return bytes(read)

    def queued(read, data):
        # The real read loop, with bytes still queued when the peer closes.
        chunks = [b"", data]
        sock = SimpleNamespace(recv=lambda _: chunks.pop(), settimeout=lambda _: None,
                               setsockopt=lambda *_: None)
        return real(sock, read)

    truncated = [("truncated", UP, None, None)]
    discarded = [("frame", UP, "received", 2), ("undelivered", UP, None, 2)]
    measured = [("submit_prefix", None, None, None)]
    for name, take, rest, error, expected in (
            ("closed", closed, wire[:5], EOFError, truncated),
            ("closed-queued", queued, wire[:5], EOFError, truncated),
            ("closed-in-filler", closed, b"", EOFError, truncated),
            ("no-end", whole, wire[:5], TimeoutError, measured + truncated),
            ("retry", whole, wire, RuntimeError, measured + discarded)):
        module = load()
        real, module.tcp_queues = module.kernel_prefix, lambda _: (1, 0)
        data = filler + rest if name != "closed-in-filler" else filler[:9]
        module.kernel_prefix = lambda sock, read, take=take, data=data: take(read, data)
        observations = directory / f"hold-{name}"
        observations.mkdir()
        (observations / "observations.jsonl").write_text(json.dumps(
            {"event": "submit_waiting", "seq": 2, "filler_frames": 1,
             "filler_wire_bytes": len(filler), "buffered": len(wire) - 6}) + "\n")
        with journalled(directory, f"hold-{name}", module, late_ack="end", observations=observations,
                        finish_file=observations / "finish") as (relay, log_path):
            relay.resumed = SimpleNamespace(wait=lambda _: False)
            try:
                relay.late_prefix(None)
            except error:
                pass
            else:
                raise AssertionError(f"{name}: the hold did not fail")
        rows = rows_of(log_path)
        assert outline(rows) == expected, f"{name}: {rows}"
        if expected[-1] == truncated[0]:
            assert rows[-1]["bytes_read"] == len(data) - (len(filler) if rest else 0), rows
    print("pass relay abandoned submit hold journals what it read")


def ended_by_signal(directory):
    """On SIGTERM the rows behind a delivery that is under way are written; its own is not."""
    held = frame(2, b"x" * (16 << 20))  # more than the sockets buffer while nothing reads it
    log = directory / "relay-ended-by-signal.jsonl"
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(TIMEOUT)
        process = subprocess.Popen(
            [sys.executable, "-B", str(RELAY), "--port", str(listener.getsockname()[1]), "--out", str(log)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            assert select.select([process.stdout], [], [], TIMEOUT)[0], "relay port timeout"
            with Peers(listener, int(process.stdout.readline())).connect() as (client, host):
                host.sendall(held)
                assert select.select([client], [], [], TIMEOUT)[0], "relay did not begin the delivery"
                # When the third arrives, the rows of the first two are resolved.
                for seq in (1, 2, 3):
                    transfer(client, host, ack(seq))
                process.send_signal(signal.SIGTERM)
                # 3 s: the relay writes its rows and ends in time. The runner sends KILL after 5 s.
                _, stderr = process.communicate(timeout=3)
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=TIMEOUT)
    assert process.returncode == -signal.SIGTERM, (process.returncode, stderr)
    rows = [json.loads(line) for line in log.read_text().splitlines()]
    assert outline(rows)[:5] == [("frame", DOWN, "received", None), ("frame", UP, "received", 1),
                                 ("frame", UP, "forwarded", 1), ("frame", UP, "received", 2),
                                 ("frame", UP, "forwarded", 2)], outline(rows)
    ordinals = [row["ordinal"] for row in rows]
    # Ordinal 2 is the delivery under way.
    assert ordinals[:5] == [1, 3, 4, 5, 6] and ordinals == sorted(set(ordinals)), ordinals
    print("pass relay SIGTERM writes the rows behind a delivery under way")


def cut_waits(directory):
    """The cut waits the relay takes from its command line: not given, and a fraction of a second."""
    module, waits = load(), []
    module.Relay.serve = lambda relay: waits.append(relay.args.cut_wait)
    argv, term = sys.argv, signal.getsignal(signal.SIGTERM)
    try:
        for index, given in enumerate(([], ["--cut-wait", "0.5"])):
            sys.argv = [str(RELAY), "--port", "1", "--out", str(directory / f"relay-cut-waits-{index}.jsonl"),
                        "--cut-file", str(directory / "never"), *given]
            module.main()
    finally:
        sys.argv = argv
        signal.signal(signal.SIGTERM, term)
    assert waits == [10, 0.5], f"cut waits {waits}"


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

    rows = run_case(directory, cut_name, cut, "--cut-file", str(cut_file), "--cut-wait", str(TIMEOUT))
    cuts = [i for i, row in enumerate(rows) if row["event"] == "cut"]
    assert len(cuts) == 1
    before = rows[cuts[0] - 1]
    assert (before.get("stage"), before.get("side"), before.get("seq")) == ("submitted", "forwarded", 1)
    frames = [(i > cuts[0], row["connection"]) for i, row in enumerate(rows) if row["event"] == "frame"]
    assert set(frames) == {(False, 1), (True, 2)}, "accepted connections are not numbered"
    print(f"pass relay {cut_name}")

    idle_file = directory / "cut-relay-idle"
    idle_name = "cut without a submitted fails"

    def idle(peers):
        with peers.connect() as (client, host):
            transfer(host, client, transaction(1))
            # 3 s: the relay's cut wait of 0.5 s ends the connection in time.
            host.settimeout(3)
            client.settimeout(3)
            idle_file.touch()
            ended(host)
            ended(client)

    rows = run_case(directory, idle_name, idle, "--cut-file", str(idle_file), "--cut-wait", "0.5",
                    failure="no submitted acknowledgement arrived to cut after")
    events = [row["event"] for row in rows]
    assert (events.count("cut-armed"), events.count("cut")) == (1, 0), events
    cut_waits(directory)
    idle_wait(directory)
    print(f"pass relay {idle_name}")
    begin("relay cut_race")
    cut_race(directory)
    begin("relay cut_race drop 1")
    cut_race(directory, "drop", 1)
    begin("relay cut_race drop 2")
    cut_race(directory, "drop", 2)
    begin("relay early_end True")
    early_end(directory, True)
    begin("relay early_end False")
    early_end(directory, False)
    begin("relay send_failure")
    send_failure(directory)
    begin("relay blocked_delivery")
    blocked_delivery(directory)
    begin("relay cut_off")
    cut_off(directory)
    begin("relay private_frames")
    private_frames(directory)
    begin("relay cut_partial")
    cut_partial(directory)
    begin("relay read_after_marker")
    read_after_marker(directory)
    begin("relay stopped_while_waiting")
    stopped_while_waiting(directory)
    begin("relay stray_filler")
    stray_filler(directory)
    begin("relay measured_prefix")
    measured_prefix(directory)
    begin("relay abandoned_hold")
    abandoned_hold(directory)
    begin("relay ended_by_signal")
    ended_by_signal(directory)
    for name, case in RESOURCE_CASES.items():
        begin(f"relay {name}")
        case(directory)
        print(f"pass relay {name}")
    print(f"{21 + len(RESOURCE_CASES)} relay cases passed")


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, stop_suite)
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

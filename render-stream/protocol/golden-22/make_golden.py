#!/usr/bin/env python3
"""Rebuild /22 recordings from frozen /19 and /21 inputs."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("flipbook_g19", HERE.parent / "golden-19/make_golden.py")
g = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = g
spec.loader.exec_module(g)


def recording(case, version):
    use_tween = case == "coexist"
    source = HERE.parent / ("golden-19/item-meta.rs19" if use_tween else "golden-21/one.rs21")
    data = source.read_bytes()
    records = g.g16.records(data, data[:8])
    session, session_blocks = g.unpack(records[0])
    tx, tx_blocks = g.unpack(records[2 if use_tween else 1])
    session["protocol"] = f"render-stream/{version}"
    blocks = session.pop("blocks")
    if use_tween:
        session["client_tweens"] = True
        session["loading_previews"] = {"page": 64, "region": 32}
    if case not in ("ungranted", "ungranted-time", "no-request", "record-below22"):
        session["client_flipbooks"] = False if case == "grant-false" else True
    session["blocks"] = blocks
    if case == "grant-order":
        session["client_flipbooks"] = session.pop("client_flipbooks")

    flipbook_id = "-9223372036854775808"
    frames = [[1, 0, 0, 16, 16], [2, 1.25, 2, 3, 4]]
    if version == 22:
        frames[0] += [0, 0, 16, 16]
        frames[1] += [-2.5, 5, 9, 12]
    begin = dict(op="begin", flipbook_id=flipbook_id, item=2, command=0, begin_us=100,
                 fps=12.5, loop=True, frames=frames)
    cancel = dict(op="cancel", flipbook_id=flipbook_id)
    if case == "too-many":
        begin["frames"] *= 33
    elif case == "no-frames":
        begin["frames"] = []
    elif case == "bad-rect":
        begin["frames"][1][3] = 0
    elif case == "bad-destination-size":
        begin["frames"][1][8] = -1
    elif case == "bad-destination-coordinate":
        begin["frames"][1][5] = 1e39
    elif case == "bad-tuple":
        del begin["frames"][1][5:]
    elif case == "fps-high":
        begin["fps"] = 121
    elif case == "fps-zero":
        begin["fps"] = 0
    elif case == "bad-id":
        begin["flipbook_id"] = "-0"
    elif case == "bad-loop":
        begin["loop"] = 1
    elif case == "future-begin":
        begin["begin_us"] = 1001
    elif case == "bad-op":
        begin["op"] = "replace"
    elif case == "missing-item":
        begin["item"] = 99
    elif case == "command-range":
        begin["command"] = 1
    elif case == "wrong-command":
        begin["item"] = 3
    elif case == "missing-texture":
        begin["frames"][1][0] = 99
    elif case == "full-capacity":
        begin["fps"] = 120
        begin["frames"] *= 32

    def stamp(transaction, time):
        fields = list(transaction.items())
        return dict(fields[:3] + [("t_us", time)] + fields[3:])

    def flipbook(transaction, events, time):
        return dict(type="flipbook", seq=transaction["seq"], frame=transaction["frame"],
                    t_us=time, events=events, blocks=[])

    first = flipbook(tx, [begin], 1000)
    if case == "mismatch":
        first["t_us"] = 999
    elif case == "unexpected-block":
        first["blocks"] = [{"name": "fps", "type": "f32", "count": 1}]
    elif case == "bad-cancel":
        first["events"].append(dict(cancel, item=2))
    elif case == "duplicate-id":
        first["events"].append(dict(begin, item=1))

    body = [g.pack(session, session_blocks)]
    if case == "ungranted-time":
        body.append(g.pack(stamp(tx, 1000), tx_blocks))
    elif case == "no-request":
        body.extend(records[1:-1])
    else:
        if case not in ("missing-time", "record-below22", "ungranted"):
            tx = stamp(tx, 1000)
        body.append(g.pack(first))
        if case == "duplicate-record":
            body.append(g.pack(first))
        elif case == "interposed":
            body.append(records[2])
        if use_tween:
            tween = g.tween([dict(op="cancel", tween_id="12")])
            tween["t_us"] = 1000
            body.extend([g.pack(tween), records[1]])
        if case != "orphan":
            body.append(g.pack(tx, tx_blocks))

    count = int(case != "orphan")
    if case in ("begin-cancel", "decreasing-time"):
        tx2 = copy.deepcopy(tx)
        tx2["seq"] = tx2["frame"] = 2
        tx2["t_us"] = 999 if case == "decreasing-time" else 2000
        body.extend([g.pack(flipbook(tx2, [cancel], tx2["t_us"])), g.pack(tx2, tx_blocks)])
        count += 1
    end = g.g16.end_record(body, count, count)
    return (b"GRSM" if version == 22 else b"GRSL") + b"\r\n\x1a\n" + b"".join(body) + end


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="check the tracked bytes")
    args = parser.parse_args()
    index = dict(schema="render-stream-22-golden-index/1", protocol="render-stream/22",
                 valid=[], invalid=[])

    def output(name, payload):
        path = HERE / name
        if args.check:
            if not path.is_file() or path.read_bytes() != payload:
                raise SystemExit(f"golden-22: {name} differs from the generated bytes")
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(payload)

    def write(case, error=None, version=22):
        kind = "invalid" if error else "valid"
        name = f"{'invalid/' if error else ''}{case}.rs{version}"
        payload = recording(case, version)
        output(name, payload)
        entry = dict(file=name, sha256=hashlib.sha256(payload).hexdigest())
        if error:
            entry.update(error=error, version=version)
        index[kind].append(entry)

    for case in ("begin-cancel", "coexist", "no-request", "full-capacity"):
        write(case)
    for code, cases in {
        "meta-schema": ("ungranted", "ungranted-time", "grant-false", "grant-order",
                        "bad-id", "bad-loop", "bad-op", "unexpected-block", "bad-cancel"),
        "flipbook-association": ("missing-time", "mismatch", "orphan", "duplicate-record", "interposed"),
        "flipbook-time": ("future-begin", "decreasing-time"),
        "flipbook-frames": ("too-many", "no-frames", "bad-tuple", "bad-rect",
                            "bad-destination-size", "bad-destination-coordinate"),
        "flipbook-fps": ("fps-high", "fps-zero"),
        "flipbook-target": ("missing-item", "command-range", "wrong-command"),
        "flipbook-texture": ("missing-texture",),
        "flipbook-id": ("duplicate-id",),
    }.items():
        for case in cases:
            write(case, code)
    write("record-below22", "meta-schema", 21)
    write("grant-below22", "meta-schema", 21)
    output("index.json", (json.dumps(index, indent=2) + "\n").encode())


if __name__ == "__main__":
    main()

"""Item metadata, client tween and flip-book records."""

from copy import deepcopy
import struct

from advisory_cases import preview, small_image_state
from case_builders import draw_oracle, draw_records
from predictor import make_record
import states_draw as draw
from wire import assemble, before, sha256


def item_meta(form, grant, strings_from, strings, rows):
    return dict(type="item_meta", form=form, grant=grant, strings_from=strings_from,
                strings=strings, items=rows, blocks=[]), []


def tween(seq, timestamp, events, values=(), poses=()):
    descriptors = [dict(name="tween_f32", type="f32", count=len(values))] if values else []
    blocks = [struct.pack(f"<{len(values)}f", *values)] if values else []
    return dict(type="tween", seq=seq, frame=seq, t_us=timestamp, events=events,
                poses=list(poses), blocks=descriptors), blocks


def stamp(record, timestamp):
    meta, blocks = record
    return before(meta, "encoding", {"t_us": timestamp}), blocks


def flipbook(seq, events, timestamp):
    return dict(type="flipbook", seq=seq, frame=seq, t_us=timestamp, events=events, blocks=[]), []


def flipbook_cases(suite):
    state = small_image_state()
    state["textures"][2] = dict(draw.texture(
        kind="image", version=1, hash=draw.HASH_A2, format="RGBA8",
        width=16, height=16, payload_bytes=len(draw.PAYLOAD_A2),
    ))
    state["items"][2] = deepcopy(state["items"][1])
    state["items"][2].update(draw_index=1, commands=[
        draw.add_texture_rect_region(1, False, True, [0.0, 0.0, 16.0, 16.0],
                                     [0.0, 0.0, 16.0, 16.0])
    ])
    state["canvases"][1]["items"] = [1, 2]

    def rows(case):
        coexist = case == "coexist"
        meta, blocks = draw_records([state], "e" * 32, "f" * 32)[0]
        meta["stream"].update(transport="websocket", connection=1, encoding="patch")
        meta["resources"].update(fetch="http", http_path="/resources/sha256/")
        if coexist:
            meta = before(meta, "blocks", {"client_tweens": True})
        meta = before(meta, "blocks", {"loading_previews": dict(page=16, region=16)})
        if case not in ("ungranted", "ungranted-time"):
            meta = before(meta, "blocks", {"client_flipbooks": case != "grant-false"})
        if case == "grant-order":
            meta["client_flipbooks"] = meta.pop("client_flipbooks")
        count = 3 if case == "begin-cancel" else 2 if case == "decreasing-time" else 1
        states = [state] * count
        txs = draw_records(states, "e" * 32, "f" * 32, fulls={1})[1:]
        result = [(meta, blocks)]
        if case == "ungranted-time":
            return result + [stamp(txs[0], 1000)], states
        identity = "-9223372036854775808"
        begin = dict(op="begin", flipbook_id=identity, item=2, command=0, begin_us=100,
                     fps=12.5, loop=True, frames=[
                         [1, 0, 0, 16, 16, 0, 0, 16, 16],
                         [2, 1.25, 2, 3, 4, -2.5, 5, 9, 12],
                     ])
        if case == "begin-cancel":
            begin["frames"][1][1] = 0.1
        cancel = dict(op="cancel", flipbook_id=identity)
        if case == "too-many":
            begin["frames"] *= 33
        elif case == "no-frames":
            begin["frames"] = []
        elif case == "bad-rect":
            begin["frames"][1][3] = 0
        elif case == "bad-destination-size":
            begin["frames"][1][8] = -1
        elif case == "bad-destination-coordinate":
            from states_draw import _RawFloat
            begin["frames"][1][5] = _RawFloat(1e39)
        elif case == "bad-tuple":
            del begin["frames"][1][5:]
        elif case == "missing-texture":
            begin["frames"][1][0] = 99
        elif case == "full-capacity":
            begin["fps"] = 120
            begin["frames"] *= 32
        else:
            begin.update({
                "fps-high": dict(fps=121), "fps-zero": dict(fps=0),
                "bad-id": dict(flipbook_id="-0"), "bad-loop": dict(loop=1),
                "future-begin": dict(begin_us=1001), "bad-op": dict(op="replace"),
                "missing-item": dict(item=99), "command-range": dict(command=1),
                "wrong-command": dict(item=1),
            }.get(case, {}))
        if case == "wrong-command":
            bad = deepcopy(state)
            bad["items"][1]["commands"] = draw.mini_state()["items"][1]["commands"]
            txs = draw_records([bad], "e" * 32, "f" * 32)[1:]
        first = flipbook(1, [begin], 999 if case == "mismatch" else 1000)
        if case == "unexpected-block":
            first[0]["blocks"] = [dict(name="fps", type="f32", count=1)]
        elif case == "bad-cancel":
            first[0]["events"].append(dict(cancel, item=2))
        elif case == "duplicate-id":
            first[0]["events"].append(dict(begin, item=1))
        result.append(first)
        if coexist:
            result += [
                tween(1, 1000, [dict(op="cancel", tween_id="12")]),
                item_meta("full", dict(fields=["class"], groups=[], meta_keys=["__proto__"]),
                          0, ["Node2D", "sentinel"], [[1, 0, 1], [2, 0, None]]),
            ]
        if case == "duplicate-record":
            result.append(first)
        elif case == "interposed":
            result.append(preview(draw.HASH_A1))
        if case != "orphan":
            result.append(txs[0] if case in ("missing-time", "ungranted") else stamp(txs[0], 1000))
        if case == "begin-cancel":
            result.extend([stamp(txs[1], 100000), flipbook(3, [cancel], 200000),
                           stamp(txs[2], 200000)])
        elif case == "decreasing-time":
            result.extend([flipbook(2, [cancel], 999), stamp(txs[1], 999)])
        return result, states

    for name, scenario in (("flipbook", "begin-cancel"), ("flipbook-coexist", "coexist"),
                           ("flipbook-capacity", "full-capacity")):
        records, states = rows(scenario)
        data, decoded = assemble(records)
        oracle = draw_oracle(states)
        transactions = oracle["transactions"]
        transactions[0]["t_us"] = 1000
        transactions[0]["flipbook"] = records[1][0]["events"]
        if scenario == "begin-cancel":
            transactions[1]["t_us"] = 100000
            transactions[2]["t_us"] = 200000
            transactions[2]["flipbook"] = records[-2][0]["events"]
        elif scenario == "coexist":
            transactions[0]["tween"] = dict(events=records[2][0]["events"], poses=[], values=[])
            transactions[0]["item_meta"] = dict(grant=records[3][0]["grant"],
                                                items={
                                                    1: {"class": "Node2D", "meta": {"__proto__": "sentinel"}},
                                                    2: {"class": "Node2D", "meta": {"__proto__": None}},
                                                })
        suite.valid(name, data, decoded, (name, oracle))
    for code, names in {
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
        for name in names:
            records, _ = rows(name)
            suite.invalid(f"flipbook-{name}", assemble(records, companions=False)[0], code)

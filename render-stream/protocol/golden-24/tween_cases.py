"""Standalone tween byte pins and transactions that exercise their association."""

import copy
import struct

from associated_cases import stamp
from case_builders import draw_oracle, draw_records
from predictor import make_record
import states_draw as draw
from wire import assemble, before, typed_block

POSE = [0, 0, 0, 1, 1, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1]
NODE_VALUES = [100, 200, *POSE]


def tween_meta():
    return {
        "type": "tween", "seq": 1, "frame": 10, "t_us": 102000,
        "events": [{"op": "begin", "tween_id": "-9223372036854775808", "item": 7,
                    "order": 1, "begin_us": 1000, "end_us": 1001000,
                    "steps": [{"property": "position", "start_us": 0, "duration_us": 1000000,
                               "trans": 0, "ease": 2, "from": None, "to": 0}]}],
        "poses": [{"item": 7, "kind": "node2d", "f": 2}],
        "blocks": [{"name": "tween_f32", "type": "f32", "count": 18}],
    }


def step(name='threshold', ty='float', component=None, at=0, to=1):
    return dict(param=name, type=ty, component=component, start_us=0,
                duration_us=1000000, trans=0, ease=2, **{'from': at, 'to': to})


def begin(steps=None):
    return dict(op='begin', tween_id='7001', material=1, order=1,
                begin_us=0, end_us=1000000, steps=steps or [step()])


def tween_meta_values(events, values=(), poses=None, seq=1):
    return dict(type="tween", seq=seq, frame=seq, t_us=0, events=events,
                poses=poses or [], blocks=[dict(name="tween_f32", type="f32", count=len(values))]
                if values else [])


def row(meta, values):
    return meta, [struct.pack(f"<{len(values)}f", *values)] if values else []


def standalone(suite):
    vectors = {}
    vectors['material-begin'] = (tween_meta_values([begin()], [1, 0]), [1, 0])
    vectors['material-component'] = (tween_meta_values([begin([step('offset', 'vector2', 1)])], [2, 5]), [2, 5])
    types = [step('v3', 'vector3', at=0, to=3), step('v4', 'vector4', at=6, to=10), step('tint', 'color', at=14, to=18)]
    values = [1, 2, 3, 4, 5, 6, 1, 2, 3, 4, 5, 6, 7, 8, 1, 1, 1, 1, 0, 0, 0, 0]
    vectors['material-types'] = (tween_meta_values([begin(types)], values), values)
    node = dict(op='begin', tween_id='8001', item=1, order=2, begin_us=0, end_us=1000000,
                steps=[dict(property='position', start_us=0, duration_us=1000000, trans=0, ease=2, **{'from': None, 'to': 0})])
    values = [100, 200] + [0, 0, 0, 1, 1, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1] + [1, 0]
    vectors['mixed'] = (tween_meta_values([begin([step(at=18, to=19)]), node], values, [dict(item=1, kind='node2d', f=2)]), values)
    cancel = tween_meta_values([dict(op='cancel', tween_id='7001')], seq=2)
    vectors['material-cancel'] = (cancel, [])
    vectors['invalidation-cancel'] = (copy.deepcopy(cancel), [])
    node = tween_meta()
    vectors["begin"] = (node, NODE_VALUES)
    pose = copy.deepcopy(node)
    pose.update(seq=2, frame=11, t_us=103000, events=[])
    pose["poses"][0]["f"] = 0
    pose["blocks"][0]["count"] = len(POSE)
    vectors["poses"] = (pose, POSE)
    cancel = dict(pose, poses=[], blocks=[], events=[
        dict(op="cancel", tween_id=node["events"][0]["tween_id"]),
    ])
    vectors["cancel-removed"] = (cancel, [])
    suite.index["records"] = []
    for name, (meta, values) in vectors.items():
        _, blocks = row(meta, values)
        data = make_record(draw.canonical_json(meta), blocks)
        suite.index["records"].append(
            suite.output(f"records/{name}.record", data) | dict(
                type="tween", association={k: meta[k] for k in ("seq", "frame", "t_us")},
                decoded=dict(meta=meta, blocks=[typed_block(d, b)
                             for d, b in zip(meta["blocks"], blocks, strict=True)]),
            )
        )
    return vectors


def stream(events, *, bad=None, second=None):
    states = [draw.mini_state() for _ in range(2 if second else 1)]
    session, *transactions = draw_records(states, "6" * 32, "8" * 32, live=True)
    meta, blocks = session
    if bad != "without-grant":
        meta = before(meta, "blocks", {"client_tweens": True})
    if bad == "client-key-order":
        viewports = meta.pop("viewports")
        meta = before(meta, "blocks", {"viewports": viewports})
    result = [(meta, blocks)]
    oracle = draw_oracle(states)
    for index, (tx, event) in enumerate(zip(transactions, [events, second]), 1):
        event_meta, floats = event
        timestamp = 102000 + (index - 1) * 1000
        expected = oracle["transactions"][index - 1]
        expected["t_us"] = timestamp
        expected["tween"] = dict(events=event_meta["events"], poses=event_meta["poses"], values=floats)
        if bad != "missing-time":
            tx = stamp(tx, timestamp)
        if any("material" in e for e in events[0]["events"]):
            tx_meta, tx_blocks = tx
            shader = dict(id=1, origin="created", status="ok", reason=None, version=1,
                          mode="canvas_item", source="payload", hash=draw.HASH_SHADER2_V1,
                          payload_bytes=len(draw.SHADER2_TINT_PAYLOAD_V1), builtin=None,
                          uses=[], default_textures=[])
            definitions = [
                ("offset", "vector2", [1, 2]), ("threshold", "float", [1]),
                ("tint", "color", [1, 1, 1, 1]), ("v3", "vector3", [1, 2, 3]),
                ("v4", "vector4", [1, 2, 3, 4]),
            ] if index == 1 else []
            params, values = [], []
            for name, kind, value in definitions:
                if name == "threshold":
                    if bad == "param-missing":
                        name = "threshold_absent"
                    if bad == "param-type-mismatch":
                        kind = "int"
                params.append(dict(name=name, type=kind, n=1, tex=None, f=len(values)))
                values.extend(value)
            material = dict(id=1, origin="created", status="ok", reason=None,
                            version=index, shader=None if bad == "material-unsupported" else 1,
                            params=params)
            tx_meta.update(shaders=[shader], materials=[material] if bad != "material-missing" else [])
            if bad == "material-missing":
                values = []
            lane = next(i for i, d in enumerate(tx_meta["blocks"]) if d["name"] == "param_f64")
            tx_meta["blocks"][lane]["count"] = len(values)
            tx_blocks[lane] = struct.pack(f"<{len(values)}d", *values)
            state = expected["state"]
            state.update(shaders=[shader], materials=[
                material | {"params": [
                    draw._resolved_param(param | {"floats": value})
                    for param, (_, _, value) in zip(params, definitions, strict=True)
                ]}
            ])
        if bad != "missing-time":
            event_meta = dict(event_meta, seq=index,
                              frame=index if bad != "mismatch-frame" else 9,
                              t_us=timestamp)
            result.append(row(event_meta, floats))
        result.append(tx)
    return result, oracle


def tween_cases(suite):
    vectors = standalone(suite)
    for name, events, second in (
        ("mixed-tweens", vectors["mixed"], None),
        ("tween-cancel", vectors["material-begin"], vectors["invalidation-cancel"]),
    ):
        rows, oracle = stream(events, second=second)
        data, decoded = assemble(rows)
        suite.valid(name, data, decoded, (name, oracle))

    def invalid(name, code, meta, values, bad=None):
        rows, _ = stream((meta, values), bad=bad)
        suite.invalid(f"tween-{name}", assemble(rows, companions=False)[0], code)

    mutations = [
        ("unknown-key", "meta-schema", lambda m: m.update(extra=1)),
        ("unknown-property", "meta-schema", lambda m: m["events"][0]["steps"][0].update(property="global_position")),
        ("bad-id", "meta-schema", lambda m: m["events"][0].update(tween_id="-0")),
        ("bad-easing", "meta-schema", lambda m: m["events"][0]["steps"][0].update(ease=4)),
        ("wrong-offset", "tween-offset", lambda m: m["events"][0]["steps"][0].update(to=1)),
        ("wrong-count", "tween-offset", lambda m: m["blocks"][0].update(count=19)),
        ("empty-steps", "tween-entry", lambda m: m["events"][0].update(steps=[])),
        ("wrong-end", "tween-entry", lambda m: m["events"][0].update(end_us=1001001)),
        ("missing-pose", "tween-entry", lambda m: m.update(poses=[])),
        ("future-start", "tween-time", lambda m: m["events"][0].update(begin_us=102001, end_us=1102001)),
        ("mismatch-frame", "tween-association", lambda m: m.update(frame=9)),
    ]
    for name, code, mutate in mutations:
        meta = copy.deepcopy(vectors["begin"][0])
        meta["events"][0]["item"] = meta["poses"][0]["item"] = 1
        mutate(meta)
        values = NODE_VALUES
        if name == "empty-steps":
            values = POSE
            meta["poses"][0]["f"] = 0
            meta["blocks"][0]["count"] = 16
        elif name == "missing-pose":
            values = NODE_VALUES[:2]
            meta["blocks"][0]["count"] = 2
        invalid(name, code, meta, values, name)
    for name, code in (
        ("without-grant", "meta-schema"), ("client-key-order", "meta-schema"),
        ("missing-time", "tween-association"),
    ):
        invalid(name, code, meta, NODE_VALUES, name)

    mutations = [
        ('item-and-material', 'meta-schema', lambda m: m['events'][0].update(item=1)),
        ('bad-type', 'meta-schema', lambda m: m['events'][0]['steps'][0].update(type='int')),
        ('component-on-float', 'meta-schema', lambda m: m['events'][0]['steps'][0].update(component=0)),
        ('component-range', 'meta-schema', lambda m: m['events'][0]['steps'][0].update(type='vector2', component=2)),
        ('material-wrong-offset', 'tween-offset', lambda m: m['events'][0]['steps'][0].update(to=2)),
        ('material-wrong-count', 'tween-offset', lambda m: m['blocks'][0].update(count=3)),
        ('material-nonfinite', 'tween-offset', lambda m: None),
    ]
    for name, code, mutate in mutations:
        meta, values = copy.deepcopy(vectors["material-begin"])
        mutate(meta)
        invalid(name, code, meta, [float("inf"), 0] if name == "material-nonfinite" else values, name)
    for name in ("material-missing", "param-missing", "param-type-mismatch",
                 "inconsistent-param-types", "material-unsupported"):
        meta, values = copy.deepcopy(vectors["material-begin"])
        if name == "inconsistent-param-types":
            meta["events"][0]["steps"].append(step("threshold", "vector2", at=2, to=4))
            meta["blocks"][0]["count"] = 6
            values += [1, 2, 3, 4]
        invalid(name, "tween-entry", meta, values, name)

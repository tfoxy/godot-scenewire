"""Current-schema golden record assembly and decoded companions."""

import hashlib
import json
import math
import struct

import predictor
from states_draw import canonical_json

MAGIC = b"GRSO\r\n\x1a\n"
PREVIOUS_MAGIC = b"GRSN\r\n\x1a\n"
PROTOCOL = "render-stream/24"
PREVIOUS_PROTOCOL = "render-stream/23"
BLOCKS = {
    "item_f32": "f32", "canvas_f32": "f32", "cmd_f32": "f32", "cmd_i32": "i32",
    "mesh_f32": "f32", "param_f64": "f64", "backbuffer_f32": "f32",
    "mesh_u8": "u8", "mm_f32": "f32",
}


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def unpack_record(data):
    meta, blocks = predictor.parse_record(data)
    return json.loads(meta), blocks


def unpack_stream(data):
    return [unpack_record(r) for r in predictor.split_records(data, data[:8])]


def before(meta, key, additions):
    return {
        candidate: value
        for name, original in meta.items()
        for candidate, value in (
            (*additions.items(), (name, original)) if name == key else ((name, original),)
        )
    }


def resource(payload):
    size = len(payload)
    return (dict(type="resource", hash=sha256(payload), bytes=size,
                 blocks=[dict(name="payload", type="u8", count=size)]), [payload])


def assemble(records, *, stale=False, zr_sabotage=None, companions=True):
    """Pack unpredicted source blocks and derive metadata directly from the model."""
    history = predictor.History()
    output = []
    decoded = []
    offset = len(MAGIC)
    full = patch = resource_count = resource_bytes = 0
    for meta, blocks in records:
        kind = meta["type"]
        if kind == "transaction":
            if meta["encoding"] == "full":
                full += 1
            else:
                patch += 1
            named = {d["name"]: b for d, b in zip(meta["blocks"], blocks, strict=True)}
            h1, h2 = history.refs(meta, stale=stale)
            coded = predictor.zr_blocks(
                predictor.code_blocks(meta, named, h1, h2, inverse=False),
                sabotage=zr_sabotage,
            )
            history.accept(meta, named)
            meta = before(meta, "blocks", {"predict_check": predictor.check_hex(named)})
            wire_blocks = [coded.get(d["name"], b) for d, b in zip(meta["blocks"], blocks, strict=True)]
        else:
            wire_blocks = blocks
        if kind == "resource":
            resource_count += 1
            resource_bytes += meta["bytes"]
        wire_meta = (meta | {"protocol": PREVIOUS_PROTOCOL}) if kind == "session" else meta
        as23 = predictor.make_record(canonical_json(wire_meta), wire_blocks)
        if kind == "session":
            meta = meta | {"protocol": PROTOCOL}
            raw = predictor.make_record(canonical_json(meta), wire_blocks)
            assert raw == as23.replace(b'"protocol":"render-stream/23"',
                                       b'"protocol":"render-stream/24"', 1)
        else:
            raw = as23
        if companions:
            decoded.append(decoded_record(offset, raw, meta, blocks))
        output.append(raw)
        offset += len(raw)
    end_meta = dict(
        type="end", transactions=full + patch, reason="shutdown",
        stats=dict(bytes_total=offset, encode_ns_total=250000,
                   snapshot_ns_total=40000, diff_ns_total=12345 if patch else 0,
                   max_record_bytes=max(map(len, output)), full_transactions=full,
                   patch_transactions=patch, resource_records=resource_count,
                   resource_bytes=resource_bytes),
        blocks=[],
    )
    end = predictor.make_record(canonical_json(end_meta), [])
    if companions:
        decoded.append(decoded_record(offset, end, end_meta, []))
    return MAGIC + b"".join(output) + end, decoded


def typed_block(descriptor, block):
    kind = descriptor["type"]
    if kind == "u8":
        return dict(u8_bytes=len(block), sha256=sha256(block))
    code = {"f32": "f", "f64": "d", "i32": "i"}[kind]
    values = []
    for value in struct.unpack(f"<{descriptor['count']}{code}", block):
        if math.isfinite(value):
            values.append(value)
        else:
            values.append(None)
    return values


def decoded_record(offset, raw, meta, blocks):
    return dict(offset=offset, byte_length=len(raw), sha256=sha256(raw), meta=meta,
                blocks=[typed_block(d, b) for d, b in zip(meta["blocks"], blocks, strict=True)])


def decoded_unpredicted(data):
    """Decode recordings whose three predicted blocks are empty."""
    result = []
    offset = len(MAGIC)
    for raw in predictor.split_records(data, MAGIC):
        meta, blocks = unpack_record(raw)
        if meta["type"] == "transaction":
            assert not any(block for desc, block in zip(meta["blocks"], blocks)
                           if desc["name"] in predictor.PREDICTED)
        result.append(decoded_record(offset, raw, meta, blocks))
        offset += len(raw)
    return result


def resolved(states):
    return dict(schema="render-stream-24-resolved/1", transactions=[
        dict(seq=i, frame=i, state=state) for i, state in enumerate(states, 1)
    ])


def referenced_payloads(records):
    """First-use order of hash references, with carried bytes accounted for separately."""
    def visit(value):
        if isinstance(value, dict):
            if isinstance(value.get("hash"), str) and "payload_bytes" in value:
                yield value["hash"]
            for child in value.values():
                yield from visit(child)
        elif isinstance(value, list):
            for child in value:
                yield from visit(child)

    carried = {row["meta"]["hash"] for row in records if row["meta"]["type"] == "resource"}
    return list(dict.fromkeys(
        digest
        for row in records
        for digest in visit(row["meta"])
        if digest not in carried
    ))

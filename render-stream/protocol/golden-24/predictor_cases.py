"""Predictor corruption, recovery and zero-run parser vectors."""

from copy import deepcopy
import json

from errors import rewrite
from predictor import (DecodeError, ZR_MAX_PLAIN, ZR_MIN, _read_uvarint,
                       split_records, unzr_blocks, uvarint, zr_blocks, zr_decode, zr_encode)
from wire import MAGIC, assemble


def _tokens(s: bytes) -> list[tuple[int, bytes]]:
    """(zeros, literal) of a canonical token stream."""
    out, p = [], 0
    while p < len(s):
        z, p, _ = _read_uvarint(s, p, "tokens")
        n, p, _ = _read_uvarint(s, p, "tokens")
        out.append((z, s[p:p + n]))
        p += n
    return out


def _join(tokens: list[tuple[int, bytes]]) -> bytes:
    return b"".join(uvarint(z) + uvarint(len(lit)) + lit for z, lit in tokens)


def _overlong_first(s: bytes) -> bytes:
    t = _tokens(s)
    z, lit = t[0]
    assert z < 0x80
    return bytes([z | 0x80, 0x00]) + uvarint(len(lit)) + lit + _join(t[1:])


def _literal_run(s: bytes) -> bytes:
    t = _tokens(s)
    k = next(i for i, (z, _l) in enumerate(t) if i > 0 and z >= ZR_MIN)
    merged = (t[k - 1][0], t[k - 1][1] + bytes(t[k][0]) + t[k][1])
    return _join(t[:k - 1] + [merged] + t[k + 1:])


def _split_run(s: bytes) -> bytes:
    t = _tokens(s)
    k = next(i for i, (z, _l) in enumerate(t) if z >= 2 * ZR_MIN and t[i][1])
    z, lit = t[k]
    return _join(t[:k] + [(ZR_MIN, b""), (z - ZR_MIN, lit)] + t[k + 1:])


def zero_run_cases() -> dict:
    """zero-runs.json: the token format alone, for each implementation's unit tests. `valid`: a
    plain buffer and its canonical tokens; `invalid`: a token stream, the plain length it must
    cover, and the code (render-stream-13.md "As built (W13r)")."""
    plains = [
        b"", b"\x00", b"\x00\x00\x00", b"\x00" * 4, b"\x00" * 5, b"\x07", b"a\x00\x00\x00b",
        b"a\x00\x00\x00\x00b", b"\x00\x00\x00\x00ab", b"ab\x00\x00\x00\x00",
        b"ab\x00\x00\x00", b"\x00\x00\x00a\x00\x00\x00\x00\x00b\x00\x00c\x00\x00\x00\x00",
        b"\x00" * 127, b"\x00" * 128, b"\x00" * 300 + b"x", b"y" * 200,
        b"\x01" + b"\x00" * 16384 + b"\x02" * 130 + b"\x00" * 4,
        bytes(range(256)) * 2 + b"\x00" * 7 + bytes([0, 1, 0, 0, 2, 0, 0, 0, 3]),
    ]
    valid = []
    for p in plains:
        s = zr_encode(p)
        assert zr_decode(s, len(p)) == p
        valid.append({"plain": p.hex(), "coded": s.hex()})
    raw = [
        ("", 1, "zr-length", "an empty stream for one byte"),
        ("00", 1, "zr-length", "the stream ends inside the first token"),
        ("0080", 1, "zr-length", "the stream ends inside a uvarint"),
        ("000161", 0, "zr-length", "a token for a zero-length block"),
        ("050100", 5, "zr-length", "zeros and literal pass the plain length"),
        ("0002ab", 3, "zr-length", "the stream ends inside a literal"),
        ("0001ab0400", 1, "zr-length", "a token after the plain length is covered"),
        ("06", 5, "zr-length", "a zero run passes the plain length"),
        ("ffffffffffffffffffff01", 4, "zr-length", "a uvarint of more than ten bytes"),
        ("0300", 3, "zr-noncanonical", "a 3-byte zero run elided"),
        ("010161", 2, "zr-noncanonical", "a first token with a 1-byte zero run"),
        ("0000040161", 5, "zr-noncanonical", "an empty first token"),
        ("800001610400", 5, "zr-noncanonical", "a first token whose zero count takes two bytes"),
        ("00810001", 1, "zr-noncanonical", "a literal length in two bytes"),
        ("000161000162", 2, "zr-noncanonical", "a later token with no zero run"),
        ("00066100000000 62".replace(" ", ""), 6, "zr-noncanonical", "a literal holding four zero bytes"),
        ("040200610400", 10, "zr-noncanonical", "a literal that starts with a zero byte"),
        ("00026100040162", 7, "zr-noncanonical", "a literal ending in a zero byte before a run"),
        ("04000401 62".replace(" ", ""), 9, "zr-noncanonical", "an empty literal before a run"),
        ("0300ff", 3, "zr-length", "a length error wins over a non-canonical token before it"),
        (uvarint(ZR_MAX_PLAIN + 1).hex() + "00", ZR_MAX_PLAIN + 1, "zr-length",
         "a plain length past the decoder cap, 2^28"),
        (uvarint(6_000_000_000).hex() + "00", 6_000_000_000, "zr-length",
         "a plain length past u32 and wasm32's usize"),
        ("ffffffffffffffffff7f" "00", 4, "zr-length", "a ten-byte uvarint past 2^64"),
    ]
    invalid = []
    for s, n, code, desc in raw:
        try:
            zr_decode(bytes.fromhex(s), n)
            got = "pass"
        except DecodeError as e:
            got = e.code
        assert got == code, (s, n, code, got)
        invalid.append({"coded": s, "length": n, "code": code, "description": desc})
    return {"schema": "render-stream-13-zero-runs/1", "min_run": ZR_MIN, "valid": valid,
            "invalid": invalid}


def predictor_cases(suite, patch, predict):
    good = assemble(predict, companions=False)[0]
    scene = assemble(patch, companions=False)[0]

    def edit(name, code, data, seq, mutate):
        def is_transaction(raw):
            size = int.from_bytes(raw[4:8], "little")
            meta = json.loads(raw[8:8 + size])
            return meta["type"] == "transaction" and meta["seq"] == seq

        i = next(i for i, raw in enumerate(split_records(data, MAGIC)) if is_transaction(raw))
        suite.invalid(name, rewrite(data, i, mutate), code)

    def block_change(name, transform, *, expanded=False):
        def change(meta, blocks):
            index = next(i for i, desc in enumerate(meta["blocks"]) if desc["name"] == name)
            if expanded:
                plain = unzr_blocks(meta, {name: blocks[index]}, meta["seq"])[name]
                blocks[index] = zr_encode(transform(plain))
            else:
                blocks[index] = transform(blocks[index])
        return change

    def flip(name, byte, bit):
        def change(data):
            result = bytearray(data)
            result[byte] ^= 1 << bit
            return bytes(result)
        return block_change(name, change, expanded=True)

    for name, seq, block, byte, bit in (
        ("u8", 3, "mesh_u8", 0, 0), ("aabb", 2, "mesh_f32", 5, 3),
        ("mm", 5, "mm_f32", 0, 1), ("raw", 1, "mesh_u8", 50, 7),
    ):
        edit("predict-check-" + name, "predict-check", good, seq, flip(block, byte, bit))
    suite.invalid("predict-stale", assemble(predict, stale=True, companions=False)[0], "predict-check")

    for name, mutate in (
        ("missing", lambda m, _: m.pop("predict_check")),
        ("upper", lambda m, _: m.update(predict_check=m["predict_check"].upper())),
        ("short", lambda m, _: m.update(predict_check=m["predict_check"][1:])),
    ):
        edit("predict-check-" + name, "meta-schema", scene, 2, mutate)

    for name, code, table, key, index in (
        ("mesh-u8-offset", "mesh-u8-offset", "meshes", "u8", 1),
        ("payload-size", "payload-size", "meshes", "vertex_count", 0),
        ("mesh-offset", "mesh-offset", "meshes", "f", 1),
        ("mm-offset", "mm-offset", "multimeshes", "buffer_f", 0),
    ):
        def change(meta, _):
            entry = meta[table][index]
            if key == "vertex_count":
                entry = entry["surfaces"][0]
            entry[key] += 1

        plain = deepcopy(predict)
        change(*plain[3])
        suite.invalid("pass-" + name, assemble(plain, companions=False)[0], code)

    for name, error in (("overrun", "zr-length"), ("short-run", "zr-noncanonical")):
        suite.invalid("zr-" + name, assemble(
            predict, zr_sabotage=name, companions=False,
        )[0], error)
    for name, code, block, change in (
        ("truncated", "zr-length", "mesh_u8", lambda data: data[:-1]),
        ("trailing", "zr-length", "mesh_u8", lambda data: data + b"\x01"),
        ("overlong", "zr-noncanonical", "mesh_f32", _overlong_first),
        ("literal-run", "zr-noncanonical", "mm_f32", _literal_run),
        ("split-run", "zr-noncanonical", "mesh_u8", _split_run),
        ("uvarint-overflow", "zr-length", "mesh_u8",
         lambda data: bytes.fromhex("ffffffffffffffffff7f") + data[1:]),
    ):
        edit("zr-" + name, code, good, 2, block_change(block, change))

    for name, count in (("plain-cap", (1 << 26) + 1), ("plain-huge", 1_500_000_000)):
        def change(meta, blocks):
            index = next(i for i, desc in enumerate(meta["blocks"]) if desc["name"] == "mesh_f32")
            meta["blocks"][index]["count"] = count
            blocks[index] = uvarint(count * 4) + uvarint(0)

        edit("zr-" + name, "zr-length", good, 2, change)

    def both(meta, blocks):
        block_change("mesh_f32", _overlong_first)(meta, blocks)
        block_change("mesh_u8", lambda data: data[:-1])(meta, blocks)

    edit("zr-block-order", "zr-noncanonical", good, 2, both)
    edit("predict-recovery", "predict-check", scene, 12,
         lambda m, _: m.update(predict_check="0" * 16))
    suite.index["predictor"] = suite.output("zero-runs.json", json.dumps(
        zero_run_cases(), indent=2,
    ).encode("ascii") + b"\n")

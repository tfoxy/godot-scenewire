"""Independent mesh and multimesh predictor and zero-run codec."""

import struct

M32 = 0xFFFFFFFF
M64 = 0xFFFFFFFFFFFFFFFF


class DecodeError(Exception):
    def __init__(self, code: str, detail: str = ""):
        super().__init__(f"{code}: {detail}")
        self.code = code


# --------------------------------------------------------------------------- XXH64

P1 = 0x9E3779B185EBCA87
P2 = 0xC2B2AE3D27D4EB4F
P3 = 0x165667B19E3779F9
P4 = 0x85EBCA77C2B2AE63
P5 = 0x27D4EB2F165667C5


def _rotl(x: int, r: int) -> int:
    return ((x << r) | (x >> (64 - r))) & M64


def _round(acc: int, lane: int) -> int:
    acc = (acc + lane * P2) & M64
    return (_rotl(acc, 31) * P1) & M64


def _merge(acc: int, val: int) -> int:
    acc ^= _round(0, val)
    return (acc * P1 + P4) & M64


def xxh64(data: bytes, seed: int = 0) -> int:
    n, p = len(data), 0
    if n >= 32:
        v = [(seed + P1 + P2) & M64, (seed + P2) & M64, seed & M64, (seed - P1) & M64]
        while p + 32 <= n:
            lanes = struct.unpack_from("<4Q", data, p)
            v = [_round(a, b) for a, b in zip(v, lanes)]
            p += 32
        h = (_rotl(v[0], 1) + _rotl(v[1], 7) + _rotl(v[2], 12) + _rotl(v[3], 18)) & M64
        for a in v:
            h = _merge(h, a)
    else:
        h = (seed + P5) & M64
    h = (h + n) & M64
    while p + 8 <= n:
        (k,) = struct.unpack_from("<Q", data, p)
        h ^= _round(0, k)
        h = (_rotl(h, 27) * P1 + P4) & M64
        p += 8
    if p + 4 <= n:
        (k,) = struct.unpack_from("<I", data, p)
        h ^= (k * P1) & M64
        h = (_rotl(h, 23) * P2 + P3) & M64
        p += 4
    while p < n:
        h ^= (data[p] * P5) & M64
        h = (_rotl(h, 11) * P1) & M64
        p += 1
    h ^= h >> 33
    h = (h * P2) & M64
    h ^= h >> 29
    h = (h * P3) & M64
    h ^= h >> 32
    return h


assert xxh64(b"") == 0xEF46DB3751D8E999
assert xxh64(b"a") == 0xD24EC4F1A98C6E5B


# --------------------------------------------------------------------------- word arithmetic

def ordered(u: int) -> int:
    return u ^ 0x80000000 if u < 0x80000000 else (~u) & M32


def unordered(o: int) -> int:
    return o ^ 0x80000000 if o >= 0x80000000 else (~o) & M32


def zz32(d: int) -> int:
    d &= M32
    s = d - (1 << 32) if d & 0x80000000 else d
    return ((s << 1) ^ (s >> 31)) & M32


def unzz32(u: int) -> int:
    return ((u >> 1) ^ -(u & 1)) & M32


def _words(b: bytes) -> list[int]:
    return list(struct.unpack(f"<{len(b) // 4}I", b))


def _pack(w: list[int]) -> bytes:
    return struct.pack(f"<{len(w)}I", *w)


def predict_words(cur: bytes, base: bytes | None, prev: bytes | None) -> bytes:
    """Residual words of one float unit: raw (no base), first order, or second order."""
    if base is None:
        return cur
    c, b = _words(cur), _words(base)
    if prev is None:
        return _pack([zz32(ordered(x) - ordered(y)) for x, y in zip(c, b)])
    p = _words(prev)
    return _pack([zz32(ordered(x) - 2 * ordered(y) + ordered(z)) for x, y, z in zip(c, b, p)])


def unpredict_words(res: bytes, base: bytes | None, prev: bytes | None) -> bytes:
    if base is None:
        return res
    r, b = _words(res), _words(base)
    if prev is None:
        return _pack([unordered((unzz32(x) + ordered(y)) & M32) for x, y in zip(r, b)])
    p = _words(prev)
    return _pack([unordered((unzz32(x) + 2 * ordered(y) - ordered(z)) & M32)
                  for x, y, z in zip(r, b, p)])


def xor_bytes(a: bytes, b: bytes | None) -> bytes:
    if b is None:
        return a
    return bytes(x ^ y for x, y in zip(a, b))


def transpose4(b: bytes) -> bytes:
    """Byte-plane transpose of a word stream: byte j of word k goes to j * n + k."""
    n = len(b) // 4
    assert len(b) == 4 * n
    return b"".join(b[j::4] for j in range(4))


def untranspose4(b: bytes) -> bytes:
    n = len(b) // 4
    assert len(b) == 4 * n
    out = bytearray(4 * n)
    for j in range(4):
        out[j::4] = b[j * n:(j + 1) * n]
    return bytes(out)


# --------------------------------------------------------------------------- body partition

SHAPE_KEYS = ("primitive", "format", "vertex_count", "index_count")


def body_parts(s: dict) -> tuple[int, int, int, int, int, int, int]:
    """(vertex count, colour bytes per vertex, UV bytes per vertex, geometry, positions, skin,
    indices) byte sizes of a surface body (render-stream.md "Mesh payload")."""
    n, fmt, ic = s["vertex_count"], s["format"], s["index_count"]
    col = 4 if fmt & (1 << 3) else 0
    uv = 8 if fmt & (1 << 4) else 0
    skin = 0
    if fmt & (1 << 10) and fmt & (1 << 11):
        skin = n * (32 if fmt & (1 << 27) else 16)
    idx = 0 if ic == 0 else ic * (2 if n <= 65536 else 4)
    return n, col, uv, 40, 8 * n, skin, idx


def body_len(s: dict) -> int:
    n, col, uv, geo, pos, skin, idx = body_parts(s)
    return geo + pos + n * (col + uv) + skin + idx


def split_body(body: bytes, s: dict) -> list[bytes]:
    """One body -> [geometry, positions, colours, UVs, skin, indices] (colour and UV
    de-interleaved)."""
    n, col, uv, geo, pos, skin, idx = body_parts(s)
    p = 0
    g = body[p:p + geo]
    p += geo
    ps = body[p:p + pos]
    p += pos
    stride = col + uv
    attr = body[p:p + stride * n]
    p += stride * n
    cs = b"".join(attr[k * stride:k * stride + col] for k in range(n))
    us = b"".join(attr[k * stride + col:k * stride + stride] for k in range(n))
    sk = body[p:p + skin]
    p += skin
    ix = body[p:p + idx]
    return [g, ps, cs, us, sk, ix]


def join_body(parts: list[bytes], s: dict) -> bytes:
    n, col, uv, _geo, _pos, _skin, _idx = body_parts(s)
    g, ps, cs, us, sk, ix = parts
    attr = bytearray()
    for k in range(n):
        attr += cs[k * col:(k + 1) * col]
        attr += us[k * uv:(k + 1) * uv]
    return g + ps + bytes(attr) + sk + ix


WORD_STREAMS = (0, 1, 3)  # geometry, positions, UVs (colours, skin, indices are bytes)


def shape_of(entry: dict) -> tuple:
    return tuple(tuple(s[k] for k in SHAPE_KEYS) for s in entry["surfaces"])


def mm_stride(entry: dict) -> int:
    return 8 + 4 * int(bool(entry["colors"])) + 4 * int(bool(entry["custom"]))


# --------------------------------------------------------------------------- history

def empty_state() -> dict:
    return {"body": {}, "aabb": {}, "mm": {}, "skeleton": {}, "light": {}}


def copy_state(r: dict) -> dict:
    return {k: dict(v) for k, v in r.items()}


def is_dynamic(entry: dict) -> bool:
    return (entry.get("status") == "ok" and bool(entry.get("surfaces"))
            and all(s.get("hash") is None for s in entry["surfaces"]))


def u8_layout(meta: dict, u8_len: int):
    """[(mesh id, shape, [(surface, offset)])] of the carried bodies, or None when mesh_u8's
    offset rule fails (pass-through)."""
    out, run = [], 0
    try:
        for e in meta.get("meshes", []):
            if e.get("u8") is None:
                continue
            if e["u8"] != run:
                return None
            surfaces = []
            for s in e["surfaces"]:
                n = s["payload_bytes"]
                if body_len(s) != n:
                    return None
                surfaces.append((s, run))
                run += n
            out.append((e["id"], shape_of(e), surfaces))
    except (KeyError, TypeError):
        return None
    return out if run == u8_len else None


def f32_layout(meta: dict, n_floats: int):
    """[(mesh id, float offset)] of the AABB units, or None when mesh_f32's offset rule fails."""
    out, run = [], 0
    try:
        for e in meta.get("meshes", []):
            if e.get("f") is None:
                continue
            if e["f"] != run:
                return None
            out.append((e["id"], run))
            run += 6
    except (KeyError, TypeError):
        return None
    return out if run == n_floats else None


def mm_layout(meta: dict, n_floats: int):
    """[(multimesh id, instances, stride, float offset)] of the buffer units, or None when
    mm_f32's offset rule fails."""
    out, run = [], 0
    try:
        for e in meta.get("multimeshes", []):
            if e.get("aabb_f") is not None:
                if e["aabb_f"] != run:
                    return None
                run += 6
            if e.get("buffer_f") is not None:
                if e["buffer_f"] != run:
                    return None
                stride = mm_stride(e)
                out.append((e["id"], e["instances"], stride, run))
                run += e["instances"] * stride
    except (KeyError, TypeError):
        return None
    return out if run == n_floats else None


def skeleton_layout(meta, block):
    units = []
    start = 0
    for entry in meta.get("skeletons", []):
        if 4 * entry["f"] != start:
            return None
        end = start + 24 * (1 + entry["bones"])
        units.append((entry["id"], start, end))
        start = end
    return units if start == len(block) else None


def light_layout(meta, block):
    units = []
    start = 0
    for entry in meta.get("lights", []):
        if 4 * entry["f"] != start:
            return None
        end = start + 60
        units.append((entry["id"], start, end))
        start = end
    return units if start == len(block) else None


def advance(r: dict, meta: dict, blocks12: dict[str, bytes]) -> dict:
    """R(T) from R(T-1) (empty for a full) and T's /12 blocks."""
    r = empty_state() if meta.get("encoding") == "full" else copy_state(r)
    u8 = blocks12.get("mesh_u8", b"")
    layout = u8_layout(meta, len(u8))
    bodies = {}
    if layout is not None:
        for mid, shape, surfaces in layout:
            bodies[mid] = (shape, [u8[o:o + s["payload_bytes"]] for s, o in surfaces])
    mf = blocks12.get("mesh_f32", b"")
    for e in meta.get("meshes", []):
        mid = e["id"]
        if is_dynamic(e):
            if e.get("u8") is not None:
                if mid in bodies:
                    r["body"][mid] = bodies[mid]
                else:
                    r["body"].pop(mid, None)
        else:
            r["body"].pop(mid, None)
        if e.get("f") is not None and 4 * e["f"] + 24 <= len(mf):
            r["aabb"][mid] = mf[4 * e["f"]:4 * e["f"] + 24]
        else:
            r["aabb"].pop(mid, None)
    for mid in meta.get("removed_meshes", []):
        r["body"].pop(mid, None)
        r["aabb"].pop(mid, None)
    mm = blocks12.get("mm_f32", b"")
    for e in meta.get("multimeshes", []):
        mmid = e["id"]
        if e.get("status") != "ok":
            r["mm"].pop(mmid, None)
        elif e.get("buffer_f") is not None:
            stride = mm_stride(e)
            o, n = 4 * e["buffer_f"], 4 * e["instances"] * stride
            if o + n <= len(mm):
                r["mm"][mmid] = (e["instances"], stride, mm[o:o + n])
            else:
                r["mm"].pop(mmid, None)
    for mmid in meta.get("removed_multimeshes", []):
        r["mm"].pop(mmid, None)
    poses = blocks12.get("skeleton_f32", b"")
    for sid, start, end in skeleton_layout(meta, poses) or ():
        r["skeleton"][sid] = poses[start:end]
    for sid in meta.get("removed_skeletons", []):
        r["skeleton"].pop(sid, None)
    lights = blocks12.get("light_f32", b"")
    for sid, start, end in light_layout(meta, lights) or ():
        r["light"][sid] = lights[start:end]
    for sid in meta.get("removed_lights", []):
        r["light"].pop(sid, None)
    return r


class History:
    """One end's prediction history: H1 = R(T-1), H2 = R(T-2), reset by a full."""

    def __init__(self) -> None:
        self.h1 = empty_state()
        self.h2 = empty_state()

    def refs(self, meta: dict, *, stale: bool = False, no_reset: bool = False):
        """(H1, H2) to predict T from. stale (encoder sabotage predict-stale): predict from H2
        as if it were H1, first order. no_reset (decoder sabotage no-predict-reset): a full
        predicts like a patch."""
        if meta.get("encoding") == "full" and not no_reset:
            return empty_state(), empty_state()
        if stale:
            return self.h2, empty_state()
        return self.h1, self.h2

    def accept(self, meta: dict, blocks12: dict[str, bytes], *, no_reset: bool = False) -> None:
        full = meta.get("encoding") == "full" and not no_reset
        new = advance(empty_state() if full else self.h1, dict(meta, encoding="full") if full
                      else dict(meta, encoding="patch"), blocks12)
        self.h2 = empty_state() if full else self.h1
        self.h1 = new


def _body_refs(h1: dict, h2: dict, mid: int, shape: tuple):
    b = h1["body"].get(mid)
    if b is None or b[0] != shape:
        return None, None
    p = h2["body"].get(mid)
    if p is None or p[0] != shape:
        return b[1], None
    return b[1], p[1]


def _aabb_refs(h1: dict, h2: dict, mid: int):
    b = h1["aabb"].get(mid)
    if b is None:
        return None, None
    return b, h2["aabb"].get(mid)


def _mm_refs(h1: dict, h2: dict, mmid: int, instances: int, stride: int):
    b = h1["mm"].get(mmid)
    if b is None or b[:2] != (instances, stride):
        return None, None
    p = h2["mm"].get(mmid)
    if p is None or p[:2] != (instances, stride):
        return b[2], None
    return b[2], p[2]


def _order(base, prev) -> int:
    return 0 if base is None else 1 if prev is None else 2


def code_blocks(meta: dict, blocks: dict[str, bytes], h1: dict, h2: dict, *, inverse: bool,
                trace: list | None = None) -> dict[str, bytes]:
    """Predict (/12 -> /13) or un-predict (/13 -> /12) the predicted blocks of one transaction."""
    out = dict(blocks)
    # mesh_u8
    u8 = blocks.get("mesh_u8")
    layout = u8_layout(meta, len(u8)) if u8 is not None else None
    if layout is not None:
        surfaces = [(mid, shape, k, s, o) for mid, shape, ss in layout
                    for k, (s, o) in enumerate(ss)]
        sizes = [[len(p) for p in split_body(bytes(s["payload_bytes"]), s)]
                 for _m, _sh, _k, s, _o in surfaces]
        if not inverse:
            streams = [bytearray() for _ in range(6)]
            for (mid, shape, k, s, o), _sz in zip(surfaces, sizes):
                base, prev = _body_refs(h1, h2, mid, shape)
                cur = split_body(u8[o:o + s["payload_bytes"]], s)
                bp = split_body(base[k], s) if base is not None else None
                pp = split_body(prev[k], s) if prev is not None else None
                for i in range(6):
                    b = bp[i] if bp else None
                    if i in WORD_STREAMS:
                        streams[i] += predict_words(cur[i], b, pp[i] if pp else None)
                    else:
                        streams[i] += xor_bytes(cur[i], b)
                if trace is not None and k == 0:
                    trace.append({"block": "mesh_u8", "id": mid, "order": _order(base, prev)})
            out["mesh_u8"] = b"".join(transpose4(bytes(st)) if i in WORD_STREAMS else bytes(st)
                                      for i, st in enumerate(streams))
        else:
            totals = [sum(sz[i] for sz in sizes) for i in range(6)]
            streams, p = [], 0
            for i in range(6):
                chunk = u8[p:p + totals[i]]
                p += totals[i]
                streams.append(untranspose4(chunk) if i in WORD_STREAMS else chunk)
            at = [0] * 6
            body = bytearray()
            for (mid, shape, k, s, _o), sz in zip(surfaces, sizes):
                base, prev = _body_refs(h1, h2, mid, shape)
                bp = split_body(base[k], s) if base is not None else None
                pp = split_body(prev[k], s) if prev is not None else None
                parts = []
                for i in range(6):
                    d = streams[i][at[i]:at[i] + sz[i]]
                    at[i] += sz[i]
                    b = bp[i] if bp else None
                    if i in WORD_STREAMS:
                        parts.append(unpredict_words(d, b, pp[i] if pp else None))
                    else:
                        parts.append(xor_bytes(d, b))
                body += join_body(parts, s)
                if trace is not None and k == 0:
                    trace.append({"block": "mesh_u8", "id": mid, "order": _order(base, prev)})
            out["mesh_u8"] = bytes(body)
    # mesh_f32
    mf = blocks.get("mesh_f32")
    fl = f32_layout(meta, len(mf) // 4) if mf is not None else None
    if fl is not None:
        buf = bytearray(untranspose4(mf) if inverse else mf)
        for mid, off in fl:
            base, prev = _aabb_refs(h1, h2, mid)
            seg = bytes(buf[4 * off:4 * off + 24])
            buf[4 * off:4 * off + 24] = (unpredict_words(seg, base, prev) if inverse
                                        else predict_words(seg, base, prev))
            if trace is not None:
                trace.append({"block": "mesh_f32", "id": mid, "order": _order(base, prev)})
        out["mesh_f32"] = bytes(buf) if inverse else transpose4(bytes(buf))
    # mm_f32
    mm = blocks.get("mm_f32")
    ml = mm_layout(meta, len(mm) // 4) if mm is not None else None
    if ml is not None:
        buf = bytearray(untranspose4(mm) if inverse else mm)
        for mmid, instances, stride, off in ml:
            base, prev = _mm_refs(h1, h2, mmid, instances, stride)
            n = 4 * instances * stride
            seg = bytes(buf[4 * off:4 * off + n])
            buf[4 * off:4 * off + n] = (unpredict_words(seg, base, prev) if inverse
                                       else predict_words(seg, base, prev))
            if trace is not None:
                trace.append({"block": "mm_f32", "id": mmid, "order": _order(base, prev)})
        out["mm_f32"] = bytes(buf) if inverse else transpose4(bytes(buf))
    poses = blocks.get("skeleton_f32")
    if poses is not None and (units := skeleton_layout(meta, poses)) is not None:
        buf = bytearray(untranspose4(poses) if inverse else poses)
        for sid, start, end in units:
            base = h1["skeleton"].get(sid, b"")
            prev = h2["skeleton"].get(sid, b"")
            if len(base) == end - start:
                transform = unpredict_words if inverse else predict_words
                buf[start:end] = transform(bytes(buf[start:end]), base,
                                           prev if len(prev) == len(base) else None)
        out["skeleton_f32"] = bytes(buf) if inverse else transpose4(bytes(buf))
    lights = blocks.get("light_f32")
    if lights is not None and (units := light_layout(meta, lights)) is not None:
        buf = bytearray(untranspose4(lights) if inverse else lights)
        for sid, start, end in units:
            base = h1["light"].get(sid, b"")
            prev = h2["light"].get(sid, b"")
            if len(base) == end - start:
                transform = unpredict_words if inverse else predict_words
                buf[start:end] = transform(bytes(buf[start:end]), base,
                                           prev if len(prev) == len(base) else None)
        out["light_f32"] = bytes(buf) if inverse else transpose4(bytes(buf))
    return out


def check_hex(blocks12: dict[str, bytes]) -> str:
    data = b"".join(blocks12.get(name, b"") for name in PREDICTED)
    return f"{xxh64(data):016x}"


# --------------------------------------------------------------------------- zero runs (W13r)
#
# The compact residual: each of mesh_u8, mesh_f32 and
# mm_f32 and skeleton_f32 carry its W13a coded bytes C (the plain length L = the descriptor's count x width) as
# tokens `uvarint zeros, uvarint n, n literal bytes`, which expand to `zeros` zero bytes then the
# literal, until L is covered. Canonical form: every maximal run of ZR_MIN or more zero bytes of C
# is one token's `zeros`, whole; every other byte is literal; a token starts at each such run (and
# the first at the block's start when C does not start with one). So the first token's `zeros` is
# 0 or >= ZR_MIN and every later one >= ZR_MIN; only a last token whose run reaches L has n = 0;
# uvarints are minimal (unsigned LEB128). L = 0 is the empty stream.

ZR_MIN = 4
# A decoder limit (post-freeze hardening, 2026-11-03): a predicted block's plain length above
# this fails zr-length before any token is read.
ZR_MAX_PLAIN = 1 << 28
PREDICTED = ("mesh_f32", "mesh_u8", "mm_f32", "skeleton_f32", "light_f32")
TYPE_WIDTH = {"u8": 1, "i32": 4, "f32": 4, "f64": 8}


def uvarint(v: int) -> bytes:
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def zr_encode(c: bytes, *, sabotage: str | None = None) -> bytes:
    """Canonical tokens of `c`. sabotage "overrun": the first zero run one zero too long (the
    writer emits one zero too many); "short-run": the first 3-byte zero run elided too."""
    runs, k, n = [], 0, len(c)
    short_done = False
    while k < n:
        if c[k] != 0:
            k += 1
            continue
        j = k
        while j < n and c[j] == 0:
            j += 1
        if j - k >= ZR_MIN or (sabotage == "short-run" and not short_done and j - k == 3):
            if j - k == 3:
                short_done = True
            runs.append((k, j))
        k = j
    out = bytearray()
    extra = 1 if sabotage == "overrun" else 0
    if runs and runs[0][0] > 0 or not runs and n > 0:
        end = runs[0][0] if runs else n
        out += uvarint(0) + uvarint(end) + c[:end]
    for i, (a, b) in enumerate(runs):
        end = runs[i + 1][0] if i + 1 < len(runs) else n
        out += uvarint(b - a + extra) + uvarint(end - b) + c[b:end]
        extra = 0
    return bytes(out)


def _read_uvarint(s: bytes, p: int, block: str) -> tuple[int, int, bool]:
    """(value, next position, minimal). Raises zr-length when the stream ends inside it or it
    has more than 10 bytes."""
    v, shift, start = 0, 0, p
    while True:
        if p >= len(s) or p - start >= 10:
            raise DecodeError("zr-length", f"{block}: a uvarint runs past the token stream")
        b = s[p]
        p += 1
        v |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return v, p, p - start == 1 or b != 0


def zr_decode(s: bytes, length: int, block: str = "block") -> bytes:
    """The plain bytes of a token stream that must cover exactly `length`. zr-length when it does
    not (a token passes the length, or the stream ends short or long), whatever else is wrong;
    else zr-noncanonical at the first token that breaks the canonical form."""
    if length > ZR_MAX_PLAIN:
        raise DecodeError("zr-length", f"{block}: the plain length passes the decoder cap, 2^28")
    out = bytearray()
    p, i = 0, 0
    bad = None
    while len(out) < length:
        z, p, ok_z = _read_uvarint(s, p, block)
        if z > length - len(out):
            raise DecodeError("zr-length", f"{block}: token #{i}'s zero run passes the plain length")
        n, p, ok_n = _read_uvarint(s, p, block)
        if n > length - len(out) - z:
            raise DecodeError("zr-length", f"{block}: token #{i}'s literal passes the plain length")
        if p + n > len(s):
            raise DecodeError("zr-length", f"{block}: token #{i}'s literal runs past the stream")
        lit = s[p:p + n]
        p += n
        last = len(out) + z + n == length
        if bad is None:
            if not (ok_z and ok_n):
                bad = f"token #{i}: a uvarint is not minimal"
            elif (0 < z < ZR_MIN) or (z == 0 and i > 0):
                bad = f"token #{i}: a zero run of {z}B"
            elif n == 0 and (z == 0 or not last):
                bad = f"token #{i}: an empty literal"
            elif b"\x00" * ZR_MIN in lit:
                bad = f"token #{i}: a literal holds a run of ZR_MIN zero bytes"
            elif z > 0 and lit[:1] == b"\x00":
                bad = f"token #{i}: its literal starts with a zero byte"
            elif not last and lit[-1:] == b"\x00":
                bad = f"token #{i}: its literal ends with a zero byte before a zero run"
        out += bytes(z) + lit
        i += 1
    if p != len(s):
        raise DecodeError("zr-length", f"{block}: bytes follow once the plain length is covered")
    if bad is not None:
        raise DecodeError("zr-noncanonical", f"{block}: {bad}")
    return bytes(out)


def _plain_len(meta: dict, name: str) -> int:
    for d in meta.get("blocks", []):
        if d.get("name") == name:
            return int(d["count"]) * TYPE_WIDTH[d["type"]]
    raise KeyError(name)


def zr_blocks(named: dict[str, bytes], *, sabotage: str | None = None) -> dict[str, bytes]:
    """The predicted blocks of `named` (W13a coded bytes) as token streams. A sabotage acts
    on the first block it can (one with a zero run; for short-run, one with a 3-byte run)."""
    out = dict(named)
    done = False
    for name in PREDICTED:
        if name not in named:
            continue
        plain = named[name]
        s = zr_encode(plain)
        if sabotage and not done:
            bad = zr_encode(plain, sabotage=sabotage)
            if bad != s:
                s, done = bad, True
        out[name] = s
    return out


def unzr_blocks(meta: dict, named: dict[str, bytes], seq) -> dict[str, bytes]:
    """The W13a coded bytes of the predicted blocks, in descriptor order."""
    out = dict(named)
    for d in meta.get("blocks", []):
        name = d.get("name")
        if name in PREDICTED and name in named:
            out[name] = zr_decode(named[name], _plain_len(meta, name), f"seq {seq}: {name}")
    return out


# --------------------------------------------------------------------------- records

def split_records(data: bytes, magic: bytes) -> list[bytes]:
    if data[:8] != magic:
        raise DecodeError("bad-magic", data[:8].hex())
    out, p = [], 8
    while p < len(data):
        if p + 4 > len(data):
            raise DecodeError("truncated", f"at {p}")
        (n,) = struct.unpack_from("<I", data, p)
        if p + 4 + n > len(data):
            raise DecodeError("truncated", f"at {p}")
        out.append(data[p:p + 4 + n])
        p += 4 + n
    return out


def parse_record(rec: bytes):
    """(meta bytes, [(block bytes)]) of one record (see render-stream.md "Magic and framing")."""
    (meta_len,) = struct.unpack_from("<I", rec, 4)
    meta_b = rec[8:8 + meta_len]
    p = 8 + meta_len
    (count,) = struct.unpack_from("<I", rec, p)
    p += 4
    blocks = []
    for _ in range(count):
        (n,) = struct.unpack_from("<I", rec, p)
        p += 4
        blocks.append(rec[p:p + n])
        p += n
    assert p == len(rec), "record-length"
    return meta_b, blocks


def make_record(meta_b: bytes, blocks: list[bytes]) -> bytes:
    body = struct.pack("<I", len(meta_b)) + meta_b + struct.pack("<I", len(blocks))
    for b in blocks:
        body += struct.pack("<I", len(b)) + b
    return struct.pack("<I", len(body)) + body

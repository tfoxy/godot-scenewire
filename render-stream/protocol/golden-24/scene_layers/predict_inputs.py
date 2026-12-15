"""Pose, skin, shape changes and resets for the predictor lane."""

import struct

from . import particles as g12

g11 = g12.g11
g6 = g12.g6

PREDICT_SESSION = "dddddddddddddddddddddddddddddddd"
PREDICT_STREAM = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"
PREDICT_FULLS = (1, 7)
NAN_QUIET = 0x7FC00000
NAN_PAYLOAD = 0xFFC00001
NEG_ZERO = 0x80000000

QUAD_FORMAT = (g6.ARRAY_FORMAT_COLOR | g6.ARRAY_FORMAT_TEX_UV | g6.ARRAY_FORMAT_INDEX
               | g6.ARRAY_FLAG_USE_2D_VERTICES)
TRI_FORMAT = g6.ARRAY_FORMAT_TEX_UV | g6.ARRAY_FLAG_USE_2D_VERTICES
SKIN_FORMAT = (g6.ARRAY_FORMAT_TEX_UV | g6.ARRAY_FORMAT_BONES | g6.ARRAY_FORMAT_WEIGHTS
               | g6.ARRAY_FORMAT_INDEX | g6.ARRAY_FLAG_USE_2D_VERTICES)


def _f32_word(v: float) -> int:
    return struct.unpack("<I", struct.pack("<f", v))[0]


def _pos_words(words: list[int]) -> bytes:
    return struct.pack(f"<{len(words)}I", *words)


def _mesh1_quad(b: float, y: float, colour: tuple[int, int, int, int]) -> dict:
    verts = [(b, y), (b + 16.0, y), (b + 16.0, y + 16.0), (b, y + 16.0)]
    uvs = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)]
    attr = bytearray()
    for (u, v) in uvs:
        attr += bytes(colour) + struct.pack("<2f", u, v)
    payload = g6.build_mesh_payload("triangles", QUAD_FORMAT, 4, 6, g6.positions_f32(verts),
                                    bytes(attr), b"", g6.indices_u16([0, 1, 2, 0, 2, 3]),
                                    [b, y, 0.0, 16.0, 16.0, 0.0], [1.0, 1.0, 0.0, 0.0])
    return g11.dynamic_surface(payload, "triangles", QUAD_FORMAT, 4, 6)


def _mesh1_tri(b: float) -> dict:
    payload = g6.build_mesh_payload(
        "triangles", TRI_FORMAT, 3, 0,
        g6.positions_f32([(b, 0.0), (b + 16.0, 0.0), (b, 16.0)]),
        g6.uvs_f32([(0.0, 0.0), (1.0, 0.0), (0.0, 1.0)]), b"", b"",
        [b, 0.0, 0.0, 16.0, 16.0, 0.0], [1.0, 1.0, 0.0, 0.0])
    return g11.dynamic_surface(payload, "triangles", TRI_FORMAT, 3, 0)


def _mesh2_skin(positions: list[int], bones: int) -> dict:
    skin = bytearray()
    for k in range(3):  # 4 bone indices (u16), 4 weights (u16 normalized)
        skin += struct.pack("<4H", bones + k, 0, 0, 0) + struct.pack("<4H", 65535, 0, 0, 0)
    payload = g6.build_mesh_payload(
        "triangles", SKIN_FORMAT, 3, 3, _pos_words(positions),
        g6.uvs_f32([(0.0, 0.0), (1.0, 0.0), (0.0, 1.0)]), bytes(skin), g6.indices_u16([0, 1, 2]),
        [0.0, 0.0, 0.0, 32.0, 32.0, 0.0], [1.0, 1.0, 0.0, 0.0])
    return g11.dynamic_surface(payload, "triangles", SKIN_FORMAT, 3, 3)


def _m2_positions(s: int) -> list[int]:
    """Mesh 2's vertex words at seq s (x0, y0, x1, y1, x2, y2)."""
    w = _f32_word
    if s == 1:
        return [w(0.0), w(0.0), w(32.0), w(0.0), w(0.0), w(32.0)]
    # from seq 2: vertex 0 is (NaN, -0.0), vertex 2's x a payload NaN; vertex 1 moves by 2 a seq
    x1 = {2: 34.0, 3: 36.0, 4: 38.0, 5: 38.0, 6: 40.0, 7: 42.0}[s]
    return [NAN_QUIET, NEG_ZERO, w(x1), w(0.0), NAN_PAYLOAD, w(32.0)]


def _mesh_aabb(s: int) -> list[float]:
    return [64.0 + 2.0 * s, -(32.0 + s), 0.0, 16.0 + s / 4.0, 16.0, 0.0]


def _mm1(s: int, n: int, version: int) -> dict:
    return g11.multimesh(version=version, instances=n, colors=True, custom=True,
                         buffer=g11.mm1_buffer(s, n))


def _mm2(s: int, version: int) -> dict:
    return g11.multimesh(version=version, instances=1, colors=False, custom=False,
                         buffer=g11.mm2_buffer(s, 1))


M1_B = {1: 1.25, 2: 1.5, 3: 1.75, 4: 2.0, 5: 2.25, 6: 2.5, 7: 3.0, 8: 3.5, 9: 4.0, 10: 4.0}
M1_COLOUR = {1: (255, 102, 0, 255), 2: (255, 103, 0, 255), 3: (255, 103, 0, 255)}
MM1_N = {1: 2, 2: 2, 3: 3, 4: 3, 5: 3, 6: 3, 7: 3, 8: 3, 9: 3, 10: 3}
MM1_S = {1: 1, 2: 2, 3: 3, 4: 4, 5: 5, 6: 5, 7: 7, 8: 8, 9: 9, 10: 10}


def predict_states() -> list[dict]:
    states = []
    for s in range(1, 11):
        m1_surface = (_mesh1_quad(M1_B[s], 0.5 - 0.25 * s, M1_COLOUR[s]) if s <= 3
                      else _mesh1_tri(M1_B[s]))
        meshes = {1: dict(g11.mini_mesh([m1_surface], version=s),
                          custom_aabb=_mesh_aabb(s))}
        if s <= 7:
            m2_seq = 4 if s == 5 else s  # unchanged at 5
            meshes[2] = dict(g11.mini_mesh([_mesh2_skin(_m2_positions(m2_seq), 3)],
                                           version=1 if s == 1 else 2 if s == 2 else m2_seq),
                             custom_aabb=[0.0, 0.0, 0.0, 32.0, 32.0, 0.0])
        state = g11.mini_state(meshes)
        commands = [g6.add_mesh(mid, g6.IDENTITY) for mid in sorted(meshes)]
        commands.append(g11.add_multimesh(1))
        multimeshes = {1: _mm1(MM1_S[s], MM1_N[s], version=MM1_S[s])}
        if s >= 8:
            commands.append(g11.add_multimesh(2))
            multimeshes[2] = _mm2(s, version=s)
        state["items"][1] = dict(state["items"][1], commands=commands,
                                 content_version=1 if s < 8 else 2)
        state["multimeshes"] = multimeshes
        state["particles"] = {}
        state["particle_emits"] = []
        states.append(state)
    return states


PREDICT_STATES = predict_states()

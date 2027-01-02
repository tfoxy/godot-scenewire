"""Write independent /24 rigid3d version 4 vectors into v4/, without the host encoder.

hello.txt    a browser's offer, with live coding and a window of its own size
replay.rs24  a session in a stretched window, then two pictures. In the second the
             camera has moved, object 7 and what only it used are gone, and object 8 is new
block.grg2   the two-surface mesh that both pictures name

The textures are version 3's texture.grt1 and small.grt1. The scene is stated once
more in rs-core/tests/rigid3d_scene_wire.rs and in the capture's
rs_live_rigid3d_scene_tests.h, each of which must agree with these bytes.
"""
import json
import struct
from pathlib import Path

from make_vectors import floats, words
from make_vectors_v3 import HELLO, MAGIC, SMALL, TEXTURE, name, picture, session

OUT = Path(__file__).with_name("v4")


def grg2(*surfaces):
    """Each surface is (positions, uvs, indices)."""
    out = b"GRG2\r\n\x1a\n" + words(len(surfaces))
    for positions, _, indices in surfaces:
        out += words(len(positions), len(indices))
    for positions, uvs, indices in surfaces:
        out += b"".join(floats(*p) for p in positions)
        out += b"".join(floats(*uv) for uv in uvs)
        out += words(*indices)
    return out


# A panel and a wedge. Coordinates above 4 and UVs outside 0 to 1.
BLOCK = grg2(
    ([(-6, 1, 0), (6, 1, 0), (6, -1, 0), (-6, -1, 0)],
     [(-1, 0), (2.5, 0), (2.5, 1), (-1, 1)], [0, 1, 2, 0, 2, 3]),
    ([(0, 2, 0.5), (1, 0, 0.5), (-1, 0, 0.5)], [(0.5, 0), (1, 1), (0, 1)], [0, 1, 2]))
PANEL = grg2(
    ([(-1, 1, 0), (1, 1, 0), (1, -1, 0), (-1, -1, 0)],
     [(0, 0), (1, 0), (1, 1), (0, 1)], [0, 1, 2, 0, 2, 3]))


def mesh(body, surfaces):
    return name(body) + words(len(body)) + bytes([surfaces])


def texture(body, width, height):
    return name(body) + words(len(body)) + struct.pack("<HH", width, height)


def material(color, tex=65535, offset=(0, 0), scale=(1, 1), limit=0.5, sides=0,
             repeat=0, sampling=0, transparency=0):
    return (floats(*color, *offset, *scale, limit)
            + struct.pack("<H4B", tex, sides, repeat, sampling, transparency))


def thing(number, basis, origin, mesh_index, *materials):
    return (words(number) + floats(*basis, *origin)
            + struct.pack(f"<{1 + len(materials)}H", mesh_index, *materials))


def world(camera, projection, *tables):
    return (floats(*camera, *projection) + struct.pack("<4H", *map(len, tables))
            + b"".join(b"".join(table) for table in tables))


IDENTITY = (1, 0, 0, 0, 1, 0, 0, 0, 1)
TURNED = (0, 0, 1, 0, 1, 0, -1, 0, 0)  # a quarter turn about Y
PROJECTION = (65.5, 0.05, 4000)
FLAT = material((0.5, 0.25, 1, 1))


def tiled(tex):
    return material((0.5, 0.5, 0.5, 1), tex, (0.25, 0.5), (4, -2), sides=1, repeat=1,
                    sampling=3)


FIRST = world(
    (*IDENTITY, 0, 40, 2.5), PROJECTION,
    [mesh(BLOCK, 2), mesh(PANEL, 1)],
    [texture(TEXTURE, 64, 64), texture(SMALL, 2, 2)],
    [FLAT, tiled(0), material((1, 1, 1, 0.75), 1, limit=0.25, sampling=1, transparency=1)],
    [thing(3, TURNED, (0, 0, -50), 0, 0, 1),
     thing(7, (-2, 0, 0, 0, 0.5, 0, 0, 0, 3), (1, 2, 3), 1, 2),  # mirrored and scaled
     thing(4000000000, (0,) * 9, (0, 0, -3), 0, 1, 0)])  # scaled to zero
SECOND = world(
    (*TURNED, 0, 41, 2.5), PROJECTION,
    [mesh(BLOCK, 2)], [texture(TEXTURE, 64, 64)], [FLAT, tiled(0)],
    [thing(3, TURNED, (0, 0, -50), 0, 0, 1),
     thing(8, IDENTITY, (0, 0, -4), 0, 1, 1),
     thing(4000000000, (0,) * 9, (0, 0, -3), 0, 1, 0)])


def stretched(meta):
    meta["rigid3d"] = 4
    meta["resources"]["payloads"][1] = "render-stream-mesh3d/2"
    meta["viewport"].update(
        logical_size=[960, 540], presentation_size=[1280, 720], host_window_size=[1280, 720],
        root_size_policy="presentation",
        stretch=dict(mode="viewport", aspect="keep", scale_mode="fractional"))


def main():
    OUT.mkdir(exist_ok=True)
    hello = json.loads(HELLO)
    del hello["rigid3d"]
    hello.update(receiver_kind="gsw-canvas", presentation_backing_w=2400,
                 presentation_backing_h=1080, presentation_css_w=800, presentation_css_h=360,
                 dpr_milli=3000, live_coding="zstd-base,zstd", rigid3d=4)
    (OUT / "hello.txt").write_text(json.dumps(hello, separators=(",", ":")))
    scale = 4 / 3
    (OUT / "replay.rs24").write_bytes(
        MAGIC
        + session(1, stretched, (0, 0, 960, 540), (0.25, 0.5, 0.75, 1),
                  (scale, 0, 0, scale, 0, 0))
        + picture(1, 10, FIRST, (0, 1, 0), 1) + picture(2, 20, SECOND, (1, 1, 0), 2))
    (OUT / "block.grg2").write_bytes(BLOCK)


if __name__ == "__main__":
    main()

"""Write independent /24 rigid3d version 3 vectors into v3/, without the host encoder.

The scene is one plate mesh, one 64x64 texture and two objects, A and B. Each
.rs24 file is the recording magic followed by length-prefixed WebSocket message
bodies, a session and then its transactions:

replay  states 0 to 4, as seq 1 to 5
retire  states 0, 1 and R
late    a new connection whose full picture is state 2
yaw     state 1 seen by a camera yawed +10 degrees about world Y
bounds  the largest legal world block, then the empty one
bad     one malformed record per rule, listed in bad.json
bad-index, size
        state 0, then a picture naming a payload that is refused on arrival:
        a second mesh, bad-index.grg1, or small.grt1 under another size
inline  a version 3 session, an ordinary one, then resource records
v3-grants
        replay's session with missing_resources omit, then solid
shared  one texture named by the 2D tables, the world or both
limit   sessions whose max_payload_bytes is the texture's length or one less,
        a HUD-only texture, and the pictures of a recovery under the smaller limit

bodies.bin holds length-prefixed payload bodies and bodies.json, in the same
order, the world entry each is checked against and the refusal expected.

expected.json says what each accepted picture holds. plate.grg1 and texture.grt1
are the payloads that the world blocks name.
"""
import hashlib
import json
import math
import re
import struct
from pathlib import Path

from make_vectors import IDENTITY_2D, IDENTITY_3D, floats, quad, record, words
from make_vectors import world as quad_world

OUT = Path(__file__).with_name("v3")
MAGIC = b"GRSO\r\n\x1a\n"
MAX_PAYLOAD = 16777216
PAYLOADS = ["render-stream-mesh/1", "render-stream-mesh3d/1",
            "render-stream-shader/1", "render-stream-texture/1"]


def plate():
    """Two panels facing +Z, the right one 0.5 nearer, UV over the whole plate."""
    positions = []
    for x0, x1, z in ((-1.5, 0, 0), (0, 1.5, 0.5)):
        # Top left, top right, bottom right, bottom left: clockwise from +Z.
        positions += [(x0, 1.5, z), (x1, 1.5, z), (x1, -1.5, z), (x0, -1.5, z)]
    uvs = [((x + 1.5) / 3, (1.5 - y) / 3) for x, y, _ in positions]
    indices = [0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7]
    return (b"GRG1\r\n\x1a\n" + words(len(positions), len(indices))
            + b"".join(floats(*p) for p in positions)
            + b"".join(floats(*uv) for uv in uvs)
            + words(*indices))


HOLE = (255, 0, 255, 0)
BLOCKS = [  # rows from the top
    [(255, 128, 0), (0, 255, 0), (128, 0, 255), (255, 255, 0)],
    [(0, 128, 255), (255, 0, 128), HOLE, (255, 255, 255)],
    [(128, 255, 0), (255, 0, 255), (0, 255, 128), (192, 192, 192)],
    [HOLE, (0, 0, 255), (255, 64, 64), (64, 64, 255)],
]


def grt1(width, height, pixels, format="RGBA8", mipmaps=False):
    meta = json.dumps(
        dict(type="texture-2d", format=format, width=width, height=height,
             mipmaps=mipmaps, data_bytes=len(pixels)),
        separators=(",", ":")).encode("ascii")
    return (b"GRT1\r\n\x1a\n" + words(len(meta)) + meta
            + words(len(pixels)) + bytes(pixels))


def texture():
    pixels = bytearray()
    for y in range(64):
        for x in range(64):
            color = BLOCKS[y // 16][x // 16]
            pixels += bytes(color if len(color) == 4 else (*color, 255))
    return grt1(64, 64, pixels)


PLATE = plate()
TEXTURE = texture()
SMALL = grt1(2, 2, [255] * 16)


def name(payload):
    return hashlib.sha256(payload).digest()


P = (name(PLATE), len(PLATE))
T = (name(TEXTURE), len(TEXTURE), 64, 64)
# Names of payloads no vector carries, for two-entry tables.
Q = (name(b"second mesh"), 88)
U = (name(b"second texture"), 16500, 64, 64)


def session(connection, edit=None, host_rect=(0, 0, 640, 360), clear=(0, 0, 0, 1),
            final=IDENTITY_2D):
    meta = dict(
        type="session", protocol="render-stream/24", session_id="2" * 32,
        stream=dict(stream_id=f"{connection:032x}", connection=connection,
                    transport="websocket", encoding="patch"),
        engine=dict(version_string="Godot Engine v4.5.1.stable.official",
                    sha256="0" * 64, display_server="headless",
                    rendering_driver="opengl3", rendering_method="gl_compatibility"),
        capture=dict(calibrator_version=8, hooks_planned=["canvas_item_add_rect"],
                     hooks_omitted=[]),
        viewport=dict(
            canvas_cull_mask=4294967295, root_canvas=1, logical_size=[640, 360],
            stretch=dict(mode="disabled", aspect="ignore", scale_mode="fractional"),
            stretch_applied_by="receiver", root_size_policy="observe",
            presentation_size=[640, 360], host_size_status="match",
            host_window_size=[640, 360], font_oversampling=1,
            snap_2d=dict(transforms=False, vertices=False),
        ),
        resources=dict(
            hash="sha256", payloads=list(PAYLOADS), delivery="out-of-band",
            inline_max_bytes=0, max_payload_bytes=MAX_PAYLOAD,
            permitted_formats=["RGBA8"], fetch="http",
            http_path="/resources/sha256/", auth="bearer",
            decode="off", texture_delivery=dict(mode="rgba", encoder=None),
            mesh_dynamic=dict(mode="off", frames=4, max_bytes=0),
        ),
        materials=dict(shader_policy="params"),
        features=dict(
            ops=["add_rect"], item_state=[], canvas_state=[], resources=[],
            unsupported_resources=[], observed_unsupported_ops=[], unobserved=[],
            publication="snapshot-or-patch",
        ),
        publication=dict(mode="every-frame", target_fps=None, credit_window=1),
        sabotage=None, adoption=None, viewports="off", rigid3d=3,
        missing_resources="omit",
    )
    if edit:
        edit(meta)
    return record(meta, [
        ("clear_color", "f32", 4, floats(*clear)),
        ("root_canvas_xform", "f32", 4, floats(*IDENTITY_2D)),
        ("host_visible_rect", "f32", 4, floats(*host_rect)),
        ("host_final_xform", "f32", 4, floats(*final)),
        ("content_scale_factor", "f32", 4, floats(1)),
    ])


# Scene: states 0 to 4 and R. An object is (name, origin, texture or None, color).
RED, BLUE, WHITE, CYAN = (1, 0, 0), (0, 0, 1), (1, 1, 1), (0, 1, 1)


def a(textured):
    return ("A", (0, 0, -3), "T" if textured else None, WHITE if textured else RED)


def b(textured):
    return ("B", (2, 0, -5), "T" if textured else None, CYAN if textured else BLUE)


STATES = {
    "0": ([a(False), b(False)], (0, 1, 0)),
    "1": ([a(True), b(False)], (1, 1, 0)),
    "2": ([a(True), b(True)], (0, 1, 1)),
    "3": ([b(True)], (1, 1, 1)),
    "4": ([b(False)], (1, 0, 1)),
    "R": ([a(False), b(False)], (1, 128 / 255, 0)),
}


def pose(origin, yaw=0, scale=1):
    c, s = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
    basis = (c, 0, s, 0, 1, 0, -s, 0, c) if yaw else IDENTITY_3D
    return floats(*(v * scale for v in basis), *origin)


def mesh_entry(mesh):
    return mesh[0] + words(mesh[1])


def texture_entry(entry):
    return entry[0] + words(entry[1]) + struct.pack("<HH", entry[2], entry[3])


def thing(mesh=0, kind=1, color=RED, tex=255, origin=(0, 0, -3), basis=None):
    return ((basis or pose(origin)) + bytes([mesh, kind]) + floats(*color)
            + bytes([tex]))


def world(meshes, textures, objects, camera=None, projection=(90, 0.1, 20),
          counts=(None, None, None)):
    out = (camera or pose((0, 0, 0))) + floats(*projection)
    tables = ([mesh_entry(m) for m in meshes],
              [texture_entry(t) for t in textures], objects)
    for entries, count in zip(tables, counts):
        out += bytes([len(entries) if count is None else count]) + b"".join(entries)
    return out


def state_world(state, yaw=0):
    objects, _ = STATES[state]
    textured = any(tex for _, _, tex, _ in objects)
    return world(
        [P] if objects else [], [T] if textured else [],
        [thing(0, 2 if tex else 1, color, 0 if tex else 255, origin)
         for _, origin, tex, color in objects],
        camera=pose((0, 0, 0), yaw),
    )


def picture(seq, frame, world_bytes, hud, version, meta_edit=None, draws=(),
            full=None):
    """`hud` is an RGB color and `version` the item's content version. `draws`
    lists 2D texture ids, each drawn as a textured rect after the HUD's."""
    full = seq == 1 if full is None else full
    canvases = [dict(id=1, origin="root-query", role="root", attached=True,
                     layer=0, sublayer=0, items=[1])] if full else []
    items = [dict(
        id=1, origin="created", parent=dict(kind="canvas", id=1), children=[],
        visible=True, draw_index=0, z_index=0, z_relative=True, behind=False,
        clip=False, custom_rect=False, visibility_layer=4294967295,
        texture_filter="default", texture_repeat="default", material=None,
        use_parent_material=False, instance_params=[], canvas_group=None,
        copy_to_backbuffer=None, content_version=version,
        commands=[dict(op="add_rect", aa=False, f=0)]
        + [dict(op="add_texture_rect", tex=tex, tile=False, transpose=False,
                f=8 * at) for at, tex in enumerate(draws, 1)],
    )]
    meta = dict(
        type="transaction", seq=seq, frame=frame,
        encoding="full" if full else "patch", base_seq=None if full else seq - 1,
        status="ok", failures=[], unsupported=[] if full else None,
        default_texture_filter="nearest", default_texture_repeat="disabled",
        removed_canvases=[], removed_items=[], removed_textures=[],
        removed_meshes=[], removed_shaders=[], removed_materials=[],
        canvases=canvases, items=items, textures=[], meshes=[], shaders=[], materials=[],
        predict_check="ef46db3751d8e999",  # XXH64(seed 0) of the empty predicted blocks.
    )
    if meta_edit:
        meta_edit(meta)
    blocks = [
        ("item_f32", "f32", 4, floats(*IDENTITY_2D, *([1] * 8), 0, 0, 0, 0)),
        ("canvas_f32", "f32", 4, floats(*IDENTITY_2D, 1, 1, 1, 1) if full else b""),
        ("cmd_f32", "f32", 4, floats(308, 148, 24, 12, *hud, 1)
         + floats(0, 0, 16, 16, 1, 1, 1, 1) * len(draws)),
        ("cmd_i32", "i32", 4, b""),
        ("mesh_f32", "f32", 4, b""),
        ("param_f64", "f64", 8, b""),
        ("backbuffer_f32", "f32", 4, b""),
        ("mesh_u8", "u8", 1, b""),
        ("mm_f32", "f32", 4, b""),
    ]
    if world_bytes is not None:
        blocks.append(("rigid3d", "u8", 1, world_bytes))
    return record(meta, blocks)


def expectation(state, yaw=0):
    objects, hud = STATES[state]
    names = {"T": T[0].hex(), None: None}
    return dict(
        state=state, hud=[*hud, 1], camera_yaw=yaw,
        meshes=[P[0].hex()] if objects else [],
        textures=[T[0].hex()] if any(o[2] for o in objects) else [],
        objects=[dict(object=obj, origin=origin, color=color, texture=names[tex])
                 for obj, origin, tex, color in objects],
    )


def write(file, data):
    (OUT / file).write_bytes(data)


def replay(file, connection, states, yaw=0):
    pictures = [picture(seq, 10 * seq, state_world(s, yaw), STATES[s][1], seq)
                for seq, s in enumerate(states, 1)]
    write(file + ".rs24", MAGIC + session(connection) + b"".join(pictures))
    return [expectation(s, yaw) for s in states]


def document(value):
    """JSON as the repository's formatter writes it: a short list on one line."""
    text = json.dumps(value, indent=2)

    def joined(match):
        line = "[" + " ".join(v.strip() for v in match[1].strip().split("\n")) + "]"
        before = text[text.rfind("\n", 0, match.start()) + 1:match.start()]
        comma = text[match.end():match.end() + 1] == ","
        return line if len(before) + len(line) + comma <= 80 else match[0]

    # The second pass joins a list of the lists that the first one joined.
    for _ in range(2):
        text = re.sub(r"\[\n((?:[^][{}]|\[[^][{}\n]*\])*)\]", joined, text)
    return (text + "\n").encode("ascii")


def block_lengths():
    return {63 + 36 * m + 40 * t + 63 * o
            for m in range(3) for t in range(3) for o in range(5)}


def bad_cases():
    """(name, kind, expected code, record). Transactions follow replay's session."""
    cases = []

    def grant(label, code="rigid3d-grant", edit=None, **kwargs):
        cases.append((label, "session", code, session(9, edit, **kwargs)))

    def resources(**changes):
        return lambda meta: meta["resources"].update(changes)

    def put(**changes):
        return lambda meta: meta.update(changes)

    grant("version-2", edit=put(rigid3d=2))
    grant("version-1-at-a-version-3-receiver", edit=version_1)
    grant("payload-missing", edit=resources(
        payloads=[p for p in PAYLOADS if p != "render-stream-mesh3d/1"]))
    grant("payload-extra", edit=resources(payloads=PAYLOADS + ["render-stream-z/1"]))
    grant("payload-doubled", edit=resources(
        payloads=PAYLOADS[:2] + PAYLOADS[1:]))
    grant("payload-out-of-order", code="meta-schema", edit=resources(
        payloads=[PAYLOADS[1], PAYLOADS[0], *PAYLOADS[2:]]))
    grant("inline-delivery", edit=resources(
        delivery="inline", inline_max_bytes=MAX_PAYLOAD, fetch="none",
        http_path=None, auth="none"))
    grant("mixed-delivery", edit=resources(delivery="mixed", inline_max_bytes=1))
    grant("directory-fetch", edit=resources(fetch="directory", http_path=None))
    grant("no-bearer-auth", edit=resources(auth="none"))
    grant("credit-window-2", edit=lambda m: m["publication"].update(credit_window=2))
    grant("file-stream", edit=lambda m: m["stream"].update(
        transport="file", connection=None))
    grant("presentation-800x600", host_rect=(0, 0, 800, 600),
          edit=lambda m: m["viewport"].update(
              logical_size=[800, 600], presentation_size=[800, 600],
              host_window_size=[800, 600]))
    grant("clear-color-red", clear=(1, 0, 0, 1))

    hud, version = STATES["1"][1], 1

    def bad_world(label, data, code="rigid3d-world"):
        cases.append((label, "transaction", code, picture(1, 10, data, hud, version)))

    flat = thing()
    cut = thing(kind=2, color=WHITE, tex=0)
    good = world([P], [T], [cut, flat])

    bad_world("block-short", good[:-1], "rigid3d-count")
    bad_world("block-long", good + b"\0", "rigid3d-count")
    bad_world("block-of-version-1", bytes(164), "rigid3d-count")
    bad_world("counts-do-not-fill-the-block",
              world([P], [T], [cut, flat], counts=(None, None, 1)))
    bad_world("three-meshes", world([P], [T], [cut, flat], counts=(3, None, None)))
    bad_world("three-textures", world([P], [T], [cut, flat], counts=(None, 3, None)))
    bad_world("five-objects", world([P], [T], [cut, flat], counts=(None, None, 5)))
    bad_world("camera-scaled", world([P], [T], [cut, flat],
                                     camera=pose((0, 0, 0), scale=1.001)))
    bad_world("camera-fov", world([P], [T], [cut, flat], projection=(89, 0.1, 20)))
    bad_world("object-scaled", world(
        [P], [], [thing(basis=pose((0, 0, -3), scale=1.001))]))
    bad_world("object-origin-outside", world([P], [], [thing(origin=(33, 0, 0))]))
    bad_world("duplicate-mesh", world([P, P], [], [thing(0), thing(1)]))
    bad_world("duplicate-texture", world(
        [P], [T, T], [cut, thing(kind=2, color=WHITE, tex=1)]))
    bad_world("unused-mesh", world([P, Q], [], [thing()]))
    bad_world("unused-texture", world([P], [T], [flat]))
    bad_world("mesh-order", world([P, Q], [], [thing(1), thing(0)]))
    bad_world("texture-order", world(
        [P], [T, U],
        [thing(kind=2, color=WHITE, tex=1), thing(kind=2, color=WHITE, tex=0)]))
    bad_world("mesh-index-range", world([P], [], [thing(), thing(1)]))
    bad_world("material-kind-0", world([P], [], [thing(kind=0)]))
    bad_world("material-kind-3", world([P], [], [thing(kind=3)]))
    bad_world("color-above-1", world([P], [], [thing(color=(1.001, 0, 0))]))
    bad_world("color-negative", world([P], [], [thing(color=(0, -0.001, 0))]))
    bad_world("color-nan", world([P], [], [thing(color=(0, 0, math.nan))]))
    bad_world("flat-with-texture", world([P], [T], [cut, thing(tex=0)]))
    bad_world("cutout-without-texture", world([P], [], [thing(kind=2)]))
    bad_world("texture-index-range", world(
        [P], [T], [cut, thing(kind=2, tex=1)]))
    for label, width, height in (("texture-width-0", 0, 64),
                                 ("texture-width-257", 257, 64),
                                 ("texture-height-0", 64, 0),
                                 ("texture-height-257", 64, 257)):
        bad_world(label, world([P], [(T[0], T[1], width, height)], [cut]))
    bad_world("mesh-over-max-payload", world([(P[0], MAX_PAYLOAD + 1)], [], [flat]))
    bad_world("texture-over-max-payload",
              world([P], [(T[0], MAX_PAYLOAD + 1, 64, 64)], [cut]))
    bad_world("world-missing", None, "rigid3d-transaction")
    cases.append(("capture-failure", "transaction", "rigid3d-transaction", picture(
        1, 10, good, hud, version,
        lambda m: m.update(status="capture-failure", failures=[
            dict(reason="root-query-failed", detail="fixture")]))))

    for label, _, code, _ in cases:
        assert code != "rigid3d-count" or label.startswith("block-")
    assert {len(good) - 1, len(good) + 1, 164}.isdisjoint(block_lengths())
    return cases


def grg1(positions, uvs, indices, magic=b"GRG1\r\n\x1a\n"):
    return (magic + words(len(positions), len(indices))
            + b"".join(floats(*p) for p in positions)
            + b"".join(floats(*uv) for uv in uvs)
            + words(*indices))


def next_after(value, step):
    """The binary32 value `step` representations further from zero."""
    bits = struct.unpack("<I", struct.pack("<f", value))[0]
    return struct.unpack("<f", struct.pack("<I", bits + step))[0]


# The smallest legal mesh, with every position and UV limit in it.
SMALLEST = dict(
    positions=[[-4, -4, -4], [4, 4, 4], [4, -4, 0]],
    uvs=[[0, 0], [1, 1], [1, 0]],
    indices=[0, 1, 2],
)


def largest_mesh():
    positions = [[i % 9 - 4, i // 9 % 9 - 4, 0] for i in range(1024)]
    uvs = [[i % 5 / 4, i % 3 / 2] for i in range(1024)]
    return positions, uvs, [i % 1024 for i in range(3072)]


def body_cases():
    """(case, body). A case without a `code` is accepted."""
    cases = []

    def case(label, kind, body, code=None, entry=None, **facts):
        named = entry or (name(body), len(body), 64, 64)
        entry = dict(hash=named[0].hex(), len=named[1])
        if kind == "texture":
            entry.update(width=named[2], height=named[3])
        cases.append((dict(name=label, kind=kind, code=code, entry=entry, **facts),
                      body))

    def mesh(label, code=None, entry=None, positions=None, uvs=None,
             indices=None, **kwargs):
        body = grg1(
            SMALLEST["positions"] if positions is None else positions,
            SMALLEST["uvs"] if uvs is None else uvs,
            SMALLEST["indices"] if indices is None else indices, **kwargs)
        case(label, "mesh", body, code, entry)

    def vertex(table, at, value):
        rows = [list(row) for row in SMALLEST[table]]
        rows[2][at] = value
        return {table: rows}

    case("mesh-plate", "mesh", PLATE)
    case("mesh-smallest", "mesh", grg1(**SMALLEST), **SMALLEST)
    positions, uvs, indices = largest_mesh()
    case("mesh-largest", "mesh", grg1(positions, uvs, indices),
         vertex_count=1024, index_count=3072, last_position=positions[-1],
         last_uv=uvs[-1], last_index=indices[-1])

    good = grg1(**SMALLEST)
    mesh("mesh-magic", "payload-magic", magic=b"GRM1\r\n\x1a\n")
    case("mesh-header-cut", "mesh", good[:15], "payload-length")
    mesh("mesh-2-vertices", "payload-size", positions=[[0, 0, 0]] * 2,
         uvs=[[0, 0]] * 2, indices=[0, 1, 0])
    mesh("mesh-1025-vertices", "payload-size", positions=[[0, 0, 0]] * 1025,
         uvs=[[0, 0]] * 1025)
    mesh("mesh-0-indices", "payload-size", indices=[])
    mesh("mesh-4-indices", "payload-size", indices=[0, 1, 2, 0])
    mesh("mesh-3075-indices", "payload-size", indices=[0, 1, 2] * 1025)
    case("mesh-one-byte-short", "mesh", good[:-1], "payload-length")
    case("mesh-one-byte-long", "mesh", good + b"\0", "payload-length")
    mesh("mesh-position-above-4", "payload-value",
         **vertex("positions", 0, next_after(4, 1)))
    mesh("mesh-position-below-minus-4", "payload-value",
         **vertex("positions", 2, next_after(-4, 1)))
    mesh("mesh-position-nan", "payload-value", **vertex("positions", 1, math.nan))
    mesh("mesh-position-infinite", "payload-value",
         **vertex("positions", 1, math.inf))
    mesh("mesh-uv-above-1", "payload-value", **vertex("uvs", 0, next_after(1, 1)))
    mesh("mesh-uv-below-0", "payload-value",
         **vertex("uvs", 1, next_after(-0.0, 1)))
    mesh("mesh-uv-nan", "payload-value", **vertex("uvs", 0, math.nan))
    mesh("mesh-index-equals-count", "payload-index", indices=[0, 1, 2, 0, 3, 2])
    mesh("mesh-index-largest-u32", "payload-index", indices=[0, 1, 0xFFFFFFFF])

    # The body is a legal mesh in both, and differs from the named one.
    changed = bytearray(PLATE)
    changed[16:20] = floats(-1.25)
    case("mesh-wrong-bytes", "mesh", bytes(changed), "resource-hash", entry=P)
    case("mesh-wrong-length", "mesh", good, "payload-length", entry=P)

    case("texture-scene", "texture", TEXTURE, entry=T)
    wide = grt1(2, 1, bytes([255, 0, 0, 255, 0, 255, 0, 255]))
    case("texture-2x1", "texture", wide, entry=(name(wide), len(wide), 2, 1),
         pixels=[255, 0, 0, 255, 0, 255, 0, 255])

    def texture_case(label, body, code, width=64, height=64):
        case(label, "texture", body, code,
             entry=(name(body), len(body), width, height))

    texture_case("texture-narrower", grt1(32, 64, bytes(32 * 64 * 4)),
                 "payload-shape")
    texture_case("texture-shorter", grt1(64, 32, bytes(64 * 32 * 4)),
                 "payload-shape")
    texture_case("texture-sides-swapped", wide, "payload-shape", 1, 2)
    texture_case("texture-rgb8", grt1(64, 64, bytes(64 * 64 * 3), "RGB8"),
                 "payload-shape")
    mips = sum((64 >> level) ** 2 for level in range(7)) * 4
    texture_case("texture-mipmaps",
                 grt1(64, 64, bytes(mips), mipmaps=True), "payload-shape")
    texture_case("texture-is-a-mesh", PLATE, "payload-magic")
    texture_case("texture-data-short",
                 grt1(64, 64, bytes(64 * 64 * 4 - 4)), "payload-size")
    repainted = bytearray(TEXTURE)
    repainted[-4] ^= 1
    case("texture-wrong-bytes", "texture", bytes(repainted), "resource-hash",
         entry=T)
    case("texture-wrong-length", "texture", TEXTURE + b"\0", "payload-length",
         entry=T)
    return cases


def out_of_range():
    """The smallest mesh with an index equal to its vertex count."""
    return grg1(SMALLEST["positions"], SMALLEST["uvs"], [0, 1, 2, 0, 3, 2])


def refused_on_arrival(file, connection, meshes, textures, objects):
    """State 0, then a picture with the HUD of state 1 that names a bad payload."""
    write(file + ".rs24", MAGIC + session(connection)
          + picture(1, 10, state_world("0"), STATES["0"][1], 1)
          + picture(2, 20, world(meshes, textures, objects,
                                 camera=pose((0, 0, 0))), STATES["1"][1], 2))


def resource(payload, named=None):
    meta = dict(type="resource", hash=(named or name(payload)).hex(),
                bytes=len(payload))
    return record(meta, [("payload", "u8", 1, payload)])


def version_1(meta):
    meta["rigid3d"] = 1
    del meta["missing_resources"]


def ordinary(meta):
    del meta["rigid3d"], meta["missing_resources"]
    meta["resources"]["payloads"] = [
        p for p in PAYLOADS if p != "render-stream-mesh3d/1"]


def shared():
    """T in the 2D texture table and in the world, dropped by each in turn."""
    def add(texture_id, entry, entry_version=1):
        def edit(meta):
            meta["textures"] = [dict(
                id=texture_id, origin="created", adopted_content=None,
                kind="image", status="ok", reason=None, version=entry_version,
                hash=entry[0].hex(), format="RGBA8", source_format=None,
                width=entry[2], height=entry[3], mipmaps=False,
                payload_bytes=entry[1], variants=[], canvas=None)]
        return edit

    def remove(texture_id):
        return lambda meta: meta.update(removed_textures=[texture_id])

    def step(seq, state, version, edit=None):
        return picture(seq, 10 * seq, state_world(state), STATES[state][1],
                       version, edit)

    return [
        step(1, "1", 1, add(1, T)),     # both name T
        step(2, "4", 2),                # the 2D table only
        step(3, "4", 2, remove(1)),     # neither
        step(4, "2", 3, add(1, T, 2)),  # refused: id 1 comes back
        step(4, "4", 2),                # neither
        step(5, "2", 3, add(2, T)),     # both
        step(6, "2", 3, remove(2)),     # the world only
        step(7, "4", 4, add(1, U, 2)),  # refused: id 1 comes back
        step(7, "4", 4),                # neither
    ]


def drawn():
    """T in the world and drawn by the 2D HUD, dropped by each in turn, then a
    picture that waits for a second 2D texture and names T nowhere."""
    def table(add=(), remove=()):
        def edit(meta):
            meta["textures"] = [dict(
                id=texture_id, origin="created", adopted_content=None,
                kind="image", status="ok", reason=None, version=1,
                hash=entry[0].hex(), format="RGBA8", source_format=None,
                width=entry[2], height=entry[3], mipmaps=False,
                payload_bytes=entry[1], variants=[], canvas=None)
                for texture_id, entry in add]
            meta["removed_textures"] = list(remove)
        return edit

    def step(seq, state, version, draws, edit=None):
        return picture(seq, 10 * seq, state_world(state), STATES[state][1],
                       version, edit, draws)

    small = (name(SMALL), len(SMALL), 2, 2)
    return [
        step(1, "1", 1, [1], table(add=[(1, T)])),  # both
        step(2, "4", 1, [1]),                       # the 2D item only
        step(3, "2", 1, [1]),                       # both again
        step(4, "4", 2, [2], table(add=[(2, small)], remove=[1])),  # neither
    ]


def limit():
    """Messages 0 to 3 are sessions: the limit at the texture's length, then one
    below it for version 3, an ordinary session and version 1. 4 to 6 are one
    full picture for each of the three kinds, whose 2D table alone names T. 7 to
    12 are a recovery under the smaller limit: a full picture, a patch with a
    wrong predict_check, a patch with an oversized mesh entry, one with an
    oversized texture entry, a valid patch and the full picture after it."""
    below = len(TEXTURE) - 1

    def capped(value, edit=None):
        def apply(meta):
            meta["resources"].update(max_payload_bytes=value)
            if edit:
                edit(meta)
        return apply

    def hud_texture(meta):
        meta["textures"] = [dict(
            id=1, origin="created", adopted_content=None, kind="image",
            status="ok", reason=None, version=1, hash=T[0].hex(),
            format="RGBA8", source_format=None, width=T[2], height=T[3],
            mipmaps=False, payload_bytes=T[1], variants=[], canvas=None)]

    def wrong_prediction(meta):
        meta["predict_check"] = "0" * 16

    def step(seq, world_bytes, meta_edit=None, full=None, draws=()):
        return picture(seq, 10 * seq, world_bytes, STATES["0"][1], 1,
                       meta_edit, draws, full)

    big_mesh = world([(name(b"second mesh"), len(TEXTURE))], [], [thing()])
    return [
        session(12, capped(len(TEXTURE))),
        session(13, capped(below)),
        session(14, capped(below, ordinary)),
        session(15, capped(below, version_1)),
        step(1, state_world("0"), hud_texture, draws=[1]),
        step(1, None, hud_texture, draws=[1]),
        step(1, quad_world(0, [quad(0, -2, 0.5, 1)]), hud_texture, draws=[1]),
        step(1, state_world("0")),
        step(2, state_world("0"), wrong_prediction),
        step(3, big_mesh),
        step(3, state_world("1")),
        step(3, state_world("0")),
        step(4, state_world("0"), full=True),
    ]


HELLO = (
    '{"type":"hello","protocol":"render-stream/24","receiver":"godot-receiver",'
    '"receiver_kind":"native","credit_stage":"submitted","credit_window":1,'
    '"inbound_buffer_bytes":16777216,"token":null,"manifest_sha256":null,'
    '"presentation_backing_w":640,"presentation_backing_h":360,'
    '"presentation_css_w":640,"presentation_css_h":360,"dpr_milli":1000,'
    '"texture_encodings":"decoded","gpu_formats":"none","rigid3d":3}\n'
)


def main():
    OUT.mkdir(exist_ok=True)
    write("hello.txt", HELLO.encode("ascii"))
    write("plate.grg1", PLATE)
    write("texture.grt1", TEXTURE)
    write("small.grt1", SMALL)
    expected = {
        "replay": replay("replay", 1, ["0", "1", "2", "3", "4"]),
        "late": replay("late", 2, ["2"]),
        "yaw": replay("yaw", 3, ["1"], yaw=10),
        "retire": replay("retire", 4, ["0", "1", "R"]),
    }

    largest = world(
        [P, Q], [T, U],
        [thing(0, 2, WHITE, 0), thing(1, 2, CYAN, 1, (2, 0, -5)),
         thing(0, 1, RED, 255, (-2, 0, -5)), thing(1, 1, BLUE, 255, (0, 2, -5))])
    assert len(largest) == 467 == max(block_lengths())
    empty = world([], [], [])
    write("bounds.rs24", MAGIC + session(5)
          + picture(1, 10, largest, STATES["0"][1], 1)
          + picture(2, 20, empty, STATES["1"][1], 2))

    cases = bad_cases()
    write("bad.rs24", MAGIC + b"".join(case[3] for case in cases))
    write("bad.json", document(
        [dict(name=n, kind=k, code=c) for n, k, c, _ in cases]))
    write("expected.json", document(expected))

    write("inline.rs24", MAGIC + session(7) + session(8, ordinary)
          + resource(TEXTURE) + resource(TEXTURE, Q[0]) + resource(PLATE))
    write("v3-grants.rs24", MAGIC + b"".join(
        session(1, lambda meta, mode=mode: meta.update(missing_resources=mode))
        for mode in ("omit", "solid")))
    write("shared.rs24", MAGIC + session(6) + b"".join(shared()))
    write("drawn.rs24", MAGIC + session(9) + b"".join(drawn()))
    write("limit.rs24", MAGIC + b"".join(limit()))

    bad_mesh = out_of_range()
    write("bad-index.grg1", bad_mesh)
    refused_on_arrival(
        "bad-index", 10, [P, (name(bad_mesh), len(bad_mesh))], [],
        [thing(0, origin=(0, 0, -3)),
         thing(1, color=BLUE, origin=(2, 0, -5))])
    refused_on_arrival(
        "size", 11, [P], [(name(SMALL), len(SMALL), 64, 64)],
        [thing(0, 2, WHITE, 0, (0, 0, -3)),
         thing(0, color=BLUE, origin=(2, 0, -5))])

    bodies = body_cases()
    write("bodies.bin", b"".join(words(len(body)) + body for _, body in bodies))
    write("bodies.json", document([case for case, _ in bodies]))


if __name__ == "__main__":
    main()

"""One set of mesh inputs for the Godot reference and the /24 golden writer."""
import copy
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "protocol/golden-24"))
import skeleton_cases as sk
from skeleton_cases import IDENTITY, canvas, g6, instances

SHADER = "shader_type canvas_item;\nvoid vertex() { VERTEX.x += VERTEX.y * 0.25; }\n"
CASES = ("base", "item", "group", "vertex", "eight")
SIZE = 96


def surface(points, uvs, indices, skin, slots):
    fmt = (1 | g6.ARRAY_FLAG_USE_2D_VERTICES | (1 << 4) | (1 << 12)
           | g6.ARRAY_FORMAT_BONES | g6.ARRAY_FORMAT_WEIGHTS)
    if slots == 8:
        fmt |= 1 << 27
    layout = ("triangles", fmt, len(points), len(indices))
    xs, ys = zip(*points)
    bounds = [min(xs), min(ys), 0, max(xs) - min(xs), max(ys) - min(ys), 0]
    data = g6.build_mesh_payload(*layout, g6.positions_f32(points), g6.positions_f32(uvs),
                                 struct.pack(f"<{len(skin)}H", *skin),
                                 struct.pack(f"<{len(indices)}H", *indices), bounds, [1, 1, 0, 0])
    return g6.mesh_surface(g6.payload_sha256(data), len(data), *layout), data


def head(inline):
    meta, blocks = canvas.session(41, grant=sk.GRANT, viewports="off",
                                  delivery="inline" if inline else "out-of-band")
    if inline:
        for key in ("logical_size", "presentation_size", "host_window_size"):
            meta["viewport"][key] = [256, 256]
        blocks[0] = g6.f32s([0, 0, 0, 1])
        blocks[2] = g6.f32s([0, 0, 256, 256])
    return meta, blocks


def recording(out, case):
    slots = 8 if case == "eight" else 4
    item = [1, 0, 0, 1, 128, 128]
    if case == "item":
        item = [0, 1, -1, 0, 113, 136]
    base = [0, 2, -1, 0, 118, 122]
    # Isolate the vertex shader from the mesh command transform.
    command = IDENTITY if case == "vertex" else [1, 0, 0, 1, 8, -5]
    bones = [IDENTITY, [1, 0.25, 0, 1, 12, -18], [1, 0, 0, 1, -35, 36]]
    points, uvs, indices, skin = [], [], [], []
    for y in range(3):
        for x in range(3):
            points.append([48 * (x - 1), 48 * (y - 1)])
            uvs.append([x / 2, y / 2])
            w = [0, 21845, 65535][x]
            skin += [0, 0, 0, 1] + [2] * (slots - 4)
            skin += [65535 - w, 0, 0, w] + [16383] * (slots - 4)
            if x < 2 and y < 2:
                i = 3 * y + x
                indices += [i, i + 1, i + 3, i + 3, i + 1, i + 4]
    mesh, payload = surface(points, uvs, indices, skin, slots)
    rgba = bytes(c for y in range(SIZE) for x in range(SIZE)
                 for c in (40 + x // 16 * 40, 40 + y // 16 * 40, 200, 255))
    texture = g6.build_payload("RGBA8", SIZE, SIZE, False, rgba)
    draw = instances.mini_state({1: instances.mini_mesh([mesh])})
    body = draw["items"][1]
    body.update(xform=item, skeleton=1, commands=[g6.add_mesh(1, command, tex=1)])
    resources = [texture, payload]
    if case == "group":
        parent = dict(body, xform=IDENTITY, commands=[], children=[1],
                      canvas_group=instances.g10.canvas_group("transparent", fit_empty=True, fit_margin=48.0))
        del parent["skeleton"]
        draw["items"][2] = parent
        body["parent"] = ("item", 2)
        draw["canvases"][1]["items"] = [2]
    if case == "vertex":
        shader = g6.build_shader_payload(SHADER)
        resources.append(shader)
        draw["shaders"][1] = g6.shader(version=1, hash=g6.payload_sha256(shader),
                                      payload_bytes=len(shader))
        draw["materials"][1] = g6.material(version=1, shader=1)
        body["material"] = 1
    state = canvas.state(draw, {1: canvas.image(texture, "RGBA8", SIZE, SIZE)}, clear=[0, 0, 0, 1])
    state["skeletons"] = {1: base + IDENTITY * len(bones)}
    # Render the same geometry detached, at rest, then with a pose-only patch.
    detached = copy.deepcopy(state)
    detached["skeletons"].clear()
    del detached["draw"]["items"][1]["skeleton"]
    posed = dict(state, skeletons={1: base + sum(bones, [])})
    records = [head(True), *map(canvas.resource, resources), sk.transaction(1, None, detached),
               sk.transaction(2, detached, state), sk.transaction(3, state, posed)]
    data, _ = sk.assemble(records, companions=False)
    (out / f"{case}.rs24").write_bytes(data)
    (out / "texture.rgba").write_bytes(rgba)
    return dict(name=case, slots=slots, base=base, bones=bones, item=item, command=command,
                points=points, uvs=uvs, skin=skin, indices=indices, shader=SHADER)


if __name__ == "__main__":
    directory = Path(sys.argv[1])
    cases = [recording(directory, name) for name in CASES]
    (directory / "cases.json").write_text(json.dumps(cases))

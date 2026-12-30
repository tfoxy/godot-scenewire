"""One set of scene inputs for the /24 golden writer and the mobile renderer."""
import copy
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "protocol/golden-24"))
from light_cases import GRANT, IDENTITY, canvas, g6, light, skeleton, transaction
from wire import assemble

CASES = ("modes", "group", "surface", "cached", "replace", "normal", "limit", "masks", "z", "layers",
         "covered", "groups", "transforms")
CLEAR = [0, 0, 0, 1]
COLOR = [0.25, 0.375, 0.4375, 1]
LIGHT = [1, 0.5, 0.25, 1]
SHADER = """shader_type canvas_item;
void fragment() { COLOR.rgb *= vec3(0.5, 1.0, 0.8); }
"""
HIGH = 1 << 31


def scene(name):
    masks = [1, 0, 1, 0]
    modes = ["normal"] * 4
    if name == "modes":
        masks = [1, 1, 1, 0]
        modes = ["light_only", "unshaded", "normal", "light_only"]
    if name == "masks":
        masks = [2 | 4, 4, HIGH, 0]
    if name in ("z", "layers"):
        masks = [1] * 4
    items = [dict(rect=[8 + i * 64, 80, 48, 96], mask=masks[i], mode=modes[i],
                  z=i - 2 if name == "z" else 0, layer=i - 2 if name == "layers" else 0)
             for i in range(4)]
    if name == "covered":
        items.append(dict(items[1], rect=items[1]["rect"][:]))
    if name == "transforms":
        for item in items:
            x, y, w, h = item["rect"]
            item["rect"] = [(x - 4) * 2, (y - 8) // 2, w * 2, h // 2]
    lights = [dict(color=LIGHT, mask=HIGH | 2 if name == "masks" else 1,
                   blend="add", z=[-1, 0] if name == "z" else [-100, 100],
                   layers=[-1, 0] if name == "layers" else [-100, 100])]
    if name == "limit":
        lights = [dict(lights[0], blend="mix", color=[0, 0, 1, 1]) for _ in range(14)]
        lights.append(dict(lights[0], color=[1, 0, 0, 1]))
        lights.append(dict(lights[0], blend="mix", color=[0, 1, 0, 1]))
    return dict(name=name, items=items, lights=lights, color=COLOR, shader=SHADER,
                texture=[64, 224, 160, 255] if name == "replace" else [255] * 4,
                normal=[200, 128, 255, 255], diffuse=[84, 110, 146, 255])


def recording(out, row):
    name = row["name"]
    head, blocks = canvas.session(53, grant=GRANT, viewports="on" if name == "surface" else "off",
                                  delivery="inline")
    for key in ("logical_size", "presentation_size", "host_window_size"):
        head["viewport"][key] = [256, 256]
    blocks[0] = g6.f32s(CLEAR)
    blocks[2] = g6.f32s([0, 0, 256, 256])
    draw = skeleton.instances.mini_state({})
    template = dict(draw["items"].pop(1), xform=IDENTITY)
    canvases = draw["canvases"]
    canvases[1]["items"] = []
    textures, resources, viewports = {}, [], {}
    target = 1
    if name == "surface":
        target = 2
        canvases[2] = g6.canvas_entry([], attached=False)
        viewport, _ = skeleton.states(True)[0]["viewports"][1]
        viewport.update(size=[256, 256], canvases=[[2, 0, 0]])
        viewports[1] = (viewport, IDENTITY * 2)
        textures[4] = canvas.viewport_texture(1)
        draw["items"][6] = dict(template, commands=[g6.add_texture_rect(4, False, False, [0, 0, 256, 256])])
        canvases[1]["items"] = [6]

    def image(tid, size, rgba, version=1):
        payload = g6.build_payload("RGBA8", size, size, False, bytes(rgba) * size**2)
        resources.append(payload)
        textures[tid] = canvas.image(payload, "RGBA8", size, size, version=version)

    def material(mid, code, builtin=None):
        data = g6.build_shader_payload(code)
        resources.append(data)
        draw["shaders"][mid] = g6.shader(version=1, hash=g6.payload_sha256(data),
                                         payload_bytes=len(data), builtin=builtin)
        draw["materials"][mid] = g6.material(version=1, shader=mid)

    image(1, 256, [255] * 4)
    if name == "transforms":
        canvases[target]["xform"] = [2, 0, 0, 0.5, -120, 64]
        canvases[2] = dict(g6.canvas_entry([], layer=1), xform=[0.5, 0, 0, 2, 4, 8])
    if name in ("normal", "transforms"):
        image(2, 8, row["diffuse"])
        image(3, 8, row["normal"])
        textures[4] = canvas.canvas_texture(2, 3, None, [1, 1, 1, 1])
        material(1, SHADER)
    if name == "modes":
        for mid, mode in enumerate(("light_only", "unshaded"), 1):
            material(mid, f"shader_type canvas_item;\nrender_mode {mode};\n", g6.builtin_cim("mix", mode))
    for idx, item in enumerate(row["items"], 1):
        parent = 2 if name == "transforms" else target
        if name == "layers":
            parent = idx + 1
            canvases[parent] = g6.canvas_entry([], layer=item["layer"], sublayer=1)
        cmd = g6.add_rect(item["rect"], COLOR)
        mid = {"light_only": 1, "unshaded": 2}.get(item["mode"])
        if name in ("normal", "transforms"):
            mid = 1
            cmd = g6.add_texture_rect(4, False, False, item["rect"])
        body = dict(template, parent=("canvas", parent), draw_index=idx, commands=[cmd],
                    light_mask=item["mask"], z_index=item["z"], material=mid)
        if name in ("group", "groups"):
            body["parent"] = ("item", 6 if name == "groups" and idx > 2 else 5)
        else:
            canvases[parent]["items"].append(idx)
        draw["items"][idx] = body
    if name in ("group", "groups"):
        groups = [[1, 2], [3, 4]] if name == "groups" else [[1, 2, 3, 4]]
        for idx, children in enumerate(groups, 5):
            group = skeleton.instances.g10.canvas_group("transparent", fit_empty=True, fit_margin=5.)
            owner = dict(template, draw_index=idx, canvas_group=group, children=children)
            if name == "groups":
                # Disjoint copy regions let both groups share the same back-buffer pass.
                owner.update(canvas_group=skeleton.instances.g10.canvas_group("clip_and_draw", clear_margin=1.),
                             commands=[g6.add_rect([4 + 128 * (idx - 5), 76, 120, 104], CLEAR)],
                             light_mask=0)
            draw["items"][idx] = owner
            canvases[1]["items"].append(idx)
    state = canvas.state(draw, textures, viewports=viewports, clear=CLEAR)
    state.update(skeletons={}, lights={})
    for i, src in enumerate(row["lights"]):
        entry = light(target, i, 1, x=128, color=src["color"], blend=src["blend"])
        entry.update(item_mask=src["mask"], z=src["z"], layers=src["layers"])
        entry["floats"][5] = entry["floats"][11] = 128
        if name in ("covered", "groups"):
            entry["floats"][4] = 32
            entry["floats"][12] = 0.25
        state["lights"][i + 1] = entry
    prefix = [(head, blocks), *map(canvas.resource, resources)]
    unlit, _ = assemble([*prefix, transaction(1, None, dict(state, lights={}))], companions=False)
    (out / f"unlit-{name}.rs24").write_bytes(unlit)
    records = [*prefix, transaction(1, None, state)]
    if name in ("covered", "groups"):
        changed = copy.deepcopy(state)
        changed["lights"][1]["floats"][4] = 160
        records.append(transaction(2, state, changed))
    if name == "replace":
        changed = copy.deepcopy(state)
        image(1, 256, row["texture"], 2)
        changed["textures"][1] = dict(textures[1], id=1)
        records.extend([canvas.resource(resources[-1]), transaction(2, state, changed)])
    if name == "cached":
        records.extend(transaction(i, state, state) for i in range(2, 5))
    data, _ = assemble(records, companions=False)
    (out / f"{name}.rs24").write_bytes(data)


if __name__ == "__main__":
    directory = Path(sys.argv[1])
    rows = [scene(name) for name in CASES]
    for case in rows:
        recording(directory, case)
    (directory / "cases.json").write_text(json.dumps(rows))

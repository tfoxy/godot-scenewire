"""Canvas 2D version 3: point lights and item light masks."""

import copy
import struct

import canvas2d_cases as canvas
import skeleton_cases as skeleton
from canvas2d_cases import IDENTITY, g6, step
from wire import assemble, before

GRANT = dict(canvas.SAMPLING, version=3)
UNSUPPORTED = (
    ("canvas_light_set_mode", "canvas-light-directional"),
    ("canvas_light_set_shadow_enabled", "canvas-light-shadow"),
    ("canvas_light_set_texture", "canvas-light-texture"),
    ("viewport_attach_canvas", "canvas-light-order"),
)


def light(canvas_id, order, texture, *, x=16, color=(1, 0, 0, 1), blend="mix"):
    return dict(canvas=canvas_id, order=order, blend=blend, item_mask=0xFFFFFFFF,
                z=[-4096, 4096], layers=[-2, 2], texture=texture,
                floats=[1, 0, 0, 1, x, 16, *color, 1, 2, 1, 0, 0])


def assert_lit_rectangle(state):
    draw = state["draw"]
    item = draw["items"][3]
    # This fixture uses identity canvas transforms and axis-aligned items and lights.
    assert all(c["xform"] == IDENTITY for c in draw["canvases"].values())
    assert item["xform"][:4] == IDENTITY[:4]
    rect = item["commands"][0]["rect"]
    start = [rect[i] + item["xform"][4 + i] for i in range(2)]
    bounds = [(start, [start[i] + rect[2 + i] for i in range(2)])]
    assert len(state["lights"]) == 2
    for entry in state["lights"].values():
        floats = entry["floats"]
        assert entry["blend"] == "mix" and floats[:4] == IDENTITY[:4]
        assert floats[13:15] == [0, 0]
        texture = state["textures"][entry["texture"]]
        half = [texture[key] * floats[12] / 2 for key in ("width", "height")]
        center = floats[4:6]
        bounds.append(([center[i] - half[i] for i in range(2)],
                       [center[i] + half[i] for i in range(2)]))
    # A positive-area common intersection means both lights reach the rectangle
    # and overlap one another inside it.
    assert all(max(lo[i] for lo, _ in bounds) < min(hi[i] for _, hi in bounds)
               for i in range(2)), "both mix lights must overlap inside item 3's rectangle"


def states(with_skeleton):
    if with_skeleton:
        first = skeleton.states(True)[0]
        first["textures"].update({k: v for k, v in canvas.small_states()[0]["textures"].items() if k != 4})
    else:
        first = canvas.small_states()[0]
        first["skeletons"] = {}
        first["textures"][5] = dict(first["textures"][8], id=5)
    draw = first["draw"]
    # Two overlapping mix lights: canvas 2's light precedes canvas 1's, regardless of layer.
    draw["canvases"][2] = g6.canvas_entry([3], layer=1)
    item = draw["items"][1]
    if not with_skeleton:
        item["commands"] = [g6.add_texture_rect(6, False, False, [0, 0, 32, 32])]
    item["light_mask"] = 0
    draw["items"][2] = dict(item, draw_index=1, light_mask=2)
    draw["items"][2].pop("skeleton", None)
    if not with_skeleton:
        draw["canvases"][1]["items"].append(2)
    # A lit normal-mapped rectangle in the second canvas, using an all-bits item mask.
    draw["items"][3] = dict(item, parent=("canvas", 2), draw_index=0,
                             xform=[1.0, 0.0, 0.0, 1.0, 0.0, 0.0],
                             commands=[g6.add_texture_rect(6, False, False, [0, 0, 32, 32])],
                             light_mask=0xFFFFFFFF)
    draw["items"][3].pop("skeleton", None)
    first["lights"] = {4: light(1, 1, 9), 7: light(2, 0, 5, color=(0, 1, 0, 1))}
    if not with_skeleton:
        assert_lit_rectangle(first)
    if with_skeleton:
        draw["canvases"][2]["attached"] = False
        entry, _ = first["viewports"][1]
        entry["canvases"] = [[1, 0, 0], [2, 1, 0]]
        first["viewports"][1] = (entry, IDENTITY * 3)
        first["lights"][4]["order"], first["lights"][7]["order"] = 0, 1
    rows = [first]
    step(rows, lambda s: s["lights"][4]["floats"].__setitem__(4, 20))
    step(rows, lambda s: s["lights"][4]["floats"].__setitem__(4, 25))
    step(rows, lambda s: s["lights"][4]["floats"].__setitem__(7, 0.5))
    if with_skeleton:
        # The root viewport still holds A first. Preserve that ordering despite
        # the conflict with the secondary viewport's attachment order.
        step(rows, lambda s: s["lights"][7]["floats"].__setitem__(4, 18))
    else:
        step(rows, lambda s: (s["lights"][4].update(order=0),
                              s["lights"][7].update(order=1)))
    step(rows, lambda s: s["lights"][4].update(texture=12))
    step(rows, lambda s: s["lights"].pop(4))
    step(rows, lambda s: s["lights"].update({4: light(1, 0, 12, blend="sub")}))
    step(rows, lambda s: s["lights"][4].update(blend="add", z=[1, -1], layers=[2, -2]))
    step(rows, lambda s: s["draw"]["items"][1].pop("light_mask"))
    step(rows, lambda s: None)  # a full after patches
    step(rows, lambda s: (s["lights"][4]["floats"].__setitem__(4, 32),
                          s["lights"].update({9: light(2, 2, 9, blend="add")})))
    return rows


def item_masks(entries, cur):
    for i, entry in enumerate(entries):
        mask = cur["draw"]["items"][entry["id"]].get("light_mask", 1)
        if mask != 1:
            entries[i] = before(entry, "content_version", {"light_mask": mask})


def same(a, b):
    return (a is not None and
            {k: v for k, v in a.items() if k != "floats"} ==
            {k: v for k, v in b.items() if k != "floats"} and
            g6.f32s(a["floats"]) == g6.f32s(b["floats"]))


def transaction(seq, base, cur):
    meta, blocks = skeleton.transaction(seq, base, cur)
    item_masks(meta["items"], cur)
    old = base["lights"] if base else {}
    entries, floats = [], []
    for lid, value in sorted(cur["lights"].items()):
        if same(old.get(lid), value):
            continue
        entries.append(dict(id=lid, **{k: v for k, v in value.items() if k != "floats"}, f=len(floats)))
        floats.extend(value["floats"])
    if entries:
        meta = skeleton.with_keys(meta, {"lights": entries})
        meta["blocks"].append(dict(name="light_f32", type="f32", count=len(floats)))
        blocks.append(g6.f32s(floats))
    removed = sorted(old.keys() - cur["lights"].keys())
    if removed:
        meta = skeleton.with_keys(meta, {"removed_lights": removed})
    return meta, blocks


def oracle(rows):
    result = skeleton.oracle(rows)
    for cur, tx in zip(rows, result["transactions"], strict=True):
        snapshot = tx["state"]
        item_masks(snapshot["items"], cur)
        viewports = snapshot.pop("viewports", None)
        if cur["lights"]:
            snapshot["lights"] = [dict(id=lid, **v) for lid, v in sorted(cur["lights"].items())]
        if viewports:
            snapshot["viewports"] = viewports
    return result


def light_cases(suite):
    for with_skeleton in (False, True):
        name = "lights-viewports" if with_skeleton else "lights"
        rows = states(with_skeleton)
        if with_skeleton:
            # Root holds A; the secondary viewport holds B, then A.
            # The table cannot express both orders, hence the session-level diagnostic.
            rows[0]["unsupported"] = [dict(op=UNSUPPORTED[-1][0], item=None, reason=UNSUPPORTED[-1][1])]
            for s in rows[1:]:
                s["unsupported"] = copy.deepcopy(rows[0]["unsupported"])
        head = canvas.session(20 + with_skeleton, grant=GRANT, viewports="on" if with_skeleton else "off")
        data, decoded = canvas.recording(rows, head, fulls=(1, 11), build=transaction)
        suite.valid(name, data, decoded, (name, oracle(rows)))

    def invalid(name, code, *txs, grant=GRANT):
        data, _ = assemble([canvas.session(22, grant=grant), *txs], companions=False)
        suite.invalid("light-" + name, data, code)

    rows = states(False)
    full = transaction(1, None, rows[0])
    for key in ("lights", "removed_lights", "item", "block"):
        meta, blocks = skeleton.transaction(1, None, rows[0])
        if key == "item":
            item_masks(meta["items"], rows[0])
        elif key == "block":
            meta["blocks"].append(full[0]["blocks"][-1])
            blocks.append(full[1][-1])
        else:
            meta = skeleton.with_keys(meta, {key: [4] if key == "removed_lights" else full[0]["lights"]})
        invalid("v2-" + key, "canvas2d-grant", (meta, blocks), grant=skeleton.GRANT)

    for name, code in (("unknown-canvas", "light-ref"), ("unknown-texture", "texture-ref"),
                       ("equal-order", "light-order"), ("key-order", "meta-schema"),
                       ("offset", "light-offset"), ("length", "viewport-offset"),
                       ("no-block", "viewport-offset"), ("no-table", "viewport-offset"),
                       ("nan", "meta-schema"), ("mask-one", "meta-schema"), ("blend", "meta-schema")):
        meta, blocks = copy.deepcopy(full)
        entry = meta["lights"][0]
        if name == "unknown-canvas":
            entry["canvas"] = 99
        elif name == "unknown-texture":
            entry["texture"] = 99
        elif name == "equal-order":
            entry["order"] = meta["lights"][1]["order"]
        elif name == "key-order":
            entry["f"] = entry.pop("f")
            entry["canvas"] = entry.pop("canvas")
        elif name == "offset":
            entry["f"] = 1
        elif name == "length":
            meta["blocks"][-1]["count"] -= 1
            blocks[-1] = blocks[-1][:-4]
        elif name == "no-block":
            meta["blocks"].pop()
            blocks.pop()
        elif name == "no-table":
            meta.pop("lights")
        elif name == "nan":
            blocks[-1] = blocks[-1][:-4] + struct.pack("<f", float("nan"))
        elif name == "mask-one":
            meta["items"][0]["light_mask"] = 1
        else:
            entry["blend"] = "screen"
        invalid(name, code, (meta, blocks))

    for kind in ("canvas", "texture"):
        cur = copy.deepcopy(rows[0])
        if kind == "canvas":
            cur["draw"]["canvases"].pop(2)
            cur["draw"]["items"].pop(3)
        else:
            cur["textures"].pop(5)
            # Unname the proxy from the normal map, so only the light still names it.
            canvas.edit_texture(6, normal=1)(cur)
        patch = transaction(2, rows[0], cur)
        invalid("removed-" + kind, "light-ref" if kind == "canvas" else "texture-ref", full, patch)

    for op, reason in (*UNSUPPORTED, ("canvas_light_attach_to_canvas", "canvas-light")):
        cur = copy.deepcopy(rows[0])
        cur["unsupported"] = [dict(op=op, item=None, reason=reason)]
        name = reason
        data, decoded = canvas.recording([cur], canvas.session(23, grant=GRANT), build=transaction)
        suite.valid(name, data, decoded, (name, oracle([cur])))
        if reason == "canvas-light":
            continue
        meta, blocks = skeleton.transaction(1, None, cur)
        invalid(name + "-v2", "canvas2d-grant", (meta, blocks), grant=skeleton.GRANT)
        for mode in ("duplicate", "wrong-op"):
            meta, blocks = transaction(1, None, cur)
            if mode == "duplicate":
                meta["unsupported"].append(dict(meta["unsupported"][0]))
            else:
                meta["unsupported"][0]["op"] = "canvas_light_attach_to_canvas"
            invalid(name + "-" + mode, "unsupported-mismatch", (meta, blocks))

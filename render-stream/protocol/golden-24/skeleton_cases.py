"""Canvas 2D version 2. Derive wire patches and resolved poses from complete states."""

import copy
import struct

import canvas2d_cases as canvas
from canvas2d_cases import IDENTITY, g6, step
from wire import assemble, before

instances = canvas.particles.g11
GRANT = dict(canvas.SAMPLING, version=2)


def triangle():
    # Vertex 1 follows bone 0, the others follow bone 1. Each has four u16
    # indices then four normalized u16 weights. Unused slots may be out of range.
    skin = b"".join(struct.pack("<8H", bone, 99, 0, 0, 65535, 0, 0, 0)
                    for bone in (1, 0, 1))
    fmt = g6.ARRAY_FLAG_USE_2D_VERTICES | g6.ARRAY_FORMAT_BONES | g6.ARRAY_FORMAT_WEIGHTS
    payload = g6.build_mesh_payload(
        "triangles", fmt, 3, 0, g6.positions_f32([(0, 0), (32, 0), (0, 32)]),
        b"", skin, b"", [0, 0, 0, 32, 32, 0], [1, 1, 0, 0])
    return instances.dynamic_surface(payload, "triangles", fmt, 3, 0)


def pose(x):
    return [*IDENTITY, 1, 0, 0, 1, x, 0, *IDENTITY]


def states(with_viewport):
    draw = instances.mini_state({1: instances.mini_mesh([triangle()]),
                                 2: instances.mini_mesh([instances.mesh2_tri()])})
    item = draw["items"][1]
    item.update(skeleton=7, commands=item["commands"][:1])
    draw["items"][2] = dict(item, draw_index=1, commands=[g6.add_mesh(2, IDENTITY)],
                            use_identity_transform=True)
    draw["canvases"][1]["items"].append(2)
    viewports = canvas.full_states()[0]["viewports"] if with_viewport else {}
    textures = {4: canvas.viewport_texture(1)} if with_viewport else {}
    first = canvas.state(draw, textures, viewports=viewports)
    first["skeletons"] = {7: pose(8)}
    rows = [first]
    # Only the pose changes. Vertex 1 moves from x=40 to x=72 in mesh space.
    step(rows, lambda s: s["skeletons"].update({7: pose(40)}))
    step(rows, lambda s: s["skeletons"].update({7: pose(48)}))
    step(rows, lambda s: None)
    step(rows, lambda s: s["skeletons"].update({7: pose(52)}))

    def split(s):
        s["draw"]["items"][2]["skeleton"] = 3
        s["skeletons"].update({3: list(IDENTITY), 7: pose(56) + list(IDENTITY)})

    step(rows, split)
    step(rows, lambda s: (s["draw"]["items"][1].pop("skeleton"), s["skeletons"].pop(7)))
    step(rows, lambda s: (s["draw"]["items"][1].update(skeleton=7),
                          s["skeletons"].update({7: pose(12) + list(IDENTITY)})))
    step(rows, lambda s: s["skeletons"].update({7: pose(16) + list(IDENTITY)}))
    step(rows, lambda s: s["skeletons"].update({7: pose(32) + list(IDENTITY)}))
    return rows


def items(entries, cur):
    for i, entry in enumerate(entries):
        item = cur["draw"]["items"][entry["id"]]
        if "skeleton" in item:
            entries[i] = before(entry, "content_version", {"skeleton": item["skeleton"]})


def with_keys(meta, additions):
    key = next(k for k in meta if k in ("shader_time", "removed_viewports", "viewports", "blocks"))
    return before(meta, key, additions)


def transaction(seq, base, cur):
    meta, blocks = canvas.transaction(seq, base, cur)
    items(meta["items"], cur)
    old = base["skeletons"] if base else {}
    entries, floats = [], []
    for sid, values in sorted(cur["skeletons"].items()):
        if sid in old and g6.f32s(old[sid]) == g6.f32s(values):
            continue
        entries.append(dict(id=sid, bones=len(values) // 6 - 1, f=len(floats)))
        floats.extend(values)
    if entries:
        meta = with_keys(meta, {"skeletons": entries})
        meta["blocks"].append(dict(name="skeleton_f32", type="f32", count=len(floats)))
        blocks.append(g6.f32s(floats))
    removed = sorted(old.keys() - cur["skeletons"].keys())
    if removed:
        meta = with_keys(meta, {"removed_skeletons": removed})
    return meta, blocks


def oracle(rows):
    result = canvas.oracle(rows)
    for cur, tx in zip(rows, result["transactions"], strict=True):
        snapshot = tx["state"]
        items(snapshot["items"], cur)
        viewports = snapshot.pop("viewports", None)
        if cur["skeletons"]:
            snapshot["skeletons"] = [dict(id=sid, bones=len(v) // 6 - 1, floats=v)
                                     for sid, v in sorted(cur["skeletons"].items())]
        if viewports:
            snapshot["viewports"] = viewports
    return result


def skeleton_cases(suite):
    for vp in (False, True):
        name = "skeletons-viewports" if vp else "skeletons"
        rows = states(vp)
        head = canvas.session(10 + vp, grant=GRANT, viewports="on" if vp else "off")
        data, decoded = canvas.recording(rows, head, fulls=(1, 9), build=transaction)
        suite.valid(name, data, decoded, (name, oracle(rows)))

    def invalid(name, code, *txs, grant=GRANT):
        data, _ = assemble([canvas.session(12, grant=grant), *txs], companions=False)
        suite.invalid("skeleton-" + name, data, code)

    rows = states(False)
    full = transaction(1, None, rows[0])
    for tag, grant, build in (("plain", None, canvas.plain_transaction),
                              ("v1", canvas.SAMPLING, canvas.transaction)):
        for key in ("skeletons", "removed_skeletons", "item", "block"):
            meta, blocks = build(1, None, rows[0])
            if key == "item":
                items(meta["items"], rows[0])
            elif key == "block":
                meta["blocks"].append(full[0]["blocks"][-1])
                blocks.append(full[1][-1])
            else:
                meta = with_keys(meta, {key: [7] if key == "removed_skeletons" else full[0]["skeletons"]})
            invalid(tag + "-" + key, "canvas2d-grant", (meta, blocks), grant=grant)

    for name, sid, code in (("unknown", 9, "skeleton-ref"), ("null", None, "meta-schema")):
        meta, blocks = copy.deepcopy(full)
        meta["items"][0]["skeleton"] = sid
        invalid(name, code, (meta, blocks))
    patch = transaction(2, rows[0], rows[0])
    patch = with_keys(patch[0], {"removed_skeletons": [7]}), patch[1]
    invalid("still-named", "skeleton-ref", full, patch)
    meta, blocks = transaction(1, None, rows[5])
    meta["skeletons"][0]["id"], meta["skeletons"][1]["id"] = 7, 3
    invalid("order", "meta-schema", (meta, blocks))
    for name, code in (("key-order", "meta-schema"), ("offset", "skeleton-offset"),
                       ("length", "viewport-offset"), ("no-block", "viewport-offset"),
                       ("no-table", "viewport-offset"), ("nan", "meta-schema")):
        meta, blocks = copy.deepcopy(full)
        if name == "key-order":
            meta["skeletons"][0] = dict(id=7, f=0, bones=2)
        elif name == "offset":
            meta["skeletons"][0]["f"] = 1
        elif name == "length":
            meta["skeletons"][0]["bones"] = 4294967295
        elif name == "no-block":
            meta["blocks"].pop()
            blocks.pop()
        elif name == "no-table":
            meta.pop("skeletons")
        else:
            blocks[-1] = blocks[-1][:-4] + struct.pack("<f", float("nan"))
        invalid(name, code, (meta, blocks))

"""Independent draw, texture, mesh and shader validation cases."""

from copy import deepcopy

from advisory_cases import small_image_state
from case_builders import draw_oracle, draw_records
from errors import rewrite
import states_draw as draw
from wire import assemble, before, resource, sha256


def cases(suite, states):
    def records(states, **options):
        return draw_records(states, "1" * 32, "b" * 32, **options)

    def add(name, rows, edit=None):
        if edit is not None:
            edit(*rows[-1])
        suite.invalid(name, assemble(rows, companions=False)[0], name)

    base = draw.mini_state()
    empty = deepcopy(base)
    empty["items"].clear()
    empty["canvases"][1]["items"].clear()
    add("id-reused", records([base, empty, base], fulls={1}))

    tied = deepcopy(base)
    tied["canvases"][1]["items"].append(2)
    tied["items"][2] = deepcopy(tied["items"][1])
    tied_data, _ = assemble(records([tied]))
    suite.invalid("tie-unflagged", tied_data, "unsupported-mismatch")
    suite.invalid("unsupported-mismatch", rewrite(assemble(records([base]))[0], 1, lambda m, _: m.update(
        unsupported=[dict(op="canvas_item_set_draw_index", item=1, reason="draw-index-tie")],
    )), "unsupported-mismatch")

    skip = records([base, base], fulls={1})
    meta, blocks = skip[0]
    skip[0] = before(meta, "adoption", {"unknown_item_policy": "skip"}), blocks
    oracle = draw_oracle([base, base])
    for i, (meta, blocks) in enumerate(skip[1:], 1):
        counters = dict(unknown_rids=1, withheld_items=1, withheld_commands=2, unknown_calls=i + 2)
        skip[i] = before(meta, "default_texture_filter", {"unknown_items": counters}), blocks
        oracle["transactions"][i - 1]["state"]["unknown_items"] = counters
    raw, decoded = assemble(skip)
    suite.valid("unknown-items", raw, decoded, ("unknown-items", oracle))
    suite.invalid("unknown-item-policy", rewrite(raw, 0, lambda m, _: m.update(
        unknown_item_policy="strict",
    )), "meta-schema")
    suite.invalid("unknown-item-counter", rewrite(raw, 1, lambda m, _: m["unknown_items"].update(
        unknown_calls=-1,
    )), "meta-schema")
    suite.invalid("unknown-item-missing", rewrite(raw, 2, lambda m, _: m.pop("unknown_items")),
                  "meta-schema")

    # One op of an item can fail for several reasons: an entry each, in reason order.
    several = deepcopy(next(s for s in states if draw.UNSUPPORTED_MESH_ITEM9 in s["unsupported"]))
    bad_tex = next(c["tex"] for c in several["items"][5]["commands"] if c.get("tex") is not None
                   and several["textures"][c["tex"]]["status"] == "unsupported")
    op = "canvas_item_add_mesh"
    mesh_command = next(c for c in several["items"][9]["commands"] if c["op"] == "add_mesh"
                        and several["meshes"][c["mesh"]]["status"] == "unsupported")
    several["items"][9]["commands"] = [
        mesh_command | dict(tex=bad_tex),
        draw.unsupported_cmd(op, "unknown-texture"), draw.unsupported_cmd(op, "unknown-mesh"),
    ]
    reasons = ["unknown-mesh", "unknown-texture", "unsupported-mesh", "unsupported-texture"]
    at = several["unsupported"].index(draw.UNSUPPORTED_MESH_ITEM9)
    several["unsupported"][at:at + 1] = [dict(op=op, item=9, reason=reason) for reason in reasons]
    raw, decoded = assemble(records([several, several], fulls={1}))
    suite.valid("unsupported-reasons", raw, decoded,
                ("unsupported-reasons", draw_oracle([several, several])))

    def reasons_error(name, change):
        def mutate(meta, _):
            first = next(i for i, entry in enumerate(meta["unsupported"]) if entry["item"] == 9)
            meta["unsupported"][first:first + 4] = change(meta["unsupported"][first:first + 4])
        suite.invalid(name, rewrite(raw, 1, mutate), "unsupported-mismatch")

    reasons_error("unsupported-reasons-order", lambda e: [e[0], e[1], e[3], e[2]])
    reasons_error("unsupported-reasons-repeated", lambda e: [e[0], e[1], e[2], e[2], e[3]])
    reasons_error("unsupported-reasons-missing", lambda e: [e[0], e[2], e[3]])

    # An unknown material stays unknown while the item uses its parent's: both reasons apply.
    inherited = deepcopy(next(s for s in states if draw.UNKNOWN_MATERIAL_ITEM16 in s["unsupported"]))
    inherited["canvases"][1]["items"].remove(16)
    inherited["items"][15].update(children=[16], material=5)  # material 5 is unsupported
    inherited["items"][16].update(parent=("item", 15), use_parent_material=True)
    at = inherited["unsupported"].index(draw.UNKNOWN_MATERIAL_ITEM16)
    inherited["unsupported"][at:at + 1] = [
        draw.UNSUPPORTED_MATERIAL_ITEM15, draw.UNKNOWN_MATERIAL_ITEM16,
        draw.UNKNOWN_MATERIAL_ITEM16 | dict(reason="unsupported-material"),
    ]
    raw, decoded = assemble(records([inherited, inherited], fulls={1}))
    suite.valid("unsupported-material-reasons", raw, decoded,
                ("unsupported-material-reasons", draw_oracle([inherited, inherited])))

    image = small_image_state()
    add("texture-entry", records([image]), lambda m, _: m["textures"][0].update(width=0))
    add("texture-ref", records([image]), lambda m, _: m["items"][0]["commands"][0].update(tex=99))
    newer = deepcopy(image)
    newer["textures"][1]["version"] = 2
    add("texture-version", records([newer, image]))
    inline = records([image], payloads={draw.HASH_A1: draw.PAYLOAD_A1})
    raw, _ = assemble(inline)
    suite.invalid("resource-hash", rewrite(raw, 1, lambda m, _: m.update(hash="0" * 64)), "resource-hash")
    wrong = draw.build_payload("RGBA8", 8, 8, False, bytes(range(256)))
    inline[1] = resource(wrong)
    inline[-1][0]["textures"][0].update(hash=sha256(wrong), payload_bytes=len(wrong))
    add("resource-payload", inline)

    def mutate_command(op, key):
        def change(meta, _):
            command = next(c for it in meta["items"] for c in it["commands"] if c["op"] == op)
            command[key] += 1
        return change

    def first_command(op):
        return next(state for state in states
                    if any(command["op"] == op for item in state["items"].values()
                           for command in item["commands"]))

    add("cmd-offset", records([first_command("add_msdf_texture_rect_region")]),
        mutate_command("add_msdf_texture_rect_region", "f"))
    add("cmd-int-offset", records([first_command("add_triangle_array")]),
        mutate_command("add_triangle_array", "i"))

    mesh_state = first_command("add_mesh")
    add("mesh-entry", records([mesh_state]), lambda m, _: m["meshes"][0].update(status="freed"))
    add("mesh-offset", records([mesh_state]), lambda m, _: m["meshes"][0].update(f=1))

    def dangling_mesh(meta, _):
        command = next(c for it in meta["items"] for c in it["commands"] if c["op"] == "add_mesh")
        command["mesh"] = 99

    add("mesh-ref", records([mesh_state]), dangling_mesh)
    for name in ("mesh", "shader", "material"):
        table = {"mesh": "meshes", "shader": "shaders", "material": "materials"}[name]
        first = deepcopy(next(state for state in states if state[table]))
        first[table][min(first[table])]["version"] += 1
        second = next(state for state in states if state[table])
        add(name + "-version", records([first, second]))
    shader = next(state for state in states if any(
        e["status"] == "ok" and "time" in e["uses"] for e in state["shaders"].values()
    ))

    def drop_time(meta, blocks):
        offset = meta.pop("shader_time")["f"]
        block = next(i for i, d in enumerate(meta["blocks"]) if d["name"] == "param_f64")
        assert offset + 1 == meta["blocks"][block]["count"]
        meta["blocks"][block]["count"] -= 1
        blocks[block] = blocks[block][:-8]

    add("shader-time", records([shader]), drop_time)

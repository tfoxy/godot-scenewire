"""Assemble focused cases from the independent state models."""

from copy import deepcopy
import struct

import states_draw as draw
from errors import early_errors
from wire import BLOCKS, assemble, before, resolved, resource, unpack_record


def session(raw, *, window=1):
    meta, blocks = unpack_record(raw)
    transport = meta["stream"]["transport"]
    resources = meta["resources"]
    meta["resources"] = resources = {
        **{key: resources[key] for key in (
            "hash", "payloads", "delivery", "inline_max_bytes", "max_payload_bytes",
            "permitted_formats", "fetch", "http_path", "auth",
        )},
        "decode": resources.get("decode", "off"),
        "texture_delivery": resources.get("texture_delivery", dict(mode="rgba", encoder=None)),
        "mesh_dynamic": resources.get("mesh_dynamic", dict(mode="auto", frames=4, max_bytes=65536)),
    }
    if transport == "websocket":
        meta["stream"]["connection"] = meta["stream"]["connection"] or 1
        if resources["fetch"] == "directory":
            resources.update(fetch="http", http_path="/resources/sha256/")
    meta["publication"].setdefault("credit_window", window)
    meta = before(meta, "blocks", {
        "adoption": meta.get("adoption"), "viewports": meta.get("viewports", "off"),
    })
    return meta, blocks


def texture(entry):
    entry = before(entry, "kind", {"adopted_content": entry.get("adopted_content")})
    entry = before(entry, "width", {"source_format": entry.get("source_format")})
    if "variants" not in entry:
        entry = before(entry, "canvas", {"variants": []})
    return entry


def transaction(raw, *, shader_time=None):
    meta, blocks = unpack_record(raw)
    meta["items"] = [
        before(entry, "content_version", {
            key: None for key in ("canvas_group", "copy_to_backbuffer") if key not in entry
        }) for entry in meta["items"]
    ]
    meta["textures"] = [texture(entry) for entry in meta["textures"]]
    meta["meshes"] = [
        before(entry, "surfaces", {"u8": None}) if "u8" not in entry else entry
        for entry in (before(mesh, "status", {"adopted_content": mesh.get("adopted_content")})
                      for mesh in meta["meshes"])
    ]
    typed = {d["name"]: (d, b) for d, b in zip(meta["blocks"], blocks, strict=True)}
    if shader_time is not None and "shader_time" not in meta:
        descriptor, values = typed["param_f64"]
        meta = before(meta, "blocks", {"shader_time": {"f": descriptor["count"]}})
        typed["param_f64"] = (descriptor | {"count": descriptor["count"] + 1},
                              values + struct.pack("<d", shader_time))
    required = {name: (dict(name=name, type=kind, count=0), b"") for name, kind in BLOCKS.items()}
    descs, raw = zip(*(required | typed).values(), strict=True)
    return meta | {"blocks": list(descs)}, list(raw)


def draw_shader_time(state, frame):
    if any(shader["status"] == "ok" and "time" in shader["uses"]
           for shader in state["shaders"].values()):
        return frame / 30
    return None


def draw_oracle(states):
    snapshots = []
    for frame, state in enumerate(states, 1):
        snapshot = draw.resolved_state(state)
        shader_time = draw_shader_time(state, frame)
        if shader_time is not None:
            snapshot["shader_time"] = shader_time
        snapshot["items"] = [entry | dict(canvas_group=None, copy_to_backbuffer=None)
                             for entry in snapshot["items"]]
        snapshot["textures"] = [
            texture(entry) | {"variants": state["textures"][entry["id"]].get("variants", [])}
            | {key: state["textures"][entry["id"]][key]
               for key in ("pending", "size_override") if key in state["textures"][entry["id"]]}
            for entry in snapshot["textures"]
        ]
        snapshot["meshes"] = [
            entry | dict(adopted_content=None, surfaces=[
                dict(body_sha256=None) | surface for surface in entry["surfaces"]
            ])
            for entry in snapshot["meshes"]
        ]
        snapshots.append(snapshot)
    return resolved(snapshots)


def draw_records(states, stream_id, session_id, *, fulls=None, payloads=None, live=False, **options):
    records = [session(draw.session_record(
        stream_id, "websocket" if live else "file",
        "full" if fulls is None else "patch", session_id,
        delivery="inline" if payloads is not None else "out-of-band", **options,
    ), window=2 if live else 1)]
    carried = set()
    for index, state in enumerate(states, 1):
        if fulls is None or index in fulls:
            raw = draw.full_transaction_bytes(index, index, state)
        else:
            raw = draw.patch_transaction_bytes(index, index, index - 1, states[index - 2], state)
        tx = transaction(raw, shader_time=draw_shader_time(state, index))
        meta, _ = tx
        for entry_index, entry in enumerate(meta["textures"]):
            model = state["textures"][entry["id"]]
            entry["variants"] = deepcopy(model.get("variants", []))
            meta["textures"][entry_index] = before(entry, "canvas", {
                key: model[key] for key in ("pending", "size_override") if key in model
            })
        if payloads is not None:
            wanted = list(dict.fromkeys(
                ref["hash"]
                for ref in (
                    list(state["textures"].values())
                    + [surface for mesh in state["meshes"].values()
                       for surface in mesh["surfaces"]]
                    + [shader for shader in state["shaders"].values() if shader["status"] == "ok"]
                )
                if ref["hash"] is not None
            ))
            records.extend(resource(payloads[digest]) for digest in wanted if digest not in carried)
            carried = set(wanted)
        records.append(tx)
    return records


def draw_cases(suite):
    assets = {
        "a1.grt": draw.PAYLOAD_A1, "a2.grt": draw.PAYLOAD_A2, "f.grt": draw.PAYLOAD_F,
        "p.grt": draw.PAYLOAD_P, "page.grt": draw.PAYLOAD_PAGE,
        "mesh1-a.grm": draw.MESH1_SURFACE_A_PAYLOAD,
        "mesh1-b.grm": draw.MESH1_SURFACE_B_PAYLOAD,
        "mesh2-v1.grm": draw.MESH2_SURFACE_V1_PAYLOAD,
        "mesh2-v2.grm": draw.MESH2_SURFACE_V2_PAYLOAD,
        "shader1-add.grp": draw.SHADER1_CIM_ADD_PAYLOAD,
        "shader2-tint-v1.grp": draw.SHADER2_TINT_PAYLOAD_V1,
        "shader2-tint-v2.grp": draw.SHADER2_TINT_PAYLOAD_V2,
        "shader3-time.grp": draw.SHADER3_TIME_PAYLOAD,
        "shader-mini.grp": draw.MINI_SHADER_PAYLOAD,
    }
    payloads = {suite.payload(alias, data): data for alias, data in assets.items()}

    def add(name, states, stream, sid, oracle=None, **options):
        records = draw_records(states, stream, sid, **options)
        data, decoded = assemble(records)
        suite.valid(name, data, decoded, (oracle or name, draw_oracle(states)))
        return records, data

    states = deepcopy(draw.STATES)
    for state in states:
        if 3 in state["shaders"]:
            state["shaders"][3].update(status="ok", reason=None)
            state["unsupported"] = [
                reason for reason in state["unsupported"]
                if (reason["item"], reason["reason"]) != (15, "unsupported-material")
            ]
    add("draw-full", states, "1" * 32, "0123456789abcdef" * 2, "draw")
    patch, _ = add("draw-patch", states, "2" * 32, "fedcba9876543210" * 2,
                   "draw", fulls={1, 6})
    add("draw-inline", states, "3" * 32, "2" * 32, "draw", payloads=payloads)

    base = draw.mini_state()
    add("presentation", [base], "4" * 32, "4" * 32, logical_size=(1920, 1080),
        host_window_size=(960, 540), root_size_policy="presentation",
        presentation_size=(960, 540), font_oversampling=0.5, stretch_mode="canvas_items",
        stretch_aspect="keep", host_final_xform=[0.5, 0.0, 0.0, 0.5, 0.0, 0.0])
    snapped = deepcopy(base)
    snapped["unsupported"] = [
        dict(op="viewport_set_snap_2d_transforms_to_pixel", item=None, reason="snap-2d")
    ]
    _, snap = add("snap", [snapped] * 2, "5" * 32, "5" * 32, fulls={1}, snap_2d=(True, True))
    idle, _ = add("rate-window2", [base] * 3, "6" * 32, "6" * 32,
                  fulls={1}, live=True, publication_mode="rate", publication_target_fps=30)
    params = draw.mini_state(with_material=True, item_material=1)
    params["shaders"][1].update(source="withheld")
    add("params", [params], "7" * 32, "7" * 32, shader_policy="params")
    mini, _ = assemble(draw_records([base], "8" * 32, "8" * 32))
    material, _ = assemble(draw_records(
        [draw.mini_state(with_material=True, item_material=1)], "9" * 32, "9" * 32))
    view_tie, _ = assemble(draw_records([states[-1]], "a" * 32, "a" * 32))
    rate, _ = assemble(idle)
    empty = deepcopy(base)
    empty.update(items={}, canvases={1: draw.root_canvas([])})
    insertion, _ = assemble(draw_records([empty, base], "a" * 32, "b" * 32, fulls={1}))
    moved = deepcopy(base)
    moved["items"][1]["xform"] = [1, 0, 0, 1, 8, 0]
    reappearance, _ = assemble(draw_records([base, moved], "a" * 32, "c" * 32, fulls={1}))
    early_errors(suite, patch, rate, mini, snap, material, view_tie, insertion, reappearance)
    from draw_errors import cases
    cases(suite, states)

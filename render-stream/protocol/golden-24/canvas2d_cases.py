"""canvas2d recordings (render-stream.md "Canvas 2D") from an independent state model."""

import copy
import struct

from case_builders import draw_shader_time, session as case_session, transaction as wire_transaction
from control_cases import as_json, hello
from errors import rewrite
from scene_layers import particles
from viewport_cases import IDENTITY, _bare, _viewport, freed, proxy, viewport_texture
from wire import assemble, before, resolved, resource

g6 = particles.g6

ALL_BITS = 4294967295
RECT = [0.0, 0.0, 16.0, 16.0]
CLEAR = [0.25, 0.25, 0.5, 1.0]
SAMPLING = {"version": 1, "mipmap_blend": "linear", "anisotropy": 4, "mipmap_bias": -0.5}
CHANNEL = {"op": "canvas_texture_set_channel", "item": None, "reason": "canvas-texture-channel"}
SNAP = {"op": "viewport_set_snap_2d_transforms_to_pixel", "item": None, "reason": "snap-2d"}
PARAM_F64 = 5  # the block's place in every transaction

PAYLOADS = {
    "a1.grt": g6.PAYLOAD_A1, "a2.grt": g6.PAYLOAD_A2, "f.grt": g6.PAYLOAD_F,
    "p.grt": g6.PAYLOAD_P, "shader3-time.grp": g6.SHADER3_TIME_PAYLOAD,
    "shader-mini.grp": g6.MINI_SHADER_PAYLOAD, "shader-ppm.grp": particles.PPM_PAYLOAD,
}


# ------------------------------------------------------------------------------ the state model

def image(payload, fmt, width, height, mipmaps=False, *, version=1):
    return _bare("image", version=version) | dict(
        hash=g6.payload_sha256(payload), format=fmt, width=width, height=height,
        mipmaps=mipmaps, payload_bytes=len(payload),
    )


def unsupported_image(*, version=1):
    return _bare("image", status="unsupported", reason="unsupported-format", version=version)


def canvas_texture(diffuse, normal, specular, shading, *, version=1):
    """`shading` is specular red, green, blue and shininess; the wire replaces it by `f`."""
    return _bare("canvas", version=version) | dict(canvas=dict(
        diffuse=diffuse, filter="default", repeat="default", normal=normal, specular=specular,
        shading=list(shading),
    ))


def numbered(textures):
    return {tid: dict(entry, id=tid) for tid, entry in textures.items()}


def value(type_, floats=(), *, n=1, tex=None):
    """One global: (type, n, tex, floats)."""
    return (type_, n, tex, [float(x) for x in floats])


def state(draw, textures, *, globals_=None, unsupported=(), viewports=None, snap=(False, False),
          cull=ALL_BITS, clear=CLEAR):
    return {"draw": draw, "textures": numbered(textures), "globals": dict(globals_ or {}),
            "unsupported": copy.deepcopy(list(unsupported)), "viewports": dict(viewports or {}),
            "root_view": {"cull": cull, "snap": list(snap), "clear": list(clear)}}


def step(states, change):
    """`change` may set "relist", the texture IDs the patch lists although they are unchanged."""
    cur = copy.deepcopy(states[-1])
    cur["draw"]["particle_emits"] = []  # an emit list is per frame
    cur.pop("relist", None)
    change(cur)
    states.append(cur)


def edit_texture(tid, **canvas):
    """Change fields of a canvas texture's `canvas` object, which moves its version."""
    def change(s):
        entry = s["textures"][tid]
        s["textures"][tid] = dict(entry, version=entry["version"] + 1,
                                  canvas=entry["canvas"] | canvas)
    return change


# ------------------------------------------------------------------------------------- the wire

def _doubles(data):
    return list(struct.unpack(f"<{len(data) // 8}d", data))


def transaction(seq, base, cur):
    """A full when base is None, else a patch against base (seq - 1)."""
    if base is None:
        raw = g6.full_transaction_bytes(seq, seq, cur["draw"])
    else:
        raw = g6.patch_transaction_bytes(seq, seq, seq - 1, base["draw"], cur["draw"])
    meta, blocks = wire_transaction(raw, shader_time=draw_shader_time(cur["draw"], seq))
    old = base or {"textures": {}, "globals": {}, "viewports": {}, "unsupported": None}

    values = _doubles(blocks[PARAM_F64])
    time = values.pop() if meta.pop("shader_time", None) is not None else None

    names = []
    for name in sorted(cur["globals"]):
        if base is not None and old["globals"].get(name) == cur["globals"][name]:
            continue
        type_, n, tex, floats = cur["globals"][name]
        names.append(dict(name=name, type=type_, n=n, tex=tex, f=len(values)))
        values += floats
    removed_names = sorted(set(old["globals"]) - set(cur["globals"]))

    textures = []
    for tid in sorted(cur["textures"]):
        if (base is not None and tid not in cur.get("relist", ())
                and old["textures"].get(tid) == cur["textures"][tid]):
            continue
        entry = copy.deepcopy(cur["textures"][tid])
        if entry["canvas"] is not None and "shading" in entry["canvas"]:
            shading = entry["canvas"].pop("shading")
            entry["canvas"]["f"] = len(values)
            values += shading
        textures.append(entry)
    meta["textures"] = textures
    meta["removed_textures"] = sorted(set(old["textures"]) - set(cur["textures"]))
    meta["unsupported"] = (None if base is not None and cur["unsupported"] == old["unsupported"]
                           else copy.deepcopy(cur["unsupported"]))

    view = cur["root_view"]
    root_view = dict(canvas_cull_mask=view["cull"], snap_2d=list(view["snap"]), f=len(values))
    values += view["clear"]

    extra = {}
    if names:
        extra["globals"] = names
    if removed_names:
        extra["removed_globals"] = removed_names
    extra["root_view"] = root_view
    if time is not None:
        extra["shader_time"] = {"f": len(values)}
        values.append(time)

    viewport_f32 = []
    listed = []
    for vid in sorted(cur["viewports"]):
        if base is not None and old["viewports"].get(vid) == cur["viewports"][vid]:
            continue
        entry, floats = cur["viewports"][vid]
        listed.append(dict({"id": vid}, **copy.deepcopy(entry), f=len(viewport_f32)))
        viewport_f32 += floats
    removed_viewports = sorted(set(old["viewports"]) - set(cur["viewports"]))
    if removed_viewports:
        extra["removed_viewports"] = removed_viewports
    if listed:
        extra["viewports"] = listed

    descriptors = meta["blocks"]
    descriptors[PARAM_F64] = dict(descriptors[PARAM_F64], count=len(values))
    blocks[PARAM_F64] = struct.pack(f"<{len(values)}d", *values)
    if listed:
        descriptors.append(dict(name="viewport_f32", type="f32", count=len(viewport_f32)))
        blocks.append(g6.f32s(viewport_f32))
    return before(meta, "blocks", extra), blocks


def plain_transaction(seq, base, cur):
    """The same model in a session without the grant: no added keys, the short `canvas`."""
    if base is None:
        raw = g6.full_transaction_bytes(seq, seq, cur["draw"])
    else:
        raw = g6.patch_transaction_bytes(seq, seq, seq - 1, base["draw"], cur["draw"])
    meta, blocks = wire_transaction(raw, shader_time=draw_shader_time(cur["draw"], seq))
    textures = []
    for tid, entry in sorted(cur["textures"].items()):
        if base is not None and base["textures"].get(tid) == entry:
            continue
        entry = copy.deepcopy(entry)
        if entry["canvas"] is not None:
            entry["canvas"] = {k: entry["canvas"][k] for k in ("diffuse", "filter", "repeat")}
        textures.append(entry)
    meta["textures"] = textures
    meta["unsupported"] = (None if base is not None and cur["unsupported"] == base["unsupported"]
                           else copy.deepcopy(cur["unsupported"]))
    return meta, blocks


def session(number, *, grant=SAMPLING, live=False, echo=False, viewports="on",
            delivery="out-of-band", snap=(False, False), rigid3d=0):
    meta, blocks = case_session(particles.g9.session_record(
        f"{number:032x}", "websocket" if live else "file", "patch", f"{number + 256:032x}",
        delivery=delivery, adoption=None, decode="off", mode="rgba", encoder=None,
    ))
    meta["viewports"] = viewports
    meta["viewport"]["snap_2d"] = dict(transforms=snap[0], vertices=snap[1])
    grants = {}
    if echo:
        grants["input_echo"] = True
    if grant is not None:
        grants["canvas2d"] = dict(grant)
    if rigid3d:
        grants["rigid3d"] = rigid3d
        blocks[0] = g6.f32s([0.0, 0.0, 0.0, 1.0])
    if rigid3d == 3:
        grants["missing_resources"] = "omit"
        # What version 3 also requires, so that only `canvas2d` is wrong with such a grant.
        meta["resources"].update(auth="bearer", payloads=[
            "render-stream-mesh/1", "render-stream-mesh3d/1",
            "render-stream-shader/1", "render-stream-texture/1",
        ])
    return before(meta, "blocks", grants), blocks


def _wanted(s):
    refs = (list(s["textures"].values())
            + [surface for mesh in s["draw"]["meshes"].values() for surface in mesh["surfaces"]]
            + [shader for shader in s["draw"]["shaders"].values() if shader["status"] == "ok"])
    return list(dict.fromkeys(ref["hash"] for ref in refs if ref["hash"] is not None))


def recording(states, head, *, fulls=(1,), inline=False, build=transaction):
    by_digest = {g6.payload_sha256(data): data for data in PAYLOADS.values()}
    rows = [head]
    carried = set()
    for seq, cur in enumerate(states, 1):
        if inline:
            wanted = _wanted(cur)
            rows.extend(resource(by_digest[d]) for d in wanted if d not in carried)
            carried = set(wanted)
        rows.append(build(seq, None if seq in fulls else states[seq - 2], cur))
    return assemble(rows)


# ------------------------------------------------------------------------------ the resolved form

def _resolved_texture(entry):
    entry = copy.deepcopy(entry)
    if entry["canvas"] is not None:
        entry["canvas"]["specular_shininess"] = entry["canvas"].pop("shading")
    return entry


def _resolved_viewport(vid, entry, floats):
    rows = len(entry["canvases"])
    return dict({"id": vid}, **entry, floats=dict(
        global_xform=floats[:6],
        canvas_xforms=[floats[6 * (r + 1):6 * (r + 2)] for r in range(rows)],
    ))


def oracle(states):
    snapshots = []
    for seq, s in enumerate(states, 1):
        snapshot = particles.resolved_state(s["draw"])
        time = draw_shader_time(s["draw"], seq)
        if time is not None:
            snapshot["shader_time"] = time
        snapshot["unsupported"] = copy.deepcopy(s["unsupported"])
        snapshot["textures"] = [_resolved_texture(s["textures"][t]) for t in sorted(s["textures"])]
        snapshot["globals"] = [
            g6._resolved_param(dict(zip(("name", "type", "n", "tex", "floats"),
                                        (name, *s["globals"][name]))))
            for name in sorted(s["globals"])
        ]
        view = s["root_view"]
        snapshot["root_view"] = dict(canvas_cull_mask=view["cull"], snap_2d=list(view["snap"]),
                                     clear_color=list(view["clear"]))
        if s["viewports"]:
            snapshot["viewports"] = [_resolved_viewport(v, *s["viewports"][v])
                                     for v in sorted(s["viewports"])]
        snapshots.append(snapshot)
    return resolved(snapshots)


# ------------------------------------------------------------------------------ valid recordings

def every_type():
    """One global per row of the type table. "G_upper" pins the name order by code unit."""
    return {
        "G_upper": value("float", [0.25]),
        "g_bool": value("bool", [1]),
        "g_bvec3": value("int", [5]),
        "g_color": value("color", [0.25, 0.5, 0.75, 1.0]),
        "g_float": value("float", [1.5]),
        "g_int": value("int", [-3]),
        "g_ivec2": value("vector2i", [1, -2]),
        "g_ivec3": value("vector3i", [1, 2, 3]),
        "g_ivec4": value("vector4i", [1, 2, 3, 4]),
        "g_mat2": value("packed_float32_array", [1, 0, 0, 1], n=4),
        "g_mat3": value("basis", [1, 0, 0, 0, 1, 0, 0, 0, 1]),
        "g_mat4": value("projection", [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]),
        "g_rect2": value("rect2", [0.0, 0.5, 1.5, 2.0]),
        "g_rect2i": value("rect2i", [0, 1, 4, 4]),
        "g_sampler": value("rid", tex=12),
        "g_sampler_none": value("nil"),
        "g_transform": value("transform3d", [1, 0, 0, 0, 1, 0, 0, 0, 1, 2, 3, 4]),
        "g_transform_2d": value("transform2d", [1, 0, 0, 1, 8, 16]),
        "g_uint": value("int", [4294967295]),
        "g_vec2": value("vector2", [0.5, -0.5]),
        "g_vec3": value("vector3", [1.0, 2.0, 3.0]),
        "g_vec4": value("vector4", [1.0, 2.0, 3.0, 4.0]),
    }


def _full_draw():
    """Particles, a dynamic mesh, material and instance parameters and a `time` shader."""
    draw = copy.deepcopy(particles.mini_pt_states()[0])
    draw["shaders"][2] = g6.shader(
        version=1, hash=g6.HASH_SHADER3, payload_bytes=len(g6.SHADER3_TIME_PAYLOAD),
        uses=["global_uniform", "time"],
    )
    draw["materials"][2] = g6.material(version=1, shader=2, params=g6.MINI_MATERIAL_PARAMS)
    draw["items"][2] = dict(draw["items"][1]) | g6.item(
        parent=("canvas", 1), children=[], xform=[1.0, 0.0, 0.0, 1.0, 32.0, 0.0], draw_index=1,
        content_version=1, material=2,
        instance_params=[g6.param("flash", "float", floats=[0.5])],
        commands=[g6.add_texture_rect(tid, False, False, RECT) for tid in (8, 9, 10, 11)],
    )
    draw["canvases"] = {1: g6.root_canvas([1, 2])}
    return draw


def full_states():
    textures = {
        1: image(g6.PAYLOAD_A1, "RGBA8", 16, 16),
        2: unsupported_image(),
        3: _bare("placeholder"),
        4: viewport_texture(1),
        5: proxy(1),
        6: proxy(3),
        7: proxy(4),
        8: canvas_texture(1, 1, 3, [1.0, 1.0, 1.0, 1.0]),
        9: canvas_texture(None, 4, 5, [0.5, 0.25, 0.125, 16.0]),
        10: canvas_texture(1, 6, 7, [1.0, 0.0, 0.0, 2.5]),
        11: canvas_texture(1, 13, None, [1.0, 1.0, 1.0, 1.0]),
        12: image(g6.PAYLOAD_A2, "RGBA8", 16, 16),  # named by a global alone
        13: image(g6.PAYLOAD_P, "RGBA8", 8, 8, True),  # named by maps alone
    }
    viewport = _viewport(
        origin="created", parent=0, active=True, active_seq=1, size=(64, 48), transparent=False,
        update="always", once_seq=0, clear="always", clear_seq=0, renders_3d=False, cull=ALL_BITS,
        tfilter="linear", trepeat="disabled", snap=(False, False), canvases=[], floats=IDENTITY,
    )
    states = [state(_full_draw(), textures, globals_=every_type(), unsupported=[CHANNEL],
                    viewports={1: viewport})]
    step(states, lambda s: s["globals"].update(g_added=value("float", [2.0])))
    step(states, lambda s: s["globals"].update(g_float=value("float", [-2.5])))
    step(states, lambda s: s["globals"].pop("g_added"))
    step(states, lambda s: s["root_view"].update(clear=[0.5, 0.125, 0.0, 0.75], cull=3))
    step(states, edit_texture(8, normal=13))
    step(states, edit_texture(10, shading=[1.0, 0.0, 0.0, 8.0]))

    def snap_on(s):
        s["root_view"]["snap"] = [True, False]
        s["unsupported"].append(dict(SNAP))

    def snap_off(s):
        s["root_view"]["snap"] = [False, False]
        s["unsupported"].remove(SNAP)

    step(states, snap_on)
    step(states, snap_off)
    step(states, lambda s: None)  # sent as a full
    return states


def echo_states():
    """No globals at first, no shader time, and flags that are on in the session."""
    textures = {1: image(g6.PAYLOAD_A1, "RGBA8", 16, 16),
                8: canvas_texture(1, 1, None, [1.0, 1.0, 1.0, 1.0])}
    states = [state(particles.g11.mini_state({}), textures, unsupported=[SNAP], snap=(True, False))]

    def snap_off(s):
        s["root_view"]["snap"] = [False, False]
        s["unsupported"] = []

    step(states, snap_off)
    step(states, lambda s: s["globals"].update(g_float=value("float", [1.0])))
    step(states, lambda s: s["globals"].clear())
    return states


def small_states():
    """The base of the single-fault vectors. Canvas texture 6 reaches image 8 only through
    proxy 5, and names image 1 as a map alone."""
    textures = {
        1: image(g6.PAYLOAD_A1, "RGBA8", 16, 16),
        2: unsupported_image(),
        3: freed(image(g6.PAYLOAD_F, "LA8", 4, 4)),
        4: canvas_texture(None, None, None, [1.0, 1.0, 1.0, 1.0]),
        5: proxy(8),
        6: canvas_texture(9, 5, 1, [0.5, 0.5, 0.5, 4.0]),
        8: image(g6.PAYLOAD_P, "RGBA8", 8, 8, True),
        9: image(g6.PAYLOAD_A1, "RGBA8", 16, 16),  # the diffuse, so a map rule fails alone
        12: image(g6.PAYLOAD_A2, "RGBA8", 16, 16),
    }
    globals_ = {
        "g_float": value("float", [1.5]),
        "g_mat2": value("packed_float32_array", [1, 0, 0, 1], n=4),
        "g_tex": value("rid", tex=12),
    }
    states = [state(particles.g11.mini_state({}), textures, globals_=globals_)]
    step(states, lambda s: s["globals"].update(g_float=value("float", [2.0])))
    return states


# Above 2^24, so that it and the next ID are one float32.
LARGE_ID = 16777216


def limit_states():
    """Map IDs that float32 cannot tell apart, up to the largest ID. The last patch lists the
    canvas texture again, unchanged, at another offset."""
    states = small_states()[:1]
    states[0]["textures"].update(numbered(
        {tid: _bare("placeholder") for tid in (LARGE_ID, LARGE_ID + 1, ALL_BITS)}))
    states[0]["textures"][6]["canvas"].update(
        normal=LARGE_ID, specular=ALL_BITS, shading=[0.0, 0.5, 0.5, 4.0])
    states[0]["globals"]["g_tex"] = value("rid", tex=ALL_BITS)
    step(states, edit_texture(6, normal=LARGE_ID + 1))
    step(states, lambda s: (s["globals"].update(g_float=value("float", [2.0])),
                            s.update(relist={6})))
    return states


# ----------------------------------------------------------------------------- invalid vectors

SMALL = 0x40


def _model_errors(suite):
    def add(name, code, change, *, at=1):
        states = small_states()
        for seq, s in enumerate(states, 1):
            if seq == at or at == 1:
                change(s)
        data, _ = recording(states, session(SMALL))
        suite.invalid(name, data, code)

    def texture(tid, entry):
        return lambda s: s["textures"].update({tid: dict(entry, id=tid)})

    def maps(**canvas):
        return lambda s: s["textures"][6]["canvas"].update(canvas)

    def both(*changes):
        def change(s):
            for one in changes:
                one(s)
        return change

    def global_(name, entry):
        return lambda s: s["globals"].update({name: entry})

    add("global-texture-missing", "texture-ref", global_("g_tex", value("rid", tex=99)))
    add("global-texture-removed", "texture-ref", lambda s: s["textures"].pop(12), at=2)
    add("map-missing", "texture-ref", maps(normal=99))
    add("map-unsupported", "texture-ref", maps(normal=2))
    add("map-freed", "texture-ref", maps(specular=3))
    add("map-canvas", "texture-ref", maps(normal=4))
    add("map-proxy-unsupported", "texture-ref", texture(5, proxy(2)))
    add("map-proxy-freed", "texture-ref", texture(5, proxy(3)))
    add("map-proxy-canvas", "texture-ref", texture(5, proxy(4)))
    add("map-unsupported-proxy", "texture-ref",
        texture(5, proxy(None, status="unsupported", reason="proxy-unresolved")))
    add("map-removed", "texture-ref", lambda s: s["textures"].pop(1), at=2)
    add("map-target-freed", "texture-ref",
        texture(1, freed(image(g6.PAYLOAD_A1, "RGBA8", 16, 16))), at=2)
    add("map-target-spoiled", "texture-ref", texture(1, unsupported_image(version=2)), at=2)
    add("map-proxy-target-freed", "texture-ref",
        texture(8, freed(image(g6.PAYLOAD_P, "RGBA8", 8, 8, True))), at=2)
    add("map-proxy-target-spoiled", "texture-ref", texture(8, unsupported_image(version=2)), at=2)

    add("map-equal-version", "texture-version", maps(normal=1), at=2)
    add("shininess-equal-version", "texture-version", maps(shading=[0.5, 0.5, 0.5, 8.0]), at=2)

    def limit(name, change):
        states = limit_states()[:1]
        step(states, change)
        data, _ = recording(states, session(SMALL))
        suite.invalid(name, data, "texture-version")

    limit("map-large-id-equal-version",
          lambda s: s["textures"][6]["canvas"].update(normal=LARGE_ID + 1))
    limit("shading-negative-zero-equal-version", lambda s: (
        s["textures"][6]["canvas"].update(shading=[-0.0, 0.5, 0.5, 4.0]), s.update(relist={6})))

    over = ALL_BITS + 1
    listed = texture(over, _bare("placeholder"))
    add("map-id-over-u32", "meta-schema", maps(normal=over))
    add("map-id-over-u32-listed", "meta-schema", both(listed, maps(normal=over)))
    add("global-id-over-u32", "param-entry", global_("g_tex", value("rid", tex=over)))
    add("global-id-over-u32-listed", "meta-schema",
        both(listed, global_("g_tex", value("rid", tex=over))))
    add("map-id-u32-max-missing", "texture-ref", maps(specular=ALL_BITS))
    add("global-id-u32-max-missing", "texture-ref",
        global_("g_tex", value("rid", tex=ALL_BITS)))

    add("global-type", "param-entry", global_("g_float", value("plane", [0, 1, 0, 0])))
    add("global-type-array", "param-entry",
        global_("g_mat2", value("packed_int32_array", [1, 0, 0, 1], n=4)))
    add("global-array-n", "param-entry",
        global_("g_mat2", value("packed_float32_array", [1, 0, 0], n=3)))
    add("global-scalar-n", "param-entry", global_("g_float", value("float", [1, 2], n=2)))
    add("global-rid-without-tex", "param-entry", global_("g_tex", value("rid")))

    def entries(*listed):
        return lambda s: s.update(unsupported=[dict(e) for e in listed])

    add("channel-entry-op", "unsupported-mismatch",
        entries(CHANNEL | dict(op="canvas_texture_set_size_override")))
    add("channel-entry-twice", "unsupported-mismatch", entries(CHANNEL, CHANNEL))
    add("channel-texture-reason", "meta-schema", lambda s: s["textures"][4].update(
        status="unsupported", reason="canvas-texture-channel"))

    def flags(snap):
        return lambda s: s["root_view"].update(snap=list(snap))

    add("snap-missing", "unsupported-mismatch", flags((False, True)))
    add("snap-missing-patch", "unsupported-mismatch", flags((True, False)), at=2)
    add("snap-left-over", "unsupported-mismatch", entries(SNAP))
    states = small_states()
    both(flags((True, False)), entries(SNAP))(states[0])
    states[1]["unsupported"] = [dict(SNAP)]  # unchanged, so the patch sends null
    data, _ = recording(states, session(SMALL))
    suite.invalid("snap-left-over-patch", data, "unsupported-mismatch")


def _meta_errors(suite):
    """Faults made by editing the metadata of a valid recording."""
    base, _ = recording(small_states(), session(SMALL))
    states = small_states()
    step(states, lambda s: (s["globals"].pop("g_float"), s["globals"].pop("g_mat2")))
    removing, _ = recording(states, session(SMALL))

    def add(name, code, change, *, data=base, index=1):
        suite.invalid(name, rewrite(data, index, change), code)

    def replace(meta, edited):
        meta.clear()
        meta.update(edited)

    def insert(key, entry, at="root_view"):
        return lambda m, _: replace(m, before(m, at, {key: entry}))

    states = small_states()
    states[1]["textures"][1] = dict(states[1]["textures"][1], version=2)
    listing, _ = recording(states, session(SMALL))
    add("patch-texture-entry-incomplete", "meta-schema",
        lambda m, _: [m["textures"][0].pop(k)
                      for k in ("adopted_content", "source_format", "variants")],
        data=listing, index=2)

    # A global's type is checked after the older keys and before the keys that follow it.
    def plane(*faults):
        def change(m, blocks):
            m["globals"][0].update(type="plane")
            for fault in faults:
                fault(m)

        return change

    add("global-type-before-status", "meta-schema", plane(lambda m: m.update(status="x")))
    add("global-type-before-texture-version", "meta-schema",
        plane(lambda m: m["textures"][0].update(version=0)))
    add("global-type-before-base-seq", "meta-schema", plane(lambda m: m.update(base_seq=0)),
        index=2)
    add("global-type-before-shader-time", "param-entry", plane(
        lambda m: replace(m, before(m, "predict_check", {"shader_time": {"f": -1}}))))

    add("root-view-missing", "canvas2d-grant", lambda m, _: m.pop("root_view"))
    add("canvas-short-shape", "canvas2d-grant",
        lambda m, _: [m["textures"][5]["canvas"].pop(k) for k in ("normal", "specular", "f")])
    add("globals-unsorted", "meta-schema", lambda m, _: (
        m["globals"][0].update(name="g_mat2"), m["globals"][1].update(name="g_float")))
    add("globals-repeated", "meta-schema", lambda m, _: m["globals"][1].update(name="g_float"))
    add("removed-globals-unsorted", "meta-schema",
        lambda m, _: m["removed_globals"].reverse(), data=removing, index=3)
    add("removed-globals-repeated", "meta-schema",
        lambda m, _: m.update(removed_globals=["g_float", "g_float"]), data=removing, index=3)
    add("globals-empty", "meta-schema", insert("globals", [], at="removed_globals"), data=removing,
        index=3)
    add("removed-globals-empty", "meta-schema", insert("removed_globals", []), index=2)
    add("removed-globals-in-full", "patch-encoding", insert("removed_globals", ["g_none"]))
    add("removed-globals-unknown", "patch-removed", insert("removed_globals", ["g_none"]),
        index=2)
    add("removed-globals-listed", "patch-removed", insert("removed_globals", ["g_float"]),
        index=2)
    add("globals-offset", "param-offset", lambda m, _: m["globals"][1].update(f=0))
    add("shading-offset", "param-offset",
        lambda m, _: m["textures"][5]["canvas"].update(f=m["textures"][5]["canvas"]["f"] + 1))
    add("clear-color-offset", "param-offset",
        lambda m, _: m["root_view"].update(f=m["root_view"]["f"] + 1))
    add("cull-mask-range", "meta-schema",
        lambda m, _: m["root_view"].update(canvas_cull_mask=ALL_BITS + 1))
    add("snap-2d-shape", "meta-schema", lambda m, _: m["root_view"].update(snap_2d=[False]))
    add("root-view-order", "meta-schema", lambda m, _: m.update(root_view=dict(
        reversed(list(m["root_view"].items())))))

    def number(name, where, x):
        def change(m, blocks):
            at = where(m)
            data = bytearray(blocks[PARAM_F64])
            struct.pack_into("<d", data, 8 * at, x)
            blocks[PARAM_F64] = bytes(data)

        add(name, "meta-schema", change)

    def clear(m):
        return m["root_view"]["f"]

    def shininess(m):
        return m["textures"][5]["canvas"]["f"] + 3

    number("clear-color-not-binary32", clear, 0.1)
    number("clear-color-infinite", clear, float("inf"))
    number("shading-not-binary32", shininess, 0.1)
    number("shading-nan", shininess, float("nan"))


def _plain_errors(suite):
    """A session without the grant carries none of its additions."""
    states = small_states()
    for s in states:
        s["globals"] = {}
        s["textures"] = {t: s["textures"][t] for t in (1, 4)}
    base, _ = recording(states, session(SMALL, grant=None), build=plain_transaction)

    def add(name, code, change, *, index=1):
        suite.invalid(name, rewrite(base, index, change), code)

    def insert(key, entry):
        def change(meta, _):
            # A recorded transaction ends `..., predict_check, blocks`.
            edited = before(meta, "predict_check", {key: entry})
            meta.clear()
            meta.update(edited)

        return change

    add("root-view-without-grant", "canvas2d-grant",
        insert("root_view", dict(canvas_cull_mask=ALL_BITS, snap_2d=[False, False], f=0)))
    add("globals-without-grant", "canvas2d-grant",
        insert("globals", [dict(name="g_none", type="nil", n=1, tex=None, f=0)]))
    add("removed-globals-without-grant", "canvas2d-grant",
        insert("removed_globals", ["g_none"]), index=2)
    add("canvas-long-shape-without-grant", "canvas2d-grant",
        lambda m, _: m["textures"][1]["canvas"].update(normal=None, specular=None, f=0))
    add("channel-entry-without-grant", "meta-schema",
        lambda m, _: m.update(unsupported=[dict(CHANNEL)]))
    add("channel-entry-before-texture-ref", "meta-schema", lambda m, _: (
        m.update(unsupported=[dict(CHANNEL)]),
        m["textures"][1]["canvas"].update(diffuse=99)))


def _session_errors(suite):
    def add(name, code, head):
        data, _ = recording(small_states(), head)
        suite.invalid(name, data, code)

    def grant(**changes):
        return session(SMALL, grant=SAMPLING | changes)

    add("grant-version", "meta-schema", grant(version=4))
    add("grant-anisotropy", "meta-schema", grant(anisotropy=3))
    add("grant-mipmap-blend", "meta-schema", grant(mipmap_blend="cubic"))
    add("grant-mipmap-bias", "meta-schema", grant(mipmap_bias=0.1))
    add("grant-key-order", "meta-schema",
        session(SMALL, grant=dict(reversed(list(SAMPLING.items())))))
    meta, blocks = session(SMALL, live=True, echo=True)
    meta = before({k: v for k, v in meta.items() if k != "input_echo"}, "blocks",
                  {"input_echo": True})
    add("grant-before-input-echo", "meta-schema", (meta, blocks))
    add("both-grants", "rigid3d-grant", session(SMALL, live=True, viewports="on", rigid3d=1))
    add("both-grants-materials", "rigid3d-grant",
        session(SMALL, live=True, viewports="on", rigid3d=3))


# ------------------------------------------------------------------------------- hello vectors

def _control(suite):
    preview = dict(page=16, region=16)
    valid = {
        "hello-canvas2d": hello(canvas2d=1),
        "hello-canvas2d-v2": hello(canvas2d=2),
        "hello-canvas2d-v3": hello(canvas2d=3),
        "hello-canvas2d-suffix": hello(input_echo=True, canvas2d=1, loading_previews=preview,
                                       client_flipbooks=True),
    }
    invalid = {
        "hello-canvas2d-version": hello(canvas2d=4),
        "hello-canvas2d-boolean": hello(canvas2d=True),
        "hello-canvas2d-after-preview": hello(loading_previews=preview, canvas2d=1),
        # A whole rigid3d version 3 offer, with `canvas2d` added.
        "hello-canvas2d-rigid3d-materials": hello(
            credit_stage="submitted", presentation_backing_h=360, presentation_css_h=360,
            texture_encodings="decoded", gpu_formats="none", canvas2d=1, rigid3d=3,
        ),
    }
    # No index lists these: the shared hello suite is also the capture's, which lacks the key.
    for group, entries in (("valid", valid), ("invalid", invalid)):
        for name, data in entries.items():
            suite.output(f"control/{group}/{name}.json", as_json(data))


def canvas2d_cases(suite):
    for alias, payload in PAYLOADS.items():
        suite.payload(alias, payload)

    def add(name, states, head, **options):
        data, decoded = recording(states, head, **options)
        suite.valid(name, data, decoded, (name, oracle(states)))

    states = full_states()
    add("canvas2d", states, session(1), fulls=(1, len(states)))
    add("canvas2d-inline", states[:3], session(2, delivery="inline"), inline=True)
    add("canvas2d-input-echo", echo_states(), session(
        3, live=True, echo=True, viewports="off", snap=(True, False),
        grant=dict(version=1, mipmap_blend="nearest", anisotropy=16, mipmap_bias=0),
    ))
    add("canvas2d-small", small_states(), session(SMALL))
    add("canvas2d-limits", limit_states(), session(4))
    _model_errors(suite)
    _meta_errors(suite)
    _plain_errors(suite)
    _session_errors(suite)
    _control(suite)

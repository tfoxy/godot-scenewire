"""Viewport surfaces and credit-window recordings from an independent state model."""

import copy

from case_builders import draw_oracle, draw_records, session, transaction as wire_transaction
from scene_cases import particles
import states_draw as g6
from wire import assemble


IDENTITY = [1.0, 0.0, 0.0, 1.0, 0.0, 0.0]
WHITE = [1.0, 1.0, 1.0, 1.0]
NO_RECT = [0.0, 0.0, 0.0, 0.0]
DEFAULT_FILTER = "nearest"
DEFAULT_REPEAT = "disabled"
VIEWPORTS_FULLS = (1, 9)

ITEM_KEYS = ("id", "origin", "parent", "children", "visible", "draw_index", "z_index",
             "z_relative", "behind", "clip", "custom_rect", "visibility_layer", "texture_filter",
             "texture_repeat", "material", "use_parent_material", "instance_params",
             "canvas_group", "copy_to_backbuffer", "content_version", "commands")
TEXTURE_KEYS = ("id", "origin", "adopted_content", "kind", "status", "reason", "version", "hash",
                "format", "source_format", "width", "height", "mipmaps", "payload_bytes",
                "variants")
VIEWPORT_KEYS = ("id", "origin", "parent", "active", "active_seq", "size", "transparent",
                 "update", "once_seq", "clear", "clear_seq", "disable_2d", "renders_3d", "hdr_2d",
                 "msaa_2d", "canvas_cull_mask", "default_texture_filter",
                 "default_texture_repeat", "snap_2d", "canvases", "f")
UPDATES = ("disabled", "once", "when_visible", "when_parent_visible", "always")
CLEARS = ("always", "never", "next_frame")
FILTERS = ("nearest", "linear", "nearest_mipmaps", "linear_mipmaps",
           "nearest_mipmaps_anisotropic", "linear_mipmaps_anisotropic")
REPEATS = ("disabled", "enabled", "mirror")
VIEWPORT_REASONS = {"viewport-3d": "viewport_attach_camera",
                    "viewport-hdr-2d": "viewport_set_use_hdr_2d",
                    "viewport-msaa-2d": "viewport_set_msaa_2d"}
VIEWPORT_3D = {"op": "viewport_attach_camera", "item": None, "reason": "viewport-3d"}
DERIVED_4 = {"op": "canvas_item_add_texture_rect", "item": 4, "reason": "unsupported-texture"}
CMD_FLOATS = {"add_texture_rect": 8, "add_texture_rect_region": 12, "add_rect": 8}
TABLES = ("removed_canvases", "removed_items", "removed_textures", "removed_meshes",
          "removed_shaders", "removed_materials", "canvases", "items", "textures", "meshes",
          "shaders", "materials")


def _patch_texture(tid):
    meta, _ = wire_transaction(g6.full_transaction_bytes(1, 1, particles.STATES[0]))
    return next(texture for texture in meta["textures"] if texture["id"] == tid)


def with_kind_key(entry: dict, key: str, value) -> dict:
    """entry with a kind key right after `variants`."""
    out = {}
    for k, v in entry.items():
        out[k] = v
        if k == "variants":
            out[key] = value
    return out


def _bare(kind: str, *, status: str = "ok", reason=None, version: int = 1, origin="created",
          key: str | None = None, value=None) -> dict:
    e = {"id": 0, "origin": origin, "adopted_content": "current" if origin == "adopted" else None,
         "kind": kind, "status": status, "reason": reason, "version": version, "hash": None,
         "format": None, "source_format": None, "width": 0, "height": 0, "mipmaps": False,
         "payload_bytes": 0, "variants": [], "canvas": None}
    return with_kind_key(e, key, value) if key else e


def viewport_texture(vid: int, **kw) -> dict:
    return _bare("viewport", key="viewport", value=vid, **kw)


def proxy(target, **kw) -> dict:
    return _bare("proxy", key="target", value=target, **kw)


def freed(entry: dict) -> dict:
    """entry as a `freed` tombstone (same version; a kind key keeps its last value)."""
    out = dict(entry, status="freed", reason=None, hash=None, format=None, source_format=None,
               width=0, height=0, mipmaps=False, payload_bytes=0, variants=[], canvas=None)
    out.pop("size_override", None)
    return out


def _item(canvas: int, draw_index: int, x: float, y: float, tex: int, rect) -> tuple:
    entry = {"origin": "created", "parent": {"kind": "canvas", "id": canvas}, "children": [],
             "visible": True, "draw_index": draw_index, "z_index": 0, "z_relative": True,
             "behind": False, "clip": False, "custom_rect": False,
             "visibility_layer": 4294967295, "texture_filter": "default",
             "texture_repeat": "default", "material": None, "use_parent_material": False,
             "instance_params": [], "canvas_group": None, "copy_to_backbuffer": None,
             "content_version": 1}
    command = ({"op": "add_texture_rect", "tex": tex, "tile": False, "transpose": False},
               list(rect) + WHITE)
    return entry, [command], [1.0, 0.0, 0.0, 1.0, x, y] + WHITE + WHITE + NO_RECT


def _viewport(*, origin: str, parent, active: bool, active_seq: int, size, transparent: bool,
              update: str, once_seq: int, clear: str, clear_seq: int, renders_3d: bool,
              cull: int, tfilter: str, trepeat: str, snap, canvases, floats) -> tuple:
    entry = {"origin": origin, "parent": parent, "active": active, "active_seq": active_seq,
             "size": list(size), "transparent": transparent, "update": update,
             "once_seq": once_seq, "clear": clear, "clear_seq": clear_seq, "disable_2d": False,
             "renders_3d": renders_3d, "hdr_2d": False, "msaa_2d": 0, "canvas_cull_mask": cull,
             "default_texture_filter": tfilter, "default_texture_repeat": trepeat,
             "snap_2d": list(snap), "canvases": [list(r) for r in canvases]}
    assert len(floats) == 6 * (1 + len(canvases))
    return entry, list(floats)


def viewport_states() -> list[dict]:
    """The nine states of viewports.rs16 (see VIEWPORTS_DESCRIPTION)."""
    img = dict(_patch_texture(1))
    unsup = dict(_patch_texture(3), id=2)
    assert img["status"] == "ok" and unsup["status"] == "unsupported"
    textures = {
        1: img,
        2: unsup,
        3: viewport_texture(1, origin="adopted"),
        4: viewport_texture(2),
        5: proxy(9),
        6: proxy(2),
        7: dict(_bare("canvas"), canvas={"diffuse": 5, "filter": "default", "repeat": "default"}),
        8: proxy(None, status="unsupported", reason="proxy-unresolved"),
        9: viewport_texture(3),
    }
    for tid, t in textures.items():
        t["id"] = tid
    s1 = {
        "unsupported": [DERIVED_4],
        "canvases": {
            1: ({"origin": "root-query", "role": "root", "attached": True, "layer": 0,
                 "sublayer": 0, "items": [1, 2, 6]}, IDENTITY + WHITE),
            2: ({"origin": "created", "role": None, "attached": False, "layer": 0,
                 "sublayer": 0, "items": [3, 4]}, IDENTITY + WHITE),
            3: ({"origin": "created", "role": None, "attached": True, "layer": 1,
                 "sublayer": 0, "items": [5]}, [1.0, 0.0, 0.0, 1.0, 0.0, 128.0] + WHITE),
        },
        "items": {
            1: _item(1, 0, 0.0, 0.0, 3, [0.0, 0.0, 64.0, 48.0]),
            2: _item(1, 1, 80.0, 0.0, 7, [0.0, 0.0, 16.0, 16.0]),
            3: _item(2, 0, 4.0, 4.0, 5, [0.0, 0.0, 16.0, 16.0]),
            4: _item(2, 1, 24.0, 4.0, 6, [0.0, 0.0, 8.0, 8.0]),
            5: _item(3, 0, 8.0, 8.0, 4, [0.0, 0.0, 32.0, 32.0]),
            6: _item(1, 2, 160.0, 0.0, 9, [0.0, 0.0, 16.0, 16.0]),
        },
        "textures": textures,
        "viewports": {
            1: _viewport(origin="adopted", parent=0, active=True, active_seq=1, size=(64, 48),
                         transparent=False, update="always", once_seq=0, clear="always",
                         clear_seq=0, renders_3d=False, cull=4294967295, tfilter="linear",
                         trepeat="disabled", snap=(False, False),
                         canvases=[(2, 0, 0), (3, 1, 0)],
                         floats=IDENTITY + IDENTITY + [0.5, 0.0, 0.0, 0.5, 8.0, 8.0]),
            2: _viewport(origin="created", parent=1, active=True, active_seq=2, size=(32, 32),
                         transparent=True, update="when_parent_visible", once_seq=0,
                         clear="next_frame", clear_seq=1, renders_3d=False, cull=1,
                         tfilter="nearest", trepeat="enabled", snap=(True, False),
                         canvases=[(2, 0, 0)], floats=IDENTITY + [1.0, 0.0, 0.0, 1.0, 2.0, 2.0]),
            3: _viewport(origin="created", parent=None, active=False, active_seq=0,
                         size=(16, 16), transparent=False, update="disabled", once_seq=0,
                         clear="always", clear_seq=0, renders_3d=False, cull=4294967295,
                         tfilter="linear", trepeat="disabled", snap=(False, False), canvases=[],
                         floats=IDENTITY),
        },
    }
    states = [s1]

    def step(fn):
        s = copy.deepcopy(states[-1])
        fn(s)
        states.append(s)

    def vp(s, vid, **changes):
        entry, floats = s["viewports"][vid]
        floats = changes.pop("floats", floats)
        s["viewports"][vid] = (dict(entry, **changes), floats)

    # 2: viewport 1's global canvas transform moves (floats only)
    step(lambda s: vp(s, 1, floats=[1.0, 0.0, 0.0, 1.0, -4.0, 0.0] + s["viewports"][1][1][6:]))
    # 3: viewport 2 resizes
    step(lambda s: vp(s, 2, size=[48, 40]))
    # 4: viewport 3 switches to once
    step(lambda s: vp(s, 3, update="once", once_seq=1))

    # 5: proxy 5 re-points from viewport texture 9 to image 1
    def s5(s):
        s["textures"][5] = dict(s["textures"][5], target=1, version=2)
    step(s5)

    # 6: viewport 2 renders 3D; the sticky session-level entry appears
    def s6(s):
        vp(s, 2, renders_3d=True)
        s["unsupported"] = [VIEWPORT_3D] + s["unsupported"]
    step(s6)

    # 7: image 1 is freed; proxy 5 keeps its tombstone
    def s7(s):
        s["textures"][1] = freed(s["textures"][1])
    step(s7)

    # 8: viewport 3 is removed and its viewport texture freed (item 6 still names it)
    def s8(s):
        del s["viewports"][3]
        s["textures"][9] = freed(s["textures"][9])
    step(s8)
    # 9: full, unchanged
    step(lambda s: None)
    return states


def _differs_vp(a: tuple, b: tuple) -> bool:
    return a[0] != b[0] or g6.f32_pattern(a[1]) != g6.f32_pattern(b[1])


def _differs_item(a: tuple, b: tuple) -> bool:
    return a[0] != b[0] or g6.f32_pattern(a[2]) != g6.f32_pattern(b[2])


def _differs_canvas(a: tuple, b: tuple) -> bool:
    return a[0] != b[0] or g6.f32_pattern(a[1]) != g6.f32_pattern(b[1])


def _block(name: str, btype: str, data: bytes, count: int) -> tuple[dict, bytes]:
    return {"name": name, "type": btype, "count": count}, data


def _f32(values: list[float]) -> bytes:
    return g6.f32s(values)


def transaction(seq: int, base: dict | None, cur: dict, *, vp_hook=None, meta_hook=None
                ):
    """One transaction record: a full when base is None, else a patch against base (seq-1).
    vp_hook(list of (id, json, floats)) may reorder or edit the listed viewports before their
    offsets are assigned; meta_hook(meta, blocks) -> (meta, blocks) edits the result (blocks as
    [(descriptor, bytes)])."""
    full = base is None
    b = base or {"unsupported": None, "canvases": {}, "items": {}, "textures": {},
                 "viewports": {}}
    item_f32: list[float] = []
    canvas_f32: list[float] = []
    cmd_f32: list[float] = []
    canvases = []
    for cid in sorted(cur["canvases"]):
        c = cur["canvases"][cid]
        if cid in b["canvases"] and not _differs_canvas(b["canvases"][cid], c):
            continue
        canvases.append(dict({"id": cid}, **c[0]))
        canvas_f32 += c[1]
    items = []
    for iid in sorted(cur["items"]):
        it = cur["items"][iid]
        old = b["items"].get(iid)
        if old is not None and not _differs_item(old, it):
            continue
        entry = dict({"id": iid}, **it[0])
        if old is not None and old[0]["content_version"] == it[0]["content_version"]:
            entry["commands"] = None
        else:
            cmds = []
            for cj, cf in it[1]:
                cmds.append(dict(cj, f=len(cmd_f32)))
                cmd_f32 += cf
            entry["commands"] = cmds
        assert tuple(entry) == ITEM_KEYS
        items.append(entry)
        item_f32 += it[2]
    textures = [cur["textures"][t] for t in sorted(cur["textures"])
                if b["textures"].get(t) != cur["textures"][t]]
    unsupported = cur["unsupported"]
    if not full and unsupported == b["unsupported"]:
        unsupported = None
    meta = {"type": "transaction", "seq": seq, "frame": seq,
            "encoding": "full" if full else "patch", "base_seq": None if full else seq - 1,
            "status": "ok", "failures": [], "unsupported": copy.deepcopy(unsupported),
            "default_texture_filter": DEFAULT_FILTER, "default_texture_repeat": DEFAULT_REPEAT}
    for key, cur_t, base_t in (("removed_canvases", cur["canvases"], b["canvases"]),
                               ("removed_items", cur["items"], b["items"]),
                               ("removed_textures", cur["textures"], b["textures"])):
        meta[key] = sorted(set(base_t) - set(cur_t))
    meta.update(removed_meshes=[], removed_shaders=[], removed_materials=[],
                canvases=canvases, items=items, textures=copy.deepcopy(textures), meshes=[],
                shaders=[], materials=[])
    removed_vp = sorted(set(b["viewports"]) - set(cur["viewports"]))
    listed = [(vid, cur["viewports"][vid][0], cur["viewports"][vid][1])
              for vid in sorted(cur["viewports"])
              if vid not in b["viewports"] or _differs_vp(b["viewports"][vid],
                                                         cur["viewports"][vid])]
    if vp_hook is not None:
        listed = vp_hook(listed)
    viewport_f32: list[float] = []
    vps = []
    for vid, entry, floats in listed:
        vps.append(dict({"id": vid}, **copy.deepcopy(entry), f=len(viewport_f32)))
        viewport_f32 += floats
    if removed_vp:
        meta["removed_viewports"] = removed_vp
    if vps:
        meta["viewports"] = vps
    blocks = [_block("item_f32", "f32", _f32(item_f32), len(item_f32)),
              _block("canvas_f32", "f32", _f32(canvas_f32), len(canvas_f32)),
              _block("cmd_f32", "f32", _f32(cmd_f32), len(cmd_f32)),
              _block("cmd_i32", "i32", b"", 0),
              _block("mesh_f32", "f32", b"", 0),
              _block("param_f64", "f64", b"", 0),
              _block("backbuffer_f32", "f32", b"", 0),
              _block("mesh_u8", "u8", b"", 0),
              _block("mm_f32", "f32", b"", 0)]
    if vps:
        blocks.append(_block("viewport_f32", "f32", _f32(viewport_f32), len(viewport_f32)))
    if meta_hook is not None:
        meta, blocks = meta_hook(meta, blocks)
    meta = dict(meta, blocks=[d for d, _ in blocks])
    return meta, [data for _, data in blocks]


def _named(meta: dict, dec: list) -> dict:
    return {d["name"]: v for d, v in zip(meta["blocks"], dec)}


def resolve_viewports(decoded: dict) -> dict:
    """render-stream-24-resolved/1 from the decoded form (wire semantics only)."""
    st = None
    txs = []
    for rec in decoded:
        m = rec["meta"]
        if m["type"] != "transaction":
            continue
        blk = _named(m, rec["blocks"])
        if m["encoding"] == "full":
            st = {"unsupported": None, "canvases": {}, "items": {}, "textures": {},
                  "viewports": {}}
        else:
            st = copy.deepcopy(st)
        for rid in m["removed_canvases"]:
            del st["canvases"][rid]
        for rid in m["removed_items"]:
            del st["items"][rid]
        for rid in m["removed_textures"]:
            del st["textures"][rid]
        for rid in m.get("removed_viewports", []):
            del st["viewports"][rid]
        cf = blk["canvas_f32"]
        for k, c in enumerate(m["canvases"]):
            st["canvases"][c["id"]] = dict(c, xform=cf[10 * k:10 * k + 6],
                                           modulate=cf[10 * k + 6:10 * k + 10])
        itf, cmf = blk["item_f32"], blk["cmd_f32"]
        for k, it in enumerate(m["items"]):
            f = itf[18 * k:18 * k + 18]
            entry = {key: v for key, v in it.items() if key != "commands"}
            entry.update(xform=f[0:6], modulate=f[6:10], self_modulate=f[10:14],
                         custom_rect_rect=f[14:18])
            if it["commands"] is None:
                entry["commands"] = st["items"][it["id"]]["commands"]
            else:
                cmds = []
                for c in it["commands"]:
                    assert c["op"] == "add_texture_rect"
                    o = c["f"]
                    cmds.append({"op": c["op"], "tex": c["tex"], "tile": c["tile"],
                                 "transpose": c["transpose"], "rect": cmf[o:o + 4],
                                 "modulate": cmf[o + 4:o + 8]})
                entry["commands"] = cmds
            st["items"][it["id"]] = entry
        for t in m["textures"]:
            st["textures"][t["id"]] = t
        vf = blk.get("viewport_f32", [])
        for v in m.get("viewports", []):
            o = v["f"]
            rows = len(v["canvases"])
            entry = {key: val for key, val in v.items() if key != "f"}
            entry["floats"] = {"global_xform": vf[o:o + 6],
                               "canvas_xforms": [vf[o + 6 * (r + 1):o + 6 * (r + 2)]
                                                 for r in range(rows)]}
            st["viewports"][v["id"]] = entry
        if m["unsupported"] is not None:
            st["unsupported"] = m["unsupported"]
        state = {"status": m["status"], "failures": m["failures"],
                 "unsupported": st["unsupported"],
                 "default_texture_filter": m["default_texture_filter"],
                 "default_texture_repeat": m["default_texture_repeat"],
                 "canvases": [st["canvases"][i] for i in sorted(st["canvases"])],
                 "items": [st["items"][i] for i in sorted(st["items"])],
                 "textures": [st["textures"][i] for i in sorted(st["textures"])],
                 "meshes": [], "shaders": [], "materials": []}
        if st["viewports"]:
            state["viewports"] = [st["viewports"][i] for i in sorted(st["viewports"])]
        txs.append({"seq": m["seq"], "frame": m["frame"], "state": copy.deepcopy(state)})
    return {"schema": "render-stream-24-resolved/1", "transactions": txs}


def _session16(viewports="on", window=None):
    meta, blocks = session(particles.g9.session_record(
        "9" * 32, "file", "patch", "8" * 32, delivery="out-of-band",
    ))
    if viewports is None:
        del meta["viewports"]
    else:
        meta["viewports"] = viewports
    if window is not None:
        meta["stream"].update(transport="websocket", connection=1)
        meta["resources"].update(fetch="http", http_path="/resources/sha256/")
        meta["publication"]["credit_window"] = window
    return meta, blocks


def records_for(states, session, *, hooks=None):
    hooks = hooks or {}
    rows = [session]
    for seq, state in enumerate(states, 1):
        base = None if seq in VIEWPORTS_FULLS else states[seq - 2]
        change = hooks.get(seq, {})
        rows.append(transaction(seq, base, state, vp_hook=change.get("vp"),
                                meta_hook=change.get("meta")))
    return rows


def viewport_cases(suite):
    states = viewport_states()
    for window in (None, 1, 4, 8):
        name = "viewports" if window is None else f"window{window}"
        data, decoded = assemble(records_for(states, _session16(window=window)))
        suite.valid(name, data, decoded, ("viewports" if window is None else "window", resolve_viewports(decoded)))
    mini = g6.mini_state()
    rows = draw_records([mini], "9" * 32, "7" * 32)
    rows[0][0]["viewports"] = "unavailable"
    data, decoded = assemble(rows)
    suite.valid("viewports-unavailable", data, decoded,
                ("viewports-unavailable", draw_oracle([mini])))
    invalid_cases(suite)



def _all(fn, states=None, seqs=None):
    states = copy.deepcopy(states or viewport_states())
    for k, s in enumerate(states):
        if seqs is None or k + 1 in seqs:
            fn(s)
    return states


def _set_vp(vid, **changes):
    def fn(s):
        if vid in s["viewports"]:
            e, f = s["viewports"][vid]
            s["viewports"][vid] = (dict(e, **changes), f)
    return fn


def _set_tex(tid, **changes):
    def fn(s):
        if tid in s["textures"]:
            s["textures"][tid] = dict(s["textures"][tid], **changes)
    return fn


def _add_tex(entry):
    def fn(s):
        s["textures"][entry["id"]] = copy.deepcopy(entry)
    return fn


def _insert_before(meta: dict, before: str, key: str, value) -> dict:
    out = {}
    for k, v in meta.items():
        if k == before:
            out[key] = value
        out[k] = v
    return out


def invalid_cases(suite):
    sess = _session16()
    def add(name, data, code, _description, _at, _seq):
        suite.invalid(name, data, code)

    def vec(states=None, hooks=None, session=sess):
        return assemble(records_for(states or viewport_states(), session, hooks=hooks), companions=False)[0]

    # viewport-entry
    add("viewport-entry-enum", vec(_all(_set_vp(1, update="sometimes"))), "viewport-entry",
        "viewport 1's update is \"sometimes\", not one of the five modes", 1, 1)
    # A bad id is viewport-entry's, never id-reused (a value error is reported before any id rule).
    for suffix, bad, what in (("zero", 0, "0"), ("negative", -3, "-3"), ("string", "x", '"x"')):
        add(f"viewport-entry-id-{suffix}", vec(_all(_set_vp(1, id=bad))), "viewport-entry",
            f"viewport 1's id is {what}, not an integer >= 1", 1, 1)
    add("viewport-entry-order", vec(hooks={1: {"vp": lambda lst: list(reversed(lst))}}),
        "viewport-entry", "seq 1 lists viewports 3, 2, 1 (offsets follow the listed order)", 1, 1)

    def extra_row(s):
        e, f = s["viewports"][1]
        s["viewports"][1] = (dict(e, canvases=e["canvases"] + [[9, 0, 0]]), f + IDENTITY)
    add("viewport-entry-canvas", vec(_all(extra_row)), "viewport-entry",
        "viewport 1 gains a canvases row [9, 0, 0] (with its 6 floats); no canvas 9 exists",
        1, 1)
    add("viewport-entry-parent", vec(_all(_set_vp(2, parent=7))), "viewport-entry",
        "viewport 2's parent is 7, neither null, 0 nor a viewport", 1, 1)

    vp3 = viewport_states()[0]["viewports"][3]

    def vp4(s):
        s["viewports"][4] = (dict(vp3[0], parent=0), list(vp3[1]))
    add("viewport-entry-no-texture", vec(_all(vp4)), "viewport-entry",
        "viewport 4 (viewport 3's values, parent 0) exists from seq 1 with no viewport texture",
        1, 1)
    add("viewport-entry-two-textures", vec(_all(_add_tex(dict(viewport_texture(1), id=10)))),
        "viewport-entry", "texture 10, a second ok viewport texture of viewport 1, from seq 1",
        1, 1)

    # viewport-parent-cycle
    add("viewport-parent-cycle", vec(_all(_set_vp(1, parent=2))), "viewport-parent-cycle",
        "viewport 1's parent is 2 while viewport 2's parent is 1", 1, 1)
    add("viewport-parent-self", vec(_all(_set_vp(3, parent=3))), "viewport-parent-cycle",
        "viewport 3 is its own parent (seqs 1-7)", 1, 1)

    # viewport-offset
    def wrong_f(meta, blocks):
        meta["viewports"][1]["f"] += 1
        return meta, blocks
    add("viewport-offset-wrong", vec(hooks={1: {"meta": wrong_f}}), "viewport-offset",
        "seq 1: viewport 2's f is 19, expected 18 (viewport 1 claims 18 floats)", 1, 1)
    add("viewport-offset-missing",
        vec(hooks={1: {"meta": lambda m, b: (m, [x for x in b if x[0]["name"] != "viewport_f32"])}}),
        "viewport-offset", "seq 1 lists three viewports but carries no viewport_f32 block", 1, 1)
    add("viewport-offset-stray",
        vec(hooks={5: {"meta": lambda m, b: (m, b + [_block("viewport_f32", "f32",
                                                             _f32(IDENTITY), 6)])}}),
        "viewport-offset",
        "seq 5 (no viewports key) carries a viewport_f32 block of 6 floats", 5, 5)

    # proxy-target
    add("proxy-target-proxy", vec(_all(_set_tex(5, target=6), seqs=range(1, 5))),
        "proxy-target", "seqs 1-4: ok proxy 5 targets proxy 6", 1, 1)
    add("proxy-target-null", vec(_all(_set_tex(5, target=None), seqs=range(1, 5))),
        "proxy-target", "seqs 1-4: ok proxy 5's target is null", 1, 1)
    add("proxy-target-unsupported", vec(_all(_set_tex(8, target=1))), "proxy-target",
        "unsupported proxy 8 (proxy-unresolved) has target 1", 1, 1)
    add("proxy-target-dangling", vec(_all(_set_tex(5, target=99), seqs=range(1, 5))),
        "proxy-target", "seqs 1-4: ok proxy 5 targets 99, no entry", 1, 1)

    # texture-entry
    add("proxy-unresolved-image", vec(_all(_set_tex(2, reason="proxy-unresolved"))),
        "texture-entry", "unsupported image 2's reason is proxy-unresolved", 1, 1)
    add("viewport-texture-unsupported",
        vec(_all(_add_tex(dict(viewport_texture(1, status="unsupported",
                                                reason="payload-unavailable"), id=10)))),
        "texture-entry",
        "texture 10, a viewport texture of viewport 1 with status unsupported (reason "
        "payload-unavailable), from seq 1 (texture 3 stays viewport 1's ok one)", 1, 1)

    # texture-ref
    add("viewport-texture-dangling", vec(_all(_add_tex(dict(viewport_texture(7), id=10)))),
        "texture-ref", "texture 10, an ok viewport texture of viewport 7, which does not exist",
        1, 1)
    add("viewport-diffuse-canvas",
        vec(_all(_add_tex(dict(_bare("canvas"), id=10,
                               canvas={"diffuse": 7, "filter": "default",
                                       "repeat": "default"})))),
        "texture-ref", "texture 10, a canvas texture whose diffuse is canvas texture 7", 1, 1)

    # unsupported-mismatch
    nrv = {"op": "viewport_attach_canvas", "item": None, "reason": "non-root-viewport"}

    def add_nrv(s):
        s["unsupported"] = [nrv] + s["unsupported"]
    add("viewport-non-root", vec(_all(add_nrv)), "unsupported-mismatch",
        "a session-level non-root-viewport entry from seq 1 under \"viewports\":\"on\"", 1, 1)

    def wrong_op(s):
        s["unsupported"] = [dict(u, op="viewport_set_msaa_2d") if u == VIEWPORT_3D else u
                            for u in s["unsupported"]]
    add("viewport-3d-op", vec(_all(wrong_op)), "unsupported-mismatch",
        "from seq 6 the viewport-3d entry's op is viewport_set_msaa_2d", 6, 6)

    def drop_derived(s):
        s["unsupported"] = [u for u in s["unsupported"] if u != DERIVED_4]
    add("proxy-derived-missing", vec(_all(drop_derived)), "unsupported-mismatch",
        "item 4 draws ok proxy 6 of unsupported image 2 with no derived unsupported-texture "
        "entry", 1, 1)

    # meta-schema
    add("viewport-key-off", vec(session=_session16(viewports="off")), "meta-schema",
        "viewports.rs16 with the session's viewports \"off\": seq 1's viewport table", 1, 1)

    def kind_key(s):
        s["textures"][1] = with_kind_key(s["textures"][1], "viewport", 1)
    add("viewport-kind-key", vec(_all(kind_key)), "meta-schema",
        "image texture 1 carries a \"viewport\" key", 1, 1)
    add("viewport-session-missing", vec(session=_session16(viewports=None)), "meta-schema",
        "viewports.rs16 whose session has no viewports key", 0, None)

    # patch-removed
    def removed_absent(meta, blocks):
        return _insert_before(meta, "viewports", "removed_viewports", [5]), blocks
    add("viewport-removed-absent", vec(hooks={3: {"meta": removed_absent}}), "patch-removed",
        "seq 3 lists removed_viewports [5]; seq 2's state has no viewport 5", 3, 3)

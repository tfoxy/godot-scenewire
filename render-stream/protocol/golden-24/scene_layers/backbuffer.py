"""Reference resource-scene model for backbuffer."""

from __future__ import annotations
import hashlib

from . import variants as g9

g8 = g9.g8
g6 = g9.g6
PROTOCOL = "render-stream/23"

NEW_HOOKS = ["canvas_item_set_copy_to_backbuffer", "canvas_item_set_canvas_group_mode"]
assert not set(NEW_HOOKS) & set(g6.HOOKS_PLANNED)
assert set(NEW_HOOKS) <= set(g6.FEATURE_UNOBSERVED)
g6.HOOKS_PLANNED = sorted(list(g6.HOOKS_PLANNED) + NEW_HOOKS)
g6.FEATURE_UNOBSERVED = [m for m in g6.FEATURE_UNOBSERVED if m not in NEW_HOOKS]

GROUP_MODES = ("clip_only", "clip_and_draw", "transparent")  # RS CanvasGroupMode 1, 2, 3

# --------------------------------------------------------------------------- item state


def canvas_group(mode: str, clear_margin: float = 5.0, fit_empty: bool = False,
                 fit_margin: float = 0.0, blur_mipmaps: bool = False) -> dict:
    """The setter's arguments, in its order (RenderingServer::canvas_item_set_canvas_group_mode's
    defaults are 5.0, false, 0.0, false)."""
    assert mode in GROUP_MODES
    return {"mode": mode, "clear_margin": clear_margin, "fit_empty": fit_empty,
            "fit_margin": fit_margin, "blur_mipmaps": blur_mipmaps}


def copy_to_backbuffer(rect: list[float]) -> dict:
    assert len(rect) == 4
    return {"rect": list(rect)}


def _canvas_group_json(cg: dict | None, backbuffer: list[float]) -> dict | None:
    if cg is None:
        return None
    out = {"mode": cg["mode"], "fit_empty": cg["fit_empty"], "blur_mipmaps": cg["blur_mipmaps"],
           "f": len(backbuffer)}
    backbuffer += [cg["clear_margin"], cg["fit_margin"]]
    return out


def _copy_json(copy: dict | None, backbuffer: list[float]) -> dict | None:
    if copy is None:
        return None
    out = {"f": len(backbuffer)}
    backbuffer += copy["rect"]
    return out


def _bb_pattern(value: dict | None) -> object:
    # An entry differs when any JSON value or any of its block floats differs (as float32 bits).
    if value is None:
        return None
    return {k: (g6.f32_pattern([v]) if isinstance(v, float) else
                g6.f32_pattern(v) if isinstance(v, list) else v)
            for k, v in value.items()}


g9_item_differs = g6.item_differs


def _item_differs(a: dict, b: dict) -> bool:
    return (g9_item_differs(a, b)
            or _bb_pattern(a.get("canvas_group")) != _bb_pattern(b.get("canvas_group"))
            or _bb_pattern(a.get("copy_to_backbuffer")) != _bb_pattern(b.get("copy_to_backbuffer")))


g6.item_differs = _item_differs

# A hook for invalid vectors: called with (meta, backbuffer) of every transaction before encoding,
# returns the (meta, backbuffer) to encode.
MUTATE = None

g9_transaction_bytes = g6.transaction_bytes


def _transaction_bytes(*args, **kwargs) -> bytes:
    # golden-6's transaction_bytes(seq, frame, encoding, base_seq, canvases, items, ...) builds the
    # /9 meta and the six blocks; this wraps its one encode_record() call to add the two item keys
    # (before content_version) and the seventh block.
    items = {item_id: it for item_id, it, _ in args[5]}
    encode = g6.encode_record

    def encode_v10(meta: dict, blocks: list, short_block: str | None = None) -> bytes:
        assert meta["type"] == "transaction"
        backbuffer: list[float] = []
        items_json = []
        for entry in meta["items"]:
            it = items[entry["id"]]
            out = {}
            for key, value in entry.items():
                if key == "content_version":
                    out["canvas_group"] = _canvas_group_json(it.get("canvas_group"), backbuffer)
                    out["copy_to_backbuffer"] = _copy_json(it.get("copy_to_backbuffer"), backbuffer)
                out[key] = value
            items_json.append(out)
        meta = dict(meta, items=items_json)
        if MUTATE is not None:
            meta, backbuffer = MUTATE(meta, backbuffer)
        return encode(meta, list(blocks) + [g6.f32block("backbuffer_f32", backbuffer)],
                      short_block)

    g6.encode_record = encode_v10
    try:
        return g9_transaction_bytes(*args, **kwargs)
    finally:
        g6.encode_record = encode


g6.transaction_bytes = _transaction_bytes

# --------------------------------------------------------------------------- the ten states

for _s in g9.STATES:
    for _it in _s["items"].values():
        _it.setdefault("canvas_group", None)
        _it.setdefault("copy_to_backbuffer", None)


def _bb_item(*, parent, children, x: float, draw_index: int, content_version: int,
             commands: list[dict], cg: dict | None = None, copy: dict | None = None) -> dict:
    out = g6.item(parent=parent, children=children, xform=[1.0, 0.0, 0.0, 1.0, x, 64.0],
                  draw_index=draw_index, content_version=content_version, commands=commands)
    out["canvas_group"] = cg
    out["copy_to_backbuffer"] = copy
    return out


def state9() -> dict:
    state = {k: (dict(v) if isinstance(v, dict) else v) for k, v in g9.STATES[7].items()}
    items = dict(state["items"])
    items[10] = _bb_item(
        parent=("canvas", 1), children=[11], x=0.0, draw_index=8, content_version=1,
        commands=[g6.add_rect([0.0, 0.0, 32.0, 32.0], [1.0, 0.5, 0.25, 1.0])],
        cg=canvas_group("clip_only"))
    items[11] = _bb_item(
        parent=("item", 10), children=[], x=8.0, draw_index=0, content_version=1,
        commands=[g6.add_rect([0.0, 0.0, 48.0, 16.0], [0.25, 0.5, 1.0, 1.0])],
        cg=canvas_group("clip_and_draw"))
    items[12] = _bb_item(
        parent=("canvas", 1), children=[], x=48.0, draw_index=9, content_version=1, commands=[],
        cg=canvas_group("transparent", 10.0, True, 10.0, True))
    items[13] = _bb_item(
        parent=("canvas", 1), children=[], x=96.0, draw_index=10, content_version=1, commands=[],
        copy=copy_to_backbuffer([-100.0, -100.0, 200.0, 200.0]))
    items[14] = _bb_item(
        parent=("canvas", 1), children=[], x=144.0, draw_index=11, content_version=1,
        commands=[g6.add_rect([0.0, 0.0, 16.0, 16.0], [0.5, 1.0, 0.5, 1.0])],
        copy=copy_to_backbuffer([0.0, 0.0, 0.0, 0.0]))
    state["items"] = items
    canvases = dict(state["canvases"])
    canvases[1] = g6.root_canvas([1, 2, 3, 4, 5, 8, 9, 10, 12, 13, 14])
    state["canvases"] = canvases
    return state


def state10() -> dict:
    state = state9()
    items = dict(state["items"])
    tr = dict(items[12])
    tr["canvas_group"] = canvas_group("transparent", 10.0, True, 20.0, True)
    items[12] = tr
    owner = dict(items[10])
    owner["canvas_group"] = None
    owner["children"] = []
    items[10] = owner
    rect_copy = dict(items[13])
    rect_copy["copy_to_backbuffer"] = None
    items[13] = rect_copy
    cleared = dict(items[14])
    cleared["content_version"] = 2
    cleared["commands"] = []
    items[14] = cleared
    del items[11]
    state["items"] = items
    return state


STATES = list(g9.STATES) + [state9(), state10()]

# --------------------------------------------------------------------------- decode / resolved


def decode(data: bytes) -> dict:
    out = g6.decode(data)
    out["schema"] = "render-stream-10-decoded/1"
    return out


def resolved_state(state: dict) -> dict:
    out = g9.resolved_state(state)
    items_out = []
    for entry in out["items"]:
        it = state["items"][entry["id"]]
        ordered = {}
        for key, value in entry.items():
            if key == "content_version":
                cg = it["canvas_group"]
                ordered["canvas_group"] = None if cg is None else dict(cg)
                copy = it["copy_to_backbuffer"]
                ordered["copy_to_backbuffer"] = None if copy is None else {"rect": list(copy["rect"])}
            ordered[key] = value
        items_out.append(ordered)
    out["items"] = items_out
    return out


# --------------------------------------------------------------------------- invalid vectors

MINI_SESSION = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
MINI_STREAM = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"


def mini_state() -> dict:
    owner = _bb_item(parent=("canvas", 1), children=[], x=0.0, draw_index=0, content_version=1,
                     commands=[g6.add_rect([0.0, 0.0, 8.0, 8.0], g6.WHITE)],
                     cg=canvas_group("transparent", 10.0, True, 10.0, True))
    copy = _bb_item(parent=("canvas", 1), children=[], x=16.0, draw_index=1, content_version=1,
                    commands=[], copy=copy_to_backbuffer([0.0, 0.0, 32.0, 32.0]))
    return {"items": {1: owner, 2: copy}, "canvases": {1: g6.root_canvas([1, 2])},
            "textures": {}, "meshes": {}, "shaders": {}, "materials": {}, "unsupported": [],
            "failures": [], "default_filter": "nearest", "default_repeat": "disabled"}


def mini_recording(mutate=None) -> bytes:
    global MUTATE
    session = g9.session_record(MINI_STREAM, "file", "full", MINI_SESSION,
                                delivery="out-of-band", adoption=None, decode="off")
    MUTATE = mutate
    try:
        tx = g6.full_transaction_bytes(1, 1, mini_state())
    finally:
        MUTATE = None
    records = [session, tx]
    end = g6.end_record(1, records, diff_ns_total=0, full_transactions=1, patch_transactions=0,
                        resource_records=0, resource_bytes=0)
    return g6.recording(records, end)


def _mutate_item(item_id: int, fn):
    def mutate(meta: dict, backbuffer: list[float]):
        items = []
        for entry in meta["items"]:
            entry = dict(entry)
            if entry["id"] == item_id:
                fn(entry)
            items.append(entry)
        return dict(meta, items=items), backbuffer
    return mutate


def build_invalid_vectors() -> dict[str, tuple[bytes, str, str]]:
    out: dict[str, tuple[bytes, str, str]] = {}

    def f_off_by_one(entry: dict) -> None:
        entry["copy_to_backbuffer"] = {"f": entry["copy_to_backbuffer"]["f"] + 1}

    out["backbuffer-offset"] = (
        mini_recording(_mutate_item(2, f_off_by_one)), "backbuffer-offset",
        "item 2's copy_to_backbuffer f is 3, expected 2 (item 1's canvas_group takes 2 floats)")
    out["backbuffer-offset-short"] = (
        mini_recording(lambda meta, bb: (meta, bb[:-1])), "backbuffer-offset",
        "backbuffer_f32 carries 5 floats (count 5), the items claim 6")

    def mode_disabled(entry: dict) -> None:
        entry["canvas_group"] = dict(entry["canvas_group"], mode="disabled")

    out["canvas-group-mode"] = (
        mini_recording(_mutate_item(1, mode_disabled)), "meta-schema",
        "item 1's canvas_group mode is \"disabled\" (disabled is null on the wire)")

    def group_extra_key(entry: dict) -> None:
        entry["canvas_group"] = dict(entry["canvas_group"], clear_margin=10)

    out["canvas-group-keys"] = (
        mini_recording(_mutate_item(1, group_extra_key)), "meta-schema",
        "item 1's canvas_group carries an extra key, clear_margin")

    def copy_rect_key(entry: dict) -> None:
        entry["copy_to_backbuffer"] = {"rect": [0, 0, 32, 32], "f": 2}

    out["copy-keys"] = (
        mini_recording(_mutate_item(2, copy_rect_key)), "meta-schema",
        "item 2's copy_to_backbuffer carries a rect key beside f")
    return out

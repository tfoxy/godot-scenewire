"""Reference resource-scene model for adoption."""

from __future__ import annotations
import struct
import json
import importlib.util
from pathlib import Path

# The draw fixture keeps its early scene. This instance adds the resource
# encoders used by the independent resource-heavy scene.
source = Path(__file__).resolve().parents[1] / "states_draw.py"
spec = importlib.util.spec_from_file_location("resource_draw_model", source)
g6 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(g6)
PROTOCOL = "render-stream/23"
g6.PROTOCOL = PROTOCOL

FLOAT_PIXEL_SIZES = {"RF": 4, "RGF": 8, "RGBF": 12, "RGBAF": 16, "RH": 2, "RGH": 4, "RGBH": 6,
                     "RGBAH": 8}
PERMITTED_FORMATS = sorted(list(g6.PIXEL_SIZES) + list(FLOAT_PIXEL_SIZES))

# --------------------------------------------------------------------------- new payloads

# texture 7 / 10: the RGBA8 result of a host decode (a 4x4 quadrant pattern).
PAYLOAD_DEC = g6.build_payload("RGBA8", 4, 4, False, g6.quadrant_rgba8(
    4, 4, (255, 128, 0, 255), (0, 128, 255, 255), (128, 255, 0, 255), (128, 0, 255, 255)))
HASH_DEC = g6.payload_sha256(PAYLOAD_DEC)


def _f32_texels(count: int, seed: float) -> bytes:
    return b"".join(struct.pack("<f", seed + 0.25 * i) for i in range(count))


def _f16_texels(count: int) -> bytes:
    # IEEE half values 0.0, 0.5, 1.0, 1.5, ... via struct 'e'.
    return b"".join(struct.pack("<e", 0.5 * i) for i in range(count))


# texture 8: RGBAF 2x2 (4 texels x 16 bytes).
PAYLOAD_RGBAF = g6.build_payload("RGBAF", 2, 2, False, _f32_texels(4 * 4, 0.0))
HASH_RGBAF = g6.payload_sha256(PAYLOAD_RGBAF)
# texture 9: RH 3x2 with a mip chain (3x2 + 1x1 = 7 texels x 2 bytes).
PAYLOAD_RH = g6.build_payload("RH", 3, 2, True, _f16_texels(7))
HASH_RH = g6.payload_sha256(PAYLOAD_RH)

# --------------------------------------------------------------------------- re-bound encoders


def _texture_json(texture_id: int, t: dict) -> dict:
    canvas = t["canvas"]
    return {
        "id": texture_id,
        "origin": t.get("origin", "created"),
        "adopted_content": t.get("adopted_content"),
        "kind": t["kind"],
        "status": t["status"],
        "reason": t["reason"],
        "version": t["version"],
        "hash": t["hash"],
        "format": t["format"],
        "source_format": t.get("source_format"),
        "width": t["width"],
        "height": t["height"],
        "mipmaps": t["mipmaps"],
        "payload_bytes": t["payload_bytes"],
        "canvas": None if canvas is None else {
            "diffuse": canvas["diffuse"], "filter": canvas["filter"], "repeat": canvas["repeat"],
        },
    }


def _mesh_json(mesh_id: int, m: dict, mesh_f32: list[float]) -> dict:
    out = g6_mesh_json(mesh_id, m, mesh_f32)
    ordered = {"id": out["id"], "origin": m.get("origin", "created"),
               "adopted_content": m.get("adopted_content")}
    for key in ("status", "reason", "version", "f", "surfaces"):
        ordered[key] = out[key]
    return ordered


def _shader_json(shader_id: int, s: dict) -> dict:
    out = g6_shader_json(shader_id, s)
    out["origin"] = s.get("origin", "created")
    return out


def _material_json(material_id: int, m: dict, param_f64: list[float]) -> dict:
    out = g6_material_json(material_id, m, param_f64)
    out["origin"] = m.get("origin", "created")
    return out


g6_mesh_json = g6._mesh_json
g6_shader_json = g6._shader_json
g6_material_json = g6._material_json
g6._texture_json = _texture_json
g6._mesh_json = _mesh_json
g6._shader_json = _shader_json
g6._material_json = _material_json

_TEXTURE_FIELDS = ("origin", "adopted_content", "kind", "status", "reason", "version", "hash",
                   "format", "source_format", "width", "height", "mipmaps", "payload_bytes",
                   "canvas")


def _texture_differs(a: dict, b: dict) -> bool:
    return any(a.get(key) != b.get(key) for key in _TEXTURE_FIELDS)


def _mesh_differs(a: dict, b: dict) -> bool:
    for key in ("origin", "adopted_content", "status", "reason", "version", "surfaces"):
        if a.get(key) != b.get(key):
            return True
    return g6.f32_pattern(a["custom_aabb"]) != g6.f32_pattern(b["custom_aabb"])


g6.texture_differs = _texture_differs
g6.mesh_differs = _mesh_differs

# --------------------------------------------------------------------------- session


def session_record(
    stream_id: str, transport: str, encoding: str, session_id: str, *, delivery: str,
    adoption: dict | None = {"mode": "arm", "frame": 12},
    decode: str = "engine",
    sabotage: dict | None = None,
    publication_mode: str = "every-frame",
    publication_target_fps: int | None = None,
    credit_window: int = 1,
    texture_delivery: dict | None = None,
) -> bytes:
    # texture_delivery is golden-9's hook (it appends resources.texture_delivery); /8 never sets it.
    logical_size = (640, 360)
    if delivery == "out-of-band":
        resources = {
            "hash": "sha256",
            "payloads": sorted([g6.MESH_PAYLOAD_SCHEMA, g6.SHADER_PAYLOAD_SCHEMA,
                                g6.PAYLOAD_SCHEMA]),
            "delivery": "out-of-band", "inline_max_bytes": 0, "max_payload_bytes": 16777216,
            "permitted_formats": PERMITTED_FORMATS, "fetch": "directory", "http_path": None,
            "auth": "none", "decode": decode,
        }
    else:
        assert delivery == "inline"
        resources = {
            "hash": "sha256",
            "payloads": sorted([g6.MESH_PAYLOAD_SCHEMA, g6.SHADER_PAYLOAD_SCHEMA,
                                g6.PAYLOAD_SCHEMA]),
            "delivery": "inline", "inline_max_bytes": 16777216, "max_payload_bytes": 16777216,
            "permitted_formats": PERMITTED_FORMATS, "fetch": "none", "http_path": None,
            "auth": "none", "decode": decode,
        }
    if texture_delivery is not None:
        resources["texture_delivery"] = texture_delivery
    meta = {
        "type": "session",
        "protocol": PROTOCOL,
        "session_id": session_id,
        "stream": {"stream_id": stream_id, "connection": None, "transport": transport,
                   "encoding": encoding},
        "engine": {
            "version_string": "Godot Engine v4.5.1.stable.official",
            "sha256": "54cc228405e5be61934192e3bc5461c91dcb4a3275578b29a869557a4322e79c",
            "display_server": "headless",
            "rendering_driver": "opengl3",
            "rendering_method": "gl_compatibility",
        },
        "capture": {"calibrator_version": 8, "hooks_planned": g6.HOOKS_PLANNED,
                    "hooks_omitted": []},
        "viewport": {
            "canvas_cull_mask": 4294967295,
            "root_canvas": 1,
            "logical_size": list(logical_size),
            "stretch": {"mode": "disabled", "aspect": "ignore", "scale_mode": "fractional"},
            "stretch_applied_by": "receiver",
            "root_size_policy": "observe",
            "presentation_size": list(logical_size),
            "host_size_status": "match",
            "host_window_size": list(logical_size),
            "font_oversampling": g6._RawFloat(1.0),
            "snap_2d": {"transforms": False, "vertices": False},
        },
        "resources": resources,
        "materials": {"shader_policy": "source"},
        "features": {
            "ops": g6.FEATURE_OPS,
            "item_state": g6.FEATURE_ITEM_STATE,
            "canvas_state": g6.FEATURE_CANVAS_STATE,
            "resources": g6.FEATURE_RESOURCES,
            "unsupported_resources": g6.FEATURE_UNSUPPORTED_RESOURCES,
            "observed_unsupported_ops": g6.FEATURE_OBSERVED_UNSUPPORTED_OPS,
            "unobserved": g6.FEATURE_UNOBSERVED,
            "publication": g6.PUBLICATION,
        },
        "publication": {"mode": publication_mode, "target_fps": publication_target_fps,
                        "credit_window": credit_window},
        "sabotage": sabotage,
        "adoption": adoption,
    }
    blocks = [
        g6.f32block("clear_color", [0.25, 0.25, 0.5, 1.0]),
        g6.f32block("root_canvas_xform", g6.IDENTITY),
        g6.f32block("host_visible_rect", [0.0, 0.0, 640.0, 360.0]),
        g6.f32block("host_final_xform", g6.IDENTITY),
        g6.f32block("content_scale_factor", [1.0]),
    ]
    return g6.encode_record(meta, blocks)


# --------------------------------------------------------------------------- the six states


def state4() -> dict:
    state = {k: (dict(v) if isinstance(v, dict) else v) for k, v in g6.STATES[2].items()}
    textures = state["textures"]
    textures[6] = dict(g6.texture(kind="image", version=1, hash=g6.HASH_A1, format="RGBA8",
                                  width=16, height=16, payload_bytes=len(g6.PAYLOAD_A1)),
                       origin="adopted", adopted_content="creation")
    textures[7] = dict(g6.texture(kind="image", version=1, hash=HASH_DEC, format="RGBA8",
                                  width=4, height=4, payload_bytes=len(PAYLOAD_DEC)),
                       source_format="DXT5")
    textures[8] = g6.texture(kind="image", version=1, hash=HASH_RGBAF, format="RGBAF",
                             width=2, height=2, payload_bytes=len(PAYLOAD_RGBAF))
    textures[9] = dict(g6.texture(kind="image", version=1, hash=HASH_RH, format="RH", width=3,
                                  height=2, mipmaps=True, payload_bytes=len(PAYLOAD_RH)),
                       origin="adopted", adopted_content="current")
    textures[10] = dict(g6.texture(kind="image", version=1, hash=HASH_DEC, format="RGBA8",
                                   width=4, height=4, payload_bytes=len(PAYLOAD_DEC)),
                        origin="adopted", adopted_content="creation", source_format="BPTC_RGBA")
    state["meshes"] = {
        1: dict(g6.mesh(version=1, surfaces=[
            g6.mesh_surface(g6.HASH_MESH1_A, len(g6.MESH1_SURFACE_A_PAYLOAD), "triangles",
                            g6.MESH1_SURFACE_A_FORMAT, 3, 0)]),
                origin="adopted", adopted_content="creation"),
    }
    state["shaders"] = {
        1: dict(g6.shader(version=1, hash=g6.HASH_SHADER2_V1,
                          payload_bytes=len(g6.SHADER2_TINT_PAYLOAD_V1)), origin="adopted"),
    }
    state["materials"] = {
        1: dict(g6.material(version=1, shader=1, params=[
            g6.param("tex_a", "rid", tex=6),
            g6.param("tint", "color", floats=[1.0, 0.5, 0.25, 1.0]),
        ]), origin="adopted"),
    }
    items = dict(state["items"])
    items[6] = dict(g6.item(
        parent=("canvas", 1), children=[], xform=[1.0, 0.0, 0.0, 1.0, 100.0, 0.0], draw_index=5,
        content_version=1,
        commands=[g6.add_texture_rect(6, False, False, [0.0, 0.0, 16.0, 16.0]),
                  g6.add_texture_rect(9, False, False, [16.0, 0.0, 8.0, 8.0])]),
        origin="adopted")
    items[7] = dict(g6.item(
        parent=("canvas", 2), children=[], xform=[1.0, 0.0, 0.0, 1.0, 0.0, 40.0], draw_index=0,
        content_version=1, commands=[g6.add_rect([0.0, 0.0, 24.0, 24.0], [0.5, 0.5, 1.0, 1.0])],
        material=1), origin="adopted")
    items[8] = g6.item(
        parent=("canvas", 1), children=[], xform=[1.0, 0.0, 0.0, 1.0, 130.0, 0.0], draw_index=6,
        content_version=1,
        commands=[g6.add_texture_rect(7, False, False, [0.0, 0.0, 8.0, 8.0]),
                  g6.add_texture_rect(8, False, False, [8.0, 0.0, 8.0, 8.0]),
                  g6.add_texture_rect(10, False, False, [16.0, 0.0, 8.0, 8.0]),
                  g6.add_mesh(1, g6.IDENTITY)])
    state["items"] = items
    state["canvases"] = {
        1: g6.root_canvas([1, 2, 3, 4, 5, 6, 8]),
        2: dict(g6.canvas_entry([7], layer=1, xform=[1.0, 0.0, 0.0, 1.0, 10.0, 10.0]),
                origin="adopted"),
    }
    return state


def state5() -> dict:
    state = state4()
    textures = dict(state["textures"])
    tex6 = dict(textures[6])
    tex6.update(version=2, hash=g6.HASH_A2, payload_bytes=len(g6.PAYLOAD_A2),
                adopted_content="current")
    textures[6] = tex6
    state["textures"] = textures
    meshes = dict(state["meshes"])
    mesh1 = dict(meshes[1])
    mesh1.update(version=2, adopted_content="current", surfaces=[
        g6.mesh_surface(g6.HASH_MESH1_B, len(g6.MESH1_SURFACE_B_PAYLOAD), "triangles",
                        g6.MESH1_SURFACE_B_FORMAT, 4, 6)])
    meshes[1] = mesh1
    state["meshes"] = meshes
    return state


def state6() -> dict:
    state = state5()
    items = dict(state["items"])
    del items[6]
    state["items"] = items
    state["canvases"] = dict(state["canvases"])
    state["canvases"][1] = g6.root_canvas([1, 2, 3, 4, 5, 8])
    textures = dict(state["textures"])
    freed = dict(g6.texture(kind="image", status="freed", version=2),
                 origin="adopted", adopted_content="creation")
    textures[10] = freed
    state["textures"] = textures
    return state


STATES = [g6.STATES[0], g6.STATES[1], g6.STATES[2], state4(), state5(), state6()]

# --------------------------------------------------------------------------- decode / resolved


def decode(data: bytes) -> dict:
    out = g6.decode(data)
    out["schema"] = "render-stream-8-decoded/1"
    return out


def resolved_state(state: dict) -> dict:
    out = g6.resolved_state(state)
    # g6's textures/canvases/items already carry the re-bound shapes; rebuild the three tables
    # whose resolved form hard-codes origin "created".
    meshes_out = []
    for mid in sorted(state["meshes"]):
        m = state["meshes"][mid]
        meshes_out.append({
            "id": mid, "origin": m.get("origin", "created"),
            "adopted_content": m.get("adopted_content"), "status": m["status"],
            "reason": m["reason"], "version": m["version"], "custom_aabb": m["custom_aabb"],
            "surfaces": m["surfaces"] if m["status"] == "ok" else [],
        })
    for entry, sid in zip(out["shaders"], sorted(state["shaders"])):
        entry["origin"] = state["shaders"][sid].get("origin", "created")
    for entry, mid in zip(out["materials"], sorted(state["materials"])):
        entry["origin"] = state["materials"][mid].get("origin", "created")
    out["meshes"] = meshes_out
    return out


# --------------------------------------------------------------------------- helpers


def one_tx_recording(session: bytes, state: dict, resources: list[bytes] = ()) -> bytes:
    records = [session] + list(resources) + [g6.full_transaction_bytes(1, 1, state)]
    end = g6.end_record(1, records, diff_ns_total=0, full_transactions=1, patch_transactions=0,
                        resource_records=len(resources), resource_bytes=0)
    return g6.recording(records, end)


MINI_SESSION = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
MINI_STREAM = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"


def mini_state(textures: dict) -> dict:
    item = g6.item(parent=("canvas", 1), children=[], xform=g6.IDENTITY, draw_index=0,
                   content_version=1, commands=[g6.add_rect([0.0, 0.0, 8.0, 8.0], g6.WHITE)])
    return {"items": {1: item}, "canvases": {1: g6.root_canvas([1])}, "textures": textures,
            "meshes": {}, "shaders": {}, "materials": {}, "unsupported": [], "failures": [],
            "default_filter": "nearest", "default_repeat": "disabled"}


def mini_texture(**kw) -> dict:
    extra = {k: kw.pop(k) for k in ("origin", "adopted_content", "source_format") if k in kw}
    base = dict(kind="image", version=1, hash=g6.HASH_A1, format="RGBA8", width=16, height=16,
                payload_bytes=len(g6.PAYLOAD_A1))
    base.update(kw)
    return dict(g6.texture(**base), **extra)


def mini_recording(*, adoption=None, decode="off", textures: dict | None = None,
                   mutate_tex_json=None, resources=(), session_fn=None, hand=None) -> bytes:
    session = (session_fn or session_record)(MINI_STREAM, "file", "full", MINI_SESSION,
                                             delivery="out-of-band", adoption=adoption,
                                             decode=decode)
    return one_tx_recording(session, mini_state(textures or {}), resources)


def build_invalid_vectors() -> dict[str, tuple[bytes, str, str]]:
    out: dict[str, tuple[bytes, str, str]] = {}
    arm = {"mode": "arm", "frame": 12}

    out["adoption-undeclared"] = (
        mini_recording(adoption=None, textures={1: mini_texture(
            origin="adopted", adopted_content="creation")}),
        "adoption-entry", "texture 1 has origin \"adopted\", but the session declares no adoption")
    out["adopted-content-missing"] = (
        mini_recording(adoption=arm, textures={1: mini_texture(origin="adopted")}),
        "adoption-entry", "an adopted texture entry carries adopted_content null")
    out["adopted-content-on-created"] = (
        mini_recording(adoption=arm, textures={1: mini_texture(adopted_content="current")}),
        "adoption-entry", "a created texture entry carries adopted_content \"current\"")
    out["adopted-content-value"] = (
        mini_recording(adoption=arm, textures={1: mini_texture(
            origin="adopted", adopted_content="stale")}),
        "meta-schema", "adopted_content is \"stale\", neither null, \"current\" nor \"creation\"")
    out["adoption-frame"] = (
        mini_recording(adoption={"mode": "arm", "frame": 0}),
        "adoption-entry", "adoption.frame is 0, not >= 1")
    out["adoption-mode"] = (
        mini_recording(adoption={"mode": "replay", "frame": 12}),
        "adoption-entry", "adoption.mode is \"replay\", not \"arm\"")
    out["decode-undeclared"] = (
        mini_recording(adoption=None, decode="off", textures={1: mini_texture(
            source_format="DXT1")}),
        "decode-entry", "texture 1 declares source_format DXT1, but resources.decode is \"off\"")
    out["decode-same-format"] = (
        mini_recording(decode="engine", textures={1: mini_texture(source_format="RGBA8")}),
        "decode-entry", "source_format equals the payload format RGBA8")
    out["decode-source-name"] = (
        mini_recording(decode="engine", textures={1: mini_texture(source_format="DXT9")}),
        "meta-schema", "source_format DXT9 is not an Image format name")
    out["decode-freed"] = (
        mini_recording(decode="engine", textures={1: dict(
            g6.texture(kind="image", status="freed", version=1), source_format="DXT1")}),
        "decode-entry", "a freed texture entry carries source_format DXT1")

    def bad_decode_session(*a, **k):
        data = session_record(*a, **k)
        return data.replace(b'"decode":"off"', b'"decode":"gpu"')
    # 'gpu' is 3 chars, 'off' is 3 chars, so record framing stays valid after the splice.
    out["decode-policy"] = (
        mini_recording(decode="off", session_fn=bad_decode_session),
        "meta-schema", "resources.decode is \"gpu\", neither \"off\" nor \"engine\"")

    # float-payload-size: an inline RGBAF 2x2 payload whose data is 60 bytes, not 64.
    bad_data = _f32_texels(15, 0.0)
    bad_payload = g6.build_payload("RGBAF", 2, 2, False, bad_data)
    inline_session = session_record(MINI_STREAM, "file", "full", MINI_SESSION, delivery="inline",
                                    adoption=None, decode="off")
    float_state = mini_state({1: mini_texture(hash=g6.payload_sha256(bad_payload), format="RGBAF",
                                              width=2, height=2,
                                              payload_bytes=len(bad_payload))})
    out["float-payload-size"] = (
        one_tx_recording(inline_session, float_state,
                         [g6.resource_record_bytes(g6.payload_sha256(bad_payload), bad_payload)]),
        "payload-size", "RGBAF 2x2 needs 64 data bytes, the payload carries 60")
    return out


# --------------------------------------------------------------------------- build

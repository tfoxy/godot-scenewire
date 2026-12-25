"""Write independent /24 live replay vectors, without the host encoder.

Each file starts with the recording magic for splitting into length-prefixed
WebSocket messages. The session and transactions are the live message bodies.
Replay the initial file through seq 4, the reconnect as a separate connection,
and yaw as a separate control. Red is submitted before blue where both exist.
"""
import json
import math
import struct
from pathlib import Path


def words(*values):
    return struct.pack("<" + "I" * len(values), *values)


def floats(*values):
    return struct.pack("<" + "f" * len(values), *values)


def record(meta, blocks):
    meta["blocks"] = [
        dict(name=name, type=kind, count=len(data) // width)
        for name, kind, width, data in blocks
    ]
    meta = json.dumps(meta, separators=(",", ":")).encode("ascii")
    body = words(len(meta)) + meta + words(len(blocks))
    body += b"".join(words(len(data)) + data for _, _, _, data in blocks)
    return words(len(body)) + body


IDENTITY_2D = (1, 0, 0, 1, 0, 0)
IDENTITY_3D = (1, 0, 0, 0, 1, 0, 0, 0, 1)


def session(connection):
    return record(
        dict(
            type="session", protocol="render-stream/24", session_id="1" * 32,
            stream=dict(stream_id=f"{connection:032x}", connection=connection,
                        transport="websocket", encoding="patch"),
            engine=dict(version_string="Godot Engine v4.5.1.stable.official",
                        sha256="0" * 64, display_server="headless",
                        rendering_driver="opengl3", rendering_method="gl_compatibility"),
            capture=dict(calibrator_version=8, hooks_planned=["canvas_item_add_rect"],
                         hooks_omitted=[]),
            viewport=dict(
                canvas_cull_mask=4294967295, root_canvas=1, logical_size=[640, 360],
                stretch=dict(mode="disabled", aspect="ignore", scale_mode="fractional"),
                stretch_applied_by="receiver", root_size_policy="observe",
                presentation_size=[640, 360], host_size_status="match",
                host_window_size=[640, 360], font_oversampling=1,
                snap_2d=dict(transforms=False, vertices=False),
            ),
            resources=dict(
                hash="sha256",
                payloads=["render-stream-mesh/1", "render-stream-shader/1",
                          "render-stream-texture/1"],
                delivery="inline", inline_max_bytes=16777216, max_payload_bytes=16777216,
                permitted_formats=["RGBA8"], fetch="none", http_path=None, auth="none",
                decode="off", texture_delivery=dict(mode="rgba", encoder=None),
                mesh_dynamic=dict(mode="off", frames=4, max_bytes=0),
            ),
            materials=dict(shader_policy="params"),
            features=dict(
                ops=["add_rect"], item_state=[], canvas_state=[], resources=[],
                unsupported_resources=[], observed_unsupported_ops=[], unobserved=[],
                publication="snapshot-or-patch",
            ),
            publication=dict(mode="every-frame", target_fps=None, credit_window=1),
            sabotage=None, adoption=None, viewports="off", rigid3d=1,
        ),
        [
            ("clear_color", "f32", 4, floats(0, 0, 0, 1)),
            ("root_canvas_xform", "f32", 4, floats(*IDENTITY_2D)),
            ("host_visible_rect", "f32", 4, floats(0, 0, 640, 360)),
            ("host_final_xform", "f32", 4, floats(*IDENTITY_2D)),
            ("content_scale_factor", "f32", 4, floats(1)),
        ],
    )


def quad(x, z, half_size, color):
    h = half_size
    return (
        floats(*IDENTITY_3D, x, 0, z)
        + floats(-h, h, 0, h, h, 0, h, -h, 0, -h, -h, 0)
        + bytes([0, 1, 2, 0, 2, 3, color])
    )


def world(camera_x, meshes, yaw=0):
    c, s = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
    return (
        floats(c, 0, s, 0, 1, 0, -s, 0, c, camera_x, 0, 0, 90, 0.1, 20)
        + bytes([len(meshes)])
        + b"".join(meshes)
    )


def picture(seq, frame, world_bytes, hud=None):
    full = seq == 1
    canvases = [dict(id=1, origin="root-query", role="root", attached=True,
                     layer=0, sublayer=0, items=[1])] if full else []
    items = []
    commands = b""
    if hud:
        color, version = hud
        commands = floats(308, 148, 24, 12, *color)
        items = [dict(
            id=1, origin="created", parent=dict(kind="canvas", id=1), children=[],
            visible=True, draw_index=0, z_index=0, z_relative=True, behind=False,
            clip=False, custom_rect=False, visibility_layer=4294967295,
            texture_filter="default", texture_repeat="default", material=None,
            use_parent_material=False, instance_params=[], canvas_group=None,
            copy_to_backbuffer=None, content_version=version,
            commands=[dict(op="add_rect", aa=False, f=0)],
        )]
    return record(
        dict(
            type="transaction", seq=seq, frame=frame,
            encoding="full" if full else "patch", base_seq=None if full else seq - 1,
            status="ok", failures=[], unsupported=[] if full else None,
            default_texture_filter="nearest", default_texture_repeat="disabled",
            removed_canvases=[], removed_items=[], removed_textures=[],
            removed_meshes=[], removed_shaders=[], removed_materials=[],
            canvases=canvases, items=items, textures=[], meshes=[], shaders=[], materials=[],
            predict_check="ef46db3751d8e999",  # XXH64(seed 0) of the empty predicted blocks.
        ),
        [
            ("item_f32", "f32", 4, floats(*IDENTITY_2D, *([1] * 8), 0, 0, 0, 0)
             if hud else b""),
            ("canvas_f32", "f32", 4, floats(*IDENTITY_2D, 1, 1, 1, 1) if full else b""),
            ("cmd_f32", "f32", 4, commands),
            ("cmd_i32", "i32", 4, b""),
            ("mesh_f32", "f32", 4, b""),
            ("param_f64", "f64", 8, b""),
            ("backbuffer_f32", "f32", 4, b""),
            ("mesh_u8", "u8", 1, b""),
            ("mm_f32", "f32", 4, b""),
            ("rigid3d", "u8", 1, world_bytes),
        ],
    )


def write_replay(name, connection, *pictures):
    Path(__file__).with_name(name).write_bytes(
        b"GRSO\r\n\x1a\n" + session(connection) + b"".join(pictures)
    )


if __name__ == "__main__":
    red = quad(0, -2, 0.5, 1)
    moved_red = quad(0.75, -2, 0.5, 1)
    blue = quad(0, -4, 2, 2)
    green_hud = ((0, 1, 0, 1), 1)
    yellow_hud = ((1, 1, 0, 1), 2)
    white_hud = ((1, 1, 1, 1), 3)
    write_replay(
        "replay.rs24", 1,
        picture(1, 10, world(0, [red, blue]), green_hud),
        picture(2, 20, world(0, [moved_red, blue]), yellow_hud),
        picture(3, 30, world(0.5, [moved_red, blue])),
        picture(4, 40, world(0.5, [blue]), white_hud),
    )
    write_replay("reconnect.rs24", 2, picture(1, 50, world(0.5, [blue]), white_hud))
    write_replay("yaw.rs24", 3, picture(1, 10, world(0, [red, blue], yaw=10), green_hud))

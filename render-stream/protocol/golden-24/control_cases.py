"""Hello/capability, transport control and standalone payload vectors."""

import json
import struct

from float_cases import float_vectors
from metadata_cases import REQUEST
import states_draw as draw
from wire import PROTOCOL


def hello(**changes):
    return dict(
        type="hello", protocol=PROTOCOL, receiver="golden-24", receiver_kind="native",
        credit_stage="applied", credit_window=1, inbound_buffer_bytes=16777216,
        token=None, manifest_sha256=None,
        presentation_backing_w=640, presentation_backing_h=480,
        presentation_css_w=640, presentation_css_h=480, dpr_milli=1000,
        texture_encodings="block,uastc,etc1s,decoded", gpu_formats="s3tc,bptc,rgtc,etc2,astc",
    ) | changes


def as_json(data):
    return json.dumps(data, separators=(",", ":")).encode("ascii") + b"\n"


def control_cases(suite):
    token = "a" * 64
    stream = "0123456789abcdef" * 2
    valid = {
        f"ack-{stage}": dict(type="ack", stream_id=stream, seq=1, stage=stage, t_us=when)
        for stage, when in (("received", 1000), ("applied", 2500), ("submitted", 4200))
    } | {
        "resync": dict(type="resync", stream_id=stream, seq=6, reason="unapplied-stale"),
        "error-message-too-large": dict(type="error", reason="message-too-large",
                                        detail="transaction 42 is 20000000 bytes"),
        "hello-native-all": hello(),
        "hello-native-block": hello(texture_encodings="block,decoded", gpu_formats="s3tc"),
        "hello-web-export-decoded": hello(receiver_kind="web-export", texture_encodings="decoded",
                                         gpu_formats="none"),
        "hello-gsw-uastc": hello(receiver_kind="gsw-canvas", texture_encodings="uastc,decoded",
                                gpu_formats="bptc,etc2,astc", credit_stage="submitted"),
        "hello-gsw-canvas-w1-notoken": hello(receiver_kind="gsw-canvas", credit_stage="submitted"),
        "hello-native-w1-token": hello(token=token, manifest_sha256="b" * 64),
        "hello-native-w2-token": hello(token=token, credit_window=2),
        "hello-web-export-w2-notoken": hello(receiver_kind="web-export", credit_window=2),
        "hello-live-coding": hello(live_coding="zstd-base,zstd,identity"),
        "hello-window8": hello(credit_window=8, client_tweens=True),
        "hello-item-meta": hello(item_meta=REQUEST),
        "hello-preview": hello(loading_previews=dict(page=16, region=16)),
        "hello-flipbook": hello(loading_previews=dict(page=32, region=32), client_flipbooks=True),
    }
    invalid = {
        "ack-bad-stage": valid["ack-applied"] | dict(stage="queued"),
        "ack-missing-stream-id": {k: v for k, v in valid["ack-received"].items() if k != "stream_id"},
        "resync-missing-reason": {k: v for k, v in valid["resync"].items() if k != "reason"},
        "unknown-type": dict(type="ping"),
        "hello-missing-field": {k: v for k, v in hello().items() if k != "inbound_buffer_bytes"},
        "hello-missing-encodings": {k: v for k, v in hello().items() if k != "texture_encodings"},
        "hello-missing-gpu-formats": {k: v for k, v in hello().items() if k != "gpu_formats"},
        "hello-bad-credit-stage": hello(credit_stage="eventually"),
        "hello-non-integer-buffer": hello(inbound_buffer_bytes=1.5),
        "hello-credit-window-0": hello(credit_window=0),
        "hello-credit-window-9": hello(credit_window=9),
        "hello-token-not-hex": hello(token="g" * 64),
        "hello-manifest-not-hex": hello(manifest_sha256="g" * 64),
        "hello-unknown-key": hello(unexpected=True),
        "hello-duplicate-key": as_json(hello()).removesuffix(b"}\n") + b',"receiver":"duplicate"}\n',
        "hello-encodings-empty": hello(texture_encodings=""),
        "hello-encodings-not-string": hello(texture_encodings=["block"]),
        "hello-encodings-uppercase": hello(texture_encodings="BLOCK"),
        "hello-gpu-formats-double-comma": hello(gpu_formats="s3tc,,bptc"),
        "hello-gpu-formats-too-long": hello(gpu_formats="a" * 97),
        "hello-gpu-formats-trailing-comma": hello(gpu_formats="s3tc,"),
        "hello-live-coding-grammar": hello(live_coding="zstd-base,,zstd"),
        "hello-preview-order": hello(loading_previews=dict(region=16, page=16)),
        "hello-flipbook-false": hello(client_flipbooks=False),
        "hello-item-meta-order": hello(item_meta=REQUEST | {"fields": ["path", "class"]}),
    }
    suite.index["control"] = {}
    for group, entries in (("valid", valid), ("invalid", invalid)):
        suite.index["control"][group] = [
            suite.output(f"control/{group}/{name}.json", data if isinstance(data, bytes) else as_json(data))
            | dict(parser="hello" if name.startswith("hello-") else "control", accepted=group == "valid")
            for name, data in entries.items()
        ]
    suite.index["quantization"] = suite.output("float-quantize.json", as_json(float_vectors()))


def payload_cases(suite):
    for suffix, data, shape in (
        ("grt", draw.PAYLOAD_A1, "size"),
        ("grm", draw.MESH1_SURFACE_A_PAYLOAD, "size"),
        ("grp", draw.SHADER2_TINT_PAYLOAD_V1, "utf8"),
    ):
        size, = struct.unpack_from("<I", data, 8)
        meta = json.loads(data[12:12 + size])
        meta_key = {"grt": "width", "grm": "vertex_count", "grp": "mode"}[suffix]
        if shape == "utf8":
            malformed_shape = data[:12 + size] + b"\xff" + data[13 + size:]
        else:
            new_meta = as_json(meta | {meta_key: meta[meta_key] + 1}).rstrip(b"\n")
            malformed_shape = data[:8] + struct.pack("<I", len(new_meta)) + new_meta + data[12 + size:]
        for name, bad in (
            ("magic", b"?" + data[1:]), ("meta", data[:12] + b"?" + data[13:]),
            ("length", data[:8] + struct.pack("<I", len(data)) + data[12:]),
            (shape, malformed_shape),
        ):
            suite.index["payload_invalid"].append(
                suite.output(f"payload-invalid/{suffix}-{name}.{suffix}", bad)
                | dict(parser=suffix, error=f"payload-{name}")
            )

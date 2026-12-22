"""Reference resource-scene model for variants."""

from __future__ import annotations
import hashlib
import struct
from pathlib import Path

from . import adoption as g8

g6 = g8.g6
PROTOCOL = "render-stream/23"
HERE = Path(__file__).resolve().parents[1]

KTX2_16 = (HERE / "inputs" / "ktx2-16x16-mips.ktx2").read_bytes()
KTX2_4 = (HERE / "inputs" / "ktx2-4x4.ktx2").read_bytes()
HASH_KTX2_16 = hashlib.sha256(KTX2_16).hexdigest()
HASH_KTX2_4 = hashlib.sha256(KTX2_4).hexdigest()

# texture 11's decoded payload: RGBA8 16x16 with a full mip chain.
PAYLOAD_MIP16 = g6.build_payload("RGBA8", 16, 16, True, g6.mip_pattern_rgba8(16, 16, True))
HASH_MIP16 = g6.payload_sha256(PAYLOAD_MIP16)


def _block_bytes(count: int, seed: int) -> bytes:
    # Deterministic stand-in block data (the validators check sizes, never block contents).
    return bytes((seed + i * 37 + (i >> 3) * 11) & 0xFF for i in range(count))


# DXT5: 16 bytes per 4x4 block. 4x4 = 1 block; 16x16 with mips = 16 + 4 + 1 + 1 + 1 = 23 blocks.
PAYLOAD_DXT5_4 = g6.build_payload("DXT5", 4, 4, False, _block_bytes(16, 3))
PAYLOAD_DXT5_16M = g6.build_payload("DXT5", 16, 16, True, _block_bytes(23 * 16, 5))
HASH_DXT5_4 = g6.payload_sha256(PAYLOAD_DXT5_4)
HASH_DXT5_16M = g6.payload_sha256(PAYLOAD_DXT5_16M)

ENCODER = "basisu-1.60"
PARAMS_UASTC = "basisu-1.60/uastc-l1/zstd6/linear"

# --------------------------------------------------------------------------- re-bound encoders

g8_texture_json = g6._texture_json


def _texture_json(texture_id: int, t: dict) -> dict:
    out = g8_texture_json(texture_id, t)
    ordered = {}
    for key, value in out.items():
        ordered[key] = value
        if key == "payload_bytes":
            ordered["variants"] = [
                {"encoding": v["encoding"], "hash": v["hash"], "payload_bytes": v["payload_bytes"],
                 "format": v["format"], "params": v["params"]}
                for v in t.get("variants", [])
            ]
    return ordered


g6._texture_json = _texture_json
g8_texture_differs = g6.texture_differs


def _texture_differs(a: dict, b: dict) -> bool:
    return g8_texture_differs(a, b) or a.get("variants", []) != b.get("variants", []) or a.get("pending") != b.get("pending")


g6.texture_differs = _texture_differs


def variant(encoding: str, hash_hex: str, payload_bytes: int, *, format: str | None = None,
            params: str | None = None) -> dict:
    return {"encoding": encoding, "hash": hash_hex, "payload_bytes": payload_bytes,
            "format": format, "params": params}


def block_variant(hash_hex: str, payload: bytes, fmt: str) -> dict:
    return variant("block", hash_hex, len(payload), format=fmt)


def uastc_variant(payload: bytes) -> dict:
    return variant("uastc", hashlib.sha256(payload).hexdigest(), len(payload), params=PARAMS_UASTC)


# --------------------------------------------------------------------------- session


def session_record(
    stream_id: str, transport: str, encoding: str, session_id: str, *, delivery: str,
    adoption: dict | None = {"mode": "arm", "frame": 12}, decode: str = "engine",
    sabotage: dict | None = None, mode: str = "basis-uastc", encoder: str | None = ENCODER,
    publication_mode: str = "every-frame", publication_target_fps: int | None = None,
    credit_window: int = 1,
) -> bytes:
    return g8.session_record(
        stream_id, transport, encoding, session_id, delivery=delivery, adoption=adoption,
        decode=decode, sabotage=sabotage, publication_mode=publication_mode,
        publication_target_fps=publication_target_fps, credit_window=credit_window,
        texture_delivery={"mode": mode, "encoder": encoder})


# --------------------------------------------------------------------------- the eight states


def state7() -> dict:
    state = {k: (dict(v) if isinstance(v, dict) else v) for k, v in g8.STATES[5].items()}
    textures = dict(state["textures"])
    tex7 = dict(textures[7])
    tex7["variants"] = [block_variant(HASH_DXT5_4, PAYLOAD_DXT5_4, "DXT5")]
    textures[7] = tex7
    textures[11] = dict(
        g6.texture(kind="image", version=1, hash=HASH_MIP16, format="RGBA8", width=16, height=16,
                   mipmaps=True, payload_bytes=len(PAYLOAD_MIP16)),
        variants=[block_variant(HASH_DXT5_16M, PAYLOAD_DXT5_16M, "DXT5")])
    state["textures"] = textures
    items = dict(state["items"])
    items[9] = g6.item(
        parent=("canvas", 1), children=[], xform=[1.0, 0.0, 0.0, 1.0, 160.0, 0.0], draw_index=7,
        content_version=1, commands=[g6.add_texture_rect(11, False, False, [0.0, 0.0, 16.0, 16.0])])
    state["items"] = items
    canvases = dict(state["canvases"])
    canvases[1] = g6.root_canvas([1, 2, 3, 4, 5, 8, 9])
    state["canvases"] = canvases
    return state


def state8() -> dict:
    state = state7()
    textures = dict(state["textures"])
    tex7 = dict(textures[7])
    tex7["variants"] = [block_variant(HASH_DXT5_4, PAYLOAD_DXT5_4, "DXT5"), uastc_variant(KTX2_4)]
    textures[7] = tex7
    tex11 = dict(textures[11])
    tex11["variants"] = [block_variant(HASH_DXT5_16M, PAYLOAD_DXT5_16M, "DXT5"),
                         uastc_variant(KTX2_16)]
    textures[11] = tex11
    tex6 = dict(textures[6])
    tex6.update(version=3, hash=g6.HASH_A1, payload_bytes=len(g6.PAYLOAD_A1), variants=[])
    textures[6] = tex6
    textures[12] = g6.texture(kind="image", status="unsupported", reason="delivery-pending",
                              version=1, width=4, height=4)
    state["textures"] = textures
    return state


STATES = list(g8.STATES) + [state7(), state8()]
for _s in STATES:
    for _t in _s["textures"].values():
        _t.setdefault("variants", [])

# --------------------------------------------------------------------------- decode / resolved


def decode(data: bytes) -> dict:
    out = g6.decode(data)
    out["schema"] = "render-stream-9-decoded/1"
    return out


def resolved_state(state: dict) -> dict:
    return g8.resolved_state(state)


# --------------------------------------------------------------------------- invalid vectors

MINI_SESSION = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
MINI_STREAM = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"


def mini_texture(**kw) -> dict:
    variants = kw.pop("variants", [])
    base = dict(kind="image", version=1, hash=g6.HASH_A1, format="RGBA8", width=16, height=16,
                payload_bytes=len(g6.PAYLOAD_A1))
    base.update(kw)
    return dict(g6.texture(**base), variants=variants)


def mini_recording(*, textures: dict, mode: str = "basis-uastc", encoder: str | None = ENCODER,
                   delivery: str = "out-of-band", resources=(), extra_state=None,
                   second_textures: dict | None = None) -> bytes:
    session = session_record(MINI_STREAM, "file", "full", MINI_SESSION, delivery=delivery,
                             adoption=None, decode="off", mode=mode, encoder=encoder)
    records = [session] + list(resources)
    states = [g8.mini_state(textures)]
    if second_textures is not None:
        states.append(g8.mini_state(second_textures))
    for i, state in enumerate(states):
        records.append(g6.full_transaction_bytes(i + 1, i + 1, state))
    end = g6.end_record(len(states), records, diff_ns_total=0, full_transactions=len(states),
                        patch_transactions=0, resource_records=len(list(resources)),
                        resource_bytes=0)
    return g6.recording(records, end)


def corrupt(data: bytes, offset: int, value: bytes) -> bytes:
    return data[:offset] + value + data[offset + len(value):]


def mip16_texture(variants: list[dict]) -> dict:
    return mini_texture(hash=HASH_MIP16, width=16, height=16, mipmaps=True,
                        payload_bytes=len(PAYLOAD_MIP16), variants=variants)


def ktx2_recording(ktx2: bytes, tex: dict | None = None, mode: str = "basis-uastc") -> bytes:
    h = hashlib.sha256(ktx2).hexdigest()
    texture = tex if tex is not None else mip16_texture([variant(
        "uastc", h, len(ktx2), params=PARAMS_UASTC)])
    base_hash, base_payload = ((g6.HASH_A1, g6.PAYLOAD_A1) if texture["hash"] == g6.HASH_A1
                               else (HASH_MIP16, PAYLOAD_MIP16))
    return mini_recording(
        textures={1: texture}, mode=mode, delivery="inline",
        resources=[g6.resource_record_bytes(base_hash, base_payload),
                   g6.resource_record_bytes(h, ktx2)])


def build_invalid_vectors() -> dict[str, tuple[bytes, str, str]]:
    out: dict[str, tuple[bytes, str, str]] = {}
    blk = block_variant(g6.HASH_A2, PAYLOAD_DXT5_4, "DXT5")
    uas = variant("uastc", g6.HASH_F, 300, params=PARAMS_UASTC)

    out["delivery-mode"] = (
        mini_recording(textures={1: mini_texture()}, mode="gzip"),
        "meta-schema", "resources.texture_delivery.mode is \"gzip\", not an offering mode")
    out["delivery-entry-mode"] = (
        mini_recording(textures={1: mini_texture(variants=[blk])}, mode="rgba", encoder=None),
        "delivery-entry", "a block variant in a session whose mode \"rgba\" offers none")
    out["delivery-entry-mode-uastc"] = (
        mini_recording(textures={1: mini_texture(variants=[uas])}, mode="passthrough"),
        "delivery-entry", "a uastc variant in a session whose mode \"passthrough\" does not offer it")
    out["delivery-entry-order"] = (
        mini_recording(textures={1: mini_texture(variants=[uas, blk])}),
        "delivery-entry", "variants are not sorted by encoding (uastc before block)")
    out["delivery-entry-duplicate"] = (
        mini_recording(textures={1: mini_texture(variants=[
            blk, block_variant(g6.HASH_P, PAYLOAD_DXT5_4, "DXT1")])}),
        "delivery-entry", "two block variants in one entry")
    out["delivery-entry-not-ok"] = (
        mini_recording(textures={1: dict(g6.texture(
            kind="image", status="unsupported", reason="unsupported-format", version=1,
            format="RGBAF", width=4, height=4), variants=[blk])}),
        "delivery-entry", "an unsupported entry carries a variant")
    out["delivery-entry-block-params"] = (
        mini_recording(textures={1: mini_texture(variants=[
            variant("block", g6.HASH_A2, 100, format="DXT5", params="x")])}),
        "delivery-entry", "a block variant with params non-null")
    out["delivery-entry-block-format"] = (
        mini_recording(textures={1: mini_texture(variants=[
            variant("block", g6.HASH_A2, 100, format="RGBA8")])}),
        "delivery-entry", "a block variant whose format RGBA8 is not a block format")
    out["delivery-entry-basis-format"] = (
        mini_recording(textures={1: mini_texture(variants=[
            variant("uastc", g6.HASH_F, 300, format="RGBA8", params=PARAMS_UASTC)])}),
        "delivery-entry", "a uastc variant with format non-null")
    out["delivery-entry-basis-params"] = (
        mini_recording(textures={1: mini_texture(variants=[
            variant("uastc", g6.HASH_F, 300, params="other-encoder/uastc")])}),
        "delivery-entry", "a uastc variant whose params do not start with the declared encoder")
    out["delivery-entry-no-encoder"] = (
        mini_recording(textures={1: mini_texture(variants=[uas])}, encoder=None),
        "delivery-entry", "a uastc variant in a session that declares no encoder")
    out["delivery-entry-block-base"] = (
        mini_recording(textures={1: mini_texture(
            hash=HASH_DXT5_4, format="DXT5", width=4, height=4,
            payload_bytes=len(PAYLOAD_DXT5_4))}),
        "delivery-entry", "an ok entry whose base payload is a block format (legal only as a variant)")
    out["delivery-entry-hash"] = (
        mini_recording(textures={1: mini_texture(variants=[block_variant(
            g6.HASH_A1, PAYLOAD_DXT5_4, "DXT5")])}),
        "delivery-entry", "a variant whose hash equals the base entry's hash")
    out["delivery-entry-bytes"] = (
        mini_recording(textures={1: mini_texture(variants=[
            variant("block", g6.HASH_A2, 0, format="DXT5")])}),
        "delivery-entry", "a variant with payload_bytes 0")
    out["variants-shrink"] = (
        mini_recording(textures={1: mini_texture(variants=[blk])},
                       second_textures={1: mini_texture(variants=[])}),
        "texture-version", "variants disappear at an equal version")
    out["variants-change"] = (
        mini_recording(textures={1: mini_texture(variants=[blk])},
                       second_textures={1: mini_texture(variants=[block_variant(
                           g6.HASH_P, PAYLOAD_DXT5_4, "DXT5")])}),
        "texture-version", "a variant's hash changes at an equal version")
    out["block-payload-size"] = (
        _block_payload_size_vector(),
        "payload-size", "a DXT5 4x4 block variant payload carries 32 data bytes, not 16")
    out["block-payload-shape"] = (
        _block_payload_shape_vector(),
        "resource-payload", "a block variant payload decodes as DXT5 8x8, the entry is 16x16")

    good = KTX2_16
    out["ktx2-header-vkformat"] = (
        ktx2_recording(corrupt(good, 12, struct.pack("<I", 37))), "ktx2-header",
        "vkFormat is 37, not 0 (UNDEFINED)")
    srgb = bytearray(good)
    dfd_offset = struct.unpack_from("<I", good, 48)[0]
    srgb[dfd_offset + 4 + 8 + 2] = 2  # transfer function byte: 2 = sRGB
    out["ktx2-header-transfer"] = (
        ktx2_recording(bytes(srgb)), "ktx2-header", "the DFD transfer function is sRGB, not linear")
    out["ktx2-header-truncated"] = (
        ktx2_recording(good[:60]), "ktx2-header", "the file ends inside the header")
    out["ktx2-header-level-range"] = (
        ktx2_recording(corrupt(good, 80, struct.pack("<Q", len(good) + 1000))), "ktx2-header",
        "level 0's byteOffset runs past the end of the file")
    out["ktx2-shape-size"] = (
        ktx2_recording(KTX2_4, mip16_texture([variant(
            "uastc", HASH_KTX2_4, len(KTX2_4), params=PARAMS_UASTC)])), "ktx2-shape",
        "a 4x4 KTX2 for a 16x16 entry")
    out["ktx2-shape-levels"] = (
        ktx2_recording(KTX2_16, mini_texture(variants=[variant(
            "uastc", HASH_KTX2_16, len(KTX2_16), params=PARAMS_UASTC)])), "ktx2-shape",
        "a 5-level KTX2 for an entry with mipmaps false")
    out["ktx2-shape-codec"] = (
        ktx2_recording(KTX2_16, mip16_texture([variant(
            "etc1s", HASH_KTX2_16, len(KTX2_16), params=ENCODER + "/etc1s")]),
            mode="basis-etc1s"), "ktx2-shape",
        "a UASTC + Zstandard file named as the etc1s variant")
    return out


def _block_payload_size_vector() -> bytes:
    bad = g6.build_payload("DXT5", 4, 4, False, _block_bytes(32, 3))
    h = g6.payload_sha256(bad)
    tex = mini_texture(variants=[block_variant(h, bad, "DXT5")])
    return mini_recording(textures={1: tex}, delivery="inline", resources=[
        g6.resource_record_bytes(g6.HASH_A1, g6.PAYLOAD_A1), g6.resource_record_bytes(h, bad)])


def _block_payload_shape_vector() -> bytes:
    wrong = g6.build_payload("DXT5", 8, 8, False, _block_bytes(64, 3))
    h = g6.payload_sha256(wrong)
    tex = mini_texture(variants=[block_variant(h, wrong, "DXT5")])
    return mini_recording(textures={1: tex}, delivery="inline", resources=[
        g6.resource_record_bytes(g6.HASH_A1, g6.PAYLOAD_A1), g6.resource_record_bytes(h, wrong)])

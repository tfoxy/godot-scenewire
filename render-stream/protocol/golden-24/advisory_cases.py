"""Small scenes for preview, hint and opacity association rules."""

from copy import deepcopy
import struct

import states_draw as draw
from case_builders import draw_oracle, draw_records
from errors import rewrite
from wire import assemble, before, resource, sha256


def hint_for(tex, *, cause="warm", path=None, priority=0):
    return dict(type="resource_hint", hash=tex["hash"], kind="texture",
                format=tex["format"], source_format=tex["source_format"],
                width=tex["width"], height=tex["height"], mipmaps=tex["mipmaps"],
                payload_bytes=tex["payload_bytes"], variants=deepcopy(tex["variants"]),
                path=path, cause=cause, priority=priority, blocks=[]), []


def unhint(digest):
    return dict(type="resource_unhint", hash=digest, blocks=[]), []


def small_image_state():
    state = draw.mini_state()
    state["textures"][1] = draw.texture(
        kind="image", version=1, hash=draw.HASH_A1, format="RGBA8",
        width=16, height=16, payload_bytes=len(draw.PAYLOAD_A1),
    )
    state["items"][1]["commands"] = [
        draw.add_texture_rect(1, False, False, [0.0, 0.0, 16.0, 16.0])
    ]
    return state


def preview(digest, size=(1, 1), region=None, color=(1, 2, 3, 4)):
    width, height = size
    body = bytes(color) * (width * height)
    return dict(type="loading_preview", hash=digest, region=region, width=width,
                height=height, blocks=[dict(name="rgba8", type="u8", count=len(body))]), [body]


def preview_records(state, page, region, *, grant=True, inline=None):
    records = draw_records([state], "a" * 32, "b" * 32, live=False)
    meta, blocks = records[0]
    meta["stream"].update(encoding="patch", transport="websocket", connection=1)
    meta["resources"].update(fetch="http", http_path="/resources/sha256/")
    if grant:
        meta = before(meta, "blocks", {"loading_previews": dict(page=page, region=region)})
    if inline is not None:
        resources = meta["resources"]
        resources.update(delivery="inline" if inline == "delivery" else "mixed",
                         inline_max_bytes=(resources["max_payload_bytes"] if inline == "delivery"
                                           else len(draw.PAYLOAD_A1)))
        if inline == "delivery":
            resources.update(fetch="none", http_path=None)
        records.insert(1, resource(draw.PAYLOAD_A1))
    records[0] = (meta, blocks)
    return records


def preview_cases(suite):
    state = small_image_state()
    empty = draw.mini_state()
    empty["items"][1]["content_version"] = 2
    digest = draw.HASH_A1
    for page in (16, 32, 64):
        for region in (0, 16, 32):
            name = f"preview-p{page}-r{region}"
            rows = preview_records(state, page, region)
            if (page, region) == (16, 16):
                rows[1:1] = [hint_for(rows[-1][0]["textures"][0]), preview(digest)]
            rows.extend([preview(digest), preview(digest, (page, page)), preview(digest, (3, 2))])
            if region:
                rows.extend([
                    preview(digest, (1, 1), [0, 0, 1, 1]),
                    preview(digest, (region, region), [0, 0, 1, 1]),
                    preview(digest, (3, 2), [0, 0, 1, 1]),
                    preview(digest, (1, 1), [15, 15, 1, 1]),
                ])
            if (page, region) == (16, 0):
                rows.append(preview(digest, (3, 2), color=(9, 8, 7, 6)))
            states = [state]
            if (page, region) == (16, 16):
                rows.append(unhint(digest))
                rows.append(draw_records([state, empty], "a" * 32, "b" * 32, fulls={1})[-1])
                states.append(empty)
            data, decoded = assemble(rows)
            suite.valid(name, data, decoded, (name, draw_oracle(states)))

    def invalid(name, code, *, size=(1, 1), region=None, page=64, limit=32,
                grant=True, inline=None, mutate=None):
        rows = preview_records(state, page, limit, grant=grant, inline=inline)
        rows.append(preview(digest, size, region))
        if mutate:
            mutate(rows)
        suite.invalid(f"preview-{name}", assemble(rows, companions=False)[0], code)

    invalid("page-size", "preview-size", size=(17, 1), page=16)
    invalid("region-size", "preview-size", size=(17, 1), region=[0, 0, 1, 1], limit=16)
    invalid("region-disabled", "preview-size", region=[0, 0, 1, 1], limit=0)
    invalid("region-huge", "preview-region", region=[9007199254740991, 0, 1, 1])
    invalid("region-outside", "preview-region", region=[16, 0, 1, 1])
    invalid("unknown", "preview-unknown", mutate=lambda rows: rows[-1][0].update(hash="aa" * 32))
    def short_preview(rows):
        rows[-1][0]["blocks"][0]["count"] = 3
        rows[-1][1][0] = b"abc"

    invalid("length", "preview-length", mutate=short_preview)
    invalid("inline-threshold", "preview-inline", inline="threshold")
    invalid("inline-delivery", "preview-inline", inline="delivery")
    invalid("ungranted", "meta-schema", grant=False)

    def logical_bounds(rows):
        meta = rows[1][0]
        meta["textures"][0] = before(meta["textures"][0], "canvas", {"size_override": [1, 1]})
        rows[-1][0]["region"] = [1, 0, 1, 1]

    invalid("region-override", "preview-region", mutate=logical_bounds)
    for name, value in {
        "true": True, "order": dict(region=32, page=64), "extra": dict(page=64, region=32, extra=1),
        "page": dict(page=8, region=32), "region": dict(page=64, region=64),
        "false": False, "null": None,
    }.items():
        invalid(f"grant-{name}", "meta-schema",
                mutate=lambda rows: rows[0][0].update(loading_previews=value))
    for name, fields in {
        "region-fraction": dict(region=[0, 0, 1.5, 1]),
        "region-negative": dict(region=[-1, 0, 1, 1]),
        "region-empty": dict(region=[0, 0, 0, 1]),
        "hash": dict(hash="A" * 64), "width-zero": dict(width=0),
        "height-large": dict(height=65), "fraction": dict(width=1.5), "extra": dict(extra=1),
    }.items():
        invalid(name, "meta-schema", mutate=lambda rows: rows[-1][0].update(fields))
    invalid("order", "meta-schema",
            mutate=lambda rows: rows[-1][0].update(hash=rows[-1][0].pop("hash")))
    for key, invalid_value in (("name", "payload"), ("type", "f32")):
        def malformed_block(rows):
            rows[-1][0]["blocks"][0][key] = invalid_value
            if key == "type":
                rows[-1][1][0] *= 4
        invalid(f"block-{key}", "meta-schema", mutate=malformed_block)


def opacity_header(w=16, h=16, cell=2, flags=0):
    return b"GOM1\r\n\x1a\n" + struct.pack("<IIBB", w, h, cell, flags)


def opacity_payloads(suite):
    good = opacity_header(flags=1)
    mixed = opacity_header() + b"\x03\x01" + bytes(7)
    bodies = dict(opaque=good, zero=opacity_header(flags=2), mixed=mixed,
                  classes=opacity_header(97, 1) + b"\xc9\x01" + bytes(7))
    for cell in range(4):
        bodies[f"cell{cell}"] = (
            opacity_header(3, 5, cell) + b"\x03\x01" + bytes(((32 >> cell) ** 2) // 8 - 1)
        )
    for name, data in bodies.items():
        suite.payload(f"{name}.gom1", data)
    malformed = [
        ("magic", b"BADMAGIC" + good[8:], "opacity-magic"),
        ("short-magic", good[:6] + b"\0", "opacity-magic"),
        ("header", good[:17], "opacity-length"),
        ("width", opacity_header(w=0), "opacity-dimensions"),
        ("height", opacity_header(h=0), "opacity-dimensions"),
        ("cell", opacity_header(cell=4), "opacity-cell"),
        ("flags-both", opacity_header(flags=3), "opacity-flags"),
        ("flags-unknown", opacity_header(flags=4), "opacity-flags"),
        ("whole-tail", good + b"\0", "opacity-length"),
        ("table", opacity_header(), "opacity-length"),
        ("mask-short", mixed[:-1], "opacity-length"),
        ("mask-tail", mixed + b"\0", "opacity-length"),
        ("class-padding", opacity_header() + b"\x04", "opacity-padding"),
        ("cell-padding", opacity_header(1, 1) + b"\x03\x02" + bytes(7), "opacity-padding"),
        ("huge-table", opacity_header(0xffffffff, 0xffffffff), "opacity-length"),
    ]
    for name, data, code in malformed:
        suite.index.setdefault("payload_invalid", []).append(
            suite.output(f"payload-invalid/gom1-{name}.gom1", data) | dict(parser="gom1", error=code)
        )
    return good


def opacity_cases(suite, block_variant, block_payload):
    body = opacity_payloads(suite)
    image = small_image_state()
    textured = deepcopy(image)
    textured["textures"][1]["variants"] = [block_variant | {
        "opacity": dict(hash=sha256(body), payload_bytes=len(body))
    }]
    textured["textures"][1]["version"] += 1
    release = deepcopy(image)
    release["textures"][1]["version"] = 3
    states = [image, textured, textured, release]
    rows = draw_records(states, "c" * 32, "d" * 32, fulls={1})
    rows[0][0]["resources"]["texture_delivery"] = dict(mode="basis-uastc", encoder="basisu-1.60")
    rows[2:2] = [resource(block_payload), resource(body)]
    data, decoded = assemble(rows)
    suite.valid("block-opacity", data, decoded, ("block-opacity", draw_oracle(states)))

    base = draw_records([textured], "c" * 32, "e" * 32)
    base[0][0]["resources"]["texture_delivery"] = dict(mode="basis-uastc", encoder="basisu-1.60")
    base[1:1] = [resource(body)]

    def variant(meta):
        return meta["textures"][0]["variants"][0]

    for name, mutate, error in (
        ("non-block", lambda m: variant(m).update(encoding="etc1s"), "meta-schema"),
        ("null", lambda m: variant(m).update(opacity=None), "meta-schema"),
        ("bad-hash", lambda m: variant(m)["opacity"].update(hash="A" * 64), "meta-schema"),
        ("zero-bytes", lambda m: variant(m)["opacity"].update(payload_bytes=0), "meta-schema"),
        ("wrong-order", lambda m: variant(m).update(
            opacity=dict(payload_bytes=18, hash=sha256(body))), "meta-schema"),
        ("outer-order", lambda m: variant(m).update(params=variant(m).pop("params")),
         "meta-schema"),
        ("wrong-shape", lambda m: m["textures"][0].update(width=15), "resource-payload"),
        ("wrong-length", lambda m: variant(m)["opacity"].update(payload_bytes=19),
         "resource-payload"),
    ):
        entries = deepcopy(base)
        mutate(entries[-1][0])
        suite.invalid(f"opacity-{name}", assemble(entries, companions=False)[0], error)
    raw, _ = assemble(base)
    suite.invalid("opacity-wrong-digest", rewrite(
        raw, 1, lambda _m, blocks: blocks.__setitem__(0, opacity_header(flags=2))
    ), "resource-hash")
    entries = deepcopy(base)
    hint = hint_for(entries[-1][0]["textures"][0])
    hint[0]["variants"][0]["opacity"]["hash"] = "33" * 32
    entries.insert(1, hint)
    suite.invalid("opacity-hint-mismatch", assemble(entries, companions=False)[0], "hint-meta")

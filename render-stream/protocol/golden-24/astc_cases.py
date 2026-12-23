"""Direct ASTC delivery and same-version pending transitions."""

from copy import deepcopy
import hashlib

from advisory_cases import hint_for, opacity_header, small_image_state
from case_builders import draw_oracle, draw_records
from scene_cases import variants
import states_draw as draw
from wire import assemble, before, resource

ENCODER = "astcenc-5.3.0"
PARAMS = ENCODER + "/4x4/ldr-linear/fastest"
LIMIT = 4096
PARAMS_LIMIT = PARAMS + "/max4096"


def limited_size(w, h):
    """The size of an `astc4096` body for a w x h entry with a side over 4096."""
    longest = max(w, h)
    assert longest > LIMIT
    return tuple(max(1, (2 * side * LIMIT + longest) // (2 * longest)) for side in (w, h))


# One table for every implementation: entry size, then `astc4096` body size.
SIZE_TABLE_INPUTS = (
    (4097, 1), (1, 4097), (4097, 4097), (4097, 4096), (4098, 2049), (5000, 3), (5380, 1320),
    (1320, 5380), (5380, 5380), (6000, 4097), (8191, 1), (8192, 1), (8192, 3), (8192, 5),
    (8192, 4097), (8193, 1), (9000, 9000), (9000, 4500), (12288, 1), (12288, 4), (16383, 2),
    (16384, 1), (16384, 2), (16384, 6), (16384, 9001), (16384, 16384), (3, 16384),
)


def size_table():
    rows = ["# entry width, entry height, astc4096 width, astc4096 height"]
    for w, h in SIZE_TABLE_INPUTS:
        rows.append(" ".join(map(str, (w, h, *limited_size(w, h)))))
    return "\n".join(rows) + "\n"


def astc_cases(suite):
    suite.output("astc4096-sizes.txt", size_table().encode())

    def image(w, h, mipmaps):
        state = small_image_state()
        sizes = []
        x, y = w, h
        while True:
            sizes.append((x, y))
            if not mipmaps or (x, y) == (1, 1):
                break
            x, y = max(1, x // 2), max(1, y // 2)
        decoded = draw.build_payload("RGBA8", w, h, mipmaps,
                                     b"\xff" * sum(x * y * 4 for x, y in sizes))
        # LDR void-extent block, constant white.
        block = bytes.fromhex("fcfdffffffffffffffffffffffffffff")
        astc = draw.build_payload("ASTC_4x4", w, h, mipmaps,
                                  block * sum(((x + 3) // 4) * ((y + 3) // 4)
                                              for x, y in sizes))
        t = state["textures"][1]
        t.update(hash=suite.payload(f"astc-{w}x{h}-decoded.grt", decoded),
                 width=w, height=h, mipmaps=mipmaps, payload_bytes=len(decoded))
        variant = variants.variant("astc", suite.payload(f"astc-{w}x{h}.grt", astc),
                                   len(astc), format="ASTC_4x4", params=PARAMS)
        return state, variant, decoded, astc

    plain, astc, decoded, body = image(16, 16, False)
    ready = deepcopy(plain)
    ready["textures"][1]["variants"] = [astc]
    bc = variants.block_variant(variants.HASH_DXT5_16M, variants.PAYLOAD_DXT5_16M, "DXT5")
    # Use matching shape and mip count for the original block payload.
    mixed_mip, astc_mip, decoded_mip, body_mip = image(16, 16, True)
    mixed_mip["textures"][1]["variants"] = [bc, astc_mip]
    odd, astc_odd, decoded_odd, body_odd = image(5, 7, True)
    odd["textures"][1]["variants"] = [astc_odd]
    proved = deepcopy(ready)
    proof = opacity_header(flags=1)
    proved["textures"][1]["variants"][0]["opacity"] = dict(
        hash=suite.payload("astc-16x16.gom1", proof), payload_bytes=len(proof))

    def rows(states, *, live=False, payloads=None, fulls=None):
        result = draw_records(states, "a" * 32, "b" * 32, live=live,
                              payloads=payloads, fulls=fulls)
        result[0][0]["resources"]["texture_delivery"] = dict(mode="astc", encoder=ENCODER)
        return result

    def valid(name, states, *, live=False, bodies=(), fulls=None):
        payloads = {state["textures"][1]["hash"]: bodies[0] for state in states} if bodies else None
        records = rows(states, live=live, payloads=payloads, fulls=fulls)
        if bodies:
            records[2:2] = [resource(body) for body in bodies[1:]]
        data, decoded_rows = assemble(records)
        suite.valid(name, data, decoded_rows, (name, draw_oracle(states)))

    valid("astc-only", [ready], bodies=(decoded, body))
    valid("astc-block", [mixed_mip], bodies=(decoded_mip, variants.PAYLOAD_DXT5_16M, body_mip))
    valid("astc-opacity", [proved], bodies=(decoded, body, proof))
    valid("astc-odd-mips", [odd], bodies=(decoded_odd, body_odd))
    pending = deepcopy(plain)
    pending["textures"][1]["pending"] = "astc"
    valid("astc-pending-ready", [pending, ready], live=True, fulls={1})
    valid("astc-pending-dropped", [pending, plain], live=True, fulls={1})
    pending_block = deepcopy(mixed_mip)
    pending_block["textures"][1].update(variants=[bc], pending="astc", size_override=[8, 8])
    ready_block = deepcopy(mixed_mip)
    ready_block["textures"][1]["size_override"] = [8, 8]
    valid("astc-pending-block", [pending_block, ready_block], live=True, fulls={1})

    hinted = rows([proved], live=True)
    hinted.insert(1, hint_for(hinted[-1][0]["textures"][0]))
    data, decoded_rows = assemble(hinted)
    suite.valid("astc-hinted", data, decoded_rows, ("astc-hinted", draw_oracle([proved])))

    # ASTC's carried payload must match the entry even if the decoded body is out of band.
    carried = rows([ready], live=True)
    carried.insert(1, resource(body))
    data, decoded_rows = assemble(carried)
    suite.valid("astc-carried", data, decoded_rows, ("astc-carried", draw_oracle([ready])))
    wrong_shape = deepcopy(carried)
    wrong_shape[-1][0]["textures"][0]["width"] = 15
    suite.invalid("astc-carried-shape", assemble(wrong_shape, companions=False)[0], "resource-payload")

    def valid_records(name, records, states):
        data, decoded_rows = assemble(records)
        suite.valid(name, data, decoded_rows, (name, draw_oracle(states)))

    # Optional resources may arrive after the full transaction that names them.
    # The next patch retains the texture without carrying an entry of its own.
    delayed = rows([proved, proved], live=True, fulls={1})
    assert not delayed[-1][0]["textures"]
    delayed[2:2] = [resource(body), resource(proof)]
    valid_records("astc-delayed-carried", delayed, [proved, proved])
    for field in ("payload_bytes", "width"):
        wrong = rows([ready, ready], live=True, fulls={1})
        wrong.insert(2, resource(body))
        entry = wrong[1][0]["textures"][0]
        if field == "payload_bytes":
            entry["variants"][0][field] += 1
        else:
            entry[field] -= 1
        suite.invalid("astc-delayed-" + field, assemble(wrong, companions=False)[0],
                      "resource-payload")
    for field in ("payload_bytes", "width"):
        wrong = rows([proved, proved], live=True, fulls={1})
        wrong.insert(2, resource(proof))
        entry = wrong[1][0]["textures"][0]
        if field == "payload_bytes":
            entry["variants"][0]["opacity"][field] += 1
        else:
            entry[field] -= 1
        suite.invalid("astc-delayed-opacity-" + field, assemble(wrong, companions=False)[0],
                      "resource-payload")

    # An out-of-band session can still carry bodies, which must match their references.
    optional_blocks = rows([mixed_mip], live=True)
    optional_blocks[1:1] = [resource(variants.PAYLOAD_DXT5_16M), resource(body_mip)]
    valid_records("astc-optional-blocks", optional_blocks, [mixed_mip])
    wrong = deepcopy(optional_blocks)
    wrong[-1][0]["textures"][0]["variants"][0]["format"] = "DXT3"
    suite.invalid("astc-optional-block-format", assemble(wrong, companions=False)[0],
                  "resource-payload")
    optional_decoded = rows([pending], live=True)
    optional_decoded.insert(1, resource(decoded))
    valid_records("astc-optional-decoded", optional_decoded, [pending])
    wrong = deepcopy(optional_decoded)
    wrong[-1][0]["textures"][0]["payload_bytes"] += 1
    suite.invalid("astc-optional-decoded-length", assemble(wrong, companions=False)[0],
                  "resource-payload")

    # Hints and later entries must agree on all fields of overlapping encodings.
    mixed_hint = rows([mixed_mip], live=True)
    mixed_hint.insert(1, hint_for(mixed_hint[-1][0]["textures"][0]))
    valid_records("astc-hinted-block", mixed_hint, [mixed_mip])
    wrong = deepcopy(mixed_hint)
    wrong[1][0]["variants"][0]["format"] = "DXT3"
    suite.invalid("astc-hint-conflicting-block-format", assemble(wrong, companions=False)[0],
                  "hint-meta")
    wrong = deepcopy(hinted)
    wrong[1][0]["variants"][0]["params"] = ENCODER + "/4x4/ldr-linear/thorough"
    suite.invalid("astc-hint-conflicting-params", assemble(wrong, companions=False)[0],
                  "hint-meta")

    def invalid(name, state, mutate=None, *, live=True, code="delivery-entry"):
        records = rows([state], live=live)
        if mutate:
            mutate(records)
        suite.invalid("astc-" + name, assemble(records, companions=False)[0], code)

    def tex(records):
        return records[-1][0]["textures"][0]

    def variant(records):
        return tex(records)["variants"][0]

    def legacy(records):
        records[0][0]["resources"]["texture_delivery"] = dict(mode="passthrough", encoder=None)

    invalid("outside-mode", ready, legacy)
    invalid("pending-outside-mode", pending, legacy)
    invalid("pending-file", pending, live=False)
    invalid("pending-with-variant", ready,
            lambda rows: rows[-1][0]["textures"].__setitem__(
                0, before(tex(rows), "canvas", {"pending": "astc"})))
    invalid("pending-non-image", pending, lambda rows: tex(rows).update(
        kind="placeholder", hash=None, format=None, width=0, height=0, payload_bytes=0))
    unsupported = deepcopy(pending)
    unsupported["items"][1]["commands"] = []
    invalid("pending-unsupported", unsupported, lambda rows: tex(rows).update(
        status="unsupported", hash=None, payload_bytes=0, reason="unsupported-format"))
    invalid("format", ready, lambda rows: variant(rows).update(format="ASTC_8x8"))
    invalid("params-null", ready, lambda rows: variant(rows).update(params=None))
    invalid("params-prefix", ready, lambda rows: variant(rows).update(params="other/4x4"))
    invalid("order", mixed_mip, lambda rows: tex(rows)["variants"].reverse())
    invalid("duplicate", ready, lambda rows: tex(rows)["variants"].append(astc))
    invalid("decoded-hash", ready, lambda rows: variant(rows).update(hash=tex(rows)["hash"]))
    invalid("block-hash", mixed_mip, lambda rows: tex(rows)["variants"][1].update(
        hash=tex(rows)["variants"][0]["hash"]))
    for encoding in ("uastc", "etc1s"):
        invalid(encoding + "-in-mode", ready, lambda rows: variant(rows).update(
            encoding=encoding, format=None))
    invalid("encoder", ready, lambda rows: rows[0][0]["resources"]["texture_delivery"].update(
        encoder="astcenc-5.2.0"), code="meta-schema")
    invalid("pending-order", pending, lambda rows: tex(rows).update(pending=tex(rows).pop("pending")),
            code="meta-schema")
    changed = deepcopy(ready)
    changed["textures"][1]["variants"][0]["hash"] = "cc" * 32
    suite.invalid("astc-equal-version-change",
                  assemble(rows([ready, changed]), companions=False)[0], "texture-version")
    records = rows([ready], live=True)
    hint = hint_for(tex(records))
    hint[0]["pending"] = "astc"
    records.insert(1, hint)
    suite.invalid("astc-pending-hint", assemble(records, companions=False)[0], "meta-schema")

    def invalid_hint(name, state, mutate):
        records = rows([state], live=True)
        hint = hint_for(tex(records))
        mutate(records, hint[0])
        records.insert(1, hint)
        suite.invalid("astc-hint-" + name, assemble(records, companions=False)[0], "delivery-entry")

    invalid_hint("outside-mode", ready, lambda rows, hint: legacy(rows))
    invalid_hint("params", ready, lambda rows, hint: hint["variants"][0].update(params=None))
    invalid_hint("duplicate-hash", mixed_mip, lambda rows, hint: hint["variants"][1].update(
        hash=hint["variants"][0]["hash"]))
    for encoding in ("uastc", "etc1s"):
        invalid_hint(encoding + "-in-mode", ready, lambda rows, hint: hint["variants"][0].update(
            encoding=encoding, format=None))

    limited_cases(suite, rows, valid_records)


def limited_cases(suite, rows, valid_records):
    """`astc4096`: the reduced variant of an entry with a side over 4096."""
    block = bytes.fromhex("fcfdffffffffffffffffffffffffffff")

    def chain(w, h, mipmaps):
        sizes = [(w, h)]
        while mipmaps and sizes[-1] != (1, 1):
            x, y = sizes[-1]
            sizes.append((max(1, x // 2), max(1, y // 2)))
        return sizes

    def astc_body(w, h, mipmaps):
        return draw.build_payload("ASTC_4x4", w, h, mipmaps, block * sum(
            ((x + 3) // 4) * ((y + 3) // 4) for x, y in chain(w, h, mipmaps)))

    def image(w, h, mipmaps=False):
        state = small_image_state()
        decoded = draw.build_payload("RGBA8", w, h, mipmaps, b"\xff" * sum(
            x * y * 4 for x, y in chain(w, h, mipmaps)))
        state["textures"][1].update(
            hash=suite.payload(f"astc-{w}x{h}-decoded.grt", decoded),
            width=w, height=h, mipmaps=mipmaps, payload_bytes=len(decoded))
        full = astc_body(w, h, mipmaps)
        lw, lh = limited_size(w, h) if max(w, h) > LIMIT else (w, h)
        small = astc_body(lw, lh, mipmaps)
        if (lw, lh) == (w, h):  # an illegal variant still needs a hash of its own
            small = small[:-2] + b"\0\0"
        return (state,
                variants.variant("astc", suite.payload(f"astc-{w}x{h}.grt", full),
                                 len(full), format="ASTC_4x4", params=PARAMS),
                variants.variant("astc4096", suite.payload(f"astc4096-{w}x{h}.grt", small),
                                 len(small), format="ASTC_4x4", params=PARAMS_LIMIT),
                small)

    def with_(state, *listed, pending=None):
        state = deepcopy(state)
        t = state["textures"][1]
        t["variants"] = [deepcopy(v) for v in listed]
        if pending:
            t["pending"] = pending
        return state

    plain, astc, small, body = image(5000, 3)
    both = with_(plain, astc, small)
    only = with_(plain, small)
    mip_plain, mip_astc, mip_small, mip_body = image(4101, 5, True)
    pending_both = with_(plain, pending="astc,astc4096")

    def tex(records):
        return records[-1][0]["textures"][0]

    def live(name, *states):
        valid_records(name, rows(list(states), live=True, fulls={1}), list(states))

    live("astc4096-only", only)
    live("astc4096-both", both)
    live("astc4096-pending", with_(plain, pending="astc4096"), only)
    live("astc4096-pending-both", pending_both, with_(plain, small, pending="astc"), both)
    live("astc4096-pending-dropped", pending_both, with_(plain, astc, pending="astc4096"),
         with_(plain, astc))

    carried = rows([with_(mip_plain, mip_astc, mip_small)], live=True)
    carried.insert(1, resource(mip_body))
    valid_records("astc4096-carried-mips", carried, [with_(mip_plain, mip_astc, mip_small)])

    # The opacity proof is measured on the entry's grid, not on the reduced body's.
    proof = opacity_header(5000, 3, flags=1)
    proved = with_(plain, small)
    proved["textures"][1]["variants"][0]["opacity"] = dict(
        hash=suite.payload("astc4096-5000x3.gom1", proof), payload_bytes=len(proof))
    records = rows([proved], live=True)
    records[1:1] = [resource(body), resource(proof)]
    valid_records("astc4096-opacity", records, [proved])
    lw, lh = limited_size(5000, 3)
    wrong_proof = opacity_header(lw, lh, flags=1)
    wrong = with_(plain, small)
    wrong["textures"][1]["variants"][0]["opacity"] = dict(
        hash=hashlib.sha256(wrong_proof).hexdigest(), payload_bytes=len(wrong_proof))
    records = rows([wrong], live=True)
    records.insert(1, resource(wrong_proof))
    suite.invalid("astc4096-opacity-size", assemble(records, companions=False)[0],
                  "resource-payload")

    records = rows([both], live=True)
    records.insert(1, hint_for(tex(records)))
    valid_records("astc4096-hinted", records, [both])

    # A carried body of any other size is refused, the entry's own size included.
    for name, size in (("entry-size", (5000, 3)), ("truncated-side", (4096, 3)),
                       ("short-side", (4095, 2))):
        other = astc_body(*size, False)
        state = with_(plain, dict(small, hash=hashlib.sha256(other).hexdigest(),
                                  payload_bytes=len(other)))
        records = rows([state], live=True)
        records.insert(1, resource(other))
        suite.invalid("astc4096-" + name, assemble(records, companions=False)[0],
                      "resource-payload")

    def invalid(name, state, mutate=None, *, live=True, code="delivery-entry"):
        records = rows([state], live=live)
        if mutate:
            mutate(records)
        suite.invalid("astc4096-" + name, assemble(records, companions=False)[0], code)

    fits, fits_astc, fits_small, _ = image(4096, 4)
    invalid("within-limit", with_(fits, fits_small))
    invalid("pending-within-limit", with_(fits, pending="astc4096"))
    invalid("pending-both-within-limit", with_(fits, pending="astc,astc4096"))
    invalid("order", both, lambda r: tex(r)["variants"].reverse())
    invalid("duplicate", only, lambda r: tex(r)["variants"].append(small))
    invalid("same-hash", both, lambda r: tex(r)["variants"][1].update(hash=astc["hash"]))
    invalid("format", only, lambda r: tex(r)["variants"][0].update(format="ASTC_8x8"))
    invalid("params", only, lambda r: tex(r)["variants"][0].update(params=PARAMS))
    invalid("params-prefix", only, lambda r: tex(r)["variants"][0].update(params="other/max4096"))
    invalid("full-params", with_(plain, dict(astc, params=PARAMS_LIMIT)))
    invalid("outside-mode", only, lambda r: r[0][0]["resources"].update(
        texture_delivery=dict(mode="passthrough", encoder=None)))
    invalid("pending-with-variant", with_(plain, small, pending="astc4096"))
    invalid("pending-both-with-variant", with_(plain, astc, pending="astc,astc4096"))
    for name, text in (("order", "astc4096,astc"), ("repeat", "astc4096,astc4096"),
                       ("empty", ""), ("unknown", "astc,uastc"), ("trailing", "astc,")):
        invalid("pending-list-" + name, with_(plain, pending="astc"),
                lambda r, text=text: tex(r).update(pending=text), code="meta-schema")

    def invalid_hint(name, state, mutate, code="delivery-entry"):
        records = rows([state], live=True)
        hint = hint_for(tex(records))
        mutate(hint[0])
        records.insert(1, hint)
        suite.invalid("astc4096-hint-" + name, assemble(records, companions=False)[0], code)

    invalid_hint("within-limit", with_(fits, fits_astc),
                 lambda hint: hint["variants"].append(fits_small))
    invalid_hint("params", only, lambda hint: hint["variants"][0].update(params=PARAMS))
    invalid_hint("order", both, lambda hint: hint["variants"].reverse(), "meta-schema")

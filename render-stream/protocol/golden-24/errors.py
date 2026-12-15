"""Small, single-fault cases for the current recording validator."""

import struct

from predictor import make_record, parse_record, split_records
from states_draw import canonical_json
from wire import MAGIC, assemble, unpack_record


def rewrite(data, index, change, *, end=True):
    rows = split_records(data, MAGIC)
    meta, blocks = unpack_record(rows[index])
    change(meta, blocks)
    rows[index] = make_record(canonical_json(meta), blocks)
    if end and index not in (-1, len(rows) - 1):
        meta, blocks = unpack_record(rows[-1])
        meta["stats"].update(bytes_total=8 + sum(map(len, rows[:-1])),
                             max_record_bytes=max(map(len, rows[:-1])))
        rows[-1] = make_record(canonical_json(meta), blocks)
    return MAGIC + b"".join(rows)


def early_errors(suite, draw_patch, rate, mini, snap, material, view_tie, insertion, reappearance):
    def add(name, code, base, index, mutate):
        suite.invalid(name, rewrite(base, index, mutate), code)

    draw_data, _ = assemble(draw_patch)
    draw_rows = split_records(draw_data, MAGIC)
    meta, blocks = parse_record(draw_rows[3])
    draw_rows[3] = make_record(b"\0" + meta[1:], blocks)
    suite.invalid("corrupt-meta", MAGIC + b"".join(draw_rows), "meta-json")

    suite.invalid("unknown-magic", b"GRSZ\r\n\x1a\n\0", "bad-magic")
    suite.invalid("short-header", MAGIC[:4], "bad-magic")
    suite.invalid("truncated", MAGIC + b"\x01\x00", "truncated")
    rows = split_records(mini, MAGIC)
    suite.invalid("no-end", MAGIC + b"".join(rows[:-1]), "recording-incomplete")
    short = bytearray(rows[1])
    meta_len, = struct.unpack_from("<I", short, 4)
    struct.pack_into("<I", short, 12 + meta_len, len(short) + 1)
    suite.invalid("short-block", MAGIC + rows[0] + short, "block-length")

    add("end-count", "end-count-mismatch", mini, -1, lambda m, _: m.update(transactions=2))
    add("meta-schema", "meta-schema", mini, 1, lambda m, _: m.pop("status"))
    add("seq-gap", "seq-gap", rate, 2, lambda m, _: m.update(seq=3))
    add("dangling-parent", "dangling-parent", mini, 1,
        lambda m, _: m["items"][0].update(parent={"kind": "item", "id": 99}))
    add("patch-first", "patch-base", rate, 1, lambda m, _: m.update(encoding="patch", base_seq=1))
    add("patch-base-gap", "patch-base", rate, 3, lambda m, _: m.update(base_seq=1))
    add("full-with-base", "patch-encoding", mini, 1, lambda m, _: m.update(base_seq=1))
    add("removed-unknown", "patch-removed", rate, 2, lambda m, _: m.update(removed_items=[99]))
    add("removed-and-present", "patch-removed", draw_data, 2,
        lambda m, _: m.update(removed_items=[m["items"][0]["id"]]))
    def clear_commands(meta, blocks):
        meta["items"][0]["commands"] = None
        meta["blocks"][2]["count"] = 0
        blocks[2] = b""

    add("null-commands-new-item", "patch-commands", insertion, 2, clear_commands)

    def change_content_version(meta, blocks):
        clear_commands(meta, blocks)
        meta["items"][0]["content_version"] += 1

    add("null-commands-changed-version", "patch-commands", reappearance, 2, change_content_version)

    def invalid_window(n):
        return lambda m, _: m["publication"].update(credit_window=n)

    add("publication-window0", "publication-entry", rate, 0, invalid_window(0))
    add("publication-window9", "publication-entry", rate, 0, invalid_window(9))
    add("publication-file-window", "publication-entry", mini, 0, invalid_window(2))
    add("publication-rate-null", "publication-entry", rate, 0,
        lambda m, _: m["publication"].update(target_fps=None))
    add("publication-rate-range", "publication-entry", rate, 0,
        lambda m, _: m["publication"].update(target_fps=241))
    add("publication-file-rate", "publication-entry", mini, 0,
        lambda m, _: m["publication"].update(mode="rate", target_fps=30))

    add("viewport-presentation", "viewport-entry", mini, 0,
        lambda m, _: m["viewport"].update(presentation_size=[999, 999]))
    add("viewport-oversampling", "viewport-entry", mini, 0,
        lambda m, _: m["viewport"].update(font_oversampling=0))
    add("viewport-size-status", "viewport-entry", mini, 0,
        lambda m, _: m["viewport"].update(host_window_size=[999, 999]))
    add("canvas-entry", "canvas-entry", mini, 1, lambda m, _: m["canvases"][0].update(layer=None))
    add("canvas-stacking-tie-miss", "unsupported-mismatch", view_tie, 1,
        lambda m, _: m["unsupported"].remove(next(
            entry for entry in m["unsupported"] if entry["reason"] == "canvas-stacking-tie"
        )))
    add("canvas-stacking-tie-false", "unsupported-mismatch", mini, 1,
        lambda m, _: m["unsupported"].append(
            dict(op="viewport_set_canvas_stacking", item=None, reason="canvas-stacking-tie")))
    add("snap-miss", "unsupported-mismatch", snap, 1, lambda m, _: m["unsupported"].clear())
    add("snap-false", "unsupported-mismatch", snap, 0,
        lambda m, _: m["viewport"].update(snap_2d={"transforms": False, "vertices": False}))
    add("extra-canvas-on-root", "unsupported-mismatch", mini, 1,
        lambda m, _: m["unsupported"].append(dict(op="viewport_attach_canvas", item=None,
                                                  reason="extra-canvas")))

    add("shader-entry", "shader-entry", material, 1,
        lambda m, _: m["shaders"][0].update(reason="param-type"))
    add("material-entry", "material-entry", material, 1,
        lambda m, _: m["materials"][0].update(reason="param-type"))
    add("material-ref", "material-ref", material, 1,
        lambda m, _: m["items"][0].update(material=99))
    add("shader-ref", "shader-ref", material, 1,
        lambda m, _: m["materials"][0].update(shader=99))
    add("param-entry", "param-entry", material, 1,
        lambda m, _: m["materials"][0]["params"][0].update(type="rid"))
    add("param-offset", "param-offset", material, 1,
        lambda m, _: m["materials"][0]["params"][1].update(f=0))

    def short_canvas(meta, blocks):
        meta["blocks"][1]["count"] = 6
        blocks[1] = blocks[1][:24]

    add("canvas-offset", "canvas-offset", mini, 1, short_canvas)

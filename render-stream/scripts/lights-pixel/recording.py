"""Select the first transaction of each fixture step. Keep the captured patch stream intact."""
import json
from pathlib import Path
import re
import shutil
import struct
import sys


def records(data):
    offset = 8
    while offset < len(data):
        length, size = struct.unpack_from("<II", data, offset)
        start = offset + 8
        yield start, size, json.loads(data[start:start + size])
        offset += 4 + length
    assert offset == len(data)


def prepare(out, recording):
    frames = {}
    controls = []
    data = bytearray((recording / "full.rs24").read_bytes())
    # The fixture marks each step with an item's z. For the negative control,
    # zero the one-digit masks in metadata only. Binary blocks, prediction
    # checks, framing and resource hashes stay unchanged.
    for start, size, meta in records(data):
        if meta["type"] != "transaction":
            continue
        marker = next((i for i in meta["items"] if i["draw_index"] == 100), None)
        if not marker:
            continue
        step = marker["z_index"] - 100
        seq = meta["seq"]
        first = frames.setdefault(step, seq)
        keep = set()
        # Two more frames of step 10 give independent references for 12 and
        # 13. Exclude the directional light (2), then the unavailable map (5).
        if step == 10 and seq in (first + 1, first + 2):
            controls.append(seq)
            keep = {1, 6, 5} if seq == first + 1 else {1, 6}
        raw = data[start:start + size]
        masks = list(re.finditer(rb'"item_mask":([12])\b', raw))
        assert len(masks) == len(meta["lights"])
        for match, light in zip(masks, meta["lights"]):
            if light["id"] not in keep:
                data[start + match.start(1)] = ord("0")
    assert list(frames) == list(range(14)) and len(controls) == 2
    (out / "controls.rs24").write_bytes(data)
    shutil.copyfile(recording / "patch.rs24", out / "patch.rs24")
    (out / "steps.json").write_text(json.dumps(dict(frames=list(frames.values()), controls=controls)))


if __name__ == "__main__":
    prepare(Path(sys.argv[1]), Path(sys.argv[2]))

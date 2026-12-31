#!/usr/bin/env python3
"""Compare the two browser viewers' pictures with the host's, then check the recordings."""

import json
import struct
import subprocess
import sys
from collections import Counter
from pathlib import Path

from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib/pixel-replay"))
from compare import compare  # noqa: E402

VIEWERS = ("early", "late")
STEPS = (1, 2)
# 4 by 4 copies under the Parallax2D (repeat_times 3, both axes), 2 under the mirrored layer.
COPIES = 16
MIRRORED = 2


def transactions(path):
    data = path.read_bytes()
    offset = 8
    while offset < len(data):
        size, meta_size = struct.unpack_from("<II", data, offset)
        meta = json.loads(data[offset + 8 : offset + 8 + meta_size])
        if meta["type"] == "transaction":
            yield meta
        offset += size + 4
    assert offset == len(data), f"{path}: incomplete record"


def pictures(directory):
    results = {}
    for step in STEPS:
        name = f"step-{step:02}.png"
        reference = Image.open(directory / "pictures" / name)
        for viewer in VIEWERS:
            actual = Image.open(directory / f"browser-{viewer}" / name)
            row = compare(reference, actual, size=(640, 360), tolerance=1, lights=True)
            results[f"{viewer} step {step}"] = row
            print(f"{viewer} step {step}: {row}")
    (directory / "pictures.json").write_text(json.dumps(results, indent=2))
    failed = [name for name, row in results.items() if not row["passed"]]
    if failed:
        raise SystemExit(f"picture comparison failed: {', '.join(failed)}")
    first, second = (Image.open(directory / "pictures" / f"step-{step:02}.png") for step in STEPS)
    assert first.tobytes() != second.tobytes(), "the scroll did not change the host's picture"


def recordings(checker, directory):
    inputs = directory / "inputs.json"
    inputs.write_text(json.dumps({
        "schema": "render-stream-gate7-bench-inputs/1",
        "inputs": [{"name": name, "recording": f"{name}/recording.rs24"} for name in VIEWERS],
    }))
    subprocess.run(
        [checker, "diff", "--inputs", str(inputs), "--out", str(directory / "validated")],
        check=True,
    )

    def state(viewer, seq):
        raw = subprocess.check_output(
            [checker, "diff", "--inputs", str(inputs), "--dump", f"{viewer}:{seq}"], text=True
        )
        return json.loads(raw)["state"]

    log = (directory / "stdout.log").read_text()
    scroll = int(log.split("repeated-layers scroll frame=")[1].split()[0]) - 15
    states = {}
    for viewer in VIEWERS:
        rows = list(transactions(directory / viewer / "recording.rs24"))
        before = [row for row in rows if row["frame"] < scroll]
        assert before and rows[-1]["frame"] >= scroll, f"{viewer}: a scroll position is missing"
        states[viewer] = (state(viewer, before[-1]["seq"]), state(viewer, rows[-1]["seq"]))
    first_late = next(transactions(directory / "late" / "recording.rs24"))
    assert first_late["encoding"] == "full" and first_late["frame"] < scroll, "late joined too late"
    for index, step in enumerate(STEPS):
        early, late = (states[viewer][index] for viewer in VIEWERS)
        assert early["items"] == late["items"], f"step {step}: patched and full items differ"
        for viewer in VIEWERS:
            assert not states[viewer][index].get("unsupported"), (
                f"{viewer} step {step}: {states[viewer][index]['unsupported']}"
            )

    lists = [Counter(command["op"] for command in item["commands"]) for item in states["late"][0]["items"]]
    particles = [ops for ops in lists if ops["add_particles"]]
    assert [ops["add_particles"] for ops in particles] == [COPIES], f"emitter copies: {particles}"
    # One lead transform a copy; the clip_ignore call is kept in the first copy only.
    clip = [ops for ops in lists if ops["add_clip_ignore"]]
    assert len(clip) == 1 and clip[0] == Counter(add_set_transform=MIRRORED, add_clip_ignore=1, add_rect=2 * MIRRORED), (
        f"clip_ignore item: {clip}"
    )
    assert any(ops["add_set_transform"] == 2 * COPIES for ops in lists), "no own draw transform was widened"
    print(f"recordings: {len(lists)} items, patched and full equal, no unsupported entry")


if __name__ == "__main__":
    checker_path, leg = sys.argv[1], Path(sys.argv[2]).resolve()
    pictures(leg)
    recordings(checker_path, leg)

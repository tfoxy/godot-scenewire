#!/usr/bin/env python3
"""Validate both viewer recordings and compare the resolved one-shot pictures."""

import hashlib
import json
import struct
import subprocess
import sys
from pathlib import Path


def records(path):
    data = path.read_bytes()
    offset = 8
    while offset < len(data):
        size, meta_size = struct.unpack_from("<II", data, offset)
        meta = json.loads(data[offset + 8 : offset + 8 + meta_size])
        yield meta
        offset += size + 4
    assert offset == len(data), f"{path}: incomplete record"


def transactions(path):
    return (meta for meta in records(path) if meta["type"] == "transaction")


def resolved(checker, inputs, name, seq):
    raw = subprocess.check_output(
        [checker, "diff", "--inputs", str(inputs), "--dump", f"{name}:{seq}"],
        text=True,
    )
    return json.loads(raw)


def picture(state):
    tables = {
        table: {entry["id"]: entry for entry in state.get(table, [])}
        for table in ("canvases", "items", "textures", "viewports", "materials", "shaders")
    }

    def drawing(canvas, mask):
        def visit(item_id):
            item = tables["items"][item_id]
            if not item["visible"] or not item["visibility_layer"] & mask:
                return
            if item["commands"]:
                yield item
            for child in item["children"]:
                yield from visit(child)

        for item_id in tables["canvases"][canvas]["items"]:
            yield from visit(item_id)

    def texture(tex_id):
        result = tables["textures"][tex_id]
        visited = {tex_id}
        while result["kind"] == "proxy":
            target = result["target"]
            assert target not in visited, "viewport proxy cycle"
            visited.add(target)
            result = tables["textures"][target]
        assert result["status"] == "ok", f"texture {result['id']} is {result['status']}"
        return result

    def sampled(items):
        items = list(items)
        refs = [cmd["tex"] for item in items for cmd in item["commands"] if cmd.get("tex")]
        assert len(refs) == 1, f"one texture draw expected, found {len(refs)}"
        return texture(refs[0]), items

    mask = state.get("root_view", {}).get("canvas_cull_mask", 1)
    sample, _ = sampled(drawing(1, mask))
    assert sample["kind"] == "viewport", "main canvas does not sample the holder"
    step = tables["viewports"][sample["viewport"]]["once_seq"]
    shaders = []
    shared_root = False
    for index in range(4):
        assert sample["kind"] == "viewport", f"viewport chain ends early at {index}"
        viewport = tables["viewports"][sample["viewport"]]
        assert viewport["once_seq"] >= 1 and viewport["size"] == [64, 64]
        shared_root = shared_root or any(row[0] == 1 for row in viewport["canvases"])
        sample, items = sampled(
            item
            for row in viewport["canvases"]
            for item in drawing(row[0], viewport["canvas_cull_mask"])
        )
        for item in items:
            if item["material"] is None:
                continue
            material = tables["materials"][item["material"]]
            shader = tables["shaders"][material["shader"]]
            assert material["status"] == shader["status"] == "ok"
            shaders.append(shader["hash"])

    assert sample["kind"] == "image" and (sample["width"], sample["height"]) == (64, 64)
    assert len(shaders) == 2 and len(set(shaders)) == 2
    return step, shared_root, (sample["hash"], *shaders)


def verify_bodies(directory, step, hashes):
    bodies = []
    for hash_value in hashes:
        body = (directory / hash_value).read_bytes()
        assert hashlib.sha256(body).hexdigest() == hash_value
        meta_size = struct.unpack_from("<I", body, 8)[0]
        bodies.append((body[:8], json.loads(body[12:12 + meta_size]), body[12 + meta_size:]))

    magic, meta, data = bodies[0]
    assert magic == b"GRT1\r\n\x1a\n" and meta["format"] == "RGBA8"
    assert struct.unpack_from("<I", data)[0] == 64 * 64 * 4
    color = bytes((229, 51, 38, 255) if step == 1 else (30, 204, 89, 255))
    white = bytes((255, 255, 255, 255))
    expected = b"".join(
        white if 8 <= x < 24 and 8 <= y < 24 else color
        for y in range(64)
        for x in range(64)
    )
    assert data[4:] == expected, f"step {step}: retained image pixels differ"

    tints = ("0.8, 1.0, 0.6, 1.0", "1.0, 0.8, 1.0, 1.0") if step == 1 else (
        "1.0, 0.9, 0.8, 1.0", "0.6, 1.0, 1.0, 1.0"
    )
    for (magic, meta, code), tint in zip(bodies[1:], tints, strict=True):
        assert magic == b"GRP1\r\n\x1a\n" and meta["type"] == "shader-code"
        expected_code = (
            "shader_type canvas_item; void fragment() { "
            f"COLOR = texture(TEXTURE, UV) * vec4({tint}); }}"
        )
        assert code.decode() == expected_code, f"step {step}: retained shader differs"


def snapshots(checker, inputs, name, recording):
    result = []
    errors = []
    for tx in transactions(recording):
        resolved_tx = resolved(checker, inputs, name, tx["seq"])
        try:
            step, shared, hashes = picture(resolved_tx["state"])
        except (AssertionError, KeyError) as error:
            errors.append((tx["seq"], str(error)))
            continue
        result.append((step, shared, hashes, resolved_tx))
    if not result:
        print(f"{name}: no resolved picture; last failures: {errors[-5:]}", file=sys.stderr)
    return result


def verify_leg(checker, directory, budget_drop=False):
    viewers = ["late"] if directory.name == "headless-late-only" else ["early", "late"]
    inputs = directory / "inputs.json"
    inputs.write_text(json.dumps({
        "schema": "render-stream-gate7-bench-inputs/1",
        "inputs": [{"name": name, "recording": f"{name}/recording.rs24"} for name in viewers],
    }))
    subprocess.run(
        [checker, "diff", "--inputs", str(inputs), "--out", str(directory / "validated")],
        check=True,
    )
    if budget_drop:
        evidence = json.loads((directory / "evidence" / "result.json").read_text())
        assert evidence.get("reason") is None and evidence["stream"].get("reason") is None, evidence["stream"].get("reason")
        counters = evidence["stream"]["gate8"]["viewports"]
        assert counters["once_given_up"] > 0 and counters["once_held_bytes_max"] > 0, counters
        growth = int((directory / "budget-growth").read_text())
        for name in viewers:
            recording = list(records(directory / name / "recording.rs24"))
            assert any(row["type"] == "transaction" and row["frame"] >= growth for row in recording), (
                f"{name}: stream stopped before the budget fallback"
            )
            assert recording[-1]["type"] == "end", f"{name}: missing end record"
            assert recording[-1].get("reason") != "resource-budget-exceeded", recording[-1]
        print(f"{directory.name}: budget fallback published to both viewers; {counters}")
        return
    states = {
        name: snapshots(checker, inputs, name, directory / name / "recording.rs24")
        for name in viewers
    }
    first_late = next(transactions(directory / "late" / "recording.rs24"))
    assert first_late["encoding"] == "full"
    assert states["late"] and states["late"][0][3]["seq"] == first_late["seq"], (
        "late hello lacks a complete four-viewport picture"
    )
    assert states["late"][0][0:2] == (1, False), "late hello lacks the first retained picture"

    hashes_by_step = []
    for step in (1, 2):
        held = {}
        for name in viewers:
            candidates = [row for row in states[name] if row[0:2] == (step, False)]
            assert candidates, f"{directory.name}/{name}: step {step} has no four-viewport held picture"
            held[name] = candidates[0]
            verify_bodies(directory / name / "bodies", step, candidates[0][2])
        if "early" in viewers:
            drawing = [row for row in states["early"] if row[0:2] == (step, True)]
            assert drawing, f"step {step}: early viewer missed drawing"
            assert drawing[0][2] == held["early"][2] == held["late"][2], "held resources differ from drawing"
            late_frame = held["late"][3]["frame"]
            preceding = [row for row in states["early"] if row[0:2] == (step, False) and row[3]["frame"] <= late_frame]
            assert preceding and preceding[-1][3]["state"] == held["late"][3]["state"], "early patch and late full state differ"
        hashes_by_step.append(held["late"][2])
        print(f"{directory.name}: step {step}, four viewports, two shaders, image {held['late'][2][0]}")
    assert all(a != b for a, b in zip(*hashes_by_step)), "redraw did not replace all three bodies"
    if directory.name == "rendered":
        for step in (1, 2):
            image = directory / "pictures" / f"step-{step:02}.png"
            assert image.is_file() and image.stat().st_size > 0
    evidence = json.loads((directory / "evidence" / "result.json").read_text())
    counters = evidence["stream"]["gate8"]["viewports"]
    assert counters["once_drawings"] >= 8 and counters["once_engaged"] >= 2
    assert counters["once_given_up"] == 0 and counters["once_held_bytes_max"] > 0
    print(f"{directory.name}: {counters['once_held_bytes_max']} retained resource bytes (maximum)")


def verify_browser(directory):
    from PIL import Image
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib/pixel-replay"))
    from compare import compare

    # The first picture tests a late join, the second replaces it on the same connection.
    results = {}
    for step in (1, 2):
        name = f"step-{step:02}.png"
        reference = Image.open(directory / "pictures" / name)
        actual = Image.open(directory / "browser" / name)
        results[step] = compare(reference, actual, size=(640, 360), tolerance=1, lights=True)
        print(f"browser step {step}: {results[step]}")
    (directory / "browser" / "results.json").write_text(json.dumps(results, indent=2))
    if not all(row["passed"] for row in results.values()):
        raise SystemExit("one-shot browser comparison failed")
    # Both programs of each picture must actually miss a frame, even on a fast machine.
    report = json.loads((directory / "browser" / "client-check.json").read_text())
    cold = report["stats"]["coldPayloadLog"]
    assert len({p["hash"] for p in cold if p["kind"] == 2 and p["coldFrames"] > 0}) == 4, cold


if __name__ == "__main__":
    if sys.argv[1] == "--browser":
        verify_browser(Path(sys.argv[2]).resolve())
    else:
        verify_leg(sys.argv[1], Path(sys.argv[2]).resolve(), len(sys.argv) > 3 and sys.argv[3] == "1")

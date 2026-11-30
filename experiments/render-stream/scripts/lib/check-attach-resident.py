#!/usr/bin/env python3
"""Check resident attachment evidence; --offline samples the host's OS state while detached."""

from collections import Counter
import errno
import json
from pathlib import Path
import re
import socket
import subprocess
import sys

from PIL import Image, ImageChops, ImageDraw


def load(path):
    return json.loads(path.read_text())


def first_snapshot(root, index):
    # Use the wire decoder for the first full snapshot, before any base-prefix deltas.
    # The received tap concatenates transport messages: a plain session zstd frame, then
    # the seq-1 envelope (base_seq=0) and its independent zstd frame.
    repo = Path(__file__).resolve().parents[4]
    script = """
import { readFileSync } from "node:fs";
import { zstdDecompressSync } from "node:zlib";
import { decodeRecording } from "./experiments/render-stream/scripts/lib/render-stream-2.ts";
let bytes = readFileSync(process.argv[1]);
const chunks = [];
while (bytes.length) {
    const magic = bytes.readUInt32LE(0);
    if (magic >= 0x184d2a50 && magic <= 0x184d2a5f) {
        if (bytes.readUInt32LE(4) !== 16 || bytes.readBigUInt64LE(16) !== 0n)
            throw new Error("expected independent first snapshot envelope");
        bytes = bytes.subarray(24);
        continue;
    }
    if (magic === 0xfd2fb528) {
        const decoded = zstdDecompressSync(bytes, { info: true });
        chunks.push(decoded.buffer);
        bytes = bytes.subarray(decoded.engine.bytesWritten);
    } else {
        chunks.push(bytes);
        bytes = bytes.subarray(bytes.length);
    }
    const records = decodeRecording(Buffer.concat(chunks), 16).records;
    const snapshot = records.find(r => r.meta.type === "transaction");
    if (snapshot) {
        console.log(JSON.stringify({ engine: records[0].meta.engine, ...snapshot }));
        process.exit(0);
    }
}
throw new Error("missing first snapshot");
"""
    result = subprocess.run(["mise", "exec", "--", "pnpm", "exec", "tsx",
                             "--conditions=development", "--eval", script,
                             str(root / f"browser-{index}/received.rs16")],
                            cwd=repo, capture_output=True, text=True, check=True, timeout=60)
    return json.loads(result.stdout)


def gl_refusal_context(root, index, snapshot, require):
    """Resolve fixture roles from the snapshot and RID evidence, never stable item IDs."""
    evidence = root / "evidence" if index == 0 else root / "evidence" / f"arm-{index + 1}"
    refusals = load(evidence / "refusals.json")
    records = refusals["records"]
    rows = [json.loads(line) for line in (evidence / "resources.jsonl").read_text().splitlines()]
    meta = snapshot["meta"]
    require(meta["seq"] == 1 and meta["encoding"] == "full", "expected full seq-1 snapshot")
    require(snapshot["engine"]["rendering_method"] == "gl_compatibility", "snapshot host is not GL")
    require(refusals["counts"]["records_dropped"] == 0, "incomplete refusal evidence")
    require(all(r["family"] == "texture" and r["reason"] == "not-2d-unproven"
                and r["registry"] is None and r["recovered"] is None for r in records),
            f"round {index} refusal is not an unproven RID-only texture")
    refused = {str(r["rid"]): r for r in records}
    require(len(refused) == len(records), "duplicate refusal RID")

    def one(values, label):
        require(len(values) == 1, f"round {index} expected one {label}, got {len(values)}")
        return values[0]

    # _content's detached-size region is the only direct refused draw in this fixture.
    # After detach the attached-size texture also lacks proof, on the same node/op.
    regions = [r for r in records if r["dependents"]["items"]]
    require(len(regions) == (2 if index == 2 else 1), "unexpected region refusal population")
    region_item = one(list({d["id"] for r in regions for d in r["dependents"]["items"]}), "content node")
    require(all(r["dependents"]["items"] == [{"id": region_item, "op": "canvas_item_add_texture_rect_region"}]
                for r in regions), "region refusal names another node or op")
    content = one([i for i in meta["items"] if i["id"] == region_item], "content item")
    floats = snapshot["blocks"][[b["name"] for b in meta["blocks"]].index("cmd_f32")]
    proxy_draw = one([c for c in content["commands"] if c["op"] == "add_texture_rect"], "fixture proxy draw")
    proxy = one([r for r in rows if r.get("kind") == "proxy" and r.get("op") == "adopt"
                 and r["id"] == proxy_draw["tex"] and r["reason"] == "proxy-unresolved"], "refused proxy")
    update = one([r for r in rows if r.get("kind") == "proxy" and r.get("op") == "texture_proxy_update"
                  and r["rid"] == proxy["rid"] and r["reason"] == "proxy-unresolved"], "proxy update")
    require(proxy["target"] in refused and update["target"] in refused
            and proxy["target"] != update["target"] and update["frame"] > meta["frame"],
            "proxy sources lack distinct not-2d-unproven refusals")

    default = one([r for r in rows if r.get("op") == "shader_set_default_texture_parameter"
                   and r["param"] == "paints" and r["value"] == 0], "indexed shader default")
    require(default["target"] in refused, "shader default lacks not-2d-unproven refusal")
    material = one([m for m in meta["materials"] if m["shader"] == default["id"]], "array material")
    require(material["status"] == "unsupported" and material["reason"] == "unknown-texture",
            "array material does not carry the refused default status")
    array_item = one([i for i in meta["items"] if i["material"] == material["id"]
                      and i["parent"] == {"kind": "item", "id": region_item}], "array sprite")
    item_floats = snapshot["blocks"][[b["name"] for b in meta["blocks"]].index("item_f32")]
    explained = {proxy["target"], update["target"], default["target"], *(str(r["rid"]) for r in regions)}
    require(set(refused) == explained, "unexpected refused texture outside fixture roles")
    entries = [
        {"seq": 1, "item": region_item, "name": "canvas_item_add_texture_rect", "reason": "unsupported-texture"},
        {"seq": 1, "item": region_item, "name": "canvas_item_add_texture_rect_region", "reason": "unknown-texture"},
        {"seq": 1, "item": array_item["id"], "name": "canvas_item_set_material", "reason": "unsupported-material"},
    ]


    # Unsupported region commands omit their geometry from the wire. Read those draw
    # rects from the saved project that actually produced this evidence, not today's
    # fixture or a checker coordinate allowlist. Match command order/population below.
    source = (root.parent / "project" / "late_resources.gd").read_text()
    region_rects = []
    for role in ("detached", "attached"):
        matches = re.findall(r"_content\.draw_texture_rect_region\(_" + role
                             + r"_size_texture, Rect2\(([^)]+)\)", source)
        rect = one(matches, role + " size draw rect")
        region_rects.append([float(v.strip()) for v in rect.split(",")])
    region_commands = [c for c in content["commands"] if c["op"] == "unsupported"
                       and c["name"] == "canvas_item_add_texture_rect_region"
                       and c["reason"] == "unknown-texture"]
    require(len(region_commands) == len(regions), "refusal/region command population differs")
    if len(regions) == 1:
        attached = one([c for c in content["commands"] if c["op"] == "add_texture_rect_region"],
                       "proven attached-size region")
        require(floats[attached["f"]:attached["f"] + 4] == region_rects[1],
                "saved fixture differs from attached-size snapshot rect")
    by_id = {item["id"]: n for n, item in enumerate(meta["items"])}

    def world_rect(item, rect):
        require(len(rect) == 4, "invalid draw rect")
        x, y, w, h = rect
        require(w > 0 and h > 0, "empty refused draw rect")
        while True:
            at = by_id[item["id"]] * 18
            a, b, c, d, tx, ty = item_floats[at:at + 6]
            require([a, b, c, d] == [1, 0, 0, 1], "refused item requires translation-only transform")
            x, y = x + tx, y + ty
            parent = item["parent"]
            if parent["kind"] == "canvas":
                canvas = one([c for c in meta["canvases"] if c["id"] == parent["id"]], "refused item canvas")
                canvas_floats = snapshot["blocks"][[b["name"] for b in meta["blocks"]].index("canvas_f32")]
                canvas_at = meta["canvases"].index(canvas) * 10
                require(canvas_floats[canvas_at:canvas_at + 6] == [1, 0, 0, 1, 0, 0],
                        "refused canvas transform is not identity")
                break
            item = meta["items"][by_id[parent["id"]]]
        require(all(float(v).is_integer() for v in (x, y, w, h)), "noninteger refused draw rect")
        return [int(x), int(y), int(w), int(h)]

    rects = [(region_item, world_rect(content, floats[proxy_draw["f"]:proxy_draw["f"] + 4]))]
    rects.extend((region_item, world_rect(content, rect)) for rect in region_rects[:len(regions)])
    array_draw = one(array_item["commands"], "array sprite draw")
    require(array_draw["op"] == "add_texture_rect_region", "array sprite is not a texture rect")
    rects.append((array_item["id"], world_rect(array_item, floats[array_draw["f"]:array_draw["f"] + 4])))
    return {"entries": entries, "records": records, "proxy_rows": [proxy, update], "rects": rects}


def expected_gl_unsupported(root, index, snapshot, require):
    return gl_refusal_context(root, index, snapshot, require)["entries"]


def draw_rect_mask(rects, size):
    mask = Image.new("L", size)
    draw = ImageDraw.Draw(mask)
    for _, (x, y, w, h) in rects:
        draw.rectangle((x, y, x + w - 1, y + h - 1), fill=255)
    return mask


def refusal_mask(context, size, require):
    allowed_items = {entry["item"] for entry in context["entries"]}
    require(all(item in allowed_items for item, _ in context["rects"]), "mask includes non-refused item")
    return draw_rect_mask(context["rects"], size)


def compare_native(image, native, context, index, require):
    require(native.size == image.size, f"round {index} native/browser dimensions differ")
    if context is None:
        require(native.tobytes() == image.tobytes(), f"round {index} browser differs from native")
        return Image.new("L", image.size)
    mask = refusal_mask(context, image.size, require)
    allowed = draw_rect_mask(context["rects"], image.size)
    require(ImageChops.subtract(mask, allowed).getbbox() is None, "mask exceeds refused draw rects")
    require(mask.getbbox() is not None, "empty refusal mask")
    background = native.getpixel((0, 0))
    for _, (x, y, w, h) in context["rects"]:
        require(0 <= x < x + w <= native.width and 0 <= y < y + h <= native.height,
                "refused draw rect is outside native image")
        require(any(pixel != background for pixel in native.crop((x, y, x + w, y + h)).getdata()),
                f"round {index} native refused rect is empty")
    expected = native.copy()
    actual = image.copy()
    expected.paste((0, 0, 0, 0), mask=mask)
    actual.paste((0, 0, 0, 0), mask=mask)
    require(expected.tobytes() == actual.tobytes(), f"round {index} browser differs from native outside refusal mask")
    return mask


def check_unsupported(root, index, report, rearm, require):
    expected = []
    context = None
    if rearm and load(root / f"resource-result-{index}.json")["rendering_method"] == "gl_compatibility":
        context = gl_refusal_context(root, index, first_snapshot(root, index), require)
        expected = context["entries"]
    # A multiset comparison catches extras and duplicates, with seq/op/reason/node all pinned.
    require(Counter(json.dumps(r, sort_keys=True) for r in report["unsupported"])
            == Counter(json.dumps(r, sort_keys=True) for r in expected),
            f"browser {index} unsupported: {report['unsupported']}; expected {expected}")
    return context


def offline(root, index):
    state = load(root / f"detached-{index}.json")
    host, port = state["listen"].rsplit(":", 1)
    with socket.socket() as sock:
        sock.settimeout(1)
        rc = sock.connect_ex((host, int(port)))
    # ECONNREFUSED only: a timeout does not establish that the listener was closed.
    tasks = [p.read_text().strip() for p in Path(f'/proc/{state["pid"]}/task').glob("*/comm")]
    own = [name for name in tasks if name.startswith(("grc-", "rs-ws"))]
    maps = Path(f'/proc/{state["pid"]}/maps').read_text()
    result = {"connect_errno": rc, "capture_threads": own, "task_count": len(tasks),
              "library_mapped": "librender_stream_capture" in maps}
    (root / f"offline-{index}.json").write_text(json.dumps(result, indent=2) + "\n")
    assert rc == errno.ECONNREFUSED, f"detached listener: connect_ex={rc}"
    assert tasks and not own, f"detached capture threads: {own}"
    assert result["library_mapped"], "resident library unmapped"
    print(f"offline round {index}: listener refused, 0 capture threads, library mapped")


def check(root, rearm=False):
    (root / "resident-result.json").unlink(missing_ok=True)
    rows = [json.loads(line) for line in (root / "detached-samples.jsonl").read_text().splitlines()]
    results = []
    checks = 0

    def require(ok, reason):
        nonlocal checks
        checks += 1
        assert ok, reason

    require(not (root / "failure.json").exists(), "fixture failure.json exists")
    require((root / "finished.json").exists(), "host did not finish")
    require((root / "host/exit-code.txt").read_text().strip() == "0", "host failed")
    ready = [load(root / f"ready-{index}.json") for index in range(3)]
    require(len({r["pid"] for r in ready}) == 1, "host process changed")
    events = [json.loads(line) for line in (root / "events.jsonl").read_text().splitlines()]
    require([r["round"] for r in events if r["event"] == "new-content"] == [0, 1, 2], "new-content events")
    initial = load(root / "load-detached.json")
    require(initial["frame"] == 10, "capture was not loaded mid-session")
    require(initial["state"]["attachment_state"] == "detached" and initial["state"]["table"] == "lean",
            "mid-session load did not enter lean-detached")
    initial_rows = [r for r in rows if r.get("initial")]
    require(len(initial_rows) >= 121, "initial lean-detached samples missing")
    # Pin the detached method allowlist independently of the capture's own hook selection.
    lean = {"free", "texture_set_size_override", "texture_replace", "texture_proxy_create", "texture_proxy_update", "canvas_texture_create", "canvas_texture_set_channel",
            "canvas_texture_set_shading_parameters", "canvas_texture_set_texture_filter",
            "canvas_texture_set_texture_repeat", "multimesh_create", "multimesh_allocate_data",
            "multimesh_set_mesh", "material_create", "material_create_from_shader",
            "material_set_shader", "material_set_next_pass", "material_set_render_priority",
            "shader_set_default_texture_parameter",
            "particles_create", "particles_set_mode", "particles_set_emitting", "particles_set_amount",
            "particles_set_amount_ratio", "particles_set_lifetime", "particles_set_one_shot",
            "particles_set_pre_process_time", "particles_set_explosiveness_ratio",
            "particles_set_randomness_ratio", "particles_set_custom_aabb", "particles_set_speed_scale",
            "particles_set_use_local_coordinates", "particles_set_process_material", "particles_set_fixed_fps",
            "particles_set_interpolate", "particles_set_fractional_delta", "particles_set_collision_base_size",
            "particles_set_seed", "particles_set_transform_align", "particles_set_trails",
            "particles_set_trail_bind_poses", "particles_set_subemitter", "particles_set_draw_order",
            "particles_set_draw_passes", "particles_set_draw_pass_mesh", "particles_set_emission_transform",
            "particles_set_emitter_velocity", "particles_set_interp_to_end"}

    def detached(samples, label):
        for key, value in {"attachment_state": "detached", "engine_table": False, "table": "lean",
                           "frame_callback_registered": False, "texture_workers_running": False,
                           "hub_active": False, "listener_active": False, "capture_threads": 0, "clients": 0}.items():
            require(all(r["state"].get(key) == value for r in samples), f"{label} detached {key} != {value}")
        for family in ("texture", "mesh"):
            require(all(r["state"]["registry"].get(family, {"entries": 0})["entries"] == 0 for r in samples),
                    f"{label} readable {family} retained")
        require(all(r["state"]["registry"]["canvas_texture"]["entries"] > 0 for r in samples),
                f"{label} lost retained CanvasTexture")
        for a, b in zip(samples, samples[1:]):
            before, after = a["state"]["hook_methods"], b["state"]["hook_methods"]
            require(all(after[k] == v for k, v in before.items() if k not in lean),
                    f"{label} non-lean method hooked")
            require(b["state"]["frame_callbacks"] == a["state"]["frame_callbacks"],
                    f"{label} frame callback ran")
        delta = {k: samples[-1]["state"]["hook_methods"][k] - v
                 for k, v in samples[0]["state"]["hook_methods"].items()}
        require(delta["free"] > 0 and delta["particles_set_emission_transform"] > 0,
                f"{label} busy lean counters dead")
        return {k: v for k, v in delta.items() if v}

    initial_delta = detached(initial_rows, "initial")
    require(initial_rows[0]["state"]["hook_methods"]["canvas_texture_set_shading_parameters"] > 0,
            "CanvasTexture shading hook omitted")
    require(initial_rows[0]["state"]["hook_methods"]["material_set_render_priority"] > 0,
            "material priority hook omitted")
    first = None
    for index in range(3):
        state = ready[index]["state"]
        require(state["arm_count"] == index + 1 and state["attachment_state"] == "attached", f"round {index} arm identity")
        require(state["hub_active"] and state["listener_active"] and state["texture_workers_running"]
                and state["capture_threads"] > 0, f"round {index} workers/listener/hub never started")
        report = load(root / f"browser-{index}/applied.json")
        require((root / f"browser-{index}/exit-code.txt").read_text().strip() == "0", f"browser {index} failed")
        require(report["status"] == "ok" and report["failure"] is None, f"browser {index} report: {report['failure']}")
        require(len(report["transactions"]) > 0, f"browser {index} no transactions")
        context = check_unsupported(root, index, report, rearm, require)
        require(load(root / f"streamed-{index}.json")["state"]["hook_calls"] > ready[index]["state"]["hook_calls"],
                f"round {index} hooked calls did not grow while attached (dead counter)")
        require(load(root / f"streamed-{index}.json")["state"]["frame_callbacks"] > ready[index]["state"]["frame_callbacks"],
                f"round {index} frame callback counter not live")
        # The browser's own GPU readback, not a screenshot of an empty page.
        image = Image.open(root / f"browser-{index}/shots/final.png").convert("RGBA")
        require(image.size == ((800, 360) if rearm and index == 1 else (640, 360)), f"round {index} browser dimensions {image.size}")
        native = Image.open(root / f"native-{index}.png").convert("RGBA")
        mask = compare_native(image, native, context, index, require)
        stable = image.crop((0, 0, 640, 360))
        stable.paste((0, 0, 0, 0), (400, 100, 464, 164))
        if first is None:
            first = stable
            first_mask = mask.crop((0, 0, 640, 360))
            # Both object interior and clear background must exist in the first frame.
            require(stable.getpixel((80, 80)) != stable.getpixel((0, 0)), "initial stream is blank")
        else:
            comparison_mask = ImageChops.lighter(first_mask, mask.crop((0, 0, 640, 360)))
            expected_stable = first.copy()
            expected_stable.paste((0, 0, 0, 0), mask=comparison_mask)
            stable.paste((0, 0, 0, 0), mask=comparison_mask)
            require(expected_stable.tobytes() == stable.tobytes(),
                    f"round {index} stable scene differs from first stream")
        color = [(255, 0, 0, 255), (0, 255, 0, 255), (0, 0, 255, 255)][index]
        marker = image.crop((400, 100, 464, 164))
        require(all(pixel == color for pixel in marker.getdata()), f"round {index} new content missing")
        samples = [r for r in rows if r["round"] == index and not r.get("initial")]
        require(len(samples) >= 121, f"round {index}: fewer than 120 busy detached frames")
        require(all(b["frame"] == a["frame"] + 1 for a, b in zip(samples, samples[1:])), f"round {index} sample gaps")
        require(all(b["t_us"] > a["t_us"] for a, b in zip(samples, samples[1:])), f"round {index} clock did not advance")
        if rearm and index == 0:
            require(all(r["state"]["attachment_state"] == "attached"
                        and r["state"]["table"] == "standby" for r in samples),
                    "re-arm interval detached instead of staying attached")
            require(all(not r["state"]["hub_active"] and not r["state"]["listener_active"]
                        and not r["state"]["texture_workers_running"] for r in samples),
                    "re-arm interval retained active stream workers")
            results.append({"round": index, "standby_frames": len(samples) - 1,
                            "transactions": len(report["transactions"])})
            continue
        delta = detached(samples, f"round {index}")
        offline_state = load(root / f"offline-{index}.json")
        require(offline_state["connect_errno"] == errno.ECONNREFUSED,
                f"round {index} listener probe failed")
        require(offline_state["capture_threads"] == [] and offline_state["library_mapped"], f"round {index} OS state")
        results.append({"round": index, "detached_frames": len(samples) - 1,
                        "hook_method_deltas": delta, "frame_callbacks_per_frame": 0,
                        "transactions": len(report["transactions"]), "new_content_rgba": color})
    result = {"status": "pass", "checks": checks, "cycles": 1 if rearm else 2, "rearms": 1 if rearm else 0, "streams": 3, "initial_hook_method_deltas": initial_delta, "rounds": results}
    (root / "resident-result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))


if __name__ == "__main__":
    try:
        if sys.argv[1] == "--offline":
            offline(Path(sys.argv[2]), int(sys.argv[3]))
        else:
            check(Path(sys.argv[1]), "--rearm" in sys.argv[2:])
    except (AssertionError, KeyError, OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        sys.exit(1)

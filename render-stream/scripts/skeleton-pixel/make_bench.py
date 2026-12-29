#!/usr/bin/env python3
"""Write paired /24 apply-bench inputs with a shared weighted grid mesh."""
import argparse
from pathlib import Path

from cases import IDENTITY, canvas, head, instances, sk, surface


def make(out):
    points, uvs, indices, skin = [], [], [], []
    for y in range(10):
        for x in range(20):
            points.append((x * 4, y * 5))
            uvs.append((x / 32, y / 16))
            bone = x * 14 // 20
            skin.extend((bone, (bone + 1) % 14, 0, 0, 43690, 21845, 0, 0))
            if x < 19 and y < 9:
                i = 20 * y + x
                indices.extend((i, i + 1, i + 20, i + 20, i + 1, i + 21))
    mesh, payload = surface(points, uvs, indices, skin, 4)
    store = out / "store/sha256"
    store.mkdir(parents=True, exist_ok=True)
    (store / (mesh["hash"] + ".grm")).write_bytes(payload)
    for animated, name in ((True, "bench"), (False, "bench-still")):
        draw = instances.mini_state({1: instances.mini_mesh([mesh])})
        template = draw["items"][1]
        for i in range(30):
            item = dict(template, xform=[1, 0, 0, 1, 8 + i % 6 * 104, 10 + i // 6 * 68],
                        draw_index=i)
            if animated:
                item["skeleton"] = i + 1
            draw["items"][i + 1] = item
        draw["canvases"][1]["items"] = list(draw["items"])
        scene = canvas.state(draw, {})
        rows = [head(False)]
        previous = None
        for frame in range(301):
            poses = {}
            if animated:
                for sid in range(1, 31):
                    pose = list(IDENTITY)
                    for bone in range(14):
                        pose.extend([1, 0, 0, 1, 0, (frame + bone + sid) % 13 - 6])
                    poses[sid] = pose
            current = dict(scene, skeletons=poses)
            rows.append(sk.transaction(frame + 1, previous, current))
            previous = current
        data, _ = sk.assemble(rows, companions=False)
        (out / (name + ".rs24")).write_bytes(data)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    make(parser.parse_args().out)

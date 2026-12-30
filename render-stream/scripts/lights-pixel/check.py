"""Godot is an oracle only for supported steps. Compare RGBA bytes before presentation."""
import json
from pathlib import Path
import sys
from PIL import Image

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib/pixel-replay"))
from compare import compare, picture

SIZE = (640, 360)
REPORTS = [
    ("canvas_light_attach_to_canvas", "canvas-light"),
    ("canvas_light_set_shadow_enabled", "canvas-light-shadow"),
    ("canvas_light_set_mode", "canvas-light-directional"),
    ("canvas_light_set_texture", "canvas-light-texture"),
]


def check(out, recording):
    results = {}
    for step in range(14):
        full = picture(out, f"full-{step}", SIZE)
        damage = picture(out, f"damage-{step}", SIZE)
        same = full.tobytes() == damage.tobytes()
        if step <= 10:
            ref = Image.open(recording / "pictures" / f"step-{step:02}.png")
            row = compare(ref, full, size=SIZE, tolerance=3, lights=True)
        else:
            ref = (Image.open(out / "full-10.png") if step == 11 else
                   picture(out, f"without-{step}", SIZE))
            row = compare(ref, full, size=SIZE, tolerance=0, lights=True)
            row["passed"] = row["peak"] == 0
        unlit = picture(out, f"unlit-{step}", SIZE)
        row["unlit"] = compare(ref, unlit, size=SIZE, tolerance=3, lights=True)
        row["passed"] &= not row["unlit"]["passed"]
        row["damage_equal"] = same
        row["passed"] &= same
        results[step] = row
        print(step, row)
    (out / "results.json").write_text(json.dumps(results, indent=2))
    frames = json.loads((out / "steps.json").read_text())["frames"]
    for mode in ("full", "damage"):
        reports = json.loads((out / (mode + "-unsupported.json")).read_text())
        assert [(r["name"], r["reason"]) for r in reports] == REPORTS, reports
        assert [r["seq"] for r in reports[1:]] == frames[11:], reports
    if not all(row["passed"] for row in results.values()):
        raise SystemExit("lights comparison failed")


if __name__ == "__main__":
    check(Path(sys.argv[1]), Path(sys.argv[2]))

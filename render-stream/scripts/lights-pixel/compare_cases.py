"""Compare each generated fixture in both redraw modes with the mobile reference."""
import json
from pathlib import Path
import sys
from PIL import Image
from check import compare, picture


def check_cases(out, fixtures):
    results = {}
    for case in json.loads((out / "cases.json").read_text()):
        name = case["name"]
        ref = Image.open(fixtures / (name + ".png"))
        full = picture(out, f"full-{name}", (256, 256))
        damage = picture(out, f"damage-{name}", (256, 256))
        row = compare(ref, full, tolerance=3, lights=True)
        unlit = picture(out, f"unlit-{name}", (256, 256))
        row["unlit"] = compare(ref, unlit, tolerance=3, lights=True)
        row["passed"] &= not row["unlit"]["passed"]
        row["damage_equal"] = full.tobytes() == damage.tobytes()
        if name in ("covered", "groups"):
            first = picture(out, f"full-{name}-first", (256, 256))
            first_damage = picture(out, f"damage-{name}-first", (256, 256))
            first_ref = Image.open(fixtures / (name + "-first.png"))
            row["first"] = compare(first_ref, first, tolerance=3, lights=True)
            row["first_unlit"] = compare(first_ref, unlit, tolerance=3, lights=True)
            row["damage_equal"] &= first.tobytes() == first_damage.tobytes()
            row["passed"] &= row["first"]["passed"] and not row["first_unlit"]["passed"]
        row["passed"] &= row["damage_equal"]
        results[name] = row
        print(name, row)
    (out / "cases-results.json").write_text(json.dumps(results, indent=2))
    if not results or not all(row["passed"] for row in results.values()):
        raise SystemExit("light fixture comparison failed")


if __name__ == "__main__":
    check_cases(Path(sys.argv[1]), Path(sys.argv[2]))

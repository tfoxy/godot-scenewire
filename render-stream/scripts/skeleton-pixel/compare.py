"""Compare raw channels, including alpha, without compositing or resampling."""
import json
from pathlib import Path
import sys
from PIL import Image


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib/pixel-replay"))
from compare import compare, picture


def check(out, references):
    results = {}
    for case in json.loads((out / "cases.json").read_text()):
        name = case["name"]
        ref = Image.open(references / (name + ".png"))
        shifted = Image.new("RGBA", ref.size, "black")
        shifted.paste(ref, (1, 0))
        row = {"shifted": compare(ref, shifted)}
        for pose in ("rest", "posed"):
            stem = name + "-" + pose
            row[pose] = compare(ref, picture(out, stem, (256, 256)))
        results[name] = row
        print(name, row)
    (out / "results.json").write_text(json.dumps(results, indent=2))
    if not results or not all(r["posed"]["passed"] and not r["shifted"]["passed"]
                              and not r["rest"]["passed"] for r in results.values()):
        raise SystemExit("skeleton comparison failed")


if __name__ == "__main__":
    check(Path(sys.argv[1]), Path(sys.argv[2]))

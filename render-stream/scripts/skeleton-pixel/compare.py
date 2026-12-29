"""Compare raw channels, including alpha, without compositing or resampling."""
import json
from pathlib import Path
import sys
from PIL import Image


def compare(reference, actual):
    if reference.size != (256, 256) or actual.size != reference.size:
        raise ValueError("expected two 256 x 256 images")
    ref = reference.convert("RGBA").load()
    got = actual.convert("RGBA").load()

    def agrees(a, b):
        return all(abs(x - y) <= 4 for x, y in zip(a, b))

    covered = bad = unmatched = 0
    for y in range(256):
        for x in range(256):
            covered += ref[x, y] != (0, 0, 0, 255)
            pixel = got[x, y]
            if not agrees(pixel, ref[x, y]):
                bad += 1
                if not any(agrees(pixel, ref[u, v]) for u, v in
                           ((x-1, y), (x+1, y), (x, y-1), (x, y+1))
                           if 0 <= u < 256 and 0 <= v < 256):
                    unmatched += 1
    return dict(covered=covered, different=bad, unmatched=unmatched,
                passed=covered >= 4000 and bad * 100 <= covered and unmatched == 0)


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
            pixels = (out / (stem + ".rgba")).read_bytes()
            picture = Image.frombytes("RGBA", (256, 256), pixels)
            picture.save(out / (stem + ".png"))
            row[pose] = compare(ref, picture)
        results[name] = row
        print(name, row)
    (out / "results.json").write_text(json.dumps(results, indent=2))
    if not results or not all(r["posed"]["passed"] and not r["shifted"]["passed"]
                              and not r["rest"]["passed"] for r in results.values()):
        raise SystemExit("skeleton comparison failed")


if __name__ == "__main__":
    check(Path(sys.argv[1]), Path(sys.argv[2]))

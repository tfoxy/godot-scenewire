#!/usr/bin/env python3
"""Judge the receivers' particle pictures against the engine's: square by square, sprite by sprite.

check.py --seqs <leg> prints the transactions the native receiver shoots.
"""

import json
import sys
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path

from PIL import Image, ImageChops

# fixtures/particle-programs/programs.gd: each grid's node position and squares (10 px a cell,
# an 8 px square), and how many of them the emitter keeps alive.
GRIDS = {
    "hashes": ((16, 16), (8, 8), 64),
    "floats": ((112, 16), (8, 8), 64),
    "textures": ((208, 16), (16, 8), 128),
    "state": ((384, 16), (8, 8), 48),
}
SPRITE_AREA = (0, 110, 640, 360)
SPRITES = 12


def compared_seqs(leg):
    """The last transaction before the live restart and the last one of the run."""
    spec = spec_from_file_location("repeated_layers_check",
                                   Path(__file__).resolve().parents[1] / "repeated-layers/check.py")
    repeated = module_from_spec(spec)
    spec.loader.exec_module(repeated)
    # The same boundary as browser.ts.
    restart = int((leg / "stdout.log").read_text().split("particle-programs restart frame=")[1].split()[0]) - 15
    rows = list(repeated.transactions(leg / "host-patch.rs24"))
    before = [row["seq"] for row in rows if row["frame"] < restart]
    assert before and rows[-1]["frame"] >= restart, "the recording lacks a compared state"
    return before[-1], rows[-1]["seq"]


def load(path):
    image = Image.open(path).convert("RGB")
    assert image.size == (640, 360), f"{path}: {image.size}"
    return image


def centres():
    for (left, top), (columns, rows), _ in GRIDS.values():
        for row in range(rows):
            for column in range(columns):
                yield left + 10 * column + 5, top + 10 * row + 5


def squares(host, other, name):
    """The squares of one grid that differ by more than one step of 255 in any pixel."""
    (left, top), (columns, rows), _ = GRIDS[name]
    wrong = []
    for row in range(rows):
        for column in range(columns):
            x, y = left + 10 * column, top + 10 * row
            box = (x, y, x + 10, y + 10)
            extrema = ImageChops.difference(host.crop(box), other.crop(box)).getextrema()
            if max(high for _, high in extrema) > 1:
                centre = (x + 5, y + 5)
                wrong.append({
                    "grid": name, "row": row, "column": column,
                    "index": row * columns + column,
                    "host": host.getpixel(centre), "other": other.getpixel(centre),
                })
    return wrong


def sprites(image):
    """Centres of the connected shapes in the sprite area, left to right."""
    area = image.crop(SPRITE_AREA)
    background = image.getpixel((0, 0))
    difference = ImageChops.difference(area, Image.new("RGB", area.size, background)).convert("L")
    pixels = difference.load()
    open_pixels = {
        (x, y) for y in range(area.height) for x in range(area.width) if pixels[x, y] > 8
    }
    found = []
    while open_pixels:
        stack = [open_pixels.pop()]
        shape = []
        while stack:
            x, y = stack.pop()
            shape.append((x, y))
            for near in ((x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)):
                if near in open_pixels:
                    open_pixels.remove(near)
                    stack.append(near)
        found.append((
            sum(x for x, _ in shape) / len(shape) + SPRITE_AREA[0],
            sum(y for _, y in shape) / len(shape) + SPRITE_AREA[1],
        ))
    return sorted(found)


def judge(host_path, other_path):
    host, other = load(host_path), load(other_path)
    wrong = [square for name in GRIDS for square in squares(host, other, name)]
    expected, actual = sprites(host), sprites(other)
    moved = [
        {"sprite": i, "host": a, "other": b}
        for i, (a, b) in enumerate(zip(expected, actual))
        if max(abs(a[0] - b[0]), abs(a[1] - b[1])) > 1
    ]
    if len(expected) != len(actual):
        moved.append({"host_sprites": len(expected), "other_sprites": len(actual)})
    return {"passed": not wrong and not moved, "squares": wrong, "sprites": moved}


def check_host(path):
    image = load(path)
    background = image.getpixel((0, 0))
    squares_lit = sum(image.getpixel(centre) != background for centre in centres())
    expected = sum(alive for _, _, alive in GRIDS.values())
    assert squares_lit == expected, f"{path}: {squares_lit} squares lit, expected {expected}"
    count = len(sprites(image))
    assert count == SPRITES, f"{path}: {count} sprites, expected {SPRITES}"


def report(name, row):
    print(f"{name}: {'same' if row['passed'] else 'DIFFERS'}"
          f" ({len(row['squares'])} squares, {len(row['sprites'])} sprites)")
    for entry in row["squares"][:12] + row["sprites"][:12]:
        print(f"  {entry}")


def main(leg):
    before, after = compared_seqs(leg)
    pictures = leg / "pictures"
    first, second = (pictures / f"step-{step:02}.png" for step in (1, 2))
    check_host(first)
    check_host(second)
    results = {}
    for name, host, other in (
        ("early", first, leg / "browser-early/step-01.png"),
        ("late", first, leg / "browser-late/step-01.png"),
        ("early after a lost context", first, leg / "browser-early/lost.png"),
        ("early after the restart", second, leg / "browser-early/step-02.png"),
        ("native", first, leg / f"native/shots/seq-{before}.png"),
        ("native after the restart", second, leg / f"native/shots/seq-{after}.png"),
    ):
        results[name] = judge(host, other)
        report(name, results[name])
    # The control must fail against the engine, and against the unchanged browser in floats alone.
    control = judge(first, leg / "browser-control/step-01.png")
    report("control (must differ)", control)
    changed = judge(leg / "browser-early/step-01.png", leg / "browser-control/step-01.png")
    (leg / "pictures.json").write_text(json.dumps({**results, "control": control}, indent=2))
    restart = judge(first, second)
    assert {square["grid"] for square in restart["squares"]} >= {"state"} and restart["sprites"], (
        "the restart did not change the host's picture"
    )
    grids = {square["grid"] for square in changed["squares"]}
    assert not control["passed"] and grids == {"floats"} and not changed["sprites"], (
        f"the control must differ in the floats grid alone: {sorted(grids)}"
    )
    failed = [name for name, row in results.items() if not row["passed"]]
    if failed:
        raise SystemExit(f"picture comparison failed: {', '.join(failed)}")


if __name__ == "__main__":
    if sys.argv[1] == "--seqs":
        print(",".join(str(seq) for seq in compared_seqs(Path(sys.argv[2]).resolve())))
    else:
        main(Path(sys.argv[1]).resolve())

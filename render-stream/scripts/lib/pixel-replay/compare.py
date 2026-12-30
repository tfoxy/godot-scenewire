"""Compare raw channels, including alpha, without compositing or resampling."""
from PIL import Image, ImageChops


def compare(reference, actual, *, size=(256, 256), tolerance=4, lights=False):
    if reference.size != size or actual.size != reference.size:
        raise ValueError("unexpected picture dimensions")
    width, height = size
    diff = ImageChops.difference(reference.convert("RGBA"), actual.convert("RGBA"))
    peak = max(high for low, high in diff.getextrema())
    if lights and peak <= tolerance:
        return dict(peak=peak, different=0, unmatched=0, passed=True)
    ref = reference.convert("RGBA").load()
    got = actual.convert("RGBA").load()

    def agrees(a, b):
        return all(abs(x - y) <= tolerance for x, y in zip(a, b))

    covered = bad = unmatched = 0
    for y in range(height):
        for x in range(width):
            covered += ref[x, y] != (0, 0, 0, 255)
            pixel = got[x, y]
            if not agrees(pixel, ref[x, y]):
                bad += 1
                if not any(agrees(pixel, ref[u, v]) for u, v in
                           ((x-1, y), (x+1, y), (x, y-1), (x, y+1))
                           if 0 <= u < width and 0 <= v < height):
                    unmatched += 1
    if lights:
        return dict(peak=peak, different=bad, unmatched=unmatched,
                    passed=bad * 200 <= width * height and unmatched == 0)
    return dict(covered=covered, different=bad, unmatched=unmatched,
                passed=covered >= 4000 and bad * 100 <= covered and unmatched == 0)



def picture(out, stem, size):
    image = Image.frombytes("RGBA", size, (out / (stem + ".rgba")).read_bytes())
    image.save(out / (stem + ".png"))
    return image

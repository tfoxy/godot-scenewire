// The picture's layout on the page and the
// points across it. The letterbox maps to null, whatever the presentation's aspect.

import { describe, expect, it } from "vitest";
import {
  clientToPresentation,
  type PictureLayout,
  parseObjectFit,
  parseObjectPosition,
  pictureRect,
  presentationToClient,
  readLayout,
} from "../src/pointer";
import { harness, msg, tx } from "./fakes";

const layout = (o: Partial<PictureLayout> & { box: PictureLayout["box"] }) =>
  ({
    fit: "contain",
    position: [{ fraction: 0.5 }, { fraction: 0.5 }],
    backing: [1920, 1080],
    presentation: [1920, 1080],
    ...o,
  }) as PictureLayout;

describe("picture layout", () => {
  it("contains a 16:9 picture in a taller box and maps the bars to null", () => {
    const l = layout({ box: { x: 100, y: 50, w: 960, h: 800 } });
    expect(pictureRect(l)).toEqual({
      x: 100,
      y: 50 + (800 - 540) / 2,
      w: 960,
      h: 540,
    });
    // The top bar is 130 px tall.
    expect(clientToPresentation(l, 500, 50 + 129)).toBeNull();
    expect(clientToPresentation(l, 500, 50 + 800 - 1)).toBeNull();
    // The picture's centre.
    expect(clientToPresentation(l, 100 + 480, 50 + 400)).toEqual({
      x: 960,
      y: 540,
    });
    // Its first pixel row.
    expect(clientToPresentation(l, 100, 180)).toEqual({ x: 0, y: 0 });
  });

  it("pillarboxes a wide box", () => {
    const l = layout({ box: { x: 0, y: 0, w: 1920, h: 540 } });
    const p = pictureRect(l);
    expect(p).toEqual({ x: 480, y: 0, w: 960, h: 540 });
    expect(clientToPresentation(l, 479, 100)).toBeNull();
    expect(clientToPresentation(l, 1440, 100)).toBeNull();
    expect(clientToPresentation(l, 480, 270)).toEqual({ x: 0, y: 540 });
  });

  it("works for a non-16:9 presentation (2340x1080 backing, 1:1)", () => {
    const l = layout({
      box: { x: 0, y: 0, w: 1170, h: 700 },
      backing: [2340, 1080],
      presentation: [2340, 1080],
    });
    const p = pictureRect(l);
    expect(p.w).toBe(1170);
    expect(p.h).toBe(540);
    expect(p.y).toBe(80);
    expect(clientToPresentation(l, 585, 350)).toEqual({ x: 1170, y: 540 });
    expect(clientToPresentation(l, 585, 79)).toBeNull();
    // The rect a card occupies comes back to the page by the same scale.
    expect(
      presentationToClient(l, { x: 1170, y: 540, w: 234, h: 108 }),
    ).toEqual({ x: 585, y: 350, w: 117, h: 54 });
  });

  it("scales by the session's presentation when the backing differs", () => {
    // A backing of 1280x720 showing a 1920x1080 session: points are in the session's px.
    const l = layout({
      box: { x: 0, y: 0, w: 640, h: 360 },
      backing: [1280, 720],
      presentation: [1920, 1080],
    });
    expect(clientToPresentation(l, 320, 180)).toEqual({ x: 960, y: 540 });
  });

  it("stretches under fill, crops under cover, honours object-position", () => {
    const fill = layout({ fit: "fill", box: { x: 0, y: 0, w: 480, h: 540 } });
    expect(clientToPresentation(fill, 240, 270)).toEqual({ x: 960, y: 540 });
    const cover = layout({ fit: "cover", box: { x: 0, y: 0, w: 480, h: 540 } });
    // Scale 0.5: the picture is 960x540 centred in a 480-wide window onto it.
    expect(pictureRect(cover)).toEqual({ x: -240, y: 0, w: 960, h: 540 });
    expect(clientToPresentation(cover, 0, 0)).toEqual({ x: 480, y: 0 });
    const top = layout({
      box: { x: 0, y: 0, w: 960, h: 800 },
      position: parseObjectPosition("50% 0%"),
    });
    expect(pictureRect(top).y).toBe(0);
    expect(clientToPresentation(top, 10, 600)).toBeNull();
  });

  it("is null in an empty box", () => {
    expect(
      clientToPresentation(layout({ box: { x: 0, y: 0, w: 0, h: 0 } }), 0, 0),
    ).toBeNull();
  });

  it("parses object-position and object-fit", () => {
    expect(parseObjectPosition("50% 50%")).toEqual([
      { fraction: 0.5 },
      { fraction: 0.5 },
    ]);
    expect(parseObjectPosition("left top")).toEqual([
      { fraction: 0 },
      { fraction: 0 },
    ]);
    expect(parseObjectPosition("top left")).toEqual([
      { fraction: 0 },
      { fraction: 0 },
    ]);
    expect(parseObjectPosition("10px 20px")).toEqual([{ px: 10 }, { px: 20 }]);
    expect(parseObjectPosition("bottom")).toEqual([
      { fraction: 0.5 },
      { fraction: 1 },
    ]);
    expect(parseObjectFit("contain")).toBe("contain");
    expect(parseObjectFit("")).toBe("fill");
  });

  it("maps the actual half-sized picture under none and scale-down", () => {
    const canvas = document.createElement("canvas");
    Object.defineProperties(canvas, {
      clientWidth: { value: 900 },
      clientHeight: { value: 700 },
      offsetWidth: { value: 900 },
      offsetHeight: { value: 700 },
    });
    canvas.getBoundingClientRect = () =>
      ({ left: 0, top: 0, width: 900, height: 700 }) as DOMRect;
    canvas.width = 300;
    canvas.height = 150;
    document.body.append(canvas);
    for (const fit of ["none", "scale-down"]) {
      canvas.style.cssText = `object-fit:${fit};padding:0;border:0`;
      const half = readLayout(canvas, [600, 300]);
      expect(pictureRect(half)).toEqual({ x: 300, y: 275, w: 300, h: 150 });
      expect(clientToPresentation(half, 450, 350)).toEqual({ x: 300, y: 150 });
      expect(clientToPresentation(half, 310, 300)).toEqual({ x: 20, y: 50 });
      expect(clientToPresentation(half, 200, 250)).toBeNull();
      expect(clientToPresentation(half, 600, 350)).toBeNull();
      expect(
        presentationToClient(half, { x: 20, y: 50, w: 40, h: 20 }),
      ).toEqual({ x: 310, y: 300, w: 20, h: 10 });
    }
    canvas.remove();
  });

  it("contains the floored backing aspect and maps to the odd presentation size", () => {
    const l = layout({
      box: { x: 0, y: 0, w: 900, h: 700 },
      backing: [300, 150],
      presentation: [601, 301],
    });
    expect(pictureRect(l)).toEqual({ x: 0, y: 125, w: 900, h: 450 });
    expect(clientToPresentation(l, 450, 350)).toEqual({ x: 300.5, y: 150.5 });
    expect(clientToPresentation(l, 0, 125)).toEqual({ x: 0, y: 0 });
    expect(clientToPresentation(l, 450, 124)).toBeNull();
    expect(presentationToClient(l, { x: 0, y: 0, w: 601, h: 301 })).toEqual({
      x: 0,
      y: 125,
      w: 900,
      h: 450,
    });
  });

  it("reads the canvas on demand", () => {
    const canvas = document.createElement("canvas");
    canvas.width = 1920;
    canvas.height = 1080;
    canvas.style.cssText =
      "width:960px;height:800px;object-fit:contain;padding:0;border:0";
    document.body.append(canvas);
    canvas.getBoundingClientRect = () =>
      ({ left: 10, top: 20, width: 960, height: 800 }) as DOMRect;
    const l = readLayout(canvas, [1920, 1080]);
    expect(l.fit).toBe("contain");
    expect(l.backing).toEqual([1920, 1080]);
    expect(l.box.x).toBe(10);
    expect(l.box.y).toBe(20);
    canvas.remove();
  });

  it.each([
    [
      1,
      [192, 256],
      [
        [170, 20],
        [170, 274],
        [44, 20],
        [44, 274],
        [138, 84],
      ],
      [30, 100],
      [170, 276],
      { x: 122, y: 84, w: 16, h: 32 },
    ],
    [
      2,
      [256, 192],
      [
        [266, 180],
        [12, 180],
        [266, 54],
        [12, 54],
        [202, 148],
      ],
      [100, 40],
      [10, 180],
      { x: 170, y: 132, w: 32, h: 16 },
    ],
    [
      3,
      [192, 256],
      [
        [42, 276],
        [42, 22],
        [168, 276],
        [168, 22],
        [74, 212],
      ],
      [30, 100],
      [42, 20],
      { x: 74, y: 180, w: 16, h: 32 },
    ],
  ] as const)("maps the letterboxed 2x picture at turn %i", (turn, size, points, bar, end, rect) => {
    const canvas = document.createElement("canvas");
    canvas.width = 128;
    canvas.height = 64;
    canvas.style.objectFit = "contain";
    Object.defineProperties(canvas, {
      clientWidth: { value: 128 },
      clientHeight: { value: 96 },
      offsetWidth: { value: 128 },
      offsetHeight: { value: 96 },
    });
    canvas.getBoundingClientRect = () => new DOMRect(10, 20, ...size);
    const l = readLayout(canvas, [128, 64], undefined, turn);
    expect(points.map(([x, y]) => clientToPresentation(l, x, y))).toEqual([
      { x: 0, y: 0 },
      { x: 127, y: 0 },
      { x: 0, y: 63 },
      { x: 127, y: 63 },
      { x: 32, y: 16 },
    ]);
    expect(clientToPresentation(l, ...bar)).toBeNull();
    expect(clientToPresentation(l, ...end)).toBeNull();
    expect(presentationToClient(l, { x: 32, y: 16, w: 16, h: 8 })).toEqual(
      rect,
    );
    expect(
      clientToPresentation(l, rect.x + rect.w / 2, rect.y + rect.h / 2),
    ).toEqual({ x: 40, y: 20 });
  });

  it("keeps pointer mapping on the drawn frame until a new aspect presents", () => {
    const canvas = document.createElement("canvas");
    canvas.width = 300;
    canvas.height = 150;
    canvas.style.objectFit = "contain";
    Object.defineProperties(canvas, {
      clientWidth: { value: 300 },
      clientHeight: { value: 300 },
    });
    canvas.getBoundingClientRect = () => new DOMRect(0, 0, 300, 300);
    document.body.append(canvas);
    const drawn: PictureLayout[] = [];
    const h = harness(2, {
      onPresentation(size) {
        drawn.push(readLayout(canvas, size, [size[0] / 2, size[1] / 2]));
      },
    });
    const beginSession = (size: [number, number]) => {
      h.last().on.open();
      h.last().on.message(
        msg({
          kind: "session",
          meta: { viewport: { presentation_size: size } },
        }),
      );
    };
    h.loop.connect();
    beginSession([600, 300]);
    expect(drawn).toHaveLength(0);
    h.last().on.message(tx(1));
    h.clock.frame();
    expect(drawn).toHaveLength(1);
    const [landscape] = drawn;
    expect(clientToPresentation(landscape, 150, 50)).toBeNull();
    expect(clientToPresentation(landscape, 100, 150)).toEqual({
      x: 200,
      y: 150,
    });

    h.last().on.close(4000, "presentation");
    beginSession([300, 600]);
    h.last().on.message(tx(1));
    expect(drawn).toHaveLength(1);
    h.clock.frame();
    expect(drawn).toHaveLength(2);
    const portrait = drawn[1];
    expect(clientToPresentation(portrait, 150, 50)).toEqual({ x: 150, y: 100 });
    expect(clientToPresentation(portrait, 50, 150)).toBeNull();
    expect(
      presentationToClient(portrait, { x: 0, y: 0, w: 300, h: 600 }),
    ).toEqual({
      x: 75,
      y: 0,
      w: 150,
      h: 300,
    });
    h.loop.dispose();
    canvas.remove();
  });
});

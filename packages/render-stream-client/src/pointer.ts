// Where the stream's picture sits on the page,
// and the points that cross between the page (client CSS px) and the presentation (the host
// window's px, which is what the game's input takes). Pure functions over a box description, so
// they are testable without a DOM; `client.ts` reads the canvas on demand, never per frame.
//
// The backing store may be reduced independently of the presentation. The browser fits the
// backing-sized picture into the CSS box; normalized points map to presentation pixels.
// A box of another aspect shows the picture by the canvas's `object-fit`
// (`fill` stretches, `contain` letterboxes, `cover` crops, `none`, `scale-down`) at its
// `object-position`; the bars (or the crop) map to null.

import type { Point, Rect } from "./extensions";

export type ObjectFit = "fill" | "contain" | "cover" | "none" | "scale-down";
export type PictureTurn = 0 | 1 | 2 | 3;

export function checkPictureTurn(turn: PictureTurn): void {
  if (turn !== 0 && turn !== 1 && turn !== 2 && turn !== 3)
    throw new TypeError(
      "render-stream client: picture turn must be 0, 1, 2 or 3",
    );
}

/** The scaled CSS border box in the picture's own orientation, for the hello. */
export function readPictureCssSize(
  canvas: HTMLCanvasElement,
  turn: PictureTurn,
): [number, number] {
  const { width, height } = canvas.getBoundingClientRect();
  const w = Math.round(width);
  const h = Math.round(height);
  return turn % 2 === 0 ? [w, h] : [h, w];
}

/** One axis of `object-position`: a fraction of the free space, or px from the box's start. */
export type PositionAxis = { fraction: number } | { px: number };

/** Where the canvas draws on the page. */
export interface PictureLayout {
  /** The canvas's content box in client CSS px (clipping: the picture shows only inside it). */
  readonly box: Rect;
  /** Clockwise CSS quarter turns about the box's centre (default 0). */
  readonly quarterTurns?: PictureTurn;
  readonly fit: ObjectFit;
  readonly position: readonly [PositionAxis, PositionAxis];
  /** The backing store, in canvas px: the browser picture's natural size. */
  readonly backing: readonly [number, number];
  /** The session's presentation size: the host window's px. */
  readonly presentation: readonly [number, number];
}

const CENTRE: PositionAxis = { fraction: 0.5 };

/** Rotate a rectangle about another rectangle's centre, returning its axis-aligned bounds.
 * A zero-sized rectangle represents a point. */
function turnRect(r: Rect, about: Rect, turns: number): Rect {
  const cx = about.x + about.w / 2;
  const cy = about.y + about.h / 2;
  switch (turns) {
    case 1:
      return { x: cx - (r.y + r.h - cy), y: cy + (r.x - cx), w: r.h, h: r.w };
    case 2:
      return {
        x: cx - (r.x + r.w - cx),
        y: cy - (r.y + r.h - cy),
        w: r.w,
        h: r.h,
      };
    case 3:
      return { x: cx + (r.y - cy), y: cy - (r.x + r.w - cx), w: r.h, h: r.w };
    default:
      return r;
  }
}

function unturnedBox(box: Rect, turns: PictureTurn = 0): Rect {
  if (turns % 2 === 0) return box;
  const offset = (box.w - box.h) / 2;
  return { x: box.x + offset, y: box.y - offset, w: box.h, h: box.w };
}

/** The rect the picture occupies in client CSS px (it may exceed `box` under `cover`). */
export function pictureRect(l: PictureLayout): Rect {
  return turnRect(
    unturnedPictureRect(l, unturnedBox(l.box, l.quarterTurns)),
    l.box,
    l.quarterTurns ?? 0,
  );
}

function unturnedPictureRect(l: PictureLayout, box: Rect): Rect {
  const [bw, bh] = l.backing;
  let w = box.w;
  let h = box.h;
  const contain = Math.min(box.w / bw, box.h / bh);
  const cover = Math.max(box.w / bw, box.h / bh);
  switch (l.fit) {
    case "contain":
      w = bw * contain;
      h = bh * contain;
      break;
    case "cover":
      w = bw * cover;
      h = bh * cover;
      break;
    case "none":
      w = bw;
      h = bh;
      break;
    case "scale-down": {
      const s = Math.min(1, contain);
      w = bw * s;
      h = bh * s;
      break;
    }
    default:
      break;
  }
  const at = (a: PositionAxis, start: number, free: number) =>
    start + ("fraction" in a ? free * a.fraction : a.px);
  return {
    x: at(l.position[0], box.x, box.w - w),
    y: at(l.position[1], box.y, box.h - h),
    w,
    h,
  };
}

/** A client point on the picture, in presentation px; null on a bar, outside the box, or when
 * the layout has no area. */
export function clientToPresentation(
  l: PictureLayout,
  clientX: number,
  clientY: number,
): Point | null {
  const b = unturnedBox(l.box, l.quarterTurns);
  const p = unturnedPictureRect(l, b);
  if (l.quarterTurns) {
    const point = turnRect(
      { x: clientX, y: clientY, w: 0, h: 0 },
      l.box,
      4 - l.quarterTurns,
    );
    clientX = point.x;
    clientY = point.y;
  }
  if (!(p.w > 0 && p.h > 0)) return null;
  if (
    clientX < b.x ||
    clientY < b.y ||
    clientX >= b.x + b.w ||
    clientY >= b.y + b.h
  )
    return null;
  const u = (clientX - p.x) / p.w;
  const v = (clientY - p.y) / p.h;
  if (!(u >= 0 && u < 1 && v >= 0 && v < 1)) return null;
  return { x: u * l.presentation[0], y: v * l.presentation[1] };
}

/** A presentation-space rect on the page, in client CSS px (a DOM overlay anchored to an item;
 * subtract the canvas's `getBoundingClientRect()` for canvas-local px). */
export function presentationToClient(l: PictureLayout, r: Rect): Rect {
  const p = unturnedPictureRect(l, unturnedBox(l.box, l.quarterTurns));
  const sx = p.w / l.presentation[0];
  const sy = p.h / l.presentation[1];
  return turnRect(
    { x: p.x + r.x * sx, y: p.y + r.y * sy, w: r.w * sx, h: r.h * sy },
    l.box,
    l.quarterTurns ?? 0,
  );
}

const KEYWORD: Record<string, number> = {
  left: 0,
  top: 0,
  center: 0.5,
  right: 1,
  bottom: 1,
};

function axis(token: string | undefined): PositionAxis {
  if (token === undefined) return CENTRE;
  const k = KEYWORD[token];
  if (k !== undefined) return { fraction: k };
  const n = Number.parseFloat(token);
  if (!Number.isFinite(n)) return CENTRE;
  return token.endsWith("%") ? { fraction: n / 100 } : { px: n };
}

/** `object-position`'s computed value ("50% 50%", "left top", "10px 20px"): two axes. */
export function parseObjectPosition(
  value: string,
): readonly [PositionAxis, PositionAxis] {
  const t = value.trim().split(/\s+/);
  // A lone keyword names one axis and centres the other.
  if (t.length === 1) {
    const vertical = t[0] === "top" || t[0] === "bottom";
    return vertical ? [CENTRE, axis(t[0])] : [axis(t[0]), CENTRE];
  }
  // "top left" is accepted in either order.
  if (
    (t[0] === "top" || t[0] === "bottom") &&
    (t[1] === "left" || t[1] === "right")
  )
    return [axis(t[1]), axis(t[0])];
  return [axis(t[0]), axis(t[1])];
}

export function parseObjectFit(value: string): ObjectFit {
  return value === "contain" ||
    value === "cover" ||
    value === "none" ||
    value === "scale-down"
    ? value
    : "fill";
}

/** The canvas's picture layout now (a layout read: call from an event handler, not per frame). */
export function readLayout(
  canvas: HTMLCanvasElement,
  presentation: readonly [number, number] | null,
  backing?: [number, number],
  quarterTurns: PictureTurn = 0,
): PictureLayout {
  const r = canvas.getBoundingClientRect();
  const border = { x: r.left, y: r.top, w: r.width, h: r.height };
  const unturned = unturnedBox(border, quarterTurns);
  const cs = getComputedStyle(canvas);
  // CSS transforms scale the rect against the element's own layout size.
  const sx = canvas.offsetWidth > 0 ? unturned.w / canvas.offsetWidth : 1;
  const sy = canvas.offsetHeight > 0 ? unturned.h / canvas.offsetHeight : 1;
  const pl = Number.parseFloat(cs.paddingLeft) || 0;
  const pt = Number.parseFloat(cs.paddingTop) || 0;
  const pr = Number.parseFloat(cs.paddingRight) || 0;
  const pb = Number.parseFloat(cs.paddingBottom) || 0;
  const box: Rect = {
    x: unturned.x + (canvas.clientLeft + pl) * sx,
    y: unturned.y + (canvas.clientTop + pt) * sy,
    w: Math.max(0, canvas.clientWidth - pl - pr) * sx,
    h: Math.max(0, canvas.clientHeight - pt - pb) * sy,
  };
  backing ??= [canvas.width, canvas.height];
  return {
    box: turnRect(box, border, quarterTurns),
    ...(quarterTurns && { quarterTurns }),
    fit: parseObjectFit(cs.objectFit),
    position: parseObjectPosition(cs.objectPosition),
    backing,
    presentation: presentation ?? backing,
  };
}

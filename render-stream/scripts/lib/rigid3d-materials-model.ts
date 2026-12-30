// Picture model of the second rigid3d scene: one plate mesh with a step, shared
// by the objects A and B, one cutout texture of sixteen blocks, and the 2D HUD.
// It is written from the scene's own tables of geometry, colors and states, not
// from the Godot fixture that draws the same scene, so that the two can disagree.
type Point = [number, number];
type Vec3 = [number, number, number];
type Pose = [Vec3, Vec3, Vec3, Vec3]; // Godot basis columns, then origin
type CameraArgument = [number, number, number, number, number, number];
type Rgba = [number, number, number, number];
type Verdict = "pass" | "fail" | "unknown";
interface Picture {
  width: number;
  height: number;
  data: Uint8Array;
  sha256: string;
}

const WIDTH = 640;
const HEIGHT = 360;
const HUD_RECT = [308, 148, 332, 160] as const;
const COLOR_TOLERANCE = 8;
const EDGE_TOLERANCE = 2;
// A renderer may draw the whole 3D picture shifted, this far at most: a color change
// may lie EDGE_TOLERANCE from its edge, and pixel centers alone place it up to half a
// pixel diagonal off.
const PERMITTED_SHIFT = EDGE_TOLERANCE - Math.SQRT1_2;
// The search for such a shift splits no rectangle of shifts with both half sides
// this or less. It accepts what is left of one if its middle explains the picture
// with the content's rounding grown by the larger half side, so that rounding in
// this search fails no right picture. What passes only that way is drawn by a
// permitted shift with a rounding less than 0.00003 px over CENTER_ROUNDING.
const SHIFT_LIMIT = 0.00001;
// How far from a pixel center, in x and y, a renderer may sample that pixel.
const CENTER_ROUNDING = 0.01;

// Camera3D uses YXZ Euler order, with local -Z forward. Angles are in degrees.
function cameraPose(argument: CameraArgument): Pose {
  const [x, y, z, yaw, pitch, roll] = argument;
  const [a, b, c] = [yaw, pitch, roll].map((v) => (v * Math.PI) / 180);
  const rotate = ([vx, vy, vz]: Vec3): Vec3 => {
    const rx = Math.cos(c) * vx - Math.sin(c) * vy;
    const ry = Math.sin(c) * vx + Math.cos(c) * vy;
    const py = Math.cos(b) * ry - Math.sin(b) * vz;
    const pz = Math.sin(b) * ry + Math.cos(b) * vz;
    return [
      Math.cos(a) * rx + Math.sin(a) * pz,
      py,
      -Math.sin(a) * rx + Math.cos(a) * pz,
    ];
  };
  return [rotate([1, 0, 0]), rotate([0, 1, 0]), rotate([0, 0, 1]), [x, y, z]];
}

function dot(a: Vec3, b: Vec3): number {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
function subtract(a: Vec3, b: Vec3): Vec3 {
  return [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
}
function hudContains(x: number, y: number): boolean {
  return (
    x >= HUD_RECT[0] && x < HUD_RECT[2] && y >= HUD_RECT[1] && y < HUD_RECT[3]
  );
}

function clipDepth(polygon: Vec3[], depth: number, near: boolean): Vec3[] {
  const result: Vec3[] = [];
  const inside = (p: Vec3) => (near ? p[2] >= depth : p[2] <= depth);
  for (let i = 0; i < polygon.length; i++) {
    const a = polygon[i];
    const b = polygon[(i + 1) % polygon.length];
    if (inside(a)) result.push(a);
    if (inside(a) !== inside(b)) {
      const t = (depth - a[2]) / (b[2] - a[2]);
      result.push([a[0] + t * (b[0] - a[0]), a[1] + t * (b[1] - a[1]), depth]);
    }
  }
  return result;
}
/** A convex polygon of the world in the picture, cut at the near and far limits. */
function projectPolygon(camera: Pose, corners: readonly Vec3[]): Point[] {
  const polygon = corners.map((corner): Vec3 => {
    const p = subtract(corner, camera[3]);
    return [dot(p, camera[0]), dot(p, camera[1]), -dot(p, camera[2])];
  });
  return clipDepth(clipDepth(polygon, 0.1, true), 20, false).map(
    ([x, y, z]) => [320 + (180 * x) / z, 180 - (180 * y) / z],
  );
}

/**
 * Whether one permitted shift, x and y in pixels, explains a picture. Only the
 * shifts with x in `xs` and y in `ys` are searched, so no other may explain it.
 * `explains` says whether a shift does, with each pixel of the 3D content sampled
 * within `content` of where the shift takes it from. A rectangle of shifts is
 * ruled out with `content` grown by its larger half side. It is accepted when its
 * middle is a permitted shift that explains the picture with a renderer's
 * rounding, or at SHIFT_LIMIT as said there. Every middle lies inside `xs` and
 * `ys`, on neither end.
 */
function someShift(
  xs: [number, number],
  ys: [number, number],
  explains: (dx: number, dy: number, content: number) => boolean,
): boolean {
  const search = (x: number, y: number, w: number, h: number): boolean => {
    const nearest = [
      Math.max(Math.abs(x) - w, 0),
      Math.max(Math.abs(y) - h, 0),
    ];
    if (Math.hypot(...nearest) > PERMITTED_SHIFT) return false;
    const size = Math.max(w, h);
    if (!explains(x, y, size + CENTER_ROUNDING)) return false;
    if (size <= SHIFT_LIMIT) return true;
    if (Math.hypot(x, y) <= PERMITTED_SHIFT && explains(x, y, CENTER_ROUNDING))
      return true;
    const [p, q] = [w / 2, h / 2];
    return [-q, q].some((dy) =>
      [-p, p].some((dx) => search(x + dx, y + dy, p, q)),
    );
  };
  const [[x0, x1], [y0, y1]] = [xs, ys];
  return (
    x0 < x1 &&
    y0 < y1 &&
    search((x0 + x1) / 2, (y0 + y1) / 2, (x1 - x0) / 2, (y1 - y0) / 2)
  );
}

/** A pixel center, and what the 3D content has to draw there. */
type ShiftPixel<T> = readonly [x: number, y: number, shows: T];
/** A place where a picture can have the HUD. */
interface HudPlace<T> {
  /** Whole pixels from the HUD's own place. */
  moved: Point;
  /**
   * The pixels beside the HUD at this place that a shift can change. The search
   * reorders them.
   */
  pixels: ShiftPixel<T>[];
}
/**
 * Whether one permitted shift of the 3D content draws every pixel of one of the
 * places, `content` saying whether the content has what a pixel shows within
 * `half` of a point. The content is rounded pixel by pixel, the moved HUD as a
 * whole, by one offset of up to CENTER_ROUNDING in x and in y. A HUD (kx, ky)
 * whole pixels from its place moved along, by a shift within half a pixel and
 * that rounding of (kx, ky), and only those shifts are searched; one in its
 * place may also have stayed there, under any shift.
 */
function drawnShifted<T>(
  places: readonly HudPlace<T>[],
  content: (shows: T, at: Point, half: number) => boolean,
): boolean {
  const r = CENTER_ROUNDING;
  return places.some(({ moved, pixels }) => {
    const stayed = moved[0] === 0 && moved[1] === 0;
    // The shifts along one axis under which the HUD can be at this place.
    const range = (k: number): [number, number] =>
      stayed
        ? [-PERMITTED_SHIFT, PERMITTED_SHIFT]
        : [
            Math.max(k - 0.5 - r, -PERMITTED_SHIFT),
            Math.min(k + 0.5 + r, PERMITTED_SHIFT),
          ];
    return someShift(range(moved[0]), range(moved[1]), (dx, dy, half) => {
      const failed = pixels.findIndex(
        ([x, y, shows]) => !content(shows, [x - dx, y - dy], half),
      );
      // The pixel that ruled this shift out likely rules out the next one too.
      if (failed > 0) pixels.unshift(...pixels.splice(failed, 1));
      return failed < 0;
    });
  });
}

function matches(data: Uint8Array, index: number, color: Rgba): boolean {
  return color.every(
    (v, i) => Math.abs(v - data[index * 4 + i]) <= COLOR_TOLERANCE,
  );
}

/** "R" is reached from "1" by the host's control. It is no step after "4". */
export type MaterialsState = "0" | "1" | "2" | "3" | "4" | "R";
export type MaterialsObjectName = "A" | "B";
export interface MaterialsObject {
  name: MaterialsObjectName;
  position: Vec3;
  textured: boolean;
  /** The flat color, or the factor on the texture color. */
  color: Rgba;
}
/** A panel of the plate, facing +Z, from y -PLATE_HALF to PLATE_HALF. */
export interface MaterialsPanel {
  left: number;
  right: number;
  z: number;
}
/** Everything that a picture of one state shows. */
export interface MaterialsScene {
  hud: Rgba;
  objects: readonly MaterialsObject[];
  panels: readonly MaterialsPanel[];
  /** Blocks by row from the top, then column. Alpha 0 is a hole. */
  texture: readonly (readonly Rgba[])[];
}

const rgb = (r: number, g: number, b: number): Rgba => [r, g, b, 255];
const HOLE: Rgba = [255, 0, 255, 0];
const BLACK = rgb(0, 0, 0);
const RED = rgb(255, 0, 0);
const BLUE = rgb(0, 0, 255);
const CYAN = rgb(0, 255, 255);
const WHITE = rgb(255, 255, 255);

const PANELS: readonly MaterialsPanel[] = [
  { left: -1.5, right: 0, z: 0 },
  { left: 0, right: 1.5, z: 0.5 },
];
const TEXTURE: readonly (readonly Rgba[])[] = [
  [rgb(255, 128, 0), rgb(0, 255, 0), rgb(128, 0, 255), rgb(255, 255, 0)],
  [rgb(0, 128, 255), rgb(255, 0, 128), HOLE, rgb(255, 255, 255)],
  [rgb(128, 255, 0), rgb(255, 0, 255), rgb(0, 255, 128), rgb(192, 192, 192)],
  [HOLE, rgb(0, 0, 255), rgb(255, 64, 64), rgb(64, 64, 255)],
];
const TEXTURE_SIZE = 64;
const BLOCK_SIZE = 16;
/** Half the plate's width and height; the texture spans both. */
const PLATE_HALF = 1.5;

type Surface = readonly [textured: boolean, color: Rgba];
const STATES: Record<
  MaterialsState,
  { a: Surface | null; b: Surface; hud: Rgba }
> = {
  "0": { a: [false, RED], b: [false, BLUE], hud: rgb(0, 255, 0) },
  "1": { a: [true, WHITE], b: [false, BLUE], hud: rgb(255, 255, 0) },
  "2": { a: [true, WHITE], b: [true, CYAN], hud: CYAN },
  "3": { a: null, b: [true, CYAN], hud: WHITE },
  "4": { a: null, b: [false, BLUE], hud: rgb(255, 0, 255) },
  R: { a: [false, RED], b: [false, BLUE], hud: rgb(255, 128, 0) },
};

export function materialsScene(state: MaterialsState): MaterialsScene {
  const { a, b, hud } = STATES[state];
  const object = (
    name: MaterialsObjectName,
    position: Vec3,
    [textured, color]: Surface,
  ): MaterialsObject => ({ name, position, textured, color });
  return {
    hud,
    objects: [
      ...(a ? [object("A", [0, 0, -3], a)] : []),
      object("B", [2, 0, -5], b),
    ],
    panels: PANELS,
    texture: TEXTURE,
  };
}

interface Sample {
  color: Rgba;
  /**
   * "hud", "background", "A flat", "A col 2 row 0" or "A hole col 2 row 1".
   * What is seen through a hole belongs to that hole's region.
   */
  region: string;
  /** The object whose surface gives the color. */
  drawn?: MaterialsObjectName;
}

/** A texel's color times an object's factor. */
const shade = (texel: Rgba, factor: Rgba) =>
  texel.map((value, i) => Math.round((value * factor[i]) / 255)) as Rgba;

/** The color at a point of the picture, seen along the camera ray through it. */
function sample(
  scene: MaterialsScene,
  camera: Pose,
  x: number,
  y: number,
): Sample {
  if (hudContains(x, y)) return { color: scene.hud, region: "hud" };
  const [right, up, back, origin] = camera;
  const sx = (x - 320) / 180;
  const sy = (180 - y) / 180;
  const [dx, dy, dz] = [0, 1, 2].map(
    (i) => right[i] * sx + up[i] * sy - back[i],
  );
  // The panels face +Z and are culled from behind.
  const hits: { t: number; object: MaterialsObject; u: number; v: number }[] =
    [];
  if (dz < 0)
    for (const object of scene.objects)
      for (const panel of scene.panels) {
        // t is the view depth, between the near plane 0.1 and the far plane 20.
        const t = (object.position[2] + panel.z - origin[2]) / dz;
        if (t < 0.1 || t > 20) continue;
        const px = origin[0] + dx * t - object.position[0];
        const py = origin[1] + dy * t - object.position[1];
        if (px < panel.left || px > panel.right || Math.abs(py) > PLATE_HALF)
          continue;
        const side = 2 * PLATE_HALF;
        hits.push({
          t,
          object,
          u: (px + PLATE_HALF) / side,
          v: (PLATE_HALF - py) / side,
        });
      }
  hits.sort((a, b) => a.t - b.t);
  let hole: string | undefined;
  for (const { object, u, v } of hits) {
    const { name } = object;
    if (!object.textured)
      return {
        color: object.color,
        region: hole ?? `${name} flat`,
        drawn: name,
      };
    // Nearest texel, clamped, U to the right and V down from the top left.
    const [column, row] = [u, v].map((value) =>
      Math.floor(
        Math.min(
          TEXTURE_SIZE - 1,
          Math.max(0, Math.floor(value * TEXTURE_SIZE)),
        ) / BLOCK_SIZE,
      ),
    );
    const texel = scene.texture[row][column];
    if (texel[3] < 128) {
      hole ??= `${name} hole col ${column} row ${row}`;
      continue;
    }
    return {
      color: shade(texel, object.color),
      region: hole ?? `${name} col ${column} row ${row}`,
      drawn: name,
    };
  }
  return { color: BLACK, region: hole ?? "background" };
}

export interface MaterialsDrawing {
  /** RGBA, row by row. */
  pixels: Uint8Array;
  /** The region names, and for each pixel its index in them. */
  names: string[];
  regions: Uint8Array;
  /** For each pixel, the object whose surface gives the color. */
  drawn: (MaterialsObjectName | undefined)[];
}

export function drawMaterials(
  scene: MaterialsScene,
  camera: CameraArgument = [0, 0, 0, 0, 0, 0],
): MaterialsDrawing {
  const pose = cameraPose(camera);
  const pixels = new Uint8Array(WIDTH * HEIGHT * 4);
  const regions = new Uint8Array(WIDTH * HEIGHT);
  const drawn: MaterialsDrawing["drawn"] = [];
  const names: string[] = [];
  for (let i = 0; i < regions.length; i++) {
    const at = sample(
      scene,
      pose,
      (i % WIDTH) + 0.5,
      Math.floor(i / WIDTH) + 0.5,
    );
    let region = names.indexOf(at.region);
    if (region < 0) region = names.push(at.region) - 1;
    regions[i] = region;
    pixels.set(at.color, i * 4);
    drawn.push(at.drawn);
  }
  return { pixels, names, regions, drawn };
}

/**
 * A pixel counts when all pixels up to this far from it have its color and,
 * unless the HUD covers it at every place a permitted shift can move it to, when
 * the 3D content can also have only that color there under every permitted
 * shift. A shift can bring content in at the picture's border, open a gap between
 * two panels, or uncover the HUD's outermost pixels over content that the pixels
 * around do not show. A pixel that does not count is still judged by the edge
 * rule.
 */
const REACH = 2;
const LIMIT_PIXELS = 100;

/**
 * The places, in whole pixels, that a permitted shift can move the HUD to, its
 * own first.
 */
const HUD_PLACES: readonly Point[] = [0, -1, 1].flatMap((ky) =>
  [0, -1, 1].map((kx): Point => [kx, ky]),
);
/** Whether the HUD at a place covers a pixel. */
const hudCovers = (i: number, [kx, ky]: Point) =>
  hudContains((i % WIDTH) + 0.5 - kx, Math.floor(i / WIDTH) + 0.5 - ky);

export interface MaterialsModel extends MaterialsDrawing {
  scene: MaterialsScene;
  camera: Pose;
  /** What the 3D content can show, for the count and the edge rule. */
  content: Content;
  /** 1 where the pixel counts. */
  counted: Uint8Array;
  /** Counted pixels of each region that has any pixel at all. */
  countedPerRegion: Record<string, number>;
  /** Set when this view cannot tell a good picture from an empty one. */
  unknown?: string;
}

export function materialsModel(
  state: MaterialsState,
  camera?: CameraArgument,
): MaterialsModel {
  const scene = materialsScene(state);
  const pose = cameraPose(camera ?? [0, 0, 0, 0, 0, 0]);
  const drawing = drawMaterials(scene, camera);
  const content = materialsContent(scene, pose);
  const colors = new Uint32Array(drawing.pixels.buffer);
  const counted = new Uint8Array(colors.length);
  const perRegion = drawing.names.map(() => 0);
  const seen = new Set<MaterialsObjectName>();
  for (let y = 0; y < HEIGHT; y++)
    for (let x = 0; x < WIDTH; x++) {
      const i = y * WIDTH + x;
      let same = true;
      // Pixels outside the picture do not matter.
      for (
        let ny = Math.max(0, y - REACH);
        same && ny <= Math.min(HEIGHT - 1, y + REACH);
        ny++
      )
        for (
          let nx = Math.max(0, x - REACH);
          same && nx <= Math.min(WIDTH - 1, x + REACH);
          nx++
        )
          same = colors[ny * WIDTH + nx] === colors[i];
      if (!same) continue;
      // Where the content can be drawn, it has to have this color and no other.
      const only = content.alike[i];
      if (
        !HUD_PLACES.every((place) => hudCovers(i, place)) &&
        !(only && matches(drawing.pixels, i, only))
      )
        continue;
      counted[i] = 1;
      perRegion[drawing.regions[i]]++;
      const object = drawing.drawn[i];
      if (object) seen.add(object);
    }
  const countedPerRegion = Object.fromEntries(
    drawing.names.map((name, i) => [name, perRegion[i]]),
  );
  const hud = countedPerRegion.hud ?? 0;
  const unseen = scene.objects.find((object) => !seen.has(object.name));
  // A block, hole or flat area that is drawn and barely counted could be wrong
  // unnoticed. State 2 hides B's column 2.
  const thin = drawing.names.find(
    (name) =>
      name !== "background" &&
      !(state === "2" && /^B (hole )?col 2 /.test(name)) &&
      countedPerRegion[name] < LIMIT_PIXELS,
  );
  const unknown =
    hud < LIMIT_PIXELS
      ? `the model counts ${hud} HUD pixels, under ${LIMIT_PIXELS}`
      : unseen
        ? `the model counts no pixel of ${unseen.name}`
        : thin
          ? `the model counts ${countedPerRegion[thin]} pixels of ${thin}, under ${LIMIT_PIXELS}`
          : undefined;
  return {
    ...drawing,
    scene,
    camera: pose,
    content,
    counted,
    countedPerRegion,
    unknown,
  };
}

// The edge rule. Counted pixels leave out every edge, so beside them one
// permitted shift of the 3D content has to draw the whole picture. The content
// is asked in the picture, where panel sides and block borders are straight
// lines.

/** A convex polygon of the picture: its box, and its sides as n·p <= c. */
interface Shape {
  box: readonly [number, number, number, number];
  sides: readonly (readonly [nx: number, ny: number, c: number])[];
}
function shape(corners: readonly Point[]): Shape | undefined {
  const sides = corners.map((a, i) => [a, corners[(i + 1) % corners.length]]);
  // Twice the signed area says which way round the corners go.
  const turn = Math.sign(
    sides.reduce((sum, [a, b]) => sum + a[0] * b[1] - a[1] * b[0], 0),
  );
  if (!turn) return undefined;
  const xs = corners.map(([x]) => x);
  const ys = corners.map(([, y]) => y);
  return {
    box: [Math.min(...xs), Math.min(...ys), Math.max(...xs), Math.max(...ys)],
    sides: sides.flatMap(([a, b]) => {
      const [nx, ny] = [(b[1] - a[1]) * turn, (a[0] - b[0]) * turn];
      const length = Math.hypot(nx, ny);
      return length < 1e-9
        ? []
        : [
            [
              nx / length,
              ny / length,
              (nx * a[0] + ny * a[1]) / length,
            ] as const,
          ];
    }),
  };
}
/** Whether the square of a half side around a point meets the polygon. */
function touches(
  { box, sides }: Shape,
  x: number,
  y: number,
  half: number,
): boolean {
  if (
    x + half < box[0] ||
    y + half < box[1] ||
    x - half > box[2] ||
    y - half > box[3]
  )
    return false;
  for (const [nx, ny, c] of sides)
    if (nx * x + ny * y - half * (Math.abs(nx) + Math.abs(ny)) > c)
      return false;
  return true;
}
/** Whether the square lies wholly inside the polygon. */
function holds({ sides }: Shape, x: number, y: number, half: number): boolean {
  for (const [nx, ny, c] of sides)
    if (nx * x + ny * y + half * (Math.abs(nx) + Math.abs(ny)) > c)
      return false;
  return true;
}

interface ContentPanel {
  outline: Shape;
  /** Its flat area or texture blocks. A block without a color is a hole. */
  parts: { area: Shape; color?: Rgba }[];
}
/** The panels that show their front, from the nearest plane to the farthest. */
function contentPanels(scene: MaterialsScene, camera: Pose): ContentPanel[] {
  const blocks = TEXTURE_SIZE / BLOCK_SIZE;
  const block = (2 * PLATE_HALF) / blocks;
  return scene.objects
    .flatMap((object) =>
      scene.panels.map((panel) => ({
        object,
        panel,
        z: object.position[2] + panel.z,
      })),
    )
    .sort((a, b) => b.z - a.z)
    .flatMap(({ object, panel, z }) => {
      // All planes face +Z, so this order and the culling hold for every ray.
      if (camera[3][2] <= z) return [];
      const [x, y] = object.position;
      const rectangle = (
        left: number,
        right: number,
        bottom: number,
        top: number,
      ) =>
        shape(
          projectPolygon(camera, [
            [x + left, y + bottom, z],
            [x + right, y + bottom, z],
            [x + right, y + top, z],
            [x + left, y + top, z],
          ]),
        );
      const outline = rectangle(
        panel.left,
        panel.right,
        -PLATE_HALF,
        PLATE_HALF,
      );
      if (!outline) return [];
      if (!object.textured)
        return [{ outline, parts: [{ area: outline, color: object.color }] }];
      const parts: ContentPanel["parts"] = [];
      for (let row = 0; row < blocks; row++)
        for (let column = 0; column < blocks; column++) {
          const left = Math.max(panel.left, column * block - PLATE_HALF);
          const right = Math.min(
            panel.right,
            (column + 1) * block - PLATE_HALF,
          );
          if (right <= left) continue;
          const top = PLATE_HALF - row * block;
          const area = rectangle(left, right, top - block, top);
          if (!area) continue;
          const texel = scene.texture[row][column];
          parts.push({
            area,
            color: texel[3] < 128 ? undefined : shade(texel, object.color),
          });
        }
      return [{ outline, parts }];
    });
}
/** A convex polygon's part with n·p <= c. */
function cut(
  polygon: readonly Point[],
  nx: number,
  ny: number,
  c: number,
): Point[] {
  const beyond = polygon.map(([x, y]) => nx * x + ny * y - c);
  return polygon.flatMap((a, i) => {
    const b = polygon[(i + 1) % polygon.length];
    const [p, q] = [beyond[i], beyond[(i + 1) % polygon.length]];
    const kept = p <= 0 ? [a] : [];
    if (p <= 0 === q <= 0) return kept;
    const t = p / (p - q);
    return [
      ...kept,
      [a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t] as Point,
    ];
  });
}
/** Twice a polygon's area, under which it is what rounding left of nothing. */
const SLIVER = 1e-9;
/** The parts of a convex polygon outside another, as convex polygons. */
function outside(polygon: Point[], { sides }: Shape): Point[][] {
  const pieces: Point[][] = [];
  let rest = polygon;
  for (const [nx, ny, c] of sides) {
    const piece = cut(rest, -nx, -ny, -c);
    const area = piece.reduce((sum, a, i) => {
      const b = piece[(i + 1) % piece.length];
      return sum + a[0] * b[1] - a[1] * b[0];
    }, 0);
    if (Math.abs(area) > SLIVER) pieces.push(piece);
    rest = cut(rest, nx, ny, c);
  }
  return pieces;
}
/**
 * Whether the 3D content can have a wanted color within a square. This is a
 * superset of what the square sees: every part counted reaches into the square,
 * though a nearer one may hide it there, which is allowed because the last step
 * of the search asks within CENTER_ROUNDING. The walk ends where the nearer
 * panels together cover the square, and the background counts only where they do
 * not.
 */
function contentHas(
  panels: readonly ContentPanel[],
  [x, y]: Point,
  half: number,
  wanted: (color: Rgba) => boolean,
): boolean {
  // What no panel so far covers, once one covers only some of the square.
  let bare: Point[][] | undefined;
  for (const { outline, parts } of panels) {
    if (!touches(outline, x, y, half)) continue;
    let hole = false;
    for (const { area, color } of parts) {
      if (!touches(area, x, y, half)) continue;
      if (!color) hole = true;
      else if (wanted(color)) return true;
    }
    if (!hole && holds(outline, x, y, half)) return false;
    bare ??= [
      [
        [x - half, y - half],
        [x + half, y - half],
        [x + half, y + half],
        [x - half, y + half],
      ],
    ];
    for (const { area, color } of parts)
      if (color && touches(area, x, y, half))
        bare = bare.flatMap((piece) => outside(piece, area));
    if (!bare.length) return false;
  }
  return wanted(BLACK);
}

interface Content {
  panels: ContentPanel[];
  /** Each pixel's one color under every shift, where it has only one. */
  alike: (Rgba | undefined)[];
  /** The other pixels. */
  mixed: number[];
}
function materialsContent(scene: MaterialsScene, camera: Pose): Content {
  const panels = contentPanels(scene, camera);
  // No shift that the search accepts samples farther from a pixel center.
  const reach = PERMITTED_SHIFT + 2 * CENTER_ROUNDING;
  const alike: Content["alike"] = [];
  const mixed: number[] = [];
  for (let i = 0; i < WIDTH * HEIGHT; i++) {
    let first: Rgba | undefined;
    const second = contentHas(
      panels,
      [(i % WIDTH) + 0.5, Math.floor(i / WIDTH) + 0.5],
      reach,
      (color) => {
        first ??= color;
        return color.some((v, n) => v !== first?.[n]);
      },
    );
    alike.push(second ? undefined : first);
    if (second) mixed.push(i);
  }
  return { panels, alike, mixed };
}

/**
 * Whether one permitted shift draws the whole picture: the 3D content moved as
 * one, and the HUD left in place or moved along. The content can have the HUD's
 * color, so every whole-pixel place that a permitted shift can move the HUD to
 * is tried if it is all of that color. Every pixel outside that rectangle, one
 * of the HUD's color too, has to be drawn by the content.
 */
function drawnByOneShift(data: Uint8Array, model: MaterialsModel): boolean {
  const { panels, alike, mixed } = model.content;
  // Every shift draws these alike, so one that differs has to lie under the HUD.
  const off: number[] = [];
  alike.forEach((color, i) => {
    if (color && !matches(data, i, color)) off.push(i);
  });
  const [left, top, right, bottom] = HUD_RECT;
  const places: HudPlace<number>[] = [];
  for (const place of HUD_PLACES) {
    const [kx, ky] = place;
    const covers = (i: number) => hudCovers(i, place);
    let own = true;
    for (let y = top + ky; own && y < bottom + ky; y++)
      for (let x = left + kx; own && x < right + kx; x++)
        own = matches(data, y * WIDTH + x, model.scene.hud);
    if (!own || !off.every(covers)) continue;
    places.push({
      moved: place,
      pixels: mixed
        .filter((i) => !covers(i))
        .map((i) => [(i % WIDTH) + 0.5, Math.floor(i / WIDTH) + 0.5, i]),
    });
  }
  return drawnShifted(places, (i, at, half) =>
    contentHas(panels, at, half, (color) => matches(data, i, color)),
  );
}

export interface MaterialsScore {
  verdict: Verdict;
  reason?: string;
  /** The picture has another size, which no region can be judged by. */
  wrongSize?: boolean;
  /** Counted pixels that do not match, in total and in each region. */
  differing: number;
  regions: Record<string, { counted: number; differing: number }>;
}

export function scoreMaterials(
  picture: Picture,
  model: MaterialsModel,
): MaterialsScore {
  const regions: MaterialsScore["regions"] = Object.fromEntries(
    Object.entries(model.countedPerRegion).map(([name, counted]) => [
      name,
      { counted, differing: 0 },
    ]),
  );
  if (
    picture.width !== WIDTH ||
    picture.height !== HEIGHT ||
    picture.data.length !== model.pixels.length
  )
    return {
      verdict: "fail",
      reason: `expected ${WIDTH}x${HEIGHT} RGBA, got ${picture.width}x${picture.height}`,
      wrongSize: true,
      differing: 0,
      regions,
    };
  let differing = 0;
  for (let i = 0; i < model.counted.length; i++) {
    if (!model.counted[i]) continue;
    const color = model.pixels.subarray(i * 4, i * 4 + 4);
    if (matches(picture.data, i, [...color] as Rgba)) continue;
    differing++;
    regions[model.names[model.regions[i]]].differing++;
  }
  if (differing) {
    const list = Object.entries(regions)
      .filter(([, region]) => region.differing)
      .map(([name, region]) => `${name} ${region.differing}`);
    return {
      verdict: "fail",
      reason: `${differing} counted pixels differ: ${list.join(", ")}`,
      differing,
      regions,
    };
  }
  // A fault of the whole picture, of no region. It beats a view that shows too
  // little.
  if (!drawnByOneShift(picture.data, model))
    return {
      verdict: "fail",
      reason:
        "the counted pixels agree, yet no permitted shift of the 3D content draws the whole picture",
      differing,
      regions,
    };
  return model.unknown
    ? { verdict: "unknown", reason: model.unknown, differing, regions }
    : { verdict: "pass", differing, regions };
}

/** The four clicks of the scene, in order, from state "0" on. */
export const MATERIALS_CLICK_POINTS: readonly Point[] = [
  [290, 200],
  [350, 145],
  [405, 215],
  [350, 145],
];
const HUD_POINT: Point = [320, 154];

/**
 * The driver's gate before and after a click: the four click points and the HUD
 * show the state, at the default camera. It needs no host transcript.
 */
export function materialsClickPictureMatches(
  picture: Picture,
  state: MaterialsState,
): boolean {
  if (
    picture.width !== WIDTH ||
    picture.height !== HEIGHT ||
    picture.data.length !== WIDTH * HEIGHT * 4
  )
    return false;
  const scene = materialsScene(state);
  const camera = cameraPose([0, 0, 0, 0, 0, 0]);
  return [...MATERIALS_CLICK_POINTS, HUD_POINT].every(([x, y]) =>
    matches(
      picture.data,
      y * WIDTH + x,
      sample(scene, camera, x + 0.5, y + 0.5).color,
    ),
  );
}

/**
 * The `world3d` pixel cases with their hand model.
 *
 * The scene is one right triangle, neither symmetric nor centred, turned a quarter about Z and
 * seen by a moved camera, so that its corners land at (250, 157.5), (205, 157.5) and (250, 67.5).
 * Its cutout texture shows that U runs right and V down, and that a texel times the colour is
 * written. The white one shows the colour alone.
 */

import {
  buildDamageCases,
  type ItemsCase,
  quad,
  type TargetFormat,
} from "./canvas-items-cases";

export const WIDTH = 320;
export const HEIGHT = 180;

export interface World {
  /** Pose (basis rows, origin), vertical FOV, near, far. */
  camera: number[];
  /** `values` is pose and colour; `mesh` and `texture` are positions among the handles made. */
  objects: {
    values: number[];
    mesh: number;
    texture?: number;
    cutout: boolean;
  }[];
}

export interface Frame {
  /** Whether the 2D list holds the square. */
  square: boolean;
  /** A 2D list of the frame's own, in place of that. */
  list?: ItemsCase;
  /** Depth tables of the 2D list, which the frame must use. */
  depth?: { tiles: number[]; draws: number[] };
  /** Both pictures equal those of this shot, byte for byte. */
  sameAs?: number;
  /** The canvas is judged by the materials model, state 2. */
  materials?: boolean;
  world?: World;
  /** What a drawn frame shows of the world: one of the textures' colours, or nothing. */
  shows?: keyof typeof TEXELS | "clear";
  /** Or the message of a refused frame, which leaves what was shown before it. */
  refused?: string;
  /** Damage redraw is on and this frame must be a full one, for that reason. */
  full?: boolean;
}

export type Op =
  | { mesh: [positions: number[], uvs: number[], indices: number[]] }
  | { texture: [side: number, rgba: number[]] }
  /** Free the handle made at this position. */
  | { free: number }
  | { damage: boolean }
  /** Lose and restore the context. */
  | "lose"
  | Frame;

export interface WorldCase {
  name: string;
  format: TargetFormat;
  godot: boolean;
  ops: Op[];
}

const MESH: Op = {
  mesh: [
    [0, 0, 1.5, 0, 1, 1.5, 2, 0, 1.5],
    [0, 1, 0, 0, 1, 1],
    [0, 1, 2],
  ],
};
// Top row, then bottom row; the bottom left texel is a hole.
const CUTOUT: Op = {
  texture: [
    2,
    [255, 128, 0, 255, 255, 255, 255, 255, 0, 255, 255, 0, 128, 255, 192, 255],
  ],
};
const WHITE: Op = { texture: [1, [255, 255, 255, 255]] };

function triangle(mesh: number, texture: number): World {
  const values = [0, -1, 0, 1, 0, 0, 0, 0, 1, 2.5, -1.25, -2.5, 1, 0.5, 0.5];
  return {
    // The mesh's Z offset makes 32-bit clip Z round past far, the plane's own distance.
    camera: [1, 0, 0, 0, 1, 0, 0, 0, 1, 0.5, 0.25, 1, 90, 0.1, 2],
    objects: [{ values, mesh, texture, cutout: true }],
  };
}

// The world alone, then under the square, then the square without it.
const TRIANGLE: Op[] = [
  MESH,
  CUTOUT,
  { square: false, world: triangle(0, 1), shows: "cutout" },
  { square: true, world: triangle(0, 1), shows: "cutout" },
  { square: true, shows: "clear" },
];
// Handles count from 1 and are not reused: the ones from before the loss stay unknown.
const LOST_CONTEXT: Op[] = [
  MESH,
  CUTOUT,
  { square: false, world: triangle(0, 1), shows: "cutout" },
  "lose",
  { square: false, world: triangle(0, 1), refused: "unknown mesh 1" },
  MESH,
  CUTOUT,
  { square: false, world: triangle(2, 3), shows: "cutout" },
  { square: true, world: triangle(0, 1), refused: "unknown mesh 1" },
];
// Free and replace; every refused frame carries the square, which must not show.
const REPLACE_AND_REFUSE: Op[] = [
  MESH,
  CUTOUT,
  { square: false, world: triangle(0, 1), shows: "cutout" },
  { free: 1 },
  WHITE,
  { square: false, world: triangle(0, 2), shows: "white" },
  { square: true, world: triangle(0, 1), refused: "unknown texture 2" },
  { free: 0 },
  { square: true, world: triangle(0, 2), refused: "unknown mesh 1" },
  MESH,
  { square: false, world: triangle(3, 2), shows: "white" },
  { damage: true },
  { square: true, world: triangle(3, 2), refused: "damage" },
  { square: true, shows: "clear", full: true },
];

// The cutout triangle at half the white one's distance and size, so both have one outline: it hides
// the white one except through its hole, whichever is drawn first.
function overlap(): Op[] {
  const world = triangle(0, 1);
  const [white, cutout] = [...world.objects, ...triangle(0, 2).objects];
  const pose = [0, -0.5, 0, 0.5, 0, 0, 0, 0, 0.5, 1.5, -0.5, -0.75];
  const front = { ...cutout, values: [...pose, 1, 0.5, 0.5] };
  const frame = { square: false, shows: "overlap" } as const;
  return [
    MESH,
    WHITE,
    CUTOUT,
    { ...frame, world: { ...world, objects: [white, front] } },
    { ...frame, world: { ...world, objects: [front, white] }, sameAs: 0 },
  ];
}

// 2D with depth tables, a world, the same 2D again: the pass leaves nothing that changes it.
function depthAroundWorld(): Op[] {
  const found = buildDamageCases().find((c) => c.name === "damage-depth");
  if (!found?.depth) throw new Error("no damage-depth case");
  // One size, format and alpha for every frame, so that the root target stays.
  const size = { width: WIDTH, height: HEIGHT, opaque: true };
  const flat = {
    square: false,
    list: { ...found, ...size },
    depth: found.depth,
  };
  const [, , world] = TRIANGLE;
  return [MESH, CUTOUT, flat, world, { ...flat, sameAs: 0 }];
}

export const CASES: WorldCase[] = [
  ...(["rgb10a2", "rgba8"] as const).flatMap((format) =>
    [false, true].map((godot) => ({
      name: `triangle-${format}${godot ? "-godot" : ""}`,
      format,
      godot,
      ops: TRIANGLE,
    })),
  ),
  { name: "lost-context", format: "rgb10a2", godot: true, ops: LOST_CONTEXT },
  { name: "replace", format: "rgb10a2", godot: true, ops: REPLACE_AND_REFUSE },
  { name: "overlap", format: "rgb10a2", godot: true, ops: overlap() },
  { name: "depth", format: "rgba8", godot: true, ops: depthAroundWorld() },
];

type Rgb = readonly [number, number, number];
/** A solid 2D square over the triangle's upper right edge. */
const SQUARE = { x: 240, y: 100, side: 20, rgb: [0, 255, 255] as Rgb };
/** Not black, so that the world's black is seen to replace it. */
const CLEAR: Rgb = [255, 0, 255];
/** The object's colour times each texel, top row first; a hole shows the world's black. */
const TEXELS: Record<"cutout" | "white" | "overlap", readonly Rgb[]> = {
  cutout: [
    [255, 64, 0],
    [255, 128, 128],
    [0, 0, 0],
    [128, 128, 96],
  ],
  white: Array<Rgb>(4).fill([255, 128, 128]),
  // The white object's colour in the hole.
  overlap: [
    [255, 64, 0],
    [255, 128, 128],
    [255, 128, 128],
    [128, 128, 96],
  ],
};

export function list(format: TargetFormat, square: boolean): ItemsCase {
  const color = [0, 1, 1, 1] as const;
  const { x, y, side } = SQUARE;
  return {
    name: "world",
    width: WIDTH,
    height: HEIGHT,
    format,
    clear: [1, 0, 1, 1],
    opaque: true,
    textures: [],
    meshes: square
      ? [quad(x, y, side, side, { colors: [color, color, color, color] })]
      : [],
    frames: [
      square ? [{ xform: [1, 0, 0, 1, 0, 0], modulate: [1, 1, 1, 1] }] : [],
    ],
  };
}

/** What a drawn frame shows at the point `(x, y)`, from the top left. */
export function model({ square, shows }: Frame, x: number, y: number): Rgb {
  const { x: left, y: top, side, rgb } = SQUARE;
  if (square && x >= left && x < left + side && y >= top && y < top + side)
    return rgb;
  if (shows === undefined || shows === "clear") return CLEAR;
  // The plane is 2 from the camera: 45 pixels a unit.
  const worldX = (x - WIDTH / 2) / 45 + 0.5;
  const worldY = (HEIGHT / 2 - y) / 45 + 0.25;
  const [right, up] = [worldY + 1.25, 2.5 - worldX];
  if (right < 0 || up < 0 || right / 2 + up > 1) return [0, 0, 0];
  const [column, row] = [right / 2 < 0.5 ? 0 : 1, 1 - up < 0.5 ? 0 : 1];
  return TEXELS[shows][row * 2 + column];
}

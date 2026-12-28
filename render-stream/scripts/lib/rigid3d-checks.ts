import { createHash } from "node:crypto";
import { lstat, readdir, readFile, writeFile } from "node:fs/promises";
import {
  basename,
  dirname,
  isAbsolute,
  join,
  relative,
  resolve,
} from "node:path";
import { pathToFileURL } from "node:url";
import { isDeepStrictEqual } from "node:util";
import { decodePngRgba } from "./gate-minus1-checks";
import {
  amended,
  type GuardRecords,
  guardTranscript,
  Judgment,
  journalTable,
  known,
  type Table,
} from "./rigid3d-records";

export type Point = [number, number];
export type Vec3 = [number, number, number];
export type Pose = [Vec3, Vec3, Vec3, Vec3]; // Godot basis columns, then origin
export type CameraArgument = [number, number, number, number, number, number];
export type Rgba = [number, number, number, number];
export type InputKind = "hello" | "move" | "down" | "up" | "bye";
export type AckStage = "received" | "applied" | "submitted";
export type Verdict = "pass" | "fail" | "unknown";
export type Leg =
  | "direct"
  | "live"
  | "local-reference"
  | "no-send"
  | "delay"
  | "fault-none"
  | "fault-submit"
  | "fault-draw"
  | "fault-malformed"
  | "fault-disconnect"
  | "invalid-camera"
  | "invalid-geometry"
  | "late-ack-close"
  | "late-ack-end"
  | "center-stuck"
  | "pose"
  | "unarmed-peer"
  | "retire"
  | "late-join";

export interface PictureRef {
  run: string;
  generation: number;
  stream_id: string;
  seq: number;
}

export interface MeshPose {
  color: 1 | 2;
  pose: Pose;
}
/** What the world of every scene holds, and the judge itself reads. */
export interface SceneWorld {
  camera: Pose;
  hud: Rgba;
}
export interface WorldValues extends SceneWorld {
  front: Pose | null;
  rear: Pose;
}

interface MeshGeometry {
  surface_count?: number;
  primitive?: number;
  vertices?: Vec3[];
  indices?: number[];
}

/** Host callback order is given by ordinal; source_ordinal counts each track signal separately. */
export interface HostRecord {
  event: string;
  ordinal: number;
  process_frame: number;
  physics_frame: number;
  us: number;
  binary_version?: string;
  pose?: CameraArgument;
  options?: { prelude?: boolean; local_input?: boolean };
  supports_parameters_only?: boolean;
  capture_sample?: boolean;
  capture_selected?: boolean;
  capture_refused?: boolean;
  set_rigid3d_view?: boolean;
  shader_mode?: string;
  capture_frames?: boolean;
  version?: number;
  cause?: string;
  camera?: Pose | null;
  front?: Pose | null;
  rear?: Pose | null;
  front_mesh?: MeshGeometry | null;
  rear_mesh?: MeshGeometry | null;
  adapter_reason?: string;
  hud?: Rgba;
  adapter_result?: boolean;
  reason?: string;
  session_id?: string;
  frame?: number;
  connection?: number;
  stream_id?: string;
  seq?: number;
  source?: number;
  source_ordinal?: number;
  kind?: InputKind;
  epoch?: number;
  bytes?: number;
  result?: string;
  position?: Point;
  button?: number;
  pressed?: boolean;
  recipient?: string;
  transition?: number | "none" | null;
  path?: string;
  // Closure evidence after the release and flush, including an actual post-draw.
  neutral?: boolean;
  release_seen?: boolean;
  flushed?: boolean;
  deferred?: boolean;
  post_draw?: boolean;
  ok?: boolean;
}

/** Exact receiver observer fields. end_offset is added by the JSONL reader, in UTF-8 bytes. */
export interface ReceiverRecord {
  event: string;
  run: string;
  ordinal: number;
  process_frame: number;
  observer_us: number;
  end_offset?: number;
  generation?: number;
  session_id?: string;
  stream_id?: string;
  seq?: number;
  frame?: number;
  encoding?: string;
  record_sha256?: string;
  viewport?: Point;
  camera?: Pose;
  meshes?: MeshPose[];
  /** The objects of a scene that names more than a pose; the scene types it. */
  objects?: unknown;
  png?: string;
  stage?: AckStage;
  sent_us?: number;
  reason?: string;
  failed_seq?: number;
  next_seq?: number;
  parameters_only?: boolean;
  reject_resource_redirects?: boolean;
  replay_control?: string;
  packets?: number;
  open?: boolean;
  entered_us?: number;
  returned_us?: number;
  detail?: string;
  socket_state?: number;
  buffered?: number;
  buffered_before?: number;
  buffered_after?: number;
  deadline_us?: number;
  queued_us?: number;
  filler_frames?: number;
  filler_wire_bytes?: number;
}

/** The driver records a journal offset for every payload, including hello and bye. */
export interface DriverRecord {
  event: string;
  ordinal: number;
  run?: string;
  seq?: number;
  epoch?: number;
  kind?: InputKind;
  position?: Point;
  step?: number; // zero-based picture/gesture index
  ready?: PictureRef;
  journal_offset?: number;
  png_sha256?: string;
  verdict?: Verdict;
  reason?: string;
  count?: number;
}

/** One capture tap file per connection, keyed by its open record. */
export interface LiveRecord {
  event?: string;
  frame: number;
  t_us: number;
  connection?: number;
  stream_id?: string;
  version?: number;
  protocol?: string;
  state?: string;
  seq?: number;
  stage?: AckStage;
  credited?: boolean;
  ignored?: string | null;
  closed_by?: string;
  code?: number;
  reason?: string;
  detail?: string;
  sent?: {
    seq: number;
    encoding: string;
    bytes: number;
    sample_frame?: number;
    delivery_frame?: number;
    dropped?: boolean;
  } | null;
}
export interface LiveConnection {
  records: LiveRecord[];
  journalConnection?: number;
  summaryStreamId?: string;
  summaryClose?: {
    code?: number | null;
    closedBy?: string | null;
    reason?: string | null;
  };
  acks_ignored?: number;
}

/** Relay timestamps use the same system monotonic clock as the capture tap. */
export interface RelayRecord {
  ordinal: number;
  t_us: number;
  event: string;
  direction?: "receiver-to-host" | "host-to-receiver";
  side?: "received" | "forwarded";
  opcode?: number;
  length?: number;
  sha256?: string;
  stream_id?: string;
  seq?: number;
  stage?: AckStage;
  record?: "end" | "transaction";
  relay_made?: boolean;
  /** The receiver connection the relay accepted, counted from 1. */
  connection?: number;
  /** When the delivery of a forwarded frame returned. */
  sent_us?: number;
  /** When the delivery of an undelivered frame failed, and why. */
  failed_us?: number;
  error?: string;
  close_code?: number;
  reason?: string;
  kind?: "malformed" | "drop";
  transaction?: number;
  submitted?: number;
  bytes_read?: number;
  filler_wire_bytes?: number;
  ack_prefix_bytes?: number;
  ack_frame_bytes?: number;
  complete_filler_frames?: number;
}

function submittedOutcome(row: ReceiverRecord): boolean {
  return (
    (row.event === "ack_sent" && row.stage === "submitted") ||
    row.event === "submit_unresolved"
  );
}

/** The stages a receiver reports for one picture, in the order it sends them. */
const ACK_STAGES: readonly AckStage[] = ["received", "applied", "submitted"];

function forwardedTransaction(row: RelayRecord): boolean {
  return (
    row.event === "frame" &&
    row.direction === "host-to-receiver" &&
    row.side === "forwarded" &&
    row.record === "transaction"
  );
}

function undeliveredTransaction(row: RelayRecord): boolean {
  return (
    row.event === "undelivered" &&
    row.direction === "host-to-receiver" &&
    row.record === "transaction"
  );
}

// A frame cut off while being read can be a hello, so its row keeps the size
// read and nothing a frame or a delivery row says about a frame.
const FRAME_FIELDS = [
  "side",
  "opcode",
  "length",
  "sha256",
  "stream_id",
  "seq",
  "stage",
  "record",
  "relay_made",
  "close_code",
  "sent_us",
  "failed_us",
  "error",
] as const;

// The receiver's deadline for a queued submitted ACK.
const SUBMIT_TIMEOUT_US = 5_000_000;

// Every event the relay writes for any scene. A scene adds what it alone has.
export const RELAY_EVENTS: ReadonlySet<unknown> = new Set([
  "frame",
  "undelivered",
  "truncated",
  "submit_prefix",
  "resume",
  "cut-armed",
  "cut",
  "fault",
]);

/**
 * Every event receiver.gd and rs_rigid3d_observer.gd write to a receiver
 * journal for any scene. Another protocol version's scene adds its own.
 */
export const RECEIVER_EVENTS: ReadonlySet<string> = new Set([
  "policies",
  "session",
  "accepted",
  "ack_sent",
  "draw",
  "draw_paused",
  "ready",
  "invalidated",
  "end_read",
  "backlog",
  "resync_sent",
  "submit_waiting",
  "submit_race_poll",
  "submit_deadline_held",
  "submit_probe",
  "submit_aborted",
  "submit_unresolved",
]);

/** A row about one frame: relayed, not delivered, or cut off while being read. */
function deliveryRow(row: RelayRecord): boolean {
  return ["frame", "undelivered", "truncated"].includes(row.event);
}

/**
 * Whether the row holds the key, a null value included. The reader reads a null
 * outside the table as undefined, so a value read cannot tell that from a key
 * the writer left out.
 */
function holds(row: RelayRecord, field: keyof RelayRecord): boolean {
  return Object.getOwnPropertyDescriptor(row, field)?.value !== undefined;
}

export interface Picture {
  width: number;
  height: number;
  data: Uint8Array;
  sha256: string;
}
export type ReadPicture = (path: string) => Promise<Picture | undefined>;
export interface Transcript {
  host: HostRecord[];
  receiver: ReceiverRecord[];
  receiver2?: ReceiverRecord[];
  driver: DriverRecord[];
  driver2?: DriverRecord[];
  live: LiveConnection[];
  relay?: RelayRecord[];
  readPicture: ReadPicture;
  // Direct and live PNGs are compared by independently established state labels.
  relayedLive?: Transcript;
  /** Picture rows whose PNG name is wrong or cannot be judged. */
  pictureFlaws?: PictureFlaw[];
  /** The capture summary lists a connection that has no tap journal. */
  unloggedConnection?: boolean;
  /** What the scene's `readRecords` returned. */
  sceneRecords?: unknown;
  /** The run the scene compares this leg with. */
  sibling?: Transcript;
}
export interface PictureFlaw {
  verdict: "fail" | "unknown";
  reason: string;
}
export interface Check {
  name: string;
  verdict: Verdict;
  reason: string;
}
export interface LateAckOrder {
  picture: PictureRef;
  events: {
    event: string;
    ordinal: number;
    observer_us: number;
    evidence?: string;
  }[];
  ready_to_invalidation_us: number | null;
  driver_could_send_between: boolean | null;
  driver_first_seq: number;
  driver_payloads_in_window: number;
}
export interface CheckReport {
  leg: Leg;
  verdict: Verdict;
  checks: Check[];
  late_ack_order?: LateAckOrder[];
}

export const WIDTH = 640;
export const HEIGHT = 360;
export const CLICK_POINTS: readonly Point[] = [
  [320, 180],
  [320, 180],
  [340, 180],
];
const BLACK: Rgba = [0, 0, 0, 255];
const RED: Rgba = [255, 0, 0, 255];
const BLUE: Rgba = [0, 0, 255, 255];
const GREEN: Rgba = [0, 255, 0, 255];
const YELLOW: Rgba = [255, 255, 0, 255];
const WHITE: Rgba = [255, 255, 255, 255];
const CYAN: Rgba = [0, 255, 255, 255];
const MAGENTA: Rgba = [255, 0, 255, 255];
export const HUD_RECT = [308, 148, 332, 160] as const;
const DEFAULT_CAMERA: CameraArgument = [0, 0, 0, 0, 0, 0];
const PALETTE = [BLACK, RED, BLUE, GREEN, YELLOW, WHITE, CYAN, MAGENTA];
const COLOR_TOLERANCE = 8;
const EDGE_TOLERANCE = 2;
// A renderer may also draw the whole 3D picture shifted, this far at most.
// edgeShown accepts a color change within EDGE_TOLERANCE of an edge point, and
// pixel centers place a change up to half a pixel diagonal off its edge: a
// straight edge of any direction is sure to survive this shift.
export const PERMITTED_SHIFT = EDGE_TOLERANCE - Math.SQRT1_2;
// The search for such a shift splits no rectangle of shifts with both half sides
// this or less. It accepts what is left of one if its middle explains the picture
// with the content's rounding grown by the larger half side, so that rounding in
// this search fails no right picture; edgeMismatches names one that can fail.
// What passes only that way is drawn by a permitted shift with a rounding less
// than 0.00003 px over CENTER_ROUNDING.
const SHIFT_LIMIT = 0.00001;
// How far from a pixel center, in x and y, a renderer may sample that pixel.
export const CENTER_ROUNDING = 0.01;
// A pixel whose center lies farther than this from an edge point cannot change
// whether a picture shows that point. edgeShown compares neighbor pixels whose
// midpoint lies within EDGE_TOLERANCE (their centers within 2.5 px), and reads
// pixels that hold a point within EDGE_TOLERANCE (their centers within 2.71 px).
const SEARCH_RADIUS = 3;
// An edge point with more colorings of the tied pixels around it is not judged.
const MAX_COLORINGS = 1 << 14;

function countWord(count: number): string {
  return ["no", "one", "two", "three", "four"][count] ?? String(count);
}

function translated(x: number, y: number, z: number): Pose {
  return [
    [1, 0, 0],
    [0, 1, 0],
    [0, 0, 1],
    [x, y, z],
  ];
}

// Camera3D uses YXZ Euler order, with local -Z forward. Angles are in degrees.
export function cameraPose(argument: CameraArgument): Pose {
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

/** Step -1 is the prelude; 0..3 are the four scripted states. */
export function expectedWorld(
  step: number,
  pose = DEFAULT_CAMERA,
): WorldValues {
  const argument: CameraArgument =
    step === -1 ? [-0.5, 0, 0, 0, 0, 0] : [...pose];
  if (step >= 2) argument[0] += 0.5;
  return {
    camera: cameraPose(argument),
    front: step === 3 ? null : translated(step >= 1 ? 0.75 : 0, 0, -2),
    rear: translated(0, 0, -4),
    hud: step === -1 ? CYAN : step === 0 ? GREEN : step === 3 ? WHITE : YELLOW,
  };
}

function dot(a: Vec3, b: Vec3): number {
  return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
function subtract(a: Vec3, b: Vec3): Vec3 {
  return [a[0] - b[0], a[1] - b[1], a[2] - b[2]];
}
export function hudContains(x: number, y: number): boolean {
  return (
    x >= HUD_RECT[0] && x < HUD_RECT[2] && y >= HUD_RECT[1] && y < HUD_RECT[3]
  );
}

/** Distance along an unnormalised inverse camera ray; t is view-space depth. */
function hit(
  world: WorldValues,
  mesh: Pose | null,
  half: number,
  x: number,
  y: number,
): number {
  if (!mesh) return Infinity;
  const [a, b, c, origin] = world.camera;
  const sx = (x - 320) / 180;
  const sy = (180 - y) / 180;
  const direction: Vec3 = [
    a[0] * sx + b[0] * sy - c[0],
    a[1] * sx + b[1] * sy - c[1],
    a[2] * sx + b[2] * sy - c[2],
  ];
  // Quads face +Z and are culled from behind. Near/far are view-space planes.
  if (direction[2] >= 0) return Infinity;
  const t = (mesh[3][2] - origin[2]) / direction[2];
  if (t < 0.1 || t > 20) return Infinity;
  const px = origin[0] + direction[0] * t - mesh[3][0];
  const py = origin[1] + direction[1] * t - mesh[3][1];
  return Math.abs(px) <= half && Math.abs(py) <= half ? t : Infinity;
}
/** The palette index the model expects at a picture point. */
export function colorIndex(world: WorldValues, x: number, y: number): number {
  if (hudContains(x, y))
    return PALETTE.findIndex((c) => c.every((v, i) => v === world.hud[i]));
  return sceneIndex(world, x, y);
}
/** The palette index of the 3D picture at a point, without the HUD over it. */
export function sceneIndex(world: WorldValues, x: number, y: number): number {
  const front = hit(world, world.front, 0.5, x, y);
  const rear = hit(world, world.rear, 2, x, y);
  return front < rear ? 1 : rear < Infinity ? 2 : 0;
}

interface Edge {
  a: Point;
  b: Point;
  left: number;
  right: number;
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
export function projectPolygon(
  camera: Pose,
  corners: readonly Vec3[],
): Point[] {
  const polygon = corners.map((corner): Vec3 => {
    const p = subtract(corner, camera[3]);
    return [dot(p, camera[0]), dot(p, camera[1]), -dot(p, camera[2])];
  });
  return clipDepth(clipDepth(polygon, 0.1, true), 20, false).map(
    ([x, y, z]) => [320 + (180 * x) / z, 180 - (180 * y) / z],
  );
}
function project(world: WorldValues, mesh: Pose | null, half: number): Point[] {
  if (!mesh || world.camera[3][2] <= mesh[3][2]) return [];
  return projectPolygon(
    world.camera,
    [
      [-half, -half],
      [half, -half],
      [half, half],
      [-half, half],
    ].map(([x, y]) => [mesh[3][0] + x, mesh[3][1] + y, mesh[3][2]]),
  );
}
function cross(a: Point, b: Point): number {
  return a[0] * b[1] - a[1] * b[0];
}
function delta(a: Point, b: Point): Point {
  return [a[0] - b[0], a[1] - b[1]];
}
function at(a: Point, b: Point, t: number): Point {
  return [a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t];
}
/**
 * Whether p and q both lie within 1e-10 pixels of the line through a and b, a
 * margin for the rounding in the projection.
 */
function onLine(p: Point, q: Point, a: Point, b: Point): boolean {
  const d = delta(b, a);
  const length = Math.hypot(...d);
  return (
    length >= 1e-8 &&
    [p, q].every((v) => Math.abs(cross(delta(v, a), d)) / length < 1e-10)
  );
}

/**
 * Split projected segments at all other boundaries, then retain only visible
 * color changes. Without the HUD these are the edges of the 3D picture alone.
 */
function visibleEdges(world: WorldValues, hud = true): Edge[] {
  const color = hud ? colorIndex : sceneIndex;
  const [x0, y0, x1, y1] = HUD_RECT;
  const polygons: Point[][] = [
    project(world, world.front, 0.5),
    project(world, world.rear, 2),
    hud
      ? ([
          [x0, y0],
          [x1, y0],
          [x1, y1],
          [x0, y1],
        ] as Point[])
      : [],
  ];
  const segments = polygons.flatMap((points) =>
    points.map((a, i) => ({ a, b: points[(i + 1) % points.length] })),
  );
  const edges: Edge[] = [];
  for (const { a, b } of segments) {
    const d = delta(b, a);
    const length = Math.hypot(...d);
    if (length < 1e-8) continue;
    const parallel = (e: Point) => Math.abs(cross(d, e)) < 1e-8;
    // Whether another segment lies on this one's line. Long segments of one
    // line can seem to cross by rounding alone, so their ends decide too.
    const coincides = (other: (typeof segments)[number]) =>
      (parallel(delta(other.b, other.a)) &&
        Math.abs(cross(delta(other.a, a), d)) < 1e-6) ||
      onLine(other.a, other.b, a, b) ||
      onLine(a, b, other.a, other.b);
    const cuts = [0, 1];
    for (const other of segments) {
      if (coincides(other)) {
        for (const p of [other.a, other.b]) {
          const t =
            ((p[0] - a[0]) * d[0] + (p[1] - a[1]) * d[1]) / (length * length);
          if (t > 0 && t < 1) cuts.push(t);
        }
        continue;
      }
      const e = delta(other.b, other.a);
      if (parallel(e)) continue;
      const denom = cross(d, e);
      const q = delta(other.a, a);
      const t = cross(q, e) / denom;
      const u = cross(q, d) / denom;
      if (t > 0 && t < 1 && u >= 0 && u <= 1) cuts.push(t);
    }
    cuts.sort((l, r) => l - r);
    for (let i = 1; i < cuts.length; i++) {
      if (cuts[i] - cuts[i - 1] < 1e-8) continue;
      const p = at(a, b, cuts[i - 1]);
      const q = at(a, b, cuts[i]);
      const m = at(p, q, 0.5);
      const n: Point = [-d[1] / length, d[0] / length];
      // Each side's color is read within half the way to the next boundary. One
      // that coincides with this one, as with the cuts, is not the next.
      const reach: Point = [0.0001, 0.0001];
      for (const other of segments) {
        if (coincides(other)) continue;
        const e = delta(other.b, other.a);
        const denom = cross(n, e);
        if (Math.abs(denom) < 1e-12) continue;
        const from = delta(other.a, m);
        const u = cross(from, n) / denom;
        const t = cross(from, e) / denom;
        if (u < 0 || u > 1) continue;
        const side = t > 0 ? 0 : 1;
        reach[side] = Math.min(reach[side], Math.abs(t) / 2);
      }
      const left = color(world, m[0] + n[0] * reach[0], m[1] + n[1] * reach[0]);
      const right = color(
        world,
        m[0] - n[0] * reach[1],
        m[1] - n[1] * reach[1],
      );
      if (left !== right) edges.push({ a: p, b: q, left, right });
    }
  }
  return edges;
}
function distanceToEdge(x: number, y: number, edge: Edge): number {
  const d = delta(edge.b, edge.a);
  const t = Math.max(
    0,
    Math.min(
      1,
      ((x - edge.a[0]) * d[0] + (y - edge.a[1]) * d[1]) /
        (d[0] ** 2 + d[1] ** 2),
    ),
  );
  return Math.hypot(x - edge.a[0] - t * d[0], y - edge.a[1] - t * d[1]);
}

interface EdgeSample {
  point: Point;
  edge: Edge;
}
export interface Model {
  world: WorldValues;
  pixels: Uint8Array;
  interiors: Uint8Array;
  edges: Edge[];
  /** The points along the edges at which missed color changes are counted. */
  samples: EdgeSample[];
  /** Color indices of the quads that show only next to the picture border. */
  borderOnly: number[];
  /** Color indices of other quads that leave nothing to judge them by. */
  unjudged: number[];
  /** Color indices of further quads that a picture can leave out unnoticed. */
  unmissed: number[];
}
// The outermost pixel centers are half a pixel in from the picture border.
const CENTER = 0.5;
const QUADS = [
  [1, "front"],
  [2, "rear"],
] as const;
function inside([x, y]: Point, margin: number): boolean {
  return x > margin && x < WIDTH - margin && y > margin && y < HEIGHT - margin;
}
/** Whether a segment has some length inside the picture less a margin. */
function crosses(edge: Edge, margin: number): boolean {
  let from = 0;
  let to = 1;
  for (const [axis, size] of [WIDTH, HEIGHT].entries()) {
    const start = edge.a[axis];
    const step = edge.b[axis] - start;
    if (step === 0) {
      if (start <= margin || start >= size - margin) return false;
      continue;
    }
    const a = (margin - start) / step;
    const b = (size - margin - start) / step;
    from = Math.max(from, Math.min(a, b));
    to = Math.min(to, Math.max(a, b));
  }
  return from < to;
}
/** Whether a quad shows anywhere inside the picture less a margin. */
function reaches(
  pixels: Uint8Array,
  edges: Edge[],
  color: number,
  margin: number,
): boolean {
  return (
    edges.some(
      (e) => (e.left === color || e.right === color) && crosses(e, margin),
    ) ||
    pixels.some(
      (c, i) =>
        c === color &&
        inside([(i % WIDTH) + 0.5, Math.floor(i / WIDTH) + 0.5], margin),
    )
  );
}
/**
 * A quad that reaches no further into the picture than EDGE_TOLERANCE past the
 * outermost pixel centers. The band is a cautious limit, inside which a quad is
 * not judged: only one that reaches no further past those centers than a
 * permitted shift, with its rounding, can leave a right picture entirely.
 */
function borderOnly(pixels: Uint8Array, edges: Edge[], color: number): boolean {
  return (
    reaches(pixels, edges, color, 0) &&
    !reaches(pixels, edges, color, CENTER + EDGE_TOLERANCE)
  );
}
/** The pixels whose centers lie within a distance of a point. */
function pixelsNear([px, py]: Point, radius: number): number[] {
  const near: number[] = [];
  const reach = Math.ceil(radius);
  for (let y = Math.floor(py) - reach; y <= Math.floor(py) + reach; y++)
    for (let x = Math.floor(px) - reach; x <= Math.floor(px) + reach; x++)
      if (
        x >= 0 &&
        x < WIDTH &&
        y >= 0 &&
        y < HEIGHT &&
        Math.hypot(x + 0.5 - px, y + 0.5 - py) <= radius
      )
        near.push(y * WIDTH + x);
  return near;
}
/** Whether a picture shows the color change of an edge near one of its points. */
function edgeShown(
  picture: Pick<Picture, "data">,
  { point, edge }: EdgeSample,
): boolean {
  return (
    actualEdgeNear(picture, point, edge) || shiftedOff(picture, point, edge)
  );
}
/** Whether a segment reaches into the square around a point, sides included. */
function meetsSquare(edge: Edge, [x, y]: Point, half: number): boolean {
  let from = 0;
  let to = 1;
  for (const [axis, center] of [x, y].entries()) {
    const start = edge.a[axis];
    const step = edge.b[axis] - start;
    if (step === 0) {
      if (Math.abs(start - center) > half) return false;
      continue;
    }
    const a = (center - half - start) / step;
    const b = (center + half - start) / step;
    from = Math.max(from, Math.min(a, b));
    to = Math.min(to, Math.max(a, b));
  }
  return from <= to;
}
/**
 * The pixels whose color a renderer's rounding of their center can change, each
 * with the colors it can then take: the color at the center, listed first, and
 * those on both sides of every edge that crosses the rounding square.
 */
function tiedPixels(
  pixels: Uint8Array,
  interiors: Uint8Array,
  edges: Edge[],
): Map<number, number[]> {
  const tied = new Map<number, number[]>();
  for (let i = 0; i < pixels.length; i++) {
    // No edge passes near an interior pixel.
    if (interiors[i]) continue;
    const center: Point = [(i % WIDTH) + 0.5, Math.floor(i / WIDTH) + 0.5];
    const colors = new Set([pixels[i]]);
    for (const edge of edges)
      if (meetsSquare(edge, center, CENTER_ROUNDING))
        colors.add(edge.left).add(edge.right);
    if (colors.size > 1) tied.set(i, [...colors]);
  }
  return tied;
}
/**
 * Whether a picture shows an edge point in every coloring of the tied pixels
 * around it. `data` comes in with the model's colors and is left with them.
 */
function shownInEveryColoring(
  data: Uint8Array,
  tied: Map<number, number[]>,
  sample: EdgeSample,
  limit: number,
): boolean {
  const [px, py] = sample.point;
  const near: [number, number[]][] = [];
  const [left, top] = [Math.floor(px), Math.floor(py)];
  for (let y = top - SEARCH_RADIUS; y <= top + SEARCH_RADIUS; y++)
    for (let x = left - SEARCH_RADIUS; x <= left + SEARCH_RADIUS; x++) {
      if (x < 0 || x >= WIDTH || y < 0 || y >= HEIGHT) continue;
      if (Math.hypot(x + 0.5 - px, y + 0.5 - py) > SEARCH_RADIUS) continue;
      const colors = tied.get(y * WIDTH + x);
      if (colors) near.push([y * WIDTH + x, colors]);
    }
  const total = near.reduce((n, [, colors]) => n * colors.length, 1);
  // Too many to try. A point that is not judged can fail no right picture, and a
  // quad left with no point and no interior pixel stays unresolved, not passed.
  if (total > limit) return false;
  let shown = true;
  for (let n = 0; shown && n < total; n++) {
    let rest = n;
    for (const [i, colors] of near) {
      data.set(PALETTE[colors[rest % colors.length]], i * 4);
      rest = Math.floor(rest / colors.length);
    }
    shown = edgeShown({ data }, sample);
  }
  for (const [i, colors] of near) data.set(PALETTE[colors[0]], i * 4);
  return shown;
}
/**
 * A strip thinner than a pixel may hold no pixel center, or hold one only by less
 * than a renderer's rounding, and then a right picture need not show its edges.
 * So an edge point is asked of a picture only if the model shows it in every
 * coloring that such rounding allows.
 */
function edgeSamples(
  pixels: Uint8Array,
  interiors: Uint8Array,
  edges: Edge[],
  atBorder: number[],
  limit: number,
): EdgeSample[] {
  const tied = tiedPixels(pixels, interiors, edges);
  const data = modelRgba({ pixels });
  const samples: EdgeSample[] = [];
  for (const edge of edges) {
    // No point near such a quad's edges is counted; it stays unresolved.
    if (atBorder.includes(edge.left) || atBorder.includes(edge.right)) continue;
    const length = Math.hypot(...delta(edge.b, edge.a));
    const n = Math.max(1, Math.ceil(length));
    for (let i = 0; i < n; i++) {
      const sample: EdgeSample = {
        point: at(edge.a, edge.b, (i + 0.5) / n),
        edge,
      };
      if (
        onCenters(sample.point) &&
        shownInEveryColoring(data, tied, sample, limit)
      )
        samples.push(sample);
    }
  }
  return samples;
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
/**
 * How many whole pixels in x and y from its place a picture draws the HUD, or
 * nothing when the pixels of the HUD's color are not one rectangle of its size.
 */
export function hudMove(
  picture: Pick<Picture, "data">,
  color: Rgba,
): Point | undefined {
  let [count, x0, y0, x1, y1] = [0, WIDTH, HEIGHT, 0, 0];
  for (let i = 0; i < WIDTH * HEIGHT; i++) {
    if (!matches(picture.data, i, color)) continue;
    const x = i % WIDTH;
    const y = Math.floor(i / WIDTH);
    count++;
    [x0, y0] = [Math.min(x0, x), Math.min(y0, y)];
    [x1, y1] = [Math.max(x1, x), Math.max(y1, y)];
  }
  const [left, top, right, bottom] = HUD_RECT;
  const [width, height] = [right - left, bottom - top];
  return count === width * height &&
    x1 - x0 === width - 1 &&
    y1 - y0 === height - 1
    ? [x0 - left, y0 - top]
    : undefined;
}
/** A pixel center, and what the 3D content has to draw there. */
export type ShiftPixel<T> = readonly [x: number, y: number, shows: T];
/** A place where a picture can have the HUD. */
export interface HudPlace<T> {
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
export function drawnShifted<T>(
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
/**
 * Whether a picture is the model's own with the 3D content drawn shifted by one
 * permitted shift, and the HUD either left in place or moved along: one shift and
 * one place of the HUD for every pixel that such a shift can change. No quad has
 * a HUD color, so the picture itself says where the HUD is (hudMove), or no shift
 * draws the picture. `first` are pixels likely to differ.
 */
function modelDrawnShifted(
  picture: Pick<Picture, "data">,
  { world, interiors }: Pick<Model, "world" | "interiors">,
  first: number[],
): boolean {
  const moved = hudMove(picture, world.hud);
  if (!moved) return false;
  const edges = visibleEdges(world, false);
  const hud = PALETTE.findIndex((c) => c.every((v, i) => v === world.hud[i]));
  const pixels = new Set(first);
  for (let i = 0; i < interiors.length; i++) if (!interiors[i]) pixels.add(i);
  const near: ShiftPixel<number>[] = [];
  for (const i of pixels) {
    const color = pixelColor(picture.data, i);
    // The HUD's pixels are all of its color and no others are (hudMove).
    if (color !== hud)
      near.push([(i % WIDTH) + 0.5, Math.floor(i / WIDTH) + 0.5, color]);
  }
  // Whether the 3D content has a color within `half` of a point.
  const content = (color: number, at: Point, half: number) =>
    color === sceneIndex(world, ...at) ||
    edges.some(
      (e) =>
        (e.left === color || e.right === color) && meetsSquare(e, at, half),
    );
  return drawnShifted([{ moved, pixels: near }], content);
}
/**
 * The edge mismatches of a picture. With the interior pixels agreeing, there are
 * none when modelDrawnShifted finds one permitted shift that draws the whole picture:
 * edge points judged one by one would let each edge lie off in its own
 * direction. Otherwise the count is of the edge points whose color change the
 * picture misses, and at least 1, since a wrong picture can miss none. A right
 * picture drawn shifted can miss points too, near another edge, a crossing, a
 * corner, the HUD or the border. With an interior mismatch the count is of the
 * missed points alone.
 *
 * Limits: a pixel of a blended color, beyond COLOR_TOLERANCE of the palette,
 * fails the picture. A picture shifted further than PERMITTED_SHIFT fails too
 * when no permitted shift, with its rounding, draws the same pixels. A right
 * picture can fail when two sides lie less than 1e-8 pixels apart and a pixel is
 * sampled exactly in the gap: visibleEdges can take the two for one line, which
 * leaves no edge for the color between them.
 */
function edgeMismatches(
  picture: Pick<Picture, "data">,
  model: Pick<Model, "world" | "interiors" | "samples">,
  interior: number,
): number {
  const missed = model.samples.filter((s) => !edgeShown(picture, s));
  if (interior) return missed.length;
  // Where the picture misses a point, a wrong shift shows soonest.
  const first = missed.flatMap(({ point }) =>
    pixelsNear(point, EDGE_TOLERANCE),
  );
  return modelDrawnShifted(picture, model, first)
    ? 0
    : Math.max(missed.length, 1);
}
/**
 * Whether the judge would refuse the model's own picture without a quad: an
 * interior pixel changes, or no permitted shift draws the picture.
 */
function missedWithout(
  model: Pick<Model, "world" | "pixels" | "interiors" | "samples">,
  color: number,
): boolean {
  const { world, pixels, interiors } = model;
  const name = color === 1 ? "front" : "rear";
  const gone = { ...world, [name]: null } as WorldValues;
  const data = modelRgba({ pixels });
  for (let i = 0; i < pixels.length; i++) {
    if (pixels[i] !== color) continue;
    const x = (i % WIDTH) + 0.5;
    const left = colorIndex(gone, x, Math.floor(i / WIDTH) + 0.5);
    if (interiors[i] && left !== color) return true;
    data.set(PALETTE[left], i * 4);
  }
  return edgeMismatches({ data }, model, 0) > 0;
}
/** `limit` is the most colorings tried around one edge point. */
export function makeModel(world: WorldValues, limit = MAX_COLORINGS): Model {
  const pixels = new Uint8Array(WIDTH * HEIGHT);
  const interiors = new Uint8Array(pixels.length);
  const edges = visibleEdges(world);
  for (let y = 0; y < HEIGHT; y++)
    for (let x = 0; x < WIDTH; x++) {
      const i = y * WIDTH + x;
      pixels[i] = colorIndex(world, x + 0.5, y + 0.5);
      interiors[i] = edges.every(
        (e) => distanceToEdge(x + 0.5, y + 0.5, e) > EDGE_TOLERANCE,
      )
        ? 1
        : 0;
    }
  const colors = QUADS.map(([color]) => color);
  const atBorder = colors.filter((color) => borderOnly(pixels, edges, color));
  const samples = edgeSamples(pixels, interiors, edges, atBorder, limit);
  // In the picture, yet with no edge point and no interior pixel to judge it by.
  const unjudged = colors.filter(
    (color) =>
      !atBorder.includes(color) &&
      reaches(pixels, edges, color, 0) &&
      !samples.some(
        ({ edge }) => edge.left === color || edge.right === color,
      ) &&
      !pixels.some((c, i) => c === color && interiors[i] === 1),
  );
  const unmissed = colors.filter(
    (color) =>
      !atBorder.includes(color) &&
      !unjudged.includes(color) &&
      reaches(pixels, edges, color, 0) &&
      !missedWithout({ world, pixels, interiors, samples }, color),
  );
  return {
    world,
    pixels,
    interiors,
    edges,
    samples,
    borderOnly: atBorder,
    unjudged,
    unmissed,
  };
}
// Used by the offline controls to produce real lossless synthetic pictures.
export function modelRgba(model: Pick<Model, "pixels">): Uint8Array {
  const data = new Uint8Array(model.pixels.length * 4);
  model.pixels.forEach((color, i) => {
    data.set(PALETTE[color], i * 4);
  });
  return data;
}
export function matches(data: Uint8Array, index: number, color: Rgba): boolean {
  return color.every(
    (v, i) => Math.abs(v - data[index * 4 + i]) <= COLOR_TOLERANCE,
  );
}
function pixelColor(data: Uint8Array, index: number): number {
  return PALETTE.findIndex((color) => matches(data, index, color));
}

/** Score the driver gate without access to a host transcript or pose. */
export function clickPictureMatches(picture: Picture, step: number): boolean {
  if (
    picture.width !== WIDTH ||
    picture.height !== HEIGHT ||
    picture.data.length !== WIDTH * HEIGHT * 4 ||
    step < 0 ||
    step > 3
  )
    return false;
  const world = expectedWorld(step);
  const points: Point[] = [
    [320, 180],
    CLICK_POINTS[Math.min(step, 2)],
    [320, 154],
  ];
  return points.every(([x, y]) =>
    matches(
      picture.data,
      y * WIDTH + x,
      PALETTE[colorIndex(world, x + 0.5, y + 0.5)],
    ),
  );
}

/** Missing evidence: the verdict is unknown. */
export function need(value: unknown, reason: string): asserts value {
  if (!value) throw new Judgment("unknown", reason);
}
/** Contradicting evidence: the verdict is fail. */
export function requireFact(value: unknown, reason: string): asserts value {
  if (!value) throw new Judgment("fail", reason);
}
export function finite(value: unknown): value is number {
  return typeof value === "number" && Number.isFinite(value);
}
function isCount(value: unknown): boolean {
  return Number.isInteger(value) && (value as number) >= 0;
}
/** What a closure barrier row attests; it passes when all of them are true. */
function barrierFlags(row: HostRecord): unknown[] {
  return (["neutral", "flushed", "deferred", "post_draw", "ok"] as const).map(
    (flag) => known(row, flag),
  );
}
export function poseValid(value: unknown): value is Pose {
  return (
    Array.isArray(value) &&
    value.length === 4 &&
    value.every(
      (column) =>
        Array.isArray(column) && column.length === 3 && column.every(finite),
    )
  );
}
export function samePose(a: Pose | null, b: Pose | null): boolean {
  if (a === null || b === null) return a === b;
  return a.every((column, i) =>
    column.every(
      (v, j) => Math.abs(Math.fround(v) - Math.fround(b[i][j])) <= 0.000001,
    ),
  );
}
function rgba(value: Rgba): Rgba {
  return value.every((v) => v >= 0 && v <= 1)
    ? (value.map((v) => v * 255) as Rgba)
    : value;
}
function sameColor(a: Rgba, b: Rgba): boolean {
  return rgba(a).every((v, i) => v === rgba(b)[i]);
}
function checkGeometry(
  mesh: MeshGeometry | null,
  half: number | null,
  invalid: boolean,
  label: string,
): void {
  if (half === null) {
    requireFact(mesh === null, `wrong ${label}: removed mesh still present`);
    return;
  }
  requireFact(mesh !== null, `wrong ${label}: missing live mesh`);
  // Capture requires this exact clockwise XY quad; the raised fourth vertex is refused.
  const vertices = [
    [-half, half, 0],
    [half, half, 0],
    [half, -half, 0],
    [-half, -half, invalid ? 1 : 0],
  ];
  requireFact(
    (mesh.surface_count === undefined || mesh.surface_count === 1) &&
      (mesh.primitive === undefined || mesh.primitive === 3) &&
      (mesh.vertices === undefined ||
        JSON.stringify(mesh.vertices) === JSON.stringify(vertices)) &&
      (mesh.indices === undefined ||
        JSON.stringify(mesh.indices) === JSON.stringify([0, 1, 2, 0, 2, 3])),
    `wrong ${label}: expected ${invalid ? "raised fourth vertex" : "planar indexed quad"}`,
  );
  need(
    mesh.surface_count !== undefined &&
      mesh.primitive !== undefined &&
      mesh.vertices !== undefined &&
      mesh.indices !== undefined,
    `missing ${label} surface arrays`,
  );
}

function worldOf(row: HostRecord): WorldValues {
  need(
    poseValid(row.camera) &&
      (row.front === null || poseValid(row.front)) &&
      poseValid(row.rear) &&
      Array.isArray(row.hud) &&
      row.hud.length === 4 &&
      row.hud.every(finite),
    `${row.event} ${row.ordinal} has incomplete actual node values`,
  );
  return {
    camera: row.camera,
    front: row.front,
    rear: row.rear,
    hud: rgba(row.hud),
  };
}
function sameWorld(a: WorldValues, b: WorldValues): boolean {
  return (
    samePose(a.camera, b.camera) &&
    samePose(a.front, b.front) &&
    samePose(a.rear, b.rear) &&
    sameColor(a.hud, b.hud)
  );
}
function hasPictureIdentity(
  row: ReceiverRecord,
): row is ReceiverRecord & PictureRef {
  return !!(
    row.run &&
    finite(row.generation) &&
    row.stream_id &&
    finite(row.seq)
  );
}
function pictureRef(row: ReceiverRecord): PictureRef {
  need(
    hasPictureIdentity(row),
    `observation ${row.ordinal} has no picture identity`,
  );
  return {
    run: row.run,
    generation: row.generation,
    stream_id: row.stream_id,
    seq: row.seq,
  };
}
function key(ref: PictureRef): string {
  return JSON.stringify([ref.run, ref.generation, ref.stream_id, ref.seq]);
}
/** The picture a driver row names, when every part of the name can be compared. */
function namedPicture(ref: PictureRef | undefined): string | undefined {
  return typeof ref?.run === "string" &&
    finite(ref.generation) &&
    typeof ref.stream_id === "string" &&
    finite(ref.seq)
    ? key(ref)
    : undefined;
}
function samePicture(row: ReceiverRecord, ref: PictureRef): boolean {
  return (
    row.run === ref.run &&
    row.generation === ref.generation &&
    row.stream_id === ref.stream_id &&
    row.seq === ref.seq
  );
}
export function isTerminal(row: ReceiverRecord): boolean {
  return (
    (row.event === "invalidated" && row.reason !== "replacement") ||
    [
      "end_read",
      "submit_aborted",
      "submit_unresolved",
      "error",
      "disconnect",
    ].includes(row.event)
  );
}

/**
 * A completion note closes on a row boundary of its own receiver journal, at or
 * after the last payload. The receiver may gain later rows the driver never read.
 * The no-send plan also names the first ready picture, which it judged.
 */
function completionBoundary(
  final: DriverRecord,
  rows: DriverRecord[],
  receiver: ReceiverRecord[],
  label: string,
  namesPicture: boolean,
): void {
  need(
    receiver.length && receiver.every((r) => finite(r.end_offset)),
    `missing ${label} receiver journal boundaries`,
  );
  requireFact(
    receiver.some((r) => r.end_offset === final.journal_offset),
    `${label} completion offset is not a receiver row boundary`,
  );
  const send = rows.filter((r) => r.event === "send").at(-1);
  if (send)
    requireFact(
      final.journal_offset! >= send.journal_offset!,
      `${label} completion offset precedes its last send`,
    );
  if (!namesPicture) return;
  const ref = final.ready;
  need(
    ref?.run && finite(ref.generation) && ref.stream_id && finite(ref.seq),
    `missing ${label} completion picture identity`,
  );
  const first = receiver.find((r) => r.event === "ready");
  need(first, `missing ${label} completion ready row`);
  requireFact(
    samePicture(first, ref),
    `${label} completion picture is not its first ready picture`,
  );
  requireFact(
    final.journal_offset! >= first.end_offset!,
    `${label} completion offset precedes its completion picture`,
  );
}

/**
 * A ready row can describe only the newest accepted, unrevoked picture in this
 * session. It names the accepted frame and follows that picture's submitted ACK
 * row, which names the same frame and which the receiver writes before it
 * publishes readiness.
 */
export function currentReady(
  rows: ReceiverRecord[],
): ReceiverRecord | undefined {
  let session: ReceiverRecord | undefined;
  let accepted: (ReceiverRecord & PictureRef) | undefined;
  let ready: ReceiverRecord | undefined;
  let submitted = false;
  const revoked = new Set<string>();
  for (const row of rows) {
    if (isTerminal(row)) return undefined;
    if (
      row.event === "session" ||
      row.event === "accepted" ||
      row.event === "invalidated"
    ) {
      ready = undefined;
      submitted = false;
      if (accepted && (row.event !== "accepted" || !samePicture(row, accepted)))
        revoked.add(key(accepted));
      accepted = undefined;
      if (row.event === "session") session = row;
      if (row.event === "invalidated" && hasPictureIdentity(row))
        revoked.add(key(row));
      if (
        row.event === "accepted" &&
        session &&
        hasPictureIdentity(row) &&
        row.run === session.run &&
        row.generation === session.generation &&
        row.stream_id === session.stream_id &&
        row.session_id === session.session_id &&
        !revoked.has(key(row))
      )
        accepted = row;
    } else if (
      accepted &&
      samePicture(row, accepted) &&
      row.session_id === session?.session_id
    ) {
      if (
        row.event === "ack_sent" &&
        row.stage === "submitted" &&
        finite(row.frame) &&
        row.frame === accepted.frame
      )
        submitted = true;
      else if (
        row.event === "ready" &&
        submitted &&
        finite(row.frame) &&
        row.frame === accepted.frame
      )
        ready = row;
    }
  }
  return ready;
}

/**
 * Tells a ready picture with no submitted ACK row, which is missing evidence,
 * apart from one that contradicts its acceptance or order.
 */
function needReadyEvidence(rows: ReceiverRecord[], ref: PictureRef): void {
  const mine = rows.filter((r) => samePicture(r, ref));
  if (!mine.some((r) => r.event === "ready")) return;
  need(
    mine.some((r) => r.event === "ack_sent" && r.stage === "submitted"),
    `missing submitted ACK row before the ready of ${key(ref)}`,
  );
}

function sampleKey(row: { session_id?: string; frame?: number }): string {
  return JSON.stringify([row.session_id, row.frame]);
}
function streamKey(row: { stream_id?: string; seq?: number }): string {
  return JSON.stringify([row.stream_id, row.seq]);
}
function expectedMesh(world: WorldValues): MeshPose[] {
  const rear: MeshPose = { color: 2, pose: world.rear };
  return world.front ? [{ color: 1, pose: world.front }, rear] : [rear];
}
function sameMeshes(a: MeshPose[], b: MeshPose[]): boolean {
  return (
    a.length === b.length &&
    a.every(
      (m, i) =>
        m.color === b[i].color &&
        poseValid(m.pose) &&
        samePose(m.pose, b[i].pose),
    )
  );
}

const LEGS: readonly Leg[] = [
  "direct",
  "live",
  "local-reference",
  "no-send",
  "delay",
  "fault-none",
  "fault-submit",
  "fault-draw",
  "fault-malformed",
  "fault-disconnect",
  "invalid-camera",
  "invalid-geometry",
  "late-ack-close",
  "late-ack-end",
  "center-stuck",
  "pose",
  "unarmed-peer",
];
const CLICK_LEGS = new Set<Leg>([
  "direct",
  "live",
  "local-reference",
  "delay",
  "fault-none",
  "invalid-camera",
  "invalid-geometry",
  "center-stuck",
]);
const PRELUDE_LEGS = new Set<Leg>([
  "delay",
  "fault-none",
  "fault-submit",
  "fault-draw",
  "fault-malformed",
  "fault-disconnect",
  "late-ack-close",
  "late-ack-end",
]);
const FAULT_LEGS = new Set<Leg>([
  "fault-submit",
  "fault-draw",
  "fault-malformed",
  "fault-disconnect",
  "late-ack-close",
  "late-ack-end",
]);
const INVALID_LEGS = new Set<Leg>(["invalid-camera", "invalid-geometry"]);
const LATE_LEGS = new Set<Leg>(["late-ack-close", "late-ack-end"]);

/**
 * The causes of the host's state rows, in order, as the fixture writes them on
 * the leg. A prelude leg leaves its labeled first picture before the initial
 * state. A pick changes state, once per gesture. An invalidating leg has one
 * window, after the first gesture. Without the opt-in the host builds no view.
 */
function stateCauses(leg: Leg): string[] {
  if (leg === "unarmed-peer") return [];
  if (INVALID_LEGS.has(leg)) {
    const invalidate = leg.replace("invalid-", "invalidate-");
    const window = [invalidate, "restore", "register"];
    return ["initial", "pick", ...window, "pick", "pick"];
  }
  return [
    ...(PRELUDE_LEGS.has(leg) ? ["prelude"] : []),
    "initial",
    ...(CLICK_LEGS.has(leg) ? ["pick", "pick", "pick"] : []),
  ];
}

interface StateExpectation {
  row: HostRecord;
  step: number;
  valid: boolean;
  world: SceneWorld;
}
interface PictureJoin {
  accepted: ReceiverRecord;
  selected: HostRecord;
  sample: HostRecord;
  state: StateExpectation;
  sent: NonNullable<LiveRecord["sent"]>;
}
interface Scores {
  interior: number;
  edges: number;
  depth: number;
  placement: number;
  camera: number;
  hud: number;
  association: number;
  /** Set when the picture cannot show whether some quad is there. */
  unresolved?: string;
}
type Region = Exclude<keyof Scores, "unresolved">;

function actualEdgeNear(
  picture: Pick<Picture, "data">,
  point: Point,
  edge: Edge,
): boolean {
  for (
    let y = Math.max(0, Math.floor(point[1]) - 3);
    y < Math.min(HEIGHT, Math.ceil(point[1]) + 3);
    y++
  ) {
    for (
      let x = Math.max(0, Math.floor(point[0]) - 3);
      x < Math.min(WIDTH, Math.ceil(point[0]) + 3);
      x++
    ) {
      const a = pixelColor(picture.data, y * WIDTH + x);
      for (const [dx, dy] of [
        [1, 0],
        [0, 1],
      ]) {
        if (x + dx >= WIDTH || y + dy >= HEIGHT) continue;
        const b = pixelColor(picture.data, (y + dy) * WIDTH + x + dx);
        if (
          !(
            (a === edge.left && b === edge.right) ||
            (a === edge.right && b === edge.left)
          )
        )
          continue;
        if (
          Math.hypot(
            x + 0.5 + dx / 2 - point[0],
            y + 0.5 + dy / 2 - point[1],
          ) <= EDGE_TOLERANCE
        )
          return true;
      }
    }
  }
  return false;
}
function onCenters([x, y]: Point): boolean {
  return (
    x >= CENTER && x <= WIDTH - CENTER && y >= CENTER && y <= HEIGHT - CENTER
  );
}
/**
 * A permitted shift can carry a change near the border past the outermost pixel
 * centers. Accept that only where the picture shows the color such a shift
 * leaves behind, up to the border and around the point.
 */
function shiftedOff(
  picture: Pick<Picture, "data">,
  point: Point,
  edge: Edge,
): boolean {
  const [px, py] = point;
  const [dx, dy] = delta(edge.b, edge.a);
  const length = Math.hypot(dx, dy);
  // (-dy, dx) points to the left color, so a shift that way leaves the right one.
  return (
    [
      [-dy / length, dx / length, edge.right],
      [dy / length, -dx / length, edge.left],
    ] as const
  ).some(([nx, ny, stays]) => {
    if (onCenters([px + nx * EDGE_TOLERANCE, py + ny * EDGE_TOLERANCE]))
      return false;
    const shows = (x: number, y: number) =>
      x < 0 ||
      x >= WIDTH ||
      y < 0 ||
      y >= HEIGHT ||
      pixelColor(picture.data, y * WIDTH + x) === stays;
    for (let t = 0; t <= EDGE_TOLERANCE; t += 0.5)
      if (!shows(Math.floor(px + nx * t), Math.floor(py + ny * t)))
        return false;
    for (let y = Math.floor(py) - 2; y <= Math.floor(py) + 2; y++)
      for (let x = Math.floor(px) - 2; x <= Math.floor(px) + 2; x++)
        if (
          Math.hypot(x + 0.5 - px, y + 0.5 - py) <= EDGE_TOLERANCE &&
          !shows(x, y)
        )
          return false;
    return true;
  });
}
/** Mismatch counts of one picture against the model of one state. */
export function scorePicture(
  picture: Picture,
  model: Model,
  step: number,
): Scores {
  requireFact(
    picture.width === WIDTH &&
      picture.height === HEIGHT &&
      picture.data.length === WIDTH * HEIGHT * 4,
    `expected ${WIDTH}x${HEIGHT} RGBA, got ${picture.width}x${picture.height}`,
  );
  const scores: Scores = {
    interior: 0,
    edges: 0,
    depth: 0,
    placement: 0,
    camera: 0,
    hud: 0,
    association: 0,
  };
  const world = model.world;
  const stale = { ...world, front: expectedWorld(step === 3 ? 2 : 0).front };
  const frozen = { ...world, camera: cameraPose(DEFAULT_CAMERA) };
  const previous = expectedWorld(step - 1);
  for (let i = 0; i < model.pixels.length; i++) {
    if (
      !model.interiors[i] ||
      matches(picture.data, i, PALETTE[model.pixels[i]])
    )
      continue;
    const x = (i % WIDTH) + 0.5,
      y = Math.floor(i / WIDTH) + 0.5;
    // A permitted shift can push a border-only quad off the picture, so what is
    // left without it is no interior mismatch; the quad stays unresolved. The
    // edge rule still asks that one shift draw the whole picture.
    if (
      model.borderOnly.includes(model.pixels[i]) &&
      pixelColor(picture.data, i) ===
        colorIndex(
          { ...world, [model.pixels[i] === 1 ? "front" : "rear"]: null },
          x,
          y,
        )
    )
      continue;
    scores.interior++;
    if (hudContains(x, y)) {
      scores.hud++;
      scores.association++;
      continue;
    }
    if (
      hit(world, world.front, 0.5, x, y) < Infinity &&
      hit(world, world.rear, 2, x, y) < Infinity
    )
      scores.depth++;
    if (step >= 1 && colorIndex(stale, x, y) !== model.pixels[i])
      scores.placement++;
    if (colorIndex(frozen, x, y) !== model.pixels[i]) scores.camera++;
    if (step >= 0 && colorIndex(previous, x, y) !== model.pixels[i])
      scores.association++;
  }
  // Interior agreement alone can hide a thin or shifted edge: one permitted
  // shift has to draw the pixels near the expected edges as well.
  scores.edges = edgeMismatches(picture, model, scores.interior);
  const unresolved = (
    [
      [
        model.borderOnly,
        `shows only within ${EDGE_TOLERANCE} pixels of the outermost pixel centers`,
      ],
      [model.unjudged, "has no edge point and no interior pixel to judge"],
      [model.unmissed, "can be left out without a mismatch"],
    ] as const
  ).flatMap(([colors, why]) => {
    const names = QUADS.filter(([color]) => colors.includes(color)).map(
      ([, name]) => name,
    );
    return names.length
      ? [
          `the ${names.join(" and ")} quad ${why}, so this picture cannot tell it from a missing quad`,
        ]
      : [];
  });
  if (unresolved.length) scores.unresolved = unresolved.join("; ");
  return scores;
}

/** Disarm can suppress the selection callback for the final in-flight send. */
function finalSendAtDisarm(records: LiveRecord[], row: LiveRecord): boolean {
  return (
    row === records.filter((r) => r.sent).at(-1) &&
    records.some((r) => r.event === "end" && r.reason === "disarm")
  );
}

/** Where the host's state rows stand: the step, and whether the view is valid. */
export interface SceneStep {
  step: number;
  valid: boolean;
}
/** What a leg's script asks of a run. */
export interface LegScript {
  /** The leg's clicks in order, and the object each one must hit. */
  points: readonly Point[];
  recipients: readonly string[];
  /** The step the leg ends in. */
  finalStep: number;
  /** The steps whose pictures a leg without a fault must present. */
  shows: readonly number[];
  /**
   * A press that the driver tries after click `afterClick`, once a newer picture
   * waits for its resources. It aims at the last ready picture, and the gate of
   * every press has to refuse it.
   */
  pressDuringWait?: { afterClick: number; position: Point };
}
/**
 * What a picture says about the state it should show, of the whole picture or
 * of one region. The two answers give different verdicts, so they are two
 * questions: no rule can read an open one as a contradiction.
 */
export interface PictureVerdict {
  /** What contradicts the state. The only answer that fails a leg. */
  fault(region?: string): string | undefined;
  /** What this picture cannot show: unknown, unless something else fails. */
  open(region?: string): string | undefined;
}
export type PictureScorer = (picture: Picture, step: number) => PictureVerdict;

/** A leg's JSONL files, and those of each receiver's observations. */
export interface RecordPaths {
  journals: string[];
  receiver?: string;
  receiver2?: string;
}
export type SceneCheck = [name: string, run: () => string | Promise<string>];
/** What a scene's own checks take from the judge. */
export type SceneJudge = Pick<
  Judge,
  | "leg"
  | "transcript"
  | "pictureCache"
  | "observations"
  | "sends"
  | "host"
  | "scene"
  | "state"
  | "joined"
  | "picture"
  | "score"
  | "presses"
  | "connection"
>;

/**
 * What the judge takes from the scene of a run. A scene is the fixture's content
 * with the protocol version that carries it. Identity, order, acknowledgement and
 * input rules belong to the Judge. A scene only receives worlds it built.
 */
export interface Scene {
  /** Keeps one scene's models and scores apart from another's. */
  name: string;
  legs: {
    all: readonly Leg[];
    /** The driver clicks, and the run has to reach the last scripted state. */
    click: ReadonlySet<Leg>;
    /** The host leaves a labeled first picture before the initial state. */
    prelude: ReadonlySet<Leg>;
    /** A fault ends the leg before any gesture. */
    fault: ReadonlySet<Leg>;
    /** The host's view turns invalid for a while, and is refused. */
    invalid: ReadonlySet<Leg>;
    /** An acknowledgement is still on its way when the connection ends. */
    late: ReadonlySet<Leg>;
    /** The receiver connects to the host without the relay. */
    unrelayed: ReadonlySet<Leg>;
    /**
     * A second receiver joins, watched by its own observer driver, after a
     * drained barrier has closed the first one's input.
     */
    secondReceiver: ReadonlySet<Leg>;
    /** Delivery is held back, past samples that differ. */
    delayed: ReadonlySet<Leg>;
  };
  /** The leg whose pictures must equal those of the run in `../live`. */
  comparedWithLive?: Leg;
  /** Leg `of` is compared with the run in `../<leg>`. */
  sibling?: { leg: Leg; of: Leg };
  /** The fields that the rows of the scene's journals carry. */
  table: Table;
  /** Every event the scene's relay writes. */
  relayEvents: ReadonlySet<unknown>;
  /** Every event the scene's receivers write. */
  receiverEvents: ReadonlySet<string>;
  /**
   * Further receiver events whose row names a picture, each held to the whole
   * identity of its acceptance. A `png` on one was saved for diagnosis and is
   * never the drawn picture.
   */
  pictureRowEvents: ReadonlySet<string>;
  /**
   * The filename of the PNG that a receiver row names, or undefined when a
   * number that is part of it is not one.
   */
  pngName(row: ReceiverRecord): string | undefined;
  script(leg: Leg): LegScript;
  /** The causes of the host's state rows on the leg, in order. */
  causes(leg: Leg): readonly string[];
  stepBeforeStart(leg: Leg): number;
  /** Where the state row, one of the leg's causes, leaves the host. */
  stepAfter(row: HostRecord, from: SceneStep, leg: Leg): SceneStep;
  /** The highest step the driver may consider. */
  maxStep: number;
  /** A step as a report names it. */
  stepName(step: number): string;
  /** Whether a state row is the change that a press made. */
  byPress(row: HostRecord): boolean;
  expectedWorld(step: number, pose: CameraArgument): SceneWorld;
  /** The world a host state or sample row read from its nodes. */
  worldOf(row: HostRecord): SceneWorld;
  sameWorld(a: SceneWorld, b: SceneWorld): boolean;
  /** Whether both the HUD and the 3D part differ. */
  layersChanged(a: SceneWorld, b: SceneWorld): boolean;
  /**
   * Judges the content that the host's sample and state rows record. `verify`
   * holds a rule's unknown back, so that a later contradiction still fails.
   */
  checkContent(
    host: readonly HostRecord[],
    worldAt: (version: number | undefined) => SceneWorld,
    leg: Leg,
    verify: (rule: () => void) => void,
  ): void;
  /** The receiver row field that holds the objects, and its value. */
  placementField: keyof ReceiverRecord;
  placement(row: ReceiverRecord): unknown;
  placementMatches(row: ReceiverRecord, world: SceneWorld): boolean;
  samePlacement(a: ReceiverRecord, b: ReceiverRecord): boolean;
  scorer(world: SceneWorld): PictureScorer;
  /** Check names, each with the region of a picture that it judges. */
  regions: readonly (readonly [string, string])[];
  /** Whether the picture shows the step well enough to be clicked. */
  clickPictureMatches(picture: Picture, step: number): boolean;
  /** Records that only this scene writes, for its `checks`. */
  readRecords?(paths: RecordPaths): Promise<unknown>;
  /** What `readRecords` returned, with its rows behind the table's reader. */
  guardRecords?: GuardRecords;
  /**
   * Whether a count of the host's rows says nothing about a journal that has
   * none, so that the count is unknown and not a contradiction.
   */
  countsNeedHostRows?: boolean;
  /**
   * A failure that the records prove whatever became of the driver: a driver
   * that ended early does not turn it into unknown.
   */
  standingFault?(judge: SceneJudge): string | undefined;
  /** The checks that only this scene has. */
  checks?(judge: SceneJudge): SceneCheck[];
}

/** Version 1: a front and a rear mesh, each with one pose. */
export const RIGID3D_SCENE: Scene = {
  name: "rigid3d",
  legs: {
    all: LEGS,
    click: CLICK_LEGS,
    prelude: PRELUDE_LEGS,
    fault: FAULT_LEGS,
    invalid: INVALID_LEGS,
    late: LATE_LEGS,
    unrelayed: new Set<Leg>(["direct", "pose"]),
    secondReceiver: new Set<Leg>(["direct"]),
    delayed: new Set<Leg>(["delay"]),
  },
  comparedWithLive: "direct",
  table: journalTable({
    world: ["rear:a rear_mesh:o", "front:a? front_mesh:o?"],
    picture: "meshes:a",
  }),
  relayEvents: RELAY_EVENTS,
  receiverEvents: RECEIVER_EVENTS,
  pictureRowEvents: new Set(),
  pngName: (row) =>
    finite(row.generation) && finite(row.seq)
      ? `draw-${row.generation}-${row.seq}.png`
      : undefined,
  script(leg) {
    const clicks = CLICK_LEGS.has(leg);
    return {
      points: CLICK_POINTS,
      recipients: ["front", "rear", "front"],
      finalStep: clicks ? 3 : 0,
      shows: clicks ? [0, 1, 2, 3] : [0],
    };
  },
  causes: stateCauses,
  stepBeforeStart: (leg) => (PRELUDE_LEGS.has(leg) ? -2 : -1),
  stepAfter(row, { step, valid }) {
    if (row.cause!.startsWith("invalidate-")) return { step, valid: false };
    if (row.cause === "register") return { step, valid: true };
    return { step: row.cause === "restore" ? step : step + 1, valid };
  },
  maxStep: 3,
  stepName: String,
  byPress: () => true,
  expectedWorld,
  worldOf,
  sameWorld,
  layersChanged: (a: WorldValues, b: WorldValues) =>
    !sameColor(b.hud, a.hud) &&
    (!samePose(b.camera, a.camera) ||
      !samePose(b.front, a.front) ||
      !samePose(b.rear, a.rear)),
  checkContent(host, worldAt, leg, verify) {
    for (const row of host) {
      if (row.event !== "sample" && row.event !== "state") continue;
      const world = worldAt(row.version) as WorldValues;
      verify(() =>
        checkGeometry(
          row.front_mesh!,
          world.front ? 0.5 : null,
          leg === "invalid-geometry" &&
            row.event === "state" &&
            row.cause === "invalidate-geometry",
          `${row.event} front geometry`,
        ),
      );
      verify(() =>
        checkGeometry(row.rear_mesh!, 2, false, `${row.event} rear geometry`),
      );
    }
  },
  placementField: "meshes",
  placement: (row) => row.meshes,
  placementMatches: (row, world: WorldValues) =>
    sameMeshes(row.meshes!, expectedMesh(world)),
  samePlacement: (a, b) => sameMeshes(a.meshes!, b.meshes!),
  scorer(world: WorldValues) {
    const model = makeModel(world);
    return (picture, step) => {
      const scores = scorePicture(picture, model, step);
      return {
        fault: (region) =>
          (
            region
              ? scores[region as Region] === 0
              : scores.interior === 0 && scores.edges === 0
          )
            ? undefined
            : `${JSON.stringify(scores)} mismatches`,
        // An open quad is a doubt about the whole picture, not about a region.
        open: (region) => (region ? undefined : scores.unresolved),
      };
    };
  },
  regions: [
    ["depth-order", "depth"],
    ["camera-pose", "camera"],
    ["stale-placement", "placement"],
    ["hud", "hud"],
    ["layer-association", "association"],
  ],
  clickPictureMatches,
};

/** Immutable models and scores keyed by scene, world, step and picture hash. */
export class PictureScoreCache {
  readonly models = new Map<string, PictureScorer>();
  readonly scores = new Map<string, PictureVerdict>();
}

/** Every array is in its own journal order; never sort the two track callbacks together. */
class Judge {
  readonly observations: ReceiverRecord[];
  readonly sends: DriverRecord[];
  readonly host: HostRecord[];
  readonly stateRows: HostRecord[];
  readonly lateOrder: LateAckOrder[] = [];
  private stateCache?: Map<number, StateExpectation>;
  private joins = new Map<string, PictureJoin>();
  private imageHashes = new Map<string, string>();
  private readonly script: LegScript;
  /** Every row behind the guarded reader; no rule reads the raw transcript. */
  readonly transcript: Transcript;
  /** Fields that some row of the transcript lacks. */
  readonly gaps: string[];
  constructor(
    readonly leg: Leg,
    raw: Transcript,
    readonly pictureCache: PictureScoreCache,
    readonly scene: Scene,
  ) {
    ({ transcript: this.transcript, gaps: this.gaps } = guardTranscript(
      raw,
      scene.table,
      scene.guardRecords,
    ));
    this.script = scene.script(leg);
    this.host = this.transcript.host;
    this.observations = [
      ...this.transcript.receiver,
      ...(this.transcript.receiver2 ?? []),
    ];
    this.sends = this.transcript.driver.filter((row) => row.event === "send");
    this.stateRows = this.host.filter((row) => row.event === "state");
  }
  states(): Map<number, StateExpectation> {
    if (this.stateCache) return this.stateCache;
    const result = new Map<number, StateExpectation>();
    need(this.stateRows.length, "no host state records");
    let step = this.scene.stepBeforeStart(this.leg);
    let valid = true;
    const start = this.host.find((r) => r.event === "start");
    const pose = this.leg === "pose" ? start?.pose : DEFAULT_CAMERA;
    need(
      pose && pose.length === 6 && pose.every(finite),
      "missing host camera argument",
    );
    const causes = this.scene.causes(this.leg);
    let priorVersion = 0;
    for (const [index, row] of this.stateRows.entries()) {
      requireFact(
        row.version === priorVersion + 1,
        `state version ${row.version} follows ${priorVersion}`,
      );
      priorVersion = row.version!;
      // A shorter history is missing evidence, which sample-join reports.
      requireFact(
        row.cause === causes[index],
        `unlisted state ${row.version}, cause ${row.cause}`,
      );
      ({ step, valid } = this.scene.stepAfter(row, { step, valid }, this.leg));
      result.set(row.version!, {
        row,
        step,
        valid,
        world: this.scene.expectedWorld(step, pose),
      });
    }
    this.stateCache = result;
    return result;
  }
  /**
   * The pose leg has to show that a camera other than the ordinary one is drawn.
   * At the ordinary camera a right picture cannot show that, and proves nothing.
   */
  posedCamera(): string {
    const pose = this.host.find((r) => r.event === "start")?.pose;
    need(
      pose && pose.length === 6 && pose.every(finite),
      "missing host camera argument",
    );
    need(
      !samePose(cameraPose(pose), cameraPose(DEFAULT_CAMERA)),
      "the start pose is the ordinary camera, so this leg cannot show that another pose is drawn",
    );
    return "the start pose differs from the ordinary camera";
  }
  state(version: number | undefined): StateExpectation {
    const state = finite(version) ? this.states().get(version) : undefined;
    need(state, `missing host state version ${version}`);
    return state;
  }
  liveFrames(): string {
    let missing = false;
    for (const { records } of this.transcript.live) {
      let previous = 0;
      for (const row of records) {
        if (row.frame == null) {
          missing = true;
          continue;
        }
        requireFact(
          Number.isSafeInteger(row.frame) && row.frame >= previous,
          `capture frame decreased or is invalid: ${row.frame} after ${previous}`,
        );
        previous = row.frame;
      }
    }
    need(!missing, "missing capture frame");
    return "capture frames are present and nondecreasing within each connection";
  }
  liveOpen(): string {
    need(this.transcript.live.length, "missing capture connection journal");
    const connections = new Set<number>();
    const streams = new Set<string>();
    for (const { records, journalConnection, summaryStreamId } of this
      .transcript.live) {
      const opens = records.filter((r) => r.event === "open");
      requireFact(opens.length <= 1, "duplicate capture open");
      need(opens.length, "missing capture open");
      const [open] = opens;
      requireFact(records[0] === open, "capture open is not first");
      requireFact(open.version === 24, "wrong capture protocol version");
      requireFact(
        Number.isSafeInteger(open.connection) &&
          open.connection! > 0 &&
          open.stream_id!.length > 0,
        "invalid capture open identity",
      );
      if (journalConnection !== undefined)
        requireFact(
          open.connection === journalConnection,
          "capture open disagrees with journal connection",
        );
      if (summaryStreamId !== undefined)
        requireFact(
          open.stream_id === summaryStreamId,
          "capture open disagrees with summary stream",
        );
      requireFact(
        !connections.has(open.connection!) && !streams.has(open.stream_id!),
        "duplicate capture connection or stream identity",
      );
      connections.add(open.connection!);
      streams.add(open.stream_id!);
      const hellos = records.filter((r) => r.event === "hello");
      requireFact(hellos.length <= 1, "duplicate capture hello");
      const hello = hellos[0];
      const streaming = records.find(
        (r) =>
          r.sent ||
          r.state === "streaming" ||
          r.event === "ack" ||
          r.event === "resync" ||
          r.event === "end",
      );
      if (streaming) {
        need(hello, "missing capture hello");
        requireFact(
          records.indexOf(hello) < records.indexOf(streaming),
          "capture hello follows streaming evidence",
        );
      }
      if (hello) {
        need(hello.protocol != null, "missing capture hello protocol");
        requireFact(
          hello.protocol === "render-stream/24",
          "wrong capture hello protocol",
        );
      }
    }
    return "capture connection identity and hello order agree with the journals";
  }
  /**
   * Capture numbers a connection's pictures from 1, one number a send, and the
   * tap logs each. A send that forming or the transport ends takes a number and
   * may write no row, but it closes the connection, so no row follows. A
   * dropped send is logged, a resync goes on counting, and no send, full or
   * held back, is of a frame that the connection's last one was already of.
   */
  liveDelivery(): string {
    // The driver opens one input track. Every leg runs this check, also one
    // without input messages, which has nothing else to hold these rows to.
    for (const event of ["track_opened", "track_closed"])
      requireFact(
        this.host.filter((r) => r.event === event).length <= 1,
        `duplicate ${event}`,
      );
    let incomplete: string | undefined;
    for (const { records } of this.transcript.live) {
      const open = records.find((r) => r.event === "open");
      const stream = open && known(open, "stream_id");
      let number = 0;
      let sampled = -1;
      for (const row of records) {
        const sent = row.sent;
        if (!sent) continue;
        need(
          sent.delivery_frame != null && sent.sample_frame != null,
          "missing capture send delivery/sample frame",
        );
        requireFact(
          Number.isSafeInteger(sent.delivery_frame) &&
            sent.delivery_frame === row.frame,
          "capture send delivery frame disagrees with its row",
        );
        requireFact(
          Number.isSafeInteger(sent.sample_frame) &&
            sent.sample_frame >= 0 &&
            sent.sample_frame <= sent.delivery_frame,
          "capture send precedes sample or sample frame is invalid",
        );
        requireFact(
          sent.sample_frame > sampled,
          `capture send of sample frame ${sent.sample_frame} follows one of ${sampled}`,
        );
        sampled = sent.sample_frame;
        const next = number + 1;
        if (!finite(sent.seq)) {
          // The row took a number all the same.
          incomplete ??= "missing capture send number";
          number = next;
          continue;
        }
        if (sent.seq !== next) {
          // A number the host selected was sent, whatever the tap now lacks.
          const selected = new Set(
            this.host
              .filter(
                (r) =>
                  r.event === "selected" && known(r, "stream_id") === stream,
              )
              .map((r) => known(r, "seq"))
              .filter((n) => finite(n) && n >= next && n < sent.seq),
          );
          // A number that no selection has contradicts the row only when the
          // connection's stream and every selection that could be its own can
          // be read. A row without an event could be a selection.
          const unplaced = () =>
            typeof stream !== "string" ||
            this.host.some((r) => {
              if (typeof r.event !== "string" || !r.event) return true;
              if (r.event !== "selected") return false;
              const id = known(r, "stream_id");
              return (
                typeof id !== "string" ||
                (id === stream && !finite(known(r, "seq")))
              );
            });
          requireFact(
            sent.seq > next &&
              (selected.size === sent.seq - next || unplaced()),
            `capture send ${sent.seq} follows ${number}`,
          );
          incomplete ??= `missing capture send ${next}`;
        }
        number = sent.seq;
      }
    }
    need(!incomplete, incomplete ?? "");
    return "capture send and sample frames agree with each delivery callback";
  }
  liveClose(): string {
    for (const { records, summaryClose } of this.transcript.live) {
      const closes = records.filter((r) => r.event === "close");
      requireFact(closes.length <= 1, "duplicate capture close");
      need(closes.length, "missing capture close");
      const [close] = closes;
      const open = records.find((r) => r.event === "open");
      need(open, "missing capture open for close");
      requireFact(
        records.indexOf(open) < records.indexOf(close),
        "capture close precedes open",
      );
      // The reader answers for a close that lacks either.
      const { code, reason } = close;
      requireFact(
        Number.isInteger(code) &&
          code! >= 0 &&
          code! <= 65535 &&
          (close.closed_by === "receiver" || close.closed_by === "host"),
        "invalid capture close fields",
      );
      if (summaryClose?.code !== undefined)
        requireFact(
          code === summaryClose.code,
          "capture close code disagrees with summary",
        );
      if (summaryClose?.closedBy !== undefined)
        requireFact(
          close.closed_by === summaryClose.closedBy,
          "capture closer disagrees with summary",
        );
      if (
        (this.scene.legs.late.has(this.leg) || this.leg === "unarmed-peer") &&
        summaryClose?.reason !== undefined
      )
        requireFact(
          reason === (summaryClose.reason ?? ""),
          "capture close reason disagrees with summary",
        );
      if (this.leg === "unarmed-peer") {
        const errors = records.filter(
          (r) => r.event === "error" && r.reason === "protocol",
        );
        requireFact(
          errors.length <= 1,
          "duplicate unarmed capture protocol error",
        );
        if (errors.length)
          requireFact(
            close.closed_by === "host" && reason === errors[0].reason,
            "unarmed protocol error disagrees with host close",
          );
      }
      const after = records.slice(records.indexOf(close) + 1);
      requireFact(!after.some((r) => r.sent), "capture send follows close");
      if (close.closed_by === "receiver")
        requireFact(!after.length, "capture row follows receiver close");
      // A host close can retain the log for control messages already queued at the socket.
      for (const row of after) {
        requireFact(
          row.event === "ack",
          "capture non-ACK row follows host close",
        );
        requireFact(
          row.credited === false && row.ignored === "closing",
          "capture ACK after close was not ignored",
        );
      }
    }
    return "capture connections have one ordered close, allowing ignored late ACKs";
  }
  connection(stream: string | undefined): LiveConnection {
    const connection = this.transcript.live.find((c) =>
      c.records.some((r) => r.event === "open" && r.stream_id === stream),
    );
    need(connection, `missing capture live connection for stream ${stream}`);
    return connection;
  }
  sampleForSelection(selected: HostRecord): HostRecord {
    const id = streamKey(selected);
    need(selected.session_id, `missing session/frame on selection ${id}`);
    const samples = this.host.filter(
      (r) => r.event === "sample" && sampleKey(r) === sampleKey(selected),
    );
    need(samples.length, `missing sample ${sampleKey(selected)} for ${id}`);
    requireFact(
      samples.length === 1,
      `duplicate sample ${sampleKey(selected)}`,
    );
    const sample = samples[0];
    need(finite(selected.version), `missing version join for ${id}`);
    requireFact(
      sample.version === selected.version && sample.ordinal < selected.ordinal,
      `selection precedes or disagrees with sample for ${id}`,
    );
    return sample;
  }
  joined(row: ReceiverRecord): PictureJoin {
    const ref = pictureRef(row);
    const id = key(ref);
    const cached = this.joins.get(id);
    if (cached) return cached;
    const accepted = this.observations.filter(
      (r) => r.event === "accepted" && samePicture(r, ref),
    );
    need(accepted.length, `missing accepted for ${id}`);
    requireFact(accepted.length === 1, `duplicate accepted for ${id}`);
    const selects = this.host.filter(
      (r) => r.event === "selected" && streamKey(r) === streamKey(row),
    );
    need(selects.length, `missing selection for ${id}`);
    requireFact(selects.length === 1, `duplicate selection for ${id}`);
    const selected = selects[0];
    need(
      selected.session_id && accepted[0].session_id,
      `missing session/frame on ${id}`,
    );
    requireFact(
      sampleKey(selected) === sampleKey(accepted[0]),
      `selection and acceptance disagree on session/frame for ${id}`,
    );
    const sample = this.sampleForSelection(selected);
    const connection = this.connection(row.stream_id);
    const open = connection.records.find((r) => r.event === "open");
    need(open, `missing connection identity for ${id}`);
    requireFact(
      open.connection === selected.connection,
      `selected wrong connection for ${id}`,
    );
    const sends = connection.records.flatMap((r) =>
      r.sent && r.sent.seq === row.seq ? [r.sent] : [],
    );
    need(sends.length, `missing live sent record for ${id}`);
    requireFact(
      sends.length === 1 && !sends[0].dropped,
      `duplicate or dropped live send for ${id}`,
    );
    need(finite(sends[0].sample_frame), `missing live sample frame for ${id}`);
    const sentEncoding = sends[0].encoding;
    const acceptedEncoding = accepted[0].encoding;
    need(sentEncoding != null, `missing live or accepted encoding for ${id}`);
    requireFact(
      (sentEncoding === "full" || sentEncoding === "patch") &&
        (acceptedEncoding === "full" || acceptedEncoding === "patch"),
      `unsupported live or accepted encoding for ${id}`,
    );
    requireFact(
      sends[0].sample_frame === sample.frame &&
        sends[0].encoding === accepted[0].encoding,
      `live send disagrees with accepted sample for ${id}`,
    );
    if (row.event !== "accepted") {
      requireFact(
        row.ordinal > accepted[0].ordinal &&
          sampleKey(row) === sampleKey(accepted[0]),
        `observation disagrees with accepted sample for ${id}`,
      );
    }
    const joined = {
      accepted: accepted[0],
      selected,
      sample,
      state: this.state(sample.version),
      sent: sends[0],
    };
    this.joins.set(id, joined);
    return joined;
  }
  async picture(path: string | undefined): Promise<Picture> {
    need(path, "missing PNG path");
    const picture = await this.transcript.readPicture(path);
    need(picture, `missing or unreadable PNG ${path}`);
    this.imageHashes.set(path, picture.sha256);
    return picture;
  }
  async hash(path: string | undefined): Promise<string> {
    need(path, "missing PNG path");
    return this.imageHashes.get(path) ?? (await this.picture(path)).sha256;
  }
  async score(
    path: string | undefined,
    state: StateExpectation,
  ): Promise<PictureVerdict> {
    need(path, "missing PNG path");
    const worldKey = `${this.scene.name}:${JSON.stringify(state.world)}`;
    const cachedHash = this.imageHashes.get(path);
    if (cachedHash) {
      const result = this.pictureCache.scores.get(
        `${worldKey}:${state.step}:${cachedHash}`,
      );
      if (result) return result;
    }
    const picture = await this.picture(path);
    const cacheKey = `${worldKey}:${state.step}:${picture.sha256}`;
    const cached = this.pictureCache.scores.get(cacheKey);
    if (cached) return cached;
    let scorer = this.pictureCache.models.get(worldKey);
    if (!scorer) {
      scorer = this.scene.scorer(state.world);
      this.pictureCache.models.set(worldKey, scorer);
    }
    const score = scorer(picture, state.step);
    this.pictureCache.scores.set(cacheKey, score);
    return score;
  }
  presented(): ReceiverRecord[] {
    return this.observations.filter(
      (r) => r.event === "draw" || r.event === "ready",
    );
  }
  ready(): ReceiverRecord[] {
    return this.observations.filter((r) => r.event === "ready");
  }
  private async pixels(
    side: "host" | "receiver",
    region: string | undefined,
  ): Promise<{ summary: string; unresolved: string }> {
    let count = 0;
    // The first picture left open. It counts only when nothing has failed.
    let unresolved = "";
    if (side === "host") {
      const pngs = this.host.filter((r) => r.event === "png");
      need(pngs.length, "no host PNG records");
      for (const state of this.states().values()) {
        if (!state.valid) continue;
        need(
          pngs.some((r) => r.version === state.row.version),
          `missing host PNG version ${state.row.version}`,
        );
      }
      for (const row of pngs) {
        const state = this.state(row.version);
        if (!state.valid) continue; // refusal has a separate magenta HUD check
        const score = await this.score(row.path, state);
        const fault = score.fault(region);
        requireFact(!fault, `host version ${row.version}: ${fault}`);
        const open = score.open(region);
        if (open) unresolved ||= `host version ${row.version}: ${open}`;
        count++;
      }
    } else {
      const rows = this.presented();
      need(rows.length, "no presented receiver PNG records");
      for (const row of rows) {
        const state = this.joined(row).state;
        requireFact(
          state.valid,
          `receiver presented invalid registration version ${state.row.version}`,
        );
        const score = await this.score(row.png, state);
        const fault = score.fault(region);
        requireFact(!fault, `receiver ${key(pictureRef(row))}: ${fault}`);
        const open = score.open(region);
        if (open) unresolved ||= `receiver ${key(pictureRef(row))}: ${open}`;
        count++;
      }
    }
    return {
      summary: `${count} ${side} pictures match ${region ?? "interiors and visible edges"}`,
      unresolved,
    };
  }
  /**
   * Judges each side in turn. A fault in any picture of any side fails, and only
   * then does a picture left open make the check unknown.
   */
  async pictures(
    sides: readonly ("host" | "receiver")[],
    region?: string,
  ): Promise<string> {
    const results = [];
    for (const side of sides) results.push(await this.pixels(side, region));
    const unresolved = results.find((r) => r.unresolved)?.unresolved;
    need(!unresolved, unresolved ?? "");
    return results.map((r) => r.summary).join("; ");
  }

  journalOrdinals(): string {
    const journals = [
      ["host", this.host],
      ["receiver", this.transcript.receiver],
      ["second receiver", this.transcript.receiver2 ?? []],
      ["driver", this.transcript.driver],
      ["second observer", this.transcript.driver2 ?? []],
      ["relay", this.transcript.relay ?? []],
    ] as const;
    const missing: string[] = [];
    for (const [label, rows] of journals) {
      let previous = 0;
      for (const row of rows) {
        if (row.ordinal == null) {
          missing.push(`missing ${label} ordinal`);
          continue;
        }
        requireFact(
          Number.isSafeInteger(row.ordinal) && row.ordinal > previous,
          `${label} ordinal out of order or invalid: ${row.ordinal} after ${previous}`,
        );
        if (row.ordinal !== previous + 1)
          missing.push(`${label} ordinal gap after ${previous}`);
        previous = row.ordinal;
      }
    }
    need(!missing.length, missing[0]);
    return "every journal has contiguous ordinals starting at one";
  }
  journalTopology(): string {
    if (this.scene.legs.unrelayed.has(this.leg))
      requireFact(!this.transcript.relay, "unexpected relay journal");
    if (this.scene.legs.secondReceiver.has(this.leg)) {
      need(
        this.transcript.receiver2?.length,
        "missing second receiver journal",
      );
      need(this.transcript.driver2?.length, "missing second observer journal");
    } else {
      requireFact(
        !this.transcript.receiver2,
        "unexpected second receiver journal",
      );
      requireFact(
        !this.transcript.driver2,
        "unexpected second observer journal",
      );
    }
    return "journal topology matches the fixture leg";
  }
  relayPairs(): string {
    if (this.scene.legs.unrelayed.has(this.leg))
      return "leg uses a direct connection";
    const relay = this.transcript.relay;
    need(relay?.length, "missing relay journal");
    need(
      relay.some((row) => row.event === "frame"),
      "missing relay frame evidence",
    );
    const deliveries = relay.filter(deliveryRow);
    const timed = relay.some(
      (row) => holds(row, "sent_us") || holds(row, "failed_us"),
    );
    // A journal with none of these fields or rows is from a relay that wrote
    // only frames, and its connections are told apart by position. An
    // undelivered row needs its failure time, so it needs no mention here.
    const numbered =
      timed ||
      relay.some(
        (row) =>
          holds(row, "connection") ||
          holds(row, "error") ||
          row.event === "truncated",
      );
    const directions = ["host-to-receiver", "receiver-to-host"] as const;
    for (const row of deliveries) {
      if (numbered) {
        need(
          finite(row.connection),
          `missing connection on relay ${row.event} row`,
        );
        requireFact(
          row.connection === 1 || (this.leg === "live" && row.connection === 2),
          `unexpected relay connection number ${row.connection}`,
        );
      }
      if (row.event === "truncated") {
        need(
          row.direction && row.bytes_read !== undefined,
          "missing truncated relay frame identity",
        );
        requireFact(
          directions.includes(row.direction) &&
            Number.isSafeInteger(row.bytes_read) &&
            row.bytes_read >= 1,
          "invalid truncated relay frame",
        );
        requireFact(
          !FRAME_FIELDS.some((field) => holds(row, field)),
          "truncated relay row carries frame fields",
        );
        continue;
      }
      const undelivered = row.event === "undelivered";
      need(
        row.direction &&
          (undelivered || row.side) &&
          finite(row.opcode) &&
          finite(row.length) &&
          row.sha256,
        "missing relay frame identity or length/digest",
      );
      requireFact(
        directions.includes(row.direction) &&
          (undelivered
            ? !holds(row, "side")
            : ["received", "forwarded"].includes(row.side!)),
        "invalid relay frame direction or side",
      );
      if (undelivered) need(row.error, "missing undelivered relay frame error");
      const done = undelivered
        ? "failed_us"
        : row.side === "forwarded"
          ? "sent_us"
          : undefined;
      if (done && (timed || undelivered)) {
        const ended = row[done];
        need(
          ended !== undefined && finite(row.t_us),
          `missing ${done} on relay ${row.event} row`,
        );
        requireFact(
          finite(ended) && ended >= row.t_us,
          `relay ${done} is not a time at or after t_us`,
        );
      }
      if (row.record === "transaction")
        need(finite(row.seq), "missing transaction relay frame sequence");
      // Only a string is an identity to compare or to name.
      if (row.stage || row.stream_id)
        need(
          row.stage &&
            typeof row.stage === "string" &&
            row.stream_id &&
            typeof row.stream_id === "string" &&
            finite(row.seq),
          "missing ACK relay frame identity",
        );
    }
    const cut = relay.find((row) => row.event === "cut");
    for (const direction of directions) {
      for (const connection of numbered ? [1, 2] : [undefined]) {
        let pending: RelayRecord | undefined;
        let lastForward = 0;
        let crossedCut = false;
        // An undelivered or truncated row ends its direction of a connection;
        // only a frame cut off while being read can follow a failed delivery.
        let closed: RelayRecord | undefined;
        for (const row of deliveries.filter(
          (r) => r.direction === direction && r.connection === connection,
        )) {
          requireFact(
            !closed ||
              (closed.event === "undelivered" && row.event === "truncated"),
            `relay ${row.event} row follows the ${closed?.event} row that ends its connection's direction`,
          );
          if (row.event === "truncated") {
            closed = row;
            continue;
          }
          if (row.event === "undelivered") closed = row;
          if (row.relay_made) {
            requireFact(
              this.leg === "late-ack-close" &&
                direction === "host-to-receiver" &&
                (row.side === "forwarded" || row.event === "undelivered") &&
                row.opcode === 8 &&
                row.close_code === 1000 &&
                row.length === 2,
              "unexpected relay-made frame",
            );
            continue;
          }
          if (row.side === "received") {
            if (pending) {
              // The downstream pump can read a final frame just as the other
              // pump cuts the socket. The next bridge starts after both exit.
              // A journal with connection numbers records that frame's fate.
              const atCut =
                !numbered &&
                direction === "host-to-receiver" &&
                cut &&
                !crossedCut &&
                lastForward < cut.ordinal &&
                cut.ordinal < row.ordinal;
              need(
                atCut,
                "missing forwarded relay frame before next received frame",
              );
              crossedCut = true;
            }
            pending = row;
            continue;
          }
          need(pending, "missing received relay frame evidence");
          for (const field of [
            "record",
            "seq",
            "stream_id",
            "stage",
            "close_code",
          ] as const) {
            if (pending[field] == null && row[field] == null) continue;
            need(
              pending[field] != null && row[field] != null,
              `missing ${field} on paired relay frame`,
            );
            requireFact(
              pending[field] === row[field],
              "unexpected relay frame change",
            );
          }
          // journal-ordinals answers for an undelivered row without its
          // ordinal. That gap puts no frame out of order.
          const earlier = (ordinal: number) =>
            !finite(row.ordinal) || ordinal < row.ordinal;
          const malformed =
            this.leg === "fault-malformed" &&
            direction === "host-to-receiver" &&
            row.record === "transaction" &&
            row.seq === 2 &&
            relay.some(
              (r) =>
                r.event === "fault" &&
                r.kind === "malformed" &&
                r.transaction === 2 &&
                r.ordinal > pending!.ordinal &&
                earlier(r.ordinal),
            );
          requireFact(
            earlier(pending.ordinal) &&
              pending.opcode === row.opcode &&
              pending.length === row.length &&
              (malformed || pending.sha256 === row.sha256),
            "unexpected relay frame change",
          );
          pending = undefined;
          lastForward = row.ordinal;
        }
        need(
          !numbered || !pending,
          "missing forwarded or undelivered row for a received relay frame",
        );
      }
    }
    // Every rule picks rows by event, so a row under another name is read by
    // none. Judged last: a contradiction among the named rows still fails.
    need(
      relay.every((row) => this.scene.relayEvents.has(row.event)),
      "unknown relay event name",
    );
    return "relay frames pair in each direction with only the declared exceptions";
  }
  relayLeg(): string {
    if (this.scene.legs.unrelayed.has(this.leg))
      return "leg uses a direct connection";
    const relay = this.transcript.relay;
    need(relay?.length, "missing relay journal");
    const connections = this.captureConnections();
    for (const row of relay) {
      if (row.event === "fault") {
        need(row.kind, "missing relay fault kind");
        requireFact(
          (row.kind === "malformed" && this.leg === "fault-malformed") ||
            (row.kind === "drop" && this.leg === "fault-disconnect"),
          "unexpected relay fault marker",
        );
      }
      if (row.event === "cut" || row.event === "cut-armed")
        requireFact(this.leg === "live", "unexpected relay cut marker");
      if (row.event === "submit_prefix" || row.event === "resume")
        requireFact(
          this.scene.legs.late.has(this.leg),
          "unexpected relay late ACK marker",
        );
      const frame = row.event === "frame" || row.event === "undelivered";
      // The connection number indexes the host's connections below.
      if (frame)
        need(
          row.connection === undefined || finite(row.connection),
          `missing connection on relay ${row.event} row`,
        );
      if (frame && row.stream_id) {
        need(
          typeof row.stream_id === "string",
          "missing ACK relay frame identity",
        );
        // A numbered row's ACK is for the stream of its own connection.
        if (row.connection !== undefined) {
          const open = connections[row.connection - 1]?.open;
          need(open?.stream_id, "missing capture open identity");
          requireFact(
            open.stream_id === row.stream_id,
            "relay ACK names unknown stream",
          );
        } else
          requireFact(
            this.transcript.live.some((c) =>
              c.records.some(
                (r) => r.event === "open" && r.stream_id === row.stream_id,
              ),
            ),
            "relay ACK names unknown stream",
          );
      }
    }
    for (const row of relay) {
      if (row.event !== "undelivered" || row.record !== "transaction") continue;
      const stream = connections[(row.connection ?? 0) - 1]?.open?.stream_id;
      requireFact(
        !this.observations.some(
          (r) =>
            r.event === "accepted" &&
            r.stream_id === stream &&
            r.seq === row.seq,
        ),
        `relay did not deliver the transaction of accepted picture ${stream}:${row.seq}`,
      );
    }
    const transactions = relay.filter(
      (r) => r.event === "frame" && r.record === "transaction",
    );
    if (this.leg === "unarmed-peer")
      requireFact(
        !transactions.length,
        "unexpected relay transaction for unarmed peer",
      );
    else if (this.observations.some((r) => r.event === "accepted"))
      need(
        transactions.some(forwardedTransaction),
        "missing relay transaction for accepted picture",
      );
    this.relayTransactions(relay);
    const ackGaps = this.relayAcks(relay);
    // The relay parses each ACK off the receiver's socket. The receiver journals
    // a submitted or unresolved outcome before it reports that picture failed,
    // so a relayed ACK without one contradicts the failure. A receiver that died
    // between the send and its journal write leaves the evidence missing. An ACK
    // whose number is no number names no picture: it is already a gap above.
    for (const row of relay) {
      if (
        row.event !== "frame" ||
        row.direction !== "receiver-to-host" ||
        row.side !== "received" ||
        row.stage !== "submitted" ||
        (row.seq !== undefined && !finite(row.seq))
      )
        continue;
      const rows = this.observations.filter(
        (r) => r.stream_id === row.stream_id,
      );
      if (rows.some((r) => r.seq === row.seq && submittedOutcome(r))) continue;
      const id = `${row.stream_id}:${row.seq}`;
      requireFact(
        !(finite(row.seq) && rows.some((r) => r.failed_seq === row.seq)),
        `relay received a submitted ACK for failed picture ${id}`,
      );
      need(false, `missing receiver outcome for relayed submitted ACK ${id}`);
    }
    need(!ackGaps.length, ackGaps[0]);
    return "relay stream and fault markers belong to the leg";
  }
  // The receiver records its ACK sends in the order it makes them, and the relay
  // reads them off its socket in that order and forwards each once. So a stream's
  // relayed ACKs are the recorded sends, each once, short of a tail the relay
  // never read: the cut, the drop, or a send left unresolved. Every ACK the host
  // recorded crossed the relay. An ACK is a text frame on the connection of its
  // stream, goes from the receiver to the host, and carries its stream, seq and
  // stage together. The receiver holds no byte of a picture before the relay
  // reserved the ordinal of its delivery, so the ACK follows that row, and the
  // relay's receipt where no delivery row is present. The host releases its one
  // send slot on reading the crediting ACK, so the relay receives the next
  // transaction after it forwarded that ACK. Contradictions fail here; gaps are
  // returned, so that the caller's own contradictions are judged first.
  private relayAcks(relay: RelayRecord[]): string[] {
    const gaps: string[] = [];
    const acks = relay.filter(
      (r) =>
        r.event === "frame" &&
        r.direction === "receiver-to-host" &&
        (r.stage !== undefined || r.stream_id !== undefined),
    );
    const identity = (value: unknown) =>
      typeof value === "string" && value !== "";
    const named = acks.filter(
      (r) => identity(r.stream_id) && identity(r.stage) && finite(r.seq),
    );
    // Only an ACK gives a text row its seq.
    const partial = relay.some(
      (r) =>
        (r.event === "frame" || r.event === "undelivered") &&
        known(r, "opcode") === 1 &&
        r.seq !== undefined &&
        !(identity(r.stream_id) && identity(r.stage)),
    );
    if (named.length !== acks.length || partial)
      gaps.push("missing ACK relay frame identity");
    for (const row of relay) {
      if (
        (row.event !== "frame" && row.event !== "undelivered") ||
        (row.stage === undefined && row.stream_id === undefined)
      )
        continue;
      requireFact(
        known(row, "direction") !== "host-to-receiver",
        "relayed ACK was sent to the receiver",
      );
      // The relay reads ACK fields off text frames alone.
      const opcode = known(row, "opcode");
      requireFact(
        !finite(opcode) || opcode === 1,
        "relayed ACK is not a text frame",
      );
    }
    const connections = this.captureConnections();
    // A numbered row names its connection. Where no row does, the relay read
    // every row of a connection on its own side of the cut marker. Undefined
    // where the journal does not say.
    const numbered = relay.some((r) => r.connection !== undefined);
    const cuts = relay
      .filter((r) => r.event === "cut")
      .map((r) => known(r, "ordinal"));
    const connectionOf = (row: RelayRecord): number | undefined => {
      if (numbered)
        return finite(row.connection) ? row.connection - 1 : undefined;
      if (this.leg !== "live") return 0;
      const at = known(row, "ordinal");
      return finite(at) && cuts.every(finite)
        ? cuts.filter((cut) => cut! < at).length
        : undefined;
    };
    // The first ordinal of each transaction's receipt and of its delivery.
    const readAt = new Map<string, number>();
    const forwardedAt = new Map<string, number>();
    // A relay that did not number its rows recorded a finished read before it
    // looked for closing, so the cut connection's receipt can follow the marker.
    // It has no delivery row: the next connection's first read follows it.
    const down = relay.filter(
      (r) =>
        r.event === "cut" ||
        (r.event === "frame" && r.direction === "host-to-receiver"),
    );
    const mark = down.findIndex((r) => r.event === "cut");
    const stale =
      !numbered &&
      mark >= 0 &&
      down[mark + 1]?.side === "received" &&
      down[mark + 2]?.side === "received"
        ? down[mark + 1]
        : undefined;
    for (const row of relay) {
      if (
        row.event !== "frame" ||
        row.direction !== "host-to-receiver" ||
        row.record !== "transaction" ||
        !finite(row.seq)
      )
        continue;
      const side = known(row, "side");
      const index = connectionOf(row);
      const at = known(row, "ordinal");
      if (
        (side !== "received" && side !== "forwarded") ||
        index === undefined ||
        !finite(at)
      )
        continue;
      if (side === "received" && row === stale) continue;
      const rows = side === "received" ? readAt : forwardedAt;
      const key = `${index}:${row.seq}`;
      rows.set(key, Math.min(at, rows.get(key) ?? at));
    }
    for (const row of acks) {
      const index = connectionOf(row);
      if (index === undefined) continue;
      const open = connections[index]?.open;
      const stream = open && known(open, "stream_id");
      // A numbered row's stream is held to its connection by the caller.
      if (
        !numbered &&
        this.leg === "live" &&
        identity(stream) &&
        identity(row.stream_id)
      )
        requireFact(
          row.stream_id === stream,
          "relayed ACK names the stream of the other side of the relay cut",
        );
      const at = known(row, "ordinal");
      const key = finite(row.seq) ? `${index}:${row.seq}` : "";
      const delivered = forwardedAt.get(key) ?? readAt.get(key);
      requireFact(
        delivered === undefined || !finite(at) || at > delivered,
        "relayed ACK precedes the delivery of its transaction",
      );
    }
    for (const [index, { records, open }] of connections.entries()) {
      const stream = open && known(open, "stream_id");
      if (stream === undefined) continue;
      const sends: string[] = [];
      for (const row of this.observations) {
        if (row.event !== "ack_sent" && row.event !== "submit_unresolved")
          continue;
        const stage =
          row.event === "ack_sent" ? known(row, "stage") : "submitted";
        const seq = known(row, "seq");
        if (known(row, "stream_id") === stream && stage && seq !== undefined)
          sends.push(`${seq}:${stage}`);
      }
      const relayed = named.filter((r) => r.stream_id === stream);
      // Each side of the relay is one history of the sends.
      for (const side of ["received", "forwarded"] as const) {
        const seen = new Set<string>();
        // The latest stage of each picture on this side.
        const reached = new Map<number, number>();
        let last = -1;
        for (const row of relayed.filter((r) => r.side === side)) {
          const name = `${stream}:${row.seq} ${row.stage}`;
          const send = `${row.seq}:${row.stage}`;
          const at = sends.indexOf(send);
          // The receiver sends a picture's stages in this order, so their
          // order is judged where a send row is missing too.
          const stage = ACK_STAGES.indexOf(row.stage!);
          requireFact(
            !seen.has(send) &&
              (at < 0 || at > last) &&
              (stage < 0 || stage > (reached.get(row.seq!) ?? -1)),
            `relayed ACK repeated or out of order ${name}`,
          );
          seen.add(send);
          if (stage >= 0) reached.set(row.seq!, stage);
          // A gap on the forwarded side is one of the pairing or of the host.
          if (at < 0) {
            if (side === "received")
              gaps.push(`missing receiver send for relayed ACK ${name}`);
            continue;
          }
          if (side === "received" && at > last + 1)
            gaps.push(`missing relayed ACK before ${name}`);
          last = at;
        }
      }
      for (const ack of records) {
        if (ack.event !== "ack" || typeof ack.stage !== "string") continue;
        const seq = known(ack, "seq");
        if (
          seq !== undefined &&
          !relayed.some(
            (r) =>
              r.side === "forwarded" && r.seq === seq && r.stage === ack.stage,
          )
        )
          gaps.push(
            `missing forwarded relay ACK for host ACK ${stream}:${seq} ${ack.stage}`,
          );
      }
      // Window one: the host forms the next send only once it read the ACK that
      // credits the last one. A resync credits without this rule.
      const formed = records.filter((r) => r.sent);
      for (let i = 1; i < formed.length; i++) {
        const prior = known(formed[i - 1].sent!, "seq");
        const next = known(formed[i].sent!, "seq");
        if (!finite(prior) || !finite(next)) continue;
        const read = readAt.get(`${index}:${next}`);
        if (read === undefined) continue;
        for (const ack of records.slice(
          records.indexOf(formed[i - 1]) + 1,
          records.indexOf(formed[i]),
        )) {
          if (
            ack.event !== "ack" ||
            known(ack, "credited") !== true ||
            known(ack, "seq") !== prior
          )
            continue;
          const stage = known(ack, "stage");
          requireFact(
            !relayed.some((r) => {
              const at = known(r, "ordinal");
              return (
                r.side === "forwarded" &&
                r.seq === prior &&
                r.stage === stage &&
                connectionOf(r) === index &&
                finite(at) &&
                at > read
              );
            }),
            `relay received the transaction of ${stream}:${next} before it forwarded the ACK that released it`,
          );
        }
      }
    }
    return gaps;
  }
  /** The host's connections in the order it opened them. */
  private captureConnections() {
    return this.transcript.live
      .map(({ records }) => ({
        records,
        open: records.find((r) => r.event === "open"),
      }))
      .sort((a, b) => (a.open?.connection ?? 0) - (b.open?.connection ?? 0));
  }
  // Capture journals each send as it enqueues it, and a window of one leaves at
  // most a connection's last send unaccepted. So each connection's forwarded
  // transactions are its host's sends in order, short of at most that last one.
  // An undelivered transaction was read off the host too, so it is held to the
  // same sends, though it never counts as forwarded.
  // A relay row names its connection. Where it does not, the relay forwarded
  // nothing more from a connection after its cut marker.
  private relayTransactions(relay: RelayRecord[]): void {
    const cuts = relay.filter((r) => r.event === "cut");
    if (this.leg === "live") need(cuts.length, "missing relay cut marker");
    const connections = this.captureConnections();
    const read = connections.map((): RelayRecord[] => []);
    for (const row of relay.filter(
      (r) => forwardedTransaction(r) || undeliveredTransaction(r),
    )) {
      // Only a numbered journal has undelivered rows, and there rows of the first
      // connection can follow the cut, so position does not tell.
      need(
        row.event !== "undelivered" || row.connection !== undefined,
        "missing connection on undelivered transaction",
      );
      const index =
        row.connection === undefined
          ? cuts.filter((cut) => cut.ordinal < row.ordinal).length
          : row.connection - 1;
      need(read[index], "missing capture connection for relayed transaction");
      read[index].push(row);
    }
    for (const [index, { records, open }] of connections.entries()) {
      need(open?.stream_id, "missing capture open identity");
      const stream = open.stream_id;
      const sends = records.flatMap((r) => (r.sent ? [r.sent] : []));
      const relayed = new Set<number>();
      let last = 0;
      for (const row of read[index]) {
        need(finite(row.seq), "missing transaction relay frame sequence");
        const id = `${stream}:${row.seq}`;
        const forwarded = row.event === "frame";
        const kind = forwarded ? "relayed" : "undelivered";
        requireFact(
          row.seq > last,
          `relay transaction order differs from the host's sends ${id}`,
        );
        last = row.seq;
        // Never sent is a finding only once every send has a number.
        const reached = sends.some(
          (send) => finite(send.seq) && send.seq >= row.seq!,
        );
        need(
          reached || sends.every((send) => finite(send.seq)),
          `missing host send sequence for ${kind} transaction ${id}`,
        );
        requireFact(
          reached,
          `relay ${forwarded ? "forwarded" : "failed to deliver"} a transaction the host never sent ${id}`,
        );
        const send = sends.find((r) => r.seq === row.seq);
        need(
          send && finite(send.bytes),
          `missing host send for ${kind} transaction ${id}`,
        );
        need(
          forwarded || finite(row.length),
          `missing length of undelivered transaction ${id}`,
        );
        requireFact(
          send.bytes === row.length,
          `${kind} transaction length differs from the host send ${id}`,
        );
        if (forwarded) relayed.add(row.seq);
      }
      const accepted = this.observations.filter(
        (r) => r.event === "accepted" && r.stream_id === stream,
      );
      for (const seq of [
        ...sends.slice(0, -1).map((send) => send.seq),
        ...accepted.map((r) => r.seq!),
      ])
        need(
          relayed.has(seq),
          `missing forwarded relay transaction ${stream}:${seq}`,
        );
    }
  }
  // Refused capture attempts outside an invalid-registration window, whose rows
  // `refusal` judges. A view is registered from the first state row on. On a leg
  // that invalidates, a state row without its cause may open or close the window:
  // until a later row registers or invalidates by name, the side a refusal is on,
  // and so `registered`, is undefined.
  unwindowedRefusals(): { row: HostRecord; registered: boolean | undefined }[] {
    const invalidation = this.scene.legs.invalid.has(this.leg)
      ? this.leg.replace("invalid-", "invalidate-")
      : undefined;
    const rows = [];
    let registered = false;
    let invalid: boolean | undefined = false;
    for (const row of this.host) {
      if (row.event === "state") {
        const cause = known(row, "cause");
        if (invalidation && cause === undefined) invalid = undefined;
        else if (invalidation && cause === invalidation) invalid = true;
        else if (invalid === false || cause === "register") {
          invalid = false;
          registered = true;
        }
      } else if (row.event === "refused" && invalid !== true)
        rows.push({
          row,
          registered: invalid === false ? registered : undefined,
        });
    }
    return rows;
  }
  // The host fails with one error row. Its watchdog row, written once process time
  // reaches the limit, says only that the run was too slow. Any other error row,
  // or a watchdog row earlier than the limit, contradicts a passing run.
  hostFault(): string | undefined {
    for (const row of this.host) {
      if (row.event !== "error") continue;
      if (row.reason !== "five minute watchdog")
        return "host reported an error";
      if (finite(row.us) && row.us < 300_000_000)
        return "host watchdog row is earlier than its five minutes";
    }
    return undefined;
  }
  hostLifecycle(): string {
    const fault = this.hostFault();
    requireFact(!fault, fault ?? "");
    // capture-failure is one failed attempt with the view still registered, exempt
    // only if it published nothing. The fixture registers and writes the state row
    // in one call, so no attempt fails between them. The host frame number rises
    // once per callback and a refused attempt returns before sampling, so no other
    // attempt row shares its frame, whatever the session. A send's row frame is its
    // delivery callback, which may be the refused one: join on the captured frame.
    const refusals = this.unwindowedRefusals();
    const sends = this.transcript.live.flatMap((connection) =>
      connection.records.flatMap((r) => (r.sent ? [r.sent] : [])),
    );
    let unplaced = false;
    for (const { row, registered } of refusals) {
      const reason = known(row, "reason"),
        frame = known(row, "frame");
      if (reason == null) continue;
      if (reason === "capture-failure") {
        unplaced ||= registered === undefined;
        requireFact(
          registered !== false,
          "capture failure with no view registered",
        );
        const attempt = finite(frame)
          ? this.host.filter((r) => r !== row && known(r, "frame") === frame)
          : [];
        requireFact(
          !attempt.some((r) =>
            ["sample", "selected", "sample_dropped"].includes(r.event),
          ),
          "capture failure for an attempt that was sampled or selected",
        );
        requireFact(
          !attempt.some((r) => r.event === "refused"),
          "capture failure for an attempt with another refusal",
        );
        requireFact(
          !finite(frame) || !sends.some((send) => send.sample_frame === frame),
          "capture failure for an attempt that was sent",
        );
        continue;
      }
      const invalidView = reason === "rigid3d-invalid-view";
      requireFact(invalidView, `unexpected capture refusal reason ${reason}`);
      unplaced ||= registered === undefined;
      requireFact(
        registered !== true,
        "capture refused the registered view as invalid",
      );
    }
    const [start, armed, end] = ["start", "armed", "end"].map((event) => {
      const rows = this.host.filter((row) => row.event === event);
      requireFact(rows.length <= 1, `duplicate host ${event}`);
      need(rows.length, `missing host ${event} record`);
      return rows[0];
    });
    requireFact(this.host[0] === start, "host start is not first");
    requireFact(
      this.host.indexOf(armed) < this.host.indexOf(end),
      "host end precedes arm",
    );
    requireFact(end.reason === "disarmed", "host end reason is not disarmed");
    const captureEvents = [
      "state",
      "sample",
      "sample_dropped",
      "selected",
      "refused",
    ];
    for (const row of this.host.slice(0, this.host.indexOf(armed))) {
      requireFact(
        !captureEvents.includes(row.event) && row.event !== "png",
        `${row.event} recorded before host arm`,
      );
    }
    // Quit completes the current engine frame, including input and draw callbacks.
    for (const row of this.host.slice(this.host.indexOf(end) + 1)) {
      requireFact(
        !captureEvents.includes(row.event) &&
          !(row.event === "pick" && row.transition !== "none"),
        `${row.event} recorded after host end`,
      );
    }
    for (const { row } of refusals) {
      need(
        row.reason != null && finite(row.frame) && row.session_id,
        `refused row ${row.ordinal} lacks reason, frame or session`,
      );
      need(
        row.reason !== "capture-failure" ||
          sends.every((send) => finite(send.sample_frame)),
        "missing live send sample frame",
      );
    }
    for (const row of this.host)
      need(
        row.event !== "pick" || typeof known(row, "pressed") === "boolean",
        `pick row ${known(row, "ordinal")} lacks a boolean pressed`,
      );
    need(!unplaced, "missing host/state field cause");
    // Only watchdog rows are left. Their unknown comes last, so that it hides no
    // contradiction found above.
    const watchdog = this.host.filter((r) => r.event === "error");
    need(
      watchdog.every((r) => finite(r.us)),
      "host watchdog row lacks its process time",
    );
    need(!watchdog.length, "host five minute watchdog expired");
    return "host started, armed before capture and completed disarm";
  }
  policies(): string {
    const start = this.host.find((r) => r.event === "start");
    const armed = this.host.find((r) => r.event === "armed");
    need(start && armed, "missing host start/armed records");
    const fields = [
      start.supports_parameters_only,
      start.capture_sample,
      start.capture_selected,
      start.capture_refused,
      start.set_rigid3d_view,
    ];
    if (this.leg === "unarmed-peer") {
      requireFact(
        !start.capture_refused && !start.set_rigid3d_view,
        "rigid3d API exposed without opt-in",
      );
      // The capture singleton offers parametersOnly with or without the
      // opt-in, and the host stops without it.
      requireFact(
        start.supports_parameters_only,
        "host capture capabilities absent",
      );
    } else {
      requireFact(
        fields.every((v) => v === true),
        "host capture capabilities absent",
      );
    }
    requireFact(
      armed.shader_mode === "parametersOnly" && armed.capture_frames,
      "wrong active arm policy",
    );
    if (this.scene.legs.secondReceiver.has(this.leg))
      need(this.transcript.receiver2, "missing receiver policy observation");
    const replayControl =
      this.leg === "fault-submit"
        ? "send-failure"
        : this.leg === "fault-draw"
          ? "draw-failure"
          : this.scene.legs.late.has(this.leg)
            ? "submit-partial-peer-close"
            : "";
    const journals = [
      this.transcript.receiver,
      ...(this.transcript.receiver2 ? [this.transcript.receiver2] : []),
    ];
    for (const rows of journals) {
      const policies = rows.filter((r) => r.event === "policies");
      const policy = policies[0];
      need(policy, "missing receiver policy observation");
      requireFact(
        policies.length === 1,
        "duplicate receiver policy observations",
      );
      requireFact(
        policy.parameters_only && policy.reject_resource_redirects,
        "receiver policies disabled",
      );
      requireFact(
        policy.replay_control === replayControl,
        `wrong receiver replay control ${JSON.stringify(policy.replay_control)}; expected ${JSON.stringify(replayControl)}`,
      );
    }
    // The runner gives the local input option to that one leg.
    const localInput = start.options!.local_input;
    need(
      typeof localInput === "boolean",
      "missing host start option local_input",
    );
    requireFact(
      localInput === (this.leg === "local-reference"),
      "host local input option disagrees with the leg",
    );
    return "host capabilities, active arm and receiver policies recorded";
  }
  submitPicture(row: ReceiverRecord): void {
    const ref = pictureRef(row);
    const id = key(ref);
    const { accepted } = this.joined(row);
    const rows = this.observations.filter((r) => samePicture(r, ref));
    const draws = rows.filter((r) => r.event === "draw");
    const waiting = rows.filter((r) => r.event === "submit_waiting");
    const outcomes = rows.filter(submittedOutcome);
    requireFact(
      !outcomes.length || !rows.some((r) => r.event === "submit_aborted"),
      `submit aborted contradicts recorded outcome for ${id}`,
    );
    requireFact(waiting.length <= 1, `duplicate submit waiting for ${id}`);
    need(draws.length, `missing draw for submitted picture ${id}`);
    requireFact(
      draws.length === 1,
      `duplicate draw for submitted picture ${id}`,
    );
    need(outcomes.length, `missing receiver submitted outcome ${id}`);
    requireFact(
      outcomes.length === 1,
      `duplicate receiver submitted outcome ${id}`,
    );
    const before = (first: ReceiverRecord, second: ReceiverRecord) =>
      first.ordinal < second.ordinal &&
      rows.indexOf(first) < rows.indexOf(second);
    for (const submit of [...waiting, ...outcomes]) {
      need(submit.session_id, `missing submit sample identity for ${id}`);
      requireFact(
        sampleKey(submit) === sampleKey(accepted),
        `submit observation disagrees with accepted sample for ${id}`,
      );
      requireFact(
        before(accepted, draws[0]) && before(draws[0], submit),
        `draw did not precede submit for ${id}`,
      );
    }
    if (waiting.length) {
      requireFact(
        before(waiting[0], outcomes[0]),
        `submit waiting did not precede outcome for ${id}`,
      );
      requireFact(
        rows.every((r) => r.event !== "invalidated" || before(outcomes[0], r)),
        `submit outcome did not precede revocation for ${id}`,
      );
    }
  }
  selectionSends(): void {
    const selections = new Map<string, HostRecord>();
    const connections = new Map(
      this.transcript.live.map(({ records }) => {
        const open = records.find((r) => r.event === "open");
        return [open?.stream_id, { open, records }] as const;
      }),
    );
    for (const row of this.host.filter((r) => r.event === "selected")) {
      need(row.stream_id, "missing selection connection or picture identity");
      const connection = connections.get(row.stream_id);
      requireFact(
        connection?.open?.connection === row.connection,
        "selection disagrees with capture connection",
      );
      const id = streamKey(row);
      requireFact(!selections.has(id), `duplicate selection for ${id}`);
      selections.set(id, row);
      if (row.version == null && row.reason === "sample not retained") {
        // The callback can refer to an evicted sample; the host still journaled it.
        need(row.session_id, "missing selection sample identity");
        need(
          this.host.some(
            (sample) =>
              sample.event === "sample" &&
              sampleKey(sample) === sampleKey(row) &&
              sample.ordinal < row.ordinal,
          ),
          "missing source sample for selection",
        );
      } else this.sampleForSelection(row);
      const sends = connection!.records.filter((r) => r.sent?.seq === row.seq);
      requireFact(sends.length <= 1, `duplicate live send for selection ${id}`);
      need(sends.length, `missing live send for selection ${id}`);
      const sent = sends[0].sent!;
      need(finite(sent.sample_frame), "missing live send sample frame");
      requireFact(
        !sent.dropped && sent.sample_frame === row.frame,
        `live send disagrees with selection sample for ${id}`,
      );
    }
    for (const [stream, { records }] of connections) {
      let full = true;
      for (const row of records) {
        if (row.event === "resync" && row.credited) full = true;
        const sent = row.sent;
        if (!sent) continue;
        need(
          stream && finite(sent.seq) && sent.encoding,
          "missing live send identity or encoding",
        );
        requireFact(
          sent.encoding === (full ? "full" : "patch"),
          "live send encoding disagrees with capture base and resync",
        );
        full = false;
        if (selections.has(streamKey({ stream_id: stream, seq: sent.seq })))
          continue;
        // A refused enqueue does not emit selection, and neither may disarm.
        const refused = records.some(
          (r) =>
            r.event === "error" &&
            r.reason === "send-failed" &&
            r.detail === `the transport refused seq ${sent.seq}`,
        );
        need(
          sent.dropped || refused || finalSendAtDisarm(records, row),
          "missing selection for live send",
        );
      }
    }
  }
  sampleJoin(): string {
    const accepted = this.observations.filter((r) => r.event === "accepted");
    need(accepted.length, "no accepted pictures");
    const streams = new Set<string>();
    for (const row of accepted) {
      this.joined(row);
      const ref = pictureRef(row);
      const stream = JSON.stringify([ref.run, ref.generation, ref.stream_id]);
      if (!streams.has(stream)) {
        requireFact(
          ref.seq === 1 && row.encoding === "full",
          `first accepted picture of ${stream} must be seq 1 full`,
        );
        streams.add(stream);
      }
      const outcomes = this.observations.filter(
        (r) => samePicture(r, ref) && r.ordinal > row.ordinal,
      );
      need(
        outcomes.some((r) => r.event === "ready" || r.event === "invalidated"),
        `missing readiness or revocation for ${key(ref)}`,
      );
      requireFact(
        outcomes.filter((r) => r.event === "ready").length <= 1,
        `duplicate ready for ${key(ref)}`,
      );
    }
    for (const row of this.presented()) {
      const ref = pictureRef(row);
      const joined = this.joined(row);
      requireFact(
        row.ordinal > joined.accepted.ordinal &&
          sampleKey(row) === sampleKey(joined.accepted),
        `presented record disagrees with acceptance ${key(ref)}`,
      );
      if (row.event !== "ready") continue;
      const earlier = this.observations.filter(
        (r) => samePicture(r, ref) && r.ordinal < row.ordinal,
      );
      const draw = earlier.find((r) => r.event === "draw");
      const submitted = earlier.find(
        (r) => r.event === "ack_sent" && r.stage === "submitted",
      );
      need(
        draw && submitted,
        `missing draw or submitted before ready ${key(ref)}`,
      );
      requireFact(
        draw.ordinal < submitted.ordinal &&
          draw.png === row.png &&
          !earlier.some((r) => r.event === "invalidated"),
        `ready published without a current successful draw ${key(ref)}`,
      );
    }
    need(this.ready().length, "no ready picture");
    this.submittedAcks();
    const checked = new Set<string>();
    for (const row of this.observations) {
      if (row.event !== "submit_waiting" && !submittedOutcome(row)) continue;
      const id = key(pictureRef(row));
      if (checked.has(id)) continue;
      this.submitPicture(row);
      checked.add(id);
    }
    this.selectionSends();
    // After every contradiction above: a history cut short must not pass.
    const causes = this.scene.causes(this.leg);
    need(
      this.stateRows.length >= causes.length,
      `missing host state ${causes[this.stateRows.length]}`,
    );
    return `${accepted.length} accepted and ${this.ready().length} ready pictures joined`;
  }
  receiverSessions(): string {
    for (const [rows, run] of [
      [this.transcript.receiver, "receiver"],
      [this.transcript.receiver2 ?? [], "receiver-2"],
    ] as const) {
      if (!rows.length) continue;
      const policy = rows.find((r) => r.event === "policies");
      need(policy, "missing receiver policy before session");
      requireFact(
        policy === rows[0],
        "receiver policy must precede session and other observations",
      );
      let session: ReceiverRecord | undefined;
      for (const row of rows) {
        need(row.run, `missing receiver journal run on ${row.event}`);
        requireFact(
          row.run === run,
          `receiver journal run disagrees on ${row.event}`,
        );
        if (row.event === "session") {
          need(
            row.session_id && row.stream_id,
            "missing receiver session identity",
          );
          requireFact(
            !session || row.generation! > session.generation!,
            "receiver session generation did not advance",
          );
          session = row;
        } else if (row.event === "accepted") {
          if (!session || session.generation !== row.generation) {
            requireFact(
              !rows.some(
                (r) =>
                  r.event === "session" &&
                  r.generation === row.generation &&
                  r.ordinal > row.ordinal,
              ),
              "receiver session follows acceptance",
            );
            need(session, "missing receiver session for acceptance");
          }
          need(
            row.session_id && row.stream_id,
            "missing receiver session identity on acceptance",
          );
          requireFact(
            row.generation === session.generation &&
              row.session_id === session.session_id &&
              row.stream_id === session.stream_id,
            "receiver session identity disagrees with acceptance",
          );
        }
      }
    }
    return "receiver policies and session identities precede their pictures";
  }
  receiverStages(): string {
    const prerequisites: Record<string, string> = {
      received: "accepted",
      applied: "received",
      draw: "applied",
      draw_paused: "applied",
      submitted: "draw",
      submit_waiting: "draw",
      submit_probe: "draw",
      submit_race_poll: "draw",
      submit_deadline_held: "draw",
      submit_aborted: "draw",
      submit_unresolved: "draw",
      ready: "submitted",
    };
    const unique = [
      "accepted",
      "received",
      "applied",
      "draw",
      "submitted",
      "ready",
    ];
    for (const rows of [
      this.transcript.receiver,
      this.transcript.receiver2 ?? [],
    ]) {
      const pictures = new Map<string, Map<string, ReceiverRecord[]>>();
      let current: ReceiverRecord | undefined;
      for (const row of rows) {
        if (row.event === "invalidated") {
          current = undefined;
          continue;
        }
        // ACK stages are words of ack_sent: a row under one as its event name
        // is under an unknown name, not a second stage row. A name that is no
        // text stays with the code below.
        if (
          typeof row.event === "string" &&
          !this.scene.receiverEvents.has(row.event)
        )
          continue;
        let stage = row.event;
        if (stage === "ack_sent") {
          requireFact(
            ["received", "applied", "submitted"].includes(row.stage!),
            "invalid receiver ACK stage",
          );
          stage = row.stage!;
        }
        if (stage !== "accepted" && !Object.hasOwn(prerequisites, stage))
          continue;
        for (const field of ["run", "generation", "stream_id", "seq"] as const)
          need(
            row[field] != null && row[field] !== "",
            `missing receiver stage ${field} on ${stage}`,
          );
        const ref = pictureRef(row);
        if (stage === "accepted") current = row;
        else {
          if (!current) {
            requireFact(
              !rows.some((r) => r.event === "accepted" && samePicture(r, ref)),
              "receiver stage order: acceptance is not current",
            );
            need(current, "missing acceptance for receiver stage");
          }
          requireFact(
            samePicture(row, pictureRef(current)),
            "receiver stage disagrees with current picture",
          );
        }
        const id = key(ref);
        const stages = pictures.get(id) ?? new Map<string, ReceiverRecord[]>();
        const observations = stages.get(stage) ?? [];
        observations.push(row);
        stages.set(stage, observations);
        pictures.set(id, stages);
      }
      for (const [id, stages] of pictures) {
        for (const stage of unique)
          requireFact(
            (stages.get(stage)?.length ?? 0) <= 1,
            `duplicate receiver stage ${stage} for ${id}`,
          );
        for (const [stage, observations] of stages) {
          const expected = prerequisites[stage];
          if (!expected) continue;
          const prior = stages.get(expected)?.[0];
          need(
            prior,
            `missing receiver stage ${expected} before ${stage} for ${id}`,
          );
          requireFact(
            observations.every((row) => prior.ordinal < row.ordinal),
            `receiver stage order: ${expected} must precede ${stage} for ${id}`,
          );
        }
      }
    }
    // Every rule picks rows by event, so a row under another name is read by
    // none. Judged last: a contradiction among the named rows still fails. A
    // row with no usable name is the reader's gap.
    for (const { event } of this.observations)
      if (typeof event === "string" && event !== "")
        need(
          this.scene.receiverEvents.has(event),
          `unknown receiver event name ${JSON.stringify(event)}`,
        );
    return "observed receiver stages follow acceptance, received, applied, draw and submitted order";
  }
  receiverRevocations(): string {
    // The receiver reads packets only while its socket is open, and publishes
    // no readiness on a connection whose end record it has read.
    for (const rows of [
      this.transcript.receiver,
      this.transcript.receiver2 ?? [],
    ]) {
      const closed = new Set<number>();
      const ended = new Set<number>();
      for (const row of rows) {
        const generation = known(row, "generation");
        if (!finite(generation)) continue;
        if (row.event === "end_read") {
          requireFact(
            !closed.has(generation),
            "end read after the receiver's socket had closed",
          );
          // The host sends one end per connection and the receiver writes one
          // row for each it reads.
          requireFact(
            !ended.has(generation),
            "end read twice on one connection",
          );
          ended.add(generation);
        } else if (row.event === "ready")
          requireFact(
            !ended.has(generation),
            "ready published after the end was read on its connection",
          );
        else if (
          row.event === "submit_unresolved" ||
          (row.event === "submit_race_poll" && known(row, "open") === false)
        )
          closed.add(generation);
      }
    }
    for (const rows of [
      this.transcript.receiver,
      this.transcript.receiver2 ?? [],
    ]) {
      let current: ReceiverRecord | undefined;
      let session: ReceiverRecord | undefined;
      let replacement: ReceiverRecord | undefined;
      let endGeneration: number | undefined;
      let endRevoked = false;
      for (const row of rows) {
        if (row.event === "session" || row.event === "accepted") {
          if (current) {
            const prior = pictureRef(current);
            requireFact(
              !rows.some(
                (later) =>
                  later.ordinal > row.ordinal &&
                  later.event === "invalidated" &&
                  samePicture(later, prior),
              ),
              "receiver replacement revocation followed the next picture or session",
            );
            need(
              false,
              "missing receiver replacement revocation before next picture or session",
            );
          }
          if (row.event === "session") {
            session = row;
            replacement = undefined;
          } else {
            if (replacement)
              requireFact(
                row.seq === replacement.next_seq &&
                  row.generation === replacement.generation &&
                  row.stream_id === replacement.stream_id,
                "receiver replacement disagrees with the next acceptance",
              );
            replacement = undefined;
            current = row;
          }
        } else if (row.event === "end_read") {
          if (endGeneration !== row.generation) endRevoked = false;
          endGeneration = row.generation;
        } else if (row.event === "invalidated") {
          const endSeen =
            endGeneration !== undefined && row.generation === endGeneration;
          need(row.reason, "missing receiver revocation reason");
          for (const field of [
            "run",
            "generation",
            "session_id",
            "stream_id",
          ] as const) {
            const expected =
              current ??
              (session && row.generation === session.generation
                ? session
                : undefined);
            if (expected) {
              need(
                row[field] != null && row[field] !== "",
                `missing receiver revocation ${field}`,
              );
              requireFact(
                row[field] === expected[field],
                `receiver revocation disagrees on ${field}`,
              );
            }
          }
          if (current) {
            need(finite(row.seq), "missing receiver revocation seq");
            requireFact(
              row.seq === current.seq,
              "receiver revocation disagrees with current seq",
            );
          } else {
            requireFact(
              row.seq == null,
              "receiver revocation disagrees with absent current picture",
            );
          }
          if (endSeen) {
            requireFact(
              row.reason === "end" && !endRevoked,
              "receiver revocation disagrees with recorded end",
            );
            endRevoked = true;
          } else if (row.reason === "end") {
            need(false, "missing receiver revocation end read");
          }
          if (row.reason === "replacement") {
            requireFact(current, "receiver replacement has no current picture");
            need(finite(row.next_seq), "missing receiver replacement next_seq");
            replacement = row;
          } else {
            requireFact(
              row.next_seq == null || endSeen,
              "receiver revocation disagrees with replacement reason",
            );
            replacement = undefined;
          }
          current = undefined;
        }
      }
    }
    // A process can be stopped after its last observation, before the next revocation.
    if (this.leg === "unarmed-peer") {
      const revoked = this.transcript.receiver.find(
        (r) => r.event === "invalidated",
      );
      need(revoked, "missing receiver revocation for unarmed refusal");
      requireFact(
        revoked.generation === 1 &&
          revoked.session_id === null &&
          revoked.stream_id === "" &&
          revoked.reason === "host-error",
        "receiver revocation disagrees with refusal before session",
      );
    }
    return "receiver revocations identify the current picture and precede replacement";
  }
  receiverMetadata(): string {
    const pictureEvents = new Set([
      "accepted",
      "ack_sent",
      "draw",
      "ready",
      "draw_paused",
      "submit_waiting",
      "submit_probe",
      "submit_race_poll",
      "submit_deadline_held",
      "submit_aborted",
      "submit_unresolved",
      ...this.scene.pictureRowEvents,
    ]);
    const fields = [
      "frame",
      "session_id",
      "encoding",
      "record_sha256",
      "viewport",
      "camera",
      this.scene.placementField,
    ] as const;
    for (const rows of [
      this.transcript.receiver,
      this.transcript.receiver2 ?? [],
    ]) {
      const accepted = new Map(
        rows
          .filter((r) => r.event === "accepted" && hasPictureIdentity(r))
          .map((r) => [key(pictureRef(r)), r]),
      );
      const draws = new Map(
        rows
          .filter((r) => r.event === "draw" && hasPictureIdentity(r))
          .map((r) => [key(pictureRef(r)), r]),
      );
      for (const row of rows) {
        // End and revocation can carry just the session key when no picture is current.
        const conditionalPicture =
          (row.event === "end_read" || row.event === "invalidated") &&
          (row.seq != null ||
            row.frame != null ||
            row.record_sha256 != null ||
            row.camera != null ||
            this.scene.placement(row) != null ||
            row.png != null);
        if (!pictureEvents.has(row.event) && !conditionalPicture) continue;
        for (const field of [
          "run",
          "generation",
          "stream_id",
          "seq",
          "session_id",
          "frame",
        ] as const)
          need(
            row[field] != null && row[field] !== "",
            `missing receiver picture ${field} on ${row.event} ${row.ordinal}`,
          );
        const id = key(pictureRef(row));
        const original = accepted.get(id);
        need(original, `missing receiver acceptance for ${row.event} ${id}`);
        for (const field of fields) {
          if (row.event === "accepted" || row.event === "draw")
            need(
              row[field] != null && row[field] !== "",
              `missing receiver ${field} on ${row.event} ${id}`,
            );
          if (row[field] == null) continue;
          need(
            original[field] != null && original[field] !== "",
            `missing receiver acceptance ${field} for ${id}`,
          );
          requireFact(
            isDeepStrictEqual(row[field], original[field]),
            `receiver metadata disagrees on ${field} for ${row.event} ${id}`,
          );
        }
        if (
          row.png != null &&
          row.event !== "draw" &&
          !this.scene.pictureRowEvents.has(row.event)
        ) {
          const draw = draws.get(id);
          need(draw?.png, `missing receiver draw PNG for ${id}`);
          requireFact(
            row.png === draw.png,
            `receiver metadata disagrees on png for ${row.event} ${id}`,
          );
        }
      }
    }
    return "picture identity and recorded metadata agree with acceptance and draw";
  }
  hostAcks(): string {
    const stages = ACK_STAGES;
    for (const { records } of this.transcript.live) {
      const open = records.find((r) => r.event === "open");
      const sends = records.filter((r) => r.sent && !r.sent.dropped);
      const acks = records.filter(
        (r) => r.event === "ack" && !(r.stage == null && r.reason === "coding"),
      );
      const bySeq = new Map<number, LiveRecord[]>();
      for (const ack of acks) {
        need(
          ack.stream_id && ack.stage != null && open?.stream_id,
          "missing host ACK fields",
        );
        requireFact(
          ack.stream_id === open.stream_id,
          "host ACK on wrong connection",
        );
        requireFact(stages.includes(ack.stage), "invalid host ACK stage");
        requireFact(
          ack.ignored === null || ack.ignored === "closing",
          "invalid host ACK ignored reason",
        );
        requireFact(
          ack.credited === (ack.stage === "submitted" && ack.ignored === null),
          "invalid host ACK credit",
        );
        const send = sends.find((r) => r.sent?.seq === ack.seq);
        // Unsent is a finding only once every send has a number.
        const reached = sends.some(
          (r) => finite(r.sent?.seq) && r.sent.seq >= ack.seq!,
        );
        need(
          reached || sends.every((r) => finite(r.sent?.seq)),
          "missing host send sequence",
        );
        requireFact(reached, "host ACK names unsent picture");
        need(send, "missing host ACK send evidence");
        requireFact(
          records.indexOf(send) < records.indexOf(ack),
          "host ACK precedes its send",
        );
        const earlier = bySeq.get(ack.seq!) ?? [];
        requireFact(
          !earlier.some((r) => r.stage === ack.stage),
          "duplicate host ACK stage",
        );
        requireFact(
          earlier.every(
            (r) => stages.indexOf(r.stage!) < stages.indexOf(ack.stage!),
          ),
          "host ACK stage order is reversed",
        );
        earlier.push(ack);
        bySeq.set(ack.seq!, earlier);
        const receiver = this.observations.filter(
          (r) =>
            r.stream_id === ack.stream_id &&
            r.seq === ack.seq &&
            ((r.event === "ack_sent" && r.stage === ack.stage) ||
              (ack.stage === "submitted" && r.event === "submit_unresolved")),
        );
        need(receiver.length, "missing receiver stage for host ACK");
        requireFact(
          receiver.length === 1,
          "ambiguous receiver stage for host ACK",
        );
      }
      for (const rows of bySeq.values()) {
        for (const ack of rows) {
          need(
            stages
              .slice(0, stages.indexOf(ack.stage!))
              .every((stage) => rows.some((r) => r.stage === stage)),
            "missing earlier host ACK stage",
          );
        }
      }
      // A new send at window one requires the previous slot to have returned.
      // Capture journals the reply that returns it before it forms the next
      // send, so a credit found only after that send contradicts it.
      for (let i = 1; i < sends.length; i++) {
        const prior = sends[i - 1];
        const next = sends[i];
        const credits = (r: LiveRecord) =>
          (r.event === "ack" || r.event === "resync") &&
          r.seq === prior.sent?.seq &&
          r.credited === true;
        const from = records.indexOf(prior) + 1;
        const to = records.indexOf(next);
        if (records.slice(from, to).some(credits)) continue;
        requireFact(
          !records.slice(to + 1).some(credits),
          "host sent the next picture before the previous credit",
        );
        need(false, "missing host ACK credit before next send");
      }
    }
    return "host ACK stages name sent pictures and agree with receiver observations";
  }
  hostAckSummary(): string {
    for (const { records, acks_ignored } of this.transcript.live) {
      need(finite(acks_ignored), "missing ignored ACK count summary");
      const replies = records.filter(
        (r) => r.event === "ack" || r.event === "resync",
      );
      requireFact(
        acks_ignored === replies.filter((r) => r.ignored !== null).length,
        "ignored ACK count disagrees with capture rows",
      );
    }
    return "ignored ACK counts match capture rows";
  }
  submittedAcks(): void {
    const seen = new Set<string>();
    for (const { records } of this.transcript.live) {
      const acks = records.filter(
        (r) => r.event === "ack" && r.stage === "submitted",
      );
      const open = records.find((r) => r.event === "open");
      const end = records.find((r) => r.event === "end");
      for (const ack of acks) {
        const id = streamKey(ack);
        requireFact(!seen.has(id), `duplicate host submitted ACK ${id}`);
        seen.add(id);
      }
      for (const ack of acks) {
        const id = streamKey(ack);
        need(
          ack.stream_id && open?.stream_id,
          `missing submitted ACK connection identity ${id}`,
        );
        requireFact(
          ack.stream_id === open.stream_id,
          `host submitted ACK on wrong connection ${id}`,
        );
        const afterEnd = !!end && records.indexOf(end) < records.indexOf(ack);
        if (afterEnd) {
          requireFact(
            !ack.credited,
            `credited submitted ACK after host end ${id}`,
          );
        }
        const sessions = this.observations.filter(
          (r) => r.event === "session" && r.stream_id === ack.stream_id,
        );
        need(
          sessions.length,
          `missing receiver session for submitted ACK ${id}`,
        );
        requireFact(sessions.length === 1, `ambiguous receiver session ${id}`);
        const session = sessions[0];
        need(session.run, `missing receiver generation ${id}`);
        const ref: PictureRef = {
          run: session.run,
          generation: session.generation!,
          stream_id: ack.stream_id,
          seq: ack.seq!,
        };
        const rows = this.observations.filter((r) => samePicture(r, ref));
        const submitted = rows.filter(
          (r) => r.event === "ack_sent" && r.stage === "submitted",
        );
        const unresolved = rows.filter((r) => r.event === "submit_unresolved");
        need(
          submitted.length + unresolved.length,
          `missing receiver submitted outcome ${key(ref)}`,
        );
        requireFact(
          submitted.length + unresolved.length === 1,
          `duplicate receiver submitted outcome ${key(ref)}`,
        );
        if (unresolved.length) {
          // The host credits no unresolved send, with or without its end row.
          requireFact(
            known(ack, "credited") !== true,
            `host credited an unresolved ACK ${key(ref)}`,
          );
          need(end, `missing host end for unresolved ACK ${key(ref)}`);
          need(
            finite(end.t_us),
            `missing host closing ACK evidence ${key(ref)}`,
          );
          requireFact(
            afterEnd &&
              end.t_us <= ack.t_us! &&
              ack.ignored === "closing" &&
              ack.credited === false &&
              !rows.some((r) => r.event === "ready"),
            `unresolved ACK was not ignored after host end without readiness ${key(ref)}`,
          );
        }
      }
    }
  }
  sourceSamples(): string {
    let current: HostRecord | undefined;
    let session: string | undefined;
    let frameOffset: number | undefined;
    let lastFrame = -1;
    const samples = new Map<string, HostRecord>();
    const selected = new Set<string>();
    const dropped = new Set<string>();
    for (const row of this.host) {
      if (row.event === "state") {
        current = row;
        continue;
      }
      if (!["sample", "selected", "sample_dropped"].includes(row.event))
        continue;
      need(
        row.session_id && finite(row.frame),
        "missing source sample session/frame",
      );
      requireFact(
        !session || row.session_id === session,
        "source sample session disagrees within the fixed view",
      );
      const id = sampleKey(row);
      if (row.event === "sample") {
        need(
          current && finite(current.version) && finite(row.version),
          "missing source sample current state version",
        );
        requireFact(
          row.version === current.version,
          "source sample version disagrees with current state",
        );
        need(finite(row.process_frame), "missing source sample process frame");
        // Capture counts the same main-loop iterations as the host's process frame.
        const offset = row.frame - row.process_frame;
        requireFact(
          Number.isSafeInteger(row.frame) &&
            row.frame > lastFrame &&
            (frameOffset === undefined || offset === frameOffset),
          "source sample frame disagrees with capture callback order",
        );
        session = row.session_id;
        frameOffset = offset;
        lastFrame = row.frame;
        requireFact(
          this.state(current.version).valid &&
            this.scene.sameWorld(
              this.scene.worldOf(row),
              this.scene.worldOf(current),
            ),
          "source sample world disagrees with current state",
        );
        samples.set(id, row);
      } else {
        const sample = samples.get(id);
        if (row.event === "sample_dropped") {
          need(finite(row.version), "missing source sample drop version");
          need(sample, "missing source sample for drop");
          requireFact(
            row.version === sample.version,
            "source sample drop version disagrees",
          );
          requireFact(
            !selected.has(id),
            "source sample drop names a selected sample",
          );
          requireFact(!dropped.has(id), "duplicate source sample drop");
          dropped.add(id);
        } else {
          requireFact(
            sample ||
              !this.host.some(
                (later) => later.event === "sample" && sampleKey(later) === id,
              ),
            "source sample selection precedes sample",
          );
          need(sample, "missing source sample for selection");
          if (row.version != null) {
            requireFact(
              !dropped.has(id),
              "source sample selection names a dropped sample as retained",
            );
            requireFact(
              row.version === sample.version,
              "source sample selection version disagrees",
            );
          }
          selected.add(id);
        }
      }
    }
    return "all source samples identify the current host state and their retained disposition";
  }
  worldBinding(): string {
    // Every state and sample row carries the scene's live content. What a row
    // lacks is unknown, held back so that a contradiction anywhere here fails.
    const missing: string[] = [];
    const verify = (run: () => void) => {
      try {
        run();
      } catch (error) {
        if (!(error instanceof Judgment) || error.verdict !== "unknown")
          throw error;
        missing.push(error.message);
      }
    };
    this.scene.checkContent(
      this.host,
      (version) => this.state(version).world,
      this.leg,
      verify,
    );
    const accepted = this.observations.filter((r) => r.event === "accepted");
    need(accepted.length, "no accepted world poses");
    for (const row of accepted) {
      const joined = this.joined(row);
      need(
        poseValid(row.camera) && Array.isArray(this.scene.placement(row)),
        `missing accepted poses ${row.seq}`,
      );
      const sample = this.scene.worldOf(joined.sample);
      requireFact(
        joined.state.valid && this.scene.sameWorld(sample, joined.state.world),
        `actual sample ${joined.sample.frame} differs from scripted state ${this.scene.stepName(joined.state.step)}`,
      );
      requireFact(
        samePose(row.camera, sample.camera) &&
          this.scene.placementMatches(row, sample),
        `accepted world differs from actual sample ${row.seq}`,
      );
      requireFact(
        row.viewport?.[0] === WIDTH && row.viewport?.[1] === HEIGHT,
        `wrong accepted viewport ${row.seq}`,
      );
      for (const later of this.presented().filter((r) =>
        samePicture(r, pictureRef(row)),
      )) {
        need(
          poseValid(later.camera) && Array.isArray(this.scene.placement(later)),
          `missing presented pose ${row.seq}`,
        );
        requireFact(
          samePose(row.camera, later.camera) &&
            this.scene.samePlacement(row, later),
          `presented metadata differs from acceptance ${row.seq}`,
        );
      }
    }
    for (const state of this.states().values())
      if (state.valid) {
        requireFact(
          this.scene.sameWorld(this.scene.worldOf(state.row), state.world),
          `host state ${state.row.version} differs from scripted state`,
        );
        need(
          typeof state.row.adapter_result === "boolean",
          `missing adapter result for state ${state.row.version}`,
        );
        requireFact(
          state.row.adapter_result === true,
          `adapter rejected valid state ${state.row.version}`,
        );
      }
    if (missing.length) throw new Judgment("unknown", missing[0]);
    return `${accepted.length} accepted worlds match independently modeled actual samples`;
  }
  hostPngs(): string {
    let previous = 0;
    for (const row of this.host.filter((record) => record.event === "png")) {
      need(
        finite(row.frame) && finite(row.process_frame),
        "missing host PNG frame",
      );
      requireFact(
        row.frame === row.process_frame,
        "host PNG frame disagrees with post-draw callback",
      );
      need(finite(row.version), "missing host PNG version");
      const state = this.state(row.version).row;
      requireFact(
        state.ordinal < row.ordinal,
        "host PNG precedes state it depicts",
      );
      // Pre-draw captures the version; post-draw can publish it later.
      requireFact(row.version > previous, "host PNG version did not advance");
      previous = row.version;
    }
    return "host PNGs follow their state records and identify their post-draw frames";
  }
  transitions(): string {
    const expectedLast = this.script.finalStep;
    const clicks = this.scene.legs.click.has(this.leg);
    const valid = [...this.states().values()].filter((s) => s.valid);
    requireFact(
      valid.every((s) => s.step <= expectedLast),
      "host changed to an unrequested state",
    );
    if (clicks)
      requireFact(
        valid.at(-1)?.step === expectedLast,
        "missing scripted host transition",
      );
    let previous = -2;
    const seen = new Set<number>();
    const name = (step: number) => this.scene.stepName(step);
    for (const row of this.presented()) {
      const state = this.joined(row).state;
      requireFact(
        state.valid && state.step >= previous && state.step <= expectedLast,
        `unlisted or regressed presented state ${name(state.step)} after ${name(previous)}`,
      );
      previous = state.step;
      seen.add(state.step);
    }
    need(seen.size, "no presented transitions");
    const needShown = () => {
      for (const step of this.script.shows)
        need(seen.has(step), `missing presented state ${name(step)}`);
    };
    if (clicks) needShown();
    else if (!this.scene.legs.fault.has(this.leg)) {
      need(seen.has(0), "missing initial picture");
      needShown();
    }
    return `presented state order ${[...seen].map(name).join(", ")}`;
  }

  /**
   * The capture queues a source's opening, messages and closure in order. A
   * closure is not required, and a source may open without sending.
   */
  trackLife(messages: HostRecord[], source: HostRecord["source"]): void {
    const life = this.host.filter(
      (r) => r.event === "track_opened" || r.event === "track_closed",
    );
    for (const row of life) {
      requireFact(
        row.source === source,
        `${row.event} source disagrees with the input messages`,
      );
    }
    need(
      life.some((r) => r.event === "track_opened"),
      "missing track_opened for the input messages",
    );
    requireFact(
      life[0].event === "track_opened",
      "track closed before it opened",
    );
    for (const message of messages) {
      const last = life.filter((r) => r.ordinal < message.ordinal).at(-1);
      requireFact(last, "input message preceded its track opening");
      requireFact(
        last!.event === "track_opened",
        "input message followed its track closure",
      );
    }
  }

  trackPairs(): string {
    const messages = this.host.filter((r) => r.event === "track_message");
    const received = this.host.filter((r) => r.event === "track_received");
    if (
      this.leg === "local-reference" ||
      this.leg === "pose" ||
      this.leg === "no-send"
    ) {
      requireFact(
        !messages.length && !received.length && !this.sends.length,
        "unexpected track payload on a no-writer leg",
      );
      return "no track payloads";
    }
    need(this.transcript.driver.length, "missing driver journal");
    if (!this.sends.length && !messages.length && !received.length) {
      need(
        this.host.some((r) => r.event === "end"),
        "missing host end for zero payloads",
      );
      requireFact(
        !this.scene.legs.click.has(this.leg),
        "click leg sent no payloads",
      );
      return "no track payloads";
    }
    need(
      messages.length && received.length && this.sends.length,
      "missing one side of the track journal",
    );
    const sources = new Set(messages.map((r) => r.source));
    requireFact(sources.size === 1, "more than one input source");
    const source = messages[0].source;
    this.trackLife(messages, source);
    const pairs = new Map<number, HostRecord>();
    for (const r of received) {
      requireFact(
        r.source === source && !pairs.has(r.source_ordinal!),
        `duplicate or foreign received ordinal ${known(r, "source_ordinal")}`,
      );
      requireFact(
        r.bytes! > 0 && r.result === "",
        `failed injection at source ordinal ${known(r, "source_ordinal")}: ${known(r, "result")}`,
      );
      pairs.set(r.source_ordinal!, r);
    }
    let last = 0;
    for (const r of messages) {
      need(
        finite(r.seq) && finite(r.epoch) && r.kind,
        "incomplete track_message",
      );
      requireFact(
        r.source_ordinal === last + 1,
        `lost, duplicate or out-of-order message ordinal ${r.source_ordinal} after ${last}`,
      );
      last = r.source_ordinal!;
      need(pairs.has(last), `missing received callback for message ${last}`);
    }
    need(
      pairs.size === messages.length,
      "received callback has no message pair",
    );
    requireFact(
      messages.length === this.sends.length,
      `outbound ${this.sends.length} messages, host observed ${messages.length}`,
    );
    let seq = -1;
    const epoch = messages[0].epoch;
    for (let i = 0; i < messages.length; i++) {
      const m = messages[i],
        send = this.sends[i];
      need(send.kind, "incomplete outbound payload");
      requireFact(
        m.seq === send.seq &&
          m.kind === send.kind &&
          m.epoch === send.epoch &&
          m.epoch === epoch &&
          send.seq! > seq,
        `outbound and received order/seq/kind/epoch disagree at message ${i + 1}`,
      );
      requireFact(
        i === 0 ? send.kind === "hello" : send.kind !== "hello",
        "expected one initial input hello",
      );
      seq = send.seq!;
    }
    return `${messages.length} successful per-source pairs match the outbound sequence`;
  }
  gestureSends(): DriverRecord[] {
    return this.sends.filter(
      (r) => r.kind === "move" || r.kind === "down" || r.kind === "up",
    );
  }
  ingress(): HostRecord[] {
    return this.host.filter((r) => r.event === "ingress");
  }
  presses(): HostRecord[] {
    return this.host.filter(
      (r) => r.event === "pick" && known(r, "pressed") === true,
    );
  }
  // A down or up is proved by its button and pressed fields; a kind label only
  // has to agree with them. A motion holds no button.
  ingressKind(row: HostRecord): InputKind {
    const { kind, button, pressed } = row;
    const at = `ingress ordinal ${known(row, "ordinal")}`;
    if (kind === "move") {
      requireFact(
        button === 0 && !pressed,
        `${at} move carries a button or a press`,
      );
      return "move";
    }
    requireFact(button === 1, `${at} button ${button} is not the left button`);
    const derived = pressed ? "down" : "up";
    requireFact(
      kind === derived,
      `${at} kind ${kind} disagrees with button/pressed`,
    );
    return derived;
  }
  private unclassifiedPicks(): HostRecord[] {
    return this.host.filter(
      (r) => r.event === "pick" && typeof known(r, "pressed") !== "boolean",
    );
  }
  /**
   * With a pick that lacks a boolean pressed, the count and order of the presses
   * cannot be enforced. Fails only what no reading of such picks explains: the
   * classified presses must be an ordered part of the leg's scripted ones, and
   * the other picks must be able to supply the rest. A transition of "none" says
   * the pick changed nothing, so it is none of those. With `countChanges` the
   * state history must also hold the scripted transitions.
   */
  private unclassifiedPresses(
    centerStuck: boolean,
    countChanges = false,
  ): never {
    const presses = this.presses();
    const unclassified = this.unclassifiedPicks();
    const { points, recipients } = this.script;
    const count = points.length;
    requireFact(
      presses.length +
        unclassified.filter((r) => known(r, "transition") !== "none").length >=
        count,
      `fewer than ${count} picks for ${count} scripted presses`,
    );
    // A pick that changed state can only be a press.
    requireFact(
      presses.length +
        unclassified.filter((r) => finite(known(r, "transition"))).length <=
        count,
      `more than ${count} picks are presses or changed state`,
    );
    const fits = (press: HostRecord, slot: number, state?: HostRecord) => {
      const point = centerStuck && slot === 2 ? [320, 180] : points[slot];
      const recipient = known(press, "recipient");
      // A field one of the two rows lacks contradicts nothing.
      const transition = known(press, "transition");
      const button = known(press, "button");
      const position = known(press, "position");
      const otherFrame = (field: "process_frame" | "physics_frame") => {
        const own = known(press, field),
          its = state && known(state, field);
        return finite(own) && finite(its) && own !== its;
      };
      return (
        transition !== "none" &&
        (recipient === undefined || recipient === recipients[slot]) &&
        (!finite(button) || button === 1) &&
        (!Array.isArray(position) ||
          position.length !== 2 ||
          !position.every(finite) ||
          position.every((v, j) => Math.abs(v - point[j]) <= 0.5)) &&
        (!finite(transition) ||
          !state ||
          transition === known(state, "version")) &&
        !otherFrame("process_frame") &&
        !otherFrame("physics_frame")
      );
    };
    // The host writes a numeric transition for a press alone, so a pick without
    // pressed that carries one answers for it as a press does.
    const certain = this.host.filter((r) => {
      if (r.event !== "pick") return false;
      const pressed = known(r, "pressed");
      return pressed ?? finite(known(r, "transition"));
    });
    const ordered = (changed: StateExpectation[]) => {
      let slot = 0;
      for (const press of certain) {
        while (slot < count && !fits(press, slot, changed[slot]?.row)) slot++;
        requireFact(
          slot < count,
          `classified presses are not an ordered part of the scripted ${countWord(count)}`,
        );
        slot++;
      }
    };
    // What the presses say for themselves first: a gap in the state history
    // must not hide it.
    ordered([]);
    const changed = this.changedStates();
    if (countChanges)
      requireFact(
        changed.length === count,
        `expected ${count} transitions, got ${changed.length}`,
      );
    ordered(changed);
    throw new Judgment(
      "unknown",
      `pick row ${known(unclassified[0], "ordinal")} lacks a boolean pressed`,
    );
  }
  private changedStates(): StateExpectation[] {
    const states = [...this.states().values()];
    return states.filter(
      (s, i) =>
        s.valid &&
        s.step > 0 &&
        (i === 0 || s.step > states[i - 1].step) &&
        this.scene.byPress(s.row),
    );
  }
  coordinates(
    side: "outbound" | "ingress" | "pick",
    centerStuck = false,
  ): string {
    const rows =
      side === "outbound"
        ? this.gestureSends()
        : side === "ingress"
          ? this.ingress()
          : this.presses();
    if (side === "pick" && this.unclassifiedPicks().length)
      this.unclassifiedPresses(centerStuck);
    need(rows.length, `missing ${side} observations`);
    const perGesture = side === "pick" ? 1 : 3;
    const { points } = this.script;
    requireFact(
      rows.length === points.length * perGesture,
      `expected ${points.length * perGesture} ${side} observations, got ${rows.length}`,
    );
    for (let i = 0; i < rows.length; i++) {
      const row = rows[i];
      const gesture = Math.floor(i / perGesture);
      const point = centerStuck && gesture === 2 ? [320, 180] : points[gesture];
      need(
        Array.isArray(row.position) &&
          row.position.length === 2 &&
          row.position.every(finite),
        `missing ${side} position ${i + 1}`,
      );
      requireFact(
        row.position.every((v, j) => Math.abs(v - point[j]) <= 0.5),
        `${side} observation ${i + 1} at ${row.position.join(",")}, expected ${point.join(",")} within 0.5 px`,
      );
    }
    return `${rows.length} ${side} positions within 0.5 logical px on each axis`;
  }
  releasePicks(): string {
    type Release = HostRecord & { position: number[]; button: number };
    const complete = (row: HostRecord): row is Release =>
      Array.isArray(row.position) &&
      row.position.length === 2 &&
      row.position.every(finite);
    const ups = this.ingress().filter((r) => this.ingressKind(r) === "up");
    // Physics picking is first-in first-out, and a release may hit no collider.
    let next = 0;
    let count = 0;
    for (const pick of this.host) {
      if (pick.event !== "pick" || known(pick, "pressed") !== false) continue;
      need(complete(pick), "missing release pick position/button");
      let found = -1;
      let incomplete = false;
      for (let i = next; i < ups.length && ups[i].ordinal < pick.ordinal; i++) {
        const up = ups[i];
        if (!complete(up)) incomplete = true;
        else if (
          up.button === pick.button &&
          up.position.every((v, j) => v === pick.position[j])
        ) {
          found = i;
          break;
        }
      }
      if (found < 0) {
        need(!incomplete, "missing release ingress position/button");
        requireFact(
          false,
          "release pick matches no unclaimed earlier release ingress",
        );
      }
      next = found + 1;
      count++;
    }
    return `${count} release picks match release ingress in order`;
  }
  /** Before a count of host rows is compared with the script's. */
  private needCountable(): void {
    if (this.scene.countsNeedHostRows)
      need(this.host.length, "no host records");
  }
  recipients(): string {
    this.needCountable();
    if (this.unclassifiedPicks().length)
      this.unclassifiedPresses(this.leg === "center-stuck");
    const actual = this.presses();
    const { recipients } = this.script;
    requireFact(
      actual.length === recipients.length,
      `expected ${recipients.length} collision presses, got ${actual.length}`,
    );
    requireFact(
      actual.every((r, i) => r.recipient === recipients[i]),
      `collision order ${actual.map((r) => r.recipient).join(",")}`,
    );
    return recipients.join(", ");
  }
  oneTransition(): string {
    const presses = this.presses();
    const nonPress = this.host.filter(
      (r) =>
        r.event === "pick" &&
        known(r, "pressed") === false &&
        finite(known(r, "transition")),
    );
    // What the picks say for themselves is judged before the state history,
    // whose gap must not hide it.
    requireFact(!nonPress.length, "non-press pick changed state");
    if (this.unclassifiedPicks().length)
      this.unclassifiedPresses(this.leg === "center-stuck", true);
    const count = this.script.points.length;
    // Read leniently, so that a field one press lacks hides no other's fault.
    if (presses.length === count) {
      for (const [i, press] of presses.entries())
        requireFact(
          known(press, "transition") !== "none",
          `press ${i + 1} changed no state`,
        );
      for (const [i, press] of presses.entries()) {
        const button = known(press, "button");
        requireFact(
          button === undefined || button === 1,
          `press ${i + 1} used button ${button}, not the left button`,
        );
      }
    }
    const changed = this.changedStates();
    requireFact(
      presses.length === count && changed.length === count,
      `expected ${count} presses and ${count} transitions, got ${presses.length} and ${changed.length}`,
    );
    // A press without its button is unknown; a wrong one has failed above.
    for (const [i, press] of presses.entries()) {
      requireFact(
        press.button === 1,
        `press ${i + 1} used button ${press.button}, not the left button`,
      );
    }
    const downs = this.ingress().filter((r) => this.ingressKind(r) === "down");
    const closes = this.host.filter((r) => r.event === "closed");
    need(
      downs.length === count && closes.length === count,
      "missing down ingress or gesture closure",
    );
    for (let i = 0; i < count; i++) {
      requireFact(
        presses[i].transition === changed[i].row.version,
        `press ${i + 1} changed wrong state version`,
      );
      requireFact(
        presses[i].process_frame === changed[i].row.process_frame &&
          presses[i].physics_frame === changed[i].row.physics_frame,
        `press ${i + 1} and its state change are not in the same callback frames`,
      );
      requireFact(
        [presses[i], changed[i].row].every(
          (row) =>
            row.ordinal > downs[i].ordinal && row.ordinal < closes[i].ordinal,
        ),
        `press ${i + 1} and its state change must follow down ingress and precede closure`,
      );
    }
    return "one state change per actual collision press";
  }
  neutralRelease(): string {
    this.needCountable();
    const ingress = this.ingress();
    const count = this.script.points.length;
    requireFact(
      ingress.length === 3 * count,
      `expected ${3 * count} ordinary ingress events, got ${ingress.length}`,
    );
    for (let i = 0; i < ingress.length; i++)
      requireFact(
        this.ingressKind(ingress[i]) === ["move", "down", "up"][i % 3],
        `unexpected ingress order at event ${i + 1}`,
      );
    if (this.leg !== "local-reference") {
      const sends = this.gestureSends();
      requireFact(
        sends.length === 3 * count &&
          sends.every((r, i) => r.kind === ["move", "down", "up"][i % 3]),
        `outbound gesture order is not move/down/up ${countWord(count)} times`,
      );
    }
    return `${countWord(count)} disjoint down/up pairs leave the button released`;
  }
  barrier(row: HostRecord | undefined): void {
    need(row, "missing closure barrier");
    need(
      barrierFlags(row).every((v) => typeof v === "boolean"),
      `incomplete barrier evidence at ordinal ${known(row, "ordinal")}`,
    );
    requireFact(
      barrierFlags(row).every((v) => v === true),
      `failed closure barrier at ordinal ${known(row, "ordinal")}`,
    );
  }
  /**
   * Whether ten further ready pictures lay between the release of `gesture`
   * (zero based) and the next move, as the driver waits before it moves again.
   */
  private driverWaited(gesture: number): boolean | undefined {
    const sends = this.gestureSends();
    const up = sends[3 * gesture + 2],
      move = sends[3 * gesture + 3];
    const rows = this.transcript.receiver;
    if (!up || !move) return undefined;
    const from = known(up, "journal_offset"),
      to = known(move, "journal_offset");
    if (
      known(up, "kind") !== "up" ||
      known(move, "kind") !== "move" ||
      !finite(from) ||
      !finite(to) ||
      !rows.every((r) => finite(r.end_offset))
    )
      return undefined;
    const between = rows.filter(
      (r) => r.event === "ready" && r.end_offset! > from && r.end_offset! <= to,
    );
    const identified = between.every((r) =>
      (["run", "generation", "stream_id", "seq"] as const).every(
        (field) => known(r, field) !== undefined,
      ),
    );
    if (!identified || !between.every(hasPictureIdentity)) return undefined;
    return new Set(between.map((r) => key(pictureRef(r)))).size >= 10;
  }
  /**
   * Whether the host's frames prove that the closure was due before `row`. A
   * closure is written at the draw of the first iteration with a physics step
   * past the one its barrier started in, which is at most one step after the
   * release ingress. An iteration runs at most 8 physics steps. Capture delivers
   * track callbacks after their iteration's draw; ingress can precede it.
   */
  private closureWasDue(
    row: HostRecord,
    release: HostRecord,
    closure: HostRecord,
  ): boolean | undefined {
    // Each proof reads only its own frames: a comparison with NaN is false.
    const frame = (value: unknown) => (finite(value) ? value : Number.NaN);
    const physicsOf = (r: HostRecord) => frame(known(r, "physics_frame"));
    const processOf = (r: HostRecord) => frame(known(r, "process_frame"));
    const step = physicsOf(release) + 2;
    const physics = physicsOf(row);
    const process = processOf(row);
    const orderOf = (r: HostRecord) => frame(known(r, "ordinal"));
    const ordinal = orderOf(row);
    if (
      // The row is a track callback, after the draw of an iteration with the step.
      (row.event !== "ingress" && physics >= step) ||
      // The closure's own iteration ended before the row's, yet it follows it.
      processOf(closure) < process ||
      // More steps than one iteration can hold.
      physics >= step + 8 ||
      // An earlier iteration had already run the step.
      this.host.some(
        (r) =>
          orderOf(r) < ordinal &&
          processOf(r) < process &&
          physicsOf(r) >= step,
      )
    )
      return true;
    return [release, row, closure].every(
      (r) => finite(processOf(r)) && finite(physicsOf(r)),
    )
      ? false
      : undefined;
  }
  /**
   * `row` of the gesture after `gesture` stands before that gesture's closure.
   * Input and pictures use separate connections, so a driver that waited can
   * still have its release delivered just ahead of its next move. Throws for a
   * proven fault; otherwise returns why the order cannot be judged.
   */
  private lateRelease(
    label: string,
    gesture: number,
    row: HostRecord,
    release: HostRecord,
    closure: HostRecord,
  ): string {
    // local-reference drives its own gestures, and the input track is ordered:
    // no load puts one gesture's input ahead of the previous release.
    const after = known(row, "ordinal"),
      released = known(release, "ordinal");
    const ordered = finite(after) && finite(released);
    requireFact(
      this.leg !== "local-reference" &&
        (row.event !== "ingress" || !ordered || after > released),
      label,
    );
    const waited = this.driverWaited(gesture);
    requireFact(waited !== false, label);
    const due = this.closureWasDue(row, release, closure);
    requireFact(due !== true, `${label}, which had its frames to be written`);
    return waited === undefined || due === undefined || !ordered
      ? `${label}: missing evidence to judge the order`
      : `${label}: the release arrived too late to judge the order`;
  }
  /**
   * The driver moves or presses only after it read the picture's ready row,
   * and the host writes its sample row of a picture before that picture can
   * leave, so both callbacks of the message follow that row. Its selected row
   * is delivered late and orders nothing, nor do the callbacks order the
   * ingress. Returns a callback the rows put first as `early` and what they
   * cannot order as `open`.
   */
  gesturesAfterSamples(): { early?: string; open: string[] } {
    let early: string | undefined;
    const open: string[] = [];
    for (const send of this.sends) {
      const kind = known(send, "kind");
      if (kind !== "move" && kind !== "down") continue;
      const unordered = `${kind} and the sample of its picture: missing evidence to judge the order`;
      const id = namedPicture(send.ready);
      // The picture's own journal rows say which sample it was taken with.
      const taken = new Set<string>();
      for (const row of this.transcript.receiver) {
        if (!["accepted", "draw", "ready"].includes(row.event)) continue;
        const picture = namedPicture({
          run: known(row, "run")!,
          generation: known(row, "generation")!,
          stream_id: known(row, "stream_id")!,
          seq: known(row, "seq")!,
        });
        const session = known(row, "session_id"),
          frame = known(row, "frame");
        if (id && picture === id && typeof session === "string")
          if (finite(frame))
            taken.add(sampleKey({ session_id: session, frame }));
      }
      const samples = this.host.filter((r) => {
        if (r.event !== "sample") return false;
        const session = known(r, "session_id"),
          frame = known(r, "frame");
        return (
          typeof session === "string" &&
          finite(frame) &&
          taken.has(sampleKey({ session_id: session, frame }))
        );
      });
      const seq = known(send, "seq");
      const messages = this.host.filter(
        (r) =>
          r.event === "track_message" &&
          known(r, "kind") === kind &&
          finite(seq) &&
          known(r, "seq") === seq,
      );
      const message = messages.length === 1 ? messages[0] : undefined;
      const source = message && known(message, "source"),
        ordinal = message && known(message, "source_ordinal");
      const received = this.host.filter(
        (r) =>
          r.event === "track_received" &&
          finite(source) &&
          finite(ordinal) &&
          known(r, "source") === source &&
          known(r, "source_ordinal") === ordinal,
      );
      const sampled =
        taken.size === 1 && samples.length === 1
          ? known(samples[0], "ordinal")
          : undefined;
      for (const callback of [
        message,
        received.length === 1 ? received[0] : undefined,
      ]) {
        const written = callback && known(callback, "ordinal");
        if (!finite(sampled) || !finite(written)) open.push(unordered);
        else if (written < sampled)
          early ??= `a ${kind} reached the host before the sample of the picture it names`;
      }
    }
    return { early, open };
  }
  closure(): string {
    // A closure's own contradiction answers first, then a gesture ahead of its
    // picture's sample, then what either rule cannot decide.
    const { early, open } = this.gesturesAfterSamples();
    let closed: string;
    try {
      closed = this.releaseClosures();
    } catch (error) {
      if (error instanceof Judgment && error.verdict === "fail") throw error;
      requireFact(!early, early!);
      throw error;
    }
    requireFact(!early, early!);
    need(!open.length, open[0]);
    return closed;
  }
  releaseClosures(): string {
    const closes = this.host.filter((r) => r.event === "closed");
    const releases = this.ingress().filter((r) => this.ingressKind(r) === "up");
    const count = this.script.points.length;
    need(
      closes.length === count && releases.length === count,
      "missing gesture closure or release ingress",
    );
    const downs = this.ingress().filter((r) => this.ingressKind(r) === "down");
    const moves = this.ingress().filter((r) => this.ingressKind(r) === "move");
    // Next-gesture rows before a closure that the record cannot call a fault,
    // and order fields it lacks. They are reported last, so that any other fault
    // still fails.
    const late: string[] = [];
    // Undefined when a row lacks its ordinal.
    const before = (a: HostRecord, b: HostRecord) => {
      const first = known(a, "ordinal"),
        second = known(b, "ordinal");
      return finite(first) && finite(second) ? first < second : undefined;
    };
    const unordered = (what: string) =>
      late.push(`${what}: missing evidence to judge the order`);
    for (let i = 0; i < count; i++) {
      const row = closes[i],
        release = releases[i];
      // A press that reaches the host before a closure is written leaves it
      // neither neutral nor ok; the order rule below judges that press.
      const pressed =
        i < count - 1 &&
        this.leg !== "local-reference" &&
        !!downs[i + 1] &&
        before(downs[i + 1], row) !== false &&
        known(row, "neutral") === false &&
        known(row, "ok") === false;
      this.barrier(pressed ? amended(row, { neutral: true, ok: true }) : row);
      const releaseSeen = row.release_seen;
      const closed = known(row, "physics_frame"),
        released = known(release, "physics_frame");
      const framed = finite(closed) && finite(released);
      requireFact(
        releaseSeen &&
          before(release, row) !== false &&
          (!framed || closed > released),
        `closure ${i + 1} did not follow release and a full physics frame`,
      );
      if (before(release, row) === undefined || !framed)
        unordered(`closure ${i + 1} and its release`);
      if (i < count - 1) {
        need(downs[i + 1], "missing subsequent ingress press");
        const closedFirst = before(row, downs[i + 1]);
        const label = `press ${i + 2} preceded closure ${i + 1}`;
        if (pressed || closedFirst === false) {
          // The host writes no ok closure after a press.
          requireFact(pressed, label);
          late.push(this.lateRelease(label, i, downs[i + 1], release, row));
        } else if (closedFirst === undefined)
          unordered(`press ${i + 2} and closure ${i + 1}`);
        const move = moves[i + 1];
        if (move) {
          const ahead = before(row, move);
          if (ahead === false)
            late.push(
              this.lateRelease(
                `move ${i + 2} preceded closure ${i + 1}`,
                i,
                move,
                release,
                row,
              ),
            );
          else if (ahead === undefined)
            unordered(`move ${i + 2} and closure ${i + 1}`);
        }
      }
    }
    // The injector runs both callbacks of a message in one call, and a closure
    // is written frames after the release, so no callback of a gesture can
    // follow its closure. local-reference writes none, and track-pairs rejects
    // any it did write.
    const gestures = this.host.filter(
      (r) =>
        r.event === "track_message" &&
        (r.kind === "move" || r.kind === "down" || r.kind === "up"),
    );
    if (this.leg !== "local-reference" || gestures.length) {
      need(gestures.length >= 3 * count, "missing gesture track callbacks");
      requireFact(
        gestures.length === 3 * count,
        "extra gesture track callbacks",
      );
    }
    // After the count, which a gap in the order must not hide.
    gestures.sort(
      (a, b) => (a.source_ordinal as number) - (b.source_ordinal as number),
    );
    for (const [i, message] of gestures.entries()) {
      const gesture = Math.floor(i / 3);
      const received = this.host.find(
        (r) =>
          r.event === "track_received" &&
          r.source === message.source &&
          r.source_ordinal === message.source_ordinal,
      );
      need(received, `missing received callback for gesture ${gesture + 1}`);
      const inTime = [message, received].map((r) => before(r, closes[gesture]));
      requireFact(
        !inTime.includes(false),
        `${message.kind} callbacks of gesture ${gesture + 1} followed its closure`,
      );
      if (inTime.includes(undefined))
        unordered(
          `${message.kind} callbacks of gesture ${gesture + 1} and its closure`,
        );
      if (gesture > 0 && message.kind === "move") {
        const previous = closes[gesture - 1];
        for (const callback of [message, received]) {
          const ahead = before(previous, callback);
          if (ahead === false)
            late.push(
              this.lateRelease(
                `move callbacks of gesture ${gesture + 1} preceded closure ${gesture}`,
                gesture - 1,
                callback,
                releases[gesture - 1],
                previous,
              ),
            );
          else if (ahead === undefined)
            unordered(
              `move callbacks of gesture ${gesture + 1} and closure ${gesture}`,
            );
        }
      }
    }
    if (this.scene.legs.secondReceiver.has(this.leg)) {
      const drains = this.host.filter((r) => r.event === "drained");
      const last = closes[count - 1];
      const drained = drains.find((r) => before(last, r));
      const unplaced = drains.find((r) => before(last, r) === undefined);
      this.barrier(drained ?? unplaced);
      if (!drained && unplaced) unordered(`closure ${count} and the drain`);
    }
    if (late.length) throw new Judgment("unknown", late[0]);
    return `${countWord(count)} release/flush/physics/deferred/post-draw closures`;
  }
  prefix(record: DriverRecord): ReceiverRecord[] {
    // The primary driver reads only the primary receiver journal.
    const run = this.transcript.receiver[0]?.run;
    const rows = this.transcript.receiver;
    need(
      rows.length && finite(record.journal_offset),
      `missing observation prefix for driver ordinal ${record.ordinal}`,
    );
    need(
      rows.every((r) => finite(r.end_offset)),
      `missing journal byte boundaries for ${run}`,
    );
    requireFact(
      record.journal_offset >= 0 &&
        record.journal_offset <= (rows.at(-1)?.end_offset ?? 0),
      `driver offset ${record.journal_offset} exceeds journal`,
    );
    return rows.filter(
      (r) => (r.end_offset ?? Infinity) <= record.journal_offset!,
    );
  }
  /**
   * A driver reads a journal that only grows. Each offset it records ends a
   * record of that journal, and no send rests on an older observation than any
   * the same driver already recorded.
   */
  driverObservations(): void {
    for (const [driver, receiver] of [
      [this.transcript.driver, this.transcript.receiver],
      [this.transcript.driver2 ?? [], this.transcript.receiver2 ?? []],
    ] as const) {
      if (!driver.some((r) => r.journal_offset != null || r.event === "send"))
        continue;
      need(
        receiver.length && receiver.every((r) => finite(r.end_offset)),
        "missing receiver journal boundaries for driver offsets",
      );
      const boundaries = new Set([0, ...receiver.map((r) => r.end_offset!)]);
      let observed = 0;
      for (const row of driver) {
        const offset = row.journal_offset;
        if (offset == null) continue;
        requireFact(
          boundaries.has(offset),
          `driver ${row.event} offset ${offset} is not a receiver record boundary`,
        );
        requireFact(
          row.event !== "send" || offset >= observed,
          "driver observation offset moved backwards",
        );
        observed = Math.max(observed, offset);
      }
    }
  }
  async finalClickPicture(): Promise<void> {
    const last = this.script.finalStep;
    const step = `step ${this.scene.stepName(last)}`;
    const rows = this.transcript.driver;
    const up = this.sends.filter((r) => r.kind === "up").at(-1);
    const bye = this.sends.find((r) => r.kind === "bye");
    need(up && bye, `missing last release or bye for ${step} consideration`);
    requireFact(
      up.ordinal < bye.ordinal && rows.indexOf(up) < rows.indexOf(bye),
      "bye preceded last release",
    );
    const considers = rows
      .slice(rows.indexOf(up) + 1, rows.indexOf(bye))
      .filter(
        (r) =>
          r.event === "consider" &&
          r.step === last &&
          r.ordinal > up.ordinal &&
          r.ordinal < bye.ordinal,
      );
    const considered = considers.filter((r) => r.verdict === "pass").at(-1);
    if (!considered) {
      requireFact(
        !considers.some((r) => r.verdict === "fail"),
        `${step} consideration rejected the final picture`,
      );
      requireFact(
        !rows.some(
          (r) =>
            r.event === "consider" && r.step === last && r.verdict === "pass",
        ),
        `${step} consideration was outside the release-to-bye driver records`,
      );
    }
    need(
      considered,
      `missing favorable ${step} consideration after last release`,
    );
    need(
      considered.ready?.run &&
        finite(considered.ready.generation) &&
        considered.ready.stream_id &&
        finite(considered.ready.seq) &&
        considered.png_sha256,
      `missing ${step} consideration picture identity or PNG hash`,
    );
    const run = this.transcript.receiver[0]?.run;
    need(run, "missing primary receiver run");
    requireFact(
      considered.ready.run === run &&
        (up.ready?.run ?? up.run ?? run) === run &&
        (bye.ready?.run ?? bye.run ?? run) === run &&
        considered.journal_offset! > up.journal_offset! &&
        considered.journal_offset! <= bye.journal_offset!,
      `${step} consideration is outside the release-to-bye observation prefix`,
    );
    needReadyEvidence(this.prefix(considered), considered.ready);
    const ready = currentReady(this.prefix(considered));
    requireFact(
      ready &&
        samePicture(ready, considered.ready) &&
        ready.end_offset! > up.journal_offset!,
      `${step} picture was not a current ready newer than the last release in the driver prefix`,
    );
    requireFact(
      (await this.hash(ready.png)) === considered.png_sha256,
      `${step} PNG hash differs from the driver verdict`,
    );
    requireFact(
      this.scene.clickPictureMatches(await this.picture(ready.png), last),
      `${step} picture does not match the final click state`,
    );
  }
  driverRuns(): void {
    for (const [driver, receiver] of [
      [this.transcript.driver, this.transcript.receiver],
      [this.transcript.driver2 ?? [], this.transcript.receiver2 ?? []],
    ] as const) {
      for (const row of driver) {
        if (["send", "stopped", "resumed", "unresolved"].includes(row.event))
          need(row.run, `missing driver ${row.event} run`);
        if (row.run == null) continue;
        const run = receiver[0]?.run;
        need(run, "missing driver receiver journal run");
        requireFact(
          row.run === run,
          `driver ${row.event} run disagrees with receiver journal`,
        );
      }
    }
  }
  driverReference(row: DriverRecord, receiver: ReceiverRecord[]): PictureRef {
    const ref = row.ready;
    need(
      ref?.run && finite(ref.generation) && ref.stream_id && finite(ref.seq),
      `missing driver ${row.event} ready identity`,
    );
    need(receiver[0]?.run, `missing driver ${row.event} receiver journal`);
    requireFact(
      ref.run === receiver[0].run,
      `driver ${row.event} ready run disagrees with receiver journal`,
    );
    return ref;
  }
  driverAuxiliaryReferences(): void {
    for (const [driver, receiver] of [
      [this.transcript.driver, this.transcript.receiver],
      [this.transcript.driver2 ?? [], this.transcript.receiver2 ?? []],
    ] as const) {
      for (const [i, row] of driver.entries()) {
        if (row.event === "skipped") {
          // Skips have no recorded offset; only their referenced ready must exist.
          const ref = this.driverReference(row, receiver);
          need(
            receiver.some((r) => r.event === "ready" && samePicture(r, ref)),
            "missing driver skipped ready picture",
          );
        } else if (row.event === "superseded") {
          const ref = this.driverReference(row, receiver);
          const up = driver[i + 1];
          need(up, "missing driver superseded release");
          requireFact(
            up.event === "send" &&
              up.kind === "up" &&
              up.reason === "superseded" &&
              up.ready &&
              key(up.ready) === key(ref),
            "driver superseded record disagrees with the held release",
          );
          need(
            finite(row.journal_offset),
            "missing driver superseded release offset",
          );
          requireFact(
            row.journal_offset === up.journal_offset && row.step === up.step,
            "driver superseded record disagrees with release boundary",
          );
        } else if (
          row.event === "send" &&
          row.kind === "up" &&
          row.reason === "superseded"
        ) {
          need(
            driver[i - 1]?.event === "superseded",
            "missing driver superseded note before release",
          );
        }
      }
    }
  }
  async driverConsiderations(): Promise<void> {
    for (const [driver, receiver] of [
      [this.transcript.driver, this.transcript.receiver],
      [this.transcript.driver2 ?? [], this.transcript.receiver2 ?? []],
    ] as const) {
      for (const row of driver.filter((r) => r.event === "consider")) {
        const ref = this.driverReference(row, receiver);
        need(
          receiver.every((r) => finite(r.end_offset)),
          "missing receiver journal boundaries for driver consideration",
        );
        const ready = receiver.find((r) => r.end_offset === row.journal_offset);
        requireFact(
          ready?.event === "ready" &&
            samePicture(ready, ref) &&
            Number.isSafeInteger(row.step) &&
            row.step! >= 0 &&
            row.step! <= this.scene.maxStep,
          "driver consideration disagrees with ready observation boundary or step",
        );
        requireFact(
          row.verdict === "pass" ||
            row.verdict === "fail" ||
            row.verdict === "unknown",
          "invalid driver consideration verdict",
        );
        // A PNG that was temporarily unreadable cannot license input, even if
        // the final archive contains its bytes.
        if (row.verdict === "unknown") {
          requireFact(
            row.png_sha256 == null,
            "driver consideration unknown verdict carried a PNG hash",
          );
          continue;
        }
        need(row.png_sha256, "missing driver consideration PNG hash");
        const picture = await this.picture(ready.png);
        requireFact(
          picture.sha256 === row.png_sha256,
          "driver consideration PNG hash disagrees with ready picture",
        );
        requireFact(
          row.verdict ===
            (this.scene.clickPictureMatches(picture, row.step!)
              ? "pass"
              : "fail"),
          "driver consideration verdict disagrees with PNG gate",
        );
      }
    }
  }
  /** The driver opens its track only after a picture passed its gate. */
  helloAfterReady(): void {
    for (const hello of this.sends.filter((r) => r.kind === "hello")) {
      const readied = this.transcript.driver
        .filter(
          (r) =>
            r.event === "consider" &&
            r.verdict === "pass" &&
            r.ordinal < hello.ordinal,
        )
        .at(-1);
      need(readied, "missing favorable driver consideration before hello");
      requireFact(
        hello.journal_offset! >= readied.journal_offset!,
        "driver hello precedes the picture that readied it",
      );
    }
  }
  /**
   * The driver writes a picture as skipped once that picture was replaced or
   * revoked, so no later move or down in the same journal names it. The release
   * of a held press stays due. This only ever fails: a name that cannot be
   * compared is the business of the rules that need it.
   */
  skippedPictures(): void {
    for (const driver of [
      this.transcript.driver,
      this.transcript.driver2 ?? [],
    ]) {
      const skipped = new Set<string>();
      for (const row of driver) {
        if (row.event === "skipped") {
          const id = namedPicture(row.ready);
          if (id) skipped.add(id);
        } else if (row.event === "send") {
          const kind = known(row, "kind");
          if (kind !== "move" && kind !== "down") continue;
          const id = namedPicture(row.ready);
          requireFact(
            !id || !skipped.has(id),
            `driver ${kind} names a picture it had recorded as skipped`,
          );
        }
      }
    }
  }
  async noInputAfterFault(): Promise<string> {
    need(this.transcript.driver.length, "missing driver journal");
    // Before the rules that a gap can end.
    this.skippedPictures();
    const used = new Set<string>();
    let held: PictureRef | undefined;
    let gesture = 0;
    let previousOffset = -1;
    for (const send of this.sends) {
      const prefix = this.prefix(send);
      requireFact(
        send.journal_offset! >= previousOffset,
        "driver observation offset moved backwards",
      );
      previousOffset = send.journal_offset!;
      requireFact(
        !prefix.some(isTerminal),
        `payload ${send.seq} sent after observed terminal invalidation`,
      );
      need(send.kind, `missing payload kind at ${send.ordinal}`);
      if (send.kind === "move" || send.kind === "down") {
        if (send.ready) needReadyEvidence(prefix, send.ready);
        const current = currentReady(prefix);
        requireFact(
          current && send.ready && samePicture(current, send.ready),
          `payload ${send.seq} lacks current ready picture at journal offset ${send.journal_offset}`,
        );
        const id = key(send.ready);
        requireFact(
          !used.has(id) && !held,
          `payload ${send.seq} reuses readiness or overlaps a press`,
        );
        requireFact(
          send.step === gesture,
          `payload ${send.seq} used wrong scripted gesture step`,
        );
        const judged = this.transcript.driver.find(
          (r) =>
            r.event === "consider" &&
            r.ordinal < send.ordinal &&
            r.ready &&
            key(r.ready) === id &&
            r.step === send.step &&
            r.verdict === "pass",
        );
        need(
          judged?.png_sha256,
          `missing favorable driver PNG verdict for ${id}`,
        );
        requireFact(
          (await this.hash(current.png)) === judged.png_sha256,
          `driver used PNG bytes different from its verdict for ${id}`,
        );
        const picture = await this.picture(current.png);
        requireFact(
          this.scene.clickPictureMatches(picture, gesture),
          `payload ${send.seq} was licensed by the wrong picture for gesture ${gesture + 1}`,
        );
        if (send.kind === "down") {
          used.add(id);
          held = send.ready;
        }
      } else if (send.kind === "up") {
        requireFact(held, "release without a held press");
        need(
          send.ready?.run &&
            finite(send.ready.generation) &&
            send.ready.stream_id &&
            finite(send.ready.seq),
          "missing driver release ready identity",
        );
        requireFact(
          key(send.ready) === key(held),
          "driver release ready identity disagrees with held press",
        );
        needReadyEvidence(prefix, held);
        const current = currentReady(prefix);
        if (!current || !samePicture(current, held)) {
          requireFact(
            send.reason === "superseded" ||
              this.transcript.driver.some(
                (r) =>
                  r.event === "superseded" &&
                  r.ordinal < send.ordinal &&
                  r.ready &&
                  held &&
                  key(r.ready) === key(held),
              ),
            "release after replacement has no superseded record",
          );
        }
        const superseded = !current || !samePicture(current, held);
        if (superseded)
          need(send.reason, "missing driver release superseded reason");
        requireFact(
          superseded ? send.reason === "superseded" : send.reason == null,
          "driver release reason disagrees with its observation prefix",
        );
        held = undefined;
        gesture++;
      }
    }
    this.helloAfterReady();
    this.driverObservations();
    if (this.scene.legs.fault.has(this.leg)) {
      requireFact(
        !this.gestureSends().some((r) => r.kind === "down"),
        "fault-before-gesture leg emitted a press",
      );
      const stopped = this.transcript.driver.find((r) => r.event === "stopped");
      need(stopped?.reason, "missing driver stop reason/count");
      const observed = this.prefix(stopped).find(isTerminal);
      requireFact(
        observed &&
          stopped.reason === (observed.reason ?? observed.event) &&
          stopped.count ===
            this.sends.filter((r) => r.ordinal < stopped.ordinal).length &&
          !this.sends.some((r) => r.ordinal > stopped.ordinal),
        "driver did not stop at the observed fault",
      );
      const fault = this.transcript.receiver.find(
        (r) => r.event === "invalidated" && isTerminal(r),
      );
      need(fault, `missing terminal revocation for ${this.leg}`);
      requireFact(
        this.leg === "fault-submit"
          ? fault.reason?.startsWith("rigid3d-send")
          : this.leg === "fault-draw"
            ? fault.reason === "rigid3d-draw"
            : this.leg === "fault-disconnect"
              ? fault.reason === "disconnect"
              : this.leg === "fault-malformed"
                ? fault.reason === "rigid3d-world"
                : true,
        `wrong terminal reason ${fault.reason}`,
      );
      this.faultStage(fault);
    }
    if (held)
      need(
        this.transcript.driver.some((r) => r.event === "unresolved"),
        "missing unresolved gesture outcome",
      );
    this.driverRuns();
    this.driverAuxiliaryReferences();
    await this.driverConsiderations();
    return `${this.sends.length} payloads checked against observed readiness prefixes`;
  }
  faultStage(fault: ReceiverRecord): void {
    if (this.leg === "fault-submit" || this.leg === "fault-draw") {
      const submit = this.leg === "fault-submit";
      // No table field: anything but a string says nothing about the failure.
      const detail =
        typeof fault.detail === "string" ? fault.detail : undefined;
      if (submit) {
        need(detail, "missing ACK failure detail");
        requireFact(
          detail.startsWith("submitted ACK:"),
          "expected submitted ACK failure",
        );
      } else {
        need(detail, "missing draw failure detail");
        requireFact(
          detail === "injected readback failure",
          "expected injected readback failure",
        );
      }
      need(
        finite(fault.failed_seq) && finite(fault.seq),
        "missing fault sequence",
      );
      requireFact(
        fault.failed_seq === 2 && fault.seq === 2,
        "fault did not target seq 2",
      );
      const ref = pictureRef(fault);
      const rows = this.observations.filter((r) => samePicture(r, ref));
      const stages = submit
        ? (["accepted", "received", "applied", "draw"] as const)
        : (["accepted", "applied"] as const);
      let prior = -Infinity;
      for (const stage of stages) {
        const matches = rows.filter((r) =>
          stage === "received" || stage === "applied"
            ? r.event === "ack_sent" && r.stage === stage
            : r.event === stage,
        );
        need(matches.length, `missing seq 2 ${stage} before fault`);
        requireFact(
          matches.length === 1 &&
            matches[0].ordinal > prior &&
            matches[0].ordinal < fault.ordinal,
          `seq 2 ${stage} was duplicated or out of order before fault`,
        );
        prior = matches[0].ordinal;
      }
      requireFact(
        !rows.some((r) => r.event === "ready"),
        "seq 2 became ready despite fault",
      );
      // The send is refused on a socket already closing, so it queues nothing:
      // the relay cannot read it, whatever the journal says of the send.
      requireFact(
        !submit ||
          !this.transcript.relay?.some(
            (r) =>
              r.direction === "receiver-to-host" &&
              r.stage === "submitted" &&
              r.stream_id === ref.stream_id &&
              r.seq === ref.seq,
          ),
        "relay read the submitted ACK whose send failed",
      );
      if (submit)
        requireFact(
          !rows.some((r) => r.event === "ack_sent" && r.stage === "submitted"),
          "seq 2 submitted despite ACK failure",
        );
      else
        requireFact(
          !rows.some((r) => r.event === "draw"),
          "seq 2 drew despite draw fault",
        );
    } else if (this.leg === "fault-malformed") {
      this.malformedFault(fault);
    } else if (this.leg === "fault-disconnect") {
      const relay = this.transcript.relay ?? [];
      const markers = relay.filter(
        (r) => r.event === "fault" && r.kind === "drop" && r.submitted === 1,
      );
      need(markers.length, "missing drop after submitted 1 relay marker");
      requireFact(markers.length === 1, "duplicate drop relay marker");
      const ack = relay.find(
        (r) =>
          r.event === "frame" &&
          r.direction === "receiver-to-host" &&
          r.side === "forwarded" &&
          r.stream_id === fault.stream_id &&
          r.seq === 1 &&
          r.stage === "submitted",
      );
      need(ack, "missing forwarded submitted 1 before relay drop");
      requireFact(
        ack.ordinal < markers[0].ordinal && ack.t_us <= markers[0].t_us,
        "relay drop did not follow submitted 1",
      );
      requireFact(
        !relay.some((r) => forwardedTransaction(r) && r.ordinal > ack.ordinal),
        "transaction forwarded after submitted 1 triggering relay drop",
      );
    }
  }
  malformedFault(fault: ReceiverRecord): void {
    const relay = this.transcript.relay ?? [];
    const markers = relay.filter((r) => r.event === "fault");
    need(markers.length, "missing malformed transaction 2 relay marker");
    requireFact(
      markers.length === 1,
      "duplicate malformed transaction 2 relay marker",
    );
    const marker = markers[0];
    requireFact(
      marker.kind === "malformed" && marker.transaction === 2,
      "wrong malformed transaction 2 relay marker",
    );
    need(
      finite(fault.failed_seq) && fault.stream_id,
      "missing malformed fault sequence/stream",
    );
    requireFact(fault.failed_seq === 2, "malformed fault did not target seq 2");
    requireFact(
      !this.observations.some((r) => r.event === "accepted" && r.seq === 2),
      "malformed transaction 2 was accepted",
    );
    const target = relay.filter(
      (r) => r.record === "transaction" && r.seq === 2,
    );
    const received = target.filter((r) => r.side === "received");
    const forwarded = target.filter(
      (r) => r.event === "frame" && r.side === "forwarded",
    );
    need(
      received.length && forwarded.length,
      "missing malformed transaction 2 relay frames",
    );
    requireFact(
      received.length === 1 && forwarded.length === 1 && target.length === 2,
      "duplicate malformed transaction 2 relay frames",
    );
    const [before] = received,
      [after] = forwarded;
    requireFact(
      before.direction === "host-to-receiver" &&
        after.direction === before.direction &&
        before.ordinal < marker.ordinal &&
        marker.ordinal < after.ordinal &&
        before.t_us <= marker.t_us &&
        marker.t_us <= after.t_us,
      "malformed transaction 2 marker out of order",
    );
    need(
      before.sha256 && after.sha256,
      "missing malformed transaction 2 frame length/digest",
    );
    requireFact(
      before.length === after.length,
      "malformed transaction 2 length changed",
    );
    requireFact(
      before.sha256 !== after.sha256,
      "malformed transaction 2 digest did not change",
    );
    const selections = this.host.filter(
      (r) =>
        r.event === "selected" &&
        r.stream_id === fault.stream_id &&
        r.seq === 2,
    );
    need(selections.length, "missing malformed transaction 2 selection");
    requireFact(
      selections.length === 1,
      "duplicate malformed transaction 2 selection",
    );
    const sample = this.sampleForSelection(selections[0]);
    const connection = this.connection(fault.stream_id);
    const open = connection.records.find((r) => r.event === "open");
    need(open, "missing malformed transaction 2 connection");
    requireFact(
      open.connection === selections[0].connection,
      "malformed transaction 2 selected wrong connection",
    );
    const sends = connection.records.flatMap((r) =>
      r.sent?.seq === 2 ? [r.sent] : [],
    );
    need(sends.length, "missing malformed transaction 2 live send");
    requireFact(
      sends.length === 1 && !sends[0].dropped,
      "duplicate or dropped malformed transaction 2 live send",
    );
    need(
      finite(sends[0].sample_frame) && finite(sends[0].bytes),
      "missing malformed transaction 2 live sample frame/length",
    );
    requireFact(
      sends[0].sample_frame === sample.frame &&
        sends[0].bytes === before.length,
      "malformed transaction 2 live send disagrees with selection or relay",
    );
    this.relayPairs();
  }
  // The drain that bounds a no-send observation follows the selection of the
  // picture the driver judged and of the last one it had read at completion. The
  // runner asks for it after that record, so it begins in a later host iteration.
  // Either picture bounds it alone: a missing join for one hides no early drain.
  /** Returns the order evidence it lacks, for the caller to report last. */
  noSendBarrier(): string | undefined {
    const drains = this.host.filter((r) => r.event === "drained");
    if (!drains.length) this.barrier(undefined);
    // Where the bounding drain is open, any candidate may be it: judge a good
    // one, else an incomplete one, so that only a record without either fails.
    const barrierOfAny = (candidates: HostRecord[]) =>
      this.barrier(
        candidates.find((r) => barrierFlags(r).every((v) => v === true)) ??
          candidates.find((r) =>
            barrierFlags(r).some((v) => typeof v !== "boolean"),
          ) ??
          candidates[0],
      );
    let observed = Number.NEGATIVE_INFINITY;
    let gap: string | undefined;
    const observe = (picture: () => ReceiverRecord) => {
      try {
        const row = picture();
        // Only this picture's selection has to say where it stands.
        const selects = this.host.filter(
          (r) => r.event === "selected" && streamKey(r) === streamKey(row),
        );
        need(
          selects.length !== 1 || finite(known(selects[0], "ordinal")),
          "missing selection ordinal",
        );
        observed = Math.max(observed, this.joined(row).selected.ordinal);
      } catch (error) {
        if (!(error instanceof Judgment) || error.verdict !== "unknown")
          throw error;
        gap ??= error.message;
      }
    };
    observe(() => {
      const first = this.ready()[0];
      need(first, "missing first no-send picture");
      return first;
    });
    observe(() => {
      const complete = this.transcript.driver
        .filter((r) => r.event === "complete")
        .at(-1);
      need(complete, "missing no-send completion record");
      const last = this.prefix(complete)
        .filter((r) => r.event === "accepted")
        .at(-1);
      need(last, "missing picture read before no-send completion");
      return last;
    });
    const possible = drains.filter((r) => {
      const ordinal = known(r, "ordinal");
      return !finite(ordinal) || ordinal > observed;
    });
    requireFact(
      possible.length,
      "no-send drain precedes the selection of an observed picture",
    );
    const bounding = possible.find((r) => finite(known(r, "ordinal")));
    if (bounding && !gap) {
      this.barrier(bounding);
      return undefined;
    }
    barrierOfAny(possible);
    return gap ?? "missing no-send drain ordinal";
  }
  private async noSendFirstPicture(): Promise<void> {
    const first = this.ready()[0];
    need(first, "missing first no-send picture");
    const considered = this.transcript.driver.find(
      (r) =>
        r.event === "consider" &&
        r.ready &&
        samePicture(first, r.ready) &&
        r.verdict === "pass",
    );
    need(considered?.png_sha256, "missing no-send first picture verdict");
    const picture = await this.picture(first.png);
    requireFact(
      picture.sha256 === considered.png_sha256 &&
        this.scene.clickPictureMatches(picture, 0),
      "no-send verdict does not match the first picture",
    );
  }
  async noSendEffects(): Promise<string> {
    requireFact(
      !this.gestureSends().length &&
        !this.ingress().length &&
        !this.presses().length,
      "unexpected gesture or host input effect",
    );
    requireFact(
      [...this.states().values()].every(
        (r) => r.step <= 0 || !this.scene.byPress(r.row),
      ),
      "unexpected press-caused state transition",
    );
    if (this.leg === "no-send" || this.leg === "pose") {
      requireFact(
        !this.sends.length &&
          !this.host.some(
            (r) => r.event === "track_message" || r.event === "track_received",
          ),
        "unexpected no-writer payload",
      );
    }
    // Evidence the drain lacks is reported last: a first picture that does not
    // match the driver's verdict still fails.
    let unordered: string | undefined;
    if (this.leg === "no-send") {
      try {
        unordered = this.noSendBarrier();
      } catch (error) {
        if (!(error instanceof Judgment) || error.verdict !== "unknown")
          throw error;
        unordered = error.message;
      }
      try {
        await this.noSendFirstPicture();
      } catch (error) {
        if (
          !unordered ||
          !(error instanceof Judgment) ||
          error.verdict !== "unknown"
        )
          throw error;
      }
    }
    if (unordered) throw new Judgment("unknown", unordered);
    return "no gestures, ingress or pick-caused state changes";
  }
  async delay(): Promise<string> {
    let unequal = false;
    for (const ready of this.ready()) {
      const joined = this.joined(ready);
      const { sample, sent } = joined;
      need(
        finite(sent.delivery_frame) && finite(sent.sample_frame),
        "missing delivery/sample frames",
      );
      requireFact(
        sent.delivery_frame >= sent.sample_frame,
        "delivery precedes sample",
      );
      if (sent.delivery_frame === sent.sample_frame) continue;
      unequal = true;
      const old = this.scene.worldOf(sample);
      const newer = this.host
        .filter(
          (r) =>
            r.event === "sample" &&
            r.frame! > sent.sample_frame! &&
            r.frame! < sent.delivery_frame! &&
            r.session_id === sample.session_id,
        )
        .find((r) => this.scene.layersChanged(old, this.scene.worldOf(r)));
      if (!newer) continue;
      const score = await this.score(ready.png, joined.state);
      requireFact(!score.fault(), "delayed picture mixes old and new layers");
      const open = score.open();
      need(!open, open ?? "");
      return `sample frame ${sent.sample_frame}, newer sample ${newer.frame}, delivery frame ${sent.delivery_frame}; older world and HUD match`;
    }
    requireFact(unequal, "all delivery and sample frames are equal");
    throw new Judgment(
      "unknown",
      "no differently posed and colored intervening sample before delayed delivery",
    );
  }
  refusalWindow(): {
    invalid: HostRecord;
    restore: HostRecord;
    registered: HostRecord;
  } {
    const invalid = this.stateRows.find(
      (r) =>
        r.cause ===
        (this.leg === "invalid-camera"
          ? "invalidate-camera"
          : "invalidate-geometry"),
    );
    const restore = this.stateRows.find((r) => r.cause === "restore");
    const registered = this.stateRows.find((r) => r.cause === "register");
    need(
      invalid && restore && registered,
      "missing invalidate/restore/register boundary",
    );
    requireFact(
      invalid.ordinal < restore.ordinal && restore.ordinal < registered.ordinal,
      "invalid registration recovery boundaries out of order",
    );
    return { invalid, restore, registered };
  }
  async refusal(): Promise<string> {
    const { invalid, restore, registered } = this.refusalWindow();
    need(
      typeof invalid.adapter_result === "boolean" &&
        typeof registered.adapter_result === "boolean",
      "missing adapter results for refusal/recovery",
    );
    requireFact(
      !invalid.adapter_result && registered.adapter_result,
      "invalid view accepted or fresh registration refused",
    );
    const cameraLeg = this.leg === "invalid-camera";
    const adapterReason = cameraLeg
      ? "missing camera"
      : "capture refused view (31)";
    const missing: string[] = [];
    const verify = (run: () => void) => {
      try {
        run();
      } catch (error) {
        if (!(error instanceof Judgment) || error.verdict !== "unknown")
          throw error;
        missing.push(error.message);
      }
    };
    // The runner creates the invalidation control only after it has read the
    // first closure from the host's flushed journal.
    verify(() => {
      const closes = this.host.filter((r) => r.event === "closed");
      const first = closes[0];
      // With closures absent, a row after the invalidation may be a later one.
      need(
        first &&
          (first.ordinal < invalid.ordinal ||
            closes.length >= this.script.points.length),
        "missing first gesture closure before invalidation",
      );
      this.barrier(first);
      requireFact(
        first.ordinal < invalid.ordinal,
        "first gesture closure followed the invalidation",
      );
    });
    const checkWorld = (
      row: HostRecord,
      invalidated: boolean,
      label: string,
    ) => {
      // The meshes of the invalid legs, which only a scene that has them runs.
      const expected = this.state(invalid.version).world as WorldValues;
      verify(() => {
        requireFact(
          cameraLeg && invalidated
            ? row.camera === null
            : poseValid(row.camera) && samePose(row.camera, expected.camera),
          `wrong ${label} camera`,
        );
      });
      verify(() => {
        requireFact(
          poseValid(row.front) &&
            poseValid(row.rear) &&
            samePose(row.front, expected.front) &&
            samePose(row.rear, expected.rear),
          `wrong ${label} mesh poses`,
        );
      });
      verify(() =>
        checkGeometry(
          row.front_mesh!,
          0.5,
          !cameraLeg && invalidated,
          `${label} front geometry`,
        ),
      );
      verify(() =>
        checkGeometry(row.rear_mesh!, 2, false, `${label} rear geometry`),
      );
    };
    // Invalidation paints the HUD magenta; only the fresh registration restores it.
    const checkRefusalHud = (row: HostRecord, label: string) =>
      verify(() => {
        need(
          Array.isArray(row.hud) && row.hud.length === 4,
          `missing ${label} HUD`,
        );
        requireFact(sameColor(row.hud, MAGENTA), `${label} HUD is not magenta`);
      });
    checkRefusalHud(invalid, "invalidate");
    checkRefusalHud(restore, "restore");
    // Each boundary independently proves the actual node state.
    checkWorld(invalid, true, "invalidate");
    verify(() => {
      need(invalid.reason !== undefined, "missing invalidation refusal reason");
      requireFact(
        invalid.reason === adapterReason,
        "wrong invalidation refusal reason",
      );
    });
    checkWorld(restore, false, "restore");
    checkWorld(registered, false, "register");
    const attempts = this.host.filter(
      (r) =>
        r.event === "refused" &&
        r.ordinal > invalid.ordinal &&
        r.ordinal < registered.ordinal,
    );
    const before = attempts.filter((r) => r.ordinal < restore.ordinal);
    const after = attempts.filter((r) => r.ordinal > restore.ordinal);
    need(
      before.length >= 30 && after.length >= 1,
      `only ${before.length} refusals before restore, ${after.length} after`,
    );
    requireFact(
      attempts.every(
        (r) => r.reason === "rigid3d-invalid-view" && r.session_id,
      ),
      "wrong refusal reason or incomplete attempt identity",
    );
    for (const attempt of attempts) {
      checkRefusalHud(attempt, "refused attempt");
      checkWorld(attempt, attempt.ordinal < restore.ordinal, "refused attempt");
      verify(() => {
        requireFact(
          attempt.adapter_reason === adapterReason,
          "wrong adapter refusal reason",
        );
      });
    }
    requireFact(
      new Set(attempts.map(sampleKey)).size === attempts.length,
      "duplicate refused attempt",
    );
    // Capture emits one refusal or one sample per engine frame, under one arm.
    const samples = this.host.filter((r) => r.event === "sample");
    const prior = samples.filter((r) => r.ordinal < invalid.ordinal).at(-1);
    const later = samples.find((r) => r.ordinal > registered.ordinal);
    verify(() => {
      need(prior?.session_id, "missing capture sample before invalidation");
      requireFact(
        attempts.every((r) => r.session_id === prior.session_id),
        "refused attempt belongs to another capture session",
      );
    });
    verify(() => {
      need(prior, "missing capture frame before invalidation");
      need(later, "missing capture sample after registration");
      const frames = [prior, ...attempts, later].map((r) => r.frame!);
      requireFact(
        frames.every((frame, i) => i === 0 || frame > frames[i - 1]),
        "refused attempt frames are not strictly increasing between samples",
      );
    });
    const firstRefusal = attempts[0].frame!;
    const lastRefusal = attempts.at(-1)!.frame!;
    const duringRefusal = this.host.filter(
      (r) => r.ordinal > invalid.ordinal && r.ordinal < registered.ordinal,
    );
    requireFact(
      !duringRefusal.some((r) => r.event === "sample"),
      "capture sampled an invalid or merely restored view",
    );
    need(
      this.transcript.live.length,
      "missing capture live sends for refusal window",
    );
    for (const connection of this.transcript.live)
      for (const row of connection.records)
        if (row.sent) {
          need(
            finite(row.sent.delivery_frame),
            "missing actual delivery frame in live log",
          );
          requireFact(
            row.sent.delivery_frame < firstRefusal ||
              row.sent.delivery_frame > lastRefusal,
            "live send occurred during completed refused attempts",
          );
        }
    for (const selected of duringRefusal.filter(
      (r) => r.event === "selected",
    )) {
      const connection = this.connection(selected.stream_id);
      const sent = connection.records.find(
        (r) => r.sent?.seq === selected.seq,
      )?.sent;
      need(
        sent && finite(sent.delivery_frame),
        "missing live send corresponding to selection callback during refusal",
      );
      requireFact(
        sent.delivery_frame < firstRefusal,
        "selection enqueued during refusal or before fresh registration",
      );
    }
    const png = this.host.find(
      (r) => r.event === "png" && r.version === invalid.version,
    );
    need(png, "missing invalid registration host PNG");
    const picture = await this.picture(png.path);
    requireFact(
      picture.width === WIDTH &&
        picture.height === HEIGHT &&
        matches(picture.data, 154 * WIDTH + 320, MAGENTA),
      "host invalid view did not change HUD to magenta",
    );
    const delayedInput = this.host.some(
      (r) =>
        r.event === "ingress" &&
        r.ordinal > invalid.ordinal &&
        r.ordinal < registered.ordinal,
    );
    requireFact(!delayedInput, "host received input during refusal");
    if (missing.length) throw new Judgment("unknown", missing[0]);
    return `${before.length} refused attempts before restore, ${after.length} after; no publication or ingress. Driver pause holds input back.`;
  }
  pauseSingleUse(): string {
    const paused = this.transcript.driver.find((r) => r.event === "paused");
    const resumed = this.transcript.driver.find((r) => r.event === "resumed");
    need(
      paused &&
        resumed &&
        paused.ready &&
        finite(paused.journal_offset) &&
        finite(resumed.journal_offset),
      "missing paused picture or resume journal boundary",
    );
    requireFact(
      paused.ordinal < resumed.ordinal &&
        resumed.journal_offset >= paused.journal_offset,
      "invalid pause/resume order",
    );
    requireFact(
      !this.sends.some(
        (r) => r.ordinal > paused.ordinal && r.ordinal < resumed.ordinal,
      ),
      "payload sent during pause",
    );
    // The driver pauses once, between the first gesture and the second, so the
    // whole second gesture starts on pictures from after the resume.
    requireFact(
      ["paused", "resumed"].every(
        (event) =>
          this.transcript.driver.filter((r) => r.event === event).length === 1,
      ),
      "expected exactly one pause/resume pair",
    );
    const release = this.sends.filter((r) => r.kind === "up")[0];
    const move = this.sends.filter((r) => r.kind === "move")[1];
    need(release && move, "missing first release or second move");
    requireFact(
      release.ordinal < paused.ordinal && move.ordinal > resumed.ordinal,
      "pause is not between the first release and the second move",
    );
    // A superseded release keeps its press's readiness, so it is held to the
    // same boundary.
    const sends = this.sends.filter(
      (r) =>
        r.ordinal > resumed.ordinal &&
        (r.kind === "move" || r.kind === "down" || r.kind === "up"),
    );
    need(sends.length, "missing resumed gesture");
    for (const send of sends) {
      need(send.ready, "missing resumed readiness identity");
      const ready = this.ready().find((r) => samePicture(r, send.ready!));
      need(
        ready && finite(ready.end_offset),
        "missing resumed ready journal boundary",
      );
      requireFact(
        key(send.ready) !== key(paused.ready) &&
          ready.end_offset > resumed.journal_offset,
        `resumed payload ${send.seq} reused a pre-pause/resume picture`,
      );
    }
    this.pausedPicture(paused);
    return "resume consumed only ready records journaled after the resume boundary";
  }
  /** The pause holds a picture that became ready, and passed, after the press. */
  pausedPicture(paused: DriverRecord): void {
    const ref = paused.ready!;
    need(
      ref.run &&
        finite(ref.generation) &&
        ref.stream_id &&
        finite(ref.seq) &&
        finite(paused.step),
      "missing paused picture identity or step",
    );
    const receiver = this.transcript.receiver;
    need(
      receiver.every((r) => finite(r.end_offset)),
      "missing paused receiver journal boundaries",
    );
    requireFact(
      receiver.some((r) => r.end_offset === paused.journal_offset),
      "paused offset is not a receiver row boundary",
    );
    const press = this.sends
      .filter((r) => r.kind === "down" && r.ordinal < paused.ordinal)
      .at(-1);
    need(press?.ready, "missing press before pause");
    const pressed = receiver.find(
      (r) => r.event === "ready" && samePicture(r, press.ready!),
    );
    need(pressed, "missing pressed ready row before pause");
    const shown = receiver.filter(
      (r) =>
        r.event === "ready" &&
        samePicture(r, ref) &&
        r.end_offset! > pressed.end_offset! &&
        r.end_offset! <= paused.journal_offset!,
    );
    requireFact(
      shown.length,
      "paused picture is not a ready row between its press and its offset",
    );
    const judged = this.transcript.driver.filter(
      (r) =>
        r.event === "consider" &&
        r.ordinal < paused.ordinal &&
        r.ready &&
        key(r.ready) === key(ref) &&
        shown.some((row) => row.end_offset === r.journal_offset),
    );
    need(judged.length, "missing driver consideration of the paused picture");
    requireFact(
      judged.some((r) => r.verdict === "pass" && r.step === paused.step),
      "paused picture lacks a favorable consideration at its step",
    );
  }
  recovery(): string {
    const { registered } = this.refusalWindow();
    // Capture drops a registered view only on an invalid registration or at the
    // stream's end, and attempts nothing after the end. A capture failure is a
    // refusal with the view still registered, so it is not counted here.
    requireFact(
      !this.host.some(
        (r) =>
          r.event === "refused" &&
          (known(r, "ordinal") ?? Number.NaN) > registered.ordinal &&
          (known(r, "reason") == null ||
            known(r, "reason") === "rigid3d-invalid-view"),
      ),
      "view still refused after fresh registration",
    );
    const fresh = (sample: HostRecord, publication: string) => {
      requireFact(
        sample.ordinal > registered.ordinal &&
          sample.version! >= registered.version!,
        `${publication} used a sample from before fresh registration`,
      );
    };
    const selects = this.host.filter((r) => r.event === "selected");
    for (const selected of selects.filter(
      (r) => r.ordinal > registered.ordinal,
    ))
      fresh(this.sampleForSelection(selected), "post-registration selection");
    for (const { records } of this.transcript.live) {
      const stream = records.find((r) => r.event === "open")?.stream_id;
      for (const row of records) {
        const { sent } = row;
        if (!sent) continue;
        need(finite(sent.delivery_frame), "missing live delivery frame");
        if (sent.delivery_frame < registered.process_frame!) continue;
        need(
          stream && finite(sent.seq),
          "missing post-registration live send identity",
        );
        const matches = selects.filter(
          (r) => r.stream_id === stream && r.seq === sent.seq,
        );
        if (!matches.length && finalSendAtDisarm(records, row)) {
          need(
            finite(sent.sample_frame),
            "missing post-registration live sample frame",
          );
          // With no selection, only its capture frame can show the send is fresh.
          for (const sample of this.host) {
            if (
              sample.event !== "sample" ||
              sample.ordinal >= registered.ordinal
            )
              continue;
            requireFact(
              sent.sample_frame > sample.frame!,
              "post-registration live send used a sample from before fresh registration",
            );
          }
          continue;
        }
        need(
          matches.length,
          "missing selection for post-registration live send",
        );
        requireFact(
          matches.length === 1,
          "duplicate selection for post-registration live send",
        );
        const sample = this.sampleForSelection(matches[0]);
        need(
          finite(sent.sample_frame),
          "missing post-registration live sample frame",
        );
        requireFact(
          sent.sample_frame === sample.frame,
          "post-registration live send disagrees with selected sample",
        );
        fresh(sample, "post-registration live send");
      }
    }
    // The resume signal follows registration and the last pre-refusal picture.
    const resumed = this.transcript.driver.find((r) => r.event === "resumed");
    need(resumed, "missing driver resume boundary");
    const beforeResume = new Set(this.prefix(resumed));
    const freshAccepted = new Set<string>();
    for (const row of this.observations) {
      if (
        row.event === "accepted" &&
        this.joined(row).sample.ordinal > registered.ordinal
      )
        freshAccepted.add(row.run);
      if (
        (row.event === "draw" || row.event === "ready") &&
        (freshAccepted.has(row.run) || !beforeResume.has(row))
      )
        fresh(this.joined(row).sample, "post-registration presentation");
    }
    const paused = this.transcript.driver.find((r) => r.event === "paused");
    need(paused, "missing driver pause");
    const send = this.sends.find(
      (r) => r.ordinal > paused.ordinal && r.kind === "down",
    );
    need(send?.ready, "missing resumed press identity");
    const ready = this.ready().find((r) => samePicture(r, send.ready!));
    need(ready, "missing picture that licensed resumed press");
    const joined = this.joined(ready);
    fresh(joined.sample, "resumed press");
    return `resumed press used sample frame ${joined.sample.frame} after registration ordinal ${registered.ordinal}`;
  }

  lateAckOrder(ref: PictureRef): LateAckOrder {
    // With no current picture, end_read names only the connection and its stream.
    const rows = this.observations.filter(
      (r) =>
        samePicture(r, ref) ||
        (r.event === "end_read" &&
          r.seq === undefined &&
          r.run === ref.run &&
          r.generation === ref.generation &&
          r.stream_id === ref.stream_id),
    );
    const events: LateAckOrder["events"] = [];
    let endRead: ReceiverRecord | undefined;
    for (const row of rows) {
      if (row.event === "ack_sent" && row.stage === "submitted")
        events.push({
          event: "submitted",
          ordinal: row.ordinal,
          observer_us: row.observer_us,
        });
      if (row.event === "end_read") endRead = row;
      if (
        [
          "end_read",
          "ready",
          "invalidated",
          "submit_unresolved",
          "submit_aborted",
        ].includes(row.event)
      ) {
        events.push({
          event: row.event,
          ordinal: row.ordinal,
          observer_us: row.observer_us,
        });
      }
    }
    // The observer stamps each row from one monotonic clock as it writes it.
    const reported = new Set(events.map((e) => e.ordinal));
    let latest = -Infinity;
    for (const row of this.observations) {
      if (row.run !== ref.run) continue;
      if (reported.has(row.ordinal)) {
        need(
          finite(row.observer_us),
          `missing observer_us on late ${row.event}`,
        );
        requireFact(
          row.observer_us >= latest,
          `late ${row.event} observer_us decreased within the receiver journal`,
        );
      }
      if (finite(row.observer_us)) latest = Math.max(latest, row.observer_us);
    }
    const ready = rows.find((r) => r.event === "ready");
    const invalidated = rows.find(
      (r) => r.event === "invalidated" && (!ready || r.ordinal > ready.ordinal),
    );
    const order: LateAckOrder = {
      picture: ref,
      events,
      ready_to_invalidation_us:
        ready && invalidated
          ? invalidated.observer_us - ready.observer_us
          : null,
      // Both late-ACK legs deliberately start the click gate at seq 3.
      // An erroneous seq 2 ready still violates the observer contract.
      driver_first_seq: 3,
      driver_could_send_between: !!ready && ready.seq! >= 3,
      driver_payloads_in_window:
        ready && finite(ready.end_offset)
          ? this.sends.filter(
              (send) =>
                send.journal_offset! >= ready.end_offset! &&
                (!invalidated ||
                  send.journal_offset! < invalidated.end_offset!),
            ).length
          : 0,
    };
    this.lateOrder.push(order);
    const lateReady = rows.find(
      (r) => r.event === "ready" && endRead && r.ordinal > endRead.ordinal,
    );
    if (endRead && lateReady) {
      throw new Judgment(
        "fail",
        `ready ${lateReady.ordinal} published after end read (observation ${endRead.ordinal})`,
      );
    }
    return order;
  }
  lateRelayProof(
    waiting: ReceiverRecord,
    relay: RelayRecord[],
    end: LiveRecord,
    inbound: RelayRecord,
    outbound: RelayRecord,
    close?: RelayRecord,
  ): void {
    const prefixes = relay.filter((r) => r.event === "submit_prefix");
    need(prefixes.length, "missing relay submit prefix");
    requireFact(prefixes.length === 1, "duplicate relay submit prefix");
    const prefix = prefixes[0];
    need(
      finite(prefix.ack_prefix_bytes) &&
        finite(prefix.ack_frame_bytes) &&
        finite(prefix.complete_filler_frames) &&
        finite(prefix.filler_wire_bytes) &&
        finite(prefix.bytes_read),
      "missing partial submit measurement",
    );
    requireFact(
      [
        prefix.ack_prefix_bytes,
        prefix.ack_frame_bytes,
        prefix.complete_filler_frames,
        prefix.filler_wire_bytes,
        prefix.bytes_read,
        waiting.filler_frames,
        waiting.filler_wire_bytes,
        waiting.buffered,
      ].every(Number.isSafeInteger) &&
        prefix.ack_prefix_bytes > 0 &&
        prefix.ack_prefix_bytes < prefix.ack_frame_bytes &&
        prefix.ack_frame_bytes <= 131 &&
        prefix.complete_filler_frames >= 0 &&
        prefix.filler_wire_bytes >= 0,
      "invalid partial ACK prefix measurement",
    );
    requireFact(
      prefix.complete_filler_frames === waiting.filler_frames &&
        prefix.filler_wire_bytes === waiting.filler_wire_bytes &&
        prefix.ack_frame_bytes === waiting.buffered! + 6,
      "relay prefix disagrees with receiver waiting measurement",
    );
    requireFact(
      prefix.bytes_read === prefix.filler_wire_bytes + prefix.ack_prefix_bytes,
      "relay prefix byte count disagrees with filler and partial ACK",
    );
    requireFact(
      inbound.event === "frame" &&
        outbound.event === "frame" &&
        inbound.opcode === 1 &&
        outbound.opcode === 1 &&
        inbound.length === waiting.buffered &&
        outbound.length === waiting.buffered,
      "relay prefix disagrees with completed ACK length or frame type",
    );
    const ends = relay.filter(
      (r) => r.record === "end" && r.event !== "undelivered",
    );
    need(
      ends.every((r) => r.direction && r.side && finite(r.opcode)),
      "missing relay end frame identity",
    );
    requireFact(
      ends.every(
        (r) =>
          r.event === "frame" &&
          r.direction === "host-to-receiver" &&
          r.opcode === 2,
      ),
      "wrong relay end direction or opcode",
    );
    const received = ends.filter((r) => r.side === "received");
    const forwarded = ends.filter((r) => r.side === "forwarded");
    requireFact(
      received.length <= 1 && forwarded.length <= 1,
      "duplicate relay end",
    );
    requireFact(
      ends.length === received.length + forwarded.length,
      "wrong relay end side",
    );
    need(
      received.length && forwarded.length,
      "missing received/forwarded relay end",
    );
    const original = received[0];
    const delivered = forwarded[0];
    need(
      original.sha256 && delivered.sha256,
      "missing relay end digest or length",
    );
    requireFact(
      original.sha256 === delivered.sha256 &&
        original.length === delivered.length,
      "relay changed end frame",
    );
    const resumes = relay.filter((r) => r.event === "resume");
    need(resumes.length, "missing relay resume");
    requireFact(resumes.length === 1, "duplicate relay resume");
    const resume = resumes[0];
    const ordered = [
      prefix,
      original,
      delivered,
      ...(close ? [close] : []),
      resume,
      inbound,
      outbound,
    ];
    need(
      finite(end.t_us) &&
        ordered.every((r) => finite(r.t_us) && finite(r.ordinal)),
      "missing relay sequence order evidence",
    );
    requireFact(
      ordered.every(
        (r, i) =>
          i === 0 ||
          (ordered[i - 1].ordinal < r.ordinal &&
            ordered[i - 1].t_us <= r.t_us &&
            relay.indexOf(ordered[i - 1]) < relay.indexOf(r)),
      ),
      "relay reordered prefix, end, resume or ACK",
    );
    requireFact(
      end.t_us < resume.t_us,
      "host end did not precede relay resume",
    );
    requireFact(
      !relay.some(
        (r) =>
          r.opcode === 8 &&
          r !== close &&
          (r.ordinal < resume.ordinal ||
            (finite(r.t_us) && r.t_us < resume.t_us) ||
            relay.indexOf(r) < relay.indexOf(resume)),
      ),
      close
        ? "unexpected additional CLOSE before resume"
        : "CLOSE before resume in end-only leg",
    );
  }
  lateAck(): string {
    const waiting = this.observations.filter(
      (r) => r.event === "submit_waiting",
    );
    need(waiting.length, "missing unique pending-submit observation");
    requireFact(waiting.length === 1, "duplicate pending-submit observations");
    const ref = pictureRef(waiting[0]);
    const pendingRows = this.observations.filter((r) => samePicture(r, ref));
    const polls = this.observations.filter(
      (r) => r.event === "submit_race_poll",
    );
    need(polls.length, "missing replay submit poll");
    const sent = pendingRows.find(
      (r) => r.event === "ack_sent" && r.stage === "submitted",
    );
    const unsettled = pendingRows.find((r) => r.event === "submit_unresolved");
    // The receiver probes a send that never queued and fails the run there. It
    // records the wait only for one that did.
    requireFact(
      !pendingRows.some((r) => r.event === "submit_probe"),
      "submit probe for the picture that waited in the queue",
    );
    // With no bytes left on an open socket, the receiver records a send.
    requireFact(
      !pendingRows.some(
        (r) =>
          r.event === "submit_unresolved" &&
          known(r, "socket_state") === 1 &&
          finite(r.buffered) &&
          r.buffered <= 0,
      ),
      "unresolved send on an open socket had no bytes left",
    );
    // A connected socket that is no longer open is closing or closed, and
    // WebSocketPeer then reports no buffered bytes. The receiver may omit them.
    for (const row of pendingRows) {
      if (row.event !== "submit_unresolved") continue;
      const state = known(row, "socket_state");
      if (state === undefined) continue;
      requireFact(
        state === 1 || state === 2 || state === 3,
        "unresolved send reports a socket state no connected socket has",
      );
      if (finite(row.buffered))
        requireFact(
          isCount(row.buffered) && (state === 1 || row.buffered === 0),
          "unresolved send reports bytes its socket cannot hold",
        );
    }
    for (const poll of polls) {
      for (const field of ["run", "stream_id", "session_id"] as const)
        need(poll[field] !== "", `missing late poll ${field}`);
      requireFact(
        samePicture(poll, ref) && sampleKey(poll) === sampleKey(waiting[0]),
        "late poll disagrees with pending submit",
      );
      // Reading end does not settle a queued send: polling continues after it
      // when an earlier poll delivered packets and left bytes buffered.
      const stillPendingAt = (endRead: ReceiverRecord) => {
        const earlier = polls.filter((p) => p.ordinal < endRead.ordinal);
        return earlier.some(
          (p) => p.open === true && p.buffered_after! > 0 && p.packets! > 0,
        );
      };
      requireFact(
        poll.ordinal > waiting[0].ordinal &&
          pendingRows.every(
            (r) =>
              ![
                "submit_unresolved",
                "submit_aborted",
                "end_read",
                "invalidated",
                "ready",
              ].includes(r.event) ||
              poll.ordinal < r.ordinal ||
              (r.event === "end_read" && stillPendingAt(r)),
          ),
        "late poll is outside pending submit waiting and outcome",
      );
      if (!poll.open) {
        // A poll that finds the socket closed is the receiver's last: it
        // records the unresolved send next.
        requireFact(
          poll === polls[polls.length - 1],
          "late poll found the socket closed before the final poll",
        );
        requireFact(
          !sent || sent.ordinal < poll.ordinal,
          "submitted ACK followed a poll that found the socket closed",
        );
        // Both counters read zero unless the socket is open. The end-only leg
        // fails any closed poll: its final one must show a drained socket.
        requireFact(
          this.leg === "late-ack-end" ||
            (poll.packets === 0 && poll.buffered_after === 0),
          "late poll of a closed socket reports packets or buffered bytes",
        );
      } else if (poll.buffered_after! <= 0) {
        // A drained send is recorded before the row of the poll that saw it.
        requireFact(
          sent || !unsettled,
          "late poll left no bytes before an unresolved send",
        );
        need(sent, "missing submitted ACK for drained late poll");
        requireFact(
          sent.ordinal < poll.ordinal,
          "drained late poll preceded submitted ACK observation",
        );
      } else {
        // The count drops only when a whole message is out, the host sends no
        // ping, and the submitted ACK is the one message queued at the wait.
        requireFact(
          poll.buffered_after! >= waiting[0].buffered!,
          "late poll left part of the queued ACK counted",
        );
      }
      // Last, so the rules above name what a count below zero contradicts.
      requireFact(
        isCount(poll.packets) && isCount(poll.buffered_after),
        "late poll counts are not whole numbers",
      );
    }
    // The iteration that records the send writes the row of the same poll and
    // then settles the entry, so at most that one replay poll follows the send.
    if (sent) {
      const after = polls.filter((p) => p.ordinal > sent.ordinal);
      // The end-only leg holds its final poll to the drained state below.
      requireFact(
        after.length <= 1 &&
          (this.leg === "late-ack-end" ||
            after.every((p) => p.open === true && p.buffered_after === 0)),
        "replay poll after the recorded send is not its one drained poll",
      );
      requireFact(
        sent.sent_us! <= sent.observer_us! &&
          after.every((p) => p.returned_us! <= sent.sent_us!),
        "submitted ACK was recorded as sent outside its drained poll",
      );
      // The send row and the row of that poll are written back to back, with no
      // drain between them.
      requireFact(
        after.every((p) => sent.observer_us! <= p.observer_us!),
        "late poll row is stamped before the send it saw",
      );
      requireFact(
        !this.observations.some(
          (r) =>
            r.event === "end_read" &&
            known(r, "run") === ref.run &&
            r.ordinal > sent.ordinal &&
            after.some((p) => r.ordinal < p.ordinal),
        ),
        "end read between the recorded send and its poll",
      );
    }
    // A poll row is written only for a send still queued when its iteration
    // began. The send deadline is set once, at the queue time, and an expired
    // send ends the run before it is polled.
    const queued = waiting[0].queued_us!;
    for (const poll of polls) {
      requireFact(
        poll.buffered_before! > 0,
        "late poll began with nothing queued",
      );
      requireFact(
        poll.deadline_us === queued + SUBMIT_TIMEOUT_US,
        "late poll deadline is not that of the queued send",
      );
      requireFact(
        queued <= poll.entered_us! &&
          poll.entered_us! <= poll.returned_us! &&
          poll.entered_us! < poll.deadline_us!,
        "late poll times are outside the queued send",
      );
      // One clock stamps the return and then the row.
      requireFact(
        poll.returned_us! <= poll.observer_us!,
        "late poll row is stamped before the poll returned",
      );
    }
    // A row under no name the receiver writes may be a replay poll: what
    // compares a poll with its neighbour needs every name.
    const everyRowNamed = this.observations.every((r) =>
      this.scene.receiverEvents.has(r.event),
    );
    // Nothing is sent or polled between the waiting row and the first replay
    // poll, or between two replay polls.
    if (everyRowNamed) {
      let bytes = waiting[0].buffered!;
      let returned = queued;
      for (const poll of polls) {
        requireFact(
          poll.buffered_before === bytes,
          "queued bytes changed between late polls",
        );
        requireFact(poll.entered_us! >= returned, "late polls overlap");
        bytes = poll.buffered_after!;
        returned = poll.returned_us!;
      }
    }
    const order = this.lateAckOrder(ref);
    // The end record is read from the drain that follows a replay poll, and only
    // a poll that holds a packet has one to drain.
    const endRead = order.events.find((r) => r.event === "end_read");
    if (endRead && everyRowNamed) {
      const poll = polls.filter((p) => p.ordinal < endRead.ordinal).at(-1);
      if (poll)
        requireFact(
          poll.packets! > 0,
          "end read after a replay poll that found no packet",
        );
    }
    const connection = this.connection(ref.stream_id);
    const log = connection.records;
    const ends = log.filter((r) => r.event === "end");
    requireFact(ends.length <= 1, "duplicate host end event");
    const end = ends[0];
    if (end) {
      need(end.reason, "missing host end reason");
      requireFact(
        end.reason === "disarm",
        "host end reason disagrees with disarm",
      );
    }
    const ack = log.find(
      (r) =>
        r.event === "ack" &&
        r.stream_id === ref.stream_id &&
        r.seq === ref.seq &&
        r.stage === "submitted",
    );
    const relay = this.transcript.relay;
    need(relay, "missing late ACK relay journal");
    const madeCloses = relay.filter((r) => r.relay_made && r.opcode === 8);
    const relayedCloses = madeCloses.filter((r) => r.event !== "undelivered");
    if (this.leg === "late-ack-close") {
      need(relayedCloses.length, "missing relay-made CLOSE");
      requireFact(madeCloses.length === 1, "duplicate relay-made CLOSE");
      const close = relayedCloses[0];
      need(
        close.side && close.direction && finite(close.close_code),
        "missing relay-made CLOSE identity",
      );
      requireFact(
        close.event === "frame" &&
          close.side === "forwarded" &&
          close.direction === "host-to-receiver",
        "relay-made CLOSE was not forwarded host-to-receiver",
      );
      need(end && finite(end.t_us), "missing host end/CLOSE order evidence");
      requireFact(
        close.close_code === 1000 && end.t_us < close.t_us!,
        "relay-made CLOSE preceded host end or had wrong code",
      );
    } else
      requireFact(
        !madeCloses.length,
        "unexpected relay-made CLOSE in end-only leg",
      );
    const matching = relay.filter(
      (r) =>
        r.event === "frame" &&
        r.direction === "receiver-to-host" &&
        r.stream_id === ref.stream_id &&
        r.seq === ref.seq &&
        r.stage === "submitted",
    );
    const inbound = matching.filter((r) => r.side === "received");
    const outbound = matching.filter((r) => r.side === "forwarded");
    need(
      inbound.length && outbound.length,
      "missing original/forwarded late ACK bytes",
    );
    requireFact(
      inbound.length === 1 && outbound.length === 1,
      "duplicate relay late ACK",
    );
    need(
      inbound[0].sha256 && outbound[0].sha256,
      "missing relay ACK digest or length",
    );
    requireFact(
      inbound[0].sha256 === outbound[0].sha256 &&
        inbound[0].length === outbound[0].length &&
        inbound[0].ordinal < outbound[0].ordinal &&
        inbound[0].t_us <= outbound[0].t_us &&
        (!ack || outbound[0].t_us <= ack.t_us) &&
        (!end || !finite(end.t_us) || end.t_us < inbound[0].t_us) &&
        relayedCloses.every((close) => close.t_us < inbound[0].t_us),
      "relay changed or reordered the late submitted ACK",
    );
    // Only two numbers order a CLOSE against the host end. lateRelayProof and
    // the relay pairing answer for a time that is none.
    const receiverFirst = relay.some(
      (r) =>
        r.opcode === 8 &&
        r.direction === "receiver-to-host" &&
        end &&
        finite(end.t_us) &&
        finite(r.t_us) &&
        r.t_us < end.t_us,
    );
    requireFact(!receiverFirst, "receiver initiated close before host end");
    need(ack, "no submitted ACK for the pending picture reached the host");
    const records = this.observations.filter((r) => samePicture(r, ref));
    const submitted = records.filter(
      (r) => r.event === "ack_sent" && r.stage === "submitted",
    );
    const unresolved = records.filter((r) => r.event === "submit_unresolved");
    need(
      submitted.length + unresolved.length,
      "missing receiver submitted/unresolved outcome for late ACK",
    );
    requireFact(
      submitted.length + unresolved.length === 1,
      "host received late submitted ACK with no unique recorded submitted/unresolved outcome",
    );
    need(
      end,
      "no host end event proving host-first close; closed_by alone is insufficient",
    );
    requireFact(
      log.indexOf(end) < log.indexOf(ack) &&
        (!finite(end.t_us) || end.t_us <= ack.t_us),
      "host end did not precede the late ACK",
    );
    this.lateRelayProof(
      waiting[0],
      relay,
      end,
      inbound[0],
      outbound[0],
      relayedCloses[0],
    );
    const firstClose = log.find((r) => r.event === "close");
    requireFact(
      !firstClose ||
        log.indexOf(firstClose) > log.indexOf(end) ||
        firstClose.closed_by !== "receiver",
      "receiver closed first in host journal",
    );
    requireFact(
      ack.credited === false && ack.ignored === "closing",
      "late submitted ACK granted credit or was not ignored as closing",
    );
    need(
      finite(connection.acks_ignored),
      "missing connection acks_ignored summary",
    );
    requireFact(
      connection.acks_ignored ===
        log.filter((r) => r.event === "ack" && !!r.ignored).length &&
        connection.acks_ignored > 0,
      "acks_ignored does not count the closing ACK",
    );
    requireFact(
      !records.some((r) => r.event === "ready"),
      "pending late ACK published readiness after the host began closing",
    );
    const revoked = records.filter((r) => r.event === "invalidated");
    need(revoked.length, "missing revocation of the late picture");
    this.submitPicture(waiting[0]);
    if (endRead) {
      const read = this.observations.find(
        (r) =>
          r.event === "end_read" &&
          known(r, "ordinal") === known(endRead, "ordinal") &&
          known(r, "run") === ref.run,
      );
      need(
        read && known(read, "seq") != null,
        "missing pending picture seq on end read",
      );
      requireFact(
        (["run", "generation", "stream_id", "seq"] as const).every(
          (field) => known(read, field) === ref[field],
        ),
        "end read does not identify the pending picture",
      );
    }
    // The last replay poll is the receiver's final look at the socket.
    const lastPoll = polls[polls.length - 1];
    if (this.leg === "late-ack-end") {
      // The socket stayed open and its queue drained, so the send is a known
      // fact. Reading end takes away readiness, not that fact.
      requireFact(
        endRead || !this.observations.some((r) => r.event === "end_read"),
        "end read does not identify the pending picture's connection",
      );
      need(endRead, "missing journaled end read");
      requireFact(
        endRead.ordinal < revoked[0].ordinal,
        "end read must precede revocation",
      );
      requireFact(
        revoked.length === 1 && revoked[0].reason === "end",
        `late picture needs one revocation with reason end, got ${revoked.map((r) => r.reason).join(", ")}`,
      );
      need(
        submitted.length,
        "send outcome was unresolved; this leg needs a send seen to drain",
      );
      requireFact(
        lastPoll.open === true && lastPoll.buffered_after === 0,
        "submitted ACK has no drained final poll",
      );
      return "host end preceded the drained late submitted ACK; ignored with no credit, no readiness after end was read";
    }
    const reason =
      endRead && endRead.ordinal < revoked[0].ordinal ? "end" : "disconnect";
    requireFact(
      revoked.length === 1 && revoked[0].reason === reason,
      `late picture needs one revocation with reason ${reason}, got ${revoked.map((r) => r.reason).join(", ")}`,
    );
    if (!unresolved.length)
      throw new Judgment(
        "unknown",
        "late ACK was journaled as submitted; no unresolved send with a host-ignored ACK",
      );
    const state = unresolved[0].socket_state;
    // WebSocketPeer.STATE_OPEN. With an open socket, only a read end makes a
    // queued send unresolved.
    const open = state === 1;
    if (open) {
      requireFact(
        endRead && endRead.ordinal < unresolved[0].ordinal,
        "unresolved send on an open socket needs an earlier end read",
      );
      need(
        finite(unresolved[0].buffered),
        "missing unresolved send buffered bytes",
      );
    } else
      need(
        unresolved[0].buffered === undefined || finite(unresolved[0].buffered),
        "invalid unresolved send buffered bytes",
      );
    requireFact(
      lastPoll.open === open,
      "unresolved send socket state disagrees with the final poll",
    );
    requireFact(
      revoked.some((r) => r.ordinal > unresolved[0].ordinal),
      "unresolved picture was not revoked after its outcome",
    );
    requireFact(
      order.driver_could_send_between === false,
      "late ACK exposed readiness",
    );
    return "host end preceded the unresolved late submitted ACK; closing ACK ignored with no credit or readiness";
  }
  reconnect(): string {
    const first = this.transcript.receiver.find((r) => r.event === "ready");
    need(first, "missing first receiver ready picture");
    const second = this.scene.legs.secondReceiver.has(this.leg);
    const secondRows = second
      ? this.transcript.receiver2
      : this.transcript.receiver.filter(
          (r) =>
            r.generation !== undefined && r.generation !== first.generation,
        );
    need(secondRows?.length, "missing second receiver/session journal");
    const accepted = secondRows.find((r) => r.event === "accepted");
    requireFact(accepted, "second receiver did not accept a fresh full first");
    requireFact(
      accepted.encoding === "full" && accepted.seq === 1,
      "second receiver did not accept a fresh full first",
    );
    requireFact(
      accepted.stream_id !== first.stream_id,
      "second receiver reused the first stream",
    );
    const ready = secondRows.find((r) => r.event === "ready");
    need(ready, "missing ready second full");
    requireFact(
      samePicture(ready, pictureRef(accepted)) &&
        this.joined(ready).state.step === this.script.finalStep,
      "second receiver did not present the fresh full of the last state",
    );
    const closure = this.host
      .filter((r) => r.event === (second ? "drained" : "closed"))
      .at(-1);
    need(closure, "missing last closure before reconnect");
    requireFact(
      this.joined(ready).selected.ordinal > closure.ordinal,
      "second connection selected before neutral closure",
    );
    const revocations = this.observations.filter(
      (r) => r.event === "invalidated" && r.reason === "disconnect",
    );
    if (this.leg === "live") {
      this.relayCut(first.stream_id, accepted.stream_id);
      need(
        revocations.length,
        "missing disconnect revocation before reconnect",
      );
      requireFact(
        revocations.length === 1,
        "expected exactly one disconnect revocation before reconnect",
      );
      const last = this.transcript.receiver
        .filter(
          (r) =>
            r.event === "accepted" &&
            r.run === first.run &&
            r.generation === first.generation,
        )
        .at(-1);
      const session = secondRows.find((r) => r.event === "session");
      need(
        last && session,
        "missing last accepted picture or second session for disconnect revocation",
      );
      const revocation = revocations[0];
      need(
        hasPictureIdentity(revocation),
        "missing disconnect revocation picture identity",
      );
      const rows = this.transcript.receiver;
      requireFact(
        samePicture(revocation, pictureRef(last)) &&
          last.ordinal < revocation.ordinal &&
          revocation.ordinal < session.ordinal &&
          rows.indexOf(last) < rows.indexOf(revocation) &&
          rows.indexOf(revocation) < rows.indexOf(session),
        "disconnect revocation did not name the last accepted picture before the second session",
      );
    } else
      requireFact(
        !revocations.length,
        "unexpected direct disconnect revocation",
      );
    return "second receiver/session begins with a fresh full of the final state after closure";
  }
  relayCut(first: string | undefined, second: string | undefined): void {
    const relay = this.transcript.relay ?? [];
    const cuts = relay.filter((r) => r.event === "cut");
    need(cuts.length, "missing live relay cut marker");
    requireFact(cuts.length === 1, "duplicate live relay cut marker");
    const cut = cuts[0];
    requireFact(cut.reason === "cut-file", "unexpected live relay cut reason");
    // The relay accepts the second connection only once it is done with the
    // first, and it marks the cut while it still serves the first.
    requireFact(
      !relay.some((r) => r.connection === 2 && r.ordinal < cut.ordinal),
      "relay row of connection 2 precedes the live relay cut",
    );
    const arms = relay.filter((r) => r.event === "cut-armed");
    need(arms.length, "missing live relay cut arm");
    need(first && second, "missing live relay cut sequence/stream");
    const submitted = (connection: number, stream: string, seq: number) =>
      relay.filter(
        (r) =>
          (r.connection === undefined || r.connection === connection) &&
          r.event === "frame" &&
          r.direction === "receiver-to-host" &&
          r.side === "forwarded" &&
          r.stage === "submitted" &&
          r.stream_id === stream &&
          r.seq === seq,
      );
    const acks = submitted(1, first, cut.seq!);
    const nextAcks = submitted(2, second, 1);
    need(
      acks.length && nextAcks.length,
      "missing submitted ACKs around live relay cut",
    );
    requireFact(
      acks.length === 1 && nextAcks.length === 1,
      "duplicate submitted ACKs around live relay cut",
    );
    const [ack] = acks,
      [next] = nextAcks;
    requireFact(
      arms.some((arm) => arm.ordinal < ack.ordinal),
      "live relay cut arm does not precede triggering ACK",
    );
    requireFact(
      ack.ordinal < cut.ordinal && cut.ordinal < next.ordinal,
      "live relay cut did not follow submitted ACK before reconnect",
    );
    // The relay marks the cut before it shuts the sockets, so a numbered row of
    // the first connection counts wherever it stands.
    const transactions = relay.filter(
      (r) =>
        forwardedTransaction(r) &&
        r.ordinal > ack.ordinal &&
        (r.connection === 1 || r.ordinal < next.ordinal),
    );
    // The next connection starts at seq 1. Its first submitted ACK bounds that delivery.
    requireFact(
      transactions.length <= 1 &&
        transactions.every(
          (r) =>
            r.seq === 1 &&
            (r.connection === undefined
              ? r.ordinal > cut.ordinal
              : r.connection === 2),
        ),
      "transaction forwarded after submitted ACK triggering live relay cut",
    );
    need(transactions.length, "missing first transaction after live relay cut");
  }
  async directMatchesLive(): Promise<string> {
    need(
      this.transcript.relayedLive,
      "missing sibling live leg for direct equivalence",
    );
    // The comparison and the reference's own judgment see one load of each
    // reference picture.
    const source = this.transcript.relayedLive;
    const loaded = new Map<string, ReturnType<Transcript["readPicture"]>>();
    const reference: Transcript = {
      ...source,
      readPicture: (path) => {
        const picture = loaded.get(path) ?? source.readPicture(path);
        loaded.set(path, picture);
        return picture;
      },
    };
    const live = new Judge("live", reference, this.pictureCache, this.scene);
    const hashes = async (judge: Judge, side: "host" | "receiver") => {
      const byStep = new Map<number, Set<string>>();
      const rows =
        side === "host"
          ? judge.host
              .filter((r) => r.event === "png")
              .map((r) => ({ path: r.path, state: judge.state(r.version) }))
          : judge
              .presented()
              .map((r) => ({ path: r.png, state: judge.joined(r).state }));
      for (const { path, state } of rows) {
        if (!state.valid) continue;
        const score = await judge.score(path, state);
        requireFact(
          !score.fault(),
          `${side} ${judge.leg} state ${this.scene.stepName(state.step)} does not match the model`,
        );
        const set = byStep.get(state.step) ?? new Set<string>();
        set.add(await judge.hash(path));
        byStep.set(state.step, set);
      }
      return byStep;
    };
    for (const side of ["host", "receiver"] as const) {
      const directHashes = await hashes(this, side),
        liveHashes = await hashes(live, side);
      for (let step = 0; step <= this.script.finalStep; step++) {
        const a = directHashes.get(step),
          b = liveHashes.get(step);
        need(
          a?.size && b?.size,
          `missing ${side} state ${this.scene.stepName(step)} PNG for equivalence`,
        );
        requireFact(
          a.size === 1 && b.size === 1 && [...a][0] === [...b][0],
          `${side} state ${this.scene.stepName(step)} PNG bytes differ across direct and live`,
        );
      }
    }
    // Matching pictures prove nothing against a reference that does not pass.
    const own = await checkLeg(
      "live",
      reference,
      this.pictureCache,
      this.scene,
    );
    need(
      own.verdict === "pass",
      `live reference does not pass: ${own.checks
        .filter((c) => c.verdict !== "pass")
        .map((c) => `${c.name} ${c.verdict}: ${c.reason}`)
        .join("; ")}`,
    );
    return `all ${countWord(this.script.finalStep + 1)} states have byte-identical host PNGs and byte-identical receiver PNGs across direct and live`;
  }
  unarmedRefusal(): string {
    requireFact(!this.stateRows.length, "unarmed host registered a view");
    // Every connection, wherever it stands: the refused one excuses no other.
    // Capture numbers every send, so a value without a number is none it wrote.
    // Each value is judged as it stands: a list is no send, and none of its
    // members is.
    const sends = this.transcript.live.flatMap((c) =>
      c.records.map((r) => known(r, "sent")).filter((sent) => sent),
    );
    requireFact(
      !sends.some((sent) => finite(sent?.seq)),
      "unarmed peer received a picture",
    );
    const log = this.transcript.live.find((c) =>
      c.records.some((r) => r.event === "open" && r.stream_id),
    )?.records;
    need(log, "missing real connection to the listening host");
    const error = log.find((r) => r.event === "error"),
      close = log.find((r) => r.event === "close");
    need(error && close, "missing protocol error/close on the host");
    // The disabled profile rejects the offer during control parsing, before
    // Hub's successful-hello logging point.
    need(error.detail, "missing rejected hello detail");
    need(close.code != null, "missing protocol close code");
    requireFact(
      error.reason === "protocol" &&
        error.detail ===
          'bad control message: unknown key "rigid3d" for type hello' &&
        close.code === 1002 &&
        log.indexOf(error) < log.indexOf(close),
      "unarmed peer was not refused for the rigid3d offer with protocol close 1002",
    );
    requireFact(
      !this.observations.some((r) =>
        ["accepted", "draw", "ready"].includes(r.event),
      ) &&
        !this.host.some((r) => r.event === "selected") &&
        !log.some((r) => r.sent),
      "unarmed peer received a picture",
    );
    const revoked = this.transcript.receiver.find(
      (r) => r.event === "invalidated",
    );
    need(revoked?.detail, "missing receiver detail for unarmed refusal");
    // The receiver records the close, or the host's error text if it read that
    // in an earlier poll than the close frame.
    requireFact(
      revoked.detail === "protocol: the host closed with 1002" ||
        revoked.detail === `protocol: ${error.detail}`,
      "receiver did not record this refusal with close 1002",
    );
    this.submittedAcks();
    // Its journal is where that connection's sends would stand.
    need(
      !this.transcript.unloggedConnection,
      "missing tap journal of a connection the capture summary lists",
    );
    need(!sends.length, "unreadable capture send");
    return "ordinary armed host refused actual rigid3d hello with protocol error and close 1002";
  }
}

/** Pure leg judge. All file access is injected; no host/driver processes are contacted. */
export async function checkLeg(
  leg: Leg,
  transcript: Transcript,
  pictureCache = new PictureScoreCache(),
  scene = RIGID3D_SCENE,
): Promise<CheckReport> {
  const judge = new Judge(leg, transcript, pictureCache, scene);
  const checks: Check[] = [];
  async function check(
    name: string,
    run: () => string | Promise<string>,
  ): Promise<void> {
    try {
      checks.push({ name, verdict: "pass", reason: await run() });
    } catch (error) {
      // A damaged value can make a rule throw something else. That rule has
      // judged nothing, and the other checks and the host fault test still run.
      checks.push({
        name,
        verdict: error instanceof Judgment ? error.verdict : "unknown",
        reason: error instanceof Judgment ? error.message : String(error),
      });
    }
  }
  await check("journal-ordinals", () => judge.journalOrdinals());
  await check("journal-topology", () => judge.journalTopology());
  await check("relay-pair", () => judge.relayPairs());
  await check("relay-leg", () => judge.relayLeg());
  await check("live-frame", () => judge.liveFrames());
  await check("live-open", () => judge.liveOpen());
  await check("live-delivery", () => judge.liveDelivery());
  await check("live-close", () => judge.liveClose());
  await check("host-ack", () => judge.hostAcks());
  await check("host-ack-summary", () => judge.hostAckSummary());
  await check("host-lifecycle", () => judge.hostLifecycle());
  await check("source-sample", () => judge.sourceSamples());
  await check("host-png", () => judge.hostPngs());
  await check("policies", () => judge.policies());
  await check("receiver-metadata", () => judge.receiverMetadata());
  await check("receiver-session", () => judge.receiverSessions());
  await check("receiver-stages", () => judge.receiverStages());
  await check("receiver-revoke", () => judge.receiverRevocations());
  if (leg === "unarmed-peer")
    await check("refusal", () => judge.unarmedRefusal());
  else {
    await check("sample-join", () => judge.sampleJoin());
    await check("world-binding", () => judge.worldBinding());
    if (leg === "pose") {
      await check("posed-camera", () => judge.posedCamera());
      // Listed only when it does not pass, so a posed run reports as before.
      if (checks.at(-1)?.verdict === "pass") checks.pop();
    }
    await check("receiver-pixels", () => judge.pictures(["receiver"]));
    await check("host-pixels", () => judge.pictures(["host"]));
    for (const [name, region] of scene.regions)
      await check(name, () => judge.pictures(["host", "receiver"], region));
    await check("transitions", () => judge.transitions());
    if (leg !== "pose") await check("track-pairs", () => judge.trackPairs());
    if (scene.legs.click.has(leg)) {
      if (leg !== "local-reference")
        await check("outbound-coordinates", () =>
          judge.coordinates("outbound"),
        );
      await check("ingress-coordinates", () => judge.coordinates("ingress"));
      await check("pick-coordinates", () => judge.coordinates("pick"));
      if (leg === "center-stuck")
        await check("center-stuck-pattern", () =>
          (["outbound", "ingress", "pick"] as const)
            .map((side) => judge.coordinates(side, true))
            .join("; "),
        );
      await check("recipients", () => judge.recipients());
      await check("one-transition-per-press", () => judge.oneTransition());
      await check("neutral-release", () => judge.neutralRelease());
      await check("closure", () => judge.closure());
    } else await check("no-send-effects", () => judge.noSendEffects());
    await check("release-picks", () => judge.releasePicks());
    if (leg !== "pose" && leg !== "local-reference")
      await check("no-input-after-fault", () => judge.noInputAfterFault());
    if (scene.legs.delayed.has(leg)) await check("delay", () => judge.delay());
    if (scene.legs.invalid.has(leg)) {
      await check("refusal", () => judge.refusal());
      await check("recovery", () => judge.recovery());
      await check("pause-single-use", () => judge.pauseSingleUse());
    }
    if (scene.legs.late.has(leg))
      await check("late-ack", () => judge.lateAck());
    if (scene.legs.secondReceiver.has(leg) || leg === "live")
      await check("reconnect", () => judge.reconnect());
    if (leg === scene.comparedWithLive)
      await check("direct-matches-live", () => judge.directMatchesLive());
    for (const [name, run] of scene.checks?.(judge) ?? [])
      await check(name, run);
  }
  const timedOut = [
    ...judge.transcript.driver,
    ...(judge.transcript.driver2 ?? []),
  ].some((r) => r.event === "timeout" || r.event === "inconclusive");
  await check("completion", async () => {
    need(!timedOut, "driver transition or leg watchdog expired");
    // A driver's result is one row, after which it writes no row but the one for
    // a watchdog, answered above. Judged before the evidence below, which a gap
    // can end. A later row without a usable event is left to that evidence.
    const written = new Set([
      "consider",
      "skipped",
      "send",
      "superseded",
      "paused",
      "resumed",
      "unresolved",
      "complete",
      "stopped",
    ]);
    for (const [rows, label] of [
      [judge.transcript.driver, "primary driver"],
      [judge.transcript.driver2 ?? [], "second observer"],
    ] as const) {
      const result = rows.findIndex(
        (r) => r.event === "complete" || r.event === "stopped",
      );
      requireFact(
        result < 0 || !rows.slice(result + 1).some((r) => written.has(r.event)),
        `${label} recorded another row after its final result`,
      );
    }
    need(
      judge.transcript.host.some((r) => r.event === "end"),
      "missing host end record",
    );
    const checkDriver = (
      rows: DriverRecord[] | undefined,
      receiver: ReceiverRecord[] | undefined,
      label: string,
      expected: string,
      noSend = false,
    ) => {
      const final = rows?.at(-1);
      need(
        final && (final.event === "complete" || final.event === "stopped"),
        `missing ${label} final record`,
      );
      requireFact(
        final.event === expected,
        `${label} ended with ${final.event}; expected ${expected}`,
      );
      const sends = rows?.filter((r) => r.event === "send").length ?? 0;
      requireFact(
        final.count === sends,
        `${label} count ${final.count} differs from ${sends} sends`,
      );
      if (noSend) requireFact(sends === 0, `${label} must record zero sends`);
      if (final.event === "complete")
        completionBoundary(
          final,
          rows!,
          receiver ?? [],
          label,
          leg === "no-send",
        );
    };
    if (leg !== "unarmed-peer")
      checkDriver(
        judge.transcript.driver,
        judge.transcript.receiver,
        "primary driver",
        scene.legs.fault.has(leg) ? "stopped" : "complete",
        leg === "pose" || leg === "local-reference" || leg === "no-send",
      );
    else
      requireFact(
        !judge.transcript.driver.length && !judge.transcript.driver2?.length,
        "unarmed peer must have no driver records",
      );
    if (scene.legs.secondReceiver.has(leg))
      checkDriver(
        judge.transcript.driver2,
        judge.transcript.receiver2,
        "second observer",
        "complete",
        true,
      );
    if (scene.legs.click.has(leg) && leg !== "local-reference")
      await judge.finalClickPicture();
    return "host end and final driver records agree with recorded payload counts";
  });
  if (judge.gaps.length)
    checks.push({
      name: "records",
      verdict: "unknown",
      reason: judge.gaps.join("; "),
    });
  const flaws = transcript.pictureFlaws;
  if (flaws?.length)
    checks.push({
      name: "png-names",
      verdict: flaws.some((f) => f.verdict === "fail") ? "fail" : "unknown",
      reason: flaws.map((f) => f.reason).join("; "),
    });
  const sabotage = new Set([
    "outbound-coordinates",
    "ingress-coordinates",
    "pick-coordinates",
  ]);
  // Of all findings, only a host fault and what the scene says stands
  // without the driver outrank a driver timeout.
  const verdict: Verdict =
    judge.hostFault() || scene.standingFault?.(judge)
      ? "fail"
      : timedOut
        ? "unknown"
        : leg === "center-stuck"
          ? checks.some((c) => c.verdict === "fail" && !sabotage.has(c.name))
            ? "fail"
            : checks.some((c) => c.verdict === "unknown")
              ? "unknown"
              : [...sabotage].every((name) =>
                    checks.some((c) => c.name === name),
                  ) &&
                  checks.every(
                    (c) =>
                      c.verdict === (sabotage.has(c.name) ? "fail" : "pass"),
                  )
                ? "pass"
                : "fail"
          : checks.some((c) => c.verdict === "fail")
            ? "fail"
            : checks.some((c) => c.verdict === "unknown")
              ? "unknown"
              : "pass";
  return {
    leg,
    verdict,
    checks,
    ...(scene.legs.late.has(leg) ? { late_ack_order: judge.lateOrder } : {}),
  };
}

/** Preserve byte offsets, not character counts, for the readiness-prefix check. */
export function parseJsonl<T>(bytes: Buffer): T[] {
  const rows: T[] = [];
  let start = 0;
  while (start < bytes.length) {
    const end = bytes.indexOf(10, start);
    if (end < 0) throw new Error(`incomplete JSONL record at byte ${start}`);
    const line = bytes.subarray(start, end).toString("utf8");
    if (line.trim())
      rows.push({ ...JSON.parse(line), end_offset: end + 1 } as T);
    start = end + 1;
  }
  return rows;
}
async function readRecords<T>(path: string | undefined): Promise<T[]> {
  return path ? parseJsonl<T>(await readFile(path)) : [];
}
async function findJournals(directory: string): Promise<string[]> {
  const result: string[] = [];
  for (const entry of await readdir(directory, { withFileTypes: true })) {
    const path = join(directory, entry.name);
    if (entry.isDirectory()) result.push(...(await findJournals(path)));
    else if (
      entry.isFile() &&
      (entry.name.endsWith(".jsonl") || entry.name === "live-summary.json")
    )
      result.push(path);
  }
  return result;
}
/**
 * Where a picture row's PNG is read: beside its journal, under the filename of
 * the row's path. Archived journals retain their original absolute paths, so
 * only the filename is portable, and nothing outside that folder is opened.
 * `name` is the one the row's numbers give, undefined when one of them is not a
 * number. A wrong name, or a relative path that leaves the folder, contradicts
 * the row; a missing number or a path that is no string leaves it without
 * evidence. Neither stops the read, so the other rows, a host error among them,
 * are still judged. A path that is no string leaves the row's field without a
 * value, so that no rule compares it.
 */
function attachPath(
  base: string,
  path: unknown,
  name: string | undefined,
  flaws: Map<string, PictureFlaw["verdict"]>,
): string | undefined {
  if (typeof path !== "string") {
    flaws.set("a PNG path that is not a string", "unknown");
    return undefined;
  }
  const file = basename(path);
  if (
    (!isAbsolute(path) && path !== file) ||
    (name !== undefined && file !== name)
  )
    flaws.set(
      `invalid PNG name ${path}; expected ${name ?? "a file in its folder"}`,
      "fail",
    );
  else if (name === undefined)
    flaws.set(`missing picture numbers for PNG ${path}`, "unknown");
  return join(base, file);
}
export async function readPng(path: string): Promise<Picture | undefined> {
  try {
    const bytes = await readFile(path);
    const rgba = await decodePngRgba(path);
    return (
      rgba && {
        ...rgba,
        sha256: createHash("sha256").update(bytes).digest("hex"),
      }
    );
  } catch {
    return undefined;
  }
}

export async function readLeg(
  directory: string,
  leg: Leg,
  scene = RIGID3D_SCENE,
): Promise<Transcript> {
  directory = resolve(directory);
  const paths = await findJournals(directory);
  const find = (name: string) => paths.find((p) => basename(p) === name);
  const hostPath = find("host.jsonl");
  const host = await readRecords<HostRecord>(hostPath);
  const flaws = new Map<string, PictureFlaw["verdict"]>();
  for (const row of host)
    if (row.path != null && row.path !== "" && hostPath)
      row.path = attachPath(
        dirname(hostPath),
        row.path,
        finite(row.version)
          ? `host-${String(row.version).padStart(4, "0")}.png`
          : undefined,
        flaws,
      );
  const observations = paths.filter(
    (p) => basename(p) === "observations.jsonl",
  );
  // Only the part below the leg names the receivers.
  const secondPath = observations.find((p) =>
    relative(directory, dirname(p)).split("/").includes("receiver-2"),
  );
  const firstPath = observations.find((p) => p !== secondPath);
  const secondDriverPath =
    secondPath &&
    paths.find((p) => p === join(dirname(secondPath), "observer-driver.jsonl"));
  const loadReceiver = async (path: string | undefined) => {
    const rows = await readRecords<ReceiverRecord>(path);
    for (const row of rows)
      if (row.png != null && row.png !== "" && path)
        row.png = attachPath(dirname(path), row.png, scene.pngName(row), flaws);
    return rows;
  };
  const summaryPath = find("live-summary.json");
  const summary = summaryPath
    ? (JSON.parse(await readFile(summaryPath, "utf8")) as {
        connections?: {
          connection: number;
          acks_ignored: number;
          stream_id?: string;
          close_code?: number | null;
          closed_by?: string | null;
          close_reason?: string | null;
        }[];
      })
    : undefined;
  const live: LiveConnection[] = [];
  for (const path of paths.filter((p) =>
    /^live-\d+\.jsonl$/.test(basename(p)),
  )) {
    const records = await readRecords<LiveRecord>(path);
    const journalConnection = Number(
      basename(path, ".jsonl").slice("live-".length),
    );
    const evidence = summary?.connections?.find(
      (c) => c.connection === journalConnection,
    );
    live.push({
      records,
      journalConnection,
      summaryStreamId: evidence?.stream_id ?? undefined,
      ...(evidence
        ? {
            summaryClose: {
              code: evidence.close_code,
              closedBy: evidence.closed_by,
              reason: evidence.close_reason,
            },
          }
        : {}),
      acks_ignored: evidence?.acks_ignored,
    });
  }
  const listed = Array.isArray(summary?.connections) ? summary.connections : [];
  const unlogged = listed.some(
    (c) => !live.some((l) => l.journalConnection === c?.connection),
  );
  const receiver = await loadReceiver(firstPath);
  const receiver2 = secondPath ? await loadReceiver(secondPath) : undefined;
  const relayPath = find("relay.jsonl");
  const result: Transcript = {
    host,
    receiver,
    ...(receiver2 ? { receiver2 } : {}),
    ...(unlogged ? { unloggedConnection: true } : {}),
    ...(flaws.size
      ? {
          pictureFlaws: [...flaws].map(([reason, verdict]) => ({
            verdict,
            reason,
          })),
        }
      : {}),
    driver: await readRecords<DriverRecord>(find("driver.jsonl")),
    ...(secondDriverPath
      ? { driver2: await readRecords<DriverRecord>(secondDriverPath) }
      : {}),
    live,
    ...(relayPath ? { relay: await readRecords<RelayRecord>(relayPath) } : {}),
    readPicture: async (path) => {
      try {
        if (!(await lstat(path)).isFile()) return undefined;
        return readPng(path);
      } catch {
        return undefined;
      }
    },
  };
  if (leg === scene.comparedWithLive) {
    try {
      const relayed = await readLeg(
        join(dirname(directory), "live"),
        "live",
        scene,
      );
      // A live leg whose own pictures are in doubt is no reference.
      if (!relayed.pictureFlaws) result.relayedLive = relayed;
    } catch {
      /* A direct-only run is incomplete until the ordinary live leg exists. */
    }
  }
  if (scene.readRecords)
    result.sceneRecords = await scene.readRecords({
      journals: paths,
      receiver: firstPath,
      receiver2: secondPath,
    });
  if (scene.sibling?.of === leg) {
    try {
      result.sibling = await readLeg(
        join(dirname(directory), scene.sibling.leg),
        scene.sibling.leg,
        scene,
      );
    } catch {
      /* The leg is incomplete until the one it is compared with exists. */
    }
  }
  return result;
}
/**
 * The scenes by the name `--scene` takes, here and in the driver; without it a
 * run is rigid3d's. Loaded on request, because a scene's module imports this one.
 */
export const SCENES = new Map<string, () => Promise<Scene>>([
  ["rigid3d", async () => RIGID3D_SCENE],
  [
    "materials",
    async () => (await import("./rigid3d-materials-scene")).MATERIALS_SCENE,
  ],
]);
async function main(): Promise<void> {
  const args = process.argv.slice(2);
  const named = args[1] === "--scene" ? args.splice(1, 2)[1] : undefined;
  const scene =
    named === undefined ? RIGID3D_SCENE : await SCENES.get(named)?.();
  const [command, leg, directory] = args;
  if (
    command !== "check" ||
    !scene?.legs.all.includes(leg as Leg) ||
    !directory
  ) {
    console.error(
      "usage: rigid3d-checks.ts check [--scene rigid3d|materials] <leg> <dir>",
    );
    process.exitCode = 2;
    return;
  }
  let report: CheckReport;
  try {
    report = await checkLeg(
      leg as Leg,
      await readLeg(directory, leg as Leg, scene),
      undefined,
      scene,
    );
  } catch (error) {
    report = {
      leg: leg as Leg,
      verdict: "unknown",
      checks: [{ name: "records", verdict: "unknown", reason: String(error) }],
    };
  }
  await writeFile(
    join(directory, "check.json"),
    `${JSON.stringify(report, null, 2)}\n`,
  );
  for (const result of report.checks)
    console.log(`${result.verdict} ${result.name}: ${result.reason}`);
  process.exitCode =
    report.verdict === "pass" ? 0 : report.verdict === "fail" ? 1 : 2;
}
if (
  process.argv[1] &&
  import.meta.url === pathToFileURL(resolve(process.argv[1])).href
)
  // Not awaited: a scene's import of this module waits for it to be loaded.
  void main();

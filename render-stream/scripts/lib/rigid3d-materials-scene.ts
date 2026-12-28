// The second rigid3d scene as the judge takes it: what each leg does, what the
// host's rows and the receiver's rows must record, and how a picture is scored.
// The expected values come from the scene's tables and the picture model, not
// from the run, so a host that agrees only with itself does not pass.
import { createHash } from "node:crypto";
import { isDeepStrictEqual } from "node:util";
import {
  type CameraArgument,
  cameraPose,
  finite,
  type HostRecord,
  type Leg,
  need,
  type Pose,
  poseValid,
  RECEIVER_EVENTS,
  RELAY_EVENTS,
  type ReceiverRecord,
  type Rgba,
  requireFact,
  type Scene,
  type SceneWorld,
  samePose,
  type Vec3,
} from "./rigid3d-checks";
import {
  guardMaterialsRecords,
  isPlacement,
  materialsChecks,
  materialsStandingFault,
  readMaterialsRecords,
} from "./rigid3d-materials-checks";
import {
  MATERIALS_CLICK_POINTS,
  type MaterialsModel,
  type MaterialsObjectName,
  type MaterialsScore,
  type MaterialsState,
  materialsClickPictureMatches,
  materialsModel,
  materialsScene,
  scoreMaterials,
} from "./rigid3d-materials-model";
import { journalTable, type Table } from "./rigid3d-records";

// The judge counts steps; state R has a number here but no click leaves it.
const STATE_NAMES: readonly MaterialsState[] = ["0", "1", "2", "3", "4", "R"];
const RETIRED = STATE_NAMES.indexOf("R");
const LEGS: readonly Leg[] = [
  "direct",
  "local-reference",
  "no-send",
  "delay",
  "retire",
  "late-join",
  "pose",
];
const CLICKS: Partial<Record<Leg, number>> = {
  direct: 4,
  "local-reference": 4,
  delay: 4,
  retire: 1,
  "late-join": 2,
};
const RECIPIENTS: readonly MaterialsObjectName[] = ["A", "B", "A", "B"];

/** One object as the host read it from its nodes. */
export interface MaterialsHostObject {
  pose: Pose;
  mesh_id: string;
  material_source: "override" | "own";
  material_id: string;
  kind: "flat" | "cutout" | "other";
  color: Rgba;
  texture_id: string | null;
  holes_pickable: boolean;
}
export type MaterialsMaterialName = "own" | "red" | "textured_a" | "textured_b";
/**
 * The host's rows. The start row has the settings, the one `content` row what
 * never changes, and each state and sample row the state and both objects.
 */
export type MaterialsHostRecord = HostRecord & {
  start_state?: string;
  grc_rigid3d?: string;
  grc_resource_hints?: string;
  vertices?: Vec3[];
  uvs?: [number, number][];
  indices?: number[];
  texture_size?: [number, number];
  texture_sha256?: string;
  mesh_id?: string;
  texture_id?: string;
  material_ids?: Record<MaterialsMaterialName, string>;
  scene_state?: string;
  a?: MaterialsHostObject | null;
  b?: MaterialsHostObject | null;
};
/** One object of a receiver row; `material` is 1 flat or 2 cutout. */
export interface MaterialsPlacement {
  mesh: string;
  material: 1 | 2;
  color: Vec3;
  texture: string;
  pose: Pose;
}
export type MaterialsReceiverRecord = ReceiverRecord & {
  objects?: MaterialsPlacement[];
};

const STAMP = "ordinal:n process_frame:n physics_frame:n us:n";
const RELAY_STAMP = "ordinal:n t_us:n hash:s";

/**
 * Version 1's table with this scene's objects and records, each entry as its
 * writer writes the row. A field the writer can leave out is not listed: the
 * PNG paths of a waiting frame that differs, and what a release has on record,
 * which depends on what was held. Its writers write null where `a` or `b` is
 * gone, as `same` before the first complete picture, as `status` when a request
 * got no HTTP status and in the resource log for a row that is no HTTP answer.
 */
function materialsTable(): Table {
  const shared = journalTable({
    world: ["scene_state:s a:o?", "b:o?"],
    picture: "objects:a",
  });
  // Receiver rows that carry the whole identity of their picture.
  const picture = shared.receiver.accepted;
  return {
    ...shared,
    // The host fixture's journal.
    host: {
      ...shared.host,
      start: `${shared.host.start} start_state:s grc_rigid3d:s grc_resource_hints:s`,
      content: `${STAMP} vertices:a uvs:a indices:a texture_size:a texture_sha256:s mesh_id:s texture_id:s material_ids:o`,
    },
    // The receiver's observer.
    receiver: {
      ...shared.receiver,
      waiting: `${picture} hashes:a`,
      waiting_frame: `${picture} drawn_frame:n same:b?`,
      fetched: `${picture} hash:s status:n? verified:b`,
      live: `${picture} live_meshes:a live_textures:a live_objects:a`,
      ended_frame:
        "observer_us:n ordinal:n process_frame:n run:s generation:n session_id:s? stream_id:s drawn_frame:n same:b png:s",
    },
    // The driver's refused press in a wait.
    driver: {
      ...shared.driver,
      refused: "journal_offset:n ordinal:n kind:s position:a",
    },
    // The relay's rows for resource requests and holds.
    relay: {
      ...shared.relay,
      "http-request": `${RELAY_STAMP} method:s`,
      "http-response": `${RELAY_STAMP} status:n`,
      hold: `${RELAY_STAMP} point:s`,
      release: `${RELAY_STAMP} point:s`,
    },
    // The runner's reduction of the host's resource log, and its own requests.
    resources: {
      resource: "ordinal:n op:s hash:s frame:n status:n?",
    },
    probes: {
      probe: "ordinal:n hash:s status:n",
    },
    // The metas of a received stream that the rules read.
    stream: {
      transaction: "seq:n textures:a blocks:a",
    },
  };
}

interface MaterialsWorldObject {
  name: MaterialsObjectName;
  pose: Pose;
  kind: string;
  source: string;
  color: Rgba;
  holesPickable: boolean;
}
interface MaterialsWorld extends SceneWorld {
  state: string;
  objects: MaterialsWorldObject[];
  /** Only on an expected world: what the picture model takes. */
  argument?: CameraArgument;
}

/** The content material each object has: textured, A's override or P's own. */
function materialName(
  name: MaterialsObjectName,
  textured: boolean,
): MaterialsMaterialName {
  if (textured) return name === "A" ? "textured_a" : "textured_b";
  return name === "A" ? "red" : "own";
}

function expectedWorld(step: number, argument: CameraArgument): MaterialsWorld {
  const state = STATE_NAMES[step];
  const { hud, objects } = materialsScene(state);
  return {
    state,
    camera: cameraPose(argument),
    argument,
    hud,
    objects: objects.map(({ name, position, textured, color }) => ({
      name,
      pose: [[1, 0, 0], [0, 1, 0], [0, 0, 1], position],
      kind: textured ? "cutout" : "flat",
      source: materialName(name, textured) === "own" ? "own" : "override",
      color,
      holesPickable: !textured,
    })),
  };
}

function numbers(value: unknown, length: number): value is number[] {
  return Array.isArray(value) && value.length === length && value.every(finite);
}

function sameNumbers(a: readonly number[], b: readonly number[]): boolean {
  return a.length === b.length && a.every((v, i) => Math.abs(v - b[i]) <= 1e-6);
}

function worldOf(row: MaterialsHostRecord): MaterialsWorld {
  const incomplete = `${row.event} ${row.ordinal} has incomplete actual node values`;
  need(
    typeof row.scene_state === "string" &&
      poseValid(row.camera) &&
      numbers(row.hud, 4) &&
      row.a !== undefined &&
      row.b !== undefined,
    incomplete,
  );
  const objects: MaterialsWorldObject[] = [];
  for (const [name, object] of [
    ["A", row.a],
    ["B", row.b],
  ] as const) {
    if (object === null) continue;
    need(
      poseValid(object.pose) &&
        typeof object.kind === "string" &&
        typeof object.material_source === "string" &&
        numbers(object.color, 4) &&
        typeof object.holes_pickable === "boolean",
      incomplete,
    );
    objects.push({
      name,
      pose: object.pose,
      kind: object.kind,
      source: object.material_source,
      // Godot colors are 0 to 1; the scene's are bytes.
      color: object.color.map((v) => v * 255) as Rgba,
      holesPickable: object.holes_pickable,
    });
  }
  return {
    state: row.scene_state,
    camera: row.camera,
    hud: row.hud,
    objects,
  };
}

function sameWorld(a: MaterialsWorld, b: MaterialsWorld): boolean {
  return (
    a.state === b.state &&
    samePose(a.camera, b.camera) &&
    sameNumbers(a.hud, b.hud) &&
    a.objects.length === b.objects.length &&
    a.objects.every((object, i) => {
      const other = b.objects[i];
      return (
        object.name === other.name &&
        object.kind === other.kind &&
        object.source === other.source &&
        object.holesPickable === other.holesPickable &&
        sameNumbers(object.color, other.color) &&
        samePose(object.pose, other.pose)
      );
    })
  );
}

/**
 * The plate of the scene in any vertex order: two panels of two triangles,
 * clockwise from +Z, with one UV square over both.
 */
function checkPlate(
  vertices: Vec3[],
  uvs: [number, number][],
  indices: number[],
): void {
  const wrong = "content plate differs from the scene";
  requireFact(
    vertices.length === 8 && uvs.length === 8 && indices.length === 12,
    `${wrong}: ${vertices.length} vertices, ${uvs.length} UVs, ${indices.length} indices`,
  );
  const { panels } = materialsScene("0");
  const corners = new Set<string>();
  for (const [i, vertex] of vertices.entries()) {
    need(numbers(vertex, 3) && numbers(uvs[i], 2), "content plate is not read");
    const [x, y, z] = vertex;
    requireFact(
      Math.abs(y) === 1.5 &&
        panels.some((p) => p.z === z && (x === p.left || x === p.right)),
      `${wrong}: vertex ${i} is no panel corner`,
    );
    requireFact(
      sameNumbers(uvs[i], [(x + 1.5) / 3, (1.5 - y) / 3]),
      `${wrong}: UV of vertex ${i}`,
    );
    corners.add(`${x},${y},${z}`);
  }
  requireFact(corners.size === 8, `${wrong}: a corner repeats`);
  // Per panel, the corner that each of its triangles leaves out.
  const left = new Map<number, Vec3[]>(panels.map((p) => [p.z, []]));
  for (let i = 0; i < indices.length; i += 3) {
    const triangle = indices.slice(i, i + 3);
    requireFact(
      new Set(triangle).size === 3 && triangle.every((j) => vertices[j]),
      `${wrong}: indices of triangle ${i / 3}`,
    );
    const [a, b, c] = triangle.map((j) => vertices[j]);
    requireFact(
      a[2] === b[2] &&
        a[2] === c[2] &&
        (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]) < 0,
      `${wrong}: triangle ${i / 3} does not face +Z on one panel`,
    );
    const omitted = vertices.find(
      (v, j) => v[2] === a[2] && !triangle.includes(j),
    )!;
    left.get(a[2])!.push(omitted);
  }
  // Two triangles cover a panel when they leave out opposite corners.
  for (const omitted of left.values())
    requireFact(
      omitted.length === 2 &&
        omitted[0][0] !== omitted[1][0] &&
        omitted[0][1] !== omitted[1][1],
      `${wrong}: the triangles do not cover both panels`,
    );
}

/** SHA-256 of the RGBA8 pixels of the scene's block table. */
function textureSha256(): string {
  const { texture } = materialsScene("0");
  const pixels = new Uint8Array(64 * 64 * 4);
  for (let y = 0; y < 64; y++)
    for (let x = 0; x < 64; x++)
      pixels.set(
        texture[Math.floor(y / 16)][Math.floor(x / 16)],
        (y * 64 + x) * 4,
      );
  return createHash("sha256").update(pixels).digest("hex");
}

function checkStart(host: readonly MaterialsHostRecord[]): void {
  const start = host.find((row) => row.event === "start");
  need(
    start?.start_state !== undefined &&
      start.grc_rigid3d !== undefined &&
      start.grc_resource_hints !== undefined,
    "missing host start settings",
  );
  requireFact(
    start.start_state === "0",
    `the run started in state ${start.start_state}`,
  );
  requireFact(
    start.grc_rigid3d === "2" && start.grc_resource_hints === "off",
    `host settings GRC_RIGID3D=${start.grc_rigid3d}, GRC_RESOURCE_HINTS=${start.grc_resource_hints}`,
  );
}

type Content = Required<
  Pick<
    MaterialsHostRecord,
    | "vertices"
    | "uvs"
    | "indices"
    | "texture_size"
    | "texture_sha256"
    | "mesh_id"
    | "texture_id"
    | "material_ids"
  >
>;

/** An array, or an array of such, with nothing but numbers at its ends. */
const onlyNumbers = (value: unknown): boolean =>
  Array.isArray(value) &&
  value.every((entry) => finite(entry) || onlyNumbers(entry));

/** The one row with what never changes, with every part of it. */
function contentRow(host: readonly MaterialsHostRecord[]): Content {
  const rows = host.filter((row) => row.event === "content");
  requireFact(rows.length <= 1, "duplicate host content");
  const [content] = rows;
  need(
    onlyNumbers(content?.vertices) &&
      onlyNumbers(content?.uvs) &&
      onlyNumbers(content?.indices) &&
      onlyNumbers(content?.texture_size) &&
      content?.texture_sha256 &&
      content.mesh_id &&
      content.texture_id &&
      (["own", "red", "textured_a", "textured_b"] as const).every(
        (name) => typeof content.material_ids?.[name] === "string",
      ),
    "missing host content record",
  );
  return content as Content;
}

/** Presence and appearance are the world's; this is which resource is used. */
function checkResources(
  row: MaterialsHostRecord,
  content: Content,
  world: MaterialsWorld,
): void {
  for (const { name, kind } of world.objects) {
    const object = name === "A" ? row.a : row.b;
    if (!object) continue;
    const label = `${row.event} ${row.ordinal} object ${name}`;
    need(
      typeof object.mesh_id === "string" &&
        typeof object.material_id === "string" &&
        (object.texture_id === null || typeof object.texture_id === "string"),
      `${label} has no resource identities`,
    );
    const textured = kind === "cutout";
    requireFact(
      object.mesh_id === content.mesh_id,
      `${label} does not use the plate`,
    );
    requireFact(
      object.material_id === content.material_ids[materialName(name, textured)],
      `${label} has another material`,
    );
    requireFact(
      object.texture_id === (textured ? content.texture_id : null),
      `${label} has another texture`,
    );
  }
}

function checkContent(
  host: readonly MaterialsHostRecord[],
  worldAt: (version: number | undefined) => SceneWorld,
  _leg: Leg,
  verify: (rule: () => void) => void,
): void {
  verify(() => checkStart(host));
  let found: Content | undefined;
  verify(() => {
    found = contentRow(host);
  });
  const content = found;
  if (!content) return;
  verify(() => checkPlate(content.vertices, content.uvs, content.indices));
  verify(() =>
    requireFact(
      isDeepStrictEqual(content.texture_size, [64, 64]),
      `content texture size ${content.texture_size.join("x")}`,
    ),
  );
  verify(() =>
    requireFact(
      content.texture_sha256 === textureSha256(),
      "content texture pixels differ from the block table",
    ),
  );
  verify(() =>
    requireFact(
      new Set(Object.values(content.material_ids)).size === 4,
      "content materials are not four resources",
    ),
  );
  for (const row of host)
    if (row.event === "sample" || row.event === "state")
      verify(() =>
        checkResources(row, content, worldAt(row.version) as MaterialsWorld),
      );
}

const isHash = (value: string) => /^[0-9a-f]{64}$/.test(value);

/**
 * The receiver names resources by payload hash: every object the one mesh, every
 * cutout object the one texture, and a flat object none. An element that is not
 * whole is missing evidence, after what the whole ones contradict.
 */
function placementMatches(
  row: MaterialsReceiverRecord,
  world: MaterialsWorld,
): boolean {
  const placed = row.objects!;
  if (placed.length !== world.objects.length) return false;
  const whole = placed.filter(isPlacement);
  const mesh = whole[0]?.mesh;
  const texture = whole.find((object) => object.material === 2)?.texture;
  const matches = placed.every((object, i) => {
    if (!isPlacement(object)) return true;
    const expected = world.objects[i];
    const cutout = expected.kind === "cutout";
    return (
      isHash(object.mesh) &&
      object.mesh === mesh &&
      object.material === (cutout ? 2 : 1) &&
      (cutout
        ? isHash(object.texture) &&
          object.texture === texture &&
          object.texture !== mesh
        : object.texture === "") &&
      sameNumbers(
        object.color.map((v) => v * 255),
        expected.color.slice(0, 3),
      ) &&
      samePose(object.pose, expected.pose)
    );
  });
  if (!matches) return false;
  need(
    whole.length === placed.length,
    `incomplete accepted object in picture ${row.seq}`,
  );
  return true;
}

// Which of the model's picture regions each judged region takes. What is seen
// through a hole belongs to the holes.
const REGIONS: Record<string, (name: string) => boolean> = {
  hud: (name) => name === "hud",
  background: (name) => name === "background",
  holes: (name) => name.includes(" hole "),
  A: (name) => name.startsWith("A ") && !name.includes(" hole "),
  B: (name) => name.startsWith("B ") && !name.includes(" hole "),
};

function fault(
  score: MaterialsScore,
  region: string | undefined,
): string | undefined {
  // A wrong picture size is judged whole, whichever region asks.
  if (!region || score.wrongSize)
    return score.verdict === "fail" ? score.reason : undefined;
  const differing = Object.entries(score.regions)
    .filter(([name]) => REGIONS[region](name))
    .reduce((sum, [, counts]) => sum + counts.differing, 0);
  return differing
    ? `${differing} counted pixels differ in region ${region}`
    : undefined;
}

/** A view that shows too little leaves the whole picture and every region open. */
function open(
  score: MaterialsScore,
  model: MaterialsModel,
  region: string | undefined,
): string | undefined {
  if (!region || score.wrongSize)
    return score.verdict === "unknown" ? score.reason : undefined;
  return model.unknown;
}

function script(leg: Leg) {
  const clicks = CLICKS[leg] ?? 0;
  // Leg pose has no click: the host itself goes through states 0 to 4.
  const last = leg === "pose" ? 4 : clicks;
  const shows =
    leg === "retire"
      ? [0, 1, RETIRED]
      : Array.from({ length: last + 1 }, (_, step) => step);
  return {
    points: MATERIALS_CLICK_POINTS.slice(0, clicks),
    recipients: RECIPIENTS.slice(0, clicks),
    finalStep: shows.at(-1)!,
    shows,
    // The relay holds what the picture after the first click needs.
    pressDuringWait:
      leg === "delay"
        ? { afterClick: 1, position: MATERIALS_CLICK_POINTS[1] }
        : undefined,
  };
}

const stepName = (step: number) => STATE_NAMES[step] ?? String(step);
// Rules of rigid3d that this scene leaves out, each because no leg of this scene
// does what the rule judges:
// - `fault` and the checks of an injected fault: nothing is injected;
// - `invalid`, with refusal, recovery and pause-single-use: the view stays valid;
// - `late`, with late-ack: no leg ends with an acknowledgement on its way;
// - `prelude`: no labeled picture is left ahead of the initial state;
// - `delayed`, with delay: it judges held mesh delivery. This scene's delay leg
//   holds a resource, which its own waiting-frames check judges;
// - `comparedWithLive`, with direct-matches-live: there is no relayed `live` leg.
//   `sibling` below is this scene's comparison.
// The judge's rules for the legs `live`, `unarmed-peer` and `center-stuck` stay
// unused too: this scene has no such leg.
const NONE: ReadonlySet<Leg> = new Set();

export const MATERIALS_SCENE: Scene = {
  name: "materials",
  legs: {
    all: LEGS,
    click: new Set(LEGS.filter((leg) => CLICKS[leg])),
    prelude: NONE,
    fault: NONE,
    invalid: NONE,
    late: NONE,
    unrelayed: new Set<Leg>(["direct", "late-join", "pose"]),
    secondReceiver: new Set<Leg>(["late-join"]),
    delayed: NONE,
  },
  table: materialsTable(),
  relayEvents: new Set([
    ...RELAY_EVENTS,
    "http-request",
    "http-response",
    "hold",
    "release",
  ]),
  receiverEvents: new Set([
    ...RECEIVER_EVENTS,
    "waiting",
    "waiting_frame",
    "fetched",
    "live",
    "ended_frame",
  ]),
  pictureRowEvents: new Set(["waiting", "waiting_frame", "fetched", "live"]),
  // The receiver saves a waiting frame that differs, and the frame after its
  // picture ended, beside the drawn pictures and under their own names.
  pngName({ event, generation, seq }) {
    if (!finite(generation)) return undefined;
    if (event === "ended_frame") return `ended-${generation}.png`;
    if (!finite(seq)) return undefined;
    const name = event === "waiting_frame" ? "waiting-differs" : "draw";
    return `${name}-${generation}-${seq}.png`;
  },
  script,
  // A leg goes through its states in order, and each change has one cause.
  causes(leg) {
    return script(leg).shows.map((step, i) =>
      i === 0
        ? "initial"
        : step === RETIRED
          ? "retire"
          : leg === "pose"
            ? "advance"
            : "pick",
    );
  },
  maxStep: RETIRED,
  stepBeforeStart: () => -1,
  // The judge has held the row to the leg's causes, so the next state follows.
  stepAfter(_row, { step, valid }, leg) {
    const { shows } = script(leg);
    return { step: shows[shows.indexOf(step) + 1], valid };
  },
  stepName,
  byPress: (row) => row.cause === "pick",
  expectedWorld,
  worldOf,
  sameWorld,
  layersChanged: (a: MaterialsWorld, b: MaterialsWorld) =>
    !sameNumbers(a.hud, b.hud) && !isDeepStrictEqual(a.objects, b.objects),
  checkContent,
  placementField: "objects",
  placement: (row: MaterialsReceiverRecord) => row.objects,
  placementMatches,
  samePlacement: (a: MaterialsReceiverRecord, b: MaterialsReceiverRecord) =>
    isDeepStrictEqual(a.objects, b.objects),
  scorer(world: MaterialsWorld) {
    const model = materialsModel(world.state as MaterialsState, world.argument);
    return (picture) => {
      const score = scoreMaterials(picture, model);
      return {
        fault: (region) => fault(score, region),
        open: (region) => open(score, model, region),
      };
    };
  },
  clickPictureMatches(picture, step) {
    // A step the scene does not have is one that no picture shows.
    const state = STATE_NAMES[step];
    return state !== undefined && materialsClickPictureMatches(picture, state);
  },
  regions: [
    ["hud", "hud"],
    ["background", "background"],
    ["holes", "holes"],
    ["object-a", "A"],
    ["object-b", "B"],
  ],
  sibling: { leg: "local-reference", of: "direct" },
  readRecords: readMaterialsRecords,
  guardRecords: guardMaterialsRecords,
  // Its legs' counts are compared only with rows that are there.
  countsNeedHostRows: true,
  standingFault: materialsStandingFault,
  checks: materialsChecks,
};

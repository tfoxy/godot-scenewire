// The client's extension API. A product module asks for
// item identities (Godot's own scene, path, class, script, groups and meta) in the hello, receives
// them as `item_meta` records, reads the resolved state through `ItemQuery`, and changes what is
// drawn through a retained override table that the core composes in presentation space.
//
// Nothing here runs for a client with no extension: `createRenderStreamClient` builds no
// `ExtensionHost`, the hello has no `item_meta` key, and the loop's one `if (this.ext)` per frame
// is false.

import type { ParentEdges } from "./parent-edges";

/** Godot's `Transform2D` columns: x axis (a, b), y axis (c, d), origin (e, f). A point maps to
 * `(a·x + c·y + e, b·x + d·y + f)`. Presentation pixels, y down. */
export type Affine2D = readonly [
  number,
  number,
  number,
  number,
  number,
  number,
];
/** A colour multiplier, 0..1 per channel. */
export type RGBA = readonly [number, number, number, number];
export interface Point {
  readonly x: number;
  readonly y: number;
}
/** Presentation pixels: origin and size. */
export interface Rect {
  readonly x: number;
  readonly y: number;
  readonly w: number;
  readonly h: number;
}

export type ItemMetaField =
  | "class"
  | "script"
  | "scene"
  | "path"
  | "instance_id"
  | "mouse_filter";
const FIELDS: readonly ItemMetaField[] = [
  "class",
  "script",
  "scene",
  "path",
  "instance_id",
  "mouse_filter",
];

/** A hello request, or the host's grant (the request's subset the host operator allows). */
export interface ItemMetaGrant {
  readonly fields: readonly ItemMetaField[];
  readonly groups: readonly string[];
  readonly metaKeys: readonly string[];
}

export interface ExtensionSession {
  readonly sessionId: string;
  readonly streamId: string;
  /** The session's presentation size in host pixels, when supplied by the host. */
  readonly presentation: readonly [number, number] | null;
  /** The grant, or null when the host refused (no record before the first full transaction) or
   * no extension asked. */
  readonly itemMeta: ItemMetaGrant | null;
  /** Draw again on the next frame callback, from outside a frame (an input, a timer): runs
   * `beforeDraw` with seq null, as `ExtensionFrame.requestRedraw` does. */
  requestRedraw(): void;
  /**
   * The item's Godot `mouse_filter`, as the extension knows it, when no host-carried v2 row
   * supplies it. A host value (including null for a non-Control) wins over this statement, so `ItemQuery.hitTest`, `client.toGame` / `clientToGame` and `pointerTargetResolver`
   * pick the item Godot's GUI picking would, as far as drawn items tell: `"stop"` / `"pass"`
   * (the node takes pointer input), `"ignore"` (an IGNORE Control, or a CanvasItem that is not a
   * Control: Godot never stops there), `null` (not known: the item counts as drawn, today's
   * rule). An `"ignore"` item never is the hit: it stands for its nearest `"stop"`/`"pass"`
   * ancestor (a button's face for its button, which may draw nothing), unless something drawn
   * below it inside that ancestor answers first, and one with no such ancestor (a transparent
   * full-screen overlay) lets the point through. Drawing is unchanged. Per session: a removed
   * item loses its filter, and a new session starts with none.
   */
  mouseFilter(id: number, filter: "stop" | "pass" | "ignore" | null): void;
  /**
   * The order the filters are read in. `"drawn"` (the default for consumer statements) is the
   * topmost-drawn reading above. A `mouse_filter` grant defaults to `"tree"`; an explicit
   * `pickOrder("drawn")` overrides that default. `"tree"` is Godot's own GUI pick order (`Viewport::gui_find_control`): canvas
   * layers top first, then each root's subtree depth first, last child first and children before
   * their parent, `z_index`, `show_behind_parent` and modulate ignored, a clipping Control's
   * children only inside it. Only a `"stop"`/`"pass"` item answers, tested against its own rect
   * (a Control's `Rect2(0, size)`, which the stream carries even when the Control draws nothing,
   * so an undrawn hitbox is found); `"ignore"` and unstated items are passed through. With no
   * filter stated either order is the bare topmost-drawn hit test. The choice resets per session.
   */
  pickOrder(order: "tree" | "drawn"): void;
}

export interface ItemMeta {
  readonly id: number;
  /** false: an item with no node (a TileMap quadrant, a viewport internal). */
  readonly node: boolean;
  readonly class?: string | null;
  readonly script?: string | null;
  readonly scene?: string | null;
  readonly path?: string | null;
  /** The node's Godot ObjectID, kept as decimal text because it can exceed 2^53. */
  readonly instanceId?: string | null;
  /** The host's effective filter; null means the node is not a Control. */
  readonly mouseFilter?: "stop" | "pass" | "ignore" | null;
  /** The host reported a script `_has_point` override (the rect is only an upper bound). */
  readonly hasPointOverride?: boolean;
  /** The granted group names this item is in (shared frozen arrays). */
  readonly groups: readonly string[];
  readonly meta: Readonly<Record<string, string | null>>;
}

export interface ItemMetaBatch {
  /** A full replaces the table. */
  readonly form: "full" | "delta";
  readonly items: readonly ItemMeta[];
}

export interface OverrideValues {
  /** Presentation space, pre-multiplied: the subtree draws at `transform · (game transform)`. */
  transform?: Affine2D;
  /** Multiplied into the item's inherited modulate (its children inherit it). */
  modulate?: RGBA;
  /** false hides the subtree. */
  visible?: boolean;
  /** Hold the subtree. `apply` keeps its records and skips its upserts
   * and removals until it is cleared. `get` also reports true for a cached subtree. */
  frozen?: boolean;
  /** Draw this item's subtree after every other item in its canvas. Applies to root-viewport
   * canvases and keeps rectangle clips (`clip_contents`). Raised items keep their relative Z
   * and draw order. If raising a member puts it in a different draw-order band from its canvas
   * group's owner, it leaves that group's composite (its mask, modulate and shader), as with a
   * different `z_index`. Raise the group's owner to move the whole composite. Tree-order input
   * picking follows the host's GUI order.
   * Older wasm ignores raise. */
  raise?: boolean;
  /** Enlarge this item's child clip in presentation px: [left, top, right, bottom].
   * Values are expected to be >= 0. Applied after transforming its clip box, before
   * intersecting the ancestor clip. Has no effect on an item that does not clip. */
  clipOutset?: readonly [number, number, number, number];
}

/** Retained: an override stays until changed or cleared. Overrides of an item and its ancestors
 * compose (nearest first), so a module that shifts a parent and wants a child at an absolute shift
 * writes the child's entry relative to what the ancestors already apply. Writing the values an item
 * already has changes nothing.
 *
 * Single ownership per id: the table holds ONE entry per item (transform, modulate, visible,
 * hold mode, raise and clipOutset together), and `set`, `translate`, `scaleAbout`, `setGlobal`, `freeze`,
 * `cache` and `clear` all replace or remove values another module may have written on the same id (`set` and `clear`
 * replace all values). Modules sharing a client must write disjoint ids (or one module composes the
 * others' wishes). When two modules' `beforeDraw` change the same id, the host logs one
 * `console.warn` per module pair. */
export interface OverrideTable {
  /** Replaces the item's whole override with these values (absent ones: identity, white,
   * visible, not frozen, not raised, zero clip outset). */
  set(id: number, o: OverrideValues): void;
  /** FRZ-HOOK: set or clear the item's `frozen` flag, leaving the other values as they are. */
  freeze(id: number, on: boolean): void;
  /** Bake an eligible prefix subtree into a retained target. Selects the hold mode (2 cached,
   * 1 frozen, 0 live); false clears the hold. Leaves the entry's other values unchanged.
   * Older wasm treats a cached override as frozen. Ineligible roots run live; see stats().staticCache. */
  cache(id: number, on: boolean): void;
  /** Re-bake a cached root on the next apply. Redraws keep its previous bake until then.
   * False when unsupported or the root has no cached override. Does not change the table. */
  invalidateStatic(id: number): boolean;
  /** Replaces only the transform (the item's own entry; ancestors' entries still compose). */
  translate(id: number, dx: number, dy: number): void;
  scaleAbout(id: number, sx: number, sy: number, px: number, py: number): void;
  /** The transform that draws the item at the global `xf`: `xf · (E_parent · resolved)⁻¹`. */
  setGlobal(id: number, xf: Affine2D): void;
  /** The item's own override, or null. */
  get(id: number): Readonly<Required<OverrideValues>> | null;
  /** The composed override transform of the item and its ancestors (`E`, identity when
   * none): with clientTweens off the item draws at `E · query.transform(id)`. With
   * clientTweens on, E multiplies the displayed tween base; host queries stay unchanged. `E⁻¹` maps a drawn point back to
   * that displayed base. */
  effective(id: number): Affine2D;
  /** Removes the item's whole entry (every module's values on that id). */
  clear(id: number): void;
  /** Removes every entry, every module's. */
  clearAll(): void;
  /** Items with an override. */
  readonly size: number;
}

/** Reads the game's resolved state from the newest accepted transaction, which may be waiting
 * for payloads before it can draw. Host state queries exclude extension overrides. See
 * `displayedTransform` and `hitTest` for their display semantics. For many ids per frame use
 * `queryVisibleMany` / `queryItemRows` (one core call per list), and skip the batch while
 * `queryEpoch` holds. */
export interface ItemQuery {
  parent(id: number): number | null;
  children(id: number): Uint32Array;
  /** Latest accepted host transform, before client tweens and extension overrides. */
  transform(id: number): Affine2D | null;
  /** Global draw transform used as the base for `setGlobal`, or null without a resolved
   * transform. Uses the newest accepted hierarchy and host transforms with the current client
   * tween or held poses where available. While payloads are pending, this can combine newer
   * host state with poses from the previous picture. Extension transform overrides are excluded.
   * Tween samples can change between draws without advancing `queryEpoch`.
   * The host's query always provides this method and falls back to `transform` on cores
   * that lack the display query. */
  displayedTransform?(id: number): Affine2D | null;
  /** The global AABB of the item's own commands, presentation px (null: it draws nothing). */
  rect(id: number): Rect | null;
  /** The global AABB of the Control's laid-out box, presentation px, before overrides.
   * Null for an unknown item or one without a Control box; independent of drawing commands
   * and descendant bounds. */
  controlRect(id: number): Rect | null;
  subtreeRect(id: number): Rect | null;
  /** Effective visibility: the item and its ancestors visible, on an attached canvas. */
  visible(id: number): boolean;
  /** The item's identity, or null. */
  meta(id: number): ItemMeta | null;
  /** The topmost item drawn under the presentation-space point, in the last draw order,
   * as it is drawn (overrides included); null where only the clear colour shows. The hit is the
   * item whose own commands cover the point, so for a card it is one of the card's children:
   * `parent` climbs to the card. Computed on demand, never per frame. */
  hitTest(x: number, y: number): number | null;
}

export interface ExtensionFrame {
  /** The newest applied transaction; null on an extension redraw. */
  readonly seq: number | null;
  /** The frame callback's time (ms). */
  readonly now: number;
  readonly overrides: OverrideTable;
  readonly query: ItemQuery;
  /** Draw again on the next frame callback with the current overrides, with no transaction:
   * acks nothing and asks no credit. */
  requestRedraw(): void;
}

export interface RenderStreamExtension {
  readonly id: string;
  /** Merged into the hello's `item_meta`: fields are unioned; groups and meta keys are unioned
   * in extension order. Absent on every extension: no `item_meta` key (the pure hello). */
  readonly wants?: {
    fields?: readonly ItemMetaField[];
    groups?: readonly string[];
    metaKeys?: readonly string[];
  };
  onSession?(s: ExtensionSession): void;
  /** A lost transaction broke identity continuity. No new picture was applied. */
  onResync?(): void;
  /** At receipt, before the transaction it precedes applies. */
  onItemMeta?(batch: ItemMetaBatch): void;
  /** At apply. */
  onItemsRemoved?(ids: Uint32Array): void;
  /** After apply (or for a redraw), before the draw. */
  beforeDraw?(frame: ExtensionFrame): void;
  dispose?(): void;
}

// --------------------------------------------------------------------------- the host side

/** Floats per row of `queryItemRows` (and of the core's item query, gsw-rs `QUERY_ROW`). */
export const ITEM_ROW_STRIDE = 14;

/** Internal (not in the package barrel): the host query's raw `queryItem` read, so a whole-scene
 * walk (the spread module) reads each item once, with no tuple or object per item. The layout is
 * `ExtensionCore.queryItem`'s. A query without it (a test's hand-made frame) is read through the
 * public calls instead. */
export const RAW_ITEM: unique symbol = Symbol("render-stream raw item");
export interface RawItemQuery {
  readonly [RAW_ITEM]?: (id: number) => ArrayLike<number>;
}

/** Internal ancestry query shared by the extension host and the bare client query. */
export const QUERY_ANCESTRY: unique symbol = Symbol("render-stream ancestry");
export interface ItemAncestryQuery {
  readonly [QUERY_ANCESTRY]?: NonNullable<ExtensionCore["queryAncestry"]>;
}

/** Internal: the extension host's batched reads and effective transform memo.
 * A query without these capabilities is read through the public calls. */
export const BATCH_QUERY: unique symbol = Symbol("render-stream batch query");
export interface BatchItemQuery extends ItemAncestryQuery {
  readonly [BATCH_QUERY]?: {
    visibleMany(ids: ArrayLike<number>, out: Uint8Array): void;
    rows(ids: ArrayLike<number>, out: Float64Array): void;
    epoch(): number;
    createEffectiveMemo?(parent: ItemQuery["parent"]): EffectiveTransformMemo;
  };
}

/**
 * `query.visible(id)` for every id, as bytes: `out[k]` is 1 when `ids[k]` is visible, 0 when it
 * is not or the state holds no such item. One core call for the whole list on the client's own
 * query; any other `ItemQuery` (a test's) is read id by id. `out` is reused when it holds
 * `ids.length` bytes, else a new array is returned.
 */
export function queryVisibleMany(
  query: ItemQuery,
  ids: ArrayLike<number>,
  out?: Uint8Array,
): Uint8Array {
  const n = ids.length;
  const o = out !== undefined && out.length >= n ? out : new Uint8Array(n);
  const batch = (query as BatchItemQuery)[BATCH_QUERY];
  if (batch !== undefined) batch.visibleMany(ids, o);
  else for (let k = 0; k < n; k++) o[k] = query.visible(ids[k]) ? 1 : 0;
  return o;
}

/**
 * The game's facts of every id (no override), `ITEM_ROW_STRIDE` floats per id, row `k` at
 * `k * ITEM_ROW_STRIDE`: `[parent (-1: none), visible (0/1), hasTransform (0/1), transform a b c d
 * e f, hasRect (0/1), rect x y w h]`, the values `parent`, `visible`, `transform` and `rect`
 * answer. An id the state does not hold reads `[-1, 0, ...]`. One core call for the whole list on
 * the client's own query. `out` is reused when it holds `ids.length` rows, else a new array is
 * returned.
 */
export function queryItemRows(
  query: ItemQuery,
  ids: ArrayLike<number>,
  out?: Float64Array,
): Float64Array {
  const n = ids.length;
  const len = n * ITEM_ROW_STRIDE;
  const o =
    out !== undefined && out.length >= len ? out : new Float64Array(len);
  const batch = (query as BatchItemQuery)[BATCH_QUERY];
  if (batch !== undefined) {
    batch.rows(ids, o);
    return o;
  }
  o.fill(0, 0, len);
  for (let k = 0; k < n; k++) {
    const id = ids[k];
    const b = k * ITEM_ROW_STRIDE;
    o[b] = query.parent(id) ?? -1;
    o[b + 1] = query.visible(id) ? 1 : 0;
    const t = query.transform(id);
    if (t !== null) {
      o[b + 2] = 1;
      for (let i = 0; i < 6; i++) o[b + 3 + i] = t[i];
    }
    const r = query.rect(id);
    if (r !== null) {
      o[b + 9] = 1;
      o[b + 10] = r.x;
      o[b + 11] = r.y;
      o[b + 12] = r.w;
      o[b + 13] = r.h;
    }
  }
  return o;
}

/**
 * A number that changes whenever `parent`, `children`, `transform`, `rect`, `controlRect`,
 * `subtreeRect` or `visible` may answer differently: an applied or accepted transaction changed an
 * item or a canvas, or the session changed. A transaction that changes no item (a static scene still gets a
 * new `seq` every frame) keeps it, so a module may keep what it computed from the query while the
 * epoch holds. `displayedTransform`, `meta` and `hitTest` are not covered. Null for a query that
 * has no epoch (any `ItemQuery` but the client's own): treat every frame as changed.
 */
export function queryEpoch(query: ItemQuery): number | null {
  return (query as BatchItemQuery)[BATCH_QUERY]?.epoch() ?? null;
}

/** The core calls the extension host makes (core.ts `WasmStreamCore`). */
export interface ExtensionCore {
  /** The `item_meta` record just received: its meta JSON. */
  itemMetaJson(): string;
  setLogRemoved(on: boolean): void;
  takeRemoved(): Uint32Array;
  /** The whole table: ids and 16 floats each (6 affine, 4 modulate, 1 visible,
   * 1 hold and raise (0 live, 1 frozen, 2 cached, plus 4 when raised),
   * 4 clip outsets in left/top/right/bottom order). Copy any data retained past the call. */
  setOverrides(ids: Uint32Array, vals: Float32Array): void;
  invalidateStatic?(id: number): boolean;
  /** Compose a changed table now (0 clean, 1 deferred to the pending apply, 2 moved, 3 walked). */
  refreshOverrides(): number;
  /** `[parent, visible, has_xform, xform x6, has_rect, rect x4]`, or empty. The answer may be
   * the core's one scratch row. Read it before the next `queryItem` or `queryDisplayedTransform`. */
  queryItem(id: number): ArrayLike<number>;
  /** `queryItem`'s parent slot, or null for no item parent or no item. */
  queryParent?(id: number): number | null;
  /** Replaces `out` with the candidates' parent edges in first-visit order.
   * False when the core cannot batch the walk. */
  queryAncestry?(ids: ArrayLike<number>, out: ParentEdges): boolean;
  /** The shared base for `displayedTransform` and `setGlobal`, before extension transforms. */
  queryDisplayedTransform?(id: number): Affine2D | null;
  /** `queryItem`'s `visible` from the ancestor walk alone (false for no such item). */
  itemVisible(id: number): boolean;
  /** `queryItem` for every id, `ITEM_ROW_STRIDE` floats each into `out` (an unknown id:
   * `[-1, 0, ...]`). */
  queryItems(ids: ArrayLike<number>, out: Float64Array): void;
  /** `itemVisible` for every id into `out` (1 visible, 0 not or no such item). */
  itemsVisible(ids: ArrayLike<number>, out: Uint8Array): void;
  /** Moves whenever an item query may answer differently; equal values, equal answers. */
  queryEpoch(): number;
  /** The Control box as `[x, y, w, h]` in presentation px before overrides, or empty. */
  queryControlRect(id: number): ArrayLike<number>;
  querySubtreeRect(id: number): ArrayLike<number>;
  queryChildren(id: number): Uint32Array;
  /** The topmost drawn item under a presentation-space point, or null. */
  hitTest(x: number, y: number): number | null;
  /** The mouse filters, whole (1 STOP/PASS, 2 IGNORE or not a Control). */
  setHitFilters(ids: Uint32Array, filters: Uint8Array): void;
  /** The order the hit test reads the filters in. */
  setPickOrder(order: "drawn" | "tree"): void;
}

/** The hello's `item_meta` value (the host's parser takes exactly these keys). */
export interface ItemMetaRequestJson {
  fields: ItemMetaField[];
  groups: string[];
  meta_keys: string[];
}

export const IDENTITY: Affine2D = [1, 0, 0, 1, 0, 0];
/** Mouse-filter codes (rs-core `HIT_INPUT` / `HIT_IGNORE`). */
const HIT_INPUT = 1;
const HIT_IGNORE = 2;
const EMPTY: ArrayLike<number> = new Float64Array(0);
const WHITE: RGBA = [1, 1, 1, 1];

/** `a · b`. */
export function mulAffine(a: Affine2D, b: Affine2D): Affine2D {
  return [
    a[0] * b[0] + a[2] * b[1],
    a[1] * b[0] + a[3] * b[1],
    a[0] * b[2] + a[2] * b[3],
    a[1] * b[2] + a[3] * b[3],
    a[0] * b[4] + a[2] * b[5] + a[4],
    a[1] * b[4] + a[3] * b[5] + a[5],
  ];
}

/** Write `a · b` into caller-owned storage with the same operation order as mulAffine. */
export function mulAffineInto(
  out: [...Affine2D],
  a: Affine2D,
  b: Affine2D,
): void {
  const x0 = a[0] * b[0] + a[2] * b[1];
  const x1 = a[1] * b[0] + a[3] * b[1];
  const y0 = a[0] * b[2] + a[2] * b[3];
  const y1 = a[1] * b[2] + a[3] * b[3];
  const tx = a[0] * b[4] + a[2] * b[5] + a[4];
  const ty = a[1] * b[4] + a[3] * b[5] + a[5];
  out[0] = x0;
  out[1] = x1;
  out[2] = y0;
  out[3] = y1;
  out[4] = tx;
  out[5] = ty;
}

export function invertAffine(t: Affine2D): Affine2D {
  const det = t[0] * t[3] - t[1] * t[2];
  const i = det === 0 ? 0 : 1 / det;
  const a = t[3] * i;
  const b = -t[1] * i;
  const c = -t[2] * i;
  const d = t[0] * i;
  return [a, b, c, d, -(a * t[4] + c * t[5]), -(b * t[4] + d * t[5])];
}

/** The union of the extensions' wants, or null when none asks. */
export const STATIC_BACKGROUND_GROUP = "scenewire_background_root";

export function mergeWants(
  exts: readonly RenderStreamExtension[],
  staticBackground = false,
): ItemMetaRequestJson | null {
  let asked = false;
  const fields = new Set<ItemMetaField>();
  const groups: string[] = [];
  const keys: string[] = [];
  for (const e of exts) {
    const w = e.wants;
    if (!w) continue;
    asked = true;
    for (const f of w.fields ?? []) fields.add(f);
    for (const g of w.groups ?? []) if (!groups.includes(g)) groups.push(g);
    for (const k of w.metaKeys ?? []) if (!keys.includes(k)) keys.push(k);
  }
  if (staticBackground && !groups.includes(STATIC_BACKGROUND_GROUP))
    groups.push(STATIC_BACKGROUND_GROUP);
  if (!asked && !staticBackground) return null;
  return {
    fields: FIELDS.filter((f) => fields.has(f)),
    groups,
    meta_keys: keys,
  };
}

interface Entry {
  xform: Affine2D;
  modulate: RGBA;
  visible: boolean;
  hold: 0 | 1 | 2;
  raise: boolean;
  clipOutset: readonly [number, number, number, number];
}

export const OVERRIDE_RAISE_FLAG = 4;

const same = (a: readonly number[], b: readonly number[]): boolean => {
  if (a.length !== b.length) return false;
  for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
  return true;
};

const finite = (a: readonly number[]): boolean => {
  for (let i = 0; i < a.length; i++) if (!Number.isFinite(a[i])) return false;
  return true;
};

export const ITEM_WALK_LIMIT = 1 << 16;
// Keep space for one full walk across comparisons, even if the IDs keep changing.
const EFFECTIVE_MEMO_SLOT_CAP = ITEM_WALK_LIMIT;

/** Internal scratch for comparisons over a stable table and parent query. */
export class EffectiveTransformMemo {
  private readonly slots = new Map<number, number>();
  private readonly parents: (number | null)[] = [];
  private readonly parentGenerations: number[] = [];
  private readonly suffixTransforms: Affine2D[] = [];
  private readonly suffixDepths: number[] = [];
  private readonly suffixGenerations: number[] = [];
  private readonly prefix: number[] = [];
  private generation = 0;

  constructor(
    private readonly entries: ReadonlyMap<number, Entry>,
    private readonly parent: ItemQuery["parent"],
  ) {}

  reset(): void {
    this.generation++;
    if (this.slots.size <= EFFECTIVE_MEMO_SLOT_CAP) return;
    this.slots.clear();
    this.parents.length = 0;
    this.parentGenerations.length = 0;
    this.suffixTransforms.length = 0;
    this.suffixDepths.length = 0;
    this.suffixGenerations.length = 0;
    this.prefix.length = 0;
  }

  readonly effective = (id: number): Affine2D => {
    let e = IDENTITY;
    if (this.entries.size === 0) return e;
    let cur: number | null = id;
    let depth = 0;
    const parent = this.parent;
    const {
      slots,
      parents,
      parentGenerations,
      suffixTransforms,
      suffixDepths,
      suffixGenerations,
      prefix,
    } = this;
    const generation = this.generation;
    let prefixLength = 0;
    while (cur !== null && depth < ITEM_WALK_LIMIT) {
      let slot = slots.get(cur);
      if (slot === undefined) {
        slot = slots.size;
        slots.set(cur, slot);
      }
      // Reuse a product only before the first override. Reassociating after
      // one has been applied can round differently from the nearest-first fold.
      if (e === IDENTITY) {
        if (
          suffixGenerations[slot] === generation &&
          suffixDepths[slot] <= ITEM_WALK_LIMIT - depth
        ) {
          e = suffixTransforms[slot];
          depth += suffixDepths[slot];
          cur = null;
          break;
        }
        prefix[prefixLength++] = slot;
      }
      const o = this.entries.get(cur);
      if (o) e = mulAffine(e, o.xform);
      if (parentGenerations[slot] !== generation) {
        parents[slot] = parent(cur);
        parentGenerations[slot] = generation;
      }
      cur = parents[slot];
      depth++;
    }
    // A truncated or cyclic walk cannot supply a complete suffix.
    if (cur === null) {
      for (let index = 0; index < prefixLength; index++) {
        const slot = prefix[index];
        suffixTransforms[slot] = e;
        suffixDepths[slot] = depth - index;
        suffixGenerations[slot] = generation;
      }
    }
    return e;
  };
}

class Table implements OverrideTable {
  private readonly entries = new Map<number, Entry>();
  private packed: [Uint32Array, Float32Array] | undefined;
  dirty = false;
  revision = 0;
  /** The module whose `beforeDraw` runs now (null outside one). */
  writer: string | null = null;
  /** The last module that changed each id; null (no tracking) unless two or more modules draw. */
  owners: Map<number, string> | null = null;
  private warned: Set<string> | null = null;

  constructor(
    private readonly query: ItemQuery,
    private readonly invalidate?: (id: number) => boolean,
  ) {}

  get size(): number {
    return this.entries.size;
  }

  private put(id: number, e: Entry): void {
    if (!finite(e.xform) || !finite(e.modulate) || !finite(e.clipOutset))
      throw new TypeError(
        `render-stream override: item ${id} has a non-finite value`,
      );
    const old = this.entries.get(id);
    if (
      old &&
      old.visible === e.visible &&
      old.hold === e.hold &&
      old.raise === e.raise &&
      same(old.xform, e.xform) &&
      same(old.modulate, e.modulate) &&
      same(old.clipOutset, e.clipOutset)
    )
      return;
    if (this.owners !== null) this.own(id);
    this.entries.set(id, e);
    this.markDirty();
  }

  markDirty(): void {
    this.dirty = true;
    this.revision++;
  }

  /** Single ownership per id: the first time a module changes an id another module changed. */
  private own(id: number): void {
    const w = this.writer;
    if (w === null || this.owners === null) return;
    const prev = this.owners.get(id);
    this.owners.set(id, w);
    if (prev === undefined || prev === w) return;
    const pair = `${prev}\u0000${w}`;
    this.warned ??= new Set();
    if (this.warned.has(pair)) return;
    this.warned.add(pair);
    console.warn(
      `render-stream override: modules "${prev}" and "${w}" both write item ${id}; the table keeps one entry per item, so the later write replaces the earlier one`,
    );
  }

  set(id: number, o: OverrideValues): void {
    this.put(id, {
      xform: o.transform ? ([...o.transform] as Affine2D) : IDENTITY,
      modulate: o.modulate ? ([...o.modulate] as RGBA) : WHITE,
      visible: o.visible ?? true,
      hold: o.frozen ? 1 : 0,
      raise: o.raise ?? false,
      clipOutset: o.clipOutset ? [...o.clipOutset] : [0, 0, 0, 0],
    });
  }

  freeze(id: number, on: boolean): void {
    this.setHold(id, on ? 1 : 0);
  }

  cache(id: number, on: boolean): void {
    this.setHold(id, on ? 2 : 0);
  }

  invalidateStatic(id: number): boolean {
    return this.invalidate?.(id) ?? false;
  }

  private setHold(id: number, hold: Entry["hold"]): void {
    const old = this.entries.get(id);
    this.put(id, {
      xform: old?.xform ?? IDENTITY,
      modulate: old?.modulate ?? WHITE,
      visible: old?.visible ?? true,
      hold,
      raise: old?.raise ?? false,
      clipOutset: old?.clipOutset ?? [0, 0, 0, 0],
    });
  }

  private setXform(id: number, xform: Affine2D): void {
    const old = this.entries.get(id);
    this.put(id, {
      xform,
      modulate: old?.modulate ?? WHITE,
      visible: old?.visible ?? true,
      hold: old?.hold ?? 0,
      raise: old?.raise ?? false,
      clipOutset: old?.clipOutset ?? [0, 0, 0, 0],
    });
  }

  translate(id: number, dx: number, dy: number): void {
    this.setXform(id, [1, 0, 0, 1, dx, dy]);
  }

  scaleAbout(id: number, sx: number, sy: number, px: number, py: number): void {
    this.setXform(id, [sx, 0, 0, sy, px - sx * px, py - sy * py]);
  }

  setGlobal(id: number, xf: Affine2D): void {
    const resolved = this.query.displayedTransform
      ? this.query.displayedTransform(id)
      : this.query.transform(id);
    if (resolved === null) return;
    const p = this.query.parent(id);
    const parentE = p === null ? IDENTITY : this.effective(p);
    this.setXform(
      id,
      mulAffine(xf, invertAffine(mulAffine(parentE, resolved))),
    );
  }

  get(id: number): Readonly<Required<OverrideValues>> | null {
    const e = this.entries.get(id);
    return e
      ? {
          transform: e.xform,
          modulate: e.modulate,
          visible: e.visible,
          frozen: e.hold !== 0,
          raise: e.raise,
          clipOutset: e.clipOutset,
        }
      : null;
  }

  effective(id: number): Affine2D {
    let e: Affine2D = IDENTITY;
    if (this.entries.size === 0) return e;
    let cur: number | null = id;
    for (let guard = 0; cur !== null && guard < ITEM_WALK_LIMIT; guard++) {
      const o = this.entries.get(cur);
      if (o) e = mulAffine(e, o.xform);
      cur = this.query.parent(cur);
    }
    return e;
  }

  /** One compare over a stable table and parent query. */
  memoizedEffective(parent: ItemQuery["parent"]): (id: number) => Affine2D {
    if (this.entries.size === 0) return () => IDENTITY;
    return this.createEffectiveMemo(parent).effective;
  }

  createEffectiveMemo(parent: ItemQuery["parent"]): EffectiveTransformMemo {
    return new EffectiveTransformMemo(this.entries, parent);
  }

  clear(id: number): void {
    if (!this.entries.has(id)) return;
    if (this.owners !== null) this.own(id);
    this.entries.delete(id);
    this.markDirty();
  }

  clearAll(): void {
    if (this.entries.size > 0) this.dirty = true;
    this.reset();
  }

  /** A lifecycle reset clears the table without requesting a copy to the core. */
  reset(): void {
    if (this.entries.size > 0) this.revision++;
    this.entries.clear();
    this.owners?.clear();
  }

  /** Removed items leave without a copy (the core dropped them at the same apply). */
  drop(ids: Uint32Array): void {
    for (const id of ids) {
      if (this.entries.delete(id)) this.revision++;
      this.owners?.delete(id);
    }
  }

  pack(): [Uint32Array, Float32Array] {
    const size = this.entries.size;
    if (this.packed === undefined || this.packed[0].length !== size) {
      this.packed = [new Uint32Array(size), new Float32Array(size * 16)];
    } else {
      // Preserve the zero padding of a fresh buffer for short arrays from JavaScript callers.
      this.packed[1].fill(0);
    }
    const [ids, vals] = this.packed;
    let k = 0;
    for (const [id, e] of this.entries) {
      ids[k] = id;
      vals.set(e.xform, k * 16);
      vals.set(e.modulate, k * 16 + 6);
      vals[k * 16 + 10] = e.visible ? 1 : 0;
      // Float 11 packs the hold mode in bits 0–1 and raise in bit 2.
      vals[k * 16 + 11] = e.hold | (e.raise ? OVERRIDE_RAISE_FLAG : 0);
      vals.set(e.clipOutset, k * 16 + 12);
      k++;
    }
    return this.packed;
  }
}

interface RecordJson {
  type: "item_meta";
  form: "full" | "delta";
  grant: {
    fields: ItemMetaField[];
    groups: string[];
    meta_keys: string[];
  } | null;
  strings_from: number;
  strings: string[];
  items: (number | string | null)[][];
}

/** The extension list's runtime: one per client. Every callback's error is caught: a
 * module's error is not the stream's. */
export class ExtensionHost {
  readonly request: ItemMetaRequestJson | null;
  private core: ExtensionCore | null = null;
  private grant: ItemMetaGrant | null = null;
  private strings: string[] = [];
  private readonly metas = new Map<number, ItemMeta>();
  private readonly groupArrays = new Map<number, readonly string[]>();
  private session: Pick<
    ExtensionSession,
    "sessionId" | "streamId" | "presentation"
  > | null = null;
  private announced = false;
  private redrawWanted = false;
  private readonly table: Table;
  readonly query: ItemQuery;
  private listensRemoved: boolean;
  /** The session's mouse filters (1 STOP/PASS, 2 IGNORE), copied into the core lazily
   * (before a hit test). */
  private readonly hitFilters = new Map<number, number>();
  private hitFiltersDirty = false;
  /** A row with a host filter wins over any consumer statement, including a null/no-node row. */
  private hostHitFilters = new Map<number, number>();
  private hostFed = false;
  private hitFiltersFlushed = false;
  /** The session's pick order (Godot's tree order when true), copied with the filters. */
  private pickTree = false;
  private pickOrderDirty = false;
  private readonly drawers: RenderStreamExtension[];
  /** During the `beforeDraw` dispatch the state cannot change, so the last item read is reused:
   * `transform(id)` then `rect(id)` is one core query, not two. Off outside the dispatch. */
  private memoOn = false;
  private memoId = -1;
  private memo: ArrayLike<number> = EMPTY;
  /** The memo's own copy (the core's row is a scratch other readers overwrite). */
  private readonly memoRow = new Float64Array(ITEM_ROW_STRIDE);
  /** `queryEpoch` = base + the bound core's epoch: a newly bound core starts past the last. */
  private epochBase = 0;
  private epochLast = 0;
  /** Callback errors caught (evidence; the first is logged). */
  errors = 0;
  /** Redraws drawn (no transaction) and table copies into the core. */
  redraws = 0;
  copies = 0;

  constructor(
    private readonly exts: readonly RenderStreamExtension[],
    staticBackground = false,
  ) {
    this.request = mergeWants(exts, staticBackground);
    this.listensRemoved = exts.some((e) => e.onItemsRemoved !== undefined);
    this.drawers = exts.filter((e) => e.beforeDraw !== undefined);
    const query: ItemQuery & RawItemQuery & BatchItemQuery = {
      parent: (id) => {
        if (this.core?.queryParent) return this.core.queryParent(id);
        const f = this.item(id);
        return f.length > 0 && f[0] >= 0 ? f[0] : null;
      },
      children: (id) => this.core?.queryChildren(id) ?? new Uint32Array(0),
      transform: (id) => {
        const f = this.item(id);
        if (f.length === 0 || f[2] === 0) return null;
        return [f[3], f[4], f[5], f[6], f[7], f[8]];
      },
      displayedTransform: (id) =>
        this.core?.queryDisplayedTransform
          ? this.core.queryDisplayedTransform(id)
          : query.transform(id),
      rect: (id) => {
        const f = this.item(id);
        if (f.length === 0 || f[9] === 0) return null;
        return { x: f[10], y: f[11], w: f[12], h: f[13] };
      },
      controlRect: (id) => {
        const r = this.core?.queryControlRect(id);
        return r && r.length === 4
          ? { x: r[0], y: r[1], w: r[2], h: r[3] }
          : null;
      },
      subtreeRect: (id) => {
        const r = this.core?.querySubtreeRect(id);
        return r && r.length === 4
          ? { x: r[0], y: r[1], w: r[2], h: r[3] }
          : null;
      },
      visible: (id) => this.core?.itemVisible(id) ?? false,
      meta: (id) => this.metas.get(id) ?? null,
      hitTest: (x, y) => {
        this.flushHitFilters();
        return this.core?.hitTest(x, y) ?? null;
      },
      [RAW_ITEM]: (id) => this.item(id),
      [QUERY_ANCESTRY]: (ids, out) =>
        this.core?.queryAncestry?.(ids, out) ?? false,
      [BATCH_QUERY]: {
        visibleMany: (ids, out) => {
          if (this.core === null) out.fill(0, 0, ids.length);
          else this.core.itemsVisible(ids, out);
        },
        rows: (ids, out) => {
          if (this.core !== null) {
            this.core.queryItems(ids, out);
            return;
          }
          out.fill(0, 0, ids.length * ITEM_ROW_STRIDE);
          for (let k = 0; k < ids.length; k++) out[k * ITEM_ROW_STRIDE] = -1;
        },
        epoch: () => {
          const e = this.epochBase + (this.core?.queryEpoch() ?? 0);
          this.epochLast = e;
          return e;
        },
        createEffectiveMemo: (parent) => this.createEffectiveMemo(parent),
      },
    };
    this.query = query;
    this.table = new Table(
      this.query,
      (id) => this.core?.invalidateStatic?.(id) ?? false,
    );
    if (this.drawers.length > 1) this.table.owners = new Map();
  }

  /** The core's `queryItem` layout, or empty; memoized for one id during the draw dispatch. */
  private item(id: number): ArrayLike<number> {
    if (this.memoOn && this.memoId === id) return this.memo;
    const f = this.core?.queryItem(id) ?? EMPTY;
    if (this.memoOn) {
      this.memoId = id;
      if (f.length === ITEM_ROW_STRIDE) {
        for (let i = 0; i < ITEM_ROW_STRIDE; i++) this.memoRow[i] = f[i];
        this.memo = this.memoRow;
      } else this.memo = f;
      return this.memo;
    }
    return f;
  }

  get overrides(): OverrideTable {
    return this.table;
  }

  overridesRevision(): number {
    return this.table.revision;
  }

  memoizedEffective(parent: ItemQuery["parent"]): (id: number) => Affine2D {
    return this.table.memoizedEffective(parent);
  }

  createEffectiveMemo(parent: ItemQuery["parent"]): EffectiveTransformMemo {
    return this.table.createEffectiveMemo(parent);
  }

  /** A fresh core instance (a client's one, after load). */
  bind(core: ExtensionCore): void {
    this.core = core;
    if (this.table.size > 0) this.table.markDirty();
    this.epochBase = this.epochLast + 1;
    this.epochLast = this.epochBase;
    if (this.listensRemoved) core.setLogRemoved(true);
    this.hitFiltersDirty =
      this.hitFilters.size > 0 || this.hostHitFilters.size > 0;
    this.hitFiltersFlushed = false;
    this.pickOrderDirty = this.pickTree;
  }

  /** A frame callback starts, even when no transaction or extension redraw will draw. */
  beginFrame(): void {
    this.hitFiltersFlushed = false;
  }

  /** Copy changed filters before a hit test or `toGame`. Host-fed updates are coalesced to
   * one table per frame; changes after a copy stay dirty until the next callback. */
  flushHitFilters(): void {
    if (this.core === null) return;
    if (this.pickOrderDirty) {
      this.pickOrderDirty = false;
      const order = this.pickTree ? "tree" : "drawn";
      this.call(() => this.core?.setPickOrder(order));
    }
    if (!this.hitFiltersDirty || (this.hostFed && this.hitFiltersFlushed))
      return;
    this.hitFiltersDirty = false;
    this.hitFiltersFlushed = true;
    const capacity = this.hitFilters.size + this.hostHitFilters.size;
    const ids = new Uint32Array(capacity);
    const filters = new Uint8Array(capacity);
    let k = 0;
    for (const [id, f] of this.hitFilters) {
      if (this.hostHitFilters.has(id)) continue;
      ids[k] = id;
      filters[k++] = f;
    }
    for (const [id, f] of this.hostHitFilters) {
      ids[k] = id;
      filters[k++] = f;
    }
    this.call(() =>
      this.core?.setHitFilters(ids.subarray(0, k), filters.subarray(0, k)),
    );
  }

  private mouseFilter(
    id: number,
    filter: "stop" | "pass" | "ignore" | null,
  ): void {
    if (!Number.isInteger(id) || id < 0 || id > 0xffffffff) return;
    const f =
      filter === "stop" || filter === "pass"
        ? HIT_INPUT
        : filter === "ignore"
          ? HIT_IGNORE
          : 0;
    if ((this.hitFilters.get(id) ?? 0) === f) return;
    if (f === 0) this.hitFilters.delete(id);
    else {
      this.hitFilters.set(id, f);
      this.watchRemoved();
    }
    if (!this.hostHitFilters.has(id)) this.hitFiltersDirty = true;
  }

  private watchRemoved(): void {
    if (this.listensRemoved) return;
    this.listensRemoved = true;
    this.core?.setLogRemoved(true);
  }

  private pickOrder(order: "tree" | "drawn"): void {
    if (order !== "tree" && order !== "drawn") return;
    const tree = order === "tree";
    if (tree === this.pickTree) return;
    this.pickTree = tree;
    this.pickOrderDirty = true;
  }

  /** A session record: a fresh table on both sides (ids are per session). */
  beginSession(
    sessionId: string,
    streamId: string,
    presentation: ExtensionSession["presentation"] = null,
  ): void {
    this.session = { sessionId, streamId, presentation };
    this.announced = false;
    this.grant = null;
    this.strings = [];
    this.metas.clear();
    this.table.reset();
    this.table.dirty = false;
    this.redrawWanted = false;
    if (this.hitFilters.size > 0 || this.hostHitFilters.size > 0) {
      this.hitFilters.clear();
      this.hostHitFilters.clear();
      this.hitFiltersDirty = true;
    }
    this.hostFed = false;
    this.hitFiltersFlushed = false;
    if (this.pickTree) {
      this.pickTree = false;
      this.pickOrderDirty = true;
    }
  }

  private announce(grant: ItemMetaGrant | null): void {
    if (this.announced) return;
    this.announced = true;
    const s: ExtensionSession = {
      sessionId: this.session?.sessionId ?? "",
      streamId: this.session?.streamId ?? "",
      presentation: this.session?.presentation ?? null,
      itemMeta: grant,
      requestRedraw: () => {
        this.redrawWanted = true;
      },
      mouseFilter: (id, filter) => this.mouseFilter(id, filter),
      pickOrder: (order) => this.pickOrder(order),
    };
    for (const e of this.exts) this.call(() => e.onSession?.(s));
  }

  resync(): void {
    for (const e of this.exts) this.call(() => e.onResync?.());
  }

  /** A transaction arrived (before it applies): a session with no full record was refused. */
  transaction(): void {
    if (!this.announced) this.announce(null);
  }

  /** An `item_meta` record arrived: into the table, then `onItemMeta`. */
  itemMeta(): void {
    const r = JSON.parse(this.core?.itemMetaJson() ?? "{}") as RecordJson;
    const previousHostFilters = r.form === "full" ? this.hostHitFilters : null;
    if (r.form === "full") {
      this.hostHitFilters = new Map();
      const g = r.grant;
      this.grant = g
        ? Object.freeze({
            fields: Object.freeze([...g.fields]),
            groups: Object.freeze([...g.groups]),
            metaKeys: Object.freeze([...g.meta_keys]),
          })
        : null;
      this.strings = [];
      this.metas.clear();
      this.groupArrays.clear();
      this.hostFed = this.grant?.fields.includes("mouse_filter") ?? false;
      if (this.hostFed) this.watchRemoved();
      if (!this.announced && this.hostFed) this.pickOrder("tree");
      this.announce(this.grant);
    }
    this.strings.length = r.strings_from;
    this.strings.push(...r.strings);
    const g = this.grant;
    const items: ItemMeta[] = [];
    if (g !== null) {
      const str = (i: number | null | undefined) =>
        i === null || i === undefined ? null : (this.strings[i] ?? null);
      for (const row of r.items) {
        const id = row[0] as number;
        let m: ItemMeta;
        if (row.length === 1) {
          m = Object.freeze({ id, node: false, groups: [], meta: {} });
        } else {
          const o: Record<string, unknown> = { id, node: true };
          let c = 1;
          for (const f of g.fields) {
            const value = row[c++];
            if (f === "instance_id") o.instanceId = value;
            else if (f === "mouse_filter") {
              const v = value as number | null;
              o.mouseFilter =
                v === null ? null : ["stop", "pass", "ignore"][v & 3];
              o.hasPointOverride = v !== null && v >= 4;
            } else o[f] = str(value as number | null | undefined);
          }
          let groups: readonly string[] = [];
          if (g.groups.length > 0)
            groups = this.groupsOf((row[c++] as number | null) ?? 0);
          const meta: Record<string, string | null> = {};
          for (const k of g.metaKeys)
            meta[k] = str(row[c++] as number | null | undefined);
          o.groups = groups;
          o.meta = Object.freeze(meta);
          m = Object.freeze(o) as unknown as ItemMeta;
        }
        this.metas.set(id, m);
        if (this.hostFed) {
          const filter =
            m.mouseFilter === "stop" || m.mouseFilter === "pass"
              ? HIT_INPUT
              : HIT_IGNORE;
          if ((previousHostFilters ?? this.hostHitFilters).get(id) !== filter)
            this.hitFiltersDirty = true;
          this.hostHitFilters.set(id, filter);
        }
        items.push(m);
      }
    }
    if (
      previousHostFilters !== null &&
      previousHostFilters.size !== this.hostHitFilters.size
    )
      this.hitFiltersDirty = true;
    const batch: ItemMetaBatch = Object.freeze({ form: r.form, items });
    for (const e of this.exts) this.call(() => e.onItemMeta?.(batch));
  }

  private groupsOf(mask: number): readonly string[] {
    let a = this.groupArrays.get(mask);
    if (a === undefined) {
      const g = this.grant?.groups ?? [];
      a = Object.freeze(g.filter((_, i) => (mask >>> i) & 1));
      this.groupArrays.set(mask, a);
    }
    return a;
  }

  /** After an apply: removed items leave the tables, then `onItemsRemoved`. */
  applied(): void {
    if (!this.listensRemoved || this.core === null) return;
    const ids = this.core.takeRemoved();
    if (ids.length === 0) return;
    for (const id of ids) {
      this.metas.delete(id);
      const consumer = this.hitFilters.delete(id);
      const host = this.hostHitFilters.delete(id);
      if (consumer || host) this.hitFiltersDirty = true;
    }
    this.table.drop(ids);
    for (const e of this.exts) this.call(() => e.onItemsRemoved?.(ids));
  }

  /** The frame callback, before the one draw: `beforeDraw`, then a changed table into the core
   * (composed now unless a transaction waits to apply). */
  beforeDraw(seq: number | null, now: number): void {
    this.redrawWanted = false;
    if (this.drawers.length > 0) {
      const frame: ExtensionFrame = {
        seq,
        now,
        overrides: this.table,
        query: this.query,
        requestRedraw: () => {
          this.redrawWanted = true;
        },
      };
      this.memoOn = true;
      for (const e of this.drawers) {
        this.table.writer = e.id;
        this.call(() => e.beforeDraw?.(frame));
      }
      this.table.writer = null;
      this.memoOn = false;
      this.memoId = -1;
      this.memo = EMPTY;
    }
    if (this.table.dirty && this.core !== null) {
      this.table.dirty = false;
      const [ids, vals] = this.table.pack();
      this.core.setOverrides(ids, vals);
      this.core.refreshOverrides();
      this.copies++;
    }
    if (this.hostFed) this.flushHitFilters();
  }

  /** Whether the last `beforeDraw` asked for a redraw. */
  get wantsRedraw(): boolean {
    return this.redrawWanted;
  }

  dispose(): void {
    for (const e of this.exts) this.call(() => e.dispose?.());
    this.core = null;
    this.metas.clear();
    this.hitFilters.clear();
    this.hostHitFilters.clear();
    this.table.reset();
  }

  private call(f: () => void): void {
    try {
      f();
    } catch (e) {
      if (this.errors++ === 0)
        console.error("render-stream extension error", e);
    }
  }
}

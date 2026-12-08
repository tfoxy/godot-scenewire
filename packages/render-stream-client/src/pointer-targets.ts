// IN12 (docs/input.md "Pointer targets"): which node the user pointed at, as the stream drew it.
// `pointerTargetResolver(client, {climb})` is the render-stream resolver for
// `@scenewire/input/pointer`'s `resolveTarget`; it returns a structural hit and imports
// nothing from the input package (each stays free of the other).
//
// A main-thread resolve runs on demand. It uses one `hitTest` (the core's pick with overrides,
// in drawn order with the session's mouse filters or Godot's GUI order, which finds a Control that
// draws nothing), a `parent` climb to the first item with a node identity, and one inverse
// of that item's drawn transform:
// `local = (E · T)⁻¹ · drawn point`, where `T` is the game's transform and `E` the composed
// override, so `local` is measured against what the user saw. Identities need the host's
// `GRC_ITEM_META` grant for the fields asked by an extension (`pointerTargetIdentity()`); without
// it a hit names only its `item`.
//
// A /13 endpoint offers only render-stream.14 when an extension wants `instance_id` or
// `mouse_filter`; TAG1 wants and an empty extension list keep .13. An explicit /14 endpoint
// always offers .14. A host without the v2 grant refuses the handshake through the client's
// existing failure/reconnect path; there is no protocol downgrade. Host-carried filters win
// over consumer `mouseFilter` statements, including null for non-Controls (IGNORE). With a
// `mouse_filter` grant the default order is tree; `pickOrder("drawn")` overrides it. Sessions
// with consumer statements alone keep drawn order unless they opt into tree order.

import type { RenderStreamClient } from "./client";
import {
  type Affine2D,
  type ExtensionCore,
  IDENTITY,
  ITEM_WALK_LIMIT,
  type ItemAncestryQuery,
  type ItemMeta,
  type ItemMetaField,
  type ItemQuery,
  invertAffine,
  mulAffine,
  type Point,
  QUERY_ANCESTRY,
  type RenderStreamExtension,
} from "./extensions";

/** What a resolve returns: input's `PointerTargetHit`, structurally. */
export interface RenderStreamPointerTarget {
  /** The target item id (the interning key). */
  readonly key: number;
  readonly identity: {
    readonly item: number;
    readonly path?: string;
    readonly scene?: string;
    readonly class?: string;
    readonly instanceId?: string;
  };
  /** The drawn point in the target's own coordinates. */
  readonly local: Point;
  /** The drawn transaction (the picture the user pointed at); absent before the first draw. */
  readonly frame?: number;
}

export interface PointerTargetResolverOptions {
  /**
   * Picks the target for the topmost drawn item `hit`: an item id (the hit or an ancestor),
   * `null` for "no target", `undefined` for the default (the first of `hit` and its ancestors
   * whose `meta(id).node` is true, else `hit` itself when there is no identity grant).
   */
  climb?: (hit: number, query: ItemQuery) => number | null | undefined;
}

export type RenderStreamPointerTargetResolver = (
  clientX: number,
  clientY: number,
) => RenderStreamPointerTarget | null;

/** What a resolve reads from a client (internal: `Client` provides it through the symbol). */
export interface PointerTargetSource {
  cssToPresentation(clientX: number, clientY: number): Point | null;
  /** The item query, or null before the core is up. */
  query(): ItemQuery | null;
  /** The composed override transform of an item (identity without extensions). */
  effective(id: number): Affine2D;
  /** The last drawn transaction, or null. */
  drawnSeq(): number | null;
}

export interface WorkerPointerTargetSource extends PointerTargetSource {
  overridesRevision(): number;
  memoizedEffective(parent: ItemQuery["parent"]): (id: number) => Affine2D;
}

/** Internal (not in the barrel): the client's `PointerTargetSource`. */
export const POINTER_TARGET_SOURCE: unique symbol = Symbol(
  "render-stream pointer target source",
);
export interface PointerTargetSourceHolder {
  readonly [POINTER_TARGET_SOURCE]?: () => PointerTargetSource;
}

/** The worker facade resolves from the held frame instead of a live item query. */
export const POINTER_TARGET_RESOLVER: unique symbol = Symbol(
  "render-stream pointer target resolver",
);
interface PointerTargetResolverHolder {
  [POINTER_TARGET_RESOLVER]?(
    options?: PointerTargetResolverOptions,
  ): RenderStreamPointerTargetResolver;
}

export const POINTER_TARGET_ANNOTATION = "scenewire.pointerTarget";

export interface PointerTargetAnnotation {
  key: number;
  identity: RenderStreamPointerTarget["identity"];
  inv: Affine2D;
}

const IDENTITY_FIELDS: readonly ItemMetaField[] = ["class", "scene", "path"];

/**
 * An extension that asks the host for the identity fields a target declaration carries
 * (`class`, `scene`, `path`). Pass it in the client's `extensions` (protocol 13); the host
 * operator's `GRC_ITEM_META` grant decides what arrives.
 */
export function pointerTargetIdentity(): RenderStreamExtension {
  return { id: "pointer-target-identity", wants: { fields: IDENTITY_FIELDS } };
}

/**
 * An item query straight over the core, for a client without extensions (no identities, no
 * overrides): the same `queryItem` layout `ExtensionHost` reads.
 */
export function coreItemQuery(
  core: () => Pick<
    ExtensionCore,
    | "queryItem"
    | "queryParent"
    | "queryAncestry"
    | "queryDisplayedTransform"
    | "itemVisible"
    | "queryChildren"
    | "queryControlRect"
    | "querySubtreeRect"
    | "hitTest"
  > | null,
): ItemQuery {
  const item = (id: number): ArrayLike<number> => core()?.queryItem(id) ?? [];
  const query: ItemQuery & ItemAncestryQuery = {
    parent: (id) => {
      const current = core();
      if (current?.queryParent) return current.queryParent(id);
      const f = current?.queryItem(id);
      return f && f.length > 0 && f[0] >= 0 ? f[0] : null;
    },
    [QUERY_ANCESTRY]: (ids, out) => core()?.queryAncestry?.(ids, out) ?? false,
    children: (id) => core()?.queryChildren(id) ?? new Uint32Array(0),
    transform: (id) => {
      const f = item(id);
      if (f.length === 0 || f[2] === 0) return null;
      return [f[3], f[4], f[5], f[6], f[7], f[8]];
    },
    displayedTransform: (id) => {
      const current = core();
      return current?.queryDisplayedTransform
        ? current.queryDisplayedTransform(id)
        : query.transform(id);
    },
    rect: (id) => {
      const f = item(id);
      if (f.length === 0 || f[9] === 0) return null;
      return { x: f[10], y: f[11], w: f[12], h: f[13] };
    },
    controlRect: (id) => {
      const r = core()?.queryControlRect(id);
      return r && r.length === 4
        ? { x: r[0], y: r[1], w: r[2], h: r[3] }
        : null;
    },
    subtreeRect: (id) => {
      const r = core()?.querySubtreeRect(id);
      return r && r.length === 4
        ? { x: r[0], y: r[1], w: r[2], h: r[3] }
        : null;
    },
    visible: (id) => core()?.itemVisible(id) ?? false,
    meta: () => null,
    hitTest: (x, y) => core()?.hitTest(x, y) ?? null,
  };
  return query;
}

/** The default climb: the first item up from `hit` that names a node, else `hit`. */
function defaultClimb(hit: number, query: ItemQuery): number {
  let cur: number | null = hit;
  for (let guard = 0; cur !== null && guard < ITEM_WALK_LIMIT; guard++) {
    if (query.meta(cur)?.node === true) return cur;
    cur = query.parent(cur);
  }
  return hit;
}

function identityOf(
  item: number,
  meta: ItemMeta | null,
): RenderStreamPointerTarget["identity"] {
  if (!meta?.node) return { item };
  const out: {
    item: number;
    path?: string;
    scene?: string;
    class?: string;
    instanceId?: string;
  } = {
    item,
  };
  if (typeof meta.path === "string") out.path = meta.path;
  if (typeof meta.scene === "string") out.scene = meta.scene;
  if (typeof meta.class === "string") out.class = meta.class;
  if (typeof meta.instanceId === "string") out.instanceId = meta.instanceId;
  return out;
}

export function pointerTargetKey(
  hit: number,
  query: ItemQuery,
  climb: PointerTargetResolverOptions["climb"],
): number | null {
  const key = climb?.(hit, query);
  return key === undefined ? defaultClimb(hit, query) : key;
}

/** The part of a target shared by every point that hits this item. */
export function describePointerTarget(
  key: number,
  query: ItemQuery,
  transform: Affine2D,
): PointerTargetAnnotation {
  return {
    key,
    inv: invertAffine(transform),
    identity: identityOf(key, query.meta(key)),
  };
}

export function pointerTargetAt(
  { key, identity, inv }: PointerTargetAnnotation,
  drawn: Point,
  frame: number | null,
): RenderStreamPointerTarget {
  const local = {
    x: inv[0] * drawn.x + inv[2] * drawn.y + inv[4],
    y: inv[1] * drawn.x + inv[3] * drawn.y + inv[5],
  };
  return { key, identity, local, ...(frame !== null && { frame }) };
}

/** The resolver over a source (the testable core of `pointerTargetResolver`). */
export function resolverFor(
  source: PointerTargetSource,
  options: PointerTargetResolverOptions = {},
): RenderStreamPointerTargetResolver {
  const { climb } = options;
  const effective = source.effective.bind(source);
  return (clientX, clientY) => {
    const query = source.query();
    if (query === null) return null;
    const drawn = source.cssToPresentation(clientX, clientY);
    if (drawn === null) return null;
    const hit = query.hitTest(drawn.x, drawn.y);
    if (hit === null) return null;
    const key = pointerTargetKey(hit, query, climb);
    if (key === null) return null;
    const xf = mulAffine(effective(key), query.transform(key) ?? IDENTITY);
    return pointerTargetAt(
      describePointerTarget(key, query, xf),
      drawn,
      source.drawnSeq(),
    );
  };
}

/**
 * The render-stream target resolver for `createPointerCapture({ targets, resolveTarget })`:
 * `(clientX, clientY) -> {key, identity, local, frame} | null`. Returns null before a picture is
 * available, on a letterbox bar, or over bare clear colour. With a worker receiver, call
 * after worker setup and declare `pointerTargets` there to enable the resolver and set its climb.
 */
export function pointerTargetResolver(
  client: RenderStreamClient,
  options: PointerTargetResolverOptions = {},
): RenderStreamPointerTargetResolver {
  const resolve = (client as PointerTargetResolverHolder)[
    POINTER_TARGET_RESOLVER
  ];
  if (resolve) return resolve.call(client, options);
  const provide = (client as PointerTargetSourceHolder)[POINTER_TARGET_SOURCE];
  if (typeof provide !== "function")
    throw new TypeError(
      "pointerTargetResolver: expected a client from createRenderStreamClient",
    );
  return resolverFor(provide.call(client), options);
}

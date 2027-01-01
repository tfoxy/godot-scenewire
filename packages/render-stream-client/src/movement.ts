import type {
  Affine2D,
  ExtensionFrame,
  ExtensionSession,
  RenderStreamExtension,
} from "./extensions";

export interface MovementPicture {
  readonly sequence: number;
  readonly frame: number;
}

export interface MovementRoot {
  readonly instanceId: string;
  readonly root: string;
  readonly itemGeneration: number;
}

type XY = readonly [number, number];

export interface MovementPose extends MovementRoot {
  /** Applied host affine in presentation pixels, excluding local overrides. */
  readonly pose: Affine2D;
}

export interface MovementBounds extends MovementRoot {
  /** Applied host subtree in presentation pixels, [x, y, width, height]. */
  readonly bounds: readonly [number, number, number, number];
}

/** One displayed picture and what it shows of three lists of items. */
export interface MovementEvidence {
  readonly picture: MovementPicture | null;
  readonly priorPoses: readonly MovementPose[];
  readonly nextRoots: readonly MovementRoot[];
  readonly recentRoots: readonly MovementRoot[];
  readonly recentPoses: readonly MovementPose[];
}

export interface MovementRow extends MovementPose {
  readonly handle: string;
  readonly generation: number;
  readonly parent: string | null;
  readonly group: string | null;
  readonly order: number;
  readonly flags: number;
  readonly bounds: readonly [number, number, number, number];
  /** Absolute desired pose in presentation pixels, including ancestor motion. */
  readonly drawn: Affine2D;
  readonly raised: boolean;
}

export interface MovementHit {
  readonly handle: string;
  readonly local: XY;
  readonly drawn: XY;
  readonly mapped: XY;
}

/** Internal connection to the receiver's own Wasm instance. */
export const BIND_MOVEMENT = Symbol("bind movement");

/**
 * One retained movement table per view. Pass this as the sole extension.
 * Identity, hierarchy and pointer arbitration use the applied Rust snapshot,
 * even if newer metadata has arrived. The callback runs before drawing an
 * applied transaction, never for local redraws. Null reports a missing grant or lost continuity.
 */
export class MovementReceiver implements RenderStreamExtension {
  readonly id = "scenewire.movement";
  readonly wants = { fields: ["instance_id", "mouse_filter"] } as const;
  private request?: (json: string) => string;
  private redraw?: () => void;
  private shown: MovementPicture | null = null;

  constructor(
    private readonly applied: (picture: MovementPicture | null) => void,
  ) {}

  [BIND_MOVEMENT](request: (json: string) => string): void {
    this.request = request;
  }

  onSession(session: ExtensionSession): void {
    this.shown = null;
    const fields = session.itemMeta?.fields;
    this.redraw =
      fields?.includes("instance_id") && fields.includes("mouse_filter")
        ? session.requestRedraw
        : undefined;
    if (!this.redraw) this.applied(null);
  }

  onResync(): void {
    if (!this.shown) return;
    this.shown = null;
    this.redraw?.();
    this.applied(null);
  }

  beforeDraw({ seq }: ExtensionFrame): void {
    if (seq === null || !this.redraw) return;
    const p = this.call({ op: "picture" }) as MovementPicture | null;
    this.shown = p?.sequence === seq ? p : null;
    this.applied(this.shown);
  }

  private call(request: object): unknown {
    if (!this.request || !this.redraw) return null;
    return JSON.parse(this.request(JSON.stringify(request)));
  }

  /**
   * The applied picture, as the native receiver reports it. An apply runs before its
   * draw, so between the two this is already the newer one. The callback comes with the
   * next draw. Null only before the first picture and after lost continuity.
   */
  movementPicture(): MovementPicture | null {
    if (!this.shown) return null;
    const p = this.call({ op: "picture" }) as Partial<MovementPicture> | null;
    return p?.sequence !== undefined && p.sequence >= this.shown.sequence
      ? (p as MovementPicture)
      : null;
  }

  movementRoots(ids: readonly string[]): MovementRoot[] {
    if (ids.length > 64 || !this.movementPicture()) return [];
    const roots = this.call({ op: "roots", ids });
    return Array.isArray(roots) ? roots : [];
  }

  movementPoses(ids: readonly string[]): MovementPose[] {
    if (ids.length > 64 || !this.movementPicture()) return [];
    const poses = this.call({ op: "poses", ids });
    return Array.isArray(poses) ? poses : [];
  }

  /**
   * The picture, the poses of `prior`, the roots of `next`, and the roots and poses of
   * `recent` in one request. Each list answers as in its own method.
   */
  movementEvidence(
    prior: readonly string[],
    next: readonly string[],
    recent: readonly string[],
  ): MovementEvidence {
    // A list that Rust refuses must not make the whole request too long.
    const bounded = (ids: readonly string[]) =>
      ids.length > 64 || ids.some((id) => id.length > 128) ? [] : ids;
    const found = this.shown
      ? (this.call({
          op: "evidence",
          prior: bounded(prior),
          next: bounded(next),
          recent: bounded(recent),
        }) as MovementEvidence | null)
      : null;
    const sequence = found?.picture?.sequence;
    return found && sequence !== undefined && sequence >= this.shown!.sequence
      ? found
      : {
          picture: null,
          priorPoses: [],
          nextRoots: [],
          recentRoots: [],
          recentPoses: [],
        };
  }

  /** Omit empty or incomplete subtrees. Ignores local movement and hitboxes. */
  movementBounds(ids: readonly string[]): MovementBounds[] {
    if (ids.length > 64 || !this.movementPicture()) return [];
    const rows = this.call({ op: "bounds", ids });
    return Array.isArray(rows) ? rows : [];
  }

  /** Replace all grants atomically. A failed update leaves the old table alone. */
  movementApply(frame: number, rows: readonly MovementRow[]): boolean {
    if (rows.length > 64 || this.movementPicture()?.frame !== frame)
      return false;
    if (this.call({ op: "replace", frame, rows }) !== true) return false;
    this.redraw?.();
    return true;
  }

  /** Supply a captured handle to continue mapping outside its original bounds. */
  movementPick(point: XY, handle?: string): MovementHit | null {
    if (!this.movementPicture()) return null;
    const hit = this.call({ op: "pick", point, handle }) as MovementHit | null;
    return hit?.handle ? hit : null;
  }

  movementClear(): void {
    if (this.call({ op: "clear" }) === true) this.redraw?.();
  }

  dispose(): void {
    this.shown = null;
    this.redraw = undefined;
    this.request = undefined;
  }
}

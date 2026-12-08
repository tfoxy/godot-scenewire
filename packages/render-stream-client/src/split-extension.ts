import type { Affine2D, ItemQuery, RenderStreamExtension } from "./extensions";
import type { PacingObserver } from "./loop";
import type { ParentEdgesView } from "./parent-edges";
import type { PointerTargetSource } from "./pointer-targets";

export interface PublishFrame {
  /** The transaction on screen, including on a redraw. */
  readonly seq: number | null;
  readonly now: number;
  readonly query: ItemQuery;
  effective(id: number): Affine2D;
}

/** The original extension hooks and these hooks all run where the receiver draws. */
export interface SplitExtension extends RenderStreamExtension {
  /** Publish a cloneable value after a draw. Return undefined to keep the previous value. */
  publish?(frame: PublishFrame): unknown | undefined;
  /** Attach a cloneable value to an item that can be picked. Return null to omit the item. */
  annotateHit?(
    item: number,
    query: ItemQuery,
    frame: PublishFrame,
  ): unknown | null;
  /** Handle a message from the facade. Request a redraw on the session if needed. */
  onControl?(message: unknown): void;
}

export type PublishedValues = Record<string, unknown>;
export type HitAnnotations = Record<string, [number, unknown][]>;

export function publishFrame(
  source: PointerTargetSource,
  seq: number | null,
  now: number,
): PublishFrame | null {
  const query = source.query();
  return query === null
    ? null
    : { seq, now, query, effective: (id) => source.effective(id) };
}

type Hook = "publish" | "annotateHit" | "onControl";

/** Run and isolate the extra hooks independently of the receiver's draw extensions. */
export class SplitExtensionHost {
  private readonly byId: ReadonlyMap<string, SplitExtension>;
  private readonly publishers: readonly SplitExtension[];
  private readonly annotators: readonly SplitExtension[];
  private readonly warned = new Set<string>();
  private readonly disabled = new Set<string>();

  constructor(extensions: readonly SplitExtension[]) {
    this.byId = new Map(extensions.map((ext) => [ext.id, ext]));
    this.publishers = extensions.filter((ext) => ext.publish !== undefined);
    this.annotators = extensions.filter((ext) => ext.annotateHit !== undefined);
  }

  get hasPublishers(): boolean {
    return this.publishers.length !== 0;
  }
  get hasAnnotators(): boolean {
    return this.annotators.length !== 0;
  }

  publish(frame: PublishFrame): PublishedValues | undefined {
    const changed: [string, unknown][] = [];
    for (const ext of this.publishers) {
      if (this.disabled.has(`publish:${ext.id}`)) continue;
      let value: unknown;
      try {
        value = ext.publish?.(frame);
      } catch (error) {
        this.warn(ext.id, "publish", error);
        continue;
      }
      if (value === undefined) continue;
      const clone = this.clone(ext.id, "publish", value);
      if (clone !== undefined) changed.push([ext.id, clone]);
    }
    return changed.length === 0 ? undefined : Object.fromEntries(changed);
  }

  annotate(
    items: readonly number[],
    frame: PublishFrame,
    ancestors: ParentEdgesView,
  ): HitAnnotations {
    // Keep other parent lookups out of the ancestry used for invalidation.
    const parents = new Map<number, number | null>();
    const base = frame.query;
    const query: ItemQuery = {
      ...base,
      parent(id) {
        const ancestor = ancestors.get(id);
        if (ancestor !== undefined) return ancestor;
        const cached = parents.get(id);
        if (cached !== undefined) return cached;
        const parent = base.parent(id);
        parents.set(id, parent);
        return parent;
      },
    };
    const memoized = { ...frame, query };
    const annotations: [string, [number, unknown][]][] = [];
    for (const ext of this.annotators) {
      if (this.disabled.has(`annotateHit:${ext.id}`)) continue;
      const hits: [number, unknown][] = [];
      for (const item of items) {
        const value = this.annotateOne(ext, item, memoized);
        if (value !== null) hits.push([item, value]);
      }
      if (hits.length === 0) continue;
      const clone = this.clone(ext.id, "annotateHit", hits);
      if (clone !== undefined) annotations.push([ext.id, clone]);
    }
    return Object.fromEntries(annotations);
  }

  annotateLive(id: string, item: number, frame: PublishFrame): unknown | null {
    const ext = this.byId.get(id);
    return ext?.annotateHit ? this.annotateOne(ext, item, frame) : null;
  }

  private annotateOne(
    ext: SplitExtension,
    item: number,
    frame: PublishFrame,
  ): unknown | null {
    try {
      return ext.annotateHit ? ext.annotateHit(item, frame.query, frame) : null;
    } catch (error) {
      this.warn(ext.id, "annotateHit", error);
      return null;
    }
  }

  control(id: string, message: unknown): boolean {
    try {
      const ext = this.byId.get(id);
      if (!ext?.onControl) return false;
      ext.onControl(message);
    } catch (error) {
      this.warn(id, "onControl", error);
    }
    return true;
  }

  private clone<T>(id: string, hook: Hook, value: T): T | undefined {
    try {
      return structuredClone(value);
    } catch (error) {
      this.disabled.add(`${hook}:${id}`);
      this.warn(id, hook, error);
      return undefined;
    }
  }

  private warn(id: string, hook: Hook, error: unknown): void {
    const key = `${hook}:${id}`;
    if (this.warned.has(key)) return;
    this.warned.add(key);
    console.error(`render-stream extension "${id}" ${hook} error`, error);
  }
}

/** The page receiver already has a live query. Only publications need work on each draw. */
export function mainSplitAdapter(
  extensions: readonly SplitExtension[],
  source: () => PointerTargetSource | undefined,
  observer: PacingObserver | undefined,
  onPublished: (values: PublishedValues) => void,
) {
  const host = new SplitExtensionHost(extensions);
  let lastDraw: { seq: number; now: number } | undefined;
  const pacingObserver: PacingObserver | undefined =
    host.hasPublishers || host.hasAnnotators
      ? {
          onTransaction:
            observer?.onTransaction &&
            ((info) => observer.onTransaction?.(info)),
          onSlot: observer?.onSlot && ((slot) => observer.onSlot?.(slot)),
          onPresent(info) {
            lastDraw = { seq: info.newestSeq, now: info.tMs };
            const current = host.hasPublishers ? source() : undefined;
            const frame =
              current && publishFrame(current, info.newestSeq, info.tMs);
            const values = frame && host.publish(frame);
            if (values) onPublished(values);
            observer?.onPresent?.(info);
          },
        }
      : observer;
  return {
    pacingObserver,
    hitAnnotation(id: string, item: number): unknown | null {
      const current = source();
      if (!current) return null;
      const frame = publishFrame(
        current,
        lastDraw?.seq ?? current.drawnSeq(),
        lastDraw?.now ?? performance.now(),
      );
      return frame ? host.annotateLive(id, item, frame) : null;
    },
    control(id: string, message: unknown): void {
      host.control(id, message);
    },
    reset: () => {
      lastDraw = undefined;
    },
  };
}

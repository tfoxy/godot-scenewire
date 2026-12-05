import type { SplitExtension } from "../../../packages/render-stream-client/src/worker-client";

export const OVERRIDE_PROBE = "parity-override";
const GROUP = "scale_tagged";
const SHIFT_X = 64;
const SHIFT_Y = 32;

export interface OverrideAnchor {
  seq: number | null;
  item: number;
  x: number;
  y: number;
}

export function paritySetup(enabled: boolean) {
  if (!enabled) return { extensions: [] };
  const items = new Set<number>();
  const extension: SplitExtension = {
    id: OVERRIDE_PROBE,
    wants: { groups: [GROUP] },
    onSession() {
      items.clear();
    },
    onItemMeta(batch) {
      if (batch.form === "full") items.clear();
      for (const item of batch.items) {
        if (item.groups.includes(GROUP)) items.add(item.id);
        else items.delete(item.id);
      }
    },
    onItemsRemoved(ids) {
      for (const id of ids) items.delete(id);
    },
    beforeDraw({ overrides }) {
      for (const id of items)
        overrides.set(id, {
          transform: [1, 0, 0, 1, SHIFT_X, SHIFT_Y],
          modulate: [1, 0.5, 0.25, 1],
        });
    },
    publish({ seq, query, effective }): OverrideAnchor | undefined {
      // Supply a point known to hit an overridden item in the draw being compared.
      for (const item of items) {
        const rect = query.rect(item);
        const transform = effective(item);
        if (!rect || transform[4] !== SHIFT_X || transform[5] !== SHIFT_Y)
          continue;
        const x = rect.x + rect.w / 2 + SHIFT_X;
        const y = rect.y + rect.h / 2 + SHIFT_Y;
        if (query.hitTest(x, y) === item) return { seq, item, x, y };
      }
    },
  };
  return { extensions: [extension] };
}

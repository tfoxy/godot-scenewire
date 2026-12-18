// Adapted from sts2-couch-coop laneJitterBuffer.ts; copyright 2026 Tomás Fox, Apache-2.0.
export const LANE_LEAD_MIN_S = 0.06;
export const LANE_LEAD_MARGIN_S = 0.02;
export const WORKLET_LANE_LEAD_MAX_S = 0.12;

export class LaneJitterBuffer {
  private epoch = -1;
  private next = 0;
  reset(): void {
    this.epoch = -1;
    this.next = 0;
  }
  /** The media clock supplies due time. Stale backlog is discarded instead of re-anchored late. */
  accept(
    epoch: number,
    index: number,
    dueContextTime: number,
    now: number,
    gap: boolean,
    target = LANE_LEAD_MIN_S,
    count = 1,
  ): { at: number; fade: boolean; newEpoch: boolean } | null {
    if (epoch < this.epoch || (epoch === this.epoch && index < this.next))
      return null;
    const newEpoch = epoch !== this.epoch;
    const fade = gap || newEpoch || index !== this.next;
    this.epoch = epoch;
    this.next = index + count;
    const at = dueContextTime + target;
    if (at < now) return null;
    return { at, fade, newEpoch };
  }
}

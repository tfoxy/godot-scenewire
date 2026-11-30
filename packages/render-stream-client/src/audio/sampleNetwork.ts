import type { AudioStage } from "./mainEngine";

// Allow delayed observer delivery without retaining unmatched resolved loads indefinitely.
const SAMPLE_NETWORK_ENTRY_GRACE_MS = 60_000;

interface PendingLoad {
  sample: number;
  hash: string;
  startedAt: number;
  resolvedAt?: number;
  entry?: PerformanceResourceTiming;
}
export interface SampleNetworkLoad {
  resolved(at: number): void;
  failed(): void;
}

/** Resource timing is diagnostic only; playback never waits for an entry. */
export class SampleNetwork {
  private observer?: PerformanceObserver;
  private pending = new Set<PendingLoad>();
  constructor(private stage: (row: Omit<AudioStage, "handledMs">) => void) {
    if (typeof PerformanceObserver === "undefined") return;
    try {
      this.observer = new PerformanceObserver((list) => {
        this.prune(performance.now());
        for (const value of list.getEntries()) {
          const entry = value as PerformanceResourceTiming;
          const load = [...this.pending].find(
            (p) =>
              !p.entry &&
              entry.startTime >= p.startedAt &&
              (p.resolvedAt === undefined || entry.startTime <= p.resolvedAt) &&
              entry.name.endsWith(`/resources/sha256/${p.hash}`),
          );
          if (!load) continue;
          load.entry = entry;
          this.emit(load);
        }
      });
      this.observer.observe({ type: "resource" });
    } catch {
      // Unsupported resource observation must not affect sample playback.
      this.observer?.disconnect();
      this.observer = undefined;
    }
  }
  begin(
    sample: number,
    hash: string,
    startedAt: number,
  ): SampleNetworkLoad | undefined {
    if (!this.observer) return;
    this.prune(startedAt);
    const load: PendingLoad = { sample, hash, startedAt };
    this.pending.add(load);
    return {
      resolved: (at) => {
        load.resolvedAt = at;
        this.emit(load);
      },
      failed: () => this.pending.delete(load),
    };
  }
  private prune(now: number): void {
    for (const load of this.pending)
      if (
        load.resolvedAt !== undefined &&
        !load.entry &&
        now - load.resolvedAt > SAMPLE_NETWORK_ENTRY_GRACE_MS
      )
        this.pending.delete(load);
  }
  private emit(load: PendingLoad): void {
    const { entry, resolvedAt } = load;
    if (!entry || resolvedAt === undefined || !this.pending.delete(load))
      return;
    const row: Omit<AudioStage, "handledMs"> = {
      type: "sample-net",
      sample: load.sample,
      deliver_ms: resolvedAt - entry.responseEnd,
    };
    if (entry.requestStart === 0) row.duration = entry.duration;
    else {
      row.queue_ms = entry.requestStart - entry.startTime;
      row.ttfb_ms = entry.responseStart - entry.requestStart;
      row.body_ms = entry.responseEnd - entry.responseStart;
      row.transfer_bytes = entry.transferSize;
    }
    this.stage(row);
  }
  dispose(): void {
    this.observer?.disconnect();
    this.pending.clear();
  }
}

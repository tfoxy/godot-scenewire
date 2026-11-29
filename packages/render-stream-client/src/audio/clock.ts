export const RENDER_AHEAD_STEP_S = 0.1;
export const OUTPUT_STAMP_FRESH_MS = 40;
export const RENDER_AHEAD_CONFIRM = 2;

/** Detect persistent increases between the render clock and the speaker clock. */
export class RenderAheadMonitor {
  private base: number | undefined;
  private streak = 0;
  reset(): void {
    this.base = undefined;
    this.streak = 0;
  }
  sample(
    currentTime: number,
    nowMs: number,
    stamp: AudioTimestamp,
  ): { renderAheadMs: number; baseMs: number; stepMs: number } | null {
    const { contextTime, performanceTime } = stamp;
    if (
      contextTime === undefined ||
      performanceTime === undefined ||
      (contextTime === 0 && performanceTime === 0) ||
      !Number.isFinite(contextTime) ||
      !Number.isFinite(performanceTime)
    )
      return null;
    const age = nowMs - performanceTime;
    if (age < 0 || age > OUTPUT_STAMP_FRESH_MS) return null;
    const r = currentTime - (contextTime + age / 1000);
    if (this.base === undefined) this.base = r;
    else if (r <= this.base + RENDER_AHEAD_STEP_S) {
      this.base = Math.min(this.base, r);
      this.streak = 0;
    } else if (++this.streak >= RENDER_AHEAD_CONFIRM) {
      const step = {
        renderAheadMs: r * 1000,
        baseMs: this.base * 1000,
        stepMs: (r - this.base) * 1000,
      };
      this.base = r;
      this.streak = 0;
      return step;
    }
    return null;
  }
}

/** Minimum-RTT media clock. Capture µs -> performance ms -> output context seconds. */
export class AudioClockEstimator {
  private offsetMs = 0;
  private bestRttMs = Number.POSITIVE_INFINITY;
  private pending = new Set<number>();
  reset(captureUs: number, receivedMs: number): void {
    this.offsetMs = captureUs / 1000 - receivedMs;
    this.bestRttMs = Number.POSITIVE_INFINITY;
    this.pending.clear();
  }
  request(c: number): void {
    this.pending.add(c);
  }
  reply(c: number, h: number, receivedMs: number): boolean {
    if (!this.pending.delete(c) || receivedMs < c) return false;
    const rtt = receivedMs - c;
    if (rtt < this.bestRttMs) {
      this.bestRttMs = rtt;
      this.offsetMs = h / 1000 - (c + receivedMs) / 2;
    }
    return true;
  }
  contextTime(
    captureUs: number,
    context: Pick<AudioContext, "currentTime" | "getOutputTimestamp">,
    nowMs: number,
  ): number {
    const stamp = context.getOutputTimestamp?.();
    const performanceMs = captureUs / 1000 - this.offsetMs;
    return stamp &&
      typeof stamp.contextTime === "number" &&
      typeof stamp.performanceTime === "number" &&
      (stamp.contextTime !== 0 || stamp.performanceTime !== 0)
      ? stamp.contextTime + (performanceMs - stamp.performanceTime) / 1000
      : context.currentTime + (performanceMs - nowMs) / 1000;
  }
  snapshot(): { offsetMs: number; rttMs: number | null } {
    return {
      offsetMs: this.offsetMs,
      rttMs: Number.isFinite(this.bestRttMs) ? this.bestRttMs : null,
    };
  }
}

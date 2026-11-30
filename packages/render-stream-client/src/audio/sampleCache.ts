export const SAMPLE_CACHE_MAX_BYTES = 32 * 1024 * 1024;

export interface CachedSample {
  readonly key: string;
  readonly buffer: Promise<AudioBuffer>;
  bytes: number;
  refs: number;
  settled: boolean;
  retain: boolean;
}

/** Raw decoded buffers, shared across engines; live registrations pin their entries. */
export class SampleCache {
  private entries?: Map<string, CachedSample>;
  private bytes = 0;

  acquire(
    hash: string,
    sampleRate: number,
    load: () => Promise<AudioBuffer>,
  ): { entry: CachedSample; cached: boolean } {
    const key = `${hash}@${sampleRate}`;
    const hit = this.entries?.get(key);
    if (hit) {
      hit.refs++;
      this.touch(hit);
      return { entry: hit, cached: true };
    }
    const entry: CachedSample = {
      key,
      buffer: Promise.resolve()
        .then(load)
        .then(
          (buffer) => {
            entry.bytes = buffer.length * buffer.numberOfChannels * 4;
            entry.settled = true;
            if (!entry.retain && entry.refs === 0) this.entries!.delete(key);
            else {
              this.bytes += entry.bytes;
              this.evict();
            }
            return buffer;
          },
          (error) => {
            this.entries?.delete(key);
            throw error;
          },
        ),
      bytes: 0,
      refs: 1,
      settled: false,
      retain: true,
    };
    this.entries ??= new Map();
    this.entries.set(key, entry);
    return { entry, cached: false };
  }

  release(entry: CachedSample, retain = true): void {
    if (this.entries?.get(entry.key) !== entry) return;
    // A no-store downgrade limits this buffer to its remaining live registrations.
    if (!retain) entry.retain = false;
    entry.refs--;
    if (!entry.retain && entry.refs === 0 && entry.settled) {
      this.entries.delete(entry.key);
      this.bytes -= entry.bytes;
      return;
    }
    this.touch(entry);
    this.evict();
  }

  private touch(entry: CachedSample): void {
    this.entries!.delete(entry.key);
    this.entries!.set(entry.key, entry);
  }

  private evict(): void {
    if (this.bytes <= SAMPLE_CACHE_MAX_BYTES) return;
    for (const [key, entry] of this.entries!) {
      if (entry.refs !== 0 || !entry.settled) continue;
      this.entries!.delete(key);
      this.bytes -= entry.bytes;
      if (this.bytes <= SAMPLE_CACHE_MAX_BYTES) break;
    }
  }
}

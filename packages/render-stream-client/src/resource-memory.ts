// Checked resource bodies a page keeps for its next receiver. The receiver alone reads and fills
// it, through the symbol-keyed methods: a body goes in under the SHA-256 it was requested by, and
// only after its content was checked against that hash (`fetcher.ts`). The index exports the
// class only, so a page cannot put unchecked bytes in.

/** Whether `hash` is held, without counting as a use. */
export const holds = Symbol("holds");
/** The body kept under `hash`, now the most recently used one. */
export const recall = Symbol("recall");
/** Keeps a checked body under `hash`. */
export const keep = Symbol("keep");
/** Whether a body of this length may be kept at all. */
export const fits = Symbol("fits");
/** Drops the file under `hash`. */
export const forget = Symbol("forget");

/** An LRU of resource files, bounded by their total length. A page makes one and gives it to one
 * receiver after the other (`createRenderStreamClient`'s `resourceMemory`), which then asks the
 * host for none of the files it holds. */
export class ResourceMemory {
  private readonly maxBytes: number;
  /** In use order, the least recently used first. `bytes` notes each body's length, so one that
   * was detached is noticed. */
  private readonly files = new Map<
    string,
    { body: ArrayBuffer; bytes: number }
  >();
  private held = 0;

  constructor(options: { maxBytes: number }) {
    const max = options?.maxBytes;
    if (typeof max !== "number" || !(max >= 0))
      throw new TypeError(
        "render-stream client: maxBytes must be a number of at least 0",
      );
    this.maxBytes = max;
  }

  /** The total length of the files held. */
  get bytes(): number {
    return this.held;
  }

  /** Frees every file. A receiver still running is not affected: it asks the host for what it
   * needs next, and may keep it here again. */
  clear(): void {
    this.files.clear();
    this.held = 0;
  }

  [fits](bytes: number): boolean {
    return bytes <= this.maxBytes;
  }

  /** Agrees with `recall`: a body its owner transferred away is gone. */
  [holds](hash: string): boolean {
    const file = this.files.get(hash);
    if (file === undefined) return false;
    if (file.body.byteLength === file.bytes) return true;
    this[forget](hash);
    return false;
  }

  /** The stored body itself: its reader may copy from it, never change or transfer it. */
  [recall](hash: string): ArrayBuffer | undefined {
    const file = this.files.get(hash);
    if (file === undefined) return undefined;
    if (!this[holds](hash)) return undefined;
    this.files.delete(hash);
    this.files.set(hash, file);
    return file.body;
  }

  [forget](hash: string): void {
    this.held -= this.files.get(hash)?.bytes ?? 0;
    this.files.delete(hash);
  }

  /** Takes `body` over without a copy when it covers its whole buffer; a partial view is copied,
   * so the rest of that buffer is not held. A body over the limit is not kept, and one already
   * held stays (the same hash is the same content). */
  [keep](hash: string, body: Uint8Array): void {
    const bytes = body.byteLength;
    if (!this[fits](bytes) || this[recall](hash) !== undefined) return;
    const whole =
      body.byteOffset === 0 &&
      body.buffer.byteLength === bytes &&
      body.buffer instanceof ArrayBuffer;
    this.files.set(hash, {
      body: whole ? (body.buffer as ArrayBuffer) : body.slice().buffer,
      bytes,
    });
    this.held += bytes;
    for (const [oldest, file] of this.files) {
      if (this.held <= this.maxBytes) break;
      this.files.delete(oldest);
      this.held -= file.bytes;
    }
  }
}

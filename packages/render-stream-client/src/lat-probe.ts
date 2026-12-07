// Opt-in measurement only. Installed wrappers leave the normal loop untouched.
export interface LatMessage {
  seq: number | null;
  ev_ts: number | null;
  t_handler: number;
  t_accept_end: number | null;
  bytes: number;
  applied_in_message: boolean;
  t_apply0: number | null;
  t_apply1: number | null;
}
export interface LatFrame {
  frame: number;
  raf_ts: number;
  t_frame_start: number;
  t_apply0: number | null;
  t_apply1: number | null;
  t_before_draw1: number | null;
  t_draw0: number | null;
  t_draw1: number | null;
  t_task_end: number | null;
  first_cover_ms: number | null;
  first_exec_prep_ms: number | null;
  first_calls: number | null;
  cover_ms: number | null;
  exec_prep_ms: number | null;
  exec_issue_ms: number | null;
  exec_blit_ms: number | null;
  calls: number | null;
  gpu_ms: number | null;
  seqs: number[];
}

/** Absolute timestamps to translate when latency rows cross clock origins. */
export const LAT_TIME_FIELDS = [
  "ev_ts",
  "raf_ts",
  "t_handler",
  "t_accept_end",
  "t_frame_start",
  "t_apply0",
  "t_apply1",
  "t_before_draw1",
  "t_draw0",
  "t_draw1",
  "t_task_end",
] as const satisfies readonly Extract<
  keyof LatMessage | keyof LatFrame,
  `t_${string}` | `${string}_ts`
>[];

export interface LatRows {
  origin: number;
  messages: LatMessage[];
  frames: LatFrame[];
}

export class LatRing<T> {
  private rows: T[] = [];
  private next = 0;
  constructor(private readonly capacity: number) {}
  push(row: T): void {
    this.rows[this.next] = row;
    this.next = (this.next + 1) % this.capacity;
  }
  get count(): number {
    return this.rows.length;
  }
  take(keep?: (row: T) => boolean): T[] {
    const rows =
      this.rows.length < this.capacity
        ? this.rows
        : [...this.rows.slice(this.next), ...this.rows.slice(0, this.next)];
    this.rows = [];
    this.next = 0;
    if (keep) {
      return rows.filter((row) => {
        if (!keep(row)) return true;
        this.push(row);
        return false;
      });
    }
    return rows;
  }
}
export function latProbeEnabled(): boolean {
  try {
    return new URLSearchParams(location.search).get("latProbe") === "1";
  } catch {
    return false;
  }
}
const MARK_RETAIN_FRAMES = 131_072;
export const LAT_MESSAGE_CAPACITY = 8192;
export const LAT_FRAME_CAPACITY = 4096;

export class LatProbe {
  private readonly messages = new LatRing<LatMessage>(LAT_MESSAGE_CAPACITY);
  private readonly frames = new LatRing<LatFrame>(LAT_FRAME_CAPACITY);
  message: LatMessage | null = null;
  frame: LatFrame | null = null;
  private serial = 0;
  private oldestMarkSerial = 1;
  private readonly markRetainFrames: number;
  private gl: WebGL2RenderingContext | null = null;
  private ext: { TIME_ELAPSED_EXT: number; GPU_DISJOINT_EXT: number } | null =
    null;
  private pending: { query: WebGLQuery; row: LatFrame }[] = [];
  private active: WebGLQuery | null = null;
  constructor(
    private readonly now = () => performance.now(),
    options: { markRetainFrames?: number } = {},
  ) {
    this.markRetainFrames = options.markRetainFrames ?? MARK_RETAIN_FRAMES;
    if (typeof window === "undefined") return;
    const g = window as typeof window & {
      __latProbe?: () => LatRows;
      __latProbeInfo?: () => unknown;
    };
    g.__latProbe = () => this.drain();
    g.__latProbeInfo = () => ({
      messages: this.messages.count,
      frames: this.frames.count,
      gpu_timer: this.ext !== null,
    });
  }
  drain(final = false): LatRows {
    this.pollGpu();
    if (final) {
      // No later callback will collect these queries. Keep the rows with an unknown GPU time.
      for (const { query, row } of this.pending) {
        row.gpu_ms = null;
        this.gl?.deleteQuery(query);
      }
      this.pending.length = 0;
    }
    // Keep a row until all of its pending GPU timers can be accounted for.
    const waiting = new Set(this.pending.map(({ row }) => row));
    return {
      origin: performance.timeOrigin,
      messages: this.messages.take(),
      frames: this.frames.take((row) => waiting.has(row)),
    };
  }
  get hasGpuTimer(): boolean {
    return this.ext !== null;
  }
  bindGl(gl: WebGL2RenderingContext | null): void {
    this.gl = gl;
    this.ext = gl?.getExtension("EXT_disjoint_timer_query_webgl2") ?? null;
  }
  beginMessage(data: ArrayBuffer | string, eventTime?: number): void {
    this.message = {
      seq: null,
      ev_ts: eventTime ?? null,
      t_handler: this.now(),
      t_accept_end: null,
      bytes:
        typeof data === "string"
          ? new TextEncoder().encode(data).length
          : data.byteLength,
      applied_in_message: false,
      t_apply0: null,
      t_apply1: null,
    };
  }
  endMessage(): void {
    if (this.message) this.messages.push(this.message);
    this.message = null;
  }
  accept(seq: number | null): void {
    if (this.message) {
      this.message.seq = seq;
      this.message.t_accept_end ??= this.now();
    }
  }
  accepted(): void {
    if (this.message) this.message.t_accept_end = this.now();
  }
  beginFrame(raf?: number): void {
    const t = this.now();
    this.frame = {
      frame: ++this.serial,
      raf_ts: raf ?? t,
      t_frame_start: t,
      t_apply0: null,
      t_apply1: null,
      t_before_draw1: null,
      t_draw0: null,
      t_draw1: null,
      t_task_end: null,
      first_cover_ms: null,
      first_exec_prep_ms: null,
      first_calls: null,
      cover_ms: null,
      exec_prep_ms: null,
      exec_issue_ms: null,
      exec_blit_ms: null,
      calls: null,
      gpu_ms: null,
      seqs: [],
    };
    performance.mark(`lat:f${this.serial}:s`);
    this.pollGpu();
  }
  endFrame(): void {
    const f = this.frame;
    if (!f) return;
    f.t_task_end = this.now();
    performance.mark(`lat:f${f.frame}:e`);
    if (f.t_draw1 !== null) this.frames.push(f);
    // Marks are cheap to add, but a named clear scans the whole buffer.
    // Defer cleanup until the cap bounds memory, then pay for two scans per frame.
    if (f.frame - this.oldestMarkSerial >= this.markRetainFrames) {
      const oldest = this.oldestMarkSerial;
      performance.clearMarks(`lat:f${oldest}:s`);
      performance.clearMarks(`lat:f${oldest}:e`);
      this.oldestMarkSerial++;
    }
    this.frame = null;
  }
  applyStart(): void {
    const row = this.frame ?? this.message;
    if (row) row.t_apply0 ??= this.now();
    if (!this.frame && this.message) this.message.applied_in_message = true;
  }
  applyEnd(): void {
    const row = this.frame ?? this.message;
    if (row) row.t_apply1 = this.now();
  }
  beforeDraw(seqs: number[]): void {
    if (this.frame) {
      this.frame.t_before_draw1 ??= this.now();
      this.frame.seqs.push(...seqs);
    }
  }
  drawStart(): void {
    if (this.frame) this.frame.t_draw0 ??= this.now();
  }
  drawEnd(): void {
    if (this.frame) this.frame.t_draw1 = this.now();
  }
  phases(v: ArrayLike<number>): void {
    const f = this.frame;
    if (!f) return;
    const cover = v[0] ?? 0;
    const prep = v[1] ?? 0;
    const calls = v[4] ?? 0;
    if (f.first_calls === null) {
      f.first_cover_ms = cover;
      f.first_exec_prep_ms = prep;
      f.first_calls = calls;
    }
    f.cover_ms = (f.cover_ms ?? 0) + cover;
    f.exec_prep_ms = (f.exec_prep_ms ?? 0) + prep;
    f.exec_issue_ms = (f.exec_issue_ms ?? 0) + (v[2] ?? 0);
    f.exec_blit_ms = (f.exec_blit_ms ?? 0) + (v[3] ?? 0);
    f.calls = (f.calls ?? 0) + calls;
  }
  readonly gpuStart = (): void => {
    const gl = this.gl,
      ext = this.ext;
    if (
      !gl ||
      !ext ||
      !this.frame ||
      this.active ||
      this.pending.length >= 4096 ||
      gl.isContextLost()
    )
      return;
    const query = gl.createQuery();
    if (!query) return;
    gl.beginQuery(ext.TIME_ELAPSED_EXT, query);
    this.active = query;
  };
  readonly gpuEnd = (): void => {
    if (!this.gl || !this.ext || !this.active || !this.frame) return;
    this.gl.endQuery(this.ext.TIME_ELAPSED_EXT);
    this.pending.push({ query: this.active, row: this.frame });
    this.active = null;
  };
  private pollGpu(): void {
    const gl = this.gl,
      ext = this.ext;
    if (!gl || !ext) return;
    const discard = gl.isContextLost() || gl.getParameter(ext.GPU_DISJOINT_EXT);
    this.pending = this.pending.filter(({ query, row }) => {
      if (discard) {
        row.gpu_ms = null;
        gl.deleteQuery(query);
        return false;
      }
      if (!gl.getQueryParameter(query, gl.QUERY_RESULT_AVAILABLE)) return true;
      const ms = Number(gl.getQueryParameter(query, gl.QUERY_RESULT)) / 1e6;
      row.gpu_ms = (row.gpu_ms ?? 0) + ms;
      gl.deleteQuery(query);
      return false;
    });
  }
}

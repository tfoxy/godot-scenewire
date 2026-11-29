interface GpuTimerResult {
  status: string;
  unit: string;
  summary: {
    n: number;
    mean: number | null;
    p50: number | null;
    p95: number | null;
  };
  disjoint_discarded: number;
  ring_full_discarded: number;
  pending_discarded: number;
  samples: { index: number; seq: number; gpu_us: number }[];
}

function median(values: number[]): number {
  const sorted = [...values].sort((a, b) => a - b);
  const mid = sorted.length >> 1;
  return sorted.length % 2 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2;
}
function percentile(values: number[], p: number): number {
  const sorted = [...values].sort((a, b) => a - b);
  return sorted[Math.ceil(p * sorted.length) - 1];
}

/** Diagnostic only: query results are read on later rAFs, never by waiting on the GPU. */
export class FrameGpuTimer {
  private readonly ext: {
    TIME_ELAPSED_EXT: number;
    GPU_DISJOINT_EXT: number;
  } | null;
  private readonly free: WebGLQuery[] = [];
  private readonly pending: {
    query: WebGLQuery;
    index: number;
    seq: number;
  }[] = [];
  private active: { query: WebGLQuery; index: number; seq: number } | null =
    null;
  readonly samples: { index: number; seq: number; gpu_us: number }[] = [];
  private disjoint = 0;
  private dropped = 0;

  constructor(
    private readonly gl: WebGL2RenderingContext | null,
    private readonly nextFrame: () => Promise<number> = () =>
      new Promise((resolve) => requestAnimationFrame(resolve)),
  ) {
    this.ext = gl?.getExtension("EXT_disjoint_timer_query_webgl2") ?? null;
    if (gl && this.ext) {
      for (let i = 0; i < 8; i++) {
        const q = gl.createQuery();
        if (q) this.free.push(q);
      }
    }
  }

  poll(): void {
    const { gl, ext } = this;
    if (!gl || !ext) return;
    if (gl.getParameter(ext.GPU_DISJOINT_EXT)) {
      this.disjoint += this.pending.length;
      for (const row of this.pending) {
        gl.deleteQuery(row.query);
        const q = gl.createQuery();
        if (q) this.free.push(q);
      }
      this.pending.length = 0;
      return;
    }
    while (this.pending.length) {
      const row = this.pending[0];
      if (!gl.getQueryParameter(row.query, gl.QUERY_RESULT_AVAILABLE)) break;
      this.pending.shift();
      const ns = gl.getQueryParameter(row.query, gl.QUERY_RESULT) as number;
      this.samples.push({ index: row.index, seq: row.seq, gpu_us: ns / 1000 });
      this.free.push(row.query);
    }
  }

  begin(index: number, seq: number): void {
    const query = this.free.pop();
    if (!this.gl || !this.ext || !query) {
      if (this.ext) this.dropped++;
      return;
    }
    this.active = { query, index, seq };
    this.gl.beginQuery(this.ext.TIME_ELAPSED_EXT, query);
  }

  end(): void {
    if (!this.active || !this.gl || !this.ext) return;
    this.gl.endQuery(this.ext.TIME_ELAPSED_EXT);
    this.pending.push(this.active);
    this.active = null;
  }

  async finish(): Promise<GpuTimerResult> {
    // Bounded asynchronous drain; a lost context cannot stall evidence forever.
    for (let i = 0; this.pending.length && i < 120; i++) {
      await this.nextFrame();
      this.poll();
    }
    const values = this.samples.map((s) => s.gpu_us);
    const result = {
      status:
        this.ext && this.gl && !this.gl.isContextLost()
          ? "available"
          : "unavailable",
      unit: "us",
      summary: {
        n: values.length,
        mean: values.length
          ? values.reduce((a, b) => a + b, 0) / values.length
          : null,
        p50: values.length ? median(values) : null,
        p95: values.length ? percentile(values, 0.95) : null,
      },
      disjoint_discarded: this.disjoint,
      ring_full_discarded: this.dropped,
      pending_discarded: this.pending.length,
      samples: this.samples,
    };
    for (const query of this.free) this.gl?.deleteQuery(query);
    for (const row of this.pending) this.gl?.deleteQuery(row.query);
    this.free.length = this.pending.length = 0;
    return result;
  }
}

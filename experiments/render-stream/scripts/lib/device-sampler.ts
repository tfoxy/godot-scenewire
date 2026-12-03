// Gate 7 device sampler. Everything goes through
// perf-harness's `Adb` (packages/browser-harness/src/device.ts), so a fake `adb` binary drives it in
// self-test-device-harness.ts exactly as the phone does:
//   - `sampleConditions` every 30 s (thermal status and hottest sensor, battery % and temperature);
//   - the CPU frequency caps where readable unrooted (`scaling_max_freq` / `scaling_cur_freq` of
//     each cluster's probe CPU against `cpuinfo_max_freq`): a cap below the hardware maximum is
//     `derated`, report-only (a MediaTek governor can cap clocks while Thermal Status stays 0);
//   - `dumpsys meminfo <pid>` TOTAL PSS of the given processes at 0.2 Hz;
//   - `dumpsys gfxinfo <package>` "Total GPU memory usage" (as `gpu.device.gpuMemoryBytes` is read);
//   - VS5b (`foregroundMs`): `dumpsys activity activities`' topResumedActivity, so an arm whose
//     browser was not in front can be voided.

import {
  type Adb,
  type DeviceConditions,
  parseGpuMemoryBytes,
  sampleConditions,
} from "../../../../packages/browser-harness/src/device";

export interface CpuCluster {
  name: string;
  probe_cpu: number;
  cpuinfo_max_khz: number;
}

export interface CpuFreqSample {
  cpu: number;
  cluster: string;
  cpuinfo_max_khz: number | null;
  scaling_max_khz: number | null;
  scaling_cur_khz: number | null;
  /** null when the caps are unreadable. */
  derated: boolean | null;
  errors: string[];
}

/** `key=value` lines of `cpuN/<file>=<value or error>`; values that are not integers are errors. */
export function parseCpuFreqLines(
  text: string,
  clusters: readonly CpuCluster[],
): CpuFreqSample[] {
  const values = new Map<string, string>();
  for (const line of text.split(/\r?\n/)) {
    const m = /^cpu(\d+)\/(\w+)=(.*)$/.exec(line.trim());
    if (m) values.set(`${m[1]}/${m[2]}`, m[3].trim());
  }
  return clusters.map((cluster) => {
    const errors: string[] = [];
    const read = (file: string): number | null => {
      const raw = values.get(`${cluster.probe_cpu}/${file}`);
      if (raw === undefined) {
        errors.push(`${file}: no output`);
        return null;
      }
      if (!/^\d+$/.test(raw)) {
        errors.push(`${file}: ${raw}`);
        return null;
      }
      return Number(raw);
    };
    const cpuinfoMax = read("cpuinfo_max_freq");
    const scalingMax = read("scaling_max_freq");
    const scalingCur = read("scaling_cur_freq");
    const hwMax = cpuinfoMax ?? cluster.cpuinfo_max_khz;
    return {
      cpu: cluster.probe_cpu,
      cluster: cluster.name,
      cpuinfo_max_khz: cpuinfoMax,
      scaling_max_khz: scalingMax,
      scaling_cur_khz: scalingCur,
      derated: scalingMax === null ? null : scalingMax < hwMax,
      errors,
    };
  });
}

export function cpuFreqCommand(clusters: readonly CpuCluster[]): string {
  return clusters
    .flatMap((c) =>
      ["cpuinfo_max_freq", "scaling_max_freq", "scaling_cur_freq"].map(
        (f) =>
          `echo "cpu${c.probe_cpu}/${f}=$(cat /sys/devices/system/cpu/cpu${c.probe_cpu}/cpufreq/${f} 2>&1)"`,
      ),
    )
    .join("; ");
}

export async function readCpuFreqs(
  adb: Adb,
  clusters: readonly CpuCluster[],
): Promise<CpuFreqSample[]> {
  const text = await adb.shell(cpuFreqCommand(clusters)).catch(() => "");
  return parseCpuFreqLines(text, clusters);
}

export interface MeminfoSample {
  pid: number;
  process: string | null;
  pss_kb: number | null;
  error: string | null;
  /** VS5b: the graphics rows of the same dump (PSS kB; null when the row is absent), and the raw
   * matched lines. On Mali, WebGL textures sit in the GPU process as graphics memory. */
  graphics?: MeminfoGraphics;
}

export interface MeminfoGraphics {
  graphics_kb: number | null;
  gl_mtrack_kb: number | null;
  egl_mtrack_kb: number | null;
  gfx_dev_kb: number | null;
  lines: string[];
}

/** `dumpsys meminfo <pid>`'s graphics rows: the table's `Gfx dev`, `EGL mtrack`, `GL mtrack` (their
 * first column, Pss Total) and the App Summary's `Graphics:`. */
export function parseMeminfoGraphics(text: string): MeminfoGraphics {
  const lines: string[] = [];
  const row = (re: RegExp): number | null => {
    const m = re.exec(text);
    if (!m) return null;
    lines.push(m[0].trim());
    return Number(m[1]);
  };
  return {
    graphics_kb: row(/^\s*Graphics:\s+(\d+).*$/m),
    gl_mtrack_kb: row(/^\s*GL mtrack\s+(\d+).*$/m),
    egl_mtrack_kb: row(/^\s*EGL mtrack\s+(\d+).*$/m),
    gfx_dev_kb: row(/^\s*Gfx dev\s+(\d+).*$/m),
    lines,
  };
}

/** `dumpsys meminfo <pid>`: the `** MEMINFO in pid N [name] **` header and `TOTAL PSS:`. */
export function parseMeminfoPss(text: string, pid: number): MeminfoSample {
  const header = /\*\* MEMINFO in pid (\d+) \[([^\]]*)\]/.exec(text);
  const pss =
    /TOTAL PSS:\s*(\d+)/.exec(text) ?? /^\s*TOTAL\s+(\d+)/m.exec(text);
  if (!header || !pss)
    return {
      pid,
      process: header?.[2] ?? null,
      pss_kb: null,
      error: (text.trim().split("\n")[0] ?? "").slice(0, 200) || "no output",
    };
  const graphics = parseMeminfoGraphics(text);
  return {
    pid: Number(header[1]),
    process: header[2],
    pss_kb: Number(pss[1]),
    error: null,
    ...(graphics.lines.length > 0 ? { graphics } : {}),
  };
}

export async function readMeminfoPss(
  adb: Adb,
  pid: number,
): Promise<MeminfoSample> {
  const text = await adb
    .shell(`dumpsys meminfo ${pid}`)
    .catch((e: Error) => e.message);
  return parseMeminfoPss(text, pid);
}

export async function readGpuMemoryBytes(
  adb: Adb,
  pkg: string,
): Promise<number | null> {
  const text = await adb.shell(`dumpsys gfxinfo ${pkg}`).catch(() => "");
  return parseGpuMemoryBytes(text);
}

/** VS5b: one topResumedActivity sample; `package` null when the line is absent or unparsable. */
export type ForegroundFormat =
  | "topResumedActivity"
  | "mResumedActivity"
  | "ResumedActivity";

export interface ForegroundSample {
  t_ms: number;
  end_ms: number;
  /** null: no resumed-activity line, or one that names no package (unknown, never a void). */
  package: string | null;
  /** `package` is the browser under test. */
  browser: boolean;
  /** The raw matched line, so a summary can be re-derived. */
  line: string | null;
  format: ForegroundFormat | null;
}

/** The foreground package from `dumpsys activity activities`: the first line of the first format
 * present, in this order: `topResumedActivity=ActivityRecord{...}` (Android 10+ on most builds),
 * `mResumedActivity: ActivityRecord{...}` and `ResumedActivity: ActivityRecord{...}` (the moto g31,
 * whose dump has no topResumedActivity line). The package is the record's `<package>/<activity>`. */
export function parseTopResumedActivity(text: string): {
  package: string | null;
  line: string | null;
  format: ForegroundFormat | null;
} {
  const lines = text.split("\n");
  const formats: [ForegroundFormat, RegExp][] = [
    ["topResumedActivity", /topResumedActivity=/],
    ["mResumedActivity", /mResumedActivity:/],
    ["ResumedActivity", /(^|\s)ResumedActivity:/],
  ];
  for (const [format, re] of formats) {
    const line = lines.find((l) => re.test(l));
    if (line === undefined) continue;
    const m =
      /ActivityRecord\{\S+ u\d+ ([A-Za-z0-9_.]+)\//.exec(line) ??
      /\s([A-Za-z0-9_.]+)\/[A-Za-z0-9_.$]+/.exec(line);
    return { package: m ? m[1] : null, line: line.trim(), format };
  }
  return { package: null, line: null, format: null };
}

export async function readForeground(
  adb: Adb,
  pkg: string,
  t_ms: number,
): Promise<ForegroundSample> {
  const started = Date.now();
  const text = await adb
    .shell(
      "dumpsys activity activities | grep -E 'topResumedActivity|ResumedActivity'",
    )
    .catch(() => "");
  const top = parseTopResumedActivity(text);
  return {
    t_ms,
    end_ms: t_ms + Date.now() - started,
    package: top.package,
    browser: top.package === pkg,
    line: top.line,
    format: top.format,
  };
}

/** Poll t_ms/end_ms bound the adb command(s), relative to started_at on the host clock. */
export interface SamplerTimeline {
  schema: "render-stream-gate7-device-samples/1";
  started_at: string;
  conditions: ({ t_ms: number; end_ms: number } & DeviceConditions)[];
  cpu_freq: { t_ms: number; end_ms: number; samples: CpuFreqSample[] }[];
  meminfo: { t_ms: number; end_ms: number; samples: MeminfoSample[] }[];
  gpu_memory: { t_ms: number; end_ms: number; bytes: number | null }[];
  /** G7o2: [`DeviceSampler.mark`]'s samples, around every page of a bench. */
  page_marks: {
    t_ms: number;
    end_ms: number;
    label: string;
    conditions: DeviceConditions;
    cpu_freq: CpuFreqSample[];
  }[];
  derated: boolean;
  /** VS5b: present only when `foregroundMs` is set. */
  foreground?: ForegroundSample[];
}

export interface DeviceSamplerOptions {
  chromePackage: string;
  clusters: readonly CpuCluster[] | null;
  /** The renderer and GPU process PIDs (CDP `SystemInfo.getProcessInfo` where the phone answers it,
   * else `pidof`); re-read each memory sample. */
  pids: () => Promise<number[]> | number[];
  conditionsMs?: number;
  memoryMs?: number;
  /** VS5b: one more memory sample in `stop()`, so PSS has a before and an after. */
  closingMemory?: boolean;
  /** VS5b: sample the foreground activity at start, at this period and in `stop()`. */
  foregroundMs?: number;
}

/** Samples on its own timers until `stop()`; one in-flight adb call per stream, never overlapping. */
export class DeviceSampler {
  private readonly t0 = Date.now();
  private readonly timeline: SamplerTimeline = {
    schema: "render-stream-gate7-device-samples/1",
    started_at: new Date(this.t0).toISOString(),
    conditions: [],
    cpu_freq: [],
    meminfo: [],
    gpu_memory: [],
    page_marks: [],
    derated: false,
  };
  private timers: ReturnType<typeof setInterval>[] = [];
  private inflight = new Set<Promise<void>>();

  constructor(
    private readonly adb: Adb,
    private readonly options: DeviceSamplerOptions,
  ) {}

  private track(work: () => Promise<void>): void {
    const p = work()
      .catch(() => {})
      .finally(() => this.inflight.delete(p));
    this.inflight.add(p);
  }

  async sampleSlow(): Promise<void> {
    let t = Date.now() - this.t0;
    this.timeline.conditions.push({
      t_ms: t,
      ...(await sampleConditions(this.adb)),
      end_ms: Date.now() - this.t0,
    });
    if (this.options.clusters) {
      t = Date.now() - this.t0;
      const samples = await readCpuFreqs(this.adb, this.options.clusters);
      if (samples.some((s) => s.derated)) this.timeline.derated = true;
      this.timeline.cpu_freq.push({
        t_ms: t,
        end_ms: Date.now() - this.t0,
        samples,
      });
    }
    t = Date.now() - this.t0;
    this.timeline.gpu_memory.push({
      t_ms: t,
      bytes: await readGpuMemoryBytes(this.adb, this.options.chromePackage),
      end_ms: Date.now() - this.t0,
    });
  }

  /** G7o2: one cpufreq and conditions sample tagged with a page label, taken between pages (the
   * per-repeat sample: `before` as a page opens, `after` once it closed). */
  async mark(label: string): Promise<void> {
    const t = Date.now() - this.t0;
    const mark: SamplerTimeline["page_marks"][number] = {
      t_ms: t,
      label,
      conditions: await sampleConditions(this.adb),
      cpu_freq: this.options.clusters
        ? await readCpuFreqs(this.adb, this.options.clusters)
        : [],
      end_ms: Date.now() - this.t0,
    };
    if (mark.cpu_freq.some((s) => s.derated)) this.timeline.derated = true;
    this.timeline.page_marks.push(mark);
  }

  async sampleMemory(): Promise<void> {
    const t = Date.now() - this.t0;
    const pids = await this.options.pids();
    const samples: MeminfoSample[] = [];
    for (const pid of pids) samples.push(await readMeminfoPss(this.adb, pid));
    this.timeline.meminfo.push({
      t_ms: t,
      end_ms: Date.now() - this.t0,
      samples,
    });
  }

  async sampleForeground(): Promise<void> {
    const sample = await readForeground(
      this.adb,
      this.options.chromePackage,
      Date.now() - this.t0,
    );
    if (!this.timeline.foreground) this.timeline.foreground = [];
    this.timeline.foreground.push(sample);
  }

  start(): void {
    this.track(() => this.sampleSlow());
    this.track(() => this.sampleMemory());
    const fgMs = this.options.foregroundMs;
    if (fgMs !== undefined) {
      this.timeline.foreground = [];
      this.track(() => this.sampleForeground());
      let fgBusy = false;
      this.timers.push(
        setInterval(() => {
          if (fgBusy) return;
          fgBusy = true;
          this.track(() =>
            this.sampleForeground().finally(() => (fgBusy = false)),
          );
        }, fgMs),
      );
    }
    let slowBusy = false;
    let memBusy = false;
    this.timers.push(
      setInterval(() => {
        if (slowBusy) return;
        slowBusy = true;
        this.track(() => this.sampleSlow().finally(() => (slowBusy = false)));
      }, this.options.conditionsMs ?? 30_000),
      setInterval(() => {
        if (memBusy) return;
        memBusy = true;
        this.track(() => this.sampleMemory().finally(() => (memBusy = false)));
      }, this.options.memoryMs ?? 5_000),
    );
  }

  async stop(): Promise<SamplerTimeline> {
    for (const t of this.timers) clearInterval(t);
    this.timers = [];
    await Promise.all([...this.inflight]);
    // One closing sample, so a short repeat still has a before and an after.
    await this.sampleSlow().catch(() => {});
    if (this.options.closingMemory) await this.sampleMemory().catch(() => {});
    if (this.options.foregroundMs !== undefined)
      await this.sampleForeground().catch(() => {});
    return this.timeline;
  }
}

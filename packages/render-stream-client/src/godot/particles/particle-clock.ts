// Godot 4.5 GLES3 particle clock (particles_storage.cpp): shared by particle
// process implementations. All phase arithmetic stays in Number precision.
import type { ParticleFrameValues } from "../shaders/particle-shader";

export const IDENTITY: readonly number[] = [1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0];

/** The emitter's RenderingServer state (`particles_set_*`). */
export interface ParticleClockConfig {
  /** `particles_set_emitting` at creation (later changes go through `setEmitting`). */
  emitting: boolean;
  amount: number;
  amountRatio: number;
  lifetime: number;
  oneShot: boolean;
  preProcessTime: number;
  explosiveness: number;
  randomness: number;
  speedScale: number;
  /** 0: one process step per frame of the frame's delta. */
  fixedFps: number;
  fractionalDelta: boolean;
  localCoords: boolean;
  interpToEnd: number;
  /** `Transform3D` in memory order: `basis.rows[0..2]` (xyz each), then the origin. */
  emissionTransform: readonly number[];
  emitterVelocity: readonly number[];
  seed: number;
}

/** Evidence of what one emitter did (counters since it was made). */
export interface GodotGpuStats {
  /** `_particles_process` calls (fixed steps, pre-process and request steps included). */
  steps: number;
  restarts: number;
  processRequests: number;
  /** Shader particle-passes still planned for this burst; null while planning or on the
   * full fallback path, zero when settled. Clock-only planning also obeys the yield budget. */
  burstParticlePassesRemaining: number | null;
}

export interface ParticleBurst {
  stage: "pre" | "request";
  todo: number;
  ft: number;
  frameDelta: number;
}

export interface ParticleClockHooks<Config extends ParticleClockConfig> {
  /** Called once per simulated pass. Frame storage is reused by the clock; copy
   * it if you need to retain values after the next step. */
  step(frame: ParticleFrameValues): void;
  configure?(next: Config, previous: Config): void;
  /** Optional material-specific burst driver. Returns true when it handled
   * the burst (possibly yielding before completion). */
  burst?(burst: ParticleBurst, yieldNow?: () => boolean): boolean;
}

export class ParticleClock<
  Config extends ParticleClockConfig = ParticleClockConfig,
> {
  emitting = false;
  phase = 0;
  cycle = 0;
  clear = true;
  private inactive = true;
  private inactiveTime = 0;
  frameRemainder = 0;
  private restartRequest = false;
  private requestTime = 0;
  /** The shader's `TIME` (the renderer's total time) during this frame's process steps. */
  private time = 0;
  /** The burst in progress: its stage (`pre_process_time`, or a process request), the passes'
   * time left and step, and the delta of the `update` that started it (its main step follows
   * the preprocess). */
  private burst: ParticleBurst | null = null;
  /** The calls made while a burst settles, replayed in order once it is done. */
  private replaying = false;
  private queued: (
    | { op: "update"; frameDelta: number; time: number | undefined }
    | {
        op: "slices";
        next: number;
        n: number;
        sliceDelta: number;
        startTime: number;
        endTime: number;
      }
    | { op: "configure"; config: Config }
    | { op: "emitting"; on: boolean }
    | { op: "restart" }
    | { op: "request"; time: number }
  )[] = [];
  /** The current `update` call's yield predicate. */
  private yieldNow: (() => boolean) | undefined = undefined;
  readonly stats: GodotGpuStats = {
    steps: 0,
    restarts: 0,
    processRequests: 0,
    burstParticlePassesRemaining: 0,
  };

  private readonly frame: ParticleFrameValues;

  constructor(
    public config: Config,
    private readonly hooks: ParticleClockHooks<Config>,
  ) {
    this.emitting = config.emitting;
    this.frame = {
      emitting: this.emitting,
      cycle: 0,
      system_phase: 0,
      prev_system_phase: 0,
      explosiveness: config.explosiveness,
      randomness: config.randomness,
      time: 0,
      delta: 0,
      amount_ratio: config.amountRatio,
      random_seed: config.seed >>> 0,
      emission_transform: config.localCoords
        ? IDENTITY
        : config.emissionTransform,
      emitter_velocity: config.emitterVelocity,
      interp_to_end: config.interpToEnd,
      lifetime: config.lifetime > 0 ? config.lifetime : 1,
      clear: true,
      total_particles: Math.max(0, Math.floor(config.amount)),
      use_fractional_delta: config.fractionalDelta,
    };
  }

  /** Apply configuration in call order. Amount changes clear the particle buffer.
   * Emitting changes go through setEmitting, including after one-shot expiry. */
  configure(config: Config): void {
    if (this.burst !== null || (!this.replaying && this.queued.length > 0)) {
      this.queued.push({ op: "configure", config });
      return;
    }
    if (config.amount !== this.config.amount) {
      this.phase = 0;
      this.clear = true;
    }
    this.hooks.configure?.(config, this.config);
    this.config = config;
  }

  setEmitting(on: boolean): void {
    if (this.burst !== null || (!this.replaying && this.queued.length > 0)) {
      this.queued.push({ op: "emitting", on });
      return;
    }
    this.emitting = on;
  }

  /** `particles_restart`. */
  restart(): void {
    if (this.burst !== null || (!this.replaying && this.queued.length > 0)) {
      this.queued.push({ op: "restart" });
      return;
    }
    this.restartRequest = true;
    this.stats.restarts++;
  }

  /** `particles_request_process_time`. */
  requestProcess(time: number): void {
    if (this.burst !== null || (!this.replaying && this.queued.length > 0)) {
      this.queued.push({ op: "request", time });
      return;
    }
    this.requestTime = time;
    this.stats.processRequests++;
  }

  /** A burst is in progress (see the class note): its particles are not to be drawn. */
  get settling(): boolean {
    return this.burst !== null || this.queued.length > 0;
  }

  get shaderTime(): number {
    return this.time;
  }

  /** gl_compatibility's `particles_is_inactive`: nothing is drawn. */
  get isInactive(): boolean {
    return !this.emitting && this.inactive;
  }

  /** `update_particles` for this emitter, given the renderer's frame delta (seconds) and its
   * total time (the shader's `TIME`; turbulence reads it), by default advanced by the delta.
   * `yieldNow` (see the class note) may stop planning or shading at a work-unit boundary; without it a burst runs
   * to its end in this call. */
  update(frameDelta: number, time?: number, yieldNow?: () => boolean): void {
    const replayOnly = this.burst === null && this.queued.length > 0;
    this.yieldNow = yieldNow;
    if (this.settling) {
      this.queued.push({ op: "update", frameDelta, time });
      if (this.burst !== null) this.resumeBurst();
    } else this.runUpdate(frameDelta, time ?? this.time + frameDelta);
    this.replay(replayOnly);
  }

  /** Catch up one apply. Ordinary slices run together, while bursts and replay share the deadline. */
  updateSlices(
    n: number,
    sliceDelta: number,
    startTime: number,
    endTime: number,
    yieldNow?: () => boolean,
  ): void {
    const settling = this.settling;
    const replayOnly = settling && this.burst === null;
    this.yieldNow = yieldNow;
    let next = 1;
    if (!settling) {
      while (next <= n && this.burst === null) {
        this.runSlice(next, n, sliceDelta, startTime, endTime);
        next++;
      }
    }
    if (next <= n)
      this.queued.push({
        op: "slices",
        next,
        n,
        sliceDelta,
        startTime,
        endTime,
      });
    if (settling && this.burst !== null) this.resumeBurst();
    this.replay(replayOnly);
  }

  private runSlice(
    i: number,
    n: number,
    sliceDelta: number,
    startTime: number,
    endTime: number,
  ): void {
    this.runUpdate(sliceDelta, i === n ? endTime : startTime + i * sliceDelta);
  }

  /** Continue a burst in progress with no new step (no time passed: a frame with no update to
   * give), then replay what was queued once it is done. Nothing happens unless `settling`. */
  advance(yieldNow?: () => boolean): void {
    if (!this.settling) return;
    const replayOnly = this.burst === null;
    this.yieldNow = yieldNow;
    if (this.burst !== null) this.resumeBurst();
    this.replay(replayOnly);
  }

  /** The calls made while settling, in order, once the burst is done (one may start another). */
  private replay(allowOne = false): void {
    while (this.burst === null && this.queued.length > 0) {
      if (!allowOne && this.yieldNow?.() === true) break;
      allowOne = false;
      const q = this.queued[0];
      if (q.op === "slices") {
        this.runSlice(q.next, q.n, q.sliceDelta, q.startTime, q.endTime);
        q.next++;
        if (q.next > q.n) this.queued.shift();
        continue;
      }
      this.queued.shift();
      this.replaying = true;
      try {
        if (q.op === "update")
          this.runUpdate(q.frameDelta, q.time ?? this.time + q.frameDelta);
        else if (q.op === "configure") this.configure(q.config);
        else if (q.op === "emitting") this.setEmitting(q.on);
        else if (q.op === "restart") this.restart();
        else this.requestProcess(q.time);
      } finally {
        this.replaying = false;
      }
    }
    this.yieldNow = undefined;
  }

  private runUpdate(frameDelta: number, time: number): void {
    const c = this.config;
    this.time = time;
    if (this.restartRequest) {
      this.phase = 0;
      this.clear = true;
      this.restartRequest = false;
    }
    if (this.inactive && !this.emitting) return;
    if (this.emitting) {
      if (this.inactive) {
        this.phase = 0;
        this.clear = true;
      }
      this.inactive = false;
      this.inactiveTime = 0;
    } else {
      this.inactiveTime += c.speedScale * frameDelta;
      if (this.inactiveTime > c.lifetime * 1.2) {
        this.inactive = true;
        return;
      }
    }
    const fixed = c.fixedFps > 0 ? c.fixedFps : 0;
    if (this.clear && c.preProcessTime > 0) {
      this.stats.burstParticlePassesRemaining = null;
      this.burst = {
        stage: "pre",
        todo: c.preProcessTime,
        ft: 1 / (fixed > 0 ? fixed : 30),
        frameDelta,
      };
      this.resumeBurst();
      return;
    }
    this.mainStep(frameDelta);
  }

  /** The frame's own step after any preprocess, then a requested process burst. */
  private mainStep(frameDelta: number): void {
    const c = this.config;
    this.prepareFrame();
    const fixed = c.fixedFps > 0 ? c.fixedFps : 0;
    const timeScale = Math.max(c.speedScale, 0);
    if (fixed > 0) {
      const ft = 1 / fixed;
      let delta = frameDelta;
      if (delta > 0.1) delta = 0.1;
      else if (delta <= 0) delta = 0.001;
      let todo = this.frameRemainder + delta * timeScale;
      while (todo >= ft) {
        this.process(ft);
        todo -= ft;
      }
      this.frameRemainder = todo;
    } else {
      this.process(frameDelta * timeScale);
    }
    if (this.requestTime > 0) {
      this.stats.burstParticlePassesRemaining = null;
      this.burst = {
        stage: "request",
        todo: this.requestTime,
        ft: 1 / (fixed > 0 ? fixed : 30),
        frameDelta,
      };
      this.resumeBurst();
    }
  }

  /** The burst's passes (`while (todo >= 0)`), until it ends or `yieldNow` stops it (never
   * before this call's first pass). */
  private resumeBurst(): void {
    const b = this.burst as NonNullable<typeof this.burst>;
    this.prepareFrame();
    if (!this.hooks.burst?.(b, this.yieldNow)) {
      let passes = 0;
      while (b.todo >= 0) {
        if (passes > 0 && this.yieldNow?.() === true) return;
        this.beginStep(b.ft);
        this.finishBurstStep(b);
        passes++;
      }
    }
    if (b.todo >= 0) return;
    this.stats.burstParticlePassesRemaining = 0;
    this.burst = null;
    if (b.stage === "pre") this.mainStep(b.frameDelta);
    else this.requestTime = 0;
  }

  /** The emitter-only part of `_particles_process`, shared by full and clock-only passes. */
  private processClock(delta: number): number {
    const c = this.config;
    const lifetime = c.lifetime > 0 ? c.lifetime : 1;
    const newPhase = (this.phase + delta / lifetime) % 1;
    if (this.clear) this.cycle = 0;
    else if (newPhase < this.phase) {
      if (c.oneShot) this.emitting = false;
      this.cycle++;
    }
    const prevPhase = this.phase;
    this.phase = newPhase;
    return prevPhase;
  }

  /** Save the clock position for a speculative material planning sweep.
   * The driver must restore it before starting real passes. */
  saveProgress(): () => void {
    const { phase, cycle, clear, emitting } = this;
    const steps = this.stats.steps;
    return () => {
      this.phase = phase;
      this.cycle = cycle;
      this.clear = clear;
      this.emitting = emitting;
      this.stats.steps = steps;
    };
  }

  /** Advance the phase for a planning pass without invoking the material. */
  previewStep(delta: number): number {
    return this.processClock(delta);
  }

  /** Values held constant for a frame's steps or one resumed burst chunk.
   * Queued configuration changes take effect before the next replayed update. */
  private prepareFrame(): void {
    const c = this.config;
    const f = this.frame;
    f.explosiveness = c.explosiveness;
    f.randomness = c.randomness;
    f.time = this.time;
    f.amount_ratio = c.amountRatio;
    f.random_seed = c.seed >>> 0;
    f.emission_transform = c.localCoords ? IDENTITY : c.emissionTransform;
    f.emitter_velocity = c.emitterVelocity;
    f.interp_to_end = c.interpToEnd;
    f.lifetime = c.lifetime > 0 ? c.lifetime : 1;
    f.total_particles = Math.max(0, Math.floor(c.amount));
    f.use_fractional_delta = c.fractionalDelta;
  }

  /** Begin a real pass and invoke its material callback once. A burst driver
   * can finish the pass over multiple yields before advancing the clock again. */
  beginStep(delta: number): void {
    this.stats.steps++;
    const previous = this.processClock(delta);
    const f = this.frame;
    f.emitting = this.emitting;
    f.cycle = this.cycle;
    f.system_phase = this.phase;
    f.prev_system_phase = previous;
    f.delta = delta;
    f.clear = this.clear;
    this.hooks.step(f);
  }

  finishStep(): void {
    this.clear = false;
  }

  finishBurstStep(burst: ParticleBurst): void {
    this.finishStep();
    burst.todo -= burst.ft;
  }

  private process(delta: number): void {
    this.beginStep(delta);
    this.finishStep();
  }
}

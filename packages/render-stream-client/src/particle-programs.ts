import { staticOneShotExpired, staticWarmSeconds } from "./godot/particles";
import { affineInverse } from "./godot/particles/godot-gpu";
import {
  IDENTITY,
  ParticleClock,
  type ParticleClockConfig,
} from "./godot/particles/particle-clock";
import {
  PARTICLE_COPY_FEEDBACK_OUTPUTS,
  PARTICLE_COPY_VERTEX_GLSL,
  type ParticleFrameValues,
  type TranspiledParticleShader,
  transpileGodotParticleShader,
} from "./godot/shaders/particle-shader";
import type {
  ParticlesEvidence,
  ParticlesHost,
  WireEmitter,
  WireMaterial,
} from "./particles";

export interface ProgramHost {
  particles_begin?(id: number, json: string): string;
  particles_status?(id: number): string;
  particles_free_program?(id: number): void;
  particles_free_state?(id: number): void;
  particles_pending?(): boolean;
  particles_retain_texture?(id: number, binding: number, texture: number): void;
  particles_release_texture?(id: number, binding: number): void;
  particles_queue?(
    id: number,
    steps: number,
    visible: boolean,
    json: string,
  ): void;
  particles_request_linear?(hash: string): boolean;
  particles_texture?(id: number, hash: string, linear: boolean): boolean;
  particles_free_texture?(hash: string): void;
}
export interface ProgramMaterial {
  shader: string;
  hash: string | null;
  code: string | null;
  withheld: boolean;
  linear: boolean;
  forms?: Record<string, "transform2d" | "packed_color_array">;
  textures: Record<string, { id: number; hash?: string }>;
}
type Material = WireMaterial & { program: ProgramMaterial };
type Values = Record<string, readonly number[]>;
type Sampler = { id: number; bits: number; hash?: string };
interface Program {
  id: number;
  shader?: TranspiledParticleShader;
  ready: boolean;
  failed: boolean;
}
interface Config extends ParticleClockConfig {
  binding: number;
  uniforms: Values;
  samplers: Record<string, Sampler>;
  interpolate: boolean;
  lifetimeOrder: boolean;
  align: number;
}
interface Emitter {
  wire: WireEmitter;
  material: Material;
  program: Program;
  clock?: ParticleClock<Config>;
  initialRequest?: number;
  // Setters queue behind a burst. Its remaining batches still sample the
  // previous material, including any intermediate queued configurations.
  binding: number;
  retained?: Map<number, ProgramMaterial>;
  queued?: boolean;
  rewarm?: boolean;
  groups: { config: Config; steps: Values[] }[];
  copy?: string;
  visible: boolean;
  fresh: boolean;
  frozen: boolean;
  expired: boolean;
  turn: boolean;
}
function matrix(t: ArrayLike<number>) {
  return [
    t[0],
    t[3],
    t[6],
    0,
    t[1],
    t[4],
    t[7],
    0,
    t[2],
    t[5],
    t[8],
    0,
    t[9],
    t[10],
    t[11],
    1,
  ];
}
function frameValues(f: ParticleFrameValues): Values {
  const values: Values = {};
  for (const [name, value] of Object.entries(f))
    values[name] =
      name === "emission_transform"
        ? matrix(value)
        : Array.isArray(value)
          ? value
          : [Number(value)];
  return values;
}
const defaults = {
  white: 0,
  black: 0xfffffffe,
  transparent: 0xfffffffd,
  normal: 0xfffffffc,
  anisotropy: 0xfffffffb,
};
function configure(e: Emitter, staticParticles: boolean): Config {
  const w = e.wire,
    f = w.f!,
    m = e.material;
  const uniforms: Values = {},
    samplers: Record<string, Sampler> = {};
  const shader = e.program.shader!;
  for (const u of shader.uniforms) {
    const value = Object.hasOwn(m.uniforms, u.name)
      ? m.uniforms[u.name]
      : undefined;
    const values =
      value === undefined
        ? u.unset
        : typeof value === "number"
          ? [value]
          : value;
    const form = value === undefined ? undefined : m.program.forms?.[u.name];
    const basis = form === "transform2d" && u.type === "mat2" && !u.arrayLength;
    const rgb = form === "packed_color_array" && u.type === "vec3";
    uniforms[u.glslName ?? u.name] = Array.from(
      { length: u.components * (u.arrayLength ?? 1) },
      (_, i) => {
        if (
          typeof value === "number" &&
          !u.arrayLength &&
          /^bvec[234]$/.test(u.type)
        )
          return (value >>> i) & 1;
        // Skip the homogeneous row of a Transform2D or each colour's alpha.
        const index = basis
          ? i + Math.floor(i / 2)
          : rgb
            ? i + Math.floor(i / 3)
            : i;
        const v = values[index] ?? 0;
        if (
          value === undefined &&
          m.program.linear &&
          u.sourceColor &&
          i % u.components < 3
        )
          return v < 0.04045 ? v / 12.92 : ((v + 0.055) / 1.055) ** 2.4;
        return v;
      },
    );
  }
  for (const s of shader.samplers) {
    const texture = Object.hasOwn(m.program.textures, s.name)
      ? m.program.textures[s.name]
      : undefined;
    samplers[s.glslName ?? s.name] = {
      ...texture,
      id: texture?.id ?? defaults[s.default],
      bits: (s.filter === "nearest" ? 0 : 1) | (s.repeat === false ? 0 : 2),
    };
  }
  return {
    binding: e.binding,
    emitting: w.emitting,
    amount: w.amount,
    amountRatio: f.amount_ratio,
    lifetime: f.lifetime,
    oneShot: w.one_shot,
    preProcessTime: staticParticles
      ? staticWarmSeconds({
          preprocess: f.pre_process_time,
          lifetime: f.lifetime,
          oneShot: w.one_shot,
        })
      : f.pre_process_time,
    explosiveness: f.explosiveness,
    randomness: f.randomness,
    speedScale: f.speed_scale,
    fixedFps: w.fixed_fps,
    fractionalDelta: w.fractional_delta,
    localCoords: w.local,
    interpToEnd: f.interp_to_end,
    emissionTransform: f.emission_transform,
    emitterVelocity: f.emitter_velocity,
    seed: w.seed,
    interpolate: w.interpolate,
    lifetimeOrder: w.draw_order === "lifetime",
    align: w.align ?? 0,
    uniforms,
    samplers,
  };
}

const LIMIT = 200_000;
export class ParticlePrograms {
  private readonly programs = new Map<string, Program>();
  private readonly emitters = new Map<number, Emitter>();
  private readonly precise = new Map<
    string,
    "nearest" | "pending" | "linear"
  >();
  private readonly logged = new Set<string>();
  private id = 0;
  private next?: number;
  private budget = LIMIT;
  private blocked = false;
  private pending = false;
  constructor(
    private g: ParticlesHost,
    private evidence: ParticlesEvidence,
    private seconds: () => number,
    private staticParticles: boolean,
    private firstEmitting: (id: number) => number | null,
    private sameStaticShape: (a: WireEmitter, b: WireEmitter) => boolean,
  ) {}
  private refuse(key: string, reason: string) {
    if (this.logged.has(key)) return;
    this.logged.add(key);
    this.evidence.refused_programs ??= [];
    this.evidence.refused_programs.push({ hash: key, reason });
    console.warn("Particle shader", key, reason);
  }
  private link(m: ProgramMaterial) {
    const key = m.hash ?? m.shader;
    let program = this.programs.get(key);
    if (program) return program;
    program = { id: ++this.id, ready: false, failed: false };
    this.programs.set(key, program);
    try {
      if (m.withheld) throw Error("shader-withheld");
      const t = transpileGodotParticleShader(m.code!, true);
      program.shader = t;
      const error = this.g.particles_begin?.(
        program.id,
        JSON.stringify({
          glsl: t.glsl,
          outputs: t.feedbackOutputs,
          copy: PARTICLE_COPY_VERTEX_GLSL,
          copy_outputs: PARTICLE_COPY_FEEDBACK_OUTPUTS,
        }),
      );
      if (error !== "") throw Error(error ?? "particle executor unavailable");
    } catch (error) {
      this.refuse(key, error instanceof Error ? error.message : String(error));
      program.failed = true;
    }
    return program;
  }
  private drop(e: Emitter) {
    this.g.particles_free_state?.(e.wire.id);
    if (e.clock) this.evidence.particles_freed++;
    this.emitters.delete(e.wire.id);
  }
  dispose() {
    for (const e of this.emitters.values()) this.drop(e);
    for (const p of this.programs.values())
      this.g.particles_free_program?.(p.id);
    for (const hash of this.precise.keys())
      this.g.particles_free_texture?.(hash);
    this.precise.clear();
    this.programs.clear();
    this.pending = this.blocked = false;
    this.budget = LIMIT;
    this.next = undefined;
  }
  setStatic(mode: boolean) {
    this.staticParticles = mode;
    for (const e of [...this.emitters.values()]) {
      this.drop(e);
      this.apply(e.wire, e.material);
    }
  }
  reset(mode: boolean) {
    this.staticParticles = mode;
    const old = [...this.emitters.values()];
    this.dispose();
    for (const e of old) this.apply(e.wire, e.material);
  }
  sync(live: Set<number>) {
    const programs = new Set<Program>();
    for (const e of this.emitters.values()) {
      if (!live.has(e.wire.id)) {
        this.drop(e);
        continue;
      }
      programs.add(e.program);
    }
    for (const [key, p] of this.programs)
      if (!programs.has(p)) {
        this.g.particles_free_program?.(p.id);
        this.programs.delete(key);
      }
    this.collectTextures();
  }
  private collectTextures() {
    if (!this.precise.size) return;
    const textures = new Set<string>();
    for (const e of this.emitters.values()) {
      if (e.expired) continue;
      for (const t of Object.values(e.material.program.textures))
        if (t.hash) textures.add(t.hash);
      if (e.retained)
        for (const material of e.retained.values())
          for (const t of Object.values(material.textures))
            if (t.hash) textures.add(t.hash);
    }
    for (const hash of this.precise.keys())
      if (!textures.has(hash)) {
        this.g.particles_free_texture?.(hash);
        this.precise.delete(hash);
      }
  }
  // A setter can arrive between applies, before the preceding batch has
  // executed. Keep the binding until the clock and the executor both pass it.
  private retain(e: Emitter) {
    e.retained ??= new Map();
    e.retained.set(e.binding, e.material.program);
    for (const t of Object.values(e.material.program.textures))
      if (!t.hash)
        this.g.particles_retain_texture?.(e.wire.id, e.binding, t.id);
  }

  consumed() {
    if (!this.pending || this.g.particles_pending?.()) return;
    this.pending = this.blocked = false;
    this.budget = LIMIT;
    let collect = false;
    for (const e of this.emitters.values()) {
      e.queued = false;
      if (e.rewarm && !e.clock?.settling) {
        this.drop(e);
        this.apply(e.wire, e.material);
        collect = true;
      } else if (e.retained && e.clock) {
        for (const key of e.retained.keys()) {
          if (key >= e.clock.config.binding) continue;
          this.g.particles_release_texture?.(e.wire.id, key);
          e.retained.delete(key);
          collect = true;
        }
        if (!e.retained.size) e.retained = undefined;
      }
    }
    if (collect) this.collectTextures();
  }

  apply(w: WireEmitter, m?: WireMaterial) {
    const old = this.emitters.get(w.id);
    const meta = m?.program;
    if (!m || !meta || !w.f || !w.amount || (!meta.code && !meta.withheld)) {
      if (old) this.drop(old);
      if (meta) this.g.particles_free_state?.(w.id);
      return;
    }
    const program = this.link(meta);
    const reconfigure =
      old &&
      this.staticParticles &&
      (old.material !== m || !this.sameStaticShape(old.wire, w));
    if (
      old &&
      (old.program !== program ||
        old.wire.amount !== w.amount ||
        (reconfigure &&
          (!old.clock?.settling ||
            old.wire.restarts !== w.restarts ||
            old.wire.emitting !== w.emitting)))
    )
      this.drop(old);
    const e = this.emitters.get(w.id);
    if (!e) {
      this.g.particles_free_state?.(w.id);
      this.emitters.set(w.id, {
        wire: w,
        material: m as Material,
        program,
        binding: 1,
        // Changing the amount replaces the buffers, but a concurrent
        // process request belongs to the new simulation.
        initialRequest:
          !this.staticParticles &&
          old?.clock &&
          old.program === program &&
          old.wire.amount !== w.amount &&
          old.wire.process_requests !== w.process_requests
            ? w.f.request_process_time
            : undefined,
        groups: [],
        fresh: true,
        turn: false,
        visible: false,
        frozen: false,
        expired: false,
      });
      return;
    }
    const prev = e.wire;
    if (e.material !== m) {
      if (e.clock?.settling || e.queued) this.retain(e);
      e.binding++;
    }
    e.wire = w;
    e.material = m as Material;
    if (reconfigure || e.rewarm) {
      e.rewarm = true;
      return;
    }
    const c = e.clock;
    if (!c) return;
    const cfg = configure(e, this.staticParticles);
    if (!this.textures(cfg)) {
      this.drop(e);
      this.apply(w, m);
      return;
    }
    c.configure(cfg);
    if (w.emitting !== prev.emitting) {
      c.setEmitting(w.emitting);
      if (w.emitting) e.fresh = true;
    }
    if (w.seed !== prev.seed) this.evidence.seed_sets++;
    if (w.restarts !== prev.restarts) {
      c.restart();
      c.setEmitting(w.emitting);
      e.fresh = true;
      this.evidence.restarts++;
    }
    if (!this.staticParticles && w.process_requests !== prev.process_requests) {
      c.requestProcess(w.f.request_process_time);
      e.fresh = true;
      this.evidence.process_requests++;
    }
  }
  private textures(cfg: Config) {
    for (const s of Object.values(cfg.samplers)) {
      if (s.id === 0 || s.id >= defaults.anisotropy) continue;
      const linear = (s.bits & 1) !== 0;
      if (s.hash) {
        const mode = this.precise.get(s.hash);
        if (mode && (!linear || mode === "linear")) continue;
        if (mode === "nearest") {
          if (this.g.particles_request_linear?.(s.hash)) {
            this.precise.set(s.hash, "linear");
            continue;
          }
          // Request once. Nearest users can still sample the previous
          // upload while the receiver refetches the float pixels.
          this.precise.set(s.hash, "pending");
        }
      }
      if (!this.g.particles_texture?.(s.id, s.hash ?? "", linear)) return false;
      if (s.hash) this.precise.set(s.hash, linear ? "linear" : "nearest");
    }
    return true;
  }
  private start(e: Emitter) {
    // A late program or texture starts fresh on a subsequent attempt.
    const request = e.initialRequest;
    e.initialRequest = undefined;
    const p = e.program;
    if (p.failed) return;
    if (!p.ready) {
      const status = this.g.particles_status?.(p.id);
      if (!status) return;
      if (status !== "ready") {
        this.refuse(e.material.program.hash!, status);
        p.failed = true;
        return;
      }
      p.ready = true;
    }
    const cfg = configure(e, this.staticParticles);
    if (!this.textures(cfg)) return;
    const c: ParticleClock<Config> = new ParticleClock(cfg, {
      step: (frame) => {
        let group = e.groups.at(-1);
        if (!group || group.config !== c.config) {
          group = { config: c.config, steps: [] };
          e.groups.push(group);
        }
        group.steps.push(frameValues(frame));
        this.evidence.sim_steps++;
      },
      burst: (b) => {
        if (!e.turn || this.blocked) return true;
        if (this.budget !== LIMIT && c.config.amount > this.budget) {
          this.blocked = true;
          this.next = e.wire.id;
          return true;
        }
        e.turn = false;
        this.budget -= c.config.amount;
        c.beginStep(b.ft);
        c.finishBurstStep(b);
        return true;
      },
    });
    e.clock = c;
    this.evidence.particles_created++;
    this.evidence.seed_sets++;
    if (e.wire.restarts) {
      c.restart();
      this.evidence.restarts++;
    }
    if (request !== undefined) {
      c.requestProcess(request);
      this.evidence.process_requests++;
    }
  }
  get settling() {
    for (const e of this.emitters.values())
      if (!e.program.failed && !e.expired && (!e.clock || e.clock.settling))
        return true;
    return false;
  }
  expire() {
    let changed = false;
    if (this.staticParticles)
      for (const e of this.emitters.values()) {
        const first = this.firstEmitting(e.wire.id);
        const w = e.wire;
        if (
          !e.expired &&
          first !== null &&
          w.f &&
          staticOneShotExpired(
            {
              oneShot: w.one_shot,
              emitting: w.emitting,
              lifetime: w.f.lifetime,
              explosiveness: w.f.explosiveness,
            },
            this.seconds() - first,
          )
        ) {
          this.g.particles_free_state?.(e.wire.id);
          e.expired = true;
          e.retained = undefined;
          e.rewarm = e.queued = false;
          e.clock = undefined;
          changed = true;
        }
      }
    if (changed) this.collectTextures();
    return changed;
  }
  run(t: number, dt?: number, n = 1, slice = 0) {
    if (!this.emitters.size) return false;
    const list = [...this.emitters.values()];
    const start = Math.max(
      0,
      list.findIndex((e) => e.wire.id === this.next),
    );
    if (!this.blocked) this.next = undefined;
    let more = false;
    for (let i = 0; i < list.length; i++) {
      const e = list[(i + start) % list.length];
      if (e.expired || e.frozen) continue;
      const first = !e.clock;
      if (first) this.start(e);
      const c = e.clock;
      if (!c) continue;
      e.turn = true;
      if ((dt === undefined || this.staticParticles) && !first) c.advance();
      else if (
        !this.staticParticles &&
        !e.fresh &&
        n > 1 &&
        c.config.fixedFps > 0
      )
        c.updateSlices(n, slice, t - n * slice, t);
      else
        c.update(
          first || this.staticParticles
            ? 0
            : n > 1 && c.config.fixedFps > 0
              ? slice
              : (dt ?? 0),
          Number.isFinite(t) ? t : undefined,
        );
      e.fresh = false;
      more ||= c.settling;
    }
    // Give each unfinished burst one pass per round. A rejected pass
    // goes first on the next frame, even when it exceeds the entire budget.
    while (more && !this.blocked) {
      more = false;
      for (let i = 0; i < list.length; i++) {
        const e = list[(i + start) % list.length];
        if (!e.expired && e.clock?.settling) {
          e.turn = true;
          e.clock.advance();
          more ||= e.clock.settling;
        }
      }
    }
    let changed = false;
    for (const e of list)
      if (e.clock && !e.expired && !e.frozen)
        changed = this.flush(e, e.clock) || changed;
    this.pending ||= changed;
    return this.pending;
  }
  private flush(e: Emitter, c: ParticleClock<Config>) {
    const cfg = c.config;
    const inv = new Float64Array(IDENTITY);
    if (!cfg.localCoords) affineInverse(cfg.emissionTransform, inv);
    const copy = {
      inverse: matrix(inv),
      remainder: cfg.interpolate ? c.frameRemainder : 0,
      split: cfg.lifetimeOrder
        ? (Math.min(Math.floor(cfg.amount * c.phase), cfg.amount - 1) + 1) %
          cfg.amount
        : 0,
      align: cfg.align,
    };
    const key = JSON.stringify(copy);
    const visible =
      !e.rewarm && !c.settling && !c.isInactive && c.stats.steps > 0;
    if (c.settling) this.evidence.settling_steps++;
    if (this.staticParticles && !c.settling) e.frozen = true;
    if (
      !e.groups.length &&
      visible === e.visible &&
      (!visible || e.copy === key)
    )
      return false;
    if (!e.groups.length) e.groups.push({ config: cfg, steps: [] });
    for (const [i, { config, steps }] of e.groups.entries()) {
      const id = e.wire.id;
      e.queued = true;
      this.g.particles_queue?.(
        id,
        steps.length,
        visible && i === e.groups.length - 1,
        JSON.stringify({
          id,
          binding: config.binding,
          program: e.program.id,
          amount: cfg.amount,
          uniforms: config.uniforms,
          samplers: config.samplers,
          steps,
          copy,
        }),
      );
    }
    e.visible = visible;
    e.copy = key;
    e.groups.length = 0;
    return true;
  }
}

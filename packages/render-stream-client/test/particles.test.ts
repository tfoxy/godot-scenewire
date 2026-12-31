// A process material keyed from shader code the client has not got is `suspended`: its emitters
// drop their simulation (never drawn from the old output) and start a fresh one when the code
// arrives; other emitters are untouched.

import { describe, expect, it, vi } from "vitest";
import {
  GODOT_GPU_INSTANCE_FLOATS,
  GodotGpuEmitter,
  type GodotGpuEmitterConfig,
  staticWarmSeconds,
} from "../src/godot/particles";
import {
  GswParticles,
  type ParticlesHost,
  UNPACED_PARTICLES,
} from "../src/particles";
import baseGolden from "./fixtures/particles-base.json";

const builtin = {
  emission_shape: "point",
  particle_flags: ["disable_z"],
  sub_emitter: "disabled",
  attractor: false,
  collision: "disabled",
  turbulence: false,
};

const emitter = (id: number, material: number) => ({
  id,
  version: 1,
  emitting: true,
  amount: 4,
  one_shot: false,
  fixed_fps: 0,
  interpolate: false,
  fractional_delta: false,
  local: false,
  draw_order: "index",
  trails: false,
  seed: 3,
  restarts: 0,
  emits: 0,
  process_requests: 0,
  material,
  f: {
    amount_ratio: 1,
    lifetime: 1,
    pre_process_time: 0,
    explosiveness: 0,
    randomness: 0,
    speed_scale: 1,
    interp_to_end: 0,
    request_process_time: 0,
    emission_transform: [1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0],
    emitter_velocity: [0, 0, 0],
  },
});

const material = (id: number, version: number, suspended: boolean) => ({
  id,
  version,
  ...(suspended ? { suspended: true } : {}),
  builtin,
  uniforms: {},
  curves: {},
});

function host(messages: string[]) {
  const sets: number[] = [];
  let t = 0;
  const g: ParticlesHost = {
    particles_sync: () => messages.shift() ?? "",
    shader_time: () => (t += 1 / 60),
    particles_set: (id) => {
      sets.push(id);
    },
  };
  return { g, sets };
}

describe("GswParticles suspended process materials", () => {
  it("suspends only the affected emitter and re-creates it once the code arrives", () => {
    const p = new GswParticles();
    const { g, sets } = host([
      JSON.stringify({
        ids: [1, 2],
        emitters: [emitter(1, 20), emitter(2, 21)],
        materials: [material(20, 1, false), material(21, 1, false)],
      }),
      // The process code of material 20 is no longer held (a new shader version): suspended.
      JSON.stringify({
        ids: [1, 2],
        emitters: [],
        materials: [material(20, 2, true)],
      }),
      "",
      // It arrives: listed again, keyed.
      JSON.stringify({
        ids: [1, 2],
        emitters: [],
        materials: [material(20, 2, false)],
      }),
    ]);
    p.step(g);
    expect(p.evidence.particles_created).toBe(2);
    expect(sets.sort()).toEqual([1, 2]);
    sets.length = 0;
    p.step(g);
    expect(p.evidence.particles_freed).toBe(1);
    expect(sets).toEqual([2]); // emitter 1 uploads nothing while suspended
    sets.length = 0;
    p.step(g);
    expect(sets).toEqual([2]);
    sets.length = 0;
    p.step(g);
    expect(p.evidence.particles_created).toBe(3); // a fresh simulation
    expect(sets.sort()).toEqual([1, 2]);
  });
});

describe("GswParticles revisit sync", () => {
  it("syncOnly re-creates an arrived material's emitter without stepping or uploading", () => {
    const p = new GswParticles();
    const { g, sets } = host([
      JSON.stringify({
        ids: [1],
        emitters: [emitter(1, 20)],
        materials: [material(20, 1, true)],
      }),
      JSON.stringify({
        ids: [1],
        emitters: [],
        materials: [material(20, 1, false)],
      }),
    ]);
    p.step(g);
    expect(p.evidence.particles_created).toBe(0);
    expect(sets).toEqual([]);
    p.syncOnly(g);
    expect(p.evidence.particles_created).toBe(1);
    expect(p.evidence.sim_steps).toBe(0);
    expect(sets).toEqual([]);
    p.step(g);
    expect(sets).toEqual([1]);
  });
});

describe("GswParticles curve sidecar", () => {
  it("copies exact float bits before memory growth, late arrival, suspension, restart and reconnect", () => {
    const source = Float32Array.from([
      -0,
      0,
      2 ** -149,
      3.4028234663852886e38,
      -0.12345679,
      1,
      0.5,
      1,
    ]);
    const bits = (data: Float32Array) =>
      Array.from(new Uint32Array(data.buffer, data.byteOffset, data.length));
    const memory = new WebAssembly.Memory({ initial: 1 });
    const ptr = 256;
    const initial = {
      ids: [1],
      emitters: [emitter(1, 20)],
      materials: [material(20, 1, false)],
    };
    const curveMaterial = (sidecar: boolean) => ({
      ...material(20, 1, false),
      uniforms: { precise: 1.0000000000000002 },
      curves: {
        scale_curve: {
          width: 2,
          height: 1,
          ...(sidecar
            ? { offset: 4, length: source.length }
            : { data: Array.from(source) }),
        },
        color_ramp: {
          width: 2,
          height: 1,
          ...(sidecar
            ? { offset: 12, length: source.length }
            : { data: Array.from(source) }),
        },
      },
    });
    const run = (sidecar: boolean) => {
      let p = new GswParticles(UNPACED_PARTICLES);
      const first = JSON.stringify(initial);
      // Decimal JSON can spell signed zero; JSON.stringify on JS numbers cannot.
      const arrived = JSON.stringify({
        ids: [1],
        emitters: [],
        materials: [curveMaterial(sidecar)],
      }).replaceAll('"data":[0,0,', '"data":[-0,0,');
      const restart = JSON.stringify({
        ids: [1],
        emitters: [{ ...emitter(1, 20), version: 2, restarts: 1 }],
        materials: [],
      });
      const suspended = JSON.stringify({
        ids: [1],
        emitters: [],
        materials: [material(20, 2, true)],
      });
      const reconnect = JSON.stringify({
        ids: [1],
        emitters: [emitter(1, 20)],
        materials: [curveMaterial(sidecar)],
      }).replaceAll('"data":[0,0,', '"data":[-0,0,');
      const messages = [
        first,
        arrived,
        "",
        restart,
        suspended,
        arrived,
        reconnect,
      ];
      const uploads: number[][] = [];
      const curves: number[][] = [];
      const g: ParticlesHost = {
        particles_sync: () => {
          // Sync can grow memory itself. Acquire the pointer and view only after it returns.
          memory.grow(1);
          new Float32Array(memory.buffer, ptr + 16, source.length).set(source);
          new Float32Array(memory.buffer, ptr + 48, source.length).set(source);
          return messages.shift() ?? "";
        },
        ...(sidecar ? { particles_curves_ptr: () => ptr } : {}),
        shader_time: () => {
          // The first subsequent wasm call invalidates both the view and the arena contents.
          new Float32Array(memory.buffer, ptr, 20).fill(99);
          memory.grow(1);
          return 0;
        },
        particles_set: (_id, data) => uploads.push(bits(data.slice())),
      };
      for (let n = 0; n < 7; n++) {
        if (n === 6) {
          p.dispose();
          p = new GswParticles(UNPACED_PARTICLES);
        }
        // Exercise syncOnly separately, as the core's resource-revisit path does.
        if (n === 1) p.syncOnly(g, memory);
        else p.step(g, memory);
        const held = Reflect.get(p, "held") as Map<
          number,
          { sim: GodotGpuEmitter | null }
        >;
        const m = held.get(1)?.sim?.config.material;
        if (m?.curves?.scale_curve) {
          expect(m.uniforms.precise).toBe(1.0000000000000002);
          for (const c of Object.values(m.curves)) {
            expect(bits(c.data)).toEqual(bits(source));
            expect(c.data.buffer).not.toBe(memory.buffer);
            curves.push(bits(c.data));
          }
        }
      }
      expect(p.evidence.particles_created).toBe(1);
      p.dispose();
      return { uploads, curves };
    };
    expect(run(true)).toEqual(run(false));
  });

  it("rejects a sidecar without memory instead of silently dropping its curve", () => {
    const p = new GswParticles();
    const { g } = host([
      JSON.stringify({
        ids: [1],
        emitters: [emitter(1, 20)],
        materials: [
          {
            ...material(20, 1, false),
            curves: {
              scale_curve: { width: 1, height: 1, offset: 0, length: 4 },
            },
          },
        ],
      }),
    ]);
    expect(() => p.syncOnly(g)).toThrow(
      "Particle curve sidecar requires wasm memory and its arena pointer",
    );
  });
});

describe("GswParticles scratch upload", () => {
  it("packs into the core's scratch view and hands it over by length, the same floats as a copy", () => {
    const msg = () =>
      JSON.stringify({
        ids: [1],
        emitters: [emitter(1, 20)],
        materials: [material(20, 1, false)],
      });
    // The copying path.
    const copied: Float32Array[] = [];
    let t0 = 0;
    const plain: ParticlesHost = {
      particles_sync: (() => {
        const m = [msg()];
        return () => m.shift() ?? "";
      })(),
      shader_time: () => (t0 += 1 / 60),
      particles_set: (_id, data) => {
        copied.push(data.slice());
      },
    };
    // The scratch path: a view on "wasm memory" at the pointer the core returns.
    const memory = new WebAssembly.Memory({ initial: 1 });
    const ptr = 256;
    const taken: { id: number; floats: Float32Array }[] = [];
    let copies = 0;
    let t1 = 0;
    const scratch: ParticlesHost = {
      particles_sync: (() => {
        const m = [msg()];
        return () => m.shift() ?? "";
      })(),
      shader_time: () => (t1 += 1 / 60),
      particles_set: () => {
        copies++;
      },
      particles_scratch: () => ptr,
      particles_set_scratch: (id, floats) => {
        taken.push({
          id,
          floats: new Float32Array(memory.buffer, ptr, floats).slice(),
        });
      },
    };
    const a = new GswParticles();
    const b = new GswParticles();
    for (let i = 0; i < 3; i++) {
      a.step(plain);
      b.step(scratch, memory);
    }
    expect(copies).toBe(0);
    expect(taken.map((x) => x.id)).toEqual([1, 1, 1]);
    expect(taken.map((x) => Array.from(x.floats))).toEqual(
      copied.map((x) => Array.from(x)),
    );
    // Without the memory, the scratch-capable core is fed by copy.
    b.step(scratch);
    expect(copies).toBe(1);
  });
});

describe("GswParticles host-frame slices", () => {
  const fixed = { ...emitter(1, 20), fixed_fps: 30 };
  const ready = material(20, 1, false);

  function timedHost(p = new GswParticles()) {
    const messages: string[] = [];
    let t = 0;
    let taken: Float32Array | undefined;
    const g: ParticlesHost = {
      particles_sync: () => messages.shift() ?? "",
      shader_time: () => t,
      particles_set: (_id, data) => {
        taken = data.slice();
      },
    };
    return {
      p,
      g,
      queue(emitters: (typeof fixed)[], materials: (typeof ready)[] = []) {
        messages.push(JSON.stringify({ ids: [1], emitters, materials }));
      },
      step(time: number) {
        t = time;
        p.step(g);
      },
      sim(): GodotGpuEmitter {
        const held = Reflect.get(p, "held") as Map<
          number,
          { sim: GodotGpuEmitter }
        >;
        return held.get(1)!.sim;
      },
      expectPacked(reference: GodotGpuEmitter) {
        const expected = new Float32Array(
          reference.config.amount * GODOT_GPU_INSTANCE_FLOATS,
        );
        reference.pack(expected);
        expect(new Uint32Array(taken!.buffer)).toEqual(
          new Uint32Array(expected.buffer),
        );
      },
      expectVisible() {
        expect(taken?.some((value) => value !== 0)).toBe(true);
      },
    };
  }

  function referenceSlices(
    reference: GodotGpuEmitter,
    n: number,
    span: number,
    endTime: number,
  ) {
    const delta = span / n;
    for (let i = 1; i <= n; i++) {
      reference.update(delta, i === n ? endTime : endTime - span + i * delta);
    }
  }

  it("(a) advances a fixed-fps emitter through 3 s of quarter-second applies", () => {
    const h = timedHost();
    h.queue([fixed], [ready]);
    for (let frame = 0; frame <= 12; frame++) h.step(frame / 4);
    expect(h.sim().stats.steps).toBe(90);
  });

  it.each([
    ["(b) variable-fps", 0, 1 / 4],
    ["(c) short fixed-fps", 30, 1 / 16],
  ] as const)("%s applies match one update per apply", (_name, fps, delta) => {
    const h = timedHost();
    h.queue([{ ...fixed, fixed_fps: fps }], [ready]);
    h.step(0);
    const reference = new GodotGpuEmitter(h.sim().config);
    reference.update(0, 0);
    for (let frame = 1; frame <= 12; frame++) {
      const t = frame * delta;
      h.step(t);
      reference.update(delta, t);
      h.expectPacked(reference);
    }
  });

  it("(d) caps a 10 s gap at 20 slices ending at host shader time", () => {
    const h = timedHost();
    h.queue([fixed], [ready]);
    h.step(0);
    const reference = new GodotGpuEmitter(h.sim().config);
    reference.update(0, 0);
    const before = h.sim().stats.steps;
    h.step(10);
    referenceSlices(reference, 20, 2, 10);
    expect(h.sim().shaderTime).toBe(10);
    expect(h.sim().stats.steps - before).toBe(60);
    h.expectPacked(reference);
  });

  it.each([
    "active",
    "settling",
  ] as const)("uses the exact host slice times for a turbulent emitter (%s)", (state) => {
    let clock = 0;
    let tick = 3;
    const h = timedHost(
      state === "settling"
        ? new GswParticles({ sliceMs: 3, now: () => (clock += tick) })
        : new GswParticles(),
    );
    h.queue(
      [
        {
          ...fixed,
          f: { ...fixed.f, pre_process_time: 0.07, randomness: 1.1 },
        },
      ],
      [
        {
          ...ready,
          builtin: { ...ready.builtin, turbulence: true },
          uniforms: {
            turbulence_influence_min: 0.5,
            turbulence_influence_max: 0.5,
            turbulence_noise_speed: [1, 2, 3],
          },
        },
      ],
    );
    h.step(0);
    const sim = h.sim();
    const runUpdate = vi.spyOn(
      Reflect.get(sim, "clock") as {
        runUpdate(delta: number, time: number): void;
      },
      "runUpdate",
    );
    const reference = new GodotGpuEmitter(sim.config);
    reference.update(0, 0);
    expect(h.p.settling).toBe(state === "settling");

    const endTime = 0.25;
    const span = 0.25;
    const delta = span / 3;
    h.step(endTime);
    if (state === "settling") {
      expect(h.p.settling).toBe(true);
      expect(runUpdate).not.toHaveBeenCalled();
      tick = 1;
      for (let chunk = 0; h.p.settling && chunk < 10; chunk++) h.p.settle(h.g);
    }
    expect(h.p.settling).toBe(false);
    expect(runUpdate.mock.calls.map(([, time]) => time)).toEqual([
      endTime - span + delta,
      endTime - span + 2 * delta,
      endTime,
    ]);
    referenceSlices(reference, 3, span, endTime);
    h.expectPacked(reference);
  });

  describe.each([
    [0.25, 0.25 / 3, 2],
    [5, 0.1, 3],
  ])("(e) fresh starts after a %s s gap", (gap, delta, steps) => {
    it.each([
      "created",
      "restarted",
      "emitting edge",
    ] as const)("%s one-shot advances only one slice", (start) => {
      const h = timedHost();
      const shot = { ...fixed, one_shot: true };
      const initial = { ...shot, emitting: start !== "emitting edge" };
      h.queue(start === "created" ? [] : [initial], [ready]);
      h.step(0);
      const before = start === "created" ? 0 : h.sim().stats.steps;
      const changed = {
        ...shot,
        version: 2,
        restarts: start === "restarted" ? 1 : 0,
      };
      h.queue([changed]);
      h.step(gap);
      const config = h.sim().config;
      const reference = new GodotGpuEmitter({
        ...config,
        emitting: initial.emitting,
      });
      if (start !== "created") {
        reference.update(0, 0);
        reference.configure(config);
        if (start === "restarted") reference.restart();
        reference.setEmitting(true);
      }
      reference.update(delta, gap);
      expect(h.sim().stats.steps - before).toBe(steps);
      h.expectVisible();
      h.expectPacked(reference);
    });
  });

  it("(e) a process request adds its burst to only the final slice", () => {
    const h = timedHost();
    h.queue([fixed], [ready]);
    h.step(0);
    const reference = new GodotGpuEmitter(h.sim().config);
    reference.update(0, 0);
    const changed = {
      ...fixed,
      version: 2,
      process_requests: 1,
      f: { ...fixed.f, request_process_time: 0.12 },
    };
    h.queue([changed]);
    h.step(0.25);
    reference.configure(h.sim().config);
    reference.requestProcess(changed.f.request_process_time);
    reference.update(0.25 / 3, 0.25);
    expect(h.sim().stats.steps).toBe(reference.stats.steps);
    h.expectPacked(reference);
  });

  it("(e) a suspended material arriving on a revisit starts with only the final slice", () => {
    const h = timedHost();
    h.queue([fixed], [material(20, 1, true)]);
    h.step(0);
    h.queue([], [material(20, 2, false)]);
    h.p.syncOnly(h.g);
    expect(h.sim().stats.steps).toBe(0);
    const reference = new GodotGpuEmitter(h.sim().config);
    h.step(0.25);
    reference.update(0.25 / 3, 0.25);
    expect(h.sim().stats.steps).toBe(reference.stats.steps);
    h.expectPacked(reference);
  });

  it("(f) queues 0.25 s and 2 s applies across an expired burst deadline", () => {
    let clock = 0;
    let tick = 3;
    const now = vi.fn(() => {
      const current = clock;
      clock += tick;
      return current;
    });
    const h = timedHost(new GswParticles({ sliceMs: 3, now }));
    h.queue(
      [
        {
          ...fixed,
          // Three conservative preprocess passes, one in each apply.
          f: { ...fixed.f, pre_process_time: 0.07, randomness: 1.1 },
        },
      ],
      [ready],
    );
    h.p.syncOnly(h.g);
    const sim = h.sim();
    const methods = Reflect.get(sim, "clock") as {
      resumeBurst(): void;
      runUpdate(delta: number, time: number): void;
    };
    const resumeBurst = vi.spyOn(methods, "resumeBurst");
    const runUpdate = vi.spyOn(methods, "runUpdate");
    const reference = new GodotGpuEmitter(sim.config);
    reference.update(0, 0);
    h.step(0);
    expect(h.p.settling).toBe(true);
    for (const t of [0.25, 2.25]) {
      now.mockClear();
      resumeBurst.mockClear();
      runUpdate.mockClear();
      h.step(t);
      expect(resumeBurst).toHaveBeenCalledTimes(1);
      expect(now).toHaveBeenCalledTimes(2); // Deadline setup, then one true answer.
      expect(runUpdate).not.toHaveBeenCalled();
      expect(h.p.settling).toBe(true);
    }
    tick = 1;
    let chunks = 0;
    let yieldedDuringReplay = false;
    while (h.p.settling && chunks++ < 100) {
      const before = runUpdate.mock.calls.length;
      h.p.settle(h.g);
      const replayed = runUpdate.mock.calls.length - before;
      expect(replayed).toBeLessThanOrEqual(2);
      yieldedDuringReplay ||= replayed > 0 && h.p.settling;
    }
    expect(yieldedDuringReplay).toBe(true);
    expect(h.p.settling).toBe(false);
    referenceSlices(reference, 3, 0.25, 0.25);
    referenceSlices(reference, 20, 2, 2.25);
    expect(sim.shaderTime).toBe(2.25);
    expect(runUpdate).toHaveBeenCalledTimes(23);
    expect(sim.stats.steps).toBe(reference.stats.steps);
    h.expectPacked(reference);
  });

  it("(f) an active emitter catches up in one apply even with an expired deadline", () => {
    let clock = 0;
    const now = vi.fn(() => (clock += 3));
    const h = timedHost(new GswParticles({ sliceMs: 3, now }));
    h.queue([fixed], [ready]);
    h.step(0);
    const reference = new GodotGpuEmitter(h.sim().config);
    reference.update(0, 0);
    now.mockClear();
    h.step(0.25);
    referenceSlices(reference, 3, 0.25, 0.25);
    expect(now).toHaveBeenCalledTimes(1); // Only deadline setup.
    expect(h.p.settling).toBe(false);
    expect(h.sim().shaderTime).toBe(0.25);
    h.expectPacked(reference);
  });
});

describe("GswParticles burst pacing (J1)", () => {
  it("keeps eligible long preprocess paced until its planned work completes", () => {
    const pre = {
      ...emitter(1, 20),
      amount: 40,
      fixed_fps: 30,
      f: { ...emitter(1, 20).f, pre_process_time: 400, lifetime: 2 },
    };
    const start = JSON.stringify({
      ids: [1],
      emitters: [pre],
      materials: [material(20, 1, false)],
    });
    let clock = 0;
    const now = () => clock++;
    const paced = new GswParticles({ sliceMs: 3, now });
    const { g, sets } = host([start]);
    paced.step(g);
    expect(paced.settling).toBe(true);
    expect(paced.evidence.settling_steps).toBe(1);
    expect(sets).toEqual([1]);
    while (paced.settling) paced.settle(g);
    expect(paced.burstParticlePassesRemaining).toBe(0);
    expect(sets).toEqual([1, 1]);
    expect(paced.evidence.sim_steps).toBe(12000);
  });

  it("draws a preprocessing emitter as nothing until its burst is done, then as the unpaced one", () => {
    const pre = {
      ...emitter(1, 20),
      amount: 6,
      // Out-of-range restart randomness selects the conservative pacing fallback.
      f: {
        ...emitter(1, 20).f,
        pre_process_time: 2,
        lifetime: 1.5,
        randomness: 1.1,
      },
    };
    const start = JSON.stringify({
      ids: [1],
      emitters: [pre],
      materials: [material(20, 1, false)],
    });
    const memory = new WebAssembly.Memory({ initial: 1 });
    const scratchHost = () => {
      const taken: Float32Array[] = [];
      let t = 0;
      const msgs = [start];
      const g: ParticlesHost = {
        particles_sync: () => msgs.shift() ?? "",
        shader_time: () => (t += 1 / 60),
        particles_set: () => {
          throw new Error("copied");
        },
        particles_scratch: () => 1024,
        particles_set_scratch: (_id, floats) => {
          taken.push(new Float32Array(memory.buffer, 1024, floats).slice());
        },
      };
      return { g, taken };
    };
    // Every clock read is a millisecond later: a 3 ms slice is about three passes per step.
    let clock = 0;
    const paced = new GswParticles({ sliceMs: 3, now: () => clock++ });
    const plain = new GswParticles();
    const a = scratchHost();
    const b = scratchHost();
    let steps = 0;
    do {
      paced.step(a.g, memory);
      plain.step(b.g, memory);
      steps++;
    } while (paced.evidence.settling_steps === steps && steps < 500);
    // 2 s at 30 passes/s: 61 passes, a few per step.
    expect(steps).toBeGreaterThan(10);
    // One upload of zeros when it started settling, none while it settled, then its instances.
    expect(a.taken).toHaveLength(2);
    expect(a.taken[0].every((v) => v === 0)).toBe(true);
    expect(Array.from(a.taken[1])).toEqual(Array.from(b.taken.at(-1) ?? []));
    expect(paced.evidence.sim_steps).toBe(plain.evidence.sim_steps);
  });
});

describe("GswParticles idle settle (J1)", () => {
  it("finishes a burst with no step after the first and uploads the unpaced instances", () => {
    const pre = {
      ...emitter(1, 20),
      amount: 6,
      f: {
        ...emitter(1, 20).f,
        pre_process_time: 2,
        lifetime: 1.5,
        randomness: 1.1,
      },
    };
    const start = JSON.stringify({
      ids: [1],
      emitters: [pre],
      materials: [material(20, 1, false)],
    });
    const host = () => {
      const taken: Float32Array[] = [];
      const msgs = [start];
      const g: ParticlesHost = {
        particles_sync: () => msgs.shift() ?? "",
        shader_time: () => 5,
        particles_set: (_id, data) => {
          taken.push(data.slice());
        },
      };
      return { g, taken };
    };
    let clock = 0;
    const paced = new GswParticles({ sliceMs: 3, now: () => clock++ });
    const plain = new GswParticles();
    const a = host();
    const b = host();
    paced.step(a.g);
    plain.step(b.g);
    expect(paced.settling).toBe(true);
    expect(a.taken).toHaveLength(1); // zeros
    let settles = 0;
    while (!paced.settle(a.g) && settles < 500) settles++;
    expect(settles).toBeGreaterThan(5);
    expect(paced.settling).toBe(false);
    expect(a.taken).toHaveLength(2);
    expect(Array.from(a.taken[1])).toEqual(Array.from(b.taken[0]));
    expect(paced.settle(a.g)).toBe(false);
  });
});

describe("GswParticles off-frame chunks", () => {
  function idleHarness() {
    const pre = {
      ...emitter(1, 20),
      amount: 40,
      fixed_fps: 30,
      f: { ...emitter(1, 20).f, pre_process_time: 2, lifetime: 2 },
    };
    const start = JSON.stringify({
      ids: [1],
      emitters: [pre],
      materials: [material(20, 1, false)],
    });
    const a = host([start]);
    const b = host([start]);
    const plain = new GswParticles();
    const pending = new Set<() => void>();
    let clock = 0;
    const uploaded = vi.fn();
    const paced = new GswParticles(
      {
        sliceMs: 6,
        now: () => clock,
        idle: {
          sliceMs: 8,
          schedule: (run) => {
            pending.add(run);
            return () => pending.delete(run);
          },
        },
      },
      uploaded,
    );
    // Load the simulation before stepping so each clock/shader unit has a deterministic cost.
    paced.syncOnly(a.g);
    const held = Reflect.get(paced, "held") as Map<number, { sim: object }>;
    const sim = held.get(1)!.sim;
    const methods = sim as { shade(...args: unknown[]): void };
    const timing = Reflect.get(sim, "clock") as {
      processClock(delta: number): number;
    };
    const clockStep = timing.processClock.bind(timing);
    vi.spyOn(timing, "processClock").mockImplementation((dt) => {
      clock++;
      return clockStep(dt);
    });
    const shade = methods.shade.bind(sim);
    vi.spyOn(methods, "shade").mockImplementation((...args) => {
      // Burst shaders cost one unit; ordinary frame passes are charged by processClock.
      if (Reflect.get(timing, "burst") !== null) clock++;
      shade(...args);
    });
    const update = vi.spyOn(
      Reflect.get(sim, "constructor").prototype,
      "update",
    );
    const run = () => {
      expect(pending.size).toBe(1);
      const task = [...pending][0];
      pending.delete(task);
      const before = clock;
      task();
      expect(clock - before).toBeLessThanOrEqual(8);
    };
    return {
      paced,
      plain,
      a,
      b,
      pending,
      run,
      uploaded,
      update,
      sim,
      clock: () => clock,
    };
  }

  it("converges a paused stream using bounded macrotasks and stops when settled", () => {
    const h = idleHarness();
    h.paced.step(h.a.g);
    h.plain.step(h.b.g);
    expect(h.clock()).toBeLessThanOrEqual(6);
    expect(h.paced.settling).toBe(true);
    expect(h.uploaded).not.toHaveBeenCalled(); // Scheduling never advances inside step.
    const updates = h.update.mock.calls.length;
    let chunks = 0;
    while (h.pending.size) {
      h.run();
      chunks++;
      expect(chunks).toBeLessThan(1000);
    }
    expect(h.paced.settling).toBe(false);
    expect(h.uploaded).toHaveBeenCalledOnce();
    expect(h.update.mock.calls.length).toBe(updates);
    expect(h.paced.evidence.sim_steps).toBe(h.plain.evidence.sim_steps);
    expect(h.paced.burstParticlePassesRemaining).toBe(0);
    expect(h.a.sets).toEqual([1, 1]);
    h.update.mockRestore();
  });

  it("interleaves frame updates and idle advances without double-stepping", () => {
    const h = idleHarness();
    for (let frame = 0; frame < 3; frame++) {
      h.paced.step(h.a.g);
      h.plain.step(h.b.g);
      if (h.pending.size) h.run();
    }
    // Three updates each for paced and plain, irrespective of how many idle chunks ran.
    expect(h.update).toHaveBeenCalledTimes(6);
    while (h.pending.size) h.run();
    expect(h.update).toHaveBeenCalledTimes(6);
    expect(h.paced.evidence.sim_steps).toBe(h.plain.evidence.sim_steps);
    h.update.mockRestore();
  });

  it("cancels on dispose, even if a cancelled callback is delivered", () => {
    const h = idleHarness();
    h.paced.step(h.a.g);
    const late = [...h.pending][0];
    const before = h.clock();
    h.paced.dispose();
    expect(h.pending.size).toBe(0);
    late();
    expect(h.clock()).toBe(before);
    expect(h.uploaded).not.toHaveBeenCalled();
    h.update.mockRestore();
  });

  it("cancels on context loss and resumes after restore", () => {
    const h = idleHarness();
    h.paced.step(h.a.g);
    h.paced.pauseIdle(true);
    expect(h.pending.size).toBe(0);
    const before = h.clock();
    h.paced.pauseIdle(false);
    expect(h.clock()).toBe(before);
    h.paced.settle(h.a.g);
    while (h.pending.size) h.run();
    expect(h.paced.settling).toBe(false);
    h.update.mockRestore();
  });

  it("does no idle work while hidden and resumes from a visible frame", () => {
    const hidden = vi.spyOn(document, "hidden", "get").mockReturnValue(false);
    const h = idleHarness();
    try {
      h.paced.step(h.a.g);
      h.plain.step(h.b.g);
      const late = [...h.pending][0];
      const before = h.clock();
      hidden.mockReturnValue(true);
      document.dispatchEvent(new Event("visibilitychange"));
      expect(h.pending.size).toBe(0);
      // Context restoration must not resume work on a hidden page.
      h.paced.pauseIdle(true);
      h.paced.pauseIdle(false);
      for (let dispatch = 0; dispatch < 100; dispatch++) late();
      expect(h.clock()).toBe(before);
      expect(h.pending.size).toBe(0);
      expect(h.uploaded).not.toHaveBeenCalled();
      expect(h.paced.settling).toBe(true);

      hidden.mockReturnValue(false);
      document.dispatchEvent(new Event("visibilitychange"));
      expect(h.clock()).toBe(before);
      expect(h.pending.size).toBe(0); // Wait until the client presents another frame.
      h.paced.settle(h.a.g);
      expect(h.pending.size).toBe(1);
      const resumed = [...h.pending];
      late();
      expect([...h.pending]).toEqual(resumed);
      while (h.pending.size) h.run();
      expect(h.paced.settling).toBe(false);
      expect(h.paced.evidence.sim_steps).toBe(h.plain.evidence.sim_steps);
      expect(h.update).toHaveBeenCalledTimes(2); // Idle chunks never add frame updates.
    } finally {
      h.paced.dispose();
      h.update.mockRestore();
      hidden.mockRestore();
    }
  });

  it("never schedules idle work when a burst starts on a hidden page", () => {
    const hidden = vi.spyOn(document, "hidden", "get").mockReturnValue(true);
    const h = idleHarness();
    try {
      h.paced.step(h.a.g);
      expect(h.paced.settling).toBe(true);
      expect(h.pending.size).toBe(0);
      h.paced.pauseIdle(true);
      hidden.mockReturnValue(false);
      document.dispatchEvent(new Event("visibilitychange"));
      h.paced.settle(h.a.g);
      expect(h.pending.size).toBe(0); // Visibility cannot clear the context-loss pause.
      h.paced.pauseIdle(false);
      h.paced.settle(h.a.g);
      expect(h.pending.size).toBe(1);
    } finally {
      h.paced.dispose();
      h.update.mockRestore();
      hidden.mockRestore();
    }
  });
});

describe("GswParticles static mode", () => {
  function setup(
    oneShot = false,
    preprocess = 0,
    paced = false,
    on = true,
    sabotage: "static-steps-anyway" | "static-never-expires" | null = null,
    initiallyEmitting = true,
  ) {
    const e = emitter(1, 20);
    e.one_shot = oneShot;
    e.emitting = initiallyEmitting;
    e.fixed_fps = 30;
    e.f.pre_process_time = preprocess;
    const m = material(20, 1, false);
    m.uniforms = {
      gravity: [0, 20, 0],
      initial_linear_velocity_min: 30,
    } as typeof m.uniforms;
    const messages = [
      JSON.stringify({ ids: [1], emitters: [e], materials: [m] }),
    ];
    const taken: Float32Array[] = [];
    let time = 0;
    let clock = 0;
    const pending = new Set<() => void>();
    const pacing = paced
      ? {
          sliceMs: 3,
          now: () => clock++,
          idle: {
            sliceMs: 3,
            schedule: (run: () => void) => {
              pending.add(run);
              return () => {
                pending.delete(run);
              };
            },
          },
        }
      : UNPACED_PARTICLES;
    const p = new GswParticles(
      pacing,
      () => {},
      on,
      () => time,
      sabotage,
    );
    const g: ParticlesHost = {
      particles_sync: () => messages.shift() ?? "",
      shader_time: () => time,
      particles_set: (_id, data) => taken.push(data.slice()),
    };
    const config: GodotGpuEmitterConfig = {
      emitting: true,
      amount: e.amount,
      amountRatio: 1,
      lifetime: 1,
      oneShot,
      preProcessTime: preprocess,
      explosiveness: 0,
      randomness: 0,
      speedScale: 1,
      fixedFps: 30,
      interpolate: false,
      fractionalDelta: false,
      localCoords: false,
      drawOrder: "index",
      interpToEnd: 0,
      emissionTransform: e.f.emission_transform,
      emitterVelocity: e.f.emitter_velocity,
      seed: e.seed,
      material: {
        emissionShape: "point",
        flags: ["disable_z"],
        uniforms: m.uniforms,
        curves: {},
      },
    };
    return {
      p,
      g,
      taken,
      pending,
      config,
      send: (emitters: unknown[], materials: unknown[]) => {
        messages.push(JSON.stringify({ ids: [1], emitters, materials }));
      },
      time: (t: number) => {
        time = t;
      },
      change: (over: Partial<typeof e>) => {
        Object.assign(e, over);
        e.version++;
        messages.push(
          JSON.stringify({ ids: [1], emitters: [e], materials: [] }),
        );
      },
    };
  }

  function assertHeld(h: ReturnType<typeof setup>) {
    h.p.step(h.g);
    const steps = h.p.evidence.sim_steps;
    expect(h.taken[0].some((v) => v !== 0)).toBe(true);
    for (const t of [0.1, 1, 10]) {
      h.time(t);
      h.p.step(h.g);
      expect(h.p.settle(h.g)).toBe(false);
    }
    expect(h.taken).toHaveLength(1);
    expect(h.p.evidence.sim_steps).toBe(steps);
    expect(h.p.settling).toBe(false);
  }

  it("holds a constant uploaded buffer and does no further simulation or uploads", () => {
    assertHeld(setup());
  });

  it("the static-steps-anyway sabotage fails the held-buffer acceptance", () => {
    expect(() =>
      assertHeld(setup(false, 0, false, true, "static-steps-anyway")),
    ).toThrow();
  });

  function assertExpired(h: ReturnType<typeof setup>) {
    h.p.step(h.g);
    h.time(2);
    h.p.step(h.g);
    expect(h.taken.at(-1)!.every((v) => v === 0)).toBe(true);
    expect(h.taken).toHaveLength(2);
  }

  it("the static-never-expires sabotage fails the expiry acceptance", () => {
    assertExpired(setup(true));
    expect(() =>
      assertExpired(setup(true, 0, false, true, "static-never-expires")),
    ).toThrow();
  });

  it.each([
    [false, 0],
    [true, 0],
    [false, 100],
    [true, 0.2],
  ] as const)("matches the GPU emitter warmed by the shared time (oneShot=%s, preprocess=%s)", (oneShot, preprocess) => {
    const h = setup(oneShot, preprocess);
    h.p.step(h.g);
    const sim = new GodotGpuEmitter({
      ...h.config,
      preProcessTime: staticWarmSeconds({
        preprocess,
        lifetime: h.config.lifetime,
        oneShot,
      }),
    });
    sim.update(0, 0);
    const expected = new Float32Array(h.config.amount * 16);
    sim.pack(expected);
    expect(h.taken).toEqual([expected]);
  });

  it.each([
    0, 1,
  ])("retires a one-shot after its burst window (explosiveness=%s)", (explosiveness) => {
    const h = setup(true);
    h.change({ f: { ...emitter(1, 20).f, explosiveness } });
    h.p.step(h.g);
    h.p.step(h.g);
    const count = h.taken.length;
    h.time(2 - explosiveness - 0.001);
    h.p.step(h.g);
    expect(h.taken).toHaveLength(count);
    h.time(2 - explosiveness);
    h.p.step(h.g);
    expect(h.taken).toHaveLength(count + 1);
    expect(h.taken.at(-1)!.every((v) => v === 0)).toBe(true);
    h.time(10);
    h.p.step(h.g);
    expect(h.taken).toHaveLength(count + 1);
  });

  it("observes expiry on a present without a new transaction, with no expiry task", () => {
    const h = setup(true);
    h.p.step(h.g);
    h.time(5);
    expect(h.pending.size).toBe(0);
    expect(h.taken).toHaveLength(1);
    expect(h.p.expire(h.g)).toBe(true);
    expect(h.taken[1].every((v) => v === 0)).toBe(true);
    expect(h.p.expire(h.g)).toBe(false);
  });

  it("re-warms a restarted one-shot and gives it a fresh expiry window", () => {
    const h = setup(true);
    h.p.step(h.g);
    const warm = h.taken[0];
    h.time(3);
    h.p.step(h.g);
    h.change({ restarts: 1 });
    h.p.step(h.g);
    expect(h.taken).toHaveLength(3);
    expect(h.taken[2]).toEqual(warm);
    h.time(4.99);
    h.p.step(h.g);
    expect(h.taken).toHaveLength(3);
    h.time(5);
    h.p.step(h.g);
    expect(h.taken[3].every((v) => v === 0)).toBe(true);
  });

  it.each([
    "start",
    "restart",
  ])("expires after a %s while the material is suspended", (edge) => {
    const h = setup(true, 0, false, true, null, edge === "restart");
    h.p.step(h.g);
    h.send([], [material(20, 2, true)]);
    h.p.step(h.g);
    h.time(1);
    h.change({ emitting: true, restarts: edge === "restart" ? 1 : 0 });
    h.p.step(h.g);
    h.time(1.1);
    h.send([], [material(20, 2, false)]);
    h.p.step(h.g);
    expect(h.taken.at(-1)!.some((v) => v !== 0)).toBe(true);
    const count = h.taken.length;
    h.time(2.999);
    h.p.step(h.g);
    expect(h.taken).toHaveLength(count);
    h.time(3);
    h.p.step(h.g);
    expect(h.taken).toHaveLength(count + 1);
    expect(h.taken.at(-1)!.every((v) => v === 0)).toBe(true);
  });

  it("holds across per-frame emission transforms and velocities, then restarts with current inputs", () => {
    const h = setup();
    h.p.step(h.g);
    const steps = h.p.evidence.sim_steps;
    const f = emitter(1, 20).f;
    for (let frame = 1; frame <= 30; frame++) {
      f.emission_transform[9] = frame * 2;
      h.change({ f: structuredClone(f) });
      h.time(frame / 60);
      h.p.step(h.g);
      f.emitter_velocity[0] = frame;
      h.change({ f: structuredClone(f) });
      h.p.step(h.g);
      expect(h.p.evidence.sim_steps).toBe(steps);
      expect(h.taken).toHaveLength(1);
      expect(h.p.settling).toBe(false);
    }
    h.change({ restarts: 1 });
    h.p.step(h.g);
    const expected = setup();
    expected.change({ f });
    expected.p.step(expected.g);
    expected.p.step(expected.g);
    expect(h.taken.at(-1)).toEqual(expected.taken.at(-1));
  });

  it.each([
    false,
    true,
  ])("holds across operation-only updates and still re-warms on restart (paced=%s)", (paced) => {
    const h = setup(false, 0, paced);
    const finishWarm = () => {
      let chunks = 0;
      while (h.pending.size) {
        const task = [...h.pending][0];
        h.pending.delete(task);
        task();
        expect(++chunks).toBeLessThan(1000);
      }
      expect(h.p.settling).toBe(false);
    };
    h.p.step(h.g);
    finishWarm();
    const steps = h.p.evidence.sim_steps;
    const uploads = h.taken.length;
    const warm = h.taken.at(-1);
    const assertUnchanged = () => {
      expect(h.p.evidence.sim_steps).toBe(steps);
      expect(h.taken).toHaveLength(uploads);
      expect(h.p.settling).toBe(false);
      expect(h.pending.size).toBe(0);
    };
    for (let counter = 1; counter <= 30; counter++) {
      h.change({ emits: counter });
      h.time(counter / 60);
      h.p.step(h.g);
      assertUnchanged();
    }
    for (let counter = 1; counter <= 30; counter++) {
      h.change({
        process_requests: counter,
        f: { ...emitter(1, 20).f, request_process_time: counter / 10 },
      });
      h.time((30 + counter) / 60);
      h.p.step(h.g);
      assertUnchanged();
      expect(h.p.evidence.process_requests).toBe(counter);
    }
    // Repeated counter values are adopted, so they are not counted again on a version bump.
    h.change({});
    h.p.step(h.g);
    assertUnchanged();
    expect(h.p.evidence.process_requests).toBe(30);
    h.change({ restarts: 1 });
    h.p.step(h.g);
    finishWarm();
    expect(h.p.evidence.restarts).toBe(1);
    expect(h.p.evidence.sim_steps).toBeGreaterThan(steps);
    expect(h.taken.length).toBeGreaterThan(uploads);
    expect(h.taken.at(-1)).toEqual(warm);
    h.p.dispose();
  });

  it("still replays process requests in live mode", () => {
    const h = setup(false, 0, false, false);
    const request = vi.spyOn(GodotGpuEmitter.prototype, "requestProcess");
    try {
      h.p.step(h.g);
      h.change({
        process_requests: 1,
        f: { ...emitter(1, 20).f, request_process_time: 0.75 },
      });
      h.p.step(h.g);
      expect(request).toHaveBeenCalledExactlyOnceWith(0.75);
      expect(h.p.evidence.process_requests).toBe(1);
    } finally {
      request.mockRestore();
      h.p.dispose();
    }
  });

  it("turns on for current emitters and resumes live simulation from a fresh start", () => {
    const h = setup(false, 0, false, false);
    h.p.step(h.g);
    h.time(0.5);
    h.p.step(h.g);
    h.p.setStaticParticles(true);
    expect(h.p.settle(h.g)).toBe(true);
    const warm = setup();
    warm.p.step(warm.g);
    expect(h.taken.at(-1)).toEqual(warm.taken[0]);
    h.p.setStaticParticles(false);
    expect(h.p.settle(h.g)).toBe(true);
    const fresh = setup(false, 0, false, false);
    fresh.p.step(fresh.g);
    expect(h.taken.at(-1)).toEqual(fresh.taken[0]);
    h.time(0.6);
    h.p.step(h.g);
    h.time(0.7);
    h.p.step(h.g);
    expect(h.taken.at(-1)).not.toEqual(fresh.taken[0]);
  });

  it("paces a long static warm and finishes it off-frame, then parks", () => {
    const h = setup(false, 400, true);
    h.change({
      f: { ...emitter(1, 20).f, lifetime: 400, pre_process_time: 400 },
    });
    h.p.step(h.g);
    h.p.step(h.g);
    expect(h.p.settling).toBe(true);
    expect(h.taken[0].every((v) => v === 0)).toBe(true);
    let chunks = 0;
    while (h.pending.size) {
      const task = [...h.pending][0];
      h.pending.delete(task);
      task();
      expect(++chunks).toBeLessThan(50000);
    }
    expect(chunks).toBeGreaterThan(10);
    expect(h.p.settling).toBe(false);
    expect(h.taken.at(-1)!.some((v) => v !== 0)).toBe(true);
    const steps = h.p.evidence.sim_steps;
    h.time(10);
    h.p.step(h.g);
    expect(h.p.evidence.sim_steps).toBe(steps);
    expect(h.pending.size).toBe(0);
  });

  it("re-warms on reconfiguration and clears an emitter stopped by the host", () => {
    const h = setup();
    h.p.step(h.g);
    const first = h.taken[0];
    h.change({ seed: 100 });
    h.p.step(h.g);
    expect(h.taken).toHaveLength(2);
    expect(h.taken[1]).not.toEqual(first);
    h.change({ emitting: false });
    h.p.step(h.g);
    expect(h.taken[2].every((v) => v === 0)).toBe(true);
    h.change({ emitting: true });
    h.p.step(h.g);
    expect(h.taken[3]).toEqual(h.taken[1]);
  });

  it("does not renew the first-sight expiry window when static mode turns on", () => {
    const h = setup(true, 0, false, false);
    h.p.step(h.g);
    h.time(3);
    h.p.setStaticParticles(true);
    h.p.step(h.g);
    expect(h.taken.at(-1)!.every((v) => v === 0)).toBe(true);
    expect(h.p.settling).toBe(false);
  });

  // Recorded gate8-pt inputs and FNV-1a of each upload from the pre-option implementation.
  // The recording digest and source commit pin the golden's provenance independently of this class.
  // Changes overlay the initial emitter (including its float fields), never the preceding step.
  // drawCalls retains the per-step executor observations; this unit test covers the upload boundary.
  it.each([
    undefined,
    false,
  ])("matches recorded PM6b instance bytes from the base (staticParticles=%s)", (on) => {
    const p = new GswParticles(undefined, undefined, on);
    let uploadCount = 0;
    for (const frame of baseGolden.frames) {
      const uploads: number[][] = [];
      const message =
        frame === baseGolden.frames[0]
          ? baseGolden.initial
          : {
              ids: baseGolden.initial.ids,
              materials: [],
              emitters: frame.changes.map((change) => {
                const initial = baseGolden.initial.emitters.find(
                  (e) => e.id === change.id,
                )!;
                return {
                  ...initial,
                  ...change,
                  f: { ...initial.f, ...change.f },
                };
              }),
            };
      p.step({
        particles_sync: () => JSON.stringify(message),
        shader_time: () => frame.time,
        particles_set: (id, data) => {
          let hash = 0x811c9dc5;
          const bytes = new Uint8Array(
            data.buffer,
            data.byteOffset,
            data.byteLength,
          );
          for (const byte of bytes)
            hash = Math.imul(hash ^ byte, 0x01000193) >>> 0;
          uploads.push([id, data.length, hash]);
        },
      });
      expect(uploads).toEqual(frame.uploads);
      uploadCount += uploads.length;
    }
    expect(baseGolden.base).toBe("b456d2b366174bcda053cf5f29e770bbfdafdd9a");
    expect(baseGolden.frames).toHaveLength(120);
    expect(uploadCount).toBe(1063);
    p.dispose();
  });
});

describe("particle program clocks", () => {
  const code =
    "shader_type particles; uniform float size=5.0; uniform sampler2D ramp; void process(){ CUSTOM.x=size; }";
  const meta = {
    hash: "abc",
    shader: "10",
    code,
    withheld: false,
    linear: false,
    textures: { ramp: { id: 5, hash: "rf" } },
  };
  const custom = { ...material(20, 1, false), builtin: null, program: meta };
  const message = (emitters: unknown[], materials: unknown[], ids = [1]) =>
    JSON.stringify({ emitters, materials, ids });
  function setup(
    messages: string[],
    staticMode = false,
    seconds?: () => number,
  ) {
    const { g, sets } = host(messages);
    const events: {
      id: number;
      steps: number;
      visible: boolean;
      batch: {
        steps: Record<string, number[]>[];
        uniforms: Record<string, number[]>;
        samplers: Record<string, { id: number; bits: number }>;
        copy: { align: number; remainder: number; inverse: number[] };
      };
    }[] = [];
    const begin = vi.fn(() => "");
    const release = vi.fn();
    const drop = vi.fn();
    const texture = vi.fn<NonNullable<ParticlesHost["particles_texture"]>>(
      () => true,
    );
    const freeState = vi.fn();
    const retain = vi.fn();
    const unpin = vi.fn();
    const status = vi.fn(() => "ready");
    Object.assign(g, {
      particles_begin: begin,
      particles_status: status,
      particles_free_program: release,
      particles_free_texture: drop,
      particles_texture: texture,
      particles_free_state: freeState,
      particles_retain_texture: retain,
      particles_release_texture: unpin,
      particles_queue: (
        id: number,
        steps: number,
        visible: boolean,
        json: string,
      ) => events.push({ id, steps, visible, batch: JSON.parse(json) }),
    });
    return {
      p: new GswParticles(UNPACED_PARTICLES, () => {}, staticMode, seconds),
      retain,
      unpin,
      freeState,
      g,
      events,
      begin,
      release,
      drop,
      texture,
      status,
      sets,
    };
  }
  it("waits for code, link and texture, then applies changed uniforms, restart and program changes", () => {
    const e = emitter(1, 20);
    const { p, g, events, begin, status, texture, release, drop, sets } = setup(
      [
        message([e], [{ ...custom, program: { ...meta, code: null } }]),
        message([], [custom]),
        message([], [{ ...custom, uniforms: { size: 8 } }]),
        message([{ ...e, restarts: 1 }], []),
        message([], [{ ...custom, program: { ...meta, hash: "new" } }]),
        message([], [], []),
      ],
    );
    p.step(g);
    expect(begin).not.toHaveBeenCalled();
    status.mockReturnValueOnce("");
    p.step(g);
    texture.mockReturnValueOnce(false);
    p.settle(g);
    expect(events).toHaveLength(0);
    p.settle(g);
    expect(events[0].batch.uniforms.size).toEqual([5]);
    expect(events[0].batch.samplers.ramp).toMatchObject({ id: 5, bits: 3 });
    p.step(g);
    expect(events[1].batch.uniforms.size).toEqual([8]);
    expect(events[1].batch.steps[0].clear).toEqual([0]);
    p.step(g);
    expect(events[2].batch.steps[0].clear).toEqual([1]);
    p.step(g);
    expect(events[3].batch.steps[0].clear).toEqual([1]);
    expect(begin).toHaveBeenCalledTimes(2);
    expect(release).toHaveBeenCalledTimes(1);
    p.step(g);
    expect(drop).toHaveBeenCalledWith("rf");
    expect(sets).toEqual([]);
  });
  it("binds renamed values and sampler hints and linearizes only source color defaults", () => {
    const program = {
      ...meta,
      code: `shader_type particles;
        uniform float length;
        uniform vec4 tint : source_color = vec4(0.5,0.5,0.5,0.5);
        uniform sampler2D precise : filter_nearest, repeat_disable;
        uniform vec2 weights[2];
        void process(){ COLOR = tint * length * texture(precise, weights[0]); }`,
      textures: { precise: meta.textures.ramp },
      linear: true,
    };
    const { p, g, events } = setup([
      message(
        [emitter(1, 20)],
        [{ ...custom, program, uniforms: { length: 4 } }],
      ),
      message(
        [],
        [{ ...custom, program, uniforms: { tint: [0.25, 0.25, 0.25, 1] } }],
      ),
    ]);
    p.step(g);
    p.step(g);
    const { uniforms, samplers } = events[0].batch;
    expect(uniforms.particle_user0length).toEqual([4]);
    expect(uniforms.weights).toEqual([0, 0, 0, 0]);
    expect(uniforms.tint[0]).toBeCloseTo(0.214041, 5);
    expect(uniforms.tint[3]).toBe(0.5);
    expect(samplers.particle_user0precise).toEqual({
      id: 5,
      hash: "rf",
      bits: 0,
    });
    expect(events[1].batch.uniforms.tint).toEqual([0.25, 0.25, 0.25, 1]);
    expect(events[1].batch.uniforms.particle_user0length).toEqual([0]);
  });
  it.each([
    true,
    false,
  ])("shares a released RF texture with a late linear program (float linear %s)", (filterable) => {
    const nearest = {
      ...custom,
      program: {
        ...meta,
        hash: "nearest",
        code: code.replace("ramp;", "ramp : filter_nearest;"),
      },
    };
    const second = { ...custom, id: 21 };
    const { p, g, status, texture, events, drop } = setup([
      message([emitter(1, 20), emitter(2, 21)], [nearest, second], [1, 2]),
    ]);
    let pixels = true;
    const uploads: string[] = [];
    const needed = new Set<string>();
    const request = vi.fn((hash: string) => {
      if (!filterable) needed.add(hash);
      return filterable;
    });
    Object.assign(g, { particles_request_linear: request });
    texture.mockImplementation(
      (_id: number, _hash: string, linear: boolean) => {
        if (!pixels) return false;
        uploads.push(linear && !filterable ? "RGBA16F" : "RGBA32F");
        pixels = false;
        return true;
      },
    );
    status.mockReturnValueOnce("ready").mockReturnValueOnce("");
    p.step(g);
    expect(events.map((e) => e.id)).toEqual([1]);
    expect(uploads).toEqual(["RGBA32F"]);
    p.consumed();
    p.settle(g);
    p.settle(g);
    expect([...needed]).toEqual(filterable ? [] : ["rf"]);
    if (needed.delete("rf")) {
      pixels = true;
      p.step(g);
    }
    expect(p.settling).toBe(false);
    expect(events.some((e) => e.id === 2 && e.visible)).toBe(true);
    expect(uploads).toEqual(filterable ? ["RGBA32F"] : ["RGBA32F", "RGBA16F"]);
    expect(request).toHaveBeenCalledTimes(1);
    expect(drop).not.toHaveBeenCalled();
  });
  it.each([
    { initial: 4, pre: 0, request: true, steps: 15 },
    { initial: 4, pre: 0.05, request: true, steps: 19 },
    { initial: 120000, pre: 0.05, request: true, steps: 17 },
    { initial: 4, pre: 0, request: false, steps: 2 },
  ])("handles an amount change and concurrent request $request (initial $initial, preprocess $pre)", ({
    initial,
    pre,
    request,
    steps,
  }) => {
    const e = emitter(1, 20);
    e.amount = initial;
    e.f.pre_process_time = pre;
    e.process_requests = 7;
    e.f.request_process_time = 0.4;
    const first = message([e], [custom]);
    e.amount = 5;
    if (request) e.process_requests++;
    const { p, g, events } = setup([first, message([e], [])]);
    p.step(g);
    p.consumed();
    p.step(g);
    expect([p.evidence.sim_steps, p.evidence.process_requests]).toEqual([
      steps,
      Number(request),
    ]);
    expect(events.at(-1)?.visible).toBe(true);
    p.consumed();
    p.step(g);
    expect(p.evidence.sim_steps).toBe(steps + 1);
  });
  it("relinks and waits for pixels after restore, then starts clear", () => {
    const { p, g, events, begin, texture, drop } = setup([
      message([emitter(1, 20)], [custom]),
    ]);
    p.step(g);
    expect(p.restored()).toBe(true);
    expect(begin).toHaveBeenCalledTimes(2);
    expect(drop).toHaveBeenCalledWith("rf");
    texture.mockReturnValueOnce(false);
    p.settle(g);
    expect(events).toHaveLength(1);
    p.settle(g);
    expect(events[1].batch.steps[0].clear).toEqual([1]);
  });
  function burst(amount = 120000) {
    const e = emitter(1, 20);
    e.amount = amount;
    e.f.pre_process_time = 0.1;
    return e;
  }
  it.each([
    120000, 210000,
  ])("shares one burst budget over applies before draw (%i)", (amount) => {
    const { p, g, events } = setup([message([burst(amount)], [custom])]);
    p.step(g);
    p.step(g);
    expect(events.reduce((n, e) => n + e.steps, 0)).toBe(1);
  });
  it("shares the budget with settle and finishes after a skipped draw without transactions", () => {
    const { p, g, events } = setup([message([burst()], [custom])]);
    p.step(g);
    const pending = p.settle(g);
    expect(events).toHaveLength(1);
    expect(pending).toBe(true);
    g.particles_pending = vi
      .fn()
      .mockReturnValueOnce(true)
      .mockReturnValue(false);
    p.consumed();
    expect(p.settle(g)).toBe(true);
    expect(events).toHaveLength(1);
    for (let i = 0; i < 12 && p.settling; i++) {
      p.consumed();
      p.settle(g);
    }
    expect(p.settling).toBe(false);
    expect(events.at(-1)?.visible).toBe(true);
  });
  it("still queues ordinary steps when a burst has spent the frame budget", () => {
    const { p, g, events } = setup([
      message([burst(210000), emitter(2, 20)], [custom], [1, 2]),
    ]);
    p.step(g);
    p.step(g);
    expect(events.map((e) => e.id)).toEqual([1, 2, 2]);
  });
  it("unpacks integer material flags into boolean vector components", () => {
    const flags = {
      ...custom,
      program: {
        ...meta,
        code: "shader_type particles; uniform bvec2 pair; uniform bvec3 triple; uniform bvec4 quad; void process(){}",
      },
      uniforms: { pair: 2, triple: 5, quad: 10 },
    };
    const { p, g, events } = setup([message([emitter(1, 20)], [flags])]);
    p.step(g);
    expect(events[0].batch.uniforms).toMatchObject({
      pair: [0, 1],
      triple: [1, 0, 1],
      quad: [0, 1, 0, 1],
    });
  });
  it.each([
    "seed",
    "lifetime",
  ])("rewarms once after a static %s change but ignores motion", (setting) => {
    const e = emitter(1, 20);
    const initial = message([e], [custom]);
    if (setting === "seed") e.seed = 27;
    else e.f.lifetime = 2;
    const changed = message([e], []);
    e.f.emission_transform[9] = 19;
    e.process_requests++;
    const { p, g, events } = setup([initial, changed, message([e], [])], true);
    p.step(g);
    p.step(g);
    expect(events).toHaveLength(2);
    p.step(g);
    expect(events).toHaveLength(2);
  });
  it.each([
    "material",
    "link",
    "code",
    "texture",
  ])("keeps the wire one-shot window through a late %s until restart", (late) => {
    let now = 0;
    const e = emitter(1, 20);
    e.one_shot = true;
    const first =
      late === "code"
        ? { ...custom, program: { ...meta, code: null } }
        : custom;
    const { p, g, events, status, texture } = setup(
      [
        message([e], [first]),
        message(
          [],
          late === "material" || late === "code"
            ? [{ ...custom, version: 2 }]
            : [],
        ),
        message([{ ...e, restarts: 1 }], []),
      ],
      true,
      () => now,
    );
    if (late === "link") status.mockReturnValueOnce("");
    if (late === "texture") texture.mockReturnValueOnce(false);
    p.step(g);
    now = 2.1;
    p.expire(g);
    now = 3;
    p.step(g);
    const before = late === "material" ? 1 : 0;
    expect(events.filter((x) => x.visible)).toHaveLength(before);
    p.step(g);
    expect(events.filter((x) => x.visible)).toHaveLength(before + 1);
  });
  const ordinary = (version: number) => ({
    ...custom,
    version,
    program: { ...meta, textures: { ramp: { id: 5 } } },
  });
  it.each([
    "remove",
    "reset",
    "restore",
  ])("discards pending bindings on %s", (action) => {
    const { p, g, events, freeState, retain } = setup([
      message([burst()], [ordinary(1)]),
      message([], [ordinary(2)]),
      message([], [], []),
    ]);
    p.step(g);
    p.step(g);
    expect(retain).toHaveBeenCalledTimes(1);
    freeState.mockClear();
    if (action === "remove") p.step(g);
    if (action === "reset") p.dispose();
    if (action === "restore") p.restored();
    expect(freeState).toHaveBeenCalledWith(1);
    expect(events).toHaveLength(1);
  });
  it("retires an ordinary sampler only after the draw consuming its final burst batch", () => {
    const { p, g, events, retain, unpin } = setup([
      message([burst()], [ordinary(1)]),
      message([], [ordinary(2)]),
    ]);
    p.step(g);
    p.step(g);
    expect(retain).toHaveBeenCalledTimes(1);
    for (let i = 0; i < 12 && p.settling; i++) {
      p.consumed();
      p.settle(g);
    }
    expect(events.at(-1)?.visible).toBe(true);
    expect(unpin).not.toHaveBeenCalled();
    p.consumed();
    expect(unpin).toHaveBeenCalledTimes(1);
  });
  it("expires a static one-shot during a multi-frame burst with a replacement and two applies before draw", () => {
    let now = 0;
    const e = burst();
    e.one_shot = true;
    const { p, g, events, retain, freeState } = setup(
      [message([e], [ordinary(1)]), message([], [ordinary(2)])],
      true,
      () => now,
    );
    p.step(g);
    p.step(g);
    expect(events).toHaveLength(1);
    expect(retain).toHaveBeenCalledTimes(1);
    p.consumed();
    p.settle(g);
    expect(events).toHaveLength(2);
    freeState.mockClear();
    now = 3;
    p.settle(g);
    expect(freeState).toHaveBeenCalledWith(1);
    expect(p.settling).toBe(false);
    expect(events).toHaveLength(2);
    expect(events.some((x) => x.visible)).toBe(false);
  });
  it("keeps a precise sampler alive through a queued burst setter", () => {
    const e = emitter(1, 20);
    e.amount = 150000;
    e.f.pre_process_time = 0.1;
    const { p, g, drop, events } = setup([
      message([e], [custom]),
      message([], [{ ...custom, program: { ...meta, textures: {} } }]),
    ]);
    p.step(g);
    p.consumed();
    p.step(g);
    expect(events[1].batch.samplers.ramp.id).toBe(5);
    expect(drop).not.toHaveBeenCalled();
    for (let i = 0; i < 8 && p.settling; i++) {
      p.consumed();
      p.settle(g);
    }
    expect(p.settling).toBe(false);
    p.consumed();
    p.step(g);
    expect(drop).toHaveBeenCalledWith("rf");
  });
  it("rotates burst turns across frames and shares a single link", () => {
    const ids = [1, 2, 3];
    const { p, g, events, begin } = setup([
      message(
        ids.map((id) => {
          const e = emitter(id, 20);
          e.amount = id === 2 ? 210000 : 120000;
          e.f.pre_process_time = 0.05;
          return e;
        }),
        [custom],
        ids,
      ),
    ]);
    p.step(g);
    expect(events.map((e) => e.id)).toEqual([1]);
    expect(events[0].visible).toBe(false);
    p.settle(g);
    expect(events.map((e) => e.id)).toEqual([1]);
    p.consumed();
    p.settle(g);
    p.consumed();
    p.settle(g);
    expect(events.map((e) => e.id)).toEqual(ids);
    for (let i = 0; i < 4 && p.settling; i++) {
      p.consumed();
      p.settle(g);
    }
    expect(p.settling).toBe(false);
    expect(begin).toHaveBeenCalledTimes(1);
    expect(events.filter((e) => e.visible).map((e) => e.id)).toEqual(ids);
    expect(events.filter((e) => e.visible).every((e) => e.steps === 2)).toBe(
      true,
    );
  });
  it("warms static emitters once and preserves ordinary one-shot expiry", () => {
    const e = emitter(1, 20);
    e.one_shot = true;
    e.f.lifetime = 0.02;
    const m = message([e], [custom]);
    const fixed = setup([m], true);
    fixed.p.step(fixed.g);
    fixed.p.step(fixed.g);
    expect(fixed.events).toHaveLength(1);
    const live = setup([m]);
    for (let i = 0; i < 8; i++) live.p.step(live.g);
    expect(live.events.at(-1)?.visible).toBe(false);
  });
  it("extracts both Transform2D basis columns for mat2 and keeps the mat3 origin", () => {
    const plane = [1, 2, 0, 3, 4, 0, 5, 6, 1];
    const program = {
      ...meta,
      code: `shader_type particles; uniform mat2 axes; uniform mat3 full;
        uniform mat2 pairs[2]; void process(){}`,
      forms: { axes: "transform2d", full: "transform2d" },
    };
    const pairs = [1, 2, 3, 4, 5, 6, 7, 8];
    const { p, g, events } = setup([
      message(
        [emitter(1, 20)],
        [{ ...custom, program, uniforms: { axes: plane, full: plane, pairs } }],
      ),
    ]);
    p.step(g);
    expect(events[0].batch.uniforms).toMatchObject({
      axes: [1, 2, 3, 4],
      full: plane,
      pairs,
    });
  });
  it.each([
    true,
    false,
  ])("respects packed colour stride and host conversion (linear %s)", (linear) => {
    const program = {
      ...meta,
      linear,
      code: `shader_type particles; uniform vec3 palette[2] : source_color;
        uniform vec4 tints[2] : source_color; uniform vec3 dirs[2];
        void process(){}`,
      forms: { palette: "packed_color_array", tints: "packed_color_array" },
    };
    const c = linear ? 0.21404114 : 0.5;
    const palette = [c, 0, 0, 1, 0, c, 0, 0.5];
    const dirs = [0.5, 0, 0, 0, 0.5, 0];
    const { p, g, events } = setup([
      message(
        [emitter(1, 20)],
        [{ ...custom, program, uniforms: { palette, tints: palette, dirs } }],
      ),
    ]);
    p.step(g);
    expect(events[0].batch.uniforms).toMatchObject({
      palette: [c, 0, 0, 0, c, 0],
      tints: palette,
      dirs,
    });
  });
  it("recopies a changed alignment without a simulation step", () => {
    const e = emitter(1, 20);
    e.fixed_fps = 10;
    e.f.pre_process_time = 0.01;
    const { p, g, events } = setup([
      message([{ ...e, align: 2 }], [custom]),
      message([{ ...e, version: 2, align: 3 }], []),
    ]);
    p.step(g);
    p.step(g);
    expect(events.map(({ steps, batch }) => [steps, batch.copy.align])).toEqual(
      [
        [1, 2],
        [0, 3],
      ],
    );
  });
  it("publishes a new copy remainder between fixed steps", () => {
    const e = emitter(1, 20);
    e.fixed_fps = 30;
    e.interpolate = true;
    const { p, g, events } = setup([message([e], [custom])]);
    for (let i = 0; i < 4; i++) p.step(g);
    expect(events.at(-1)?.steps).toBe(0);
    expect(events.at(-1)?.batch.copy.remainder).toBeGreaterThan(0.01);
  });
  it("recopies a changed inverse emission transform without a simulation step", () => {
    const e = emitter(1, 20);
    e.fixed_fps = 10;
    e.f.pre_process_time = 0.01;
    const initial = message([e], [custom]);
    e.f.emission_transform[9] = 7;
    const { p, g, events } = setup([initial, message([e], [])]);
    p.step(g);
    p.step(g);
    expect(events[1].steps).toBe(0);
    expect(events[1].batch.copy.inverse[12]).toBe(-7);
  });
  it("reports the translator message once per hash without linking", () => {
    const warn = vi.spyOn(console, "warn").mockImplementation(() => {});
    try {
      const program = {
        ...meta,
        code: "shader_type particles; varying float x;",
      };
      const { p, g, events, begin } = setup([
        message(
          [emitter(1, 20), emitter(2, 20)],
          [{ ...custom, program }],
          [1, 2],
        ),
      ]);
      p.step(g);
      expect(p.evidence.refused_programs).toEqual([
        { hash: "abc", reason: expect.stringContaining("varying") },
      ]);
      expect(warn).toHaveBeenCalledTimes(1);
      expect(begin).not.toHaveBeenCalled();
      expect(events).toEqual([]);
      expect(p.settling).toBe(false);
    } finally {
      warn.mockRestore();
    }
  });
  it("reports withheld shader IDs and refused hashes once without starting a clock", () => {
    const warn = vi.spyOn(console, "warn").mockImplementation(() => {});
    try {
      const { p, g, events, begin, status } = setup([
        message(
          [emitter(1, 20)],
          [
            {
              ...custom,
              program: { ...meta, hash: null, code: null, withheld: true },
            },
          ],
        ),
        message([], [custom]),
      ]);
      p.step(g);
      expect(begin).not.toHaveBeenCalled();
      status.mockReturnValue("driver log");
      p.step(g);
      p.step(g);
      expect(p.evidence.refused_programs).toEqual([
        { hash: "10", reason: "shader-withheld" },
        { hash: "abc", reason: "driver log" },
      ]);
      expect(warn).toHaveBeenCalledTimes(2);
      expect(events).toEqual([]);
    } finally {
      warn.mockRestore();
    }
  });
});

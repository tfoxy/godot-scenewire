import { describe, expect, it, vi } from "vitest";
import { GodotGpuEmitter, ParticleClock } from "../../src/godot/particles";
import type { ParticleFrameValues } from "../../src/godot/shaders";
import { burstConfig } from "./fixtures/godot-gpu-skip";

describe("Godot particle clock", () => {
  it.each([
    0, 30, 60,
  ])("matches CPU frame values at fixedFps=%s", (fixedFps) => {
    const config = burstConfig({
      emitting: false,
      amount: 7,
      amountRatio: 0.4,
      lifetime: 0.2,
      oneShot: true,
      preProcessTime: 0.08,
      fixedFps,
      speedScale: 1,
      randomness: 0.3,
      explosiveness: 0.2,
      seed: -7,
    });
    const frames: ParticleFrameValues[] = [];
    const cpuFrames: ParticleFrameValues[] = [];
    const clock = new ParticleClock(config, {
      step: (frame) => frames.push({ ...frame }),
    });
    const cpu = new GodotGpuEmitter(config);
    // The CPU material callback is also called for the optimized burst's real
    // passes. Its speculative planning passes must not reach this callback.
    const material = cpu as unknown as {
      process(frame: ParticleFrameValues): void;
    };
    const process = material.process.bind(material);
    const spy = vi.spyOn(material, "process").mockImplementation((frame) => {
      cpuFrames.push({ ...frame });
      process(frame);
    });
    try {
      const both = (fn: (e: typeof clock | GodotGpuEmitter) => void) => {
        fn(clock);
        fn(cpu);
      };
      const compare = () => {
        expect(cpuFrames).toEqual(frames);
        expect(cpu.stats.steps).toBe(frames.length);
        expect(clock.stats.steps).toBe(frames.length);
        expect(cpu.shaderTime).toBe(clock.shaderTime);
        expect(cpu.emitting).toBe(clock.emitting);
        expect(cpu.isInactive).toBe(clock.isInactive);
      };

      both((e) => e.update(0.05, 1));
      expect(frames).toEqual([]);
      both((e) => e.setEmitting(true));
      both((e) => e.update(0.05, 2));
      compare();
      const ft = 1 / (fixedFps || 30);
      expect(frames[0]).toEqual({
        emitting: true,
        cycle: 0,
        system_phase: ft / config.lifetime,
        prev_system_phase: 0,
        explosiveness: config.explosiveness,
        randomness: config.randomness,
        delta: ft,
        time: 2,
        amount_ratio: config.amountRatio,
        random_seed: config.seed >>> 0,
        emission_transform: config.emissionTransform,
        emitter_velocity: config.emitterVelocity,
        interp_to_end: config.interpToEnd,
        lifetime: config.lifetime,
        clear: true,
        total_particles: config.amount,
        use_fractional_delta: config.fractionalDelta,
      });
      expect(
        frames.slice(1).every((frame) => !frame.clear && frame.time === 2),
      ).toBe(true);

      both((e) => e.requestProcess(0.15));
      both((e) => e.update(0.05, 3));
      compare();
      expect(frames.some((frame) => frame.cycle > 0 && !frame.emitting)).toBe(
        true,
      );
      expect(clock.emitting).toBe(false);
      both((e) => e.update(0.3, 4));
      compare();
      expect(clock.isInactive).toBe(true);

      // Setters and catch-up slices queued behind a pre-process burst. Each
      // material has its own yield granularity but sees exactly the same steps.
      both((e) => e.restart());
      both((e) => e.setEmitting(true));
      const first = frames.length;
      both((e) => e.update(0.04, 5, () => true));
      expect(clock.settling).toBe(true);
      expect(cpu.settling).toBe(true);
      both((e) =>
        e.configure({
          ...config,
          amount: 9,
          fixedFps: fixedFps === 0 ? 30 : 0,
          localCoords: true,
          fractionalDelta: false,
          preProcessTime: 0,
          interpToEnd: 0.25,
          seed: 8,
        }),
      );
      both((e) => e.updateSlices(3, 0.05, 5, 5.15, () => true));
      both((e) => e.requestProcess(0.1));
      both((e) => e.restart());
      both((e) => e.setEmitting(true));
      both((e) => e.update(0.04, undefined, () => true));
      both((e) => e.advance());
      expect(clock.settling).toBe(false);
      expect(cpu.settling).toBe(false);
      compare();
      expect(frames[first].clear).toBe(true);
      expect(frames[first].cycle).toBe(0);
      expect(
        frames.some(
          (frame) =>
            frame.clear &&
            frame.total_particles === 9 &&
            frame.random_seed === 8,
        ),
      ).toBe(true);
      expect(frames.find((frame) => frame.total_particles === 9)).toMatchObject(
        {
          emission_transform: [1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0],
          use_fractional_delta: false,
          interp_to_end: 0.25,
        },
      );
      expect(clock.stats.restarts).toBe(2);
      expect(clock.stats.processRequests).toBe(2);
      expect(cpu.stats).toEqual(clock.stats);
    } finally {
      spy.mockRestore();
    }
  });
});

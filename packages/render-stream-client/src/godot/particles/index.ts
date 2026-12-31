// Copied from packages/effects/src/particles/index.ts at 735ee1d98.
export type { ParticleConfig, ParticleRenderConfig } from "./config";
export type {
  GodotCurveTexture,
  GodotGpuEmitterConfig,
  GodotGpuStats,
  GodotProcessMaterial,
} from "./godot-gpu";
export {
  GODOT_GPU_INSTANCE_FLOATS,
  GodotGpuEmitter,
  godotGpuApproximateFeatures,
  godotParticleHash,
  godotRandFromSeed,
} from "./godot-gpu";
export type { GodotRendererBackend } from "./godot-renderer";
export {
  DEFAULT_GODOT_RENDERER,
  linearizeParticleBaseColor,
  linearizesParticleColor,
  normalizeGodotRenderer,
  srgbToLinear,
} from "./godot-renderer";
export { INSTANCE_STRIDE, InstanceBuffer } from "./instance-buffer";
export type {
  ParticleInstancePackInput,
  ParticleInstanceTransform,
} from "./pack-instances";
export { frameGridFor, packParticleInstances } from "./pack-instances";
export {
  ParticleClock,
  type ParticleClockConfig,
  type ParticleClockHooks,
} from "./particle-clock";
export type { ParticleCurvePoint, ParticleGradientStop } from "./sampling";
export {
  normalizeParticleCurve,
  sampleParticleCurve,
  sampleParticleGradient,
  sampleParticleGradientInto,
} from "./sampling";
export {
  activeParticleCount,
  oneShotBurstSeconds,
  preprocessParticles,
  simulateParticles,
  staticOneShotExpired,
  staticWarmSeconds,
  warmStaticParticles,
} from "./simulate";
export type { Particle, ParticleSystemState } from "./state";
export {
  createParticleState,
  normalizeParticleConfig,
  normalizeParticleRenderConfig,
  particlesAreLive,
} from "./state";

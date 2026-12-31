import { GodotGpuEmitter } from "../../../../packages/render-stream-client/src/godot/particles/godot-gpu";
import {
  PARTICLE_COPY_FEEDBACK_OUTPUTS,
  PARTICLE_COPY_VERTEX_GLSL,
  transpileGodotParticleShader,
} from "../../../../packages/render-stream-client/src/godot/shaders/particle-shader";
import { encodePdl1, quad } from "./canvas-items-cases";

export interface FeedbackHarness {
  load(pdl: Uint8Array): void;
  particle_draw(
    draw: number,
    emitter: number,
    count: number,
    serial: number,
    x: number,
  ): void;
  begin_particle_program(id: number, definition: string): void;
  particle_status(id: number): string;
  particle_fixtures(): void;
  free_texture(id: number): void;
  upload_texture(
    id: number,
    width: number,
    height: number,
    rgba: Uint8Array,
  ): void;
  retain_particle_texture(
    emitter: number,
    binding: number,
    texture: number,
  ): void;
  release_particle_texture(emitter: number, binding: number): void;
  free_particle_state(emitter: number): void;
  particle_pins(): number;
  particle_range(
    first: number,
    count: number,
    size: number,
    serial: number,
  ): void;
  queue_particles(batch: string): void;
  particle_read(first: number, count: number): Float32Array;
  poll_programs(): string;
  execute(): string;
  gl_error(): number;
  context_state(): string;
}
const code = `shader_type particles;
uniform sampler2D half_data;
uniform sampler2D precise;
void start(){
    COLOR = vec4(float(NUMBER),float(RANDOM_SEED + 3u),texelFetch(half_data,ivec2(0,5),0).r,texelFetch(precise,ivec2(0,5),0).r);
    USERDATA3 = vec4(10.0);
    CUSTOM = vec4(0.0);
    TRANSFORM[3].x = float(INDEX);
}
void process(){
    USERDATA3.x += 1.0;
    CUSTOM += vec4(USERDATA3.x,1.0,RESTART ? 1.0 : 0.0,float(INDEX));
}`;
const frame = () =>
  new Promise<void>((resolve) => requestAnimationFrame(() => resolve()));
const identity = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1];

export async function feedback(h: FeedbackHarness, canvas: HTMLCanvasElement) {
  const translated = transpileGodotParticleShader(code);
  const def = {
    glsl: translated.glsl,
    outputs: translated.feedbackOutputs,
    copy: PARTICLE_COPY_VERTEX_GLSL,
    copy_outputs: PARTICLE_COPY_FEEDBACK_OUTPUTS,
  };
  const begin = async () => {
    h.begin_particle_program(1, JSON.stringify(def));
    h.begin_particle_program(
      2,
      JSON.stringify({ ...def, outputs: ["missing", ...def.outputs.slice(1)] }),
    );
    if (h.particle_status(1)) throw Error("link settled synchronously");
    for (let i = 0; i < 120; i++) {
      await frame();
      h.poll_programs();
      if (h.particle_status(1) && h.particle_status(2)) break;
    }
    if (h.particle_status(1) !== "ready")
      throw Error(h.particle_status(1) || "link timeout");
    if (!h.particle_status(2).includes("link failed"))
      throw Error("bad feedback varying accepted");
    h.particle_fixtures();
  };
  const step = {
    emitting: [1],
    clear: [1],
    total_particles: [3],
    random_seed: [4294967295],
    cycle: [2],
    system_phase: [0.9],
  };
  const submit = (
    steps: object[],
    split: number,
    serial: number,
    change?: () => void,
    canvasId = 17,
  ) => {
    h.queue_particles(
      JSON.stringify({
        id: 1,
        program: 1,
        binding: 1,
        amount: 3,
        steps,
        uniforms: {},
        samplers: {
          half_data: { id: canvasId, bits: 0 },
          [translated.samplers.find((s) => s.name === "precise")?.glslName ??
            "precise"]: { id: 18, bits: 0, hash: "rf" },
        },
        copy: { inverse: identity, remainder: 0, align: 0, split },
      }),
    );
    h.particle_range(2, 3, 5, serial);
    change?.();
    h.execute();
    return Array.from(h.particle_read(2, 3));
  };
  const expected = (passes: number, lifetime = false) => {
    // Inject the known process state directly so the comparison exercises only pack.
    const emitter: GodotGpuEmitter = Object.assign(
      Object.create(GodotGpuEmitter.prototype),
      {
        clock: {
          config: {
            localCoords: true,
            drawOrder: lifetime ? "lifetime" : "index",
          },
          phase: 0.5,
        },
        particles: [0, 1, 2].map((i) => ({
          active: true,
          xform: [1, 0, 0, 0, 1, 0, 0, 0, 1, i, 0, 0],
          velocity: [0, 0, 0],
          color: [6 + i, 2, 2.5, 1.00001],
          custom: [passes === 1 ? 11 : 23, passes, 1, i * passes],
        })),
      },
    );
    const out = new Float32Array(48);
    emitter.pack(out);
    return Array.from(out);
  };
  // Cache 17 on the draw unit, then update it in place after the RF upload.
  h.particle_fixtures();
  h.upload_texture(17, 1, 6, new Uint8Array(24));
  h.execute();
  await begin();
  const afterUpload = submit([step], 0, 10).slice(10, 12);
  // Cache a third texture so neither sampler can alias this upload, regardless
  // of the order in which the executor binds the samplers.
  h.upload_texture(19, 1, 6, new Uint8Array(24));
  submit([step], 0, 11);
  h.upload_texture(19, 1, 6, new Uint8Array(24).fill(255));
  const afterStep = submit([step], 0, 12, undefined, 19).slice(10, 12);
  h.particle_fixtures();
  const index = submit([step], 0, 1);
  const lifetime = submit([{ ...step, clear: [0], emitting: [0] }], 2, 2);
  h.particle_range(2, 3, 1025, 2);
  h.execute();
  const grown = Array.from(h.particle_read(2, 3));
  const mesh = quad(0, 0, 2, 2, { untextured: true });
  h.load(
    encodePdl1(
      {
        name: "two-particle-draws",
        width: 32,
        height: 8,
        format: "rgb10a2",
        clear: [0, 0, 0, 1],
        textures: [],
        meshes: [mesh, mesh],
        frames: [[{ xform: [1, 0, 0, 1, 0, 0], modulate: [1, 1, 1, 1] }]],
      },
      0,
    ),
  );
  h.particle_draw(0, 1, 3, 2, 4);
  h.particle_draw(1, 1, 3, 2, 12);
  h.execute();
  const pair = Array.from(h.particle_read(0, 6));
  h.particle_draw(1, 1, 3, 2, 20);
  h.execute();
  const moved = Array.from(h.particle_read(0, 6));
  const gl = canvas.getContext("webgl2")!;
  // Observe the actual old GL object, including when two uploads share a draw.
  const image = gl.texImage2D;
  const half: WebGLTexture[] = [];
  gl.texImage2D = new Proxy(image, {
    apply(target, receiver, args) {
      if (args[2] === gl.RGBA16F && args[3] === 1 && args[4] === 6)
        half.push(gl.getParameter(gl.TEXTURE_BINDING_2D));
      return Reflect.apply(target, receiver, args);
    },
  });
  const retained = [];
  for (const replace of [false, true]) {
    h.particle_fixtures();
    if (!replace) submit([step], 0, 4);
    // In the replacement case the original upload is still queued too.
    const first = submit([step], 0, 5, () => {
      h.retain_particle_texture(1, 1, 17);
      if (replace) h.upload_texture(17, 1, 6, new Uint8Array(24));
      else h.free_texture(17);
    });
    const last = submit([step], 0, 6);
    const original = half.at(-1);
    if (!original || !gl.isTexture(original))
      throw Error("old texture retired before consumption");
    const held = h.particle_pins();
    h.release_particle_texture(1, 1);
    if (gl.isTexture(original))
      throw Error("old texture still live after consumption");
    const released = h.particle_pins();
    const current = submit([step], 0, 7);
    retained.push({
      first: first[10],
      last: last[10],
      held,
      released,
      current: current[10],
    });
  }
  gl.texImage2D = image;
  h.retain_particle_texture(1, 1, 17);
  h.free_texture(17);
  h.execute();
  h.free_particle_state(1);
  const removed = h.particle_pins();
  h.particle_fixtures();
  submit([step], 0, 8);
  h.retain_particle_texture(1, 1, 17);
  h.free_texture(17);
  h.execute();
  const error = h.gl_error();
  const ext = canvas.getContext("webgl2")?.getExtension("WEBGL_lose_context");
  if (!ext) throw Error("missing loss extension");
  const event = (name: string) =>
    new Promise<void>((resolve) =>
      canvas.addEventListener(name, () => resolve(), { once: true }),
    );
  const lost = event("webglcontextlost");
  ext.loseContext();
  await lost;
  // Chromium records preventDefault when event dispatch finishes.
  await new Promise((resolve) => setTimeout(resolve, 0));
  h.context_state();
  const duringLoss = h.particle_pins();
  const restored = event("webglcontextrestored");
  ext.restoreContext();
  await restored;
  h.context_state();
  const lostPins = h.particle_pins();
  await begin();
  const reset = submit([step], 0, 3);
  return {
    afterUpload,
    afterStep,
    index,
    lifetime,
    grown,
    pair,
    moved,
    reset,
    retained,
    removed,
    lostPins,
    duringLoss,
    error,
    restoreError: h.gl_error(),
    one: expected(1),
    two: expected(2, true),
  };
}

import { describe, expect, it } from "vitest";
import {
  PARTICLE_COPY_FEEDBACK_OUTPUTS,
  PARTICLE_COPY_VERTEX_GLSL,
  PARTICLE_FRAME_UNIFORMS,
  transpileGodotParticleShader,
  UnsupportedShaderError,
} from "../../src/godot/shaders";

const translate = (body: string, declarations = "", start = "") =>
  transpileGodotParticleShader(`shader_type particles;
${declarations}
void start() { ${start} }
void process() { ${body} }`);

describe("particle step shader", () => {
  it("uses the engine's process layout and restart order", () => {
    const shader = translate(
      `COLOR = CUSTOM + USERDATA1 + USERDATA3 + USERDATA6;
      VELOCITY += ATTRACTOR_FORCE / MASS * DELTA;
      MASS = 2.0;
      TRANSFORM = EMISSION_TRANSFORM * TRANSFORM;
      ACTIVE = !COLLIDED && COLLISION_DEPTH < 1.0;
      VELOCITY += COLLISION_NORMAL + EMITTER_VELOCITY;
      CUSTOM = vec4(RESTART ? 1.0 : 0.0, TIME + LIFETIME, INTERPOLATE_TO_END, AMOUNT_RATIO);
      CUSTOM.x += float(NUMBER + INDEX + RANDOM_SEED);
      USERDATA3 = vec4(PI, TAU, E, 1.0);
      emit_subparticle(TRANSFORM, VELOCITY, COLOR, CUSTOM,
        FLAG_EMIT_POSITION | FLAG_EMIT_ROT_SCALE | FLAG_EMIT_VELOCITY | FLAG_EMIT_COLOR | FLAG_EMIT_CUSTOM);`,
      "",
      `if (RESTART_POSITION && RESTART_ROT_SCALE && RESTART_VELOCITY && RESTART_COLOR && RESTART_CUSTOM) {
        COLOR = vec4(1.0);
      }`,
    );
    expect(shader.glsl.startsWith("#version 300 es")).toBe(true);
    expect(shader.feedbackOutputs).toEqual([
      "out_color",
      "out_velocity_flags",
      "out_custom",
      "out_xform_1",
      "out_xform_2",
      "out_userdata1",
      "out_userdata3",
      "out_userdata6",
    ]);
    expect(shader.userdataSlots).toEqual([1, 3, 6]);
    expect(shader.glsl).toContain(
      "layout(location = 6) in highp vec4 userdata3;",
    );
    expect(shader.glsl).toContain("out_userdata3 = userdata3;");
    expect(shader.glsl).toContain("out_userdata3 = vec4(PI, TAU, E, 1.0);");
    expect(shader.approximateFeatures).toEqual([
      "COLLIDED",
      "COLLISION_NORMAL",
      "COLLISION_DEPTH",
      "ATTRACTOR_FORCE",
      "emit_subparticle",
    ]);
    for (const [name, type] of Object.entries(PARTICLE_FRAME_UNIFORMS))
      expect(shader.glsl).toContain(`uniform ${type} ${name};`);
    for (const text of [
      "out_color = out_custom + out_userdata1 + out_userdata3 + out_userdata6;",
      "out_velocity_flags.xyz += attractor_force / mass * local_delta;",
      "xform = emission_transform * xform;",
      "particle_active = !collided && collision_depth < 1.0;",
      "out_velocity_flags.xyz += collision_normal + emitter_velocity;",
      "out_custom = vec4(restart ? 1.0 : 0.0, time + lifetime, interp_to_end, amount_ratio);",
      "float(particle_number + index + random_seed)",
      "uint(1) | uint(2) | uint(4) | uint(8) | uint(16)",
      "restart_position && restart_rotation_scale && restart_velocity && restart_color && restart_custom",
      "const float PI =",
      "const float TAU =",
      "const float E =",
      "bool collided = false;",
      "vec3 attractor_force = vec3(0.0);",
      "uint p_flags) { return false; }",
    ])
      expect(shader.glsl).toContain(text);
    const order = [
      "flags &= ~PARTICLE_FLAG_STARTED;",
      "xform[3].xyz += out_velocity_flags.xyz * local_delta;",
      "uint index = uint(gl_VertexID);",
      "restart_phase *= (1.0 - explosiveness);",
      "uint particle_number = (flags >> PARTICLE_FRAME_SHIFT) * uint(total_particles) + index;",
      "if (restart && particle_active)",
      "if (particle_active)",
      "flags &= ~PARTICLE_FLAG_ACTIVE;",
      "out_velocity_flags.w = uintBitsToFloat(flags);",
    ].map((text) => shader.glsl.indexOf(text));
    expect(
      order.every(
        (position, i) => position >= 0 && (i === 0 || position > order[i - 1]),
      ),
    ).toBe(true);
  });

  it("allocates each USERDATA slot only when the program names it", () => {
    const slots = [1, 2, 3, 4, 5, 6];
    const shader = translate(
      slots.map((slot) => `USERDATA${slot} = vec4(${slot}.0);`).join("\n"),
    );
    expect(shader.userdataSlots).toEqual(slots);
    for (const slot of slots) {
      expect(shader.glsl).toContain(`out_userdata${slot} = vec4(${slot}.0);`);
      expect(shader.glsl).toContain(
        `layout(location = ${slot + 4}) in highp vec4 userdata${slot};`,
      );
    }
  });

  it.each([
    ["disable_force", "DISABLE_FORCE"],
    ["disable_velocity", "DISABLE_VELOCITY"],
    ["keep_data", "ENABLE_KEEP_DATA"],
    ["collision_use_scale", "USE_COLLISION_SCALE"],
  ])("maps render_mode %s", (mode, define) => {
    expect(translate("", `render_mode ${mode};`).glsl).toContain(
      `#define ${define}`,
    );
  });

  it("shares material metadata, maps collisions and preserves defaults", () => {
    const shader = translate(
      "float output = time + input; COLOR = tint + texture(color, vec2(output)); CUSTOM.x = float(hash(1U));",
      `uniform float time : hint_range(0.0, 2.0) = 1.5;
      uniform float input = 2.0;
      uniform vec4 tint : source_color;
      uniform vec3 axis = vec3(0.5);
      uniform bool enabled = true;
      uniform int samples[2];
      uniform sampler2D color : source_color, filter_nearest_mipmap, repeat_enable, hint_default_black;
      uint hash(uint seed) { return (seed << 13U) ^ seed; }`,
    );
    expect(shader.uniforms).toEqual([
      {
        name: "time",
        glslName: "particle_user0time",
        type: "float",
        instance: false,
        components: 1,
        integer: false,
        unset: [1.5],
      },
      {
        name: "input",
        glslName: "particle_user0input",
        type: "float",
        instance: false,
        components: 1,
        integer: false,
        unset: [2],
      },
      {
        name: "tint",
        type: "vec4",
        instance: false,
        components: 4,
        integer: false,
        unset: [0, 0, 0, 1],
      },
      {
        name: "axis",
        type: "vec3",
        instance: false,
        components: 3,
        integer: false,
        unset: [0.5, 0.5, 0.5],
      },
      {
        name: "enabled",
        type: "bool",
        instance: false,
        components: 1,
        integer: true,
        unset: [1],
      },
      {
        name: "samples",
        type: "int",
        arrayLength: 2,
        instance: false,
        components: 1,
        integer: true,
        unset: [0, 0],
      },
    ]);
    expect(shader.samplers).toEqual([
      {
        name: "color",
        glslName: "particle_user0color",
        filter: "nearest",
        mipmaps: true,
        repeat: true,
        default: "black",
      },
    ]);
    expect(shader.glsl).toContain(
      "float particle_user0output = particle_user0time + particle_user0input;",
    );
    expect(shader.glsl).toContain(
      "texture(particle_user0color, vec2(particle_user0output))",
    );
    expect(shader.glsl).toContain(
      "uint particle_user0hash(uint particle_user0seed)",
    );
    expect(shader.glsl).toContain("float(particle_user0hash(1U))");
    expect(shader.glsl).toContain("uniform sampler2D particle_user0color;");
  });

  it("uses matrix identity and scalar diagonal defaults", () => {
    const shader = translate(
      "",
      "uniform mat2 basis; uniform mat2 scaled = mat2(2.0);",
    );
    expect(shader.uniforms.map(({ unset }) => unset)).toEqual([
      [1, 0, 0, 1],
      [2, 0, 0, 2],
    ]);
  });

  it("uses high precision floating-point texture samples", () => {
    const shader = translate(
      "COLOR = texture(path, vec2(0.5));",
      "uniform sampler2D path;",
    );
    expect(shader.glsl).toContain("precision highp sampler2D;");
    expect(shader.glsl.indexOf("precision highp sampler2D;")).toBeLessThan(
      shader.glsl.indexOf("uniform sampler2D path;"),
    );
  });

  it("accounts for uniforms with either array spelling", () => {
    const shader = translate(
      "COLOR = vec4(rates[1] + gains[0]);",
      "uniform float[2] rates; uniform float gains[2];",
    );
    expect(
      shader.uniforms.map(({ name, arrayLength }) => [name, arrayLength]),
    ).toEqual([
      ["rates", 2],
      ["gains", 2],
    ]);
    expect(shader.glsl).toContain("uniform float rates[2];");
    expect(shader.glsl).toContain("uniform float gains[2];");
  });

  it.each([
    ["global uniform float[2] rates;", 'global uniform "rates"'],
    ["instance uniform float[2] rates;", 'instance uniform "rates"'],
    ["uniform samplerCube[2] sky;", "sky"],
    ["uniform samplerCube sky[2];", "sky"],
    ["uniform sampler2D[2] path;", "sampler arrays"],
  ])("refuses array declaration %s by name", (declaration, message) => {
    expect(() => translate("", declaration)).toThrow(UnsupportedShaderError);
    expect(() => translate("", declaration)).toThrow(message);
  });

  it("resolves bounds using Godot integer division and unsigned constants", () => {
    const shader = translate(
      "COLOR = vec4(rates[1] + gains[0] + factors[2]);",
      "const uint COUNT = 3U; uniform float rates[2U]; uniform float gains[3/2]; uniform float[COUNT] factors;",
    );
    expect(
      shader.uniforms.map(({ name, arrayLength }) => [name, arrayLength]),
    ).toEqual([
      ["rates", 2],
      ["gains", 1],
      ["factors", 3],
    ]);
    expect(shader.glsl).toContain("uniform float rates[2];");
    expect(shader.glsl).toContain("uniform float gains[1];");
    expect(shader.glsl).toContain("uniform float factors[3];");
  });

  it.each([
    "0",
    "1.5",
    "unknown",
    "1 / 0",
    "2U + 1",
    "",
  ])("refuses an unresolvable array bound %s by uniform name", (bound) => {
    expect(() => translate("", `uniform float rates[${bound}];`)).toThrow(
      'uniform "rates"',
    );
  });

  it("preserves identifiers that contain directive text", () => {
    const shader = translate(
      "COLOR.a = uniform_scale(varying_factor(render_mode_value(1.0)));",
      `float uniform_scale(float s) { return s; }
       float varying_factor(float s) { return s; }
       float render_mode_value(float s) { return s; }`,
    );
    for (const name of ["uniform_scale", "varying_factor", "render_mode_value"])
      expect(shader.glsl).toContain(`float ${name}(float s) { return s; }`);
  });

  it("renames GLSL-only type identifiers in declarations and references", () => {
    const shader = translate(
      "float mat2x2 = 2.0; COLOR.a = sampler2DShadow * mat2x2;",
      "uniform float sampler2DShadow;",
    );
    const name = shader.uniforms[0].glslName;
    expect(name).toBeDefined();
    expect(shader.glsl).toContain(`uniform float ${name};`);
    expect(shader.glsl).toContain("float particle_user0mat2x2 = 2.0;");
    expect(shader.glsl).toContain(
      `out_color.a = ${name} * particle_user0mat2x2;`,
    );
  });

  it("renames variables hiding GLSL functions while preserving actual calls", () => {
    const shader = translate(
      `float length = helper(transpose);
       float a[2] = {0.0, 1.0};
       TRANSFORM = transpose(TRANSFORM);
       COLOR.a = step(step, 0.5) + length + float(a.length())
         + floatBitsToUint + uintBitsToFloat + sampler1D + GL_ES + inverse;`,
      `uniform float transpose;
       uniform float step = 0.5;
       uniform float floatBitsToUint;
       uniform float uintBitsToFloat;
       uniform float sampler1D;
       uniform float GL_ES;
       const float inverse = 0.25;
       float helper(float max) { return max + max(1.0, 2.0); }`,
    );
    for (const name of [
      "transpose",
      "step",
      "floatBitsToUint",
      "uintBitsToFloat",
      "sampler1D",
      "GL_ES",
    ]) {
      const renamed = shader.uniforms.find((u) => u.name === name)?.glslName;
      expect(renamed).toBe(`particle_user0${name.replace(/_/g, "_u")}`);
      expect(shader.glsl).toContain(`uniform float ${renamed};`);
    }
    expect(shader.glsl).toContain("helper(particle_user0transpose)");
    expect(shader.glsl).toContain("step(particle_user0step, 0.5)");
    expect(shader.glsl).toContain("float particle_user0length");
    expect(shader.glsl).toContain("const float particle_user0inverse = 0.25;");
    expect(shader.glsl).toContain("+ particle_user0inverse;");
    expect(shader.glsl).toContain("float helper(float particle_user0max)");
    expect(shader.glsl).toContain("particle_user0max + max(1.0, 2.0)");
    expect(shader.glsl).toContain("transpose(xform)");
    expect(shader.glsl).toContain("a.length()");
    expect(shader.glsl).toContain("uintBitsToFloat(");
    expect(shader.glsl).toContain("floatBitsToUint(");
  });

  it("keeps struct fields separate from particle builtins and their metadata", () => {
    const declaration =
      "struct Record { float USERDATA1; float TIME; float COLLIDED; };";
    const body =
      "Record r; r.USERDATA1 = 0.5; r.TIME = 0.3; r.COLLIDED = 0.2; COLOR.a = r.USERDATA1 + r.TIME + r.COLLIDED;";
    const shader = translate(body, declaration);
    expect(shader.userdataSlots).toEqual([]);
    expect(shader.approximateFeatures).toEqual([]);
    const fields = ["USERDATA1", "TIME", "COLLIDED"].map((name) => {
      const field = shader.glsl.match(new RegExp(`float (\\w*${name});`))?.[1];
      expect(field).toBeDefined();
      expect(shader.glsl).toContain(`r.${field} =`);
      return field;
    });
    expect(shader.glsl).toContain(
      `out_color.a = ${fields.map((field) => `r.${field}`).join(" + ")};`,
    );
    const withRealSlot = translate(`${body} CUSTOM = USERDATA1;`, declaration);
    expect(withRealSlot.userdataSlots).toEqual([1]);
    expect(withRealSlot.approximateFeatures).toEqual([]);
    expect(withRealSlot.glsl).toContain("out_custom = out_userdata1;");
  });

  it("emits decimal integer literals without octal padding throughout the program", () => {
    const shader = translate(
      `int i = 010; uint n = 010U; uint m = 08U;
       int zero = 0; uint zeroU = 0U; uint hex = 0x10U;
       float a[010]; COLOR.a = max(010, 1.0) + 010.5 + 01e2 + weights[9];`,
      "uniform float weights[010];",
    );
    for (const text of [
      "int i = 10;",
      "uint n = 10U;",
      "uint m = 8U;",
      "int zero = 0;",
      "uint zeroU = 0U;",
      "uint hex = 0x10U;",
      "float a[10];",
      "uniform float weights[10];",
      "max(10.0, 1.0) + 010.5 + 01e2",
    ])
      expect(shader.glsl).toContain(text);
    expect(shader.uniforms[0].arrayLength).toBe(10);
  });

  it.each([
    "sampler3D",
    "samplerCube",
    "sampler2DArray",
    "isampler2D",
  ])("refuses unsupported helper parameter type %s even if unused", (type) => {
    expect(() =>
      translate("", `float helper(${type} paths) { return 1.0; }`),
    ).toThrow(UnsupportedShaderError);
    expect(() =>
      translate("", `float helper(${type} paths) { return 1.0; }`),
    ).toThrow(new RegExp(`paths.*${type}|${type}.*paths`));
  });

  it("continues to support sampler2D helper parameters", () => {
    const shader = translate(
      "COLOR = helper(path);",
      "uniform sampler2D path; vec4 helper(sampler2D paths) { return texture(paths, vec2(0.5)); }",
    );
    expect(shader.glsl).toContain("vec4 helper(sampler2D paths)");
    expect(shader.glsl).toContain("out_color = helper(path);");
  });

  it("translates array uniforms without executing strings", () => {
    const original = globalThis.Function;
    let calls = 0;
    const shader = (() => {
      globalThis.Function = (() => {
        calls++;
        throw new Error("string evaluation forbidden");
      }) as unknown as typeof Function;
      try {
        return translate("COLOR.a = weights[1];", "uniform float weights[2];");
      } finally {
        globalThis.Function = original;
      }
    })();
    expect(calls).toBe(0);
    expect(shader.uniforms[0]).toMatchObject({
      name: "weights",
      arrayLength: 2,
      unset: [0, 0],
    });
    expect(shader.glsl).toContain("uniform float weights[2];");
    expect(shader.glsl).toContain("out_color.a = weights[1];");
  });

  it("supports array-returning helpers, indexing their results and converting arguments", () => {
    const shader = translate(
      "float a[2] = build(); COLOR.x = a[1] + build()[1] + withValue(2)[0];",
      "float[2] build(){ float v[2]={1.0,2.0}; return v; } float[2] withValue(float x){ float v[2]={x,2.0}; return v; }",
    );
    expect(shader.glsl).toContain("float[2] build()");
    expect(shader.glsl).toContain("float[2] withValue(float x)");
    expect(shader.glsl).toContain("float a[2] = build();");
    expect(shader.glsl).toContain("build()[1] + withValue(2.0)[0]");
  });

  it("defaults only scalar source_color to opaque black", () => {
    const shader = translate(
      "COLOR = tint[1] + single;",
      "uniform vec4 tint[2] : source_color; uniform vec4 single : source_color;",
    );
    expect(shader.uniforms.map(({ unset }) => unset)).toEqual([
      [0, 0, 0, 0, 0, 0, 0, 0],
      [0, 0, 0, 1],
    ]);
  });

  it("selects Godot function signatures before converting scalar literals", () => {
    const shader = translate(
      `int i = 2;
       uint n = NUMBER;
       COLOR.a = clamp(TIME, -1, 1U);
       i = clamp(i, 0, 1);
       n = clamp(n, 0, 1U);
       COLOR.r = helper(2, 3U) + clamp(CUSTOM.x + TIME, 0, 1);
       COLOR.g = min(2, 3);
       COLOR.b = textureLod(path, vec2(0.5), 0).r;`,
      `uniform sampler2D path;
       float helper(float a, float b) { return a + b; }`,
    );
    for (const text of [
      "clamp(time, -1.0, 1.0)",
      "clamp(i, 0, 1)",
      "clamp(n, 0u, 1U)",
      "helper(2.0, 3.0)",
      "clamp(out_custom.x + time, 0.0, 1.0)",
      "min(2.0, 3.0)",
      "textureLod(path, vec2(0.5), 0.0)",
    ])
      expect(shader.glsl).toContain(text);
  });

  it("resolves shadowed parameters and refuses uncertain function calls by name", () => {
    const shader = translate(
      "COLOR.a = helper(1.0);",
      `uniform int value;
       float helper(float value) { return clamp(value, 0, 1); }`,
    );
    expect(shader.glsl).toContain("clamp(value, 0.0, 1.0)");
    expect(() => translate("COLOR.a = clamp(unknown, 0, 1);")).toThrow("clamp");
    expect(() =>
      translate(
        "COLOR.a = helper(1);",
        `
        float helper(float v) { return v; }
        float helper(uint v) { return float(v); }`,
      ),
    ).toThrow("helper");
  });

  it.each([
    ["float f = 1;", "f"],
    ["COLOR.a = 1;", "="],
    ["COLOR.a = TIME + 1;", "+"],
    ["uint n = NUMBER + 1;", "+"],
  ])("refuses assignment or operator type mismatch: %s", (body, name) => {
    expect(() => translate(body)).toThrow(UnsupportedShaderError);
    expect(() => translate(body)).toThrow(name);
  });

  it.each([
    ["global uniform float gain;", "", 'global uniform "gain"'],
    ["instance uniform vec4 tint;", "", 'instance uniform "tint"'],
    ["uniform samplerCube sky;", "", "samplerCube"],
    ["uniform sampler3D volume;", "", "sampler3D"],
    ["uniform isampler2D data_tex;", "", "isampler2D"],
    ["uniform sampler2DArray layers;", "", "sampler2DArray"],
    [
      "uniform sampler2D screen : hint_screen_texture;",
      "",
      "hint_screen_texture",
    ],
    ["uniform sampler2D depth : hint_depth_texture;", "", "hint_depth_texture"],
    ["", "COLOR = texture(SCREEN_TEXTURE, vec2(0.0));", "SCREEN_TEXTURE"],
    ["", "COLOR = texture(DEPTH_TEXTURE, vec2(0.0));", "DEPTH_TEXTURE"],
    ["render_mode unshaded;", "", "unshaded"],
    ["uniform float gain : hint_unknown;", "", "hint_unknown"],
    ["uniform sampler2D tex[2];", "", "sampler arrays"],
    ["uniform float gain = sin(1.0);", "", "not a float constructor"],
    ["uniform float gain[2] = 1.0;", "", "array defaults"],
    ["#define GAIN 1.0", "", "preprocessor"],
    ["varying float gain;", "", "varying"],
    ["", "if (ACTIVE) return;", "return in process()"],
  ])("refuses %s %s with a named error", (decl, body, message) => {
    expect(() => translate(body, decl)).toThrow(UnsupportedShaderError);
    expect(() => translate(body, decl)).toThrow(message);
  });

  it("refuses return in start but accepts helper returns and empty stages", () => {
    expect(() => translate("", "", "return;")).toThrow("return in start()");
    expect(
      translate("CUSTOM.x = helper();", "float helper() { return 1.0; }").glsl,
    ).toContain("return 1.0;");
    expect(
      transpileGodotParticleShader("shader_type particles;").userdataSlots,
    ).toEqual([]);
    expect(() =>
      transpileGodotParticleShader("shader_type canvas_item;"),
    ).toThrow("canvas_item");
  });

  it("preserves integer expressions in a texture-path particle program", () => {
    const source = `shader_type particles;
render_mode disable_velocity, keep_data;
uniform sampler2D path_texture : filter_linear, repeat_disable;
uniform sampler2D scale_curve : filter_linear;
uniform sampler2D alpha_curve : filter_linear;
uniform vec4 tint : source_color = vec4(0.3, 0.5, 0.8, 1.0);
uniform float path_scale = 10.0;
uniform float rotation_speed = 2.0;
uniform float wobble = 0.2;
uniform int path_samples = 32;

uint noise_hash(uint n) {
  n = (n << 13U) ^ n;
  return n * (n * n * 15731U + 789221U) + 1376312589U;
}

float random01(uint n) {
  return float(noise_hash(n) & 0x7FFFFFFFU) / 2147483647.0;
}

vec2 sample_path(float t) {
  vec2 point = texture(path_texture, vec2(t, 0.5)).rg;
  return (point - vec2(0.5)) * path_scale;
}

vec2 path_tangent(float t) {
  float h = 1.0 / float(path_samples);
  vec2 a = sample_path(max(0.0, t - h));
  vec2 b = sample_path(min(1.0, t + h));
  return normalize(b - a);
}

mat4 rotation(float angle, float scale_value) {
  float c = cos(angle);
  float s = sin(angle);
  return mat4(
    vec4(c * scale_value, s * scale_value, 0.0, 0.0),
    vec4(-s * scale_value, c * scale_value, 0.0, 0.0),
    vec4(0.0, 0.0, 1.0, 0.0),
    vec4(0.0, 0.0, 0.0, 1.0)
  );
}

void start() {
  uint n = NUMBER + RANDOM_SEED;
  float r = random01(n);
  float r2 = random01(n + 1U);
  int segment = int(INDEX) % path_samples;
  float t = float(segment) / float(path_samples);
  CUSTOM = vec4(t, r, r2, 0.0);
  USERDATA2 = vec4(r, r2, t, 1.0);
  if (RESTART_POSITION) {
    vec2 p = sample_path(t);
    TRANSFORM[3] = vec4(p, 0.0, 1.0);
  }
  if (RESTART_ROT_SCALE) {
    TRANSFORM[0].xy = vec2(1.0, 0.0);
    TRANSFORM[1].xy = vec2(0.0, 1.0);
  }
  if (RESTART_COLOR) {
    COLOR = tint;
  }
  if (RESTART_VELOCITY) {
    VELOCITY = vec3(path_tangent(t), 0.0);
  }
  TRANSFORM = EMISSION_TRANSFORM * TRANSFORM;
}

void process() {
  CUSTOM.w += DELTA / LIFETIME;
  float age = clamp(CUSTOM.w, 0.0, 1.0);
  float t = fract(CUSTOM.x + age);
  float scale_value = texture(scale_curve, vec2(age, 0.5)).r;
  float alpha = texture(alpha_curve, vec2(age, 0.5)).r;
  vec2 p = sample_path(t);
  vec2 tangent = path_tangent(t);
  vec2 normal = vec2(-tangent.y, tangent.x);
  p += normal * sin(TIME * rotation_speed + CUSTOM.y * TAU) * wobble;
  float angle = atan(tangent.y, tangent.x);
  angle += CUSTOM.z * PI + age * rotation_speed;
  mat4 pose = rotation(angle, scale_value);
  pose[3] = vec4(p, 0.0, 1.0);
  TRANSFORM = EMISSION_TRANSFORM * pose;
  COLOR = vec4(tint.rgb, tint.a * alpha);
  VELOCITY = vec3(tangent, 0.0);
  if (age >= 1.0) {
    ACTIVE = false;
  }
}`;
    const result = transpileGodotParticleShader(source);
    expect(result.glsl).toContain("n = (n << 13U) ^ n;");
    expect(result.glsl).toContain(
      "n * (n * n * 15731U + 789221U) + 1376312589U;",
    );
    expect(result.glsl).toContain("noise_hash(n) & 0x7FFFFFFFU");
    expect(result.glsl).toContain("int(index) % path_samples;");
    expect(result.glsl).toContain("random01(n + 1U)");
    expect(result.glsl).toContain("uint n = particle_number + random_seed;");
    expect(result.glsl).toContain("texture(scale_curve, vec2(age, 0.5)).r;");
    expect(result.userdataSlots).toEqual([2]);
    expect(result.samplers.map(({ name }) => name)).toEqual([
      "path_texture",
      "scale_curve",
      "alpha_curve",
    ]);
    expect(result.approximateFeatures).toEqual([]);
  });
});

describe("particle copy shader", () => {
  it("writes two transform rows, color and custom with optional half rounding", () => {
    expect(PARTICLE_COPY_FEEDBACK_OUTPUTS).toEqual([
      "out_xform_1",
      "out_xform_2",
      "out_color",
      "out_custom",
    ]);
    for (const text of [
      "if (align_mode == uint(2))",
      "normalize(cross(txform[1].xyz, txform[2].xyz))",
      "txform[3].xyz += velocity_flags.xyz * frame_remainder;",
      "txform = inv_emission_transform * txform;",
      "if (use_draw_transform) txform = draw_transform * txform;",
      "unpackHalf2x16(packHalf2x16(value.xy))",
      "round_to_half ? half_round(color) : color",
      "out_xform_1 = vec4(0.0);",
      "out_color = vec4(0.0);",
    ])
      expect(PARTICLE_COPY_VERTEX_GLSL).toContain(text);
  });
});

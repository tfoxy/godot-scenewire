// Godot 4.5 GLES3's 2D particles.glsl: one vertex per particle, with interleaved
// transform feedback in the process buffer's attribute order.
import {
  arrayConstructors,
  extractFunction,
  hasToken,
  removeFunction,
  stripComments,
  UnsupportedShaderError,
  unwrapShaderResource,
} from "./godot-shader";
import {
  type ItemShaderSampler,
  type ItemShaderUniform,
  type ItemUniformType,
  stripIncludeMarkers,
} from "./item-shader";
import { particleDeclarations } from "./particle-declarations";
import { convertParticleLiterals } from "./particle-literals";
import { particleBuiltinSignatures } from "./particle-signatures";
import { isIdentifier, particleTokens, tokenText } from "./particle-tokens";
import {
  ALLOWED_SAMPLER_HINTS,
  ALLOWED_UNIFORM_HINTS,
  COMPONENTS,
  expandDefault,
  MIPMAP_HINT,
  samplerHints,
  shaderConstants,
  unsetValue,
  userDeclarations,
} from "./shader-helpers";

/** Values for one process pass, in the engine's uniform spelling. The transform
 * uses the CPU emitter config's 12-number Transform3D order; upload it as a mat4. */
export interface ParticleFrameValues {
  emitting: boolean;
  cycle: number;
  system_phase: number;
  prev_system_phase: number;
  explosiveness: number;
  randomness: number;
  time: number;
  delta: number;
  amount_ratio: number;
  random_seed: number;
  emission_transform: readonly number[];
  emitter_velocity: readonly number[];
  interp_to_end: number;
  lifetime: number;
  clear: boolean;
  total_particles: number;
  use_fractional_delta: boolean;
}

export const PARTICLE_FRAME_UNIFORMS = {
  emitting: "bool",
  cycle: "uint",
  system_phase: "float",
  prev_system_phase: "float",
  explosiveness: "float",
  randomness: "float",
  time: "float",
  delta: "float",
  amount_ratio: "float",
  random_seed: "uint",
  emission_transform: "mat4",
  emitter_velocity: "vec3",
  interp_to_end: "float",
  lifetime: "float",
  clear: "bool",
  total_particles: "uint",
  use_fractional_delta: "bool",
} as const satisfies Record<keyof ParticleFrameValues, string>;

const HEADER = "#version 300 es\nprecision highp float;\nprecision highp int;";
const ATTRIBUTES = ["color", "velocity_flags", "custom", "xform_1", "xform_2"];
const attributes = (names: readonly string[]) =>
  names
    .map((name, i) => `layout(location = ${i}) in highp vec4 ${name};`)
    .join("\n");
const outputs = (names: readonly string[]) =>
  names.map((name) => `out highp vec4 ${name};`).join("\n");

// GLES3 also emits the three no-op defines: force/collision inputs are absent
// here, and its 4.5 step never reads ENABLE_KEEP_DATA.
const MODES = {
  disable_force: "DISABLE_FORCE",
  disable_velocity: "DISABLE_VELOCITY",
  keep_data: "ENABLE_KEEP_DATA",
  collision_use_scale: "USE_COLLISION_SCALE",
} as const;

const BUILTINS: Readonly<Record<string, string>> = {
  COLOR: "out_color",
  VELOCITY: "out_velocity_flags.xyz",
  MASS: "mass",
  ACTIVE: "particle_active",
  RESTART: "restart",
  CUSTOM: "out_custom",
  USERDATA1: "out_userdata1",
  USERDATA2: "out_userdata2",
  USERDATA3: "out_userdata3",
  USERDATA4: "out_userdata4",
  USERDATA5: "out_userdata5",
  USERDATA6: "out_userdata6",
  TRANSFORM: "xform",
  TIME: "time",
  LIFETIME: "lifetime",
  DELTA: "local_delta",
  NUMBER: "particle_number",
  INDEX: "index",
  AMOUNT_RATIO: "amount_ratio",
  EMISSION_TRANSFORM: "emission_transform",
  RANDOM_SEED: "random_seed",
  RESTART_POSITION: "restart_position",
  RESTART_ROT_SCALE: "restart_rotation_scale",
  RESTART_VELOCITY: "restart_velocity",
  RESTART_COLOR: "restart_color",
  RESTART_CUSTOM: "restart_custom",
  COLLIDED: "collided",
  COLLISION_NORMAL: "collision_normal",
  COLLISION_DEPTH: "collision_depth",
  ATTRACTOR_FORCE: "attractor_force",
  EMITTER_VELOCITY: "emitter_velocity",
  INTERPOLATE_TO_END: "interp_to_end",
  FLAG_EMIT_POSITION: "uint(1)",
  FLAG_EMIT_ROT_SCALE: "uint(2)",
  FLAG_EMIT_VELOCITY: "uint(4)",
  FLAG_EMIT_COLOR: "uint(8)",
  FLAG_EMIT_CUSTOM: "uint(16)",
};

const APPROXIMATE = [
  "COLLIDED",
  "COLLISION_NORMAL",
  "COLLISION_DEPTH",
  "ATTRACTOR_FORCE",
  "emit_subparticle",
] as const;

export interface TranspiledParticleShader {
  /** Complete GLSL ES vertex stage. The caller links an empty fragment stage. */
  glsl: string;
  feedbackOutputs: string[];
  uniforms: ItemShaderUniform[];
  /** Null filter/repeat hints use the particle compiler's defaults (linear
   * mipmap and repeat enabled), as opposed to a declared hint. */
  samplers: ItemShaderSampler[];
  /** One-based USERDATA slots, in process-buffer order. */
  userdataSlots: number[];
  approximateFeatures: string[];
}

// GLSL reserved words which can be identifiers in Godot, plus the wrapper's
// names. Choose a prefix absent from the source so renaming cannot alias a
// second user identifier. Do this before builtin substitution.
const RESERVED = new Set([
  "asm",
  "class",
  "union",
  "enum",
  "typedef",
  "template",
  "this",
  "packed",
  "goto",
  "inline",
  "noinline",
  "volatile",
  "public",
  "static",
  "extern",
  "external",
  "interface",
  "long",
  "short",
  "double",
  "half",
  "fixed",
  "unsigned",
  "superp",
  "input",
  "output",
  "namespace",
  "using",
  "row_major",
  "common",
  "partition",
  "active",
  "filter",
  "sizeof",
  "cast",
  "hvec2",
  "hvec3",
  "hvec4",
  "fvec2",
  "fvec3",
  "fvec4",
  "dvec2",
  "dvec3",
  "dvec4",
  "buffer",
  "shared",
  "sample",
  "patch",
  "subroutine",
  "coherent",
  "restrict",
  "readonly",
  "writeonly",
  "atomic_uint",
  "noperspective",
  "precise",
  "resource",
  "layout",
  "attribute",
  "centroid",
  "invariant",
  "precision",
  "GL_ES",
  "sampler1D",
  "sampler1DShadow",
  "sampler1DArray",
  "sampler1DArrayShadow",
  "sampler3DRect",
  "sampler2DRect",
  "sampler2DRectShadow",
  "samplerBuffer",
  "samplerCubeArray",
  "sampler2DShadow",
  "samplerCubeShadow",
  "sampler2DArrayShadow",
  ...["i", "u"].flatMap((prefix) =>
    [
      "sampler1D",
      "sampler1DArray",
      "sampler2DRect",
      "samplerBuffer",
      "samplerCube",
    ].map((type) => prefix + type),
  ),
  ...["", "i", "u"].flatMap((prefix) =>
    ["sampler2DMS", "sampler2DMSArray"].map((type) => prefix + type),
  ),
  "mat2x2",
  "mat2x3",
  "mat2x4",
  "mat3x2",
  "mat3x3",
  "mat3x4",
  "mat4x2",
  "mat4x3",
  "mat4x4",
  "image2D",
  "image3D",
  "imageCube",
  "iimage2D",
  "uimage2D",
  "image1D",
  "image1DArray",
  "image2DArray",
  "imageBuffer",
  ...["i", "u"].flatMap((prefix) =>
    [
      "image1D",
      "image3D",
      "imageCube",
      "image1DArray",
      "image2DArray",
      "imageBuffer",
    ].map((type) => prefix + type),
  ),
  "main",
  "hash",
  "PARTICLE_FLAG_ACTIVE",
  "PARTICLE_FLAG_STARTED",
  "PARTICLE_FRAME_SHIFT",
  "flags",
  "restart_phase",
  "seed",
  "random",
  "apply_forces",
  "apply_velocity",
  ...Object.keys(PARTICLE_FRAME_UNIFORMS),
  ...ATTRIBUTES,
  ...ATTRIBUTES.map((name) => `out_${name}`),
  ...Object.values(MODES),
  ...Object.values(BUILTINS).filter((name) => /^\w+$/.test(name)),
  ...Array.from({ length: 6 }, (_, i) => `userdata${i + 1}`),
]);

// GLES3 names not accepted as calls by the particle signature resolver still
// share the GLSL function namespace with material variables.
const OTHER_GLSL_FUNCTIONS = new Set([
  "dFdx",
  "dFdy",
  "fwidth",
  "textureOffset",
  "textureProjOffset",
  "textureLodOffset",
  "textureProjLodOffset",
  "textureGradOffset",
  "textureProjGradOffset",
  "texelFetchOffset",
]);

export function transpileGodotParticleShader(
  code: string,
  zeroUndeclaredDefaults = false,
): TranspiledParticleShader {
  const source = stripComments(stripIncludeMarkers(unwrapShaderResource(code)));
  if (/^\s*#/m.test(source))
    throw new UnsupportedShaderError(
      "preprocessor directives are not supported (pass the preprocessed code)",
    );
  for (const name of [
    "SCREEN_TEXTURE",
    "DEPTH_TEXTURE",
    "hint_screen_texture",
    "hint_depth_texture",
  ])
    if (hasToken(source, name))
      throw new UnsupportedShaderError(
        `unsupported particle texture "${name}"`,
      );

  const declarations = particleDeclarations(source);
  const modeDefines: string[] = [];
  for (const mode of declarations.modes) {
    if (!Object.hasOwn(MODES, mode))
      throw new UnsupportedShaderError(
        `unsupported particle render_mode "${mode}"`,
      );
    modeDefines.push(`#define ${MODES[mode as keyof typeof MODES]}`);
  }

  let prefix = "particle_user0";
  for (let n = 1; source.includes(prefix); n++) prefix = `particle_user${n}`;
  const userName = (name: string) => prefix + name.replace(/_/g, "_u");
  const renameUser = (name: string, call = false): string => {
    const hidesFunction =
      !call &&
      (particleBuiltinSignatures(name) !== undefined ||
        OTHER_GLSL_FUNCTIONS.has(name));
    if (
      !RESERVED.has(name) &&
      !name.startsWith("gl_") &&
      !name.includes("__") &&
      !hidesFunction
    )
      return name;
    return userName(name);
  };
  const renameField = (name: string): string =>
    Object.hasOwn(BUILTINS, name) ||
    name === "emit_subparticle" ||
    name === "PI" ||
    name === "TAU" ||
    name === "E"
      ? userName(name)
      : renameUser(name);
  for (const name of ["start", "process"]) {
    const body = extractFunction(declarations.logic, name) ?? "";
    if (hasToken(body, "return"))
      throw new UnsupportedShaderError(`return in ${name}() is not supported`);
  }

  const named = (name: string) => {
    const glslName = renameUser(name);
    return glslName === name ? { name } : { name, glslName };
  };
  const uniforms: ItemShaderUniform[] = [];
  const samplers: ItemShaderSampler[] = [];
  for (const [name, decl] of declarations.uniforms) {
    const { arrayLength } = decl;
    const original = named(name);
    if (decl.type === "sampler2D") {
      for (const hint of decl.hints)
        if (!ALLOWED_SAMPLER_HINTS.test(hint) && !MIPMAP_HINT.test(hint))
          throw new UnsupportedShaderError(
            `sampler "${original.name}": hint "${hint}" is not supported`,
          );
      samplers.push({ ...original, ...samplerHints(decl.hints) });
      continue;
    }
    const type = decl.type as ItemUniformType;
    if (!(type in COMPONENTS))
      throw new UnsupportedShaderError(
        `uniform "${original.name}": unsupported type "${type}"`,
      );
    for (const hint of decl.hints)
      if (!ALLOWED_UNIFORM_HINTS.test(hint))
        throw new UnsupportedShaderError(
          `uniform "${original.name}": hint "${hint}" is not supported`,
        );
    if (decl.defaultText !== null && arrayLength !== undefined)
      throw new UnsupportedShaderError(
        `uniform "${original.name}": array defaults are not supported`,
      );
    uniforms.push({
      ...original,
      type,
      ...(arrayLength !== undefined ? { arrayLength } : {}),
      instance: false,
      ...(zeroUndeclaredDefaults && decl.hints.includes("source_color")
        ? { sourceColor: true as const }
        : {}),
      components: COMPONENTS[type],
      integer: /^(bool|int|uint|[biu]vec[234])$/.test(type),
      unset:
        zeroUndeclaredDefaults && decl.defaultText === null
          ? new Array<number>(COMPONENTS[type] * (arrayLength ?? 1)).fill(0)
          : unsetValue(
              type,
              arrayLength,
              arrayLength === undefined
                ? decl.hints
                : decl.hints.filter((hint) => hint !== "source_color"),
              decl.defaultText === null
                ? null
                : expandDefault(decl.defaultText, type, original.name),
              true,
            ),
    });
  }
  const uniformTypes = new Map([
    ...uniforms.map(
      ({ name, type, arrayLength }) =>
        [name, arrayLength === undefined ? type : `${type}[]`] as const,
    ),
    ...samplers.map(({ name }) => [name, "sampler2D"] as const),
  ]);
  const logic = convertParticleLiterals(
    arrayConstructors(declarations.logic),
    uniformTypes,
    renameField,
  );
  const start = extractFunction(logic, "start") ?? "";
  const process = extractFunction(logic, "process") ?? "";
  const helpers = removeFunction(
    removeFunction(logic, "process"),
    "start",
  ).trim();
  const userdataSlots = [1, 2, 3, 4, 5, 6].filter((slot) =>
    hasToken(logic, `USERDATA${slot}`),
  );
  const inputNames = [
    ...ATTRIBUTES,
    ...userdataSlots.map((slot) => `userdata${slot}`),
  ];
  const feedbackOutputs = inputNames.map((name) => `out_${name}`);
  const approximateFeatures = APPROXIMATE.filter((name) =>
    hasToken(logic, name),
  );
  const translate = (body: string) => {
    // Rename struct fields too. Godot built-in tokens are replaced only when
    // they are not member accesses, after user identifiers have been renamed.
    let translated = "";
    let cursor = 0;
    let previous = "";
    const tokens = particleTokens(body);
    for (let i = 0; i < tokens.length; i++) {
      const token = tokens[i];
      if (isIdentifier(token.text)) {
        const name = renameUser(token.text, tokenText(tokens, i + 1) === "(");
        translated += body.slice(cursor, token.start);
        translated +=
          previous !== "." && Object.hasOwn(BUILTINS, name)
            ? BUILTINS[name]
            : name;
        cursor = token.end;
      } else if (/^0\d+[uU]?$/.test(token.text)) {
        // Godot reads zero-padded decimal integers as decimal, GLSL as octal.
        translated += body.slice(cursor, token.start);
        translated += token.text.replace(/^0+(?=\d)/, "");
        cursor = token.end;
      }
      previous = token.text;
    }
    return translated + body.slice(cursor);
  };

  const glsl = [
    HEADER,
    "precision highp sampler2D;",
    ...modeDefines,
    attributes(inputNames),
    outputs(feedbackOutputs),
    ...Object.entries(PARTICLE_FRAME_UNIFORMS).map(
      ([name, type]) => `uniform ${type} ${name};`,
    ),
    ...shaderConstants(logic),
    ...userDeclarations(uniforms, samplers),
    approximateFeatures.includes("emit_subparticle")
      ? "bool emit_subparticle(mat4 p_xform, vec3 p_velocity, vec4 p_color, vec4 p_custom, uint p_flags) { return false; }"
      : "",
    translate(helpers),
    stepMain(translate(start), translate(process), userdataSlots),
  ].join("\n");
  return {
    glsl,
    feedbackOutputs,
    uniforms,
    samplers,
    userdataSlots,
    approximateFeatures,
  };
}

// The engine leaves USERDATA outputs unassigned on clear until the material
// initializes them. Only its non-clear path copies the previous slots.
function stepMain(
  start: string,
  process: string,
  userdataSlots: number[],
): string {
  return `
#define PARTICLE_FLAG_ACTIVE uint(1)
#define PARTICLE_FLAG_STARTED uint(2)
#define PARTICLE_FRAME_SHIFT uint(16)

uint hash(uint x) {
  x = ((x >> uint(16)) ^ x) * uint(0x45d9f3b);
  x = ((x >> uint(16)) ^ x) * uint(0x45d9f3b);
  x = (x >> uint(16)) ^ x;
  return x;
}

void main() {
  float local_delta = delta;
  float mass = 1.0;
  bool restart = false;
  bool restart_position = false;
  bool restart_rotation_scale = false;
  bool restart_velocity = false;
  bool restart_color = false;
  bool restart_custom = false;
  mat4 xform = mat4(1.0);
  uint flags = 0u;

  if (clear) {
    out_color = vec4(1.0);
    out_custom = vec4(0.0);
    out_velocity_flags = vec4(0.0);
  } else {
    out_color = color;
    out_velocity_flags = velocity_flags;
    out_custom = custom;
    xform[0] = xform_1;
    xform[1] = xform_2;
    xform = transpose(xform);
    flags = floatBitsToUint(velocity_flags.w);
    ${userdataSlots.map((slot) => `out_userdata${slot} = userdata${slot};`).join("\n    ")}
  }
  flags &= ~PARTICLE_FLAG_STARTED;
  bool collided = false;
  vec3 collision_normal = vec3(0.0);
  float collision_depth = 0.0;
  vec3 attractor_force = vec3(0.0);

#if !defined(DISABLE_VELOCITY)
  if (bool(flags & PARTICLE_FLAG_ACTIVE)) {
    xform[3].xyz += out_velocity_flags.xyz * local_delta;
  }
#endif
  uint index = uint(gl_VertexID);
  if (emitting) {
    float restart_phase = float(index) / float(total_particles);
    if (randomness > 0.0) {
      uint seed = cycle;
      if (restart_phase >= system_phase) {
        seed -= uint(1);
      }
      seed *= uint(total_particles);
      seed += index;
      float random = float(hash(seed) % uint(65536)) / 65536.0;
      restart_phase += randomness * random * 1.0 / float(total_particles);
    }
    restart_phase *= (1.0 - explosiveness);
    if (system_phase > prev_system_phase) {
      if (restart_phase >= prev_system_phase && restart_phase < system_phase) {
        restart = true;
        if (use_fractional_delta) {
          local_delta = (system_phase - restart_phase) * lifetime;
        }
      }
    } else if (delta > 0.0) {
      if (restart_phase >= prev_system_phase) {
        restart = true;
        if (use_fractional_delta) {
          local_delta = (1.0 - restart_phase + system_phase) * lifetime;
        }
      } else if (restart_phase < system_phase) {
        restart = true;
        if (use_fractional_delta) {
          local_delta = (system_phase - restart_phase) * lifetime;
        }
      }
    }
    if (restart) {
      flags = emitting ? (PARTICLE_FLAG_ACTIVE | PARTICLE_FLAG_STARTED | (cycle << PARTICLE_FRAME_SHIFT)) : 0u;
      restart_position = true;
      restart_rotation_scale = true;
      restart_velocity = true;
      restart_color = true;
      restart_custom = true;
    }
  }
  bool particle_active = bool(flags & PARTICLE_FLAG_ACTIVE);
  uint particle_number = (flags >> PARTICLE_FRAME_SHIFT) * uint(total_particles) + index;
  if (restart && particle_active) {
    ${start}
  }
  if (particle_active) {
    ${process}
  }
  flags &= ~PARTICLE_FLAG_ACTIVE;
  if (particle_active) {
    flags |= PARTICLE_FLAG_ACTIVE;
  }
  xform = transpose(xform);
  out_xform_1 = xform[0];
  out_xform_2 = xform[1];
  out_velocity_flags.w = uintBitsToFloat(flags);
  gl_Position = vec4(0.0);
}
`;
}

export const PARTICLE_COPY_FEEDBACK_OUTPUTS = [
  "out_xform_1",
  "out_xform_2",
  "out_color",
  "out_custom",
] as const;

/** Godot's 2D copy pass, in the renderer's 16-float instance layout.
 * Bind identity for the inverse emission transform in local mode. */
export const PARTICLE_COPY_VERTEX_GLSL = `${HEADER}
${attributes(ATTRIBUTES)}
${outputs(PARTICLE_COPY_FEEDBACK_OUTPUTS)}
uniform mat4 inv_emission_transform;
uniform float frame_remainder;
uniform uint align_mode;
uniform bool use_draw_transform;
uniform mat4 draw_transform;
uniform bool round_to_half;

vec4 half_round(vec4 value) {
  return vec4(unpackHalf2x16(packHalf2x16(value.xy)), unpackHalf2x16(packHalf2x16(value.zw)));
}

void main() {
  if (bool(floatBitsToUint(velocity_flags.w) & uint(1))) {
    mat4 txform = transpose(mat4(xform_1, xform_2, vec4(0.0, 0.0, 1.0, 0.0), vec4(0.0, 0.0, 0.0, 1.0)));
    if (align_mode == uint(2)) {
      vec3 v = velocity_flags.xyz;
      float s = (length(txform[0]) + length(txform[1]) + length(txform[2])) / 3.0;
      if (length(v) > 0.0) {
        txform[1].xyz = normalize(v);
      } else {
        txform[1].xyz = normalize(txform[1].xyz);
      }
      txform[0].xyz = normalize(cross(txform[1].xyz, txform[2].xyz));
      txform[2].xyz = vec3(0.0, 0.0, 1.0) * s;
      txform[0].xyz *= s;
      txform[1].xyz *= s;
    }
    txform[3].xyz += velocity_flags.xyz * frame_remainder;
    txform = inv_emission_transform * txform;
    if (use_draw_transform) txform = draw_transform * txform;
    txform = transpose(txform);
    out_xform_1 = txform[0];
    out_xform_2 = txform[1];
    out_color = round_to_half ? half_round(color) : color;
    out_custom = round_to_half ? half_round(custom) : custom;
  } else {
    out_xform_1 = vec4(0.0);
    out_xform_2 = vec4(0.0);
    out_color = vec4(0.0);
    out_custom = vec4(0.0);
  }
  gl_Position = vec4(0.0);
}
`;

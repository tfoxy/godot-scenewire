import { hasToken, UnsupportedShaderError } from "./godot-shader";
import type {
  ItemSamplerDefault,
  ItemShaderSampler,
  ItemShaderUniform,
  ItemUniformType,
} from "./item-shader";

export const COMPONENTS: Record<ItemUniformType, number> = {
  bool: 1,
  int: 1,
  ivec2: 2,
  ivec3: 3,
  ivec4: 4,
  float: 1,
  vec2: 2,
  vec3: 3,
  vec4: 4,
  bvec2: 2,
  bvec3: 3,
  bvec4: 4,
  uint: 1,
  uvec2: 2,
  uvec3: 3,
  uvec4: 4,
  mat2: 4,
  mat3: 9,
  mat4: 16,
};

// GLES3 samples source colors directly. The hint does not change filtering,
// wrapping or the fallback texture.
export const ALLOWED_SAMPLER_HINTS =
  /^(source_color|filter_nearest|filter_linear|repeat_enable|repeat_disable|hint_default_white|hint_default_black|hint_default_transparent|hint_normal|hint_roughness_normal|hint_anisotropy)$/;

/** Mipmap filters, admitted on canvas modules when the caller carries the levels. */
export const MIPMAP_HINT = /^filter_(nearest|linear)_mipmap(_anisotropic)?$/;

/** GLES3's unset-sampler texture for a `sampler2D`'s hints (material_storage.cpp:928-953). */
function samplerDefault(hints: readonly string[]): ItemSamplerDefault {
  if (hints.includes("hint_default_black")) return "black";
  if (hints.includes("hint_default_transparent")) return "transparent";
  if (hints.includes("hint_anisotropy")) return "anisotropy";
  if (hints.includes("hint_normal") || hints.includes("hint_roughness_normal"))
    return "normal";
  return "white";
}

export const ALLOWED_UNIFORM_HINTS =
  /^(source_color|hint_range\b.*|instance_index\b.*)$/;

/** Whole-identifier replace that leaves member accesses (`x.name`) alone. */
export function renameIdentifier(
  src: string,
  from: string,
  to: string,
): string {
  return src.replace(new RegExp(`(?<![\\w.])${from}(?![\\w])`, "g"), to);
}

/** A default literal flattened to `components` numbers, or throw. */
export function expandDefault(
  raw: string,
  type: ItemUniformType,
  name: string,
): number[] {
  const n = COMPONENTS[type];
  const scalar = (text: string): number => {
    const t = text.trim();
    if (t === "true") return 1;
    if (t === "false") return 0;
    if (!/^[-+]?(\d+\.?\d*|\.\d+)([eE][-+]?\d+)?$/.test(t)) {
      throw new UnsupportedShaderError(
        `uniform "${name}": default "${raw}" is not a literal`,
      );
    }
    return Number.parseFloat(t);
  };
  const ctor = /^([a-z0-9]+)\s*\(([^()]*)\)$/.exec(raw.trim());
  if (ctor) {
    if (ctor[1] !== type) {
      throw new UnsupportedShaderError(
        `uniform "${name}": default "${raw}" is not a ${type} constructor`,
      );
    }
    const args = ctor[2].split(",").map(scalar);
    if (args.length === 1) {
      if (/^mat[234]$/.test(type)) return diagonalMatrix(n, args[0]);
      return new Array<number>(n).fill(args[0]);
    }
    if (args.length !== n) {
      throw new UnsupportedShaderError(
        `uniform "${name}": default "${raw}" has ${args.length} components, not ${n}`,
      );
    }
    return args;
  }
  if (n !== 1) {
    throw new UnsupportedShaderError(
      `uniform "${name}": default "${raw}" is not a ${type} constructor`,
    );
  }
  return [scalar(raw)];
}

function diagonalMatrix(components: number, diagonal: number): number[] {
  const size = Math.sqrt(components);
  return Array.from({ length: components }, (_, i) =>
    i % (size + 1) === 0 ? diagonal : 0,
  );
}

/** Godot's value for a parameter nothing set (material_storage.cpp:768-794). */
export function unsetValue(
  type: ItemUniformType,
  arrayLength: number | undefined,
  hints: string[],
  declaredDefault: number[] | null,
  matrixIdentity = false,
): number[] {
  const count = Math.max(1, arrayLength ?? 1);
  let element: number[];
  if (declaredDefault) {
    element = declaredDefault;
  } else if (
    (type === "vec3" || type === "vec4") &&
    hints.includes("source_color")
  ) {
    element = type === "vec4" ? [0, 0, 0, 1] : [0, 0, 0];
  } else if (matrixIdentity && /^mat[234]$/.test(type)) {
    element = diagonalMatrix(COMPONENTS[type], 1);
  } else {
    element = new Array<number>(COMPONENTS[type]).fill(0);
  }
  // A default is a single element; an array has none (refused above) and is zeros.
  const out: number[] = [];
  for (let i = 0; i < count; i++) out.push(...element);
  return out;
}

/** The text after `<name>` in its uniform declaration, up to the `;`. */
export function declarationTail(src: string, name: string): string {
  const m = new RegExp(`uniform\\s+[A-Za-z0-9_]+\\s+${name}\\b([^;]*);`).exec(
    src,
  );
  return m ? m[1] : "";
}
export function samplerHints(
  hints: string[],
): Omit<ItemShaderSampler, "name" | "glslName" | "global"> {
  const mipmap = hints.find((h) => MIPMAP_HINT.test(h));
  const within = mipmap?.replace(/_mipmap.*/, "");
  return {
    filter:
      within === "filter_nearest" || hints.includes("filter_nearest")
        ? "nearest"
        : within === "filter_linear" || hints.includes("filter_linear")
          ? "linear"
          : null,
    ...(mipmap ? { mipmaps: true as const } : {}),
    ...(mipmap?.endsWith("_anisotropic") ? { anisotropic: true as const } : {}),
    repeat: hints.includes("repeat_enable")
      ? true
      : hints.includes("repeat_disable")
        ? false
        : null,
    default: samplerDefault(hints),
  };
}
export function shaderConstants(text: string): string[] {
  const out: string[] = [];
  if (hasToken(text, "PI"))
    out.push("const float PI = 3.1415926535897932384626433833;");
  if (hasToken(text, "TAU"))
    out.push("const float TAU = 6.2831853071795864769252867666;");
  if (hasToken(text, "E"))
    out.push("const float E = 2.7182818284590452353602874714;");
  return out;
}
export function userDeclarations(
  uniforms: ItemShaderUniform[],
  samplers: ItemShaderSampler[],
): string[] {
  const userDecls: string[] = [];
  for (const u of uniforms) {
    userDecls.push(
      `uniform ${u.type} ${u.glslName ?? u.name}${u.arrayLength !== undefined ? `[${u.arrayLength}]` : ""};`,
    );
  }
  for (const s of samplers)
    userDecls.push(`uniform sampler2D ${s.glslName ?? s.name};`);
  return userDecls;
}

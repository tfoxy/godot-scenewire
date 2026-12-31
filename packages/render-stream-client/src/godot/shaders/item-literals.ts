// Which integer literals of a canvas shader must stay integers. Godot types every one `int` and
// converts it to float only as a function argument; the translator writes most of them as floats.
import { KEPT_INTEGER } from "./godot-shader";
import { type Expression, TypedWalk } from "./particle-literals";
import {
  type ParticleSignature,
  particleBuiltinSignatures,
} from "./particle-signatures";
import { declarationEnd } from "./particle-tokens";

function typed(...groups: [type: string, names: string][]): [string, string][] {
  return groups.flatMap(([type, names]) =>
    names.split(" ").map((name): [string, string] => [name, type]),
  );
}

const GLOBALS = typed(["float", "TIME PI TAU E"]);

/** Godot 4.5.1's canvas_item built-ins of each stage (shader_types.cpp:261-347). */
const STAGE_BUILTINS = new Map([
  [
    "vertex",
    typed(
      ["vec2", "VERTEX UV TEXTURE_PIXEL_SIZE"],
      ["vec4", "COLOR INSTANCE_CUSTOM CUSTOM0 CUSTOM1"],
      ["float", "POINT_SIZE"],
      ["mat4", "MODEL_MATRIX CANVAS_MATRIX SCREEN_MATRIX"],
      ["int", "INSTANCE_ID VERTEX_ID"],
      ["bool", "AT_LIGHT_PASS"],
    ),
  ],
  [
    "fragment",
    typed(
      [
        "vec2",
        "VERTEX SHADOW_VERTEX UV SCREEN_UV TEXTURE_PIXEL_SIZE SCREEN_PIXEL_SIZE POINT_COORD",
      ],
      ["vec3", "LIGHT_VERTEX NORMAL NORMAL_MAP"],
      ["vec4", "COLOR FRAGCOORD SPECULAR_SHININESS REGION_RECT"],
      ["float", "NORMAL_MAP_DEPTH"],
      ["sampler2D", "TEXTURE NORMAL_TEXTURE SPECULAR_SHININESS_TEXTURE"],
      ["bool", "AT_LIGHT_PASS"],
    ),
  ],
  [
    "light",
    typed(
      ["vec2", "UV SCREEN_UV TEXTURE_PIXEL_SIZE POINT_COORD"],
      ["vec3", "NORMAL LIGHT_POSITION LIGHT_DIRECTION LIGHT_VERTEX"],
      [
        "vec4",
        "FRAGCOORD COLOR SPECULAR_SHININESS LIGHT_COLOR LIGHT SHADOW_MODULATE",
      ],
      ["float", "LIGHT_ENERGY"],
      ["bool", "LIGHT_IS_DIRECTIONAL"],
      ["sampler2D", "TEXTURE"],
    ),
  ],
]);

/** The signatures that only a fragment stage has, beside the particle table's. */
const FRAGMENT_SIGNATURES = new Map<string, ParticleSignature[]>();
function define(name: string, ...declarations: string[]): void {
  FRAGMENT_SIGNATURES.set(name, [
    ...(particleBuiltinSignatures(name) ?? []),
    ...declarations.map((declaration) => {
      const [result, ...parameters] = declaration.split(" ");
      return { result, parameters };
    }),
  ]);
}
for (const name of ["dFdx", "dFdy", "fwidth"])
  define(name, "float float", "vec2 vec2", "vec3 vec3", "vec4 vec4");
define("texture", "vec4 sampler2D vec2 float");
define("textureProj", "vec4 sampler2D vec3 float", "vec4 sampler2D vec4 float");

class CanvasWalk extends TypedWalk {
  protected override otherDeclaration(): boolean {
    const word = this.peek();
    const declares = /^(global|instance|uniform|varying)$/.test(word);
    if (!declares && !/^(shader_type|render_mode|group_uniforms)$/.test(word))
      return false;
    const end = declarationEnd(this.tokens, this.next);
    if (declares) {
      while (
        /^(global|instance|uniform|varying|flat|smooth|lowp|mediump|highp)$/.test(
          this.peek(),
        )
      )
        this.next++;
      const type = this.identifier();
      const name = this.identifier();
      this.scopes[0].set(name, this.arrayType(type));
    }
    this.next = end + 1;
    return true;
  }

  protected override functionBuiltins(name: string): [string, string][] {
    return STAGE_BUILTINS.get(name) ?? [];
  }

  protected override builtinSignatures(
    name: string,
  ): readonly ParticleSignature[] | undefined {
    return FRAGMENT_SIGNATURES.get(name) ?? super.builtinSignatures(name);
  }

  // Godot folds an expression of literals to a constant before it converts an argument.
  protected override folds(argument: Expression, type: string): boolean {
    return (
      argument.open !== undefined && argument.type === "int" && type === "float"
    );
  }

  /** `source` with each literal that must stay an integer marked. */
  mark(source: string): string {
    this.convert();
    let out = "";
    let cursor = 0;
    for (const i of [...this.integerLiterals].sort((a, b) => a - b)) {
      out += source.slice(cursor, this.tokens[i].start) + KEPT_INTEGER;
      cursor = this.tokens[i].start;
    }
    return out + source.slice(cursor);
  }
}

/** `source` (without comments) with `KEPT_INTEGER` before each literal whose context needs an
 *  integer. A shader that the walk cannot type comes back as it is. Never throws. */
export function markIntegerLiterals(source: string): string {
  try {
    return new CanvasWalk(source, GLOBALS).mark(source);
  } catch {
    return source;
  }
}

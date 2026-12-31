// Godot 4.5 shader_language.cpp builtin_func_defs, in overload selection order.
// GLES3 vertex functions, with only sampler2D texture signatures. Each row is
// the return type followed by parameter types. Constructors are explicit casts
// in GLSL and are handled by the expression walker.
export interface ParticleSignature {
  result: string;
  parameters: string[];
  outputParameters?: number[];
}

const builtins = new Map<string, ParticleSignature[]>();

function define(names: string[], declarations: string[]): void {
  const signatures = declarations.map((declaration) => {
    const [result, ...parameters] = declaration.split(" ");
    return { result, parameters };
  });
  for (const name of names) builtins.set(name, signatures);
}

define([
  "radians",
  "degrees",
  "sin",
  "cos",
  "tan",
  "asin",
  "acos",
  "sinh",
  "cosh",
  "tanh",
  "asinh",
  "acosh",
  "atanh",
  "exp",
  "log",
  "exp2",
  "log2",
  "sqrt",
  "inversesqrt",
  "floor",
  "trunc",
  "round",
  "roundEven",
  "ceil",
  "fract",
  "normalize",
], ["float float", "vec2 vec2", "vec3 vec3", "vec4 vec4"]);
define(["atan"], [
  "float float",
  "vec2 vec2",
  "vec3 vec3",
  "vec4 vec4",
  "float float float",
  "vec2 vec2 vec2",
  "vec3 vec3 vec3",
  "vec4 vec4 vec4",
]);
define(["pow", "modf"], [
  "float float float",
  "vec2 vec2 vec2",
  "vec3 vec3 vec3",
  "vec4 vec4 vec4",
]);
define(["abs", "sign"], [
  "float float",
  "vec2 vec2",
  "vec3 vec3",
  "vec4 vec4",
  "int int",
  "ivec2 ivec2",
  "ivec3 ivec3",
  "ivec4 ivec4",
]);
define(["mod"], [
  "float float float",
  "vec2 vec2 vec2",
  "vec2 vec2 float",
  "vec3 vec3 vec3",
  "vec3 vec3 float",
  "vec4 vec4 vec4",
  "vec4 vec4 float",
]);
define(["min", "max"], [
  "float float float",
  "vec2 vec2 vec2",
  "vec2 vec2 float",
  "vec3 vec3 vec3",
  "vec3 vec3 float",
  "vec4 vec4 vec4",
  "vec4 vec4 float",
  "int int int",
  "ivec2 ivec2 ivec2",
  "ivec2 ivec2 int",
  "ivec3 ivec3 ivec3",
  "ivec3 ivec3 int",
  "ivec4 ivec4 ivec4",
  "ivec4 ivec4 int",
  "uint uint uint",
  "uvec2 uvec2 uvec2",
  "uvec2 uvec2 uint",
  "uvec3 uvec3 uvec3",
  "uvec3 uvec3 uint",
  "uvec4 uvec4 uvec4",
  "uvec4 uvec4 uint",
]);
define(["clamp"], [
  "float float float float",
  "vec2 vec2 vec2 vec2",
  "vec3 vec3 vec3 vec3",
  "vec4 vec4 vec4 vec4",
  "vec2 vec2 float float",
  "vec3 vec3 float float",
  "vec4 vec4 float float",
  "int int int int",
  "ivec2 ivec2 ivec2 ivec2",
  "ivec3 ivec3 ivec3 ivec3",
  "ivec4 ivec4 ivec4 ivec4",
  "ivec2 ivec2 int int",
  "ivec3 ivec3 int int",
  "ivec4 ivec4 int int",
  "uint uint uint uint",
  "uvec2 uvec2 uvec2 uvec2",
  "uvec3 uvec3 uvec3 uvec3",
  "uvec4 uvec4 uvec4 uvec4",
  "uvec2 uvec2 uint uint",
  "uvec3 uvec3 uint uint",
  "uvec4 uvec4 uint uint",
]);
define(["mix"], [
  "float float float float",
  "vec2 vec2 vec2 float",
  "vec2 vec2 vec2 bvec2",
  "vec2 vec2 vec2 vec2",
  "vec3 vec3 vec3 float",
  "vec3 vec3 vec3 bvec3",
  "vec3 vec3 vec3 vec3",
  "vec4 vec4 vec4 float",
  "vec4 vec4 vec4 bvec4",
  "vec4 vec4 vec4 vec4",
]);
define(["step"], [
  "float float float",
  "vec2 vec2 vec2",
  "vec3 vec3 vec3",
  "vec4 vec4 vec4",
  "vec2 float vec2",
  "vec3 float vec3",
  "vec4 float vec4",
]);
define(["smoothstep"], [
  "float float float float",
  "vec2 vec2 vec2 vec2",
  "vec3 vec3 vec3 vec3",
  "vec4 vec4 vec4 vec4",
  "vec2 float float vec2",
  "vec3 float float vec3",
  "vec4 float float vec4",
]);
define(["isnan", "isinf"], [
  "bool float",
  "bvec2 vec2",
  "bvec3 vec3",
  "bvec4 vec4",
]);
define(["floatBitsToInt"], [
  "int float",
  "ivec2 vec2",
  "ivec3 vec3",
  "ivec4 vec4",
]);
define(["floatBitsToUint"], [
  "uint float",
  "uvec2 vec2",
  "uvec3 vec3",
  "uvec4 vec4",
]);
define(["intBitsToFloat"], [
  "float int",
  "vec2 ivec2",
  "vec3 ivec3",
  "vec4 ivec4",
]);
define(["uintBitsToFloat"], [
  "float uint",
  "vec2 uvec2",
  "vec3 uvec3",
  "vec4 uvec4",
]);
define(["length"], ["float float", "float vec2", "float vec3", "float vec4"]);
define(["distance", "dot"], [
  "float float float",
  "float vec2 vec2",
  "float vec3 vec3",
  "float vec4 vec4",
]);
define(["cross"], ["vec3 vec3 vec3"]);
define(["reflect"], ["vec2 vec2 vec2", "vec3 vec3 vec3", "vec4 vec4 vec4"]);
define(["refract"], [
  "vec2 vec2 vec2 float",
  "vec3 vec3 vec3 float",
  "vec4 vec4 vec4 float",
]);
define(["faceforward"], [
  "vec2 vec2 vec2 vec2",
  "vec3 vec3 vec3 vec3",
  "vec4 vec4 vec4 vec4",
]);
define(["matrixCompMult"], [
  "mat2 mat2 mat2",
  "mat3 mat3 mat3",
  "mat4 mat4 mat4",
]);
define(["outerProduct"], [
  "mat2 vec2 vec2",
  "mat3 vec3 vec3",
  "mat4 vec4 vec4",
]);
define(["transpose", "inverse"], ["mat2 mat2", "mat3 mat3", "mat4 mat4"]);
define(["determinant"], ["float mat2", "float mat3", "float mat4"]);
define(["lessThan"], [
  "bvec2 vec2 vec2",
  "bvec3 vec3 vec3",
  "bvec4 vec4 vec4",
  "bvec2 ivec2 ivec2",
  "bvec3 ivec3 ivec3",
  "bvec4 ivec4 ivec4",
  "bvec3 uvec3 uvec3",
  "bvec4 uvec4 uvec4",
  "bvec2 uvec2 uvec2",
]);
define(["greaterThan", "lessThanEqual", "greaterThanEqual"], [
  "bvec2 vec2 vec2",
  "bvec3 vec3 vec3",
  "bvec4 vec4 vec4",
  "bvec2 ivec2 ivec2",
  "bvec3 ivec3 ivec3",
  "bvec4 ivec4 ivec4",
  "bvec2 uvec2 uvec2",
  "bvec3 uvec3 uvec3",
  "bvec4 uvec4 uvec4",
]);
define(["equal", "notEqual"], [
  "bvec2 vec2 vec2",
  "bvec3 vec3 vec3",
  "bvec4 vec4 vec4",
  "bvec2 ivec2 ivec2",
  "bvec3 ivec3 ivec3",
  "bvec4 ivec4 ivec4",
  "bvec2 uvec2 uvec2",
  "bvec3 uvec3 uvec3",
  "bvec4 uvec4 uvec4",
  "bvec2 bvec2 bvec2",
  "bvec3 bvec3 bvec3",
  "bvec4 bvec4 bvec4",
]);
define(["any", "all"], ["bool bvec2", "bool bvec3", "bool bvec4"]);
define(["not"], ["bvec2 bvec2", "bvec3 bvec3", "bvec4 bvec4"]);
define(["textureSize"], ["ivec2 sampler2D int"]);
define(["texture"], ["vec4 sampler2D vec2"]);
define(["textureProj"], ["vec4 sampler2D vec3", "vec4 sampler2D vec4"]);
define(["textureLod"], ["vec4 sampler2D vec2 float"]);
define(["texelFetch"], ["vec4 sampler2D ivec2 int"]);
define(["textureProjLod"], [
  "vec4 sampler2D vec3 float",
  "vec4 sampler2D vec4 float",
]);
define(["textureGrad"], ["vec4 sampler2D vec2 vec2 vec2"]);
define(["textureProjGrad"], [
  "vec4 sampler2D vec3 vec2 vec2",
  "vec4 sampler2D vec4 vec2 vec2",
]);
define(["packHalf2x16", "packUnorm2x16", "packSnorm2x16"], ["uint vec2"]);
define(["unpackHalf2x16", "unpackUnorm2x16", "unpackSnorm2x16"], ["vec2 uint"]);

// modf's second parameter is out; implicit conversion is only for input values.
builtins.set(
  "modf",
  builtins.get("modf")!.map((signature) => ({
    ...signature,
    outputParameters: [1],
  })),
);
builtins.set("emit_subparticle", [
  {
    result: "bool",
    parameters: ["mat4", "vec3", "vec4", "vec4", "uint"],
  },
]);

export function particleBuiltinSignatures(
  name: string,
): readonly ParticleSignature[] | undefined {
  return builtins.get(name);
}

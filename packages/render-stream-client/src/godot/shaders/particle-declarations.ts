import { parseHints, UnsupportedShaderError } from "./godot-shader";
import {
  closingToken,
  type IntegerConstant,
  integerExpression,
  isIdentifier,
  particleTokens,
  type ShaderToken,
  tokenText,
} from "./particle-tokens";
import { COMPONENTS } from "./shader-helpers";

interface ParticleUniformDeclaration {
  type: string;
  arrayLength?: number;
  hints: string[];
  defaultText: string | null;
}

/** Scan the actual top-level directives and evaluate integer uniform bounds.
 * Keep the particle program itself intact, including identifiers containing
 * directive text. No string evaluation is needed for particle uniform metadata. */
export function particleDeclarations(source: string): {
  logic: string;
  modes: string[];
  uniforms: Map<string, ParticleUniformDeclaration>;
} {
  const tokens = particleTokens(source);
  const constants = new Map<string, IntegerConstant>();
  const modes: string[] = [];
  const uniforms = new Map<string, ParticleUniformDeclaration>();
  let shaderType = "";
  let logic = "";
  let cursor = 0;
  for (let i = 0; i < tokens.length; i++) {
    const text = tokens[i].text;
    if (text === "{" || text === "(" || text === "[") {
      i = closingToken(tokens, i);
      continue;
    }
    if (text === "const" && /^(int|uint)$/.test(tokenText(tokens, i + 1))) {
      const name = tokenText(tokens, i + 2);
      if (tokenText(tokens, i + 3) === "=") {
        const end = declarationEnd(tokens, i);
        const value = integerExpression(tokens.slice(i + 4, end), constants);
        if (value?.type === tokenText(tokens, i + 1))
          constants.set(name, value);
      }
    }
    const uniform =
      text === "uniform" ||
      ((text === "global" || text === "instance") &&
        tokenText(tokens, i + 1) === "uniform");
    if (
      !uniform &&
      !["shader_type", "render_mode", "group_uniforms", "varying"].includes(
        text,
      )
    )
      continue;
    const end = declarationEnd(tokens, i);
    logic += source.slice(cursor, tokens[i].start);
    cursor = tokens[end].end;
    if (uniform) {
      const declaration = normalizeUniform(
        source,
        tokens.slice(i, end + 1),
        constants,
      );
      if (uniforms.has(declaration.name))
        throw new UnsupportedShaderError(
          `duplicate uniform "${declaration.name}"`,
        );
      uniforms.set(declaration.name, declaration.uniform);
    } else if (text === "varying") {
      throw new UnsupportedShaderError(
        "varying is not supported in particle shaders",
      );
    } else if (text === "shader_type") {
      if (end !== i + 2)
        throw new UnsupportedShaderError("invalid shader_type declaration");
      shaderType = tokens[i + 1].text;
      if (shaderType !== "particles")
        throw new UnsupportedShaderError(
          `unsupported shader_type "${shaderType}" (only particles)`,
        );
    } else if (text === "render_mode") {
      modes.push(
        ...source
          .slice(tokens[i].end, tokens[end].start)
          .split(",")
          .map((mode) => mode.trim()),
      );
    }
    i = end;
  }
  if (!shaderType)
    throw new UnsupportedShaderError("missing shader_type declaration");
  return {
    logic: logic + source.slice(cursor),
    modes,
    uniforms,
  };
}

function declarationEnd(tokens: ShaderToken[], start: number): number {
  for (let i = start; i < tokens.length; i++) {
    const text = tokens[i].text;
    if (text === ";") return i;
    if (text === "[" || text === "(" || text === "{")
      i = closingToken(tokens, i);
  }
  throw new UnsupportedShaderError(
    `unterminated declaration "${tokens[start].text}"`,
  );
}

function normalizeUniform(
  source: string,
  tokens: ShaderToken[],
  constants: ReadonlyMap<string, IntegerConstant>,
): { name: string; uniform: ParticleUniformDeclaration } {
  const qualifier = tokens[0].text === "uniform" ? "" : tokens[0].text;
  let i = qualifier ? 2 : 1;
  const precision = /^(lowp|mediump|highp)$/.test(tokenText(tokens, i))
    ? tokens[i++].text
    : "";
  const type = tokenText(tokens, i++);
  let bound: ShaderToken[] | undefined;
  if (tokenText(tokens, i) === "[") {
    const end = closingToken(tokens, i);
    bound = tokens.slice(i + 1, end);
    i = end + 1;
  }
  const name = tokenText(tokens, i++);
  const fail = (reason: string): never => {
    throw new UnsupportedShaderError(`uniform "${name || type}": ${reason}`);
  };
  if (!isIdentifier(name)) fail("expected a name");
  if (qualifier)
    throw new UnsupportedShaderError(
      `${qualifier} uniform "${name}" is not supported`,
    );
  if (precision) fail(`unsupported uniform type "${precision}"`);
  if (
    type !== "sampler2D" &&
    (!Object.hasOwn(COMPONENTS, type) || /^(uint|uvec[234])$/.test(type))
  )
    fail(`unsupported type "${type}"`);
  if (tokenText(tokens, i) === "[") {
    if (bound !== undefined) fail("multiple array bounds are not supported");
    const end = closingToken(tokens, i);
    bound = tokens.slice(i + 1, end);
    i = end + 1;
  }
  let arrayLength: number | undefined;
  if (bound !== undefined) {
    if (type === "sampler2D") fail("sampler arrays are not supported");
    const count = integerExpression(bound, constants);
    if (!count || count.value <= 0n || count.value > 0x7fffffffn)
      fail("array bound is not a positive integer constant");
    arrayLength = Number(count!.value);
  }
  if (![":", "=", ";"].includes(tokenText(tokens, i)))
    fail("unsupported declaration tail");
  const tail = source.slice(tokens[i].start, tokens.at(-1)!.start).trim();
  const eq = tail.indexOf("=");
  return {
    name,
    uniform: {
      type,
      ...(arrayLength === undefined ? {} : { arrayLength }),
      hints: parseHints(tail),
      defaultText: eq < 0 ? null : tail.slice(eq + 1).trim(),
    },
  };
}

// Uniform declarations in one spelling, read from the tokens before anything reads them by pattern.
import { UnsupportedShaderError } from "./godot-shader";
import {
  closingToken,
  declarationEnd,
  type IntegerConstant,
  integerExpression,
  isIdentifier,
  particleTokens,
  type ShaderToken,
  tokenText,
} from "./particle-tokens";

const PRECISION = /^(lowp|mediump|highp)$/;

/** `source` (without comments) with every array uniform written `type name[N]`, N a plain number:
 * Godot also takes the bound after the type, and as a constant integer expression. Throws for a
 * declaration this cannot read, so that none is dropped, and for a bound without a positive value.
 * A source already in that spelling is returned as it is. */
export function normalizeUniformDeclarations(source: string): string {
  const tokens = particleTokens(source);
  const constants = new Map<string, IntegerConstant>();
  let depth = 0;
  let out = "";
  let cursor = 0;
  for (let i = 0; i < tokens.length; i++) {
    const text = tokens[i].text;
    if (text === "{") depth++;
    else if (text === "}") depth--;
    else if (text === "const" && depth === 0)
      readIntegerConstants(tokens, i + 1, constants);
    if (text !== "uniform") continue;

    const end = declarationEnd(tokens, i);
    let next = i + 1;
    if (PRECISION.test(tokenText(tokens, next))) next++;
    const type = tokenText(tokens, next++);
    let open: number | undefined;
    if (tokenText(tokens, next) === "[") {
      open = next;
      next = closingToken(tokens, open) + 1;
    }
    const nameAt = next++;
    const name = tokenText(tokens, nameAt);
    let bounds = open === undefined ? 0 : 1;
    if (tokenText(tokens, next) === "[") {
      open = next;
      next = closingToken(tokens, open) + 1;
      bounds++;
    }
    if (
      bounds > 1 ||
      !isIdentifier(type) ||
      !isIdentifier(name) ||
      !/^[:=;]$/.test(tokenText(tokens, next))
    ) {
      const declaration = source
        .slice(tokens[i].start, tokens[end].end)
        .replace(/\s+/g, " ");
      throw new UnsupportedShaderError(
        `uniform declaration "${declaration}" is not supported`,
      );
    }
    i = end;
    if (open === undefined) continue;
    if (type.includes("sampler"))
      throw new UnsupportedShaderError(
        `sampler "${name}": sampler arrays are not supported`,
      );
    const close = closingToken(tokens, open);
    const count = integerExpression(tokens.slice(open + 1, close), constants);
    if (!count || count.value <= 0n || count.value > 0x7fffffffn)
      throw new UnsupportedShaderError(
        `uniform "${name}": array bound is not a positive integer constant`,
      );
    const bound = `[${count.value}]`;
    const from = tokens[open].start;
    const to = tokens[close].end;
    if (open < nameAt) {
      out += `${source.slice(cursor, from)} ${source.slice(to, tokens[nameAt].end)}${bound}`;
      cursor = tokens[nameAt].end;
    } else if (source.slice(from, to) !== bound) {
      out += source.slice(cursor, from) + bound;
      cursor = to;
    }
  }
  return out + source.slice(cursor);
}

/** Add the values of the `const int` / `const uint` declarators that start at `at`, after `const`.
 * One whose value this cannot compute is left out, and refused only where a bound needs it. */
function readIntegerConstants(
  tokens: ShaderToken[],
  at: number,
  constants: Map<string, IntegerConstant>,
): void {
  let next = PRECISION.test(tokenText(tokens, at)) ? at + 1 : at;
  const type = tokenText(tokens, next++);
  if (type !== "int" && type !== "uint") return;
  while (tokenText(tokens, next + 1) === "=") {
    const name = tokenText(tokens, next);
    const start = next + 2;
    let end = start;
    for (; end < tokens.length; end++) {
      const text = tokens[end].text;
      if (text === "," || text === ";") break;
      if (text === "(" || text === "[" || text === "{")
        end = closingToken(tokens, end);
    }
    const value = integerExpression(tokens.slice(start, end), constants);
    if (value?.type === type) constants.set(name, value);
    if (tokenText(tokens, end) !== ",") return;
    next = end + 1;
  }
}

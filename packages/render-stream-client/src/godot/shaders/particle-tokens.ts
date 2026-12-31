import { UnsupportedShaderError } from "./godot-shader";

export interface ShaderToken {
  text: string;
  start: number;
  end: number;
}

/** Lex identifiers and numeric literals as whole tokens, retaining source offsets. */
export function particleTokens(source: string): ShaderToken[] {
  const pattern =
    /[A-Za-z_]\w*|0[xX][\da-fA-F]+[uU]?|(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?[uUfF]?|<<=|>>=|\+\+|--|<<|>>|&&|\|\||[+\-*/%&|^!=<>]=|[^\s]/g;
  return Array.from(source.matchAll(pattern), (match) => ({
    text: match[0],
    start: match.index,
    end: match.index + match[0].length,
  }));
}

export function tokenText(tokens: ShaderToken[], i: number): string {
  return tokens[i]?.text ?? "";
}

export function isIdentifier(text: string): boolean {
  return /^[A-Za-z_]\w*$/.test(text);
}

/** Find the closing delimiter of an already-open group. */
export function closingToken(tokens: ShaderToken[], open: number): number {
  const first = tokenText(tokens, open);
  const last =
    first === "(" ? ")" : first === "[" ? "]" : first === "{" ? "}" : "";
  if (!last)
    throw new UnsupportedShaderError(`expected delimiter, got "${first}"`);
  let depth = 0;
  for (let i = open; i < tokens.length; i++) {
    if (tokens[i].text === first) depth++;
    if (tokens[i].text === last && --depth === 0) return i;
  }
  throw new UnsupportedShaderError(`unbalanced "${first}"`);
}

/** The `;` that ends the declaration starting at `start`. */
export function declarationEnd(tokens: ShaderToken[], start: number): number {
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

export interface IntegerConstant {
  type: "int" | "uint";
  value: bigint;
}

export function integerLiteral(text: string): IntegerConstant | undefined {
  if (!/^(?:0[xX][\da-fA-F]+|\d+)[uU]?$/.test(text)) return undefined;
  const unsigned = /[uU]$/.test(text);
  const value = BigInt(text.replace(/[uU]$/, ""));
  if (value > (unsigned ? 0xffffffffn : 0x7fffffffn)) return undefined;
  return {
    type: unsigned ? "uint" : "int",
    value,
  };
}

export const OPERATOR_PRECEDENCE: Readonly<Record<string, number>> = {
  "=": 1,
  "+=": 1,
  "-=": 1,
  "*=": 1,
  "/=": 1,
  "%=": 1,
  "<<=": 1,
  ">>=": 1,
  "&=": 1,
  "|=": 1,
  "^=": 1,
  "?": 2,
  "||": 3,
  "&&": 4,
  "|": 5,
  "^": 6,
  "&": 7,
  "==": 8,
  "!=": 8,
  "<": 9,
  "<=": 9,
  ">": 9,
  ">=": 9,
  "<<": 10,
  ">>": 10,
  "+": 11,
  "-": 11,
  "*": 12,
  "/": 12,
  "%": 12,
};

export function integerUnary(
  op: string,
  operand: IntegerConstant,
): IntegerConstant {
  const value =
    op === "-" ? -operand.value : op === "~" ? ~operand.value : operand.value;
  return {
    type: operand.type,
    value:
      operand.type === "uint"
        ? BigInt.asUintN(32, value)
        : BigInt.asIntN(32, value),
  };
}

function integerBinary(
  op: string,
  a: IntegerConstant,
  b: IntegerConstant,
): IntegerConstant {
  if (a.type !== b.type) throw new Error("mixed integer types");
  let value: bigint;
  switch (op) {
    case "+":
      value = a.value + b.value;
      break;
    case "-":
      value = a.value - b.value;
      break;
    case "*":
      value = a.value * b.value;
      break;
    case "/":
      value = a.value / b.value;
      break;
    case "%":
      value = a.value % b.value;
      break;
    case "&":
      value = a.value & b.value;
      break;
    case "|":
      value = a.value | b.value;
      break;
    case "^":
      value = a.value ^ b.value;
      break;
    case "<<":
    case ">>":
      if (b.value < 0n || b.value >= 32n) throw new Error("invalid shift");
      value = op === "<<" ? a.value << b.value : a.value >> b.value;
      break;
    default:
      throw new Error("unsupported constant operator");
  }
  if (a.type === "int" && (value < -0x80000000n || value > 0x7fffffffn))
    throw new Error("signed integer overflow");
  return {
    type: a.type,
    value:
      a.type === "uint" ? BigInt.asUintN(32, value) : BigInt.asIntN(32, value),
  };
}

/** Godot array bounds are typed integer constant expressions, with integer
 * division and 32-bit arithmetic. Refuse expressions outside this subset. */
export function integerExpression(
  tokens: ShaderToken[],
  constants: ReadonlyMap<string, IntegerConstant>,
): IntegerConstant | undefined {
  let next = 0;
  function expression(minPrecedence: number): IntegerConstant {
    const text = tokenText(tokens, next++);
    let left: IntegerConstant;
    if (text === "(") {
      left = expression(1);
      if (tokenText(tokens, next++) !== ")")
        throw new Error("unbalanced expression");
    } else if (text === "-" || text === "~" || text === "+") {
      const operand = expression(13);
      if (
        text === "-" &&
        operand.type === "int" &&
        operand.value === -0x80000000n
      )
        throw new Error("signed integer overflow");
      left = integerUnary(text, operand);
    } else {
      const constant = integerLiteral(text) ?? constants.get(text);
      if (!constant) throw new Error("unknown integer constant");
      left = constant;
    }
    for (;;) {
      const op = tokenText(tokens, next);
      const precedence = Object.hasOwn(OPERATOR_PRECEDENCE, op)
        ? OPERATOR_PRECEDENCE[op]
        : 0;
      if (precedence < minPrecedence) return left;
      next++;
      left = integerBinary(op, left, expression(precedence + 1));
    }
  }
  try {
    const value = expression(1);
    return next === tokens.length ? value : undefined;
  } catch {
    return undefined;
  }
}

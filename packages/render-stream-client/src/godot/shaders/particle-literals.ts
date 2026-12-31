import { UnsupportedShaderError } from "./godot-shader";
import {
  type ParticleSignature,
  particleBuiltinSignatures,
} from "./particle-signatures";
import {
  closingToken,
  type IntegerConstant,
  integerLiteral,
  integerUnary,
  isIdentifier,
  OPERATOR_PRECEDENCE,
  particleTokens,
  type ShaderToken,
  tokenText,
} from "./particle-tokens";
import { COMPONENTS } from "./shader-helpers";

export interface Expression {
  type: string;
  start: number;
  end: number;
  integer?: IntegerConstant;
  /** The bare decimal literals that make up this value, while only its context says whether they
   *  are integers or floats. */
  open?: number[];
}

interface FunctionDeclaration {
  name: string;
  signature: ParticleSignature;
  arguments: string[];
  body: number;
}

const QUALIFIERS = new Set([
  "const",
  "lowp",
  "mediump",
  "highp",
  "in",
  "out",
  "inout",
]);
const PARTICLE_TYPES: Record<string, string> = {};
for (const [type, names] of [
  [
    "float",
    "TIME LIFETIME DELTA MASS AMOUNT_RATIO COLLISION_DEPTH INTERPOLATE_TO_END PI TAU E",
  ],
  [
    "uint",
    "NUMBER INDEX RANDOM_SEED FLAG_EMIT_POSITION FLAG_EMIT_ROT_SCALE FLAG_EMIT_VELOCITY FLAG_EMIT_COLOR FLAG_EMIT_CUSTOM",
  ],
  ["vec3", "VELOCITY COLLISION_NORMAL ATTRACTOR_FORCE EMITTER_VELOCITY"],
  [
    "vec4",
    "COLOR CUSTOM USERDATA1 USERDATA2 USERDATA3 USERDATA4 USERDATA5 USERDATA6",
  ],
  ["mat4", "TRANSFORM EMISSION_TRANSFORM"],
  [
    "bool",
    "ACTIVE RESTART RESTART_POSITION RESTART_ROT_SCALE RESTART_VELOCITY RESTART_COLOR RESTART_CUSTOM COLLIDED",
  ],
]) {
  for (const name of names.split(" ")) PARTICLE_TYPES[name] = type;
}

function scalarType(type: string): string {
  if (/^vec[234]$|^mat[234]$/.test(type)) return "float";
  if (/^ivec[234]$/.test(type)) return "int";
  if (/^uvec[234]$/.test(type)) return "uint";
  if (/^bvec[234]$/.test(type)) return "bool";
  return type;
}

function vectorType(scalar: string, width: number): string {
  if (width === 1) return scalar;
  return `${scalar === "float" ? "vec" : `${scalar[0]}vec`}${width}`;
}

const INTEGER_OPERATORS = new Set(["%", "<<", ">>", "&", "|", "^"]);

function unsupported(name: string, reason: string): never {
  throw new UnsupportedShaderError(`particle shader "${name}": ${reason}`);
}

/** Godot accepts input scalar constants during overload resolution, in builtin
 * declaration order, and in a user function only if it has no overloads.
 * Assignments, return types and operators require their original operand types.
 * Walk the typed expressions before renaming builtins or material identifiers,
 * so an integer overload and integer arithmetic never receive float literals. */
export function convertParticleLiterals(
  source: string,
  uniforms: ReadonlyMap<string, string>,
  renameField: (name: string) => string = (name) => name,
): string {
  const globals = [...Object.entries(PARTICLE_TYPES), ...uniforms];
  return new TypedWalk(source, globals, renameField).convert();
}

/** The typed walk. As it stands it is the particle translator's; the canvas translator overrides
 *  the protected methods and reads `integerLiterals`. */
export class TypedWalk {
  /** The tokens of the bare literals that a context needs as integers. */
  readonly integerLiterals = new Set<number>();
  protected readonly tokens: ShaderToken[];
  protected readonly scopes: Map<string, string>[];
  private readonly functions = new Map<string, ParticleSignature[]>();
  private readonly declarations = new Map<number, FunctionDeclaration>();
  private readonly structs = new Map<string, Map<string, string>>();
  private readonly replacements: {
    start: number;
    end: number;
    text: string;
  }[] = [];
  protected next = 0;
  private returnType = "void";

  constructor(
    private readonly source: string,
    globals: Iterable<readonly [string, string]>,
    private readonly renameField: (name: string) => string = (name) => name,
  ) {
    this.tokens = particleTokens(source);
    this.scopes = [new Map(globals)];
    this.collectFunctions();
  }

  convert(): string {
    while (this.next < this.tokens.length) {
      const declaration = this.declarations.get(this.next);
      if (declaration) {
        this.next = declaration.body;
        this.returnType = declaration.signature.result;
        this.scopes.push(
          new Map([
            ...this.functionBuiltins(declaration.name),
            ...declaration.arguments.map(
              (name, i) => [name, declaration.signature.parameters[i]] as const,
            ),
          ]),
        );
        this.block();
        this.scopes.pop();
      } else if (this.otherDeclaration()) {
      } else if (this.peek() === "struct") {
        this.structDeclaration();
      } else if (this.isDeclaration()) {
        this.variableDeclaration();
      } else {
        unsupported(this.peek(), "unrecognized top-level declaration");
      }
    }
    let output = this.source;
    for (const { start, end, text } of this.replacements.sort(
      (a, b) => b.start - a.start,
    ))
      output = output.slice(0, start) + text + output.slice(end);
    return output;
  }

  /** Reads a top-level declaration that only this dialect has. */
  protected otherDeclaration(): boolean {
    return false;
  }

  /** The built-ins that only the stage function `name` sees. */
  protected functionBuiltins(_name: string): [string, string][] {
    return [];
  }

  protected builtinSignatures(
    name: string,
  ): readonly ParticleSignature[] | undefined {
    return particleBuiltinSignatures(name);
  }

  /** Whether an argument with no single known value still converts to `type`. */
  protected folds(_argument: Expression, _type: string): boolean {
    return false;
  }

  private keepInteger(type: string, value: Expression): void {
    if (scalarType(type) !== "int") return;
    for (const token of value.open ?? []) this.integerLiterals.add(token);
  }

  /** The literals still open in `left op right`; keeps those that `op` or the other side needs. */
  private openIn(
    op: string,
    left: Expression,
    right: Expression,
  ): number[] | undefined {
    if (OPERATOR_PRECEDENCE[op] === 1) this.keepInteger(left.type, right);
    else if (INTEGER_OPERATORS.has(op)) {
      this.keepInteger("int", left);
      this.keepInteger("int", right);
    } else if (left.open && right.open) {
      // A comparison of literals alone reads the same either way.
      if (/^[-+*/?]$/.test(op)) return [...left.open, ...right.open];
    } else {
      this.keepInteger(right.type, left);
      this.keepInteger(left.type, right);
    }
    return undefined;
  }

  protected peek(offset = 0): string {
    return tokenText(this.tokens, this.next + offset);
  }

  private take(text: string): boolean {
    if (this.peek() !== text) return false;
    this.next++;
    return true;
  }

  private expect(text: string): void {
    if (!this.take(text))
      unsupported(this.peek() || "end of source", `expected "${text}"`);
  }

  protected identifier(): string {
    const name = this.peek();
    if (!isIdentifier(name)) unsupported(name, "expected identifier");
    this.next++;
    return name;
  }

  private isType(name: string): boolean {
    return (
      Object.hasOwn(COMPONENTS, name) ||
      name === "sampler2D" ||
      this.structs.has(name)
    );
  }

  private isDeclaration(): boolean {
    return (
      QUALIFIERS.has(this.peek()) ||
      (this.isType(this.peek()) && this.peek(1) !== "(")
    );
  }

  private lookup(name: string): string {
    for (let i = this.scopes.length - 1; i >= 0; i--) {
      const type = this.scopes[i].get(name);
      if (type) return type;
    }
    return "";
  }

  private collectFunctions(): void {
    const tokens = this.tokens;
    for (let i = 0; i < tokens.length; i++) {
      const declarationStart = i;
      while (QUALIFIERS.has(tokenText(tokens, i))) i++;
      const text = tokenText(tokens, i);
      if (text === "struct")
        this.structs.set(tokenText(tokens, i + 1), new Map());
      let nameIndex = i + 1;
      let resultType = text;
      if (tokenText(tokens, nameIndex) === "[") {
        nameIndex = closingToken(tokens, nameIndex) + 1;
        resultType = `${text}[]`;
      }
      if (
        isIdentifier(text) &&
        isIdentifier(tokenText(tokens, nameIndex)) &&
        tokenText(tokens, nameIndex + 1) === "("
      ) {
        const close = closingToken(tokens, nameIndex + 1);
        if (tokenText(tokens, close + 1) === "{") {
          const name = tokens[nameIndex].text;
          const signature: ParticleSignature = {
            result: resultType,
            parameters: [],
            outputParameters: [],
          };
          const args: string[] = [];
          this.next = nameIndex + 2;
          while (this.next < close) {
            let output = false;
            while (QUALIFIERS.has(this.peek())) {
              output ||= this.peek() === "out" || this.peek() === "inout";
              this.next++;
            }
            const baseType = this.identifier();
            let type = this.arrayType(baseType);
            const arg = this.identifier();
            type = this.arrayType(type);
            if (
              /^(?:[iu]?sampler(?:2D|2DArray|3D)|sampler(?:Cube|CubeArray|ExternalOES))$/.test(
                baseType,
              ) &&
              baseType !== "sampler2D"
            )
              unsupported(arg, `unsupported sampler type "${baseType}"`);
            if (output) signature.outputParameters!.push(args.length);
            args.push(arg);
            signature.parameters.push(type);
            if (this.next < close) this.expect(",");
          }
          this.declarations.set(declarationStart, {
            name,
            signature,
            arguments: args,
            body: close + 1,
          });
          const overloads = this.functions.get(name) ?? [];
          overloads.push(signature);
          this.functions.set(name, overloads);
          i = closingToken(tokens, close + 1);
          continue;
        }
      }
      if (text === "{" || text === "(" || text === "[")
        i = closingToken(tokens, i);
    }
    this.next = 0;
  }

  protected arrayType(type: string): string {
    if (this.peek() !== "[") return type;
    this.next = closingToken(this.tokens, this.next) + 1;
    return `${type}[]`;
  }

  private structDeclaration(): void {
    this.expect("struct");
    const name = this.identifier();
    const fields = this.structs.get(name)!;
    this.expect("{");
    while (!this.take("}")) this.variableDeclaration(fields, true);
    this.expect(";");
  }

  private replaceField(index: number): void {
    const token = this.tokens[index];
    const text = this.renameField(token.text);
    if (text !== token.text)
      this.replacements.push({ start: token.start, end: token.end, text });
  }

  private variableDeclaration(
    scope = this.scopes.at(-1)!,
    fields = false,
  ): void {
    while (QUALIFIERS.has(this.peek())) this.next++;
    const type = this.arrayType(this.identifier());
    for (;;) {
      const name = this.identifier();
      if (fields) this.replaceField(this.next - 1);
      const declared = this.arrayType(type);
      if (this.take("=")) {
        const expression = this.expression();
        this.requireType(name, declared, expression.type);
        this.keepInteger(declared, expression);
      }
      scope.set(name, declared);
      if (!this.take(",")) break;
    }
    this.expect(";");
  }

  private block(): void {
    this.expect("{");
    this.scopes.push(new Map());
    while (!this.take("}")) {
      if (!this.peek()) unsupported("block", "missing closing brace");
      this.statement();
    }
    this.scopes.pop();
  }

  private scopedStatement(): void {
    this.scopes.push(new Map());
    this.statement();
    this.scopes.pop();
  }

  private condition(name: string): void {
    this.expect("(");
    this.requireType(name, "bool", this.expression().type);
    this.expect(")");
  }

  private statement(): void {
    if (this.peek() === "{") {
      this.block();
    } else if (this.take("if")) {
      this.condition("if");
      this.scopedStatement();
      if (this.take("else")) this.scopedStatement();
    } else if (this.take("while")) {
      this.condition("while");
      this.scopedStatement();
    } else if (this.take("do")) {
      this.scopedStatement();
      this.expect("while");
      this.condition("while");
      this.expect(";");
    } else if (this.take("for")) {
      this.scopes.push(new Map());
      this.expect("(");
      if (this.isDeclaration()) this.variableDeclaration();
      else {
        this.expressionList(";");
      }
      if (!this.take(";")) {
        this.requireType("for", "bool", this.expression().type);
        this.expect(";");
      }
      this.expressionList(")");
      this.scopedStatement();
      this.scopes.pop();
    } else if (this.take("switch")) {
      this.expect("(");
      this.keepInteger("int", this.expression());
      this.expect(")");
      this.block();
    } else if (this.take("case")) {
      this.keepInteger("int", this.expression());
      this.expect(":");
    } else if (this.take("default")) {
      this.expect(":");
    } else if (this.take("return")) {
      if (!this.take(";")) {
        const value = this.expression();
        this.requireType("return", this.returnType, value.type);
        this.keepInteger(this.returnType, value);
        this.expect(";");
      }
    } else if (
      this.take("break") ||
      this.take("continue") ||
      this.take("discard")
    ) {
      this.expect(";");
    } else if (this.isDeclaration()) {
      this.variableDeclaration();
    } else {
      this.expressionList(";");
    }
  }

  private expressionList(end: string): void {
    if (this.take(end)) return;
    do {
      const expression = this.expression();
      if (!expression.type)
        unsupported(
          tokenText(this.tokens, expression.start),
          "cannot determine expression type",
        );
    } while (this.take(","));
    this.expect(end);
  }

  private requireType(name: string, expected: string, actual: string): void {
    if (expected !== actual)
      unsupported(
        name,
        `expected ${expected}, got ${actual || "unknown type"}`,
      );
  }

  private expression(minPrecedence = 1): Expression {
    let left = this.operand();
    for (;;) {
      const op = this.peek();
      const precedence = Object.hasOwn(OPERATOR_PRECEDENCE, op)
        ? OPERATOR_PRECEDENCE[op]
        : 0;
      if (precedence < minPrecedence) return left;
      this.next++;
      if (op === "?") {
        this.requireType("?:", "bool", left.type);
        const yes = this.expression();
        this.expect(":");
        const no = this.expression(precedence);
        this.requireType("?:", yes.type, no.type);
        const open = this.openIn(op, yes, no);
        left = { type: yes.type, start: left.start, end: no.end, open };
      } else {
        const right = this.expression(precedence === 1 ? 1 : precedence + 1);
        left = {
          type: this.binaryType(op, left.type, right.type),
          start: left.start,
          end: right.end,
          open: this.openIn(op, left, right),
        };
      }
    }
  }

  private operand(): Expression {
    const start = this.next;
    const text = this.peek();
    this.next++;
    let expression: Expression;
    if (["-", "+", "~", "!", "++", "--"].includes(text)) {
      const value = this.operand();
      expression = { type: value.type, start, end: value.end };
      if (text === "-" || text === "+") {
        expression.open = value.open;
        if (value.integer)
          expression.integer = integerUnary(text, value.integer);
      }
      if (text === "~") this.keepInteger("int", value);
      if (text === "!") this.requireType("!", "bool", value.type);
    } else if (text === "(") {
      expression = this.expression();
      this.expect(")");
      expression = { ...expression, start, end: this.next };
    } else {
      const integer = integerLiteral(text);
      if (integer) {
        expression = { type: integer.type, integer, start, end: this.next };
        if (/^\d+$/.test(text)) expression.open = [start];
      } else if (
        /[.eEfF]/.test(text) &&
        /^(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?[fF]?$/.test(text)
      )
        expression = { type: "float", start, end: this.next };
      else if (text === "true" || text === "false")
        expression = { type: "bool", start, end: this.next };
      else if (isIdentifier(text)) {
        let type = text;
        if (this.isType(text) && this.peek() === "[")
          type = this.arrayType(text);
        expression =
          this.peek() === "("
            ? this.call(text, type, start)
            : { type: this.lookup(text), start, end: this.next };
      } else {
        unsupported(text, "unrecognized expression");
      }
    }

    for (;;) {
      let type = expression.type;
      if (this.take("[")) {
        const index = this.expression();
        if (index.type !== "int" && index.type !== "uint")
          unsupported("[]", "expected integer index");
        this.keepInteger("int", index);
        this.expect("]");
        if (type.endsWith("[]")) type = type.slice(0, -2);
        else if (/^mat[234]$/.test(type)) type = `vec${type.at(-1)}`;
        else if (/^[biu]?vec[234]$/.test(type)) type = scalarType(type);
        else unsupported("[]", `cannot index ${type || "unknown type"}`);
      } else if (this.take(".")) {
        const member = this.identifier();
        const memberIndex = this.next - 1;
        if (type.endsWith("[]") && member === "length") {
          this.expect("(");
          this.expect(")");
          type = "int";
        } else if (
          /^[biu]?vec[234]$/.test(type) &&
          /^(?:[xyzw]{1,4}|[rgba]{1,4}|[stpq]{1,4})$/.test(member)
        ) {
          type = vectorType(scalarType(type), member.length);
        } else {
          const memberType = this.structs.get(type)?.get(member);
          if (memberType) this.replaceField(memberIndex);
          type = memberType ?? "";
        }
      } else if (this.take("++") || this.take("--")) {
        // Postfix operators preserve the operand type, but are not constants.
      } else return expression;
      expression = { type, start, end: this.next };
    }
  }

  private binaryType(op: string, left: string, right: string): string {
    if (!left || !right) unsupported(op, "cannot determine operand types");
    if (op === "=") {
      this.requireType(op, left, right);
      return left;
    }
    if (OPERATOR_PRECEDENCE[op] === 1) {
      const result = this.binaryType(op.slice(0, -1), left, right);
      this.requireType(op, left, result);
      return left;
    }
    if (op === "&&" || op === "||") {
      this.requireType(op, "bool", left);
      this.requireType(op, "bool", right);
      return "bool";
    }
    if (["==", "!=", "<", ">", "<=", ">="].includes(op)) {
      this.requireType(op, left, right);
      if (
        left.endsWith("[]") ||
        (op !== "==" && op !== "!=" && !/^(int|uint|float)$/.test(left))
      )
        unsupported(op, `invalid operand type ${left}`);
      return "bool";
    }
    const integersOnly = ["%", "<<", ">>", "&", "|", "^"].includes(op);
    const allowed = integersOnly
      ? /^(int|uint|[iu]vec[234])$/
      : /^(int|uint|float|[iu]?vec[234]|mat[234])$/;
    if (allowed.test(left) && allowed.test(right)) {
      if (left === right || scalarType(left) === right) return left;
      if (!["%", "<<", ">>"].includes(op) && scalarType(right) === left)
        return right;
    }
    if (
      op === "*" &&
      /^[mv]/.test(left) &&
      /^[mv]/.test(right) &&
      left.at(-1) === right.at(-1)
    ) {
      if (left.startsWith("mat") && right.startsWith("vec")) return right;
      if (left.startsWith("vec") && right.startsWith("mat")) return left;
    }
    unsupported(op, `incompatible operands ${left} and ${right}`);
  }

  private call(
    name: string,
    constructorType: string,
    start: number,
  ): Expression {
    this.expect("(");
    const args: Expression[] = [];
    if (!this.take(")")) {
      do {
        args.push(this.expression());
      } while (this.take(","));
      this.expect(")");
    }
    const end = this.next;
    if (this.isType(name)) {
      if (args.some((arg) => !arg.type))
        unsupported(name, "unknown constructor argument type");
      // An array or a struct takes its elements as they are.
      const fields = [...(this.structs.get(name)?.values() ?? [])];
      args.forEach((arg, i) => {
        const element = constructorType.endsWith("[]")
          ? constructorType.slice(0, -2)
          : fields[i];
        this.keepInteger(element ?? "", arg);
      });
      const argument = args[0]?.integer;
      // Godot also reduces scalar constructors of convertible constants.
      const integer =
        args.length === 1 &&
        argument &&
        (name === "int" || name === "uint") &&
        this.canConvertInteger(argument, name)
          ? ({ type: name, value: argument.value } as IntegerConstant)
          : undefined;
      return {
        type: constructorType,
        start,
        end,
        ...(integer ? { integer } : {}),
      };
    }
    const local = this.functions.get(name);
    const signatures = local ?? this.builtinSignatures(name);
    const convert = local ? local.length === 1 : name !== "emit_subparticle";
    const matches = signatures?.filter(
      (candidate) =>
        candidate.parameters.length === args.length &&
        candidate.parameters.every((expected, i) => {
          const arg = args[i];
          if (candidate.outputParameters?.includes(i))
            return arg.type === expected && !arg.integer;
          if (arg.type === expected) return true;
          if (!convert) return false;
          return arg.integer !== undefined
            ? this.canConvertInteger(arg.integer, expected)
            : this.folds(arg, expected);
        }),
    );
    const signature = matches?.[0];
    if (!signature || (local && matches!.length !== 1))
      unsupported(name, "cannot resolve function signature");
    for (let i = 0; i < args.length; i++) {
      const arg = args[i];
      const target = signature.parameters[i];
      this.keepInteger(target, arg);
      if (arg.type === target || !arg.integer) continue;
      const value = arg.integer.value;
      this.replacements.push({
        start: this.tokens[arg.start].start,
        end: this.tokens[arg.end - 1].end,
        text:
          target === "float"
            ? `${value}.0`
            : target === "uint"
              ? `${value}u`
              : String(value),
      });
    }
    return { type: signature.result, start, end };
  }

  private canConvertInteger(constant: IntegerConstant, type: string): boolean {
    if (constant.type === type || type === "float") return true;
    if (type === "uint") return constant.value >= 0n;
    if (type === "int") return constant.value <= 0x7fffffffn;
    return false;
  }
}

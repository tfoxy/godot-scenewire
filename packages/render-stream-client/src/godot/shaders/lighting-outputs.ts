// `fragment()`'s lighting built-ins in an item-space program, which has no light pass.
//
// Godot starts NORMAL from the normal texture and LIGHT_VERTEX / SHADOW_VERTEX from the vertex
// position (canvas.glsl, 4.5.1), neither of which the renderer's fragment stage has. The names
// become locals with placeholder starts, and a shader is taken only when nothing that depends on
// them can reach the picture.
//
// The proof is deliberately not a data-flow analysis. The lighting names are tainted, and so is
// every name assigned or declared from an expression naming a tainted one, repeated until nothing
// changes, without regard to order or branch; a taint is never cleared. A tainted name may then
// appear only in a plain declaration or assignment whose target is not COLOR. Everything else
// that names one is refused.

import { hasToken, UnsupportedShaderError } from "./godot-shader";

export type ItemLightingOutput =
  | "NORMAL"
  | "NORMAL_MAP"
  | "NORMAL_MAP_DEPTH"
  | "LIGHT_VERTEX"
  | "SHADOW_VERTEX";

const OUTPUTS: readonly ItemLightingOutput[] = [
  "NORMAL",
  "NORMAL_MAP",
  "NORMAL_MAP_DEPTH",
  "LIGHT_VERTEX",
  "SHADOW_VERTEX",
];

/** The tainted built-ins: each one's local, with its type and start value. NORMAL_MAP and
 *  NORMAL_MAP_DEPTH start as Godot's do; the others are placeholders. SPECULAR_SHININESS is an
 *  input (the specular texture), tainted only for a renderer without canvas textures' maps. */
const LOCALS: Record<ItemLightingOutput | "SPECULAR_SHININESS", string> = {
  NORMAL: "vec3 NORMAL = vec3(0.0, 0.0, 1.0);",
  NORMAL_MAP: "vec3 NORMAL_MAP = vec3(0.0, 0.0, 1.0);",
  NORMAL_MAP_DEPTH: "float NORMAL_MAP_DEPTH = 1.0;",
  LIGHT_VERTEX: "vec3 LIGHT_VERTEX = vec3(0.0);",
  SHADOW_VERTEX: "vec2 SHADOW_VERTEX = vec2(0.0);",
  SPECULAR_SHININESS: "vec4 SPECULAR_SHININESS = vec4(1.0);",
};

/** Built-ins a helper must not name if a tainted value is passed to it. */
const HELPER_BUILTINS = [
  "TIME",
  "PI",
  "TAU",
  "E",
  "COLOR",
  "UV",
  "TEXTURE",
  "TEXTURE_PIXEL_SIZE",
  "SCREEN_UV",
  "SCREEN_PIXEL_SIZE",
  "AT_LIGHT_PASS",
];

export interface LightingHelper {
  name: string;
  /** The whole function, head and body. */
  text: string;
}

/** `name` used as a name of its own, not as a member or swizzle (`v.name`). */
function names(text: string, name: string): boolean {
  return new RegExp(`(?<![\\w.])${name}(?![\\w])`).test(text);
}

/** The index of the bracket closing the one at `open`. */
function closing(src: string, open: number): number {
  let depth = 0;
  for (let i = open; i < src.length; i++) {
    if ("([{".includes(src[i])) depth++;
    else if (")]}".includes(src[i]) && --depth === 0) return i;
  }
  throw new UnsupportedShaderError("unbalanced brackets");
}

/** `src` cut at every `separator` outside brackets. */
function splitOutside(src: string, separator: string): string[] {
  const out: string[] = [];
  let depth = 0;
  let start = 0;
  for (let i = 0; i < src.length; i++) {
    if ("([{".includes(src[i])) depth++;
    else if (")]}".includes(src[i])) depth--;
    else if (src[i] === separator && depth === 0) {
      out.push(src.slice(start, i));
      start = i + 1;
    }
  }
  out.push(src.slice(start));
  return out;
}

/** One simple statement, or one expression that decides control flow. */
interface Unit {
  text: string;
  condition: boolean;
}

/** Cut a function body into its units. */
function scanUnits(src: string): Unit[] {
  const units: Unit[] = [];
  let i = 0;
  const space = () => {
    while (i < src.length && /\s/.test(src[i])) i++;
  };
  const keyword = (word: string): boolean => {
    space();
    if (!src.startsWith(word, i) || /\w/.test(src[i + word.length] ?? ""))
      return false;
    i += word.length;
    return true;
  };
  const push = (text: string, condition: boolean) =>
    units.push({ text: text.trim(), condition });
  const parens = (): string => {
    space();
    if (src[i] !== "(")
      throw new UnsupportedShaderError("a control statement without `(`");
    const close = closing(src, i);
    const inner = src.slice(i + 1, close);
    i = close + 1;
    return inner;
  };
  /** Up to the next `;` (or `stop`) outside brackets. */
  const upTo = (stop: string): string => {
    const start = i;
    let depth = 0;
    for (; i < src.length; i++) {
      if ("([{".includes(src[i])) depth++;
      else if (")]}".includes(src[i])) {
        if (depth === 0) break;
        depth--;
      } else if (src[i] === stop && depth === 0) break;
    }
    const text = src.slice(start, i);
    if (src[i] === stop) i++;
    return text;
  };
  const statement = (): void => {
    space();
    if (i >= src.length) return;
    if (src[i] === "{") {
      const close = closing(src, i);
      i++;
      for (space(); i < close; space()) statement();
      i = close + 1;
    } else if (")]}".includes(src[i])) {
      throw new UnsupportedShaderError("unbalanced brackets");
    } else if (keyword("if")) {
      push(parens(), true);
      statement();
      if (keyword("else")) statement();
    } else if (keyword("while") || keyword("switch")) {
      push(parens(), true);
      statement();
    } else if (keyword("for")) {
      const head = splitOutside(parens(), ";");
      // The middle part is the condition; any other shape of head is taken as one.
      head.forEach((part, k) => {
        push(part, head.length !== 3 || k === 1);
      });
      statement();
    } else if (keyword("do")) {
      statement();
      if (keyword("while")) push(parens(), true);
      upTo(";");
    } else if (keyword("case")) {
      push(upTo(":"), true);
    } else if (keyword("default")) {
      upTo(":");
    } else {
      push(upTo(";"), false);
    }
  };
  for (space(); i < src.length; space()) statement();
  return units;
}

interface Write {
  target: string;
  /** The text whose names flow into `target`. */
  text: string;
}

/** An assignment or increment inside an expression. */
const INNER_WRITE = /\+\+|--|<<=|>>=|(?<![=!<>])=(?!=)/;

/** What a simple statement writes, or null when it is not one this scan reads. */
function writesOf(text: string): Write[] | null {
  if (/^(return|discard|break|continue)?$/.test(text)) return [];
  const declaration =
    /^(?:const\s+)?(?:(?:lowp|mediump|highp)\s+)?(?!return\b|else\b)[A-Za-z_]\w*(?:\s*\[[^\]]*\])?\s+(?=[A-Za-z_])/.exec(
      text,
    );
  if (declaration) {
    const out: Write[] = [];
    for (const one of splitOutside(text.slice(declaration[0].length), ",")) {
      const d =
        /^\s*([A-Za-z_]\w*)\s*(\[[^\]]*\])?\s*(?:=(?!=)([\s\S]*))?$/.exec(one);
      if (!d || INNER_WRITE.test(`${d[2] ?? ""} ${d[3] ?? ""}`)) return null;
      out.push({ target: d[1], text: one });
    }
    return out;
  }
  const head = /^[A-Za-z_]\w*/.exec(text);
  if (!head) return null;
  // The rest of the left side: members, swizzles and indices.
  let i = head[0].length;
  let indices = "";
  for (;;) {
    const member = /^\s*\.\s*[A-Za-z_]\w*/.exec(text.slice(i));
    if (member) {
      i += member[0].length;
      continue;
    }
    const open = /^\s*\[/.exec(text.slice(i));
    if (!open) break;
    const at = i + open[0].length - 1;
    const close = closing(text, at);
    indices += ` ${text.slice(at + 1, close)}`;
    i = close + 1;
  }
  const operator = /^\s*(?:<<|>>|[-+*/%&|^])?=(?!=)/.exec(text.slice(i));
  if (!operator) return null;
  const value = text.slice(i + operator[0].length);
  if (INNER_WRITE.test(`${indices} ${value}`)) return null;
  return [{ target: head[0], text }];
}

/** The helpers `body` calls, transitively. */
function reached(
  helpers: readonly LightingHelper[],
  body: string,
): LightingHelper[] {
  const out = new Set<LightingHelper>();
  const queue = [body];
  for (let text = queue.pop(); text !== undefined; text = queue.pop()) {
    for (const h of helpers) {
      if (out.has(h) || !hasToken(text, h.name)) continue;
      out.add(h);
      queue.push(h.text.slice(h.text.indexOf("{")));
    }
  }
  return [...out];
}

/** The names of the helpers `text` calls with a tainted name in the arguments. */
function calledWithTaint(
  text: string,
  helpers: readonly LightingHelper[],
  tainted: ReadonlyMap<string, string>,
): string[] {
  const out: string[] = [];
  for (const name of new Set(helpers.map((h) => h.name))) {
    for (const call of text.matchAll(
      new RegExp(`(?<![\\w.])${name}\\s*\\(`, "g"),
    )) {
      const open = call.index + call[0].length - 1;
      const args = text.slice(open + 1, closing(text, open));
      if ([...tainted.keys()].some((t) => names(args, t))) out.push(name);
    }
  }
  return out;
}

/**
 * Check `fragment()`'s use of the lighting built-ins, or throw `UnsupportedShaderError`.
 * Returns the locals the entry function declares and the lighting outputs the code writes.
 * `helperText` is all top-level code outside the stage functions, `helpers` the functions in it,
 * `unnamedBlock` whether it holds a `{ … }` block that is none of them, and `varyings` the names
 * a helper reads without being passed them.
 */
export function checkLightingOutputs(input: {
  body: string;
  helperText: string;
  helpers: readonly LightingHelper[];
  unnamedBlock: boolean;
  varyings: readonly string[];
  /** SPECULAR_SHININESS is a real input (the caller declares it), so it taints nothing. */
  canvasMaps?: boolean;
}): { locals: string[]; written: ItemLightingOutput[] } {
  const { body, helpers } = input;
  const sources = Object.keys(LOCALS) as (keyof typeof LOCALS)[];
  for (const source of sources)
    if (hasToken(input.helperText, source))
      throw new UnsupportedShaderError(
        `unsupported built-in "${source}" outside fragment()`,
      );
  const used = sources.filter(
    (source) =>
      hasToken(body, source) &&
      !(input.canvasMaps && source === "SPECULAR_SHININESS"),
  );
  if (used.length === 0) return { locals: [], written: [] };
  // Such a block could be a function the proof would then never look into.
  if (input.unnamedBlock)
    throw new UnsupportedShaderError(
      `${used[0]} cannot be followed past a top-level { } block that is not a function`,
    );

  const units = scanUnits(body).map((u) => ({
    ...u,
    writes: u.condition ? null : writesOf(u.text),
  }));
  /** Tainted name -> the built-in its value came from. */
  const tainted = new Map<string, string>(used.map((name) => [name, name]));
  const origin = (text: string): string | undefined => {
    for (const [name, from] of tainted) if (names(text, name)) return from;
    return undefined;
  };
  for (let size = 0; size !== tainted.size; ) {
    size = tainted.size;
    for (const unit of units) {
      for (const write of unit.writes ?? []) {
        const from = origin(write.text);
        if (from !== undefined && !tainted.has(write.target))
          tainted.set(write.target, from);
      }
    }
  }

  const refuse = (from: string, how: string): never => {
    throw new UnsupportedShaderError(
      `${from} can affect the picture, and there is no light or normal texture to start it from: ${how}`,
    );
  };
  for (const unit of units) {
    const from = origin(unit.text);
    if (from === undefined) continue;
    const quoted = `"${unit.text.replace(/\s+/g, " ")}"`;
    if (unit.condition) refuse(from, `the condition ${quoted} depends on it`);
    if (unit.writes === null)
      refuse(from, `the statement ${quoted} cannot be followed`);
    // `&&` and `||` decide whether their right side runs, so they are conditions too.
    if (/\?|&&|\|\|/.test(unit.text))
      refuse(from, `the ?:, && or || in ${quoted} is not followed`);
    if (/(?<![\w.])(modf|frexp)\s*\(/.test(unit.text))
      refuse(from, `${quoted} writes through an out argument`);
    for (const name of calledWithTaint(unit.text, helpers, tainted)) {
      const target = unit.writes?.[0]?.target as ItemLightingOutput;
      if (!OUTPUTS.includes(target))
        refuse(
          from,
          `the helper "${name}" is passed it outside a lighting output`,
        );
      for (const h of reached(helpers, `${name}()`)) {
        const open = h.text.indexOf("{");
        if (
          /\b(out|inout)\b/.test(h.text.slice(0, open)) ||
          hasToken(h.text, "discard") ||
          [...HELPER_BUILTINS, ...input.varyings].some((n) => names(h.text, n))
        )
          refuse(from, `the helper "${h.name}" cannot be followed`);
      }
    }
  }
  const color = tainted.get("COLOR");
  if (color !== undefined) refuse(color, "it reaches COLOR");
  // A varying assigned in fragment() is visible to every helper.
  for (const h of reached(helpers, body)) {
    for (const varying of input.varyings) {
      const from = tainted.get(varying);
      if (from !== undefined && names(h.text, varying))
        refuse(from, `the helper "${h.name}" reads the varying "${varying}"`);
    }
  }

  const targets = new Set(
    units.flatMap((u) => (u.writes ?? []).map((w) => w.target)),
  );
  return {
    locals: used.map((name) => LOCALS[name]),
    written: OUTPUTS.filter((name) => targets.has(name)),
  };
}

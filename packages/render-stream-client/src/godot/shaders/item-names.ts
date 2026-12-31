// The names of a canvas shader that GLSL ES 3.00 does not take, written as names it does. Only a
// name whose text could not compile is changed.
import { GLSL_REFUSED_WORDS, OTHER_GLSL_FUNCTIONS } from "./glsl-names";
import { particleBuiltinSignatures } from "./particle-signatures";
import { isIdentifier, particleTokens, tokenText } from "./particle-tokens";

const TYPE =
  /^(void|bool|float|u?int|[biu]?vec[234]|mat[234]|[iu]?sampler(2D|2DArray|3D)|samplerCube(Array)?|samplerExternalOES)$/;
const QUALIFIER = /^(const|in|out|inout|flat|smooth|lowp|mediump|highp)$/;

interface Declaration {
  name: string;
  /** The name's token. */
  at: number;
  kind: "variable" | "function" | "field" | "struct";
  storage: "uniform" | "varying" | null;
  /** Whether it is a `global uniform`. */
  global: boolean;
  /** The bracket whose declarations may not repeat a name, -1 at the top level. */
  block: number;
  /** The tokens that see the name. A top-level one is also seen by the stage functions, which
   * are emitted after every other declaration. */
  from: number;
  to: number;
}

/** `source` (without comments) with every declared name that GLSL refuses replaced, and the Godot
 * names of the uniforms so replaced, by their new ones. Never throws. */
export function glslUsableNames(source: string): {
  source: string;
  uniforms: Map<string, string>;
} {
  const tokens = particleTokens(source);
  const text = (i: number) => tokenText(tokens, i);
  const parent: number[] = [];
  const closing = new Map<number, number>();
  const open: number[] = [];
  for (let i = 0; i < tokens.length; i++) {
    if (/^[)\]}]$/.test(text(i))) {
      const from = open.pop();
      if (from !== undefined) closing.set(from, i);
    }
    parent.push(open.at(-1) ?? -1);
    if (/^[([{]$/.test(text(i))) open.push(i);
  }
  const close = (i: number) => closing.get(i) ?? tokens.length - 1;
  /** The `,`, `;` or `)` after the declarator that continues at `i`. */
  const declaratorEnd = (i: number): number => {
    while (i < tokens.length && !/^[,;)]$/.test(text(i)))
      i = /^[([{]$/.test(text(i)) ? close(i) + 1 : i + 1;
    return i;
  };
  const statementEnd = (i: number): number => {
    const first = text(i);
    if (first === "{") return close(i);
    if (first === "if" || first === "for" || first === "while") {
      const end = statementEnd(close(i + 1) + 1);
      return first === "if" && text(end + 1) === "else"
        ? statementEnd(end + 2)
        : end;
    }
    if (first === "switch") return close(close(i + 1) + 1);
    // Up to the `;` after `while (…)`.
    if (first === "do") return close(statementEnd(i + 1) + 2) + 1;
    while (i < tokens.length && text(i) !== ";")
      i = /^[([{]$/.test(text(i)) ? close(i) + 1 : i + 1;
    return i;
  };

  const declarations: Declaration[] = [];
  const stages: [number, number][] = [];
  const structs = new Set<string>();
  const declare = (at: number): void => {
    const name = text(at);
    const opener = parent[at];
    let before = at - 2;
    while (QUALIFIER.test(text(before))) before--;
    const storage = text(before);
    const d: Declaration = {
      name,
      at,
      kind: text(at + 1) === "(" ? "function" : "variable",
      storage: storage === "uniform" || storage === "varying" ? storage : null,
      global: storage === "uniform" && text(before - 1) === "global",
      block: opener,
      from: declaratorEnd(at + 1),
      to: tokens.length - 1,
    };
    if (opener < 0) {
      if (d.storage) d.from = 0;
      if (d.kind === "function" && /^(vertex|fragment|light)$/.test(name)) {
        const body = close(at + 1) + 1;
        stages.push([body, close(body)]);
      }
    } else if (text(opener) === "{") {
      if (text(opener - 2) === "struct") d.kind = "field";
      d.to = close(opener);
    } else if (text(opener - 1) === "for") {
      d.to = statementEnd(close(opener) + 1);
    } else {
      d.block = d.from = close(opener) + 1;
      d.to = close(d.block);
    }
    declarations.push(d);
  };
  for (let i = 0; i < tokens.length; i++) {
    if (text(i) === "struct") {
      structs.add(text(i + 1));
      declarations.push({
        name: text(i + 1),
        at: i + 1,
        kind: "struct",
        storage: null,
        global: false,
        block: parent[i],
        from: i,
        to: tokens.length - 1,
      });
    }
    if (!(TYPE.test(text(i)) || structs.has(text(i))) || text(i - 1) === ".")
      continue;
    let at = text(i + 1) === "[" ? close(i + 1) + 1 : i + 1;
    while (
      isIdentifier(text(at)) &&
      !TYPE.test(text(at)) &&
      !QUALIFIER.test(text(at))
    ) {
      declare(at);
      if (text(at + 1) === "(") break;
      const end = declaratorEnd(at + 1);
      // After a `,` comes another declarator, or the next parameter and its type.
      if (text(end) !== "," || !/^[=,;[]$/.test(text(end + 2))) break;
      at = end + 1;
    }
  }

  const isCall = (i: number) => text(i + 1) === "(" && text(i - 1) !== ".";
  const sees = (d: Declaration, i: number) =>
    (i >= d.from && i <= d.to) ||
    (d.block < 0 && stages.some(([from, to]) => i > from && i < to));
  const calledIn = (name: string, d: Declaration) =>
    tokens.some((t, i) => t.text === name && isCall(i) && sees(d, i));
  // A screen sampler is only ever a `#define`, which takes a reserved word; `GL_` ones it does not.
  const screen = new Set(
    declarations
      .filter((d) => {
        if (d.storage !== "uniform") return false;
        for (let i = d.at; i < tokens.length && text(i) !== ";"; i++)
          if (text(i) === "hint_screen_texture") return true;
        return false;
      })
      .map((d) => d.name),
  );

  const taken = new Set(tokens.map((t) => t.text));
  const newNames = new Map<string, string>();
  const newName = (name: string): string => {
    let to = newNames.get(name);
    if (to !== undefined) return to;
    const base = name.replace(/_+/g, "_").replace(/^_/, "");
    to = `gd_${base}`;
    for (let n = 1; taken.has(to); n++) to = `gd${n}_${base}`;
    taken.add(to);
    newNames.set(name, to);
    return to;
  };
  const replaced = new Map<number, string>();
  const replaceAll = (name: string, to: string) => {
    for (let i = 0; i < tokens.length; i++)
      if (text(i) === name) replaced.set(i, to);
  };

  // `input` has long been written `inputValue`, and stays so unless the two then collide. A global
  // was refused before, so no text of one has to stay. Two functions would become overloads, and a
  // literal argument could then pick the wrong one.
  const collides = declarations.some(
    (d) =>
      d.name === "input" &&
      ((d.global && taken.has("inputValue")) ||
        calledIn("inputValue", d) ||
        declarations.some(
          (other) =>
            other.name === "inputValue" &&
            (other.block === d.block ||
              (d.kind === "function" &&
                other.kind === "variable" &&
                calledIn("input", other))),
        )),
  );
  replaceAll("input", collides ? newName("input") : "inputValue");
  for (const { name } of declarations) {
    if (name === "input") continue;
    // GLSL also keeps `gl_` and `__` to itself.
    if (!GLSL_REFUSED_WORDS.has(name) && !/^gl_|__/.test(name)) continue;
    if (screen.has(name) && !name.startsWith("GL_")) continue;
    replaceAll(name, newName(name));
  }

  // A variable hides the GLSL function of its name from the calls in its scope.
  const fields = new Set(
    declarations.filter((d) => d.kind === "field").map((d) => d.at),
  );
  for (const d of declarations) {
    if (
      d.kind !== "variable" ||
      !(
        particleBuiltinSignatures(d.name) !== undefined ||
        OTHER_GLSL_FUNCTIONS.has(d.name)
      ) ||
      !calledIn(d.name, d)
    )
      continue;
    const to = newName(d.name);
    replaced.set(d.at, to);
    for (let i = 0; i < tokens.length; i++)
      if (
        text(i) === d.name &&
        sees(d, i) &&
        !isCall(i) &&
        text(i - 1) !== "." &&
        !fields.has(i)
      )
        replaced.set(i, to);
  }

  const uniforms = new Map<string, string>();
  for (const d of declarations) {
    const to = replaced.get(d.at);
    if (d.storage === "uniform" && to !== undefined) uniforms.set(to, d.name);
  }
  let out = "";
  let cursor = 0;
  for (let i = 0; i < tokens.length; i++) {
    const to = replaced.get(i);
    if (to === undefined) continue;
    out += source.slice(cursor, tokens[i].start) + to;
    cursor = tokens[i].end;
  }
  return { source: out + source.slice(cursor), uniforms };
}

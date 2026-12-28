//! `global uniform` in a shader body that a receiver compiles with Godot (render-stream.md
//! "Canvas 2D"). A receiver gives each stream global a Godot global with a private name, so that
//! it never writes a global of the project that embeds it: a prefix unique to the receiver
//! instance ([`instance_prefix`]), then the stream's name. [`rewrite`] reads the globals a body
//! declares, with their declared types, and puts the prefix before the declared name and before
//! every use of it. Members after a dot, comments, strings and longer names are left alone.
//!
//! A body is refused, never guessed at, when the rewrite is not certain: the name is also a
//! local, a parameter, a struct field, a function or a macro; or the text the compiler sees is
//! not the text here (`#include`, `##`, a line continuation that splits a token).

use std::sync::atomic::{AtomicU64, Ordering};

use crate::apply::programs::GlobalType;

/// The type a body declares a global with. The wire's type does not determine it: an `int` can
/// be an `int`, a `uint` or a `bvec`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum DeclaredType {
    Value(GlobalType),
    Sampler2D,
}

/// One `global uniform` of a body, under the stream's name.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Declaration {
    pub name: String,
    pub ty: DeclaredType,
}

/// A body and the globals it declares, in the order of their first declaration. A body without
/// globals comes back unchanged.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Rewrite {
    pub code: String,
    pub globals: Vec<Declaration>,
}

/// Why a body with globals cannot be drawn. The shader is then unsupported.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Refusal {
    /// The rewrite is not certain.
    Rewrite(String),
    /// A global is declared with a type the stream does not carry.
    Type(String),
}

impl Refusal {
    /// The name a receiver counts the refusal under.
    pub fn note(&self) -> &'static str {
        match self {
            Refusal::Rewrite(_) => "shader-global-rewrite",
            Refusal::Type(_) => "shader-global-type",
        }
    }

    pub fn detail(&self) -> &str {
        match self {
            Refusal::Rewrite(detail) | Refusal::Type(detail) => detail,
        }
    }
}

/// The number of the next instance.
static NEXT_INSTANCE: AtomicU64 = AtomicU64::new(1);

/// A prefix no other receiver instance in this process has.
pub fn instance_prefix() -> String {
    format!("gsw_g{}_", NEXT_INSTANCE.fetch_add(1, Ordering::Relaxed))
}

/// Keeps every later [`instance_prefix`] above `taken`, an instance number that names of the
/// embedding project already use.
pub fn reserve_instances(taken: u64) {
    NEXT_INSTANCE.fetch_max(taken.saturating_add(1), Ordering::Relaxed);
}

/// Reads the globals of `code` and renames each to `prefix` and its name.
pub fn rewrite(code: &str, prefix: &str) -> Result<Rewrite, Refusal> {
    let unchanged = || {
        Ok(Rewrite {
            code: code.to_string(),
            globals: Vec::new(),
        })
    };
    if splits_a_token(code) && code.replace("\\\n", "").contains("global") {
        return Err(uncertain("a line continuation splits a token"));
    }
    let source = Source::scan(code);
    if !source.units().any(|u| u.iter().any(|t| t.is("global"))) {
        return unchanged();
    }

    let mut globals: Vec<Declaration> = Vec::new();
    // Byte offsets of the names to prefix.
    let mut renamed: Vec<usize> = Vec::new();
    for unit in source.units() {
        for (i, token) in unit.iter().enumerate() {
            if !token.is("global") {
                continue;
            }
            let (name, declared) = declaration(unit, i)?;
            renamed.push(name.start);
            match globals.iter().find(|g| g.name == name.text) {
                None => globals.push(Declaration {
                    name: name.text.to_string(),
                    ty: declared,
                }),
                Some(first) if first.ty == declared => {}
                Some(_) => {
                    return Err(uncertain(&format!(
                        "global \"{}\" is declared with two types",
                        name.text
                    )))
                }
            }
        }
    }
    source.check(&globals, prefix)?;
    for unit in source.units() {
        uses(unit, &globals, &mut renamed)?;
    }

    renamed.sort_unstable();
    renamed.dedup();
    let mut out = String::with_capacity(code.len() + renamed.len() * prefix.len());
    let mut last = 0;
    for at in renamed {
        out.push_str(&code[last..at]);
        out.push_str(prefix);
        last = at;
    }
    out.push_str(&code[last..]);
    Ok(Rewrite { code: out, globals })
}

fn uncertain(detail: &str) -> Refusal {
    Refusal::Rewrite(detail.to_string())
}

/// Whether a `\` line continuation has no space on either side, so that it can join two halves
/// of one token.
fn splits_a_token(code: &str) -> bool {
    let bytes = code.as_bytes();
    let joins = |c: Option<&u8>| c.is_some_and(|c| !c.is_ascii_whitespace());
    code.match_indices("\\\n")
        .any(|(at, _)| at > 0 && joins(bytes.get(at - 1)) && joins(bytes.get(at + 2)))
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Kind {
    Word,
    Number,
    Text,
    Punct,
}

#[derive(Clone, Copy, Debug)]
struct Token<'a> {
    kind: Kind,
    /// Empty for a string literal and for a byte outside ASCII: neither is ever matched.
    text: &'a str,
    start: usize,
    /// The first token of its line. A continued line is one line.
    first: bool,
}

impl Token<'_> {
    fn is(&self, text: &str) -> bool {
        self.text == text
    }
}

/// The tokens outside comments, split into the code and the preprocessor's lines.
struct Source<'a> {
    code: Vec<Token<'a>>,
    /// Each directive's tokens after its `#`.
    directives: Vec<Vec<Token<'a>>>,
}

fn tokens(code: &str) -> Vec<Token<'_>> {
    let bytes = code.as_bytes();
    let word = |c: u8| c.is_ascii_alphanumeric() || c == b'_';
    let continuation = |at: usize| bytes[at] == b'\\' && bytes.get(at + 1) == Some(&b'\n');
    let mut out = Vec::new();
    let mut first = true;
    let mut i = 0;
    while i < bytes.len() {
        let c = bytes[i];
        let next = bytes.get(i + 1).copied();
        if continuation(i) {
            i += 2;
        } else if c.is_ascii_whitespace() {
            first |= c == b'\n';
            i += 1;
        } else if c == b'/' && next == Some(b'/') {
            while i < bytes.len() && bytes[i] != b'\n' {
                i += if continuation(i) { 2 } else { 1 };
            }
        } else if c == b'/' && next == Some(b'*') {
            i += 2;
            while i < bytes.len() && !(bytes[i] == b'*' && bytes.get(i + 1) == Some(&b'/')) {
                first |= bytes[i] == b'\n';
                i += 1;
            }
            i = (i + 2).min(bytes.len());
        } else {
            let start = i;
            let kind = if c == b'"' {
                i += 1;
                while i < bytes.len() && bytes[i] != b'"' {
                    i += if bytes[i] == b'\\' { 2 } else { 1 };
                }
                i = (i + 1).min(bytes.len());
                Kind::Text
            } else if c.is_ascii_digit() || (c == b'.' && next.is_some_and(|n| n.is_ascii_digit()))
            {
                let hex = c == b'0' && matches!(next, Some(b'x' | b'X'));
                while i < bytes.len() {
                    let d = bytes[i];
                    let sign =
                        !hex && matches!(d, b'+' | b'-') && matches!(bytes[i - 1], b'e' | b'E');
                    if !(word(d) || d == b'.' || sign) {
                        break;
                    }
                    i += 1;
                }
                Kind::Number
            } else if word(c) {
                while i < bytes.len() && word(bytes[i]) {
                    i += 1;
                }
                Kind::Word
            } else {
                i += 1;
                Kind::Punct
            };
            let text = match kind {
                Kind::Text => "",
                _ => code.get(start..i).unwrap_or(""),
            };
            out.push(Token {
                kind,
                text,
                start,
                first,
            });
            first = false;
        }
    }
    out
}

/// A `#define`: its name, its parameters and its replacement.
struct Macro<'s, 'a> {
    name: &'a str,
    parameters: Vec<&'a str>,
    body: &'s [Token<'a>],
}

fn define<'s, 'a>(directive: &'s [Token<'a>]) -> Option<Macro<'s, 'a>> {
    let [keyword, name, rest @ ..] = directive else {
        return None;
    };
    if !keyword.is("define") {
        return None;
    }
    let mut parameters = Vec::new();
    let mut body = rest;
    // A parameter list's `(` touches the name.
    if rest
        .first()
        .is_some_and(|t| t.is("(") && t.start == name.start + name.text.len())
    {
        let close = rest.iter().position(|t| t.is(")")).unwrap_or(rest.len());
        parameters = rest[..close]
            .iter()
            .filter(|t| t.kind == Kind::Word)
            .map(|t| t.text)
            .collect();
        body = rest.get(close + 1..).unwrap_or_default();
    }
    Some(Macro {
        name: name.text,
        parameters,
        body,
    })
}

impl<'a> Source<'a> {
    fn scan(code: &'a str) -> Self {
        let mut source = Source {
            code: Vec::new(),
            directives: Vec::new(),
        };
        let mut in_directive = false;
        for token in tokens(code) {
            if token.first {
                in_directive = token.is("#");
                if in_directive {
                    source.directives.push(Vec::new());
                    continue;
                }
            }
            match source.directives.last_mut() {
                Some(directive) if in_directive => directive.push(token),
                _ => source.code.push(token),
            }
        }
        source
    }

    /// The runs of tokens that are shader code: the code itself and each macro's replacement.
    fn units<'s>(&'s self) -> impl Iterator<Item = &'s [Token<'a>]> {
        std::iter::once(self.code.as_slice()).chain(
            self.directives
                .iter()
                .filter_map(|d| define(d).map(|m| m.body)),
        )
    }

    /// The refusals that depend on the whole body.
    fn check(&self, globals: &[Declaration], prefix: &str) -> Result<(), Refusal> {
        if self
            .directives
            .iter()
            .any(|d| d.first().is_some_and(|t| t.is("include")))
        {
            return Err(uncertain("the body includes another file"));
        }
        let pasted = |unit: &[Token]| {
            unit.windows(2)
                .any(|w| w[0].is("#") && w[1].is("#") && w[1].start == w[0].start + 1)
        };
        if self.units().any(pasted) {
            return Err(uncertain("the body pastes tokens with ##"));
        }
        let taken = self
            .code
            .iter()
            .chain(self.directives.iter().flatten())
            .any(|t| t.text.starts_with(prefix));
        if taken {
            return Err(uncertain("the body already uses the private prefix"));
        }
        let macros: Vec<Macro> = self.directives.iter().filter_map(|d| define(d)).collect();
        for global in globals {
            let name = global.name.as_str();
            if macros
                .iter()
                .any(|m| m.name == name || m.parameters.contains(&name))
            {
                return Err(uncertain(&format!("\"{name}\" is also a macro's name")));
            }
            // A macro can hold the components after a dot, which are never renamed.
            if !macros.is_empty() && is_swizzle(name) {
                return Err(uncertain(&format!(
                    "\"{name}\" reads as vector components and the body has macros"
                )));
            }
        }
        // A macro in a struct can declare a field that no token here shows.
        for unit in self.units() {
            let mut in_struct = false;
            let mut opened = false;
            for token in unit {
                in_struct |= token.is("struct");
                opened |= in_struct && token.is("{");
                if opened && token.is("}") {
                    in_struct = false;
                    opened = false;
                }
                if opened && macros.iter().any(|m| m.name == token.text) {
                    return Err(uncertain("a macro is used inside a struct"));
                }
            }
        }
        Ok(())
    }
}

fn is_swizzle(name: &str) -> bool {
    name.len() <= 4
        && ["xyzw", "rgba", "stpq"]
            .iter()
            .any(|set| name.chars().all(|c| set.contains(c)))
}

/// The name and type of the declaration at `unit[at]`, a `global`:
/// `global uniform [precision] type name` before `;`, a hint or an initializer. Godot takes an
/// initializer and reads the global's value all the same.
fn declaration<'a>(unit: &[Token<'a>], at: usize) -> Result<(Token<'a>, DeclaredType), Refusal> {
    let malformed = || uncertain("a `global` that does not begin a plain declaration");
    let mut rest = unit[at + 1..].iter();
    if !rest.next().is_some_and(|t| t.is("uniform")) {
        return Err(malformed());
    }
    let mut ty = rest.next().ok_or_else(malformed)?;
    if matches!(ty.text, "lowp" | "mediump" | "highp") {
        ty = rest.next().ok_or_else(malformed)?;
    }
    let name = *rest.next().ok_or_else(malformed)?;
    let ends = rest
        .next()
        .is_some_and(|t| matches!(t.text, ";" | ":" | "="));
    if ty.kind != Kind::Word || name.kind != Kind::Word || !ends {
        return Err(malformed());
    }
    let declared = match GlobalType::parse(ty.text) {
        Some(value) => DeclaredType::Value(value),
        None if ty.is("sampler2D") => DeclaredType::Sampler2D,
        None if ty.text.contains("sampler") => {
            return Err(Refusal::Type(format!(
                "global \"{}\" is a {}",
                name.text, ty.text
            )))
        }
        // A macro's name or parameter, or no type at all.
        None => return Err(malformed()),
    };
    Ok((name, declared))
}

/// A bracket, or the unit itself.
struct Frame {
    /// The first token of the current statement.
    start: usize,
    /// An initializer list: its `}` ends no statement.
    initializer: bool,
}

/// Whether the statement at `start` is a declaration: a type, with or without an array size, and
/// then a name. It errs towards yes, which only refuses.
fn declares(unit: &[Token], mut start: usize) -> bool {
    let word = |i: usize| unit.get(i).is_some_and(|t| t.kind == Kind::Word);
    while unit.get(start).is_some_and(|t| t.is("else") || t.is("do")) {
        start += 1;
    }
    if !word(start) || unit[start].is("return") {
        return false;
    }
    let mut next = start + 1;
    if unit.get(next).is_some_and(|t| t.is("[")) {
        while unit.get(next).is_some_and(|t| !t.is("]")) {
            next += 1;
        }
        next += 1;
    }
    word(next)
}

/// Adds to `renamed` every use of a global in `unit`, or refuses on an occurrence of its name
/// that may be something else.
fn uses(unit: &[Token], globals: &[Declaration], renamed: &mut Vec<usize>) -> Result<(), Refusal> {
    let mut frames = vec![Frame {
        start: 0,
        initializer: false,
    }];
    // The depth of a statement whose words are not identifiers: a mode list, a group name or a
    // uniform's hints.
    let mut labels: Option<usize> = None;
    for (i, token) in unit.iter().enumerate() {
        let depth = frames.len();
        let top = depth - 1;
        let start = frames[top].start;
        let previous = i.checked_sub(1).map(|p| &unit[p]);
        if i == start
            && matches!(
                token.text,
                "shader_type" | "render_mode" | "stencil_mode" | "group_uniforms"
            )
        {
            labels = Some(depth);
        }
        if labels.is_none()
            && token.kind == Kind::Word
            && globals.iter().any(|g| g.name == token.text)
            && !previous.is_some_and(|p| p.is("."))
            && !renamed.contains(&token.start)
        {
            let name = token.text;
            if unit.get(i + 1).is_some_and(|t| t.is("(")) {
                return Err(uncertain(&format!("\"{name}\" is also called")));
            }
            let declared = previous.is_some_and(|p| match p.text {
                "return" | "else" | "case" | "do" => false,
                "]" => true,
                "," => declares(unit, start),
                _ => p.kind == Kind::Word,
            });
            if declared {
                return Err(uncertain(&format!("\"{name}\" is declared again")));
            }
            renamed.push(token.start);
        }
        match token.text {
            "(" | "[" => frames.push(Frame {
                start: i + 1,
                initializer: false,
            }),
            "{" => {
                let initializer = previous.is_some_and(|p| {
                    p.is("=") || p.is("]") || (frames[top].initializer && (p.is("{") || p.is(",")))
                });
                frames.push(Frame {
                    start: i + 1,
                    initializer,
                });
            }
            ")" | "]" if top > 0 => {
                frames.pop();
            }
            "}" if top > 0 => {
                let initializer = frames.pop().is_some_and(|f| f.initializer);
                if !initializer {
                    frames[top - 1].start = i + 1;
                }
            }
            ";" => {
                frames[top].start = i + 1;
                if labels == Some(depth) {
                    labels = None;
                }
            }
            ":" if unit[start..i].iter().any(|t| t.is("uniform")) => {
                labels.get_or_insert(depth);
            }
            "=" if labels == Some(depth) => labels = None,
            _ => {}
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    const HEAD: &str = "shader_type canvas_item;\n";

    fn done(code: &str) -> Rewrite {
        rewrite(code, "p_").unwrap_or_else(|r| panic!("{code}: {r:?}"))
    }

    fn refused(code: &str) -> Refusal {
        match rewrite(code, "p_") {
            Ok(done) => panic!("not refused: {code} -> {}", done.code),
            Err(refusal) => refusal,
        }
    }

    fn declaration_of(name: &str, ty: DeclaredType) -> Declaration {
        Declaration {
            name: name.to_string(),
            ty,
        }
    }

    #[test]
    fn every_declared_type_is_read_and_renamed() {
        use GlobalType as G;
        let types = [
            ("bool", DeclaredType::Value(G::Bool)),
            ("bvec2", DeclaredType::Value(G::BVec2)),
            ("bvec3", DeclaredType::Value(G::BVec3)),
            ("bvec4", DeclaredType::Value(G::BVec4)),
            ("int", DeclaredType::Value(G::Int)),
            ("ivec2", DeclaredType::Value(G::IVec2)),
            ("ivec3", DeclaredType::Value(G::IVec3)),
            ("ivec4", DeclaredType::Value(G::IVec4)),
            ("uint", DeclaredType::Value(G::UInt)),
            ("uvec2", DeclaredType::Value(G::UVec2)),
            ("uvec3", DeclaredType::Value(G::UVec3)),
            ("uvec4", DeclaredType::Value(G::UVec4)),
            ("float", DeclaredType::Value(G::Float)),
            ("vec2", DeclaredType::Value(G::Vec2)),
            ("vec3", DeclaredType::Value(G::Vec3)),
            ("vec4", DeclaredType::Value(G::Vec4)),
            ("mat2", DeclaredType::Value(G::Mat2)),
            ("mat3", DeclaredType::Value(G::Mat3)),
            ("mat4", DeclaredType::Value(G::Mat4)),
            ("sampler2D", DeclaredType::Sampler2D),
        ];
        for (text, ty) in types {
            let got = done(&format!("{HEAD}global uniform {text} wind;\n"));
            assert_eq!(got.globals, [declaration_of("wind", ty)], "{text}");
            assert_eq!(got.code, format!("{HEAD}global uniform {text} p_wind;\n"));
        }
    }

    #[test]
    fn a_sampler_keeps_its_hints_and_its_uses_are_renamed() {
        let got = done(
            "global uniform sampler2D noise : repeat_enable, filter_nearest;\n\
             void fragment() { COLOR = texture(noise, UV) + textureLod(noise, UV, 0.0); }",
        );
        assert_eq!(
            got.code,
            "global uniform sampler2D p_noise : repeat_enable, filter_nearest;\n\
             void fragment() { COLOR = texture(p_noise, UV) + textureLod(p_noise, UV, 0.0); }"
        );
    }

    #[test]
    fn precision_and_two_globals_keep_their_order() {
        let got = done("global uniform highp vec2 b;\nglobal uniform lowp int a;\n");
        assert_eq!(
            got.code,
            "global uniform highp vec2 p_b;\nglobal uniform lowp int p_a;\n"
        );
        assert_eq!(
            got.globals
                .iter()
                .map(|g| g.name.as_str())
                .collect::<Vec<_>>(),
            ["b", "a"]
        );
    }

    #[test]
    fn longer_names_comments_and_strings_are_left_alone() {
        let got = done(
            "// wind in a comment\nglobal uniform float wind;\n/* wind\n wind */\n\
             uniform float wind_speed; uniform int mode : hint_enum(\"wind\", \"calm\");\n\
             void fragment() { float my_wind = wind_speed; COLOR.r = wind * my_wind + wind2; }",
        );
        assert_eq!(
            got.code,
            "// wind in a comment\nglobal uniform float p_wind;\n/* wind\n wind */\n\
             uniform float wind_speed; uniform int mode : hint_enum(\"wind\", \"calm\");\n\
             void fragment() { float my_wind = wind_speed; COLOR.r = p_wind * my_wind + wind2; }"
        );
    }

    #[test]
    fn members_after_a_dot_are_left_alone() {
        let got = done(
            "global uniform float wind;\nvoid fragment() { COLOR.r = s.wind + s . /* c */ wind \
             + wind.x + .5 + 1. * wind; }",
        );
        assert_eq!(
            got.code,
            "global uniform float p_wind;\nvoid fragment() { COLOR.r = s.wind + s . /* c */ wind \
             + p_wind.x + .5 + 1. * p_wind; }"
        );
    }

    #[test]
    fn uses_in_every_position_are_renamed() {
        let body = "void fragment() {\n\
             float a[2] = {G, G}, b = max(G, G);\n\
             vec2 v = vec2(a[0], G), w = v;\n\
             if (b > G) b = G; else G;\n\
             for (int i = 0; i < 2; i++) b += G;\n\
             COLOR.r = b > 0.0 ? G : G;\n\
             }\nfloat f() { return G; }";
        let got = done(&format!("global uniform float G;\n{body}"));
        assert_eq!(
            got.code,
            format!("global uniform float G;\n{body}").replace('G', "p_G")
        );
    }

    #[test]
    fn a_global_named_like_a_mode_or_a_hint_renames_only_the_uses() {
        let got = done(
            "shader_type canvas_item;\nrender_mode unshaded, blend_mix;\n\
             global uniform float blend_mix;\ngroup_uniforms blend_mix;\n\
             uniform sampler2D t : blend_mix = blend_mix;\n\
             void fragment() { COLOR.a = blend_mix; }",
        );
        assert_eq!(
            got.code,
            "shader_type canvas_item;\nrender_mode unshaded, blend_mix;\n\
             global uniform float p_blend_mix;\ngroup_uniforms blend_mix;\n\
             uniform sampler2D t : blend_mix = p_blend_mix;\n\
             void fragment() { COLOR.a = p_blend_mix; }"
        );
    }

    #[test]
    fn macros_that_only_use_a_global_are_renamed_with_it() {
        let got = done(
            "global uniform float wind;\n#define SCALE(v) ((v) * wind)\n\
             #define TWICE \\\n    (wind + wind)\n#ifdef OTHER\n#endif\n\
             void fragment() { COLOR.r = SCALE(TWICE); }",
        );
        assert_eq!(
            got.code,
            "global uniform float p_wind;\n#define SCALE(v) ((v) * p_wind)\n\
             #define TWICE \\\n    (p_wind + p_wind)\n#ifdef OTHER\n#endif\n\
             void fragment() { COLOR.r = SCALE(TWICE); }"
        );
    }

    #[test]
    fn one_global_declared_twice_with_one_type_is_one_global() {
        let got =
            done("#ifdef A\nglobal uniform float g;\n#else\nglobal uniform float g;\n#endif\n");
        assert_eq!(got.globals.len(), 1);
        assert_eq!(got.code.matches("p_g;").count(), 2);
    }

    #[test]
    fn a_body_without_globals_is_unchanged() {
        for code in [
            "shader_type canvas_item;\nuniform float wind;\nvoid fragment() { COLOR.r = wind; }",
            "// global uniform float wind;\nuniform float global_wind;",
            "#include \"res://a.gdshaderinc\"\n#define J(a, b) a##b\n",
            "float a=\\\nb;",
        ] {
            let got = done(code);
            assert_eq!(got.code, code);
            assert!(got.globals.is_empty());
        }
    }

    #[test]
    fn an_uncertain_body_is_refused() {
        let global = "global uniform float wind;\n";
        for body in [
            // A local, a parameter, a later declarator, an array and a loop variable.
            "void f() { float wind = 1.0; }",
            "void f() { const highp float wind = 1.0; }",
            "float f(float a, float wind) { return wind; }",
            "void f() { float a = 1.0, wind = 2.0; }",
            "void f() { float a[2] = {1.0, 2.0}, wind; }",
            "void f() { if (true) { } float a, wind; }",
            "void f() { for (int i = 0, wind = 1; i < 2; i++) {} }",
            "void f() { float[2] wind; }",
            // A struct field, a struct's name and a function's name.
            "struct S { float wind; };",
            "struct S { float a, wind; };",
            "struct wind { float a; };",
            "float wind() { return 1.0; }",
            "void f() { float a = wind(); }",
            // Other declarations of the name.
            "uniform float wind;",
            "instance uniform float wind;",
            "varying flat float wind;",
            "const float wind = 1.0;",
            // Macros.
            "#define wind 1.0\n",
            "#define F(wind) (wind)\n",
            "#define LOCAL float wind = 1.0;\n",
            "#define T float\nvoid f() { T wind; }",
            "#define FIELD(n) float n;\nstruct S { FIELD(wind) };",
            "#define J(a, b) a##b\n",
            "#include \"res://a.gdshaderinc\"\n",
            // A token split over two lines.
            "void f() { float a = wi\\\nnd; }",
            // The private name is already there.
            "uniform float p_wind;",
        ] {
            let refusal = refused(&format!("{global}{body}"));
            assert_eq!(refusal.note(), "shader-global-rewrite", "{body}");
        }
    }

    #[test]
    fn a_declaration_that_is_not_plain_is_refused() {
        for code in [
            "global uniform float g;\nglobal uniform int g;\n",
            "#define U uniform float g;\nglobal U",
            "#define G global\nG uniform float g;\n",
            "#define G(t) global uniform t g;\n",
            "global uniform float g[2];",
            "global uniform float[2] g;",
            "glo\\\nbal uniform float g;",
            "global uniform float x;\n#define Y v.xy\n",
        ] {
            assert_eq!(refused(code).note(), "shader-global-rewrite", "{code}");
        }
    }

    #[test]
    fn a_type_the_stream_does_not_carry_is_refused() {
        for ty in ["sampler3D", "sampler2DArray", "samplerCube", "isampler2D"] {
            let refusal = refused(&format!("global uniform {ty} g;"));
            assert_eq!(refusal.note(), "shader-global-type", "{ty}");
            assert!(refusal.detail().contains(ty));
        }
    }

    #[test]
    fn an_initializer_stays_and_its_names_are_renamed() {
        let float = DeclaredType::Value(GlobalType::Float);
        for tail in ["= 0.5", ": hint_range(0.0, 1.0) = 0.5"] {
            let code =
                format!("{HEAD}global uniform float g {tail};\nvoid fragment() {{ COLOR.r = g; }}");
            let out = done(&code);
            assert_eq!(out.globals, [declaration_of("g", float)], "{tail}");
            assert_eq!(
                out.code,
                format!(
                    "{HEAD}global uniform float p_g {tail};\nvoid fragment() {{ COLOR.r = p_g; }}"
                )
            );
        }
    }

    #[test]
    fn two_receivers_in_one_process_have_their_own_names() {
        let (a, b) = (instance_prefix(), instance_prefix());
        assert_ne!(a, b);
        let code = "global uniform float wind;\nvoid fragment() { COLOR.r = wind; }";
        let first = rewrite(code, &a).unwrap().code;
        let second = rewrite(code, &b).unwrap().code;
        assert!(first.contains(&format!("float {a}wind;")));
        assert!(second.contains(&format!("float {b}wind;")));
        assert!(!first.contains(&b) && !second.contains(&a));
    }

    #[test]
    fn a_prefix_stays_above_the_numbers_a_project_uses() {
        let number = || -> u64 {
            let prefix = instance_prefix();
            prefix["gsw_g".len()..prefix.len() - 1].parse().unwrap()
        };
        reserve_instances(1000);
        assert!(number() > 1000);
        // A lower number takes nothing back.
        reserve_instances(5);
        assert!(number() > 1000);
        reserve_instances(2000);
        assert!(number() > 2000);
    }
}
